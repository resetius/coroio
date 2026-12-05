#pragma once

#include "actor.hpp"
#include "envelope_reader.hpp"
#include "messages_factory.hpp"
#include "output_buffer.hpp"

#include <coroio/address.hpp>
#include <coroio/dns/resolver.hpp>
#include <coroio/print_failure.hpp>
#include <coroio/sockutils.hpp>

#include <chrono>
#include <coroutine>
#include <cstdio>
#include <cstring>
#include <functional>
#include <iostream>
#include <mutex>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

// winbase.h defines Yield() as a macro, which would empty Poller_.Yield() in the writer
#ifdef Yield
#undef Yield
#endif

namespace NNet {
namespace NActors {

/**
 * @brief Interface for a remote node connection in the actor transport layer.
 *
 * Extends `IOutputStream` with the ability to enqueue serialized messages,
 * initiate/maintain a TCP connection, and flush the outbound buffer.
 * `TActorSystem` holds one `INode` per remote host:port pair.
 */
class INode : public IOutputStream {
public:
    virtual ~INode() = default;
    /// Serializes `envelope` and appends it to the outbound buffer.
    virtual void Send(TEnvelope&& envelope) = 0;
    /// Initiates an async TCP connection if not already connected or connecting.
    virtual void StartConnect() = 0;
    /// Calls `StartConnect()` then asynchronously writes all buffered bytes to the socket.
    virtual void Drain() = 0;
    /// Returns the remote host:port this node connects to.
    virtual THostPort GetHostPort() const = 0;
};

/// A payload that the writer of a node puts into its frame before the frame goes to the socket,
/// at `Offset` of the buffer of the frames (see `TMessagesFactory::RegisterPayloadWriter`).
struct TDeferredPayload {
    size_t Offset = 0;
    uint32_t Size = 0;
    // Taken when the frame is framed: the writer does not read the factory
    TMessagesFactory::TPayloadWrite Write = nullptr;
    TBlob Blob;
};

/**
 * @brief Frames `envelope` into `stream`; the payload of a Near object of a type with a payload
 *        writer is left to `deferred`.
 *
 * The frame keeps its place among the frames around it, with a hole for the payload that
 * `WritePayloads` fills later. All other payloads are serialized here.
 *
 * @param position The offset of the next `Acquire` of `stream` in the buffer of its frames.
 * @throws std::invalid_argument if the message id overlaps the padding bits of `THeader::MessageId`,
 *         and what sizing or serializing the payload throws; nothing is committed then.
 */
template<typename TStream>
void FrameEnvelope(TStream& stream, TMessagesFactory& factory, TEnvelope&& envelope, size_t position, std::vector<TDeferredPayload>& deferred) {
    // Empty blobs skip the factory and its compile-time check of the id
    if (envelope.MessageId > MaxMessageId) [[unlikely]] {
        throw std::invalid_argument("message id " + std::to_string(envelope.MessageId)
            + " overlaps the padding bits of THeader::MessageId");
    }
    auto blob = std::move(envelope.Blob);
    uint32_t padding = 0;
    uint32_t payload = 0;
    const TMessagesFactory::TPayloadWriter* writer = nullptr;
    if (blob.Size > 0) {
        if (blob.Type == TBlob::PointerType::Near) {
            writer = factory.PayloadWriter(envelope.MessageId);
        }
        if (writer) {
            // Sized here: an invalid object throws to the sender, as one serialized here would
            payload = writer->Size(blob);
        } else {
            // TODO: a blob already in Far form (a received non-POD message Forward-ed to another
            // node) is serialized again as if it held a T object; pass such blobs through as bytes.
            blob = factory.SerializeFar(envelope.MessageId, std::move(blob));
            payload = blob.Size;
        }
        const size_t alignment = factory.PayloadAlignment(envelope.MessageId);
        if (alignment > 1) {
            padding = PayloadPadding(stream.Offset(), alignment);
        }
    }
    THeader data{
        .Sender = envelope.Sender,
        .Recipient = envelope.Recipient,
        .MessageId = envelope.MessageId | (padding << HeaderPaddingShift),
        .Size = payload
    };
    const size_t size = sizeof(data) + padding + payload;
    auto buf = stream.Acquire(size);
    std::memcpy(buf.data(), &data, sizeof(data));
    std::memset(buf.data() + sizeof(data), 0, padding);
    if (writer) {
        deferred.push_back(TDeferredPayload{
            .Offset = position + sizeof(data) + padding,
            .Size = payload,
            .Write = writer->Write,
            .Blob = std::move(blob),
        });
    } else if (payload > 0) {
        std::memcpy(buf.data() + sizeof(data) + padding, blob.Data.get(), payload);
    }
    stream.Commit(size);
}

/// Writes the payloads of `deferred` into their holes in `data`, the buffer of their frames,
/// and destroys their objects.
inline void WritePayloads(char* data, std::vector<TDeferredPayload>& deferred) noexcept {
    for (const auto& payload : deferred) {
        payload.Write(payload.Blob, std::span<char>(data + payload.Offset, payload.Size));
    }
    deferred.clear();
}

/**
 * @brief When a coroutine whose reads or writes do not block lets its loop poll: after 1 ms of work.
 *
 * Such a coroutine does not suspend, and the other coroutines of its loop would wait for it. A poll
 * round costs ~12 us on the Mac (kevent), so about 1%. A count of bytes does not bound the time:
 * 2 MiB of 24-byte frames at 3.2M msg/s went 27 ms without a poll, and 256 KiB frames lost 8%.
 */
class TYieldClock {
public:
    /// True once 1 ms has passed since the last `Restart`
    bool Due() const {
        return TClock::now() - Last_ >= std::chrono::milliseconds(1);
    }

