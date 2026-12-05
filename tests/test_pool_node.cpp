#include <coroio/actors/pool_node.hpp>
#include <coroio/loop_pool.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <random>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include <coroio/all.hpp>
#include <coroio/actors/actorsystem.hpp>

#include "testlib.h"

using namespace NNet;
using namespace NNet::NActors;

#ifndef _WIN32

struct TText {
    static constexpr TMessageId MessageId = 50;
    std::string Value;
};

struct TAlignedPod {
    static constexpr TMessageId MessageId = 51;
    static constexpr size_t PayloadAlignment = 16;
    uint64_t Values[3];
};

struct TAlignedBytes {
    static constexpr TMessageId MessageId = 52;
    static constexpr size_t PayloadAlignment = 16;
    std::string Value;
};

struct TPlainPod {
    static constexpr TMessageId MessageId = 53;
    uint64_t Values[2];
};

// Where the payloads of TProbe are sized, written and destroyed
struct TProbeLog {
    void Add(std::vector<std::thread::id>& to) {
        std::lock_guard guard(Mutex);
        to.push_back(std::this_thread::get_id());
    }

    std::mutex Mutex;
    std::vector<std::thread::id> Sized;
    std::vector<std::thread::id> Written;
    std::vector<std::thread::id> Destroyed;
};

// A non-POD aligned message: TPoolNode defers its payload once it has a payload writer
struct TProbe {
    static constexpr TMessageId MessageId = 56;
    static constexpr size_t PayloadAlignment = 16;

    TProbe(TProbeLog* log, std::string value, bool sizeFails = false)
        : Log(log)
        , Value(std::move(value))
        , SizeFails(sizeFails)
    { }

    ~TProbe() {
        Log->Add(Log->Destroyed);
    }

    TProbe(const TProbe&) = delete;
    TProbe& operator=(const TProbe&) = delete;

    TProbeLog* Log;
    std::string Value;
    bool SizeFails;
};

// Registered while a node runs; never sent
template<TMessageId Id>
struct TLate {
    static constexpr TMessageId MessageId = Id;
    std::string Value;
};

namespace NNet::NActors {

template<>
size_t SerializedSize<TProbe>(const TProbe& obj) {
    obj.Log->Add(obj.Log->Sized);
    if (obj.SizeFails) {
        throw std::runtime_error("probe: no size");
    }
    return obj.Value.size();
}

template<>
void SerializeTo<TProbe>(const TProbe& obj, std::span<char> out) {
    obj.Log->Add(obj.Log->Written);
    std::memcpy(out.data(), obj.Value.data(), out.size());
}

template<>
size_t SerializedSize<TLate<1000>>(const TLate<1000>& obj) {
    return obj.Value.size();
}

template<>
void SerializeTo<TLate<1000>>(const TLate<1000>& obj, std::span<char> out) {
    std::memcpy(out.data(), obj.Value.data(), out.size());
}

template<>
size_t SerializedSize<TLate<2000>>(const TLate<2000>& obj) {
    return obj.Value.size();
}

template<>
void SerializeTo<TLate<2000>>(const TLate<2000>& obj, std::span<char> out) {
    std::memcpy(out.data(), obj.Value.data(), out.size());
}

template<>
size_t SerializedSize<TLate<3000>>(const TLate<3000>& obj) {
    return obj.Value.size();
}

template<>
void SerializeTo<TLate<3000>>(const TLate<3000>& obj, std::span<char> out) {
    std::memcpy(out.data(), obj.Value.data(), out.size());
}

template<>
size_t SerializedSize<TText>(const TText& obj) {
    return obj.Value.size();
}

template<>
void SerializeTo<TText>(const TText& obj, std::span<char> out) {
    std::memcpy(out.data(), obj.Value.data(), out.size());
}

template<>
void DeserializeFrom<TText>(TText& obj, TBlob& blob) {
    obj.Value.assign(static_cast<const char*>(blob.Data.get()), blob.Size);
}

template<>
size_t SerializedSize<TAlignedBytes>(const TAlignedBytes& obj) {
    return obj.Value.size();
}

template<>
void SerializeTo<TAlignedBytes>(const TAlignedBytes& obj, std::span<char> out) {
    std::memcpy(out.data(), obj.Value.data(), out.size());
}

} // namespace NNet::NActors

namespace {

const TActorId Sender(1, 1, 1);
const TActorId Recipient(2, 2, 2);
constexpr TMessageId EmptyMessageId = 55;
const std::string EndText = "END-OF-STREAM";

struct TAllocator {
    void* Acquire(size_t size) {
        return ::operator new(size);
    }

    void Release(void* ptr) {
        ::operator delete(ptr);
    }
};

struct TVectorStream {
    std::string Data;

    std::span<char> Acquire(size_t size) {
        const size_t committed = Data.size();
        Data.resize(committed + size);
        return {Data.data() + committed, size};
    }

    void Commit(size_t) {
    }

    uint64_t Offset() const {
        return Data.size();
    }
};

// The bytes of a TText frame: they do not depend on the stream offset
std::string TextFrame(const std::string& text) {
    TVectorStream stream;
    SerializeFarInplace<TText>(stream, Sender, Recipient, text);
    return stream.Data;
}

// The Near objects of the two non-POD types are serialized by the writer of the node
void RegisterTypes(TMessagesFactory& factory) {
    factory.RegisterPayloadWriter<TText>();
    factory.RegisterSerializer<TAlignedPod>();
    factory.RegisterPayloadWriter<TAlignedBytes>();
    factory.RegisterSerializer<TPlainPod>();
}

template<typename TPoller, typename TPredicate>
bool Pump(TLoop<TPoller>& loop, TPredicate predicate, std::chrono::milliseconds timeout = std::chrono::seconds(60)) {
    const auto deadline = TClock::now() + timeout;
    while (!predicate()) {
        if (TClock::now() > deadline) {
            return false;
        }
        loop.Step();
    }
    return true;
}

template<typename TPoller>
void PumpFor(TLoop<TPoller>& loop, std::chrono::milliseconds duration) {
    Pump(loop, [] { return false; }, duration);
}

/**
 * The remote side of a node, on the loop of the test thread. Accepts every connection
 * and reads it up to its limit; keeps the bytes or passes them to OnData.
 */
template<typename TPoller>
class TPeer {
public:
    using TSocket = typename TPoller::TSocket;
    static constexpr size_t NoLimit = static_cast<size_t>(-1);

    TPeer(TPoller& poller, int port)
        : Listener_(poller, TAddress{"127.0.0.1", port}.Domain())
    {
        Listener_.Bind(TAddress{"127.0.0.1", port});
        Listener_.Listen();
        Acceptor_ = Accept();
    }

    ~TPeer() {
        Acceptor_ = TFuture<void>();
        Connections_.clear();
    }

    /// Bytes to read from the connection number `index`, set before it is accepted
    void SetReadLimit(size_t index, size_t limit) {
        if (Limits_.size() <= index) {
            Limits_.resize(index + 1, NoLimit);
        }
        Limits_[index] = limit;
    }

    size_t Accepted() const {
        return Connections_.size();
    }

    const std::string& Bytes(size_t index) const {
        return Connections_[index]->Bytes;
    }

    /// An abortive close: the next writes of the node fail
    void Reset(size_t index) {
        auto& connection = *Connections_[index];
        connection.Reader = TFuture<void>();
        linger reset{};
        reset.l_onoff = 1;
        reset.l_linger = 0;
        setsockopt(connection.Socket.Fd(), SOL_SOCKET, SO_LINGER, &reset, sizeof(reset));
        connection.Socket.Close();
    }

    std::function<void(size_t index, const char* data, size_t size)> OnData;

private:
    struct TConnection {
        TSocket Socket;
        size_t Index = 0;
        size_t Limit = NoLimit;
        size_t Received = 0;
        std::string Bytes;
        std::vector<char> Buffer = std::vector<char>(256 * 1024);
        TFuture<void> Reader;
    };

