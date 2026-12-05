#pragma once

#include <chrono>
#include <exception>
#include <iostream>
#include <vector>
#include <map>
#include <memory>
#include <queue>
#include <system_error>
#include <utility>
#include <assert.h>

#include "base.hpp"

#ifdef Yield
#undef Yield
#endif

#ifdef min
#undef min
#endif

#ifdef max
#undef max
#endif

namespace NNet {

class TFileHandle;
#ifndef _WIN32
class INotifier;
#endif

namespace NDetail {
void CloseDescriptor(int fd, bool file); ///< TFileOps::close or TSockOps::close.
} // namespace NDetail

/**
 * @brief Backend-independent base for I/O pollers.
 *
 * Manages three concerns shared by all poller backends:
 * - **Timers** — `AddTimer` / `RemoveTimer` / `ProcessTimers`
 * - **I/O event registration** — `AddRead`, `AddWrite`, `AddRemoteHup`, `RemoveEvent`
 * - **Coroutine scheduling** — `Sleep`, `Yield`, `Wakeup`, `WakeupReadyHandles`
 *
 * Concrete backends (TEPoll, TKqueue, …) inherit from this class and implement
 * `Poll()` to fill `ReadyEvents_` using the OS-specific mechanism, then call
 * `WakeupReadyHandles()` (provided here) to resume waiting coroutines.
 */
class TPollerBase {
public:
    using TFileHandle = NNet::TFileHandle;

    /// Default constructor.
    TPollerBase() = default;

    /// Copying is disabled.
    TPollerBase(const TPollerBase& ) = delete;
    TPollerBase& operator=(const TPollerBase& ) = delete;

    /// Closes what Close() queued and no Poll() applied.
    ~TPollerBase() {
        for (auto& change : Changes_) {
            if (change.Type & TEvent::CLOSE) {
                CloseDescriptor(change);
            }
        }
    }

#ifndef _WIN32
    /// Creates a notifier on the poller thread. The poller must outlive it.
    virtual std::unique_ptr<INotifier> CreateNotifier();
#endif

    /**
     * @brief Schedules a timer.
     *
     * Inserts a timer event with the given deadline and coroutine handle into the internal timer queue.
     *
     * @param deadline The time at which the timer should fire.
     * @param h        The handle of the coroutine to resume when the timer expires.
     * @return A unique timer ID.
     */
    unsigned AddTimer(TTime deadline, THandle h) {
        Timers_.emplace(TTimer{deadline, TimerId_, h});
        return TimerId_++;
    }

    /**
     * @brief Removes or cancels a timer.
     *
     * Checks if the specified timer (by its ID) has fired based on the deadline; if not, inserts an
     * empty timer to force removal.
     *
     * @param timerId  The timer ID to remove.
     * @param deadline The associated deadline.
     * @return True if the timer had already fired; false otherwise.
     */
    bool RemoveTimer(unsigned timerId, TTime deadline) {
        bool fired = timerId == LastFiredTimer_;
        if (!fired) {
            Timers_.emplace(TTimer{deadline, timerId, {}}); // insert empty timer before existing
        }
        return fired;
    }