    /// After a turn of the poller: a `Yield()`, or a wait of the coroutine
    void Restart() {
        Last_ = TClock::now();
    }

private:
    TTime Last_ = TClock::now();
};

/**
 * @brief Connects `socket` to `hostPort` and writes the filler frame of `offset` (see `WriteFiller`),
 *        trying again after a 1 s back-off until it succeeds.
 *
 * `socket` gets a new socket from `socketFactory` for every attempt.
 */
template<typename TPoller>
TFuture<void> ConnectNode(TPoller& poller, TResolver& resolver, const std::function<typename TPoller::TSocket(TAddress&)>& socketFactory,
    THostPort& hostPort, typename TPoller::TSocket& socket, uint64_t offset)
{
    // printf: the loops of a pool connect at once, and operator<< on one stream from two threads is a data race in libc++
    std::printf("Connecting to %s\n", hostPort.ToString().c_str());
    while (true) {
        try {
            TAddress addr = co_await hostPort.Resolve(resolver);
            socket = socketFactory(addr);
            // Small messages (acks) must not wait for Nagle and delayed ACK.
            socket.SetNoDelay();
            co_await socket.Connect(addr);
            char filler[MaxFillerSize];
            if (const size_t size = WriteFiller(filler, offset)) {
                co_await TByteWriter(socket).Write(filler, size);
            }
            std::printf("Connected to %s\n", hostPort.ToString().c_str());
            co_return;
        } catch (...) {
            // Also a non-std exception, e.g. of the socket factory: it waits for the back-off too, or
            // the writer of the node would retry it at once
            NDetail::PrintFailure("ConnectNode", ("connecting to " + hostPort.ToString()).c_str(), std::current_exception());
        }
        co_await poller.Sleep(std::chrono::milliseconds(1000));
    }
}

/// The producer lock of a `TNode`: the single-thread engine is its only producer.
struct TNoLock {
    void lock() noexcept {
    }

    void unlock() noexcept {
    }
};

/// How `Drain` wakes the writer of a `TNode`: at once, on the thread of the single-thread engine.
class TDirectWake {
public:
    /// True if the writer waits for a wake, which the caller then gives with `Wake`
    bool Schedule() noexcept {
        return !std::exchange(Scheduled_, true);
    }

    /// The writer has found nothing to write, under the producer lock, and is about to wait
    void Idle() noexcept {
        Scheduled_ = false;
    }