    TFuture<void> Accept() {
        while (true) {
            auto client = co_await Listener_.Accept();
            if (!client) {
                continue;
            }
            const size_t index = Connections_.size();
            auto connection = std::make_unique<TConnection>();
            connection->Socket = std::move(*client);
            connection->Index = index;
            connection->Limit = index < Limits_.size() ? Limits_[index] : NoLimit;
            Connections_.push_back(std::move(connection));
            Connections_.back()->Reader = Read(*Connections_.back());
        }
    }

    TFuture<void> Read(TConnection& connection) {
        while (connection.Received < connection.Limit) {
            const size_t want = std::min(connection.Buffer.size(), connection.Limit - connection.Received);
            const auto size = co_await connection.Socket.ReadSome(connection.Buffer.data(), want);
            if (size < 0) {
                continue;
            }
            if (size == 0) {
                break;
            }
            connection.Received += size;
            if (OnData) {
                OnData(connection.Index, connection.Buffer.data(), size);
            } else {
                connection.Bytes.append(connection.Buffer.data(), size);
            }
        }
    }

    TSocket Listener_;
    std::vector<size_t> Limits_;
    std::vector<std::unique_ptr<TConnection>> Connections_;
    TFuture<void> Acceptor_;
};

template<typename TPoller>
std::function<typename TPoller::TSocket(const TAddress&)> SocketFactory(TPoller& poller) {
    return [&poller](const TAddress& addr) {
        return typename TPoller::TSocket(poller, addr.Domain());
    };
}

// A setup holds the node: `Node`, `Frames()` (where the test thread writes whole frames) and `Stop()`
// (stops the threads of the node). TNode on the loop of the test thread is the reference.
template<typename TPoller>
struct TPlainSetup {
    TPlainSetup(TLoop<TPoller>& loop, TMessagesFactory& factory, int port)
        : Resolver(TAddress{"127.0.0.1", 53}, loop.Poller())
        , Node(loop.Poller(), factory, Resolver, SocketFactory(loop.Poller()), THostPort("127.0.0.1", port))
    { }

    void Stop() {
    }

    INode& Frames() {
        return Node;
    }

    TResolver Resolver;
    TNode<TPoller> Node;
};

// Whole frames of the test thread: a frame begins at its first call, so that a test writes TNode and
// TPoolNode through the same calls
template<typename TPoller>
class TPoolFrames {
public:
    explicit TPoolFrames(TPoolNode<TPoller>& node)
        : Node_(node)
    { }

    uint64_t Offset() {
        return Frame().Offset();
    }

    std::span<char> Acquire(size_t size) {
        return Frame().Acquire(size);
    }

    void Commit(size_t size) {
        Frames_.Commit(size);
        Begun_ = false;
    }

private:
    typename TPoolNode<TPoller>::TFrames& Frame() {
        if (!Begun_) {
            Frames_.Begin(Node_);
            Begun_ = true;
        }
        return Frames_;
    }

    TPoolNode<TPoller>& Node_;
    typename TPoolNode<TPoller>::TFrames Frames_;
    bool Begun_ = false;
};

// TPoolNode on loop `Home` of a pool of its own with `Loops` loops; the test thread is the producer
template<typename TPoller, int Loops = 1, int Home = 0>
struct TPoolSetup {
    TPoolSetup(TLoop<TPoller>&, TMessagesFactory& factory, int port)
        : Resolver(TAddress{"127.0.0.1", 53}, Pool.Poller(Home))
        , Node(Pool, Home, factory, Resolver, SocketFactory(Pool.Poller(Home)), THostPort("127.0.0.1", port))
        , Out(Node)
    {
        Pool.Start();
    }

    // The loop stops before the node and the resolver are destroyed
    ~TPoolSetup() {
        Stop();
    }

    void Stop() {
        Pool.Stop();
        Pool.Join();
    }

    TPoolFrames<TPoller>& Frames() {
        return Out;
    }

