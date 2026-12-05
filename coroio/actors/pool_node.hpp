#pragma once

#ifndef _WIN32

#include "node.hpp"

#include <coroio/loop_pool.hpp>

#include <atomic>
#include <cassert>
#include <coroutine>
#include <functional>
#include <thread>

namespace NNet {
namespace NActors {

/// The producer lock of `TPoolNode`, held for one frame. A typed send holds it while it builds the
/// message from its arguments, sizes and serializes it: send large payloads as blobs of a type with a
/// payload writer (`TMessagesFactory::RegisterPayloadWriter`), which the writer fills outside the lock.
// Not std::mutex: glibc's lock and unlock cost 100 instructions per frame on the rpi5 (callgrind,
// 0 B ping with --threads 1), this one about 10. A waiter spins and yields its thread, never sleeps:
// a holder preempted inside a frame keeps its waiters spinning until it runs again. Fine for short
// holds: qdbd does not send to nodes from outside the pool, and its chunks go as blobs via TPoolNode::Send.
class TFrameLock {
public:
    void lock() noexcept {
        if (!Locked_.exchange(true, std::memory_order_acquire)) [[likely]] {
            return;
        }
        Wait();
    }

    void unlock() noexcept {
        Locked_.store(false, std::memory_order_release);
    }

private:
    // Out of line, so that lock() inlines: with the loop in it g++ 15 called it, about 20 instructions
    // per frame with the atomic instead of 10 (rpi5, callgrind, 0 B ping with --threads 1)
    [[gnu::noinline]] void Wait() noexcept {
        do {
            while (Locked_.load(std::memory_order_relaxed)) {
                std::this_thread::yield();
            }
        } while (Locked_.exchange(true, std::memory_order_acquire));
    }

    std::atomic<bool> Locked_ = false;
};

/// How `Drain` wakes the writer of a `TPoolNode`: on its home loop at once, from another thread by a
/// post to the home loop.
template<typename TPoller>
class TPoolWake {
public:
    TPoolWake(TLoopPool<TPoller>& pool, size_t home)
        : Pool_(pool)
        , Home_(home)
    { }

    /// See `TDirectWake::Schedule`. Any thread.
    bool Schedule() noexcept {
        return !Scheduled_.exchange(true, std::memory_order_acq_rel);
    }

    /// See `TDirectWake::Idle`. Under the lock: a producer that commits later finds the flag clear in its Drain.
    void Idle() noexcept {
        Scheduled_.store(false, std::memory_order_release);
    }

    /// Not from a thread started after the home loop has been joined: it may get the id of the loop's
    /// thread and would run the writer off the loop.
    void Wake(std::coroutine_handle<> writer) {
        if (Pool_.OnThisThread(Home_)) {
            writer.resume();
        } else {
            Pool_.Post(Home_, writer);
        }
    }

private:
    TLoopPool<TPoller>& Pool_;
    const size_t Home_;
    // Set while the writer runs or is woken; clear while it waits for Drain
    std::atomic<bool> Scheduled_ = false;
};

/**
 * @brief `INode` of a `TLoopPool`: any thread writes frames, and the socket is written on one loop of the pool.
 *
 * A `TBasicNode` whose producer side is under `ProducerLock()` and whose writer runs on the home loop of
 * the node. `Drain` (any thread) wakes the writer: on the home loop it runs at once, from another thread
 * it is posted to the home loop.
 *
 * @code
 * TLoopPool<TDefaultPoller> pool(3);
 * TResolver resolver(pool.Poller(1));
 * auto& poller = pool.Poller(1);
 * auto node = std::make_unique<TPoolNode<TDefaultPoller>>(pool, 1, factory, resolver,
 *     [&poller](const TAddress& addr) { return TDefaultPoller::TSocket(poller, addr.Domain()); },
 *     THostPort("host", 9002));
 * pool.Start();
 * ...
 * pool.Stop();
 * pool.Join();
 * // the node is destroyed here, before the resolver and the pool
 * @endcode
 *
 * @note Construct the node before the home loop starts and destroy it after the pool has stopped and
 *       joined: both touch the poller of the home loop. `resolver` and the sockets of `socketFactory`
 *       must belong to the poller of the home loop.
 */
template<typename TPoller>
class TPoolNode final : public TBasicNode<TPoller, TFrameLock, TPoolWake<TPoller>> {
public:
    using TSocket = typename TPoller::TSocket;

    /**
     * @param pool          The pool; the node writes on its loop `home`.
     * @param home          The index of the home loop in `pool`.
     * @param factory       Serializes messages to their Far (wire) form; read by `Send`, under the lock.
     * @param resolver      DNS resolver on the home loop.
     * @param socketFactory Creates a socket on the home loop given a resolved `TAddress`.
     * @param hostPort      Remote host and port to connect to.
     */
    TPoolNode(TLoopPool<TPoller>& pool, size_t home, TMessagesFactory& factory, TResolver& resolver,
        const std::function<TSocket(const TAddress&)>& socketFactory, const THostPort& hostPort)
        : TBasicNode<TPoller, TFrameLock, TPoolWake<TPoller>>(pool.Poller(home), factory, resolver, socketFactory, hostPort, pool, home)
    { }

    /// The lock of the producer side, held across `Offset`, `Acquire` and `Commit` of one frame: by
    /// `TFrames::Begin`, or by a `std::lock_guard` around one `SerializeFarInplace`. Call neither `Send`
    /// nor `Drain` while holding it: on the home loop `Drain` runs the writer at once, which then waits
    /// for this lock forever.
    TFrameLock& ProducerLock() {
        return this->Lock_;
    }

    /**
     * @brief Writes whole frames into the node as an `IOutputStream`, e.g. for `SerializeFarInplace`.
     *
     * `Begin` takes `ProducerLock()` for a frame, and its `Commit` releases it. A writer that throws
     * before `Commit` leaves the lock taken: `Release()` and the destructor give it back, and the next
     * frame reuses the bytes of the uncommitted one. One stream per thread.
     */
    class TFrames final : public IOutputStream {
    public:
        TFrames() = default;

        ~TFrames() {
            Release();
        }

        TFrames(const TFrames&) = delete;
        TFrames& operator=(const TFrames&) = delete;

        /// Starts a frame into `node` and takes its lock. The previous frame was committed or
        /// released (`SendFar` releases a frame that throws, see `AbandonRemoteStream`).
        void Begin(TPoolNode& node) {
            assert(!Locked_ && "the previous frame holds the lock");
            Node_ = &node;
            Node_->Lock_.lock();
            Locked_ = true;
        }

        std::span<char> Acquire(size_t size) override {
            assert(Locked_ && "Begin starts a frame");
            return Node_->Acquire(size);
        }

        void Commit(size_t size) override {
            Node_->Commit(size);
            Locked_ = false;
            Node_->Lock_.unlock();
        }

        uint64_t Offset() const override {
            assert(Locked_ && "Begin starts a frame");
            return Node_->Offset();
        }

        /// Gives back the lock if a frame holds it
        void Release() {
            if (Locked_) {
                Locked_ = false;
                Node_->Lock_.unlock();
            }
        }

    private:
        TPoolNode* Node_ = nullptr;
        bool Locked_ = false;
    };
};

} // namespace NActors
} // namespace NNet

#endif // _WIN32