    void Wake(std::coroutine_handle<> writer) {
        writer.resume();
    }

private:
    bool Scheduled_ = false;
};

/**
 * @brief `INode` of an actor engine: producers write frames, and a writer coroutine writes the socket.
 *
 * The node has two sides:
 *
 * - **Producer side** — under `TLock`. `Send` takes the lock itself; a writer of one frame
 *   (`SerializeFarInplace`) holds it across `Offset`, `Acquire` and `Commit`. Frames go into one
 *   growing buffer.
 * - **Writer** — a coroutine on `poller`. It connects, takes all committed frames at once (two buffers
 *   swap under the lock), writes the deferred payloads into their frames and the bytes to the socket,
 *   and looks again. It waits for `Drain` when there is nothing to write.
 *
 * `Drain` wakes the writer through `TWake`, unless it runs or is woken already. The node connects at
 * the first `StartConnect` or `Drain`, and committed frames go out with the next write. It reconnects
 * with a 1 s back-off; a failed write drops the frames being written; once a frame with
 * `PayloadAlignment` has been written, a reconnected stream starts with a filler frame (see `WriteFiller`),
 * and before that it starts at offset 0.
 *
 * `Send` defers the serialization of a Near object of a type registered with
 * `TMessagesFactory::RegisterPayloadWriter`: it frames the object with a hole for its payload, and the
 * writer fills the hole with `SerializeTo` and destroys the object. All other payloads are serialized
 * in `Send`. The buffers grow without zero-filling (`TOutputBuffer`): every byte of a frame is written
 * before it is sent.
 *
 * `TNode` is the node of the single-thread engine (`TActorSystem`), `TPoolNode` the one of a `TLoopPool`.
 *
 * @tparam TLock BasicLockable guarding the producer side.
 * @tparam TWake How `Drain` wakes the writer, see `TDirectWake`.
 */
template<typename TPoller, typename TLock, typename TWake>
class TBasicNode : public INode {
public:
    using TSocket = typename TPoller::TSocket;

    /// Destroys the writer first: a pending write reads `Sending_` and a pending connect uses `Socket_`,
    /// and on io_uring the kernel keeps reading them until the coroutine's destructor has cancelled
    /// the operation. This must not depend on the member declaration order.
    ~TBasicNode() {
        Writer_ = TFuture<void>();
    }

    TBasicNode(const TBasicNode&) = delete;
    TBasicNode& operator=(const TBasicNode&) = delete;

    void Send(TEnvelope&& envelope) override {
        std::lock_guard guard(Lock_);
        FrameEnvelope(*this, Factory_, std::move(envelope), Committed_, Deferred_);
    }

    // Final, here and in Commit and Offset: FrameEnvelope gets *this as a TBasicNode, and without it
    // the three calls of each untyped Send are virtual (3 more indirect calls with clang 21, #330)
    std::span<char> Acquire(size_t size) final {
        Output_.Reserve(Committed_, Committed_ + size);
        const std::span<char> buf(Output_.Data() + Committed_, size);
        PoisonAcquired(buf);
        return buf;
    }

    void Commit(size_t size) final {
        Committed_ += size;
    }

    uint64_t Offset() const final {
        // Only writers of aligned frames ask for the offset, so the unaligned path stays as is
        WroteAligned_ = true;
        return SentBytes_ + Committed_;
    }

    /// The writer connects before it looks for frames
    void StartConnect() override {
        Drain();
    }

    /// Not under the producer lock: the writer may run at once and take it
    void Drain() override {
        if (Wake_.Schedule()) {
            Wake_.Wake(Writer_.raw());
        }
    }