    TLoopPool<TPoller> Pool{Loops};
    TResolver Resolver;
    TPoolNode<TPoller> Node;
    TPoolFrames<TPoller> Out;
};

// The offset of the next frame, read under the producer lock of the node
template<typename TNodeType>
uint64_t LockedOffset(TNodeType& node) {
    std::lock_guard guard(node.ProducerLock());
    return node.Offset();
}

// A string of 0..40 bytes, an aligned POD, aligned bytes of 1..60 bytes, a plain POD
template<typename TStream>
void WriteRound(TStream& stream, std::mt19937& rng, int r) {
    SerializeFarInplace<TText>(stream, Sender, Recipient, std::string(rng() % 41, static_cast<char>('a' + r % 26)));
    SerializeFarInplace<TAlignedPod>(stream, Sender, Recipient, TAlignedPod{{uint64_t(r), uint64_t(r) * 3, uint64_t(r) * 7}});
    SerializeFarInplace<TAlignedBytes>(stream, Sender, Recipient, TAlignedBytes{std::string(1 + rng() % 60, static_cast<char>('A' + r % 26))});
    SerializeFarInplace<TPlainPod>(stream, Sender, Recipient, TPlainPod{{uint64_t(r), uint64_t(r) + 1}});
}

// The same kinds of frames through INode::Send, and a frame without a payload
void SendRound(INode& node, TAllocator& alloc, std::mt19937& rng, int r) {
    auto send = [&](TMessageId messageId, TBlob blob) {
        node.Send(TEnvelope{.Sender = Sender, .Recipient = Recipient, .MessageId = messageId, .Blob = std::move(blob)});
    };
    send(TAlignedBytes::MessageId, SerializeNear<TAlignedBytes>(alloc, std::string(1 + rng() % 60, static_cast<char>('0' + r % 10))));
    send(TPlainPod::MessageId, SerializeNear<TPlainPod>(alloc, TPlainPod{{uint64_t(r), 5}}));
    send(EmptyMessageId, {});
    send(TText::MessageId, SerializeNear<TText>(alloc, std::string(rng() % 41, static_cast<char>('k' + r % 10))));
    send(TAlignedPod::MessageId, SerializeNear<TAlignedPod>(alloc, TAlignedPod{{uint64_t(r), 1, 2}}));
}

template<typename TStream>
void WriteEnd(TStream& stream) {
    SerializeFarInplace<TText>(stream, Sender, Recipient, EndText);
}

bool Ended(const std::string& bytes) {
    return bytes.ends_with(TextFrame(EndText));
}

bool IsAlignedType(TMessageId messageId) {
    return messageId == TAlignedPod::MessageId || messageId == TAlignedBytes::MessageId;
}

// Reads the stream as an inbound connection with TZeroCopyEnvelopeReaderV2 does: every
// payload of an aligned type must be 16-aligned in memory, and the END frame comes last.
void CheckStream(const std::string& bytes, size_t minFrames) {
    TZeroCopyEnvelopeReaderV2 reader(256, 8);
    size_t frames = 0;
    bool ended = false;
    size_t pos = 0;
    while (pos < bytes.size()) {
        auto buf = reader.Acquire(64);
        const size_t n = std::min(buf.size(), bytes.size() - pos);
        std::memcpy(buf.data(), bytes.data() + pos, n);
        reader.Commit(n);
        pos += n;
        while (auto envelope = reader.Pop()) {
            ASSERT_FALSE(ended);
            ++frames;
            ASSERT_TRUE(envelope->MessageId >= TText::MessageId && envelope->MessageId <= EmptyMessageId);
            if (IsAlignedType(envelope->MessageId)) {
                ASSERT_TRUE(envelope->Blob.Size > 0);
                ASSERT_EQ(reinterpret_cast<uintptr_t>(envelope->Blob.Data.get()) % 16, 0u);
            }
            ended = envelope->MessageId == TText::MessageId && envelope->Blob.Size == EndText.size()
                && std::memcmp(envelope->Blob.Data.get(), EndText.data(), EndText.size()) == 0;
        }
    }
    ASSERT_TRUE(ended);
    ASSERT_TRUE(frames >= minFrames);
}

// One connection: every kind of frame, with Drain() at random points
template<typename TPoller, typename TSetup>
void RunSingleStream(std::string& stream) {
    TLoop<TPoller> loop;
    loop.Poller().SetMaxDuration(std::chrono::milliseconds(1));
    TMessagesFactory factory;
    RegisterTypes(factory);
    const int port = GetFreePort();
    TPeer<TPoller> peer(loop.Poller(), port);
    TSetup setup(loop, factory, port);
    INode& node = setup.Node;
    // Whole frames of the test thread
    auto& out = setup.Frames();

    TAllocator alloc;
    std::mt19937 rng(17);
    for (int batch = 0; batch < 30; ++batch) {
        // A reservation that is not committed is reused by the next Acquire
        out.Acquire(100 + batch);
        const int rounds = 1 + rng() % 5;
        for (int r = 0; r < rounds; ++r) {
            WriteRound(out, rng, batch * 10 + r);
            if (rng() % 3 == 0) {
                node.Drain();
            }
            SendRound(node, alloc, rng, batch * 10 + r);
        }
        node.Drain();
        // Some batches reach the socket one by one and some together
        if (rng() % 2) {
            PumpFor(loop, std::chrono::milliseconds(2));
        }
    }
    WriteEnd(out);
    node.Drain();
    ASSERT_TRUE(Pump(loop, [&] { return peer.Accepted() == 1 && Ended(peer.Bytes(0)); }));
    setup.Stop();
    ASSERT_EQ(peer.Accepted(), 1u);
    stream = peer.Bytes(0);
}

// A write blocked by a peer that does not read, aligned frames queued behind it, a reset.
// The second connection carries a filler, the queued frames and the frames written later.
template<typename TPoller, typename TSetup>
void RunAlignedReconnect(std::string& stream) {
    TLoop<TPoller> loop;
    loop.Poller().SetMaxDuration(std::chrono::milliseconds(1));
    TMessagesFactory factory;
    RegisterTypes(factory);
    const int port = GetFreePort();
    TPeer<TPoller> peer(loop.Poller(), port);
    peer.SetReadLimit(0, 0);
    TSetup setup(loop, factory, port);
    INode& node = setup.Node;
    // Whole frames of the test thread
    auto& out = setup.Frames();

    // A frame too large for the socket buffers; its size is not a multiple of 16
    const uint32_t large = (64 << 20) + 3;
    auto buf = out.Acquire(sizeof(THeader) + large);
    const THeader header{Sender, Recipient, TText::MessageId, large};
    std::memcpy(buf.data(), &header, sizeof(header));
    out.Commit(sizeof(THeader) + large);
    node.Drain();
    ASSERT_TRUE(Pump(loop, [&] { return peer.Accepted() == 1; }));
    PumpFor(loop, std::chrono::milliseconds(300));

    // Queued behind the blocked write, padded for the old stream
    std::mt19937 rng(21);
    TAllocator alloc;
    for (int r = 0; r < 20; ++r) {
        WriteRound(out, rng, r);
        SendRound(node, alloc, rng, r);
    }
    node.Drain();
    PumpFor(loop, std::chrono::milliseconds(50));

    peer.Reset(0);
    ASSERT_TRUE(Pump(loop, [&] { return peer.Accepted() == 2; }));
    for (int r = 20; r < 30; ++r) {
        WriteRound(out, rng, r);
        SendRound(node, alloc, rng, r);
    }
    WriteEnd(out);
    node.Drain();
    ASSERT_TRUE(Pump(loop, [&] { return Ended(peer.Bytes(1)); }));
    setup.Stop();
    ASSERT_EQ(peer.Accepted(), 2u);
    stream = peer.Bytes(1);
}

// A node without aligned frames reconnects, and only then writes its first aligned frame.
// The second connection starts with `probes` 32-byte frames, `tail` is what follows them.
template<typename TPoller, typename TSetup>
void RunUnalignedReconnect(std::string& stream, size_t& probes, std::string& tail) {
    TLoop<TPoller> loop;
    loop.Poller().SetMaxDuration(std::chrono::milliseconds(1));
    TMessagesFactory factory;
    RegisterTypes(factory);
    const int port = GetFreePort();
    TPeer<TPoller> peer(loop.Poller(), port);
    // A 27-byte frame, then 32-byte ones: the old stream offset stays 11 mod 16
    const std::string head = TextFrame("abc");
    const std::string probe = TextFrame("12345678");
    ASSERT_EQ(head.size(), 27u);
    ASSERT_EQ(probe.size(), 32u);
    peer.SetReadLimit(0, head.size());
    TSetup setup(loop, factory, port);
    INode& node = setup.Node;
    // Whole frames of the test thread
    auto& out = setup.Frames();

    SerializeFarInplace<TText>(out, Sender, Recipient, std::string("abc"));
    node.Drain();
    ASSERT_TRUE(Pump(loop, [&] { return peer.Accepted() == 1 && peer.Bytes(0).size() == head.size(); }));
    ASSERT_TRUE(peer.Bytes(0) == head);
    peer.Reset(0);

    // The node sees the reset when a write fails; the frames written until then are lost
    const auto deadline = TClock::now() + std::chrono::seconds(60);
    while (!(peer.Accepted() == 2 && peer.Bytes(1).size() >= probe.size())) {
        ASSERT_TRUE(TClock::now() < deadline);
        SerializeFarInplace<TText>(out, Sender, Recipient, std::string("12345678"));
        node.Drain();
        PumpFor(loop, std::chrono::milliseconds(10));
    }

    std::mt19937 rng(23);
    TAllocator alloc;
    for (int r = 0; r < 10; ++r) {
        WriteRound(out, rng, r);
        SendRound(node, alloc, rng, r);
    }
    WriteEnd(out);
    node.Drain();
    ASSERT_TRUE(Pump(loop, [&] { return Ended(peer.Bytes(1)); }));
    setup.Stop();
    ASSERT_EQ(peer.Accepted(), 2u);
    stream = peer.Bytes(1);
    probes = 0;
    while (stream.compare(probes * probe.size(), probe.size(), probe) == 0) {
        ++probes;
    }
    tail = stream.substr(probes * probe.size());
}

// The payload of a stress frame: the producer, its sequence number and a pattern
std::string StressPayload(uint32_t producer, uint32_t seq, size_t size) {
    std::string payload(2 * sizeof(uint32_t) + size, '\0');
    std::memcpy(payload.data(), &producer, sizeof(producer));
    std::memcpy(payload.data() + sizeof(producer), &seq, sizeof(seq));
    for (size_t i = 0; i < size; ++i) {
        payload[2 * sizeof(uint32_t) + i] = static_cast<char>(seq * 31 + i * 7 + producer);
    }
    return payload;
}

// Reads the connections of a peer like InboundConnection and checks the stress frames.
// Used by the test thread only.
class TStressChecker {
public:
    TStressChecker(size_t producers, bool lossless)
        : Next_(producers, 0)
        , Lossless_(lossless)
    { }

    void Feed(size_t index, const char* data, size_t size) {
        if (Readers_.size() <= index) {
            Readers_.resize(index + 1);
        }
        if (!Readers_[index]) {
            Readers_[index] = std::make_unique<TZeroCopyEnvelopeReaderV2>();
        }
        auto& reader = *Readers_[index];
        while (size > 0) {
            auto buf = reader.Acquire(size);
            const size_t n = std::min(buf.size(), size);
            std::memcpy(buf.data(), data, n);
            reader.Commit(n);
            data += n;
            size -= n;
            while (auto envelope = reader.Pop()) {
                Check(*envelope);
            }
        }
    }