    /**
     * @brief Registers a read interest on a file descriptor.
     *
     * `h` will be resumed by `WakeupReadyHandles()` on the next loop iteration
     * after the fd becomes readable.
     *
     * @param fd File descriptor to watch.
     * @param h  Coroutine to resume when data is available.
     */
    void AddRead(int fd, THandle h) {
        MaxFd_ = std::max(MaxFd_, fd);
        Changes_.emplace_back(TEvent{fd, TEvent::READ, h});
    }
    /**
     * @brief Registers a write interest on a file descriptor.
     *
     * `h` will be resumed by `WakeupReadyHandles()` on the next loop iteration
     * after the fd becomes writable.
     *
     * @param fd File descriptor to watch.
     * @param h  Coroutine to resume when ready for writing.
     */
    void AddWrite(int fd, THandle h) {
        MaxFd_ = std::max(MaxFd_, fd);
        Changes_.emplace_back(TEvent{fd, TEvent::WRITE, h});
    }
    /**
     * @brief Registers a remote hang-up (RHUP) interest on a file descriptor.
     *
     * `h` will be resumed by `WakeupReadyHandles()` once the peer closes the
     * connection or shuts down its writing side, or the descriptor reports an
     * error (e.g. the write end of a pipe whose read end is closed), on the next
     * loop iteration if that has already happened. Unread data does not resume
     * it. A reader and a writer may wait on the same descriptor at the same time.
     *
     * Only TEPoll, TKqueue and TPoll on Linux report remote hang-ups, see
     * SupportsRemoteHup().
     *
     * @param fd The file descriptor.
     * @param h  The coroutine handle to resume when the remote end closes the connection.
     * @throws std::system_error with std::errc::operation_not_supported on
     *         other backends (TSelect, TPoll outside Linux, TUring, TIOCp).
     */
    void AddRemoteHup(int fd, THandle h) {
        if (!SupportsRemoteHup_) {
            throw std::system_error(std::make_error_code(std::errc::operation_not_supported),
                "remote hang-up is not reported by this poller");
        }
        MaxFd_ = std::max(MaxFd_, fd);
        Changes_.emplace_back(TEvent{fd, TEvent::RHUP, h});
    }
    /**
     * @brief Tells whether the backend reports remote hang-ups.
     *
     * @return True for TEPoll, TKqueue and TPoll on Linux; AddRemoteHup() and
     *         TSocketBase::Monitor() throw on other backends.
     */
    bool SupportsRemoteHup() const {
        return SupportsRemoteHup_;
    }
    /**
     * @brief Removes registered events for a specific file descriptor.
     *
     * Cancels pending registrations and ready callbacks immediately, and queues
     * removal of the descriptor's backend registration. Call on the poller thread.
     *
     * @param fd The file descriptor.
     */
    void RemoveEvent(int fd) {
        QueueRemoval(fd, 0);
    }
    /**
     * @brief Closes @p fd in the next poll iteration.
     *
     * Does what RemoveEvent(int) does, and the next Poll() closes @p fd right after
     * removing its registration, before it waits: an epoll registration would
     * outlive close() while a fork or dup() keeps the file open, and a uring cancel
     * after close() could hit a reused number. ~TPollerBase closes what is still
     * queued. Until then @p fd stays open with whatever it holds, e.g. a listener's
     * address: `co_await Yield()` before binding it again. A loop that closes many
     * descriptors per iteration needs RLIMIT_NOFILE headroom for them.
     *
     * @param type TSockOps::CloseType or TFileOps::CloseType.
     */
    void Close(int fd, int type) {
        assert(type == TEvent::CLOSE_SOCKET || type == TEvent::CLOSE_FILE);
        QueueRemoval(fd, type);
    }
    /**
     * @brief Cancels the wait of a coroutine destroyed while suspended on @p fd.
     *
     * Called by destructors of unfinished awaitables. Drops @p h from ready
     * events immediately and queues removal of the backend registrations that
     * still belong to @p h, so a newer waiter on the same descriptor number
     * keeps its own. Call on the poller thread. Because of this call the
     * poller must outlive every coroutine suspended on a socket awaitable.
     *
     * @param fd The file descriptor passed to AddRead, AddWrite or AddRemoteHup.
     * @param h  The coroutine handle passed with it.
     */
    void RemoveEvent(int fd, THandle h) {
        for (auto& event : ReadyEvents_) {
            if (event.Handle == h) {
                event.Handle = {};
            }
        }
        MaxFd_ = std::max(MaxFd_, fd);
        Changes_.emplace_back(TEvent{fd, TEvent::CANCEL, h});
    }
    /**
     * @brief Former placeholder, does nothing.
     *
     * Destroyed awaitables cancel their own waits with RemoveEvent(int, THandle).
     */
    [[deprecated("does nothing: destroyed awaitables cancel their own waits")]]
    void RemoveEvent(THandle /*h*/) { }
    /**
     * @brief Suspends execution until the specified time.
     *
     * Returns an awaitable object that registers a timer and suspends the current coroutine until the deadline.
     *
     * @param until The time until which to sleep.
     * @return An awaitable sleep object.
     */
    auto Sleep(TTime until) {
        struct TAwaitableSleep {
            TAwaitableSleep(TPollerBase* poller, TTime n)
                : poller(poller)
                , n(n)
            { }
            ~TAwaitableSleep() {
                if (poller) {
                    poller->RemoveTimer(timerId, n);
                }
            }

            TAwaitableSleep(TAwaitableSleep&& other)
                : poller(other.poller)
                , n(other.n)
            {
                other.poller = nullptr;
            }

            TAwaitableSleep(const TAwaitableSleep&) = delete;
            TAwaitableSleep& operator=(const TAwaitableSleep&) = delete;

            bool await_ready() {
                return false;
            }

            void await_suspend(std::coroutine_handle<> h) {
                timerId = poller->AddTimer(n, h);
            }

            void await_resume() { poller = nullptr; }

            TPollerBase* poller;
            TTime n;
            unsigned timerId = 0;
        };

        return TAwaitableSleep{this,until};
    }
    /**
     * @brief Overload of Sleep() accepting a duration.
     *
     * @tparam Rep   The representation type.
     * @tparam Period The period type.
     * @param duration The duration to sleep.
     * @return An awaitable sleep object.
     */
    template<typename Rep, typename Period>
    auto Sleep(std::chrono::duration<Rep,Period> duration) {
        return Sleep(TClock::now() + duration);
    }
    /**
     * @brief Suspends the coroutine until the next event-loop iteration.
     *
     * Equivalent to `Sleep(TTime{})`, which fires on the next `ProcessTimers()` call, that is
     * after the poller has polled once more, without blocking: a timer added while the timers
     * run waits for the next round. Use it to let the sockets, the timers and the other
     * coroutines of the loop run before continuing.
     *
     * @return An awaitable that resumes on the next loop tick.
     */
    auto Yield() {
        return Sleep(TTime{});
    }

