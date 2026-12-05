#pragma once

#include <coroio/notifier.hpp>
#include <coroio/loop.hpp>
#include <coroio/grow_mailbox.hpp>
#include <coroio/corochain.hpp>

#include <atomic>
#include <cassert>
#include <coroutine>
#include <exception>
#include <functional>
#include <thread>
#include <utility>
#include <variant>

namespace NNet {

#ifndef _WIN32

/**
 * @brief A thread that runs its own event loop.
 *
 * Owns a `TLoop<TPoller>` and a thread that runs it between `Start()` and
 * `Stop()`. The poller is single-threaded, so it has one owner at a time:
 *
 * - until `Start()` and after `Join()` — the thread that owns the TLoopThread;
 * - in between — the loop thread only.
 *
 * Create the sockets, notifiers and coroutines of this poller before `Start()`
 * and destroy them after `Join()`. While the loop runs, other threads reach its
 * coroutines only through thread-safe objects: `INotifier`, `TGrowMailbox`, and
 * `Submit` and `Post` of the TLoopThread.
 *
 * @code
 * TLoopThread<TDefaultPoller> io;
 * TNotifier notifier(io.Poller());
 * TFuture<void> consumer = Consume(notifier, queue); // runs up to its first wait
 * io.Start();
 * ...
 * io.Stop();
 * io.Join();
 * // consumer is destroyed here, before io
 * @endcode
 *
 * `Stop()` does not destroy coroutines: they stay suspended where they were and
 * are destroyed by their owners after `Join()`. A stopped loop cannot be started again.
 *
 * A poller closes a descriptor at its next poll, and after `Join()` there is none:
 * sockets and notifiers destroyed after `Join()` stay open until the TLoopThread is
 * destroyed, and only then does a peer see the end of its stream.
 *
 * An exception that ends the loop (a poller throws `std::system_error` when its
 * system call fails, one leaves the `resume()` of a coroutine on the loop, also of a
 * handle of `Post`, or one leaves a task of `Submit`) does not terminate the process:
 * `Join()` rethrows it.
 * An owner that must learn of it at once, not at `Join()`, passes a failure hook to `Start()`.
 *
 * @tparam TPoller Polling backend; any POSIX poller.
 *
 * @note Not available on Windows: it needs `TNotifier`.
 */
template<typename TPoller>
class TLoopThread {
public:
    /// Called on the loop thread with the exception that ended the loop, see `Start()`.
    using TFailureHook = std::function<void(std::exception_ptr)>;

    TLoopThread()
        : StopNotifier_(Loop_.Poller())
        , TaskNotifier_(Loop_.Poller())
        , Stopper_(WaitStop())
        , TaskWaiter_(WaitTask())
    { }

    TLoopThread(const TLoopThread&) = delete;
    TLoopThread& operator=(const TLoopThread&) = delete;

    /// Stops the loop and joins the thread. An exception of the loop that `Join()` has
    /// not rethrown is dropped. No other thread may call `Stop()` during or after this.
    ~TLoopThread() {
        Stop();
        if (Thread_.joinable()) {
            Thread_.join();
        }
    }

    /// The poller of the loop. See the class description for which thread may use it.
    TPoller& Poller() {
        return Loop_.Poller();
    }

    /// True on the thread of the loop once it has started; also after `Join()`, for a new thread
    /// that gets the same id. Any thread.
    bool OnThisThread() const {
        return Id_.load(std::memory_order_relaxed) == std::this_thread::get_id();
    }

    /**
     * @brief Starts the loop thread. Call once, from the owner thread.
     *
     * @param onFailure Optional. If the loop ends with an exception, it is called with that
     *        exception on the loop thread, before the thread exits; `Join()` still rethrows
     *        the exception. A loop that is stopped does not call it. It must not throw: an
     *        exception that leaves it terminates the process. Use it when the owner must act
     *        at once, for example to end a process that cannot work without this loop.
     *        A task of `Submit` that throws after it moved to another thread, or a lazy task
     *        started with `Start(nullptr)`, aborts the process instead and never reaches it.
     */
    void Start(TFailureHook onFailure = {}) {
        assert(!Thread_.joinable() && "TLoopThread is started once");
        Thread_ = std::thread([this, onFailure = std::move(onFailure)] {
            // Only this thread writes its own id, so no other thread finds its id here
            Id_.store(std::this_thread::get_id(), std::memory_order_relaxed);
            try {
                Loop_.Loop();
            } catch (...) {
                // Read by Join() after join(), which orders it after this write
                Error_ = std::current_exception();
            }
            // Also set when the loop stopped on an exception, see Fail
            if (Error_ && onFailure) {
                onFailure(Error_);
            }
        });
    }

    /**
     * @brief Asks the loop to exit. Any thread, any number of times, while the
     *        TLoopThread is alive: not concurrently with its destructor.
     *
     * The loop exits after the step that sees the request, so a coroutine that never
     * returns to the loop delays it. A request made before `Start()` is kept: the loop
     * then makes one step and exits.
     */
    void Stop() {
        StopNotifier_.Notify();
    }

