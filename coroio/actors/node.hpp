#pragma once

#include "actor.hpp"
#include "envelope_reader.hpp"
#include "messages_factory.hpp"
#include "output_buffer.hpp"

#include <coroio/address.hpp>
#include <coroio/dns/resolver.hpp>
#include <coroio/sockutils.hpp>

#include <chrono>
#include <cstdio>
#include <cstring>
#include <functional>
#include <iostream>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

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
 *        writer is left to `deferred`, unless it is null.
 *
 * The frame keeps its place among the frames around it, with a hole for the payload that
 * `WritePayloads` fills later. All other payloads are serialized here.
 *
 * @param position The offset of the next `Acquire` of `stream` in the buffer of its frames.
 * @throws std::invalid_argument if the message id overlaps the padding bits of `THeader::MessageId`,
 *         and what sizing or serializing the payload throws; nothing is committed then.
 */
template<typename TStream>
void FrameEnvelope(TStream& stream, TMessagesFactory& factory, TEnvelope&& envelope, size_t position, std::vector<TDeferredPayload>* deferred) {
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
        if (deferred && blob.Type == TBlob::PointerType::Near) {
            writer = factory.PayloadWriter(envelope.MessageId);
        }
        if (writer) {
            // Sized here: an invalid object throws to the sender, as with TNode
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
        deferred->push_back(TDeferredPayload{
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
        } catch (const std::exception& ex) {
            std::fprintf(stderr, "Error connecting to %s: %s\n", hostPort.ToString().c_str(), ex.what());
        } catch (...) {
            // E.g. of the socket factory: it waits for the back-off too, or TPoolNode would retry it at once
            std::fprintf(stderr, "Error connecting to %s: unknown exception\n", hostPort.ToString().c_str());
        }
        co_await poller.Sleep(std::chrono::milliseconds(1000));
    }
}

/**
 * @brief Concrete `INode` implementation for a single remote actor-system endpoint.
 *
 * Maintains a persistent TCP connection to `hostPort`, reconnecting with a 1 s
 * back-off on failure. Outbound messages are accumulated in a growable buffer (`TOutputBuffer`) and
 * flushed by `Drain()` once the connection is established.
 *
 * @tparam TPoller Poller type (e.g. `TDefaultPoller`); determines the socket type.
 */
template<typename TPoller>
class TNode final : public INode {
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
        : Poller(poller)
        , Factory(factory)
        , Resolver(resolver)
        , SocketFactory(socketFactory)
        , HostPort(hostPort)
    { }

    /// Destroys the coroutines first: a pending write reads `SendBuffer` and a pending
    /// connect uses `Socket`, and on io_uring the kernel keeps reading them until the
    /// coroutine's destructor has cancelled the operation. This must not depend on the
    /// member declaration order.
    ~TNode() {
        Drainer = TFuture<void>();
        Connector = TFuture<void>();
    }

    // TODO: remove me, envelope needed only for local actors
    void Send(TEnvelope&& envelope) override {
        // No deferred payloads: every payload is serialized here
        FrameEnvelope(*this, Factory, std::move(envelope), CommittedBytes, nullptr);
    }

    std::span<char> Acquire(size_t size) override {
        OutputBuffer.Reserve(CommittedBytes, CommittedBytes + size);
        const std::span<char> buf(OutputBuffer.Data() + CommittedBytes, size);
        PoisonAcquired(buf);
        return buf;
    }

    void Commit(size_t size) override {
        CommittedBytes += size;
    }

    uint64_t Offset() const override {
        // Only writers of aligned frames ask for the offset, so the unaligned path stays as is
        WroteAligned = true;
        return SentBytes + CommittedBytes;
    }

    void StartConnect() override {
        if (!Connected) {
            Connect();
            return;
        }
    }

    void Drain() override {
        StartConnect();
        StartDrain();
    }

    THostPort GetHostPort() const override {
        return HostPort;
    }

private:
    void StartDrain() {
        if (Connected && (!Drainer.raw() || Drainer.done())) {
            Drainer = DoDrain();
        }
    }

    TFuture<void> DoDrain() {
        try {
            while (CommittedBytes > 0) {
                SendBuffer.Swap(OutputBuffer);
                auto readSize = CommittedBytes;
                CommittedBytes = 0;
                SentBytes += readSize;
                co_await TByteWriter(Socket).Write(SendBuffer.Data(), readSize);
            }
            co_return;
        } catch (const std::exception& ex) {
            std::cerr << "Error during draining: " << ex.what() << "\n";
            Connect();
            co_return;
        }
    }

    void Connect() {
        if (Connector.raw() && !Connector.done()) {
            return;
        }

        Connector = DoConnect();
    }

    TFuture<void> DoConnect() {
        Connected = false;
        // Without aligned frames the new stream starts at 0 with no filler, as before PayloadAlignment
        if (!WroteAligned) {
            SentBytes = 0;
        }
        // The queued frames are padded for the old stream offset: the filler gives them
        // the same offsets mod MaxPayloadAlignment in the new stream, and they stay as is.
        co_await ConnectNode(Poller, Resolver, SocketFactory, HostPort, Socket, SentBytes);
        Connected = true;
        // Nothing calls Drain() again for bytes queued while connecting (or left after a send error).
        if (CommittedBytes > 0) {
            StartDrain();
        }
        co_return;
    }

    bool Connected = false;
    TFuture<void> Drainer;
    TFuture<void> Connector;
    TSocket Socket;

    TPoller& Poller;
    TMessagesFactory& Factory;
    TResolver& Resolver;
    std::function<TSocket(TAddress&)> SocketFactory;
    THostPort HostPort;
    TOutputBuffer OutputBuffer;
    size_t CommittedBytes = 0;
    // Frame bytes handed to sockets, without the filler; congruent to the stream offset of
    // OutputBuffer mod MaxPayloadAlignment, also after a reconnect (see the filler in DoConnect)
    uint64_t SentBytes = 0;
    // Set by Offset(): from then on a reconnect keeps SentBytes and writes a filler
    mutable bool WroteAligned = false;
    TOutputBuffer SendBuffer;
};

} // namespace NActors
} // namespace NNet
