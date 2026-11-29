#pragma once

#ifndef _WIN32

#include "loop_thread.hpp"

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

    void Start() {
        for (auto& thread : Threads_) {
            thread->Start();
        }
    }

    void Submit(TFuture<void, TLazyDetachedPolicy>&& task) {
        Threads_[NextThread_]->Submit(std::move(task));
        NextThread_ = (NextThread_ + 1) % Threads_.size();
    }

private:
    std::vector<std::unique_ptr<TLoopThread<TPoller>>> Threads_;
    size_t NextThread_ = 0;
};

} // namespace NNet

#endif // _WIN32