    size_t Frames = 0;
    size_t Ends = 0;
    uint32_t MaxSeq = 0;
    std::string Error;

private:
    void Check(const TEnvelope& envelope) {
        if (!Error.empty()) {
            return;
        }
        ++Frames;
        const char* data = static_cast<const char*>(envelope.Blob.Data.get());
        if (envelope.MessageId == TText::MessageId && envelope.Blob.Size == EndText.size()
            && std::memcmp(data, EndText.data(), EndText.size()) == 0)
        {
            ++Ends;
            return;
        }
        if (envelope.MessageId != TText::MessageId && envelope.MessageId != TAlignedBytes::MessageId) {
            Error = "unexpected message id " + std::to_string(envelope.MessageId);
            return;
        }
        if (envelope.MessageId == TAlignedBytes::MessageId && reinterpret_cast<uintptr_t>(data) % 16 != 0) {
            Error = "payload is not aligned";
            return;
        }
        uint32_t producer = 0;
        uint32_t seq = 0;
        if (envelope.Blob.Size < 2 * sizeof(uint32_t)) {
            Error = "short payload";
            return;
        }
        std::memcpy(&producer, data, sizeof(producer));
        std::memcpy(&seq, data + sizeof(producer), sizeof(seq));
        if (producer >= Next_.size() || envelope.Sender != TActorId(1, producer + 1, 1)) {
            Error = "unknown producer";
            return;
        }
        if (Lossless_ ? seq != Next_[producer] : seq < Next_[producer]) {
            Error = "producer " + std::to_string(producer) + ": frame " + std::to_string(seq)
                + " after " + std::to_string(Next_[producer]);
            return;
        }
        Next_[producer] = seq + 1;
        MaxSeq = std::max(MaxSeq, seq);
        if (StressPayload(producer, seq, envelope.Blob.Size - 2 * sizeof(uint32_t)).compare(0, std::string::npos, data, envelope.Blob.Size) != 0) {
            Error = "payload of frame " + std::to_string(seq) + " is damaged";
        }
    }

    std::vector<std::unique_ptr<TZeroCopyEnvelopeReaderV2>> Readers_;
    std::vector<uint32_t> Next_;
    bool Lossless_;
};

// One stress frame through one of the two ways into the node
template<typename TNodeType>
void WriteStressFrame(TNodeType& node, TAllocator& alloc, std::mt19937& rng, uint32_t producer, uint32_t seq) {
    const size_t size = rng() % 10 == 0 ? 1 + rng() % (256 * 1024) : rng() % 200;
    std::string payload = StressPayload(producer, seq, size);
    const TActorId sender(1, producer + 1, 1);
    const bool aligned = rng() % 2;
    if (rng() % 2) {
        // What TActorSystem::Send<T> does, under the lock of the node
        std::lock_guard guard(node.ProducerLock());
        if (aligned) {
            SerializeFarInplace<TAlignedBytes>(node, sender, Recipient, TAlignedBytes{std::move(payload)});
        } else {
            SerializeFarInplace<TText>(node, sender, Recipient, std::move(payload));
        }
    } else {
        node.Send(TEnvelope{
            .Sender = sender,
            .Recipient = Recipient,
            .MessageId = aligned ? TAlignedBytes::MessageId : TText::MessageId,
            .Blob = aligned ? SerializeNear<TAlignedBytes>(alloc, std::move(payload)) : SerializeNear<TText>(alloc, std::move(payload)),
        });
    }
    if (rng() % 4 == 0) {
        node.Drain();
    }
}

void SendProbe(INode& node, TAllocator& alloc, TProbeLog& log, std::string value, bool sizeFails = false) {
    node.Send(TEnvelope{
        .Sender = Sender,
        .Recipient = Recipient,
        .MessageId = TProbe::MessageId,
        .Blob = SerializeNear<TProbe>(alloc, &log, std::move(value), sizeFails),
    });
}

struct TProbeRun {
    // TProbe gets a payload writer; else only a serializer
    bool Writer = true;
    // Registers new types with payload writers during the run, on the producer thread
    bool LateTypes = false;
};

// Probes between small frames that are framed at once, as a TFinish after the last chunk;
// every 50th round also a probe that cannot be sized. `thrown` counts the rejected sends.
template<typename TPoller, typename TSetup>
void RunProbes(std::string& stream, TProbeLog& log, int& thrown, TProbeRun run = {}) {
    TLoop<TPoller> loop;
    loop.Poller().SetMaxDuration(std::chrono::milliseconds(1));
    TMessagesFactory factory;
    RegisterTypes(factory);
    if (run.Writer) {
        factory.RegisterPayloadWriter<TProbe>();
    } else {
        factory.RegisterSerializer<TProbe>();
    }
    const int port = GetFreePort();
    TPeer<TPoller> peer(loop.Poller(), port);
    TSetup setup(loop, factory, port);
    INode& node = setup.Node;
    // Whole frames of the test thread
    auto& out = setup.Frames();

    TAllocator alloc;
    std::mt19937 rng(31);
    for (int r = 0; r < 200; ++r) {
        SerializeFarInplace<TPlainPod>(out, Sender, Recipient, TPlainPod{{uint64_t(r), 1}});
        const size_t size = r % 10 == 9 ? 64 * 1024 + rng() % 1000 : rng() % 100;
        SendProbe(node, alloc, log, std::string(size, static_cast<char>('a' + r % 26)));
        SerializeFarInplace<TAlignedPod>(out, Sender, Recipient, TAlignedPod{{uint64_t(r), 2, 3}});
        if (r % 50 == 25) {
            try {
                SendProbe(node, alloc, log, "bad", true);
            } catch (const std::runtime_error&) {
                ++thrown;
            }
        }
        // Each one grows the vector of writers while the writer of the node writes payloads
        if (run.LateTypes && r == 60) {
            factory.RegisterPayloadWriter<TLate<1000>>();
        }
        if (run.LateTypes && r == 120) {
            factory.RegisterPayloadWriter<TLate<2000>>();
        }
        if (run.LateTypes && r == 180) {
            factory.RegisterPayloadWriter<TLate<3000>>();
        }
        if (rng() % 4 == 0) {
            node.Drain();
        }
    }
    WriteEnd(out);
    node.Drain();
    ASSERT_TRUE(Pump(loop, [&] { return peer.Accepted() == 1 && Ended(peer.Bytes(0)); }));
    setup.Stop();
    ASSERT_EQ(peer.Accepted(), 1u);
    stream = peer.Bytes(0);
}

// A frame of the stream as the test expects to receive it
struct TWireFrame {
    TMessageId MessageId;
    std::string Payload;
    bool Aligned;
};

// Walks the raw stream frame by frame from `pos`, up to an incomplete frame. The padding
// must be zeros, and the payload of an aligned frame must start at a multiple of 16.
static void ParseWire(const std::string& wire, size_t& pos, std::vector<TWireFrame>& frames) {
    while (wire.size() - pos >= sizeof(THeader)) {
        THeader header;
        std::memcpy(&header, wire.data() + pos, sizeof(header));
        const size_t padding = HeaderPadding(header);
        const size_t size = sizeof(header) + padding + header.Size;
        if (wire.size() - pos < size) {
            return;
        }
        for (size_t i = 0; i < padding; ++i) {
            ASSERT_EQ(wire[pos + sizeof(header) + i], 0);
        }
        const size_t payload = pos + sizeof(header) + padding;
        frames.push_back({HeaderMessageId(header), wire.substr(payload, header.Size), payload % 16 == 0});
        pos += size;
    }
}

} // namespace

// TPoolNode writes the bytes TNode writes for the same calls.
template<typename TPoller>
void test_pool_node_stream_equals_node() {
    std::string plain;
    std::string tested;
    ASSERT_NO_FATAL_FAILURE((RunSingleStream<TPoller, TPlainSetup<TPoller>>(plain)));
    ASSERT_NO_FATAL_FAILURE((RunSingleStream<TPoller, TPoolSetup<TPoller>>(tested)));
    ASSERT_TRUE(plain == tested);
    ASSERT_NO_FATAL_FAILURE(CheckStream(tested, 300));
}