    /**
     * @brief Waits for the loop thread to exit. Owner thread only; does nothing if it is not running.
     *
     * @throws The exception that ended the loop, if there was one; only the first call after it.
     */
    void Join() {
        assert(Thread_.get_id() != std::this_thread::get_id() && "a loop cannot join its own thread");
        if (Thread_.joinable()) {
            Thread_.join();
        }
        if (Error_) {
            std::rethrow_exception(std::exchange(Error_, nullptr));
        }
    }

    /**
     * @brief Starts `task` on the loop thread, with the poller of the loop as its
     *        `TCurrentPoller`. Any thread.
     *
     * Tasks and handles of `Post` run in the order each thread passed them. A task that
     * has not started when the TLoopThread is destroyed is destroyed with it.
     *
     * An exception that leaves the task ends the loop at the end of that step, see
     * `TLoop::Step()`. A task that moved to another thread and throws there aborts the process.
     * The task must end before this TLoopThread is destroyed, also after it moved: a later thread
     * may get the id of this loop's thread, see `TFuture<void, TLazyDetachedPolicy>::Start()`.
     */
    void Submit(TFuture<void, TLazyDetachedPolicy>&& task) {
        Inbox_.Push(TWork(std::move(task)));
        TaskNotifier_.Notify();
    }

    /**
     * @brief Resumes the suspended coroutine `handle` on the loop thread. Any thread.
     *
     * Call it from `await_suspend` to move a coroutine to this loop. A handle that the
     * loop has not resumed when it stops stays suspended, like every coroutine of a
     * stopped loop, and its owner destroys it after `Join()`. The TLoopThread does not
     * destroy it, because the frame may belong to a `TFuture` that will. A detached
     * coroutine has no owner and leaks then, so it must have run before `Stop()`.
     *
     * A coroutine that another thread may resume from its first suspension must be started
     * lazily: with g++ >= 15.2 the ramp decrements a non-atomic frame refcount after that
     * `await_suspend` returns, and a lost update leaks the frame. This holds for any hand-off
     * to another thread, not only for `Post`. A lazy task started with `Start(nullptr)` for this
     * has no loop: its exception aborts the process and never reaches the failure hook.
     */
    void Post(std::coroutine_handle<> handle) {
        Inbox_.Push(TWork(handle));
        TaskNotifier_.Notify();
    }

private:
    using TLazyTask = TFuture<void, TLazyDetachedPolicy>;
    using TWork = std::variant<TLazyTask, std::coroutine_handle<>>;

    // Called in a catch of WaitStop or WaitTask. Their TFuture would keep the exception, and the loop would
    // run on without stops or tasks (#304): it ends the loop, as a throw from a coroutine the poller resumes does.
    void Fail() {
        Error_ = std::current_exception();
        Loop_.Stop();
    }

    // TLoop::Stop() is not thread-safe, so the request comes through the notifier
    // and the loop thread stops its own loop.
    TFuture<void> WaitStop() {
        try {
            co_await StopNotifier_.Wait();
            Loop_.Stop();
        } catch (...) {
            Fail();
        }
    }

    // Tasks and handles run between two turns of the poller, given by Yield(). A coroutine that posts
    // itself would keep an unbounded pass going, away from the sockets, the timers and Stop(); with a
    // turn per 256 posts it makes 17-18 M posts/s on the Mac, where a turn is a 12 us kevent.
    static constexpr size_t WorkPerPass = 256;

    TFuture<void> WaitTask() {
        try {
            while (true) {
                co_await TaskNotifier_.Wait();
                while (RunPass()) {
                    // Not Wait(): it reads a pending signal at once, without a turn of the poller
                    co_await Loop_.Poller().Yield();
                }
            }
        } catch (...) {
            Fail();
        }
    }

    // Returns whether it stopped at the limit, with more work maybe waiting
    bool RunPass() {
        for (size_t done = 0; done < WorkPerPass; ++done) {
            auto work = Inbox_.Pop();
            if (!work) {
                return false;
            }
            if (auto* task = std::get_if<TLazyTask>(&*work)) {
                std::move(*task).Start(&Loop_.Poller());
            } else {
                std::get<std::coroutine_handle<>>(*work).resume();
            }
        }
        return true;
    }

    TLoop<TPoller> Loop_;
    TNotifier<TPoller> StopNotifier_;
    TNotifier<TPoller> TaskNotifier_;
    TGrowMailbox<TWork> Inbox_;
    // Before the two coroutines: they start in the constructor, and Fail() may write it there
    std::exception_ptr Error_;
    TFuture<void> Stopper_;
    TFuture<void> TaskWaiter_;
    std::thread Thread_;
    // The id of Thread_, written by that thread: other threads may not read Thread_ while Start runs
    std::atomic<std::thread::id> Id_;
};

#endif // _WIN32

} // namespace NNet
