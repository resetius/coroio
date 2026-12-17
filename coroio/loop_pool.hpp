#pragma once

#ifndef _WIN32

#include "loop_thread.hpp"
#include "print_failure.hpp"

#include <atomic>
#include <exception>

namespace NNet {

template<typename TPoller>
class TLoopPool {
public:
    using TFailureHook = typename TLoopThread<TPoller>::TFailureHook;

    TLoopPool(int nthreads)
        : Threads_(nthreads)
    {
        for (auto& thread : Threads_) {
            thread = std::make_unique<TLoopThread<TPoller>>();
        }
    }

    TLoopPool() = delete;
    TLoopPool(const TLoopPool&) = delete;

    /// Stops every loop and joins them all before it destroys any: a loop may still reach
    /// another one. Exceptions of the loops are dropped, as by `~TLoopThread`.
    ~TLoopPool() {
        Stop();
        for (auto& thread : Threads_) {
            try {
                thread->Join();
            } catch (...) {
            }
        }
    }

    /**
     * @brief Starts every loop. Call once, from the owner thread.
     *
     * @param onFailure Called with the exception that ends a loop, on that loop's thread, see
     *        `TLoopThread::Start()`; it may run on several loops at once. The other loops keep
     *        running, so the default prints the error and aborts: the process would serve on without
     *        the sockets, timers and actors of the failed loop. If the hook returns, `Join()`
     *        rethrows the exception after `Stop()`. A task that throws after it moved to another
     *        loop, or one started with `Start(nullptr)`, aborts instead and never reaches the hook.
     */
    void Start(TFailureHook onFailure = AbortOnFailure) {
        for (auto& thread : Threads_) {
            thread->Start(onFailure);
        }
    }

    /// Asks every loop to exit, see `TLoopThread::Stop()`. Any thread.
    void Stop() {
        for (auto& thread : Threads_) {
            thread->Stop();
        }
    }

    /**
     * @brief Waits for every loop thread, see `TLoopThread::Join()`. Owner thread only, not a loop of the pool.
     *
     * @throws The exception of the lowest-numbered loop that failed, after all loops are joined; the
     *         exceptions of the other loops are dropped. Only with a hook passed to `Start()` that returns.
     */
    void Join() {
        std::exception_ptr error;
        for (auto& thread : Threads_) {
            try {
                thread->Join();
            } catch (...) {
                if (!error) {
                    error = std::current_exception();
                }
            }
        }
        if (error) {
            std::rethrow_exception(error);
        }
    }

    size_t Size() const {
        return Threads_.size();
    }

    /// The poller of loop `index`, see `TLoopThread::Poller()` for which thread may use it.
    TPoller& Poller(size_t index) {
        return Threads_[index]->Poller();
    }

    /// Starts `task` on the next loop in round-robin order. Any thread.
    void Submit(TFuture<void, TLazyDetachedPolicy>&& task) {
        const auto ticket = NextThread_.fetch_add(1, std::memory_order_relaxed);
        const auto index = ticket % Threads_.size();
        Submit(index, std::move(task));
    }

    /// Starts `task` on loop `index`, see `TLoopThread::Submit()`. Any thread.
    void Submit(size_t index, TFuture<void, TLazyDetachedPolicy>&& task) {
        Threads_[index]->Submit(std::move(task));
    }

    /// True on the thread of loop `index`, see `TLoopThread::OnThisThread()`. Any thread.
    bool OnThisThread(size_t index) const {
        return Threads_[index]->OnThisThread();
    }

    /// Resumes `handle` on loop `index`, see `TLoopThread::Post()`. Any thread.
    void Post(size_t index, std::coroutine_handle<> handle) {
        Threads_[index]->Post(handle);
    }

private:
    [[noreturn]] static void AbortOnFailure(std::exception_ptr error) {
        NDetail::PrintFailureAndAbort("TLoopPool", "a loop", error);
    }

    std::vector<std::unique_ptr<TLoopThread<TPoller>>> Threads_;
    std::atomic<size_t> NextThread_ = 0;
};

} // namespace NNet

#endif // _WIN32