template<typename TPoller>
void test_pool_node_filler_on_reconnect_equals_node() {
    std::string plain;
    std::string tested;
    ASSERT_NO_FATAL_FAILURE((RunAlignedReconnect<TPoller, TPlainSetup<TPoller>>(plain)));
    ASSERT_NO_FATAL_FAILURE((RunAlignedReconnect<TPoller, TPoolSetup<TPoller>>(tested)));
    ASSERT_TRUE(plain == tested);
    // The old stream offset is that of the dropped frame: 24 + 64 MiB + 3 = 11 mod 16
    THeader filler;
    ASSERT_TRUE(tested.size() > sizeof(filler));
    std::memcpy(&filler, tested.data(), sizeof(filler));
    ASSERT_EQ(filler.MessageId & MaxMessageId, FillerMessageId);
    ASSERT_EQ(HeaderPadding(filler), 11u);
    ASSERT_NO_FATAL_FAILURE(CheckStream(tested, 250));
}

template<typename TPoller>
void test_pool_node_unaligned_reconnect_equals_node() {
    std::string plain;
    std::string plainTail;
    size_t plainProbes = 0;
    std::string tested;
    std::string testedTail;
    size_t testedProbes = 0;
    ASSERT_NO_FATAL_FAILURE((RunUnalignedReconnect<TPoller, TPlainSetup<TPoller>>(plain, plainProbes, plainTail)));
    ASSERT_NO_FATAL_FAILURE((RunUnalignedReconnect<TPoller, TPoolSetup<TPoller>>(tested, testedProbes, testedTail)));
    // No filler: the stream starts with a plain frame, as a writer from before PayloadAlignment
    ASSERT_TRUE(plainProbes > 0);
    ASSERT_TRUE(testedProbes > 0);
    // The number of probes depends on timing; the aligned frames after them do not
    ASSERT_TRUE(plainTail == testedTail);
    ASSERT_NO_FATAL_FAILURE(CheckStream(tested, 90));
}

// The connect is refused until the listener appears; the node retries after its back-off
// and the only Drain() is enough to deliver the frame.
template<typename TPoller>
void test_pool_node_reconnects_to_dead_peer() {
    TLoop<TPoller> loop;
    loop.Poller().SetMaxDuration(std::chrono::milliseconds(1));
    TMessagesFactory factory;
    const int port = GetFreePort();
    TPoolSetup<TPoller> setup(loop, factory, port);
    setup.Node.Send(TEnvelope{.Sender = Sender, .Recipient = Recipient, .MessageId = 42});
    setup.Node.Drain();

    PumpFor(loop, std::chrono::milliseconds(300));
    TPeer<TPoller> peer(loop.Poller(), port);
    ASSERT_TRUE(Pump(loop, [&] { return peer.Accepted() == 1 && peer.Bytes(0).size() >= sizeof(THeader); }));
    setup.Stop();
    // The first bytes on the wire are the message, not a connection probe
    THeader received;
    ASSERT_EQ(peer.Bytes(0).size(), sizeof(received));
    std::memcpy(&received, peer.Bytes(0).data(), sizeof(received));
    ASSERT_TRUE(received.Sender == Sender);
    ASSERT_TRUE(received.Recipient == Recipient);
    ASSERT_EQ(received.MessageId, 42u);
    ASSERT_EQ(received.Size, 0u);
}

// A non-std exception of the socket factory does not end the writer: the node connects again after
// its back-off, and the only Drain() delivers the frame
template<typename TPoller>
void test_pool_node_survives_non_std_connect_error() {
    TLoop<TPoller> loop;
    loop.Poller().SetMaxDuration(std::chrono::milliseconds(1));
    TMessagesFactory factory;
    const int port = GetFreePort();
    TPeer<TPoller> peer(loop.Poller(), port);
    TLoopPool<TPoller> pool(1);
    TResolver resolver(TAddress{"127.0.0.1", 53}, pool.Poller(0));
    auto& home = pool.Poller(0);
    // Home loop only, read after the join
    std::vector<TTime> attempts;
    TPoolNode<TPoller> node(pool, 0, factory, resolver, [&home, &attempts](const TAddress& addr) {
        attempts.push_back(TClock::now());
        if (attempts.size() == 1) {
            throw 42;
        }
        return typename TPoller::TSocket(home, addr.Domain());
    }, THostPort("127.0.0.1", port));
    pool.Start();
    node.Send(TEnvelope{.Sender = Sender, .Recipient = Recipient, .MessageId = 42});
    node.Drain();
    const bool delivered = Pump(loop, [&] { return peer.Accepted() == 1 && peer.Bytes(0).size() == sizeof(THeader); },
        std::chrono::seconds(10));
    pool.Stop();
    pool.Join();
    ASSERT_TRUE(delivered);
    ASSERT_EQ(attempts.size(), 2u);
    // Retried after the 1 s back-off of ConnectNode, not at once
    ASSERT_GE(attempts[1] - attempts[0], std::chrono::milliseconds(900));
}

// Like TNode, the node connects at StartConnect() and not before, and then sends what is committed
template<typename TPoller>
void test_pool_node_connects_on_request() {
    TLoop<TPoller> loop;
    loop.Poller().SetMaxDuration(std::chrono::milliseconds(1));
    TMessagesFactory factory;
    const int port = GetFreePort();
    TPeer<TPoller> peer(loop.Poller(), port);
    TPoolSetup<TPoller> setup(loop, factory, port);
    setup.Node.Send(TEnvelope{.Sender = Sender, .Recipient = Recipient, .MessageId = 42});
    PumpFor(loop, std::chrono::milliseconds(100));
    ASSERT_EQ(peer.Accepted(), 0u);

    setup.Node.StartConnect();
    setup.Node.StartConnect();
    ASSERT_TRUE(Pump(loop, [&] { return peer.Accepted() == 1 && peer.Bytes(0).size() == sizeof(THeader); }));
    PumpFor(loop, std::chrono::milliseconds(50));
    setup.Stop();
    ASSERT_EQ(peer.Accepted(), 1u);
    ASSERT_EQ(peer.Bytes(0).size(), sizeof(THeader));
}

// A Drain on the home loop writes before it returns: the writer runs at once, not after a post
template<typename TPoller>
void test_pool_node_drains_at_once_on_home_loop() {
    TProbeLog log;
    TLoop<TPoller> loop;
    loop.Poller().SetMaxDuration(std::chrono::milliseconds(1));
    TMessagesFactory factory;
    RegisterTypes(factory);
    factory.RegisterPayloadWriter<TProbe>();
    const int port = GetFreePort();
    TPeer<TPoller> peer(loop.Poller(), port);
    TPoolSetup<TPoller> setup(loop, factory, port);
    // The writer runs once on the home loop and then waits for a Drain
    setup.Node.Send(TEnvelope{.Sender = Sender, .Recipient = Recipient, .MessageId = 42});
    setup.Node.Drain();
    ASSERT_TRUE(Pump(loop, [&] { return peer.Accepted() == 1 && peer.Bytes(0).size() == sizeof(THeader); }));
    PumpFor(loop, std::chrono::milliseconds(50));

    std::atomic<int> writtenOnReturn = -1;
    auto task = [](TPoolNode<TPoller>& node, TProbeLog& log, std::atomic<int>& written) -> TFuture<void, TLazyDetachedPolicy> {
        TAllocator alloc;
        SendProbe(node, alloc, log, "probe");
        node.Drain();
        std::lock_guard guard(log.Mutex);
        written = static_cast<int>(log.Written.size());
        co_return;
    };
    setup.Pool.Submit(task(setup.Node, log, writtenOnReturn));
    ASSERT_TRUE(Pump(loop, [&] { return writtenOnReturn.load() >= 0; }));
    setup.Stop();
    ASSERT_EQ(writtenOnReturn.load(), 1);
}