    /**
     * @brief Wakes up a coroutine waiting on an event.
     *
     * This method resumes the coroutine associated with the given TEvent (@p change),
     * then checks whether that coroutine has added a new wait for the same file descriptor.
     *
     * @param change The event change containing the file descriptor and coroutine handle.
     */
    void Wakeup(TEvent&& change) {
       /**
        * Wakes up the coroutine associated with the given TEvent `change`, then checks
        * whether that coroutine has added a new wait on the same file descriptor (Fd).
        * We first store the current size of the `Changes_` vector and call `change.Handle.resume()`.
        *
        * If after resuming, the coroutine does NOT add (or match) a wait entry for `change.Fd`,
        * we assume that this descriptor is not in use yet and remove it from the poller
        * by resetting `change.Handle` and appending `change` to `Changes_`.
        *
        * In most cases, `Changes_` grows by exactly one entry after resuming a coroutine
        * (it suspends again on a descriptor), but there are scenarios where it can grow
        * by more than one. For example, one coroutine might launch another coroutine
        * without waiting; that second coroutine suspends on ReadSome/WriteSome, returns
        * control to the first coroutine, which then also suspends on ReadSome/WriteSome.
        * In that chain of calls, multiple new waits can be added before returning here,
        * so `Changes_` can increase by 2 (or potentially more) in a single wake-up cycle.
        */
        // Removed or closed since the event was collected.
        if (!change.Handle || Removing(change.Fd)) {
            return;
        }
        auto index = Changes_.size();
        change.Handle.resume();
        // A removal queued during the resume already removes everything.
        if (change.Fd >= 0 && !Removing(change.Fd)) {
            bool matched = false;
            for (; index < Changes_.size() && !matched; index++) {
                matched = Changes_[index].Match(change);
            }
            if (!matched) {
                change.Handle = {};
                Changes_.emplace_back(std::move(change));
            }
        }
    }
    /**
     * @brief Wakes up all coroutines waiting on ready events.
     *
     * Iterates over the list of ready events and calls @ref Wakeup() on each.
     */
    void WakeupReadyHandles() {
        for (auto&& ev : ReadyEvents_) {
            Wakeup(std::move(ev));
        }
    }
    /**
     * @brief Keeps the exception of a task started with this poller, see TLazyDetachedPolicy.
     *
     * Only the first one: `TLoop::Step()` rethrows it at the end of the step, and that ends the loop.
     */
    void KeepFailure(std::exception_ptr error) noexcept {
        if (!Failure_) {
            Failure_ = std::move(error);
        }
    }
    /// Rethrows the exception kept by KeepFailure(), once.
    void RethrowFailure() {
        if (Failure_) [[unlikely]] {
            std::rethrow_exception(std::exchange(Failure_, nullptr));
        }
    }
    /**
     * @brief Sets the maximum polling duration.
     *
     * @param maxDuration The maximum duration for a poll cycle.
     */
    void SetMaxDuration(std::chrono::milliseconds maxDuration) {
        MaxDuration_ = maxDuration;
        MaxDurationTs_ = GetMaxDuration(MaxDuration_);
    }
    /// Returns the number of scheduled timers.
    auto TimersSize() const {
        return Timers_.size();
    }

protected:
    /**
     * @brief Computes the poll timeout based on scheduled timers.
     *
     * @return A timespec representing the timeout.
     */
    timespec GetTimeout() const {
        return Timers_.empty()
            ? MaxDurationTs_
            : Timers_.top().Deadline == TTime{}
                ? timespec {0, 0}
                : GetTimespec(TClock::now(), Timers_.top().Deadline, MaxDuration_);
    }
    /**
     * @brief Computes a timespec from a duration.
     *
     * @param duration The maximum duration in milliseconds.
     * @return A timespec representing the duration.
     */
    static constexpr timespec GetMaxDuration(std::chrono::milliseconds duration) {
        auto p1 = std::chrono::duration_cast<std::chrono::seconds>(duration);
        auto p2 = std::chrono::duration_cast<std::chrono::nanoseconds>(duration - p1);
        timespec ts;
        ts.tv_sec = p1.count();
        ts.tv_nsec = p2.count();
        return ts;
    }
    /**
     * @brief Resolves an element of Changes_ before the backend applies it.
     *
     * A change queued before the last removal of its descriptor becomes empty (no
     * type bits), except a close. A cancellation by RemoveEvent(int, THandle)
     * becomes a removal of the directions still registered to its handle.
     *
     * @param ev The backend's current registrations for `change.Fd`.
     */
    TEvent Resolve(const TEvent& change, const THandlePair& ev) const {
        assert(&change >= Changes_.data() && &change < Changes_.data() + Changes_.size());
        if (!(change.Type & TEvent::CLOSE) && Removing(change.Fd)
            && &change - Changes_.data() < Removal_[change.Fd])
        {
            return TEvent{change.Fd, 0, {}};
        }
        if (change.Type != TEvent::CANCEL || !change.Handle) {
            return change;
        }
        int type = 0;
        if (ev.Read == change.Handle) {
            type |= TEvent::READ;
        }
        if (ev.Write == change.Handle) {
            type |= TEvent::WRITE;
        }
        if (ev.RHup == change.Handle) {
            type |= TEvent::RHUP;
        }
        return TEvent{change.Fd, type, {}};
    }
    /// Makes every waiter in @p ev ready. For errors and hang-ups, often reported together:
    /// an error that wakes nobody would be reported again on every call.
    void ReadyAll(int fd, const THandlePair& ev) {
        if (ev.Read) {
            ReadyEvents_.emplace_back(TEvent{fd, TEvent::READ, ev.Read});
        }
        if (ev.Write) {
            ReadyEvents_.emplace_back(TEvent{fd, TEvent::WRITE, ev.Write});
        }
        if (ev.RHup) {
            ReadyEvents_.emplace_back(TEvent{fd, TEvent::RHUP, ev.RHup});
        }
    }
    /// Closes the descriptor of a close change and clears the close, so a Poll() that throws and runs again closes it once.
    static void CloseDescriptor(TEvent& change) {
        NDetail::CloseDescriptor(change.Fd, change.Type & TEvent::CLOSE_FILE);
        change.Type &= ~TEvent::CLOSE;
    }
    /// Clears the lists of ready events and pending changes.
    void Reset() {
        for (const auto& change : Changes_) {
            if (change.Fd >= 0 && change.Fd < static_cast<int>(Removal_.size())) {
                Removal_[change.Fd] = -1;
            }
        }
        ReadyEvents_.clear();
        Changes_.clear();
        MaxFd_ = 0;
    }
    /**
     * @brief Processes scheduled timers.
     *
     * Resumes waiting coroutines for timers that have expired. A timer added during the call waits
     * for the next call even if it is due: a coroutine that yields in a loop would keep the poller
     * from polling otherwise (issue #244). The method tracks whether a timer was fired by comparing
     * its ID to LastFiredTimer_.
     */
    void ProcessTimers() {
        auto now = TClock::now();
        const unsigned firstNew = TimerId_;
        bool first = true;
        unsigned prevId = 0;

        while (!Timers_.empty()&&Timers_.top().Deadline <= now) {
            TTimer timer = Timers_.top(); Timers_.pop();

            // Added in this round, wrap-safe. Not a stop at the first one: a Yield() timer sorts
            // first and would keep the due timers below it waiting. Its removal marker goes with it.
            if (timer.Id - firstNew < TimerId_ - firstNew) {
                NewTimers_.push_back(timer);
                continue;
            }

            if ((first || prevId != timer.Id) && timer.Handle) { // skip removed timers
                LastFiredTimer_ = timer.Id;
                timer.Handle.resume();
            }

            first = false;
            prevId = timer.Id;
        }

        for (const auto& timer : NewTimers_) {
            Timers_.push(timer);
        }
        NewTimers_.clear();
        LastTimersProcessTime_ = now;
    }

