#pragma once

#ifndef _WIN32

#include "node.hpp"
#include "output_buffer.hpp"

#include <coroio/loop_pool.hpp>

#include <atomic>
#include <cassert>
#include <chrono>
#include <coroutine>
#include <functional>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

namespace NNet {
namespace NActors {

/// The producer lock of `TPoolNode`, held for one frame. A typed send holds it while it builds the
/// message from its arguments, sizes and serializes it: send large payloads as blobs of a type with a
/// payload writer (`TMessagesFactory::RegisterPayloadWriter`), which the writer fills outside the lock.
// Not std::mutex: glibc's lock and unlock cost 100 instructions per frame on the rpi5 (callgrind,
// 0 B ping with --threads 1), this one about 10. A waiter spins and yields its thread, never sleeps:
// a holder preempted inside a frame keeps its waiters spinning until it runs again. Fine for short
// holds; to be measured with Q3, where threads outside the pool send too.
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

/**
 * @brief `INode` of a `TLoopPool`: any thread writes frames, and the socket is written on one loop of the pool.
 *
 * The node has two sides:
 *
 * - **Producer side** — any thread, under `ProducerLock()`. `Send` takes the lock itself; a writer of
 *   one frame (`SerializeFarInplace`) holds it across `Offset`, `Acquire` and `Commit`. Frames go
 *   into one growing buffer, as with `TNode`.
 * - **Writer** — a coroutine on the home loop of the node. It connects, takes all committed frames at
 *   once (two buffers swap under the lock), writes the deferred payloads into their frames and the
 *   bytes to the socket, and looks again. It sleeps when there is nothing to write.
 *
 * `Drain` (any thread) wakes the writer: on the home loop it runs at once, from another thread it is
 * posted to the home loop. Like `TNode`, the node connects at the first `StartConnect` or `Drain`,
 * and committed frames go out with the next write.
 *
 * The byte stream is the one `TNode` writes: reconnects with a 1 s back-off, a failed write drops the
 * frames being written, and a reconnected stream starts with a filler frame once a frame with
 * `PayloadAlignment` has been written (see `WriteFiller`).
 *
 * `Send` defers the serialization of a Near object of a type registered with
 * `TMessagesFactory::RegisterPayloadWriter`: it frames the object with a hole for its payload, and
 * the writer fills the hole with `SerializeTo` on the home loop and destroys the object there.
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
class TPoolNode final : public INode {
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
        : Pool_(pool)
        , Home_(home)
        , Poller_(pool.Poller(home))
        , Factory_(factory)
        , Resolver_(resolver)
        , SocketFactory_(socketFactory)
        , HostPort_(hostPort)
        , Writer_(Write())
    { }

    /// Destroys the writer first: a pending write reads `Sending_` and a pending connect uses
    /// `Socket_`, see `~TNode`.
    ~TPoolNode() {
        Writer_ = TFuture<void>();
    }

    TPoolNode(const TPoolNode&) = delete;
    TPoolNode& operator=(const TPoolNode&) = delete;

    /// The lock of the producer side, held across `Offset`, `Acquire` and `Commit` of one frame: by
    /// `TFrames`, or by a `std::lock_guard` around one `SerializeFarInplace`. Call neither `Send` nor
    /// `Drain` while holding it: on the home loop `Drain` runs the writer at once, which then waits for
    /// this lock forever.
    TFrameLock& ProducerLock() {
        return Lock_;
    }

    /**
     * @brief Writes whole frames into the node as an `IOutputStream`, e.g. for `SerializeFarInplace`.
     *
     * The first call of a frame takes `ProducerLock()`, unless `Begin` took it, and its `Commit` releases
     * it. A writer that throws before `Commit` leaves the lock taken: `Release()` and the destructor give
     * it back, and the next `Acquire` reuses the bytes of the uncommitted frame. One stream per thread.
     */
    class TFrames final : public IOutputStream {
    public:
        TFrames() = default;

        explicit TFrames(TPoolNode& node)
            : Node_(&node)
        { }

        ~TFrames() {
            Release();
        }

        TFrames(const TFrames&) = delete;
        TFrames& operator=(const TFrames&) = delete;

        /// Starts a frame into `node` and takes its lock now. The previous frame was committed or
        /// released (`SendFar` releases a frame that throws, see `AbandonRemoteStream`).
        void Begin(TPoolNode& node) {
            assert(!Locked_ && "the previous frame holds the lock");
            Node_ = &node;
            Node_->Lock_.lock();
            Locked_ = true;
        }

        std::span<char> Acquire(size_t size) override {
            if (!Locked_) [[unlikely]] {
                return LockAndAcquire(size);
            }
            return Node_->Acquire(size);
        }

        void Commit(size_t size) override {
            Node_->Commit(size);
            Locked_ = false;
            Node_->Lock_.unlock();
        }

        uint64_t Offset() const override {
            if (!Locked_) [[unlikely]] {
                Lock();
            }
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
        void Lock() const {
            Node_->Lock_.lock();
            Locked_ = true;
        }

        // Out of line and a tail call, so that Acquire after Begin stays a leaf: with the lock inside,
        // g++ 15 gave it a stack frame, 29 instructions per frame instead of 14 (rpi5, callgrind, 0 B ping
        // with --threads 1)
        [[gnu::noinline]] std::span<char> LockAndAcquire(size_t size) {
            Lock();
            return Node_->Acquire(size);
        }

        TPoolNode* Node_ = nullptr;
        mutable bool Locked_ = false;
    };