// The buffers of the node grow through many sizes, are reused with stale bytes, and keep the frames:
// the padding is zeros and the holes of the deferred payloads are written, over buffers
// that were filled with 0xff first
template<typename TPoller>
void test_pool_node_buffers_grow_keeping_frames() {
    TLoop<TPoller> loop;
    loop.Poller().SetMaxDuration(std::chrono::milliseconds(1));
    TMessagesFactory factory;
    RegisterTypes(factory);
    const int port = GetFreePort();
    TPeer<TPoller> peer(loop.Poller(), port);
    TPoolSetup<TPoller> setup(loop, factory, port);
    INode& node = setup.Node;
    // Whole frames of the test thread
    auto& out = setup.Frames();
    TAllocator alloc;
    std::mt19937 rng(31);

    std::vector<TWireFrame> frames;
    std::vector<TWireFrame> received;
    size_t parsed = 0;
    // Sends the frames and waits until all of them are in `received`
    auto flush = [&]() {
        node.Drain();
        ASSERT_TRUE(Pump(loop, [&] {
            if (peer.Accepted() > 0) {
                ParseWire(peer.Bytes(0), parsed, received);
            }
            // A bad frame stops the wait
            return received.size() >= frames.size() || ::testing::Test::HasFatalFailure();
        }));
    };
    auto send = [&](TMessageId messageId, TBlob blob) {
        node.Send(TEnvelope{.Sender = Sender, .Recipient = Recipient, .MessageId = messageId, .Blob = std::move(blob)});
    };
    // Near objects: their payloads are written by the writer of the node, into holes
    auto sendText = [&](size_t size, char fill) {
        std::string text(size, fill);
        send(TText::MessageId, SerializeNear<TText>(alloc, text));
        frames.push_back({TText::MessageId, text, false});
    };
    auto sendBytes = [&](size_t size, char fill) {
        std::string bytes(size, fill);
        send(TAlignedBytes::MessageId, SerializeNear<TAlignedBytes>(alloc, bytes));
        frames.push_back({TAlignedBytes::MessageId, bytes, true});
    };
    // The same frames written in place by the producer
    auto writeShifted = [&]() {
        std::string text(rng() % 41, 'l');
        SerializeFarInplace<TText>(out, Sender, Recipient, text);
        frames.push_back({TText::MessageId, text, false});
        std::string bytes(1 + rng() % 60, 'm');
        SerializeFarInplace<TAlignedBytes>(out, Sender, Recipient, TAlignedBytes{bytes});
        frames.push_back({TAlignedBytes::MessageId, bytes, true});
        const TAlignedPod pod{{rng(), rng(), rng()}};
        SerializeFarInplace<TAlignedPod>(out, Sender, Recipient, pod);
        frames.push_back({TAlignedPod::MessageId, std::string(reinterpret_cast<const char*>(&pod), sizeof(pod)), true});
    };
    // A text of 0..40 bytes moves the stream offset, so the padding of the aligned frame has any length
    auto sendShifted = [&]() {
        sendText(rng() % 41, 's');
        sendBytes(1 + rng() % 60, 't');
    };
    // A frame with a payload of 0xff bytes, written without padding: leaves them in the buffer
    auto writeDirty = [&](size_t size) {
        auto buf = out.Acquire(sizeof(THeader) + size);
        const THeader header{Sender, Recipient, TText::MessageId, static_cast<uint32_t>(size)};
        std::memcpy(buf.data(), &header, sizeof(header));
        std::memset(buf.data() + sizeof(header), 0xff, size);
        out.Commit(sizeof(THeader) + size);
        frames.push_back({TText::MessageId, std::string(size, '\xff'), false});
    };

    // Phase 1: a buffer of about 1 MiB grows from empty, a few bytes at a time
    for (int i = 0; i < 2000; ++i) {
        writeShifted();
        sendShifted();
    }
    ASSERT_NO_FATAL_FAILURE(flush());

    // Phase 2: every buffer of the node is filled with 0xff
    for (int i = 0; i < 8; ++i) {
        writeDirty(256 << 10);
        ASSERT_NO_FATAL_FAILURE(flush());
    }

    // Phase 3: frames over the stale bytes; their padding and holes are written explicitly
    for (int batch = 0; batch < 4; ++batch) {
        for (int i = 0; i < 100; ++i) {
            writeShifted();
            sendShifted();
        }
        ASSERT_NO_FATAL_FAILURE(flush());
    }

    // Phase 4: buffers of several MiB, grown over the stale bytes, with a large hole after each shift
    for (int batch = 0; batch < 3; ++batch) {
        for (int i = 0; i < 6; ++i) {
            sendText(rng() % 41, 'x');
            sendBytes((1 << 20) + 5, static_cast<char>('a' + i));
        }
        ASSERT_NO_FATAL_FAILURE(flush());
    }
    setup.Stop();

    ASSERT_EQ(received.size(), frames.size());
    for (size_t i = 0; i < frames.size(); ++i) {
        ASSERT_EQ(received[i].MessageId, frames[i].MessageId);
        ASSERT_TRUE(received[i].Payload == frames[i].Payload);
        if (frames[i].Aligned) {
            ASSERT_TRUE(received[i].Aligned);
        }
    }
}

// An id in the padding bits would break the stream, even with an empty blob
template<typename TPoller>
void test_pool_node_rejects_message_id_with_padding_bits() {
    TLoop<TPoller> loop;
    TMessagesFactory factory;
    TPoolSetup<TPoller> setup(loop, factory, GetFreePort());
    auto& node = setup.Node;
    bool thrown = false;
    try {
        node.Send(TEnvelope{.Sender = Sender, .Recipient = Recipient, .MessageId = MaxMessageId + 1});
    } catch (const std::invalid_argument&) {
        thrown = true;
    }
    ASSERT_TRUE(thrown);
    ASSERT_EQ(LockedOffset(node), 0u);
    node.Send(TEnvelope{.Sender = Sender, .Recipient = Recipient, .MessageId = MaxMessageId});
    ASSERT_EQ(LockedOffset(node), sizeof(THeader));
    // The offset does not go back when the frames are handed to the writer
    node.Drain();
    ASSERT_EQ(LockedOffset(node), sizeof(THeader));
}

// The node is destroyed with a write blocked in the socket and frames queued behind it
template<typename TPoller>
void test_pool_node_destroyed_during_blocked_write() {
    TLoop<TPoller> loop;
    loop.Poller().SetMaxDuration(std::chrono::milliseconds(1));
    TMessagesFactory factory;
    RegisterTypes(factory);
    const int port = GetFreePort();
    TPeer<TPoller> peer(loop.Poller(), port);
    peer.SetReadLimit(0, 0);
    {
        TPoolSetup<TPoller> setup(loop, factory, port);
        INode& node = setup.Node;
        // Whole frames of the test thread
        auto& out = setup.Frames();
        const uint32_t large = 64 << 20;
        auto buf = out.Acquire(sizeof(THeader) + large);
        const THeader header{Sender, Recipient, TText::MessageId, large};
        std::memcpy(buf.data(), &header, sizeof(header));
        out.Commit(sizeof(THeader) + large);
        node.Drain();
        ASSERT_TRUE(Pump(loop, [&] { return peer.Accepted() == 1; }));
        PumpFor(loop, std::chrono::milliseconds(200));
        std::mt19937 rng(29);
        for (int r = 0; r < 10; ++r) {
            WriteRound(out, rng, r);
            node.Drain();
        }
        WriteRound(out, rng, 10);
    }
    ASSERT_EQ(peer.Accepted(), 1u);
}

