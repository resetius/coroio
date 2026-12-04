#pragma once

#ifndef _WIN32

#include "loop_thread.hpp"

#include <exception>

namespace NNet {

template<typename TPoller>
class TLoopPool {
public:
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

    void Start() {
        for (auto& thread : Threads_) {
            thread->Start();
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
     * @throws The exception of the lowest-numbered loop that failed, after all loops are joined;
     *         the exceptions of the other loops are dropped.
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

    void Submit(TFuture<void, TLazyDetachedPolicy>&& task) {
        Threads_[NextThread_]->Submit(std::move(task));
        NextThread_ = (NextThread_ + 1) % Threads_.size();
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
    std::vector<std::unique_ptr<TLoopThread<TPoller>>> Threads_;
    size_t NextThread_ = 0;
};

} // namespace NNet

#endif // _WIN32