    void Send(TEnvelope&& envelope) override {
        std::lock_guard guard(Lock_);
        FrameEnvelope(*this, Factory_, std::move(envelope), Committed_, &Deferred_);
    }

    std::span<char> Acquire(size_t size) override {
        Output_.Reserve(Committed_, Committed_ + size);
        const std::span<char> buf(Output_.Data() + Committed_, size);
        PoisonAcquired(buf);
        return buf;
    }

    void Commit(size_t size) override {
        Committed_ += size;
    }

    uint64_t Offset() const override {
        // Only writers of aligned frames ask for the offset, so the unaligned path stays as is
        WroteAligned_ = true;
        return SentBytes_ + Committed_;
    }

    /// Any thread. The writer connects before it looks for frames.
    void StartConnect() override {
        Drain();
    }

    /// Any thread that existed while the home loop ran, not under `ProducerLock()`. Not from a thread
    /// started after the home loop has been joined: it may get the id of the loop's thread and would
    /// run the writer off the loop.
    void Drain() override {
        // One wake per sleep of the writer, see Write
        if (Scheduled_.exchange(true, std::memory_order_acq_rel)) {
            return;
        }
        if (Pool_.OnThisThread(Home_)) {
            Writer_.raw().resume();
        } else {
            Pool_.Post(Home_, Writer_.raw());
        }
    }

    THostPort GetHostPort() const override {
        return HostPort_;
    }

private:
    // Home loop. Starts in the constructor and sleeps until the first StartConnect or Drain.
    // Drain resumes each of its waits exactly once.
    TFuture<void> Write() {
        co_await std::suspend_always{};
        TYieldClock yieldClock;
        while (true) {
            // Catches everything: Drain resumes the writer without checking done(), so it must not end
            try {
                if (!Connected_) {
                    uint64_t offset = 0;
                    {
                        std::lock_guard guard(Lock_);
                        // Without aligned frames the new stream starts at 0 with no filler, as with TNode
                        if (!WroteAligned_) {
                            SentBytes_ = 0;
                        }
                        offset = SentBytes_;
                    }
                    co_await ConnectNode(Poller_, Resolver_, SocketFactory_, HostPort_, Socket_, offset);
                    Connected_ = true;
                }
                size_t size = 0;
                {
                    std::lock_guard guard(Lock_);
                    size = std::exchange(Committed_, 0);
                    if (size == 0) {
                        // Under the lock: a producer that commits later finds the flag clear in its Drain
                        Scheduled_.store(false, std::memory_order_release);
                    } else {
                        Sending_.Swap(Output_);
                        SendingDeferred_.swap(Deferred_);
                        // Counted before the write: a failed write drops these frames, as in TNode
                        SentBytes_ += size;
                    }
                }
                if (size == 0) {
                    // The loop runs its other coroutines while the writer waits for a Drain
                    co_await std::suspend_always{};
                    yieldClock.Restart();
                    continue;
                }
                WritePayloads(Sending_.Data(), SendingDeferred_);
                co_await TByteWriter(Socket_).Write(Sending_.Data(), size);
                // A write that does not block does not suspend: without this producers on other loops would
                // keep this loop from its other coroutines. Yield() lets the poller poll first, also when the
                // timers resumed the writer: ProcessTimers keeps a timer added in its round for the next (#244).
                if (yieldClock.Due()) {
                    co_await Poller_.Yield();
                    yieldClock.Restart();
                }
            } catch (...) {
                NDetail::PrintFailure("TPoolNode", "draining", std::current_exception());
                Connected_ = false;
            }
        }
    }

    TLoopPool<TPoller>& Pool_;
    const size_t Home_;
    TPoller& Poller_;
    TMessagesFactory& Factory_;
    TResolver& Resolver_;
    std::function<TSocket(TAddress&)> SocketFactory_;
    THostPort HostPort_;

    // Set while the writer runs or is woken; clear while it waits for Drain
    std::atomic<bool> Scheduled_ = false;

    // Producer side, under Lock_
    TFrameLock Lock_;
    // Not zero-filled: every byte below Committed_ is written before it is sent, the payload holes by the writer
    TOutputBuffer Output_;
    size_t Committed_ = 0;
    std::vector<TDeferredPayload> Deferred_;
    // Frame bytes handed to sockets, without the filler, see TNode::SentBytes
    uint64_t SentBytes_ = 0;
    // Set by Offset(): from then on a reconnect keeps SentBytes_ and writes a filler
    mutable bool WroteAligned_ = false;

    // Writer side, home loop only
    bool Connected_ = false;
    TSocket Socket_;
    TOutputBuffer Sending_;
    std::vector<TDeferredPayload> SendingDeferred_;
    // Last: it starts in the constructor and is destroyed first
    TFuture<void> Writer_;
};

} // namespace NActors
} // namespace NNet

#endif // _WIN32