// A Near probe is sized on the producer side and written and destroyed by the writer of the node,
// in its place among the frames around it: the stream is the one TNode writes. A probe
// that cannot be sized throws to the sender and leaves no frame.
template<typename TPoller>
void test_pool_node_defers_payloads() {
    TProbeLog plainLog;
    TProbeLog testedLog;
    std::string plain;
    std::string tested;
    int plainThrown = 0;
    int testedThrown = 0;
    ASSERT_NO_FATAL_FAILURE((RunProbes<TPoller, TPlainSetup<TPoller>>(plain, plainLog, plainThrown)));
    ASSERT_NO_FATAL_FAILURE((RunProbes<TPoller, TPoolSetup<TPoller>>(tested, testedLog, testedThrown)));
    ASSERT_TRUE(plain == tested);
    ASSERT_EQ(plainThrown, 4);
    ASSERT_EQ(testedThrown, 4);

    const auto producer = std::this_thread::get_id();
    ASSERT_EQ(testedLog.Sized.size(), 204u);
    for (const auto& id : testedLog.Sized) {
        ASSERT_TRUE(id == producer);
    }
    ASSERT_EQ(testedLog.Written.size(), 200u);
    const auto io = testedLog.Written.front();
    ASSERT_TRUE(io != producer);
    for (const auto& id : testedLog.Written) {
        ASSERT_TRUE(id == io);
    }
    // The rejected probes die in Send, the others after their write
    ASSERT_EQ(testedLog.Destroyed.size(), 204u);
    ASSERT_EQ(std::count(testedLog.Destroyed.begin(), testedLog.Destroyed.end(), producer), 4);
    ASSERT_EQ(std::count(testedLog.Destroyed.begin(), testedLog.Destroyed.end(), io), 200);
}

// A non-POD type without a payload writer is serialized in Send, as by TNode
template<typename TPoller>
void test_pool_node_serializes_other_payloads_at_once() {
    TProbeLog plainLog;
    TProbeLog testedLog;
    std::string plain;
    std::string tested;
    int plainThrown = 0;
    int testedThrown = 0;
    const TProbeRun run{.Writer = false};
    ASSERT_NO_FATAL_FAILURE((RunProbes<TPoller, TPlainSetup<TPoller>>(plain, plainLog, plainThrown, run)));
    ASSERT_NO_FATAL_FAILURE((RunProbes<TPoller, TPoolSetup<TPoller>>(tested, testedLog, testedThrown, run)));
    ASSERT_TRUE(plain == tested);
    ASSERT_EQ(testedThrown, 4);
    const auto producer = std::this_thread::get_id();
    ASSERT_EQ(testedLog.Written.size(), 200u);
    ASSERT_EQ(std::count(testedLog.Written.begin(), testedLog.Written.end(), producer), 200);
    ASSERT_EQ(std::count(testedLog.Destroyed.begin(), testedLog.Destroyed.end(), producer), 204);
}

// Types registered on the producer thread while the writer of the node writes deferred payloads:
// the writer does not read the factory, so the stream is still that of TNode
template<typename TPoller>
void test_pool_node_registers_types_while_running() {
    TProbeLog plainLog;
    TProbeLog testedLog;
    std::string plain;
    std::string tested;
    int plainThrown = 0;
    int testedThrown = 0;
    const TProbeRun run{.LateTypes = true};
    ASSERT_NO_FATAL_FAILURE((RunProbes<TPoller, TPlainSetup<TPoller>>(plain, plainLog, plainThrown, run)));
    ASSERT_NO_FATAL_FAILURE((RunProbes<TPoller, TPoolSetup<TPoller>>(tested, testedLog, testedThrown, run)));
    ASSERT_TRUE(plain == tested);
    ASSERT_EQ(testedLog.Written.size(), 200u);
    ASSERT_TRUE(testedLog.Written.front() != std::this_thread::get_id());
}

// The node is destroyed while a write blocks: the probes queued behind it are destroyed
// with it, none of them written
template<typename TPoller>
void test_pool_node_destroys_deferred_payloads() {
    TProbeLog log;
    TLoop<TPoller> loop;
    loop.Poller().SetMaxDuration(std::chrono::milliseconds(1));
    TMessagesFactory factory;
    RegisterTypes(factory);
    factory.RegisterPayloadWriter<TProbe>();
    const int port = GetFreePort();
    TPeer<TPoller> peer(loop.Poller(), port);
    peer.SetReadLimit(0, 0);
    {
        TPoolSetup<TPoller> setup(loop, factory, port);
        INode& node = setup.Node;
        // Whole frames of the test thread
        auto& out = setup.Frames();
        const uint32_t large = 64 << 20;
        auto buf = out.Acquire(sizeof(THeader) + large);
        const THeader header{Sender, Recipient, TText::MessageId, large};
        std::memcpy(buf.data(), &header, sizeof(header));
        out.Commit(sizeof(THeader) + large);
        node.Drain();
        ASSERT_TRUE(Pump(loop, [&] { return peer.Accepted() == 1; }));
        PumpFor(loop, std::chrono::milliseconds(200));
        TAllocator alloc;
        for (int r = 0; r < 10; ++r) {
            SendProbe(node, alloc, log, std::string(64 * 1024, 'p'));
            node.Drain();
        }
        SendProbe(node, alloc, log, "current");
    }
    ASSERT_TRUE(log.Written.empty());
    ASSERT_EQ(log.Destroyed.size(), 11u);
}

// Producers write numbered frames, small ones and frames up to 256 KiB, while the writer
// thread sends them. Every frame arrives intact, aligned and in the order of its producer.
template<typename TPoller>
void test_pool_node_stress_many_producers() {
    const uint32_t producerCount = 4;
    const uint32_t perProducer = 2000;
    TLoop<TPoller> loop;
    loop.Poller().SetMaxDuration(std::chrono::milliseconds(1));
    TMessagesFactory factory;
    RegisterTypes(factory);
    const int port = GetFreePort();
    TStressChecker checker(producerCount, true);
    TPeer<TPoller> peer(loop.Poller(), port);
    peer.OnData = [&](size_t index, const char* data, size_t size) {
        checker.Feed(index, data, size);
    };
    TPoolSetup<TPoller> setup(loop, factory, port);
    auto& node = setup.Node;

    std::vector<std::thread> producers;
    for (uint32_t p = 0; p < producerCount; ++p) {
        producers.emplace_back([&node, p, perProducer] {
            TAllocator alloc;
            std::mt19937 rng(100 + p);
            for (uint32_t seq = 0; seq < perProducer; ++seq) {
                WriteStressFrame(node, alloc, rng, p, seq);
            }
            node.Drain();
        });
    }
    const size_t total = size_t(producerCount) * perProducer;
    const bool complete = Pump(loop, [&] { return checker.Frames == total || !checker.Error.empty(); }, std::chrono::seconds(300));
    for (auto& producer : producers) {
        producer.join();
    }
    setup.Stop();
    ASSERT_TRUE(checker.Error.empty()) << checker.Error;
    ASSERT_TRUE(complete);
    ASSERT_EQ(peer.Accepted(), 1u);
}

// Both Drain paths at once: a task on the home loop frames and drains, so the writer runs inline
// there, while producer threads drain by a post. The home is loop 1 of 2, not the first loop.
template<typename TPoller>
void test_pool_node_drains_from_home_loop_and_threads() {
    using TSetup = TPoolSetup<TPoller, 2, 1>;
    TLoop<TPoller> loop;
    loop.Poller().SetMaxDuration(std::chrono::milliseconds(1));
    TMessagesFactory factory;
    RegisterTypes(factory);
    const int port = GetFreePort();
    const uint32_t threads = 3;
    const uint32_t perProducer = 2000;
    TStressChecker checker(threads + 1, true);
    TPeer<TPoller> peer(loop.Poller(), port);
    peer.OnData = [&](size_t index, const char* data, size_t size) {
        checker.Feed(index, data, size);
    };
    TSetup setup(loop, factory, port);
    auto& node = setup.Node;

    std::atomic<bool> homeDone = false;
    auto home = [](TSetup& setup, uint32_t producer, uint32_t count, std::atomic<bool>& done) -> TFuture<void, TLazyDetachedPolicy> {
        TAllocator alloc;
        std::mt19937 rng(100 + producer);
        for (uint32_t seq = 0; seq < count; ++seq) {
            WriteStressFrame(setup.Node, alloc, rng, producer, seq);
            if (seq % 16 == 15) {
                setup.Node.Drain();
                // The loop runs the writer's write and the posts of the threads in between
                co_await setup.Pool.Poller(1).Yield();
            }
        }
        setup.Node.Drain();
        done = true;
    };
    setup.Pool.Submit(1, home(setup, threads, perProducer, homeDone));
    std::vector<std::thread> producers;
    for (uint32_t p = 0; p < threads; ++p) {
        producers.emplace_back([&node, p, perProducer] {
            TAllocator alloc;
            std::mt19937 rng(100 + p);
            for (uint32_t seq = 0; seq < perProducer; ++seq) {
                WriteStressFrame(node, alloc, rng, p, seq);
            }
            node.Drain();
        });
    }
    const size_t total = size_t(threads + 1) * perProducer;
    const bool complete = Pump(loop, [&] { return checker.Frames == total || !checker.Error.empty(); }, std::chrono::seconds(300));
    for (auto& producer : producers) {
        producer.join();
    }
    // The task must not stay on a stopped loop: a detached coroutine there leaks
    ASSERT_TRUE(Pump(loop, [&] { return homeDone.load(); }));
    setup.Stop();
    ASSERT_TRUE(checker.Error.empty()) << checker.Error;
    ASSERT_TRUE(complete);
    ASSERT_EQ(peer.Accepted(), 1u);
}