    int MaxFd_ = 0; ///< Highest file descriptor in use.
    bool SupportsRemoteHup_ = false; ///< Set by the constructors of backends that report remote hang-ups.
    std::vector<TEvent> Changes_; ///< Pending changes (registered events).
    std::vector<TEvent> ReadyEvents_; ///< Events ready to wake up their coroutines.
    unsigned TimerId_ = 0; ///< Counter for generating unique timer IDs.
    std::priority_queue<TTimer> Timers_; ///< Priority queue for scheduled timers.
    std::vector<TTimer> NewTimers_; ///< Due timers added during ProcessTimers(), put back at its end.
    TTime LastTimersProcessTime_; ///< Last time timers were processed.
    unsigned LastFiredTimer_ = (unsigned)(-1); ///< ID of the last fired timer.
    std::chrono::milliseconds MaxDuration_ = std::chrono::milliseconds(100); ///< Maximum poll duration.
    timespec MaxDurationTs_ = GetMaxDuration(MaxDuration_); ///< Max duration represented as timespec.

private:
    void QueueRemoval(int fd, int close) {
        assert(fd >= 0);
        MaxFd_ = std::max(MaxFd_, fd);
        if (fd >= static_cast<int>(Removal_.size())) {
            Removal_.resize(fd + 1, -1);
        }
        Removal_[fd] = static_cast<int>(Changes_.size());
        Changes_.emplace_back(TEvent{fd, TEvent::READ|TEvent::WRITE|TEvent::RHUP|close, {}});
    }
    bool Removing(int fd) const {
        return fd >= 0 && fd < static_cast<int>(Removal_.size()) && Removal_[fd] >= 0;
    }

    std::vector<int> Removal_; ///< Per descriptor: index in Changes_ of its last removal in this batch, or -1.
    std::exception_ptr Failure_; ///< Kept by KeepFailure() until RethrowFailure().
};

} // namespace NNet