    THostPort GetHostPort() const override {
        return HostPort_;
    }

protected:
    /**
     * @param poller        Poller of the writer.
     * @param factory       Serializes messages to their Far (wire) form; read by `Send`, under the lock.
     * @param resolver      DNS resolver on `poller`.
     * @param socketFactory Creates a socket on `poller` given a resolved `TAddress`.
     * @param hostPort      Remote host and port to connect to.
     * @param wakeArgs      Construct the `TWake`.
     */
    template<typename... TWakeArgs>
    TBasicNode(TPoller& poller, TMessagesFactory& factory, TResolver& resolver,
        const std::function<TSocket(const TAddress&)>& socketFactory, const THostPort& hostPort, TWakeArgs&&... wakeArgs)
        : Poller_(poller)
        , Factory_(factory)
        , Resolver_(resolver)
        , SocketFactory_(socketFactory)
        , HostPort_(hostPort)
        , Wake_(std::forward<TWakeArgs>(wakeArgs)...)
        , Writer_(Write())
    { }

private:
    // Starts in the constructor and waits until the first StartConnect or Drain; Drain resumes each of
    // its waits exactly once.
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
                        // Without aligned frames the new stream starts at 0 with no filler, as before PayloadAlignment
                        if (!WroteAligned_) {
                            SentBytes_ = 0;
                        }
                        offset = SentBytes_;
                    }
                    // The queued frames are padded for the old stream offset: the filler gives them the
                    // same offsets mod MaxPayloadAlignment in the new stream, and they stay as is
                    co_await ConnectNode(Poller_, Resolver_, SocketFactory_, HostPort_, Socket_, offset);
                    Connected_ = true;
                }
                size_t size = 0;
                {
                    std::lock_guard guard(Lock_);
                    size = std::exchange(Committed_, 0);
                    if (size == 0) {
                        // Under the lock: a producer that commits later finds the writer idle in its Drain
                        Wake_.Idle();
                    } else {
                        Sending_.Swap(Output_);
                        SendingDeferred_.swap(Deferred_);
                        // Counted before the write: a failed write drops these frames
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
                // On one thread (TNode) no producer commits while the writer writes, so the clock protects
                // nothing there; it costs ~2.4 Ir per message (rpi5, io0 0 B), too little for a policy.
                if (yieldClock.Due()) {
                    co_await Poller_.Yield();
                    yieldClock.Restart();
                }
            } catch (...) {
                // Not even the message may leave the loop (it allocates): Drain would resume an ended writer
                try {
                    NDetail::PrintFailure("node", ("writing to " + HostPort_.ToString()).c_str(), std::current_exception());
                } catch (...) {
                }
                Connected_ = false;
            }
        }
    }

    TPoller& Poller_;
    TMessagesFactory& Factory_;
    TResolver& Resolver_;
    std::function<TSocket(TAddress&)> SocketFactory_;
    THostPort HostPort_;

    // Before the lock and the frames: the flag of a pool node shares the line that a producer has just
    // held for its frame, so a Drain from another loop does not take the line of the writer (#330)
    TWake Wake_;

protected:
    // Producer side
    TLock Lock_;

private:
    // Producer side, under Lock_
    // Not zero-filled: every byte below Committed_ is written before it is sent, the payload holes by the writer
    TOutputBuffer Output_;
    size_t Committed_ = 0;
    std::vector<TDeferredPayload> Deferred_;
    // Frame bytes handed to sockets, without the filler; congruent to the stream offset of Output_ mod
    // MaxPayloadAlignment, also after a reconnect (see the filler in Write)
    uint64_t SentBytes_ = 0;
    // Set by Offset(): from then on a reconnect keeps SentBytes_ and writes a filler
    mutable bool WroteAligned_ = false;

    // Writer side, on poller only
    bool Connected_ = false;
    TSocket Socket_;
    TOutputBuffer Sending_;
    std::vector<TDeferredPayload> SendingDeferred_;
    // Last: it starts in the constructor and is destroyed first
    TFuture<void> Writer_;
};

/**
 * @brief The node of the single-thread engine (`TActorSystem`): a `TBasicNode` on one loop.
 *
 * The thread of that loop is its only producer, so the producer side takes no lock, and `Drain`
 * runs the writer at once.
 *
 * @code
 * TActorSystem sys(&loop.Poller(), 1);
 * sys.AddNode(2, std::make_unique<TNode<TDefaultPoller>>(loop.Poller(), factory, resolver,
 *     [&](const TAddress& addr) { return TDefaultPoller::TSocket(loop.Poller(), addr.Domain()); },
 *     THostPort("host", 9002)));
 * @endcode
 *
 * @tparam TPoller Poller type (e.g. `TDefaultPoller`); determines the socket type.
 */
template<typename TPoller>
class TNode final : public TBasicNode<TPoller, TNoLock, TDirectWake> {
public:
    using TSocket = typename TPoller::TSocket;

    /**
     * @brief Constructs a TNode but does not connect immediately.
     *
     * Call `StartConnect()` or `Drain()` to initiate the connection.
     *
     * @param poller        Poller used for async I/O and sleep.
     * @param factory       Factory for serializing messages to their Far (wire) form.
     * @param resolver      DNS resolver for translating `hostPort.Host` to an IP.
     * @param socketFactory Callable that creates a connected socket given a resolved `TAddress`.
     * @param hostPort      Remote host and port to connect to.
     */
    TNode(TPoller& poller, TMessagesFactory& factory, TResolver& resolver, const std::function<TSocket(const TAddress&)>& socketFactory, const THostPort& hostPort)
        : TBasicNode<TPoller, TNoLock, TDirectWake>(poller, factory, resolver, socketFactory, hostPort)
    { }
};

} // namespace NActors
} // namespace NNet