// The peer resets the connection again and again while a producer writes. A reset loses
// frames, but every new stream starts at a frame boundary and keeps the payloads aligned.
template<typename TPoller>
void test_pool_node_stress_reconnects() {
    constexpr size_t resets = 6;
    constexpr size_t bytesBeforeReset = 2 * 1024 * 1024;
    TLoop<TPoller> loop;
    loop.Poller().SetMaxDuration(std::chrono::milliseconds(1));
    TMessagesFactory factory;
    RegisterTypes(factory);
    const int port = GetFreePort();
    TStressChecker checker(1, false);
    std::vector<size_t> received;
    TPeer<TPoller> peer(loop.Poller(), port);
    peer.OnData = [&](size_t index, const char* data, size_t size) {
        checker.Feed(index, data, size);
        received.resize(std::max(received.size(), index + 1));
        received[index] += size;
    };
    TPoolSetup<TPoller> setup(loop, factory, port);
    auto& node = setup.Node;

    std::atomic<bool> finish = false;
    std::atomic<bool> done = false;
    std::atomic<uint32_t> seen = 0;
    std::thread producer([&node, &finish, &done, &seen] {
        TAllocator alloc;
        std::mt19937 rng(200);
        for (uint32_t seq = 0; !finish.load(); ++seq) {
            WriteStressFrame(node, alloc, rng, 0, seq);
            // Bounds the backlog by the progress of the peer, but not forever: a reset loses frames
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(20);
            while (seq > seen.load() + 2000 && !finish.load() && std::chrono::steady_clock::now() < deadline) {
                std::this_thread::sleep_for(std::chrono::microseconds(200));
            }
        }
        // Any frame may be lost, the last one too
        while (!done.load()) {
            {
                std::lock_guard guard(node.ProducerLock());
                WriteEnd(node);
            }
            node.Drain();
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    });
    size_t reset = 0;
    const bool complete = Pump(loop, [&] {
        seen.store(checker.MaxSeq);
        if (reset < resets && reset < received.size() && received[reset] >= bytesBeforeReset) {
            peer.Reset(reset++);
        }
        if (reset == resets) {
            finish.store(true);
        }
        return checker.Ends > 0 || !checker.Error.empty();
    }, std::chrono::seconds(300));
    finish.store(true);
    done.store(true);
    producer.join();
    setup.Stop();
    ASSERT_TRUE(checker.Error.empty()) << checker.Error;
    ASSERT_TRUE(complete);
    ASSERT_EQ(reset, resets);
    ASSERT_TRUE(peer.Accepted() > resets);
}

// The loop of the writer stops while a producer keeps writing and draining; then the node is
// destroyed with whatever is left in its queues and its socket.
template<typename TPoller>
void test_pool_node_stop_under_load() {
    for (int iteration = 0; iteration < 10; ++iteration) {
        TLoop<TPoller> loop;
        loop.Poller().SetMaxDuration(std::chrono::milliseconds(1));
        TMessagesFactory factory;
        RegisterTypes(factory);
        const int port = GetFreePort();
        size_t received = 0;
        TPeer<TPoller> peer(loop.Poller(), port);
        peer.OnData = [&](size_t, const char*, size_t size) {
            received += size;
        };
        std::atomic<bool> done = false;
        std::thread producer;
        {
            TPoolSetup<TPoller> setup(loop, factory, port);
            producer = std::thread([&node = setup.Node, &done] {
                TAllocator alloc;
                std::mt19937 rng(300);
                for (uint32_t seq = 0; !done.load(); ++seq) {
                    WriteStressFrame(node, alloc, rng, 0, seq);
                }
            });
            const bool running = Pump(loop, [&] { return received > size_t(1 + iteration % 3) * 1024 * 1024; });
            setup.Stop();
            // The producer still hands frames over and wakes the stopped loop
            PumpFor(loop, std::chrono::milliseconds(5));
            done.store(true);
            producer.join();
            ASSERT_TRUE(running);
        }
    }
}

#endif // _WIN32

#define my_unit_test(f, a) RegisterTest(#f, #a, f<a>)
#define my_unit_test2(f, a, b) my_unit_test(f, a); my_unit_test(f, b)
#define my_unit_test3(f, a, b, c) my_unit_test2(f, a, b); my_unit_test(f, c)
#define my_unit_test4(f, a, b, c, d) my_unit_test3(f, a, b, c); my_unit_test(f, d)

#ifdef __linux__
#ifdef HAVE_URING
#define my_unit_poller(f) my_unit_test4(f, TSelect, TPoll, TEPoll, TUring)
#else
#define my_unit_poller(f) my_unit_test3(f, TSelect, TPoll, TEPoll)
#endif
#elif defined(__APPLE__) || defined(__FreeBSD__)
#define my_unit_poller(f) my_unit_test3(f, TSelect, TPoll, TKqueue)
#else
#define my_unit_poller(f) my_unit_test2(f, TSelect, TPoll)
#endif

int main(int argc, char* argv[]) {
    TInitializer init;

    testing::InitGoogleTest(&argc, argv);

#ifndef _WIN32
    ADD_TEST(my_unit_poller, test_pool_node_stream_equals_node);
    ADD_TEST(my_unit_poller, test_pool_node_filler_on_reconnect_equals_node);
    ADD_TEST(my_unit_poller, test_pool_node_unaligned_reconnect_equals_node);
    ADD_TEST(my_unit_poller, test_pool_node_reconnects_to_dead_peer);
    ADD_TEST(my_unit_poller, test_pool_node_survives_non_std_connect_error);
    ADD_TEST(my_unit_poller, test_pool_node_connects_on_request);
    ADD_TEST(my_unit_poller, test_pool_node_drains_at_once_on_home_loop);
    ADD_TEST(my_unit_poller, test_pool_node_buffers_grow_keeping_frames);
    ADD_TEST(my_unit_poller, test_pool_node_rejects_message_id_with_padding_bits);
    ADD_TEST(my_unit_poller, test_pool_node_destroyed_during_blocked_write);
    ADD_TEST(my_unit_poller, test_pool_node_defers_payloads);
    ADD_TEST(my_unit_poller, test_pool_node_serializes_other_payloads_at_once);
    ADD_TEST(my_unit_poller, test_pool_node_registers_types_while_running);
    ADD_TEST(my_unit_poller, test_pool_node_destroys_deferred_payloads);
    ADD_TEST(my_unit_poller, test_pool_node_stress_many_producers);
    ADD_TEST(my_unit_poller, test_pool_node_drains_from_home_loop_and_threads);
    ADD_TEST(my_unit_poller, test_pool_node_stress_reconnects);
    ADD_TEST(my_unit_poller, test_pool_node_stop_under_load);
#endif

    return RUN_ALL_TESTS();
}
