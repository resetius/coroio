#include <coroio/actors/pool_actorsystem.hpp>
#include <coroio/loop_pool.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <functional>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <coroio/all.hpp>
#include <coroio/actors/actorsystem.hpp>
#include <coroio/loop_thread.hpp>

#include "testlib.h"

using namespace NNet;
using namespace NNet::NActors;

#ifndef _WIN32

struct TText {
    static constexpr TMessageId MessageId = 60;
    std::string Value;
};

struct TAlignedText {
    static constexpr TMessageId MessageId = 61;
    static constexpr size_t PayloadAlignment = 16;
    std::string Value;
};

struct TPing {
    static constexpr TMessageId MessageId = 62;
    static constexpr size_t PayloadAlignment = 16;
    uint64_t Seq;
    uint64_t Check;
};

struct TPong {
    static constexpr TMessageId MessageId = 63;
    uint64_t Seq;
    uint64_t Check;
};

// Remembers the thread that deserialized it; a payload "BAD" does not deserialize
struct TTraced {
    static constexpr TMessageId MessageId = 64;
    std::string Value;
    std::thread::id ReadOn;
};

// Sent as a Near blob, so a TPoolNode defers it; the TMark of the same Seq follows it
struct TBulk {
    static constexpr TMessageId MessageId = 65;
    uint64_t Seq = 0;
    std::string Value;
    std::thread::id ReadOn;
};

// Aligned: it follows bulks of any size, and the V2 reader leaves an unaligned POD unaligned
struct TMark {
    static constexpr TMessageId MessageId = 66;
    static constexpr size_t PayloadAlignment = 16;
    uint64_t Seq;
};

// Fails to size the payload "BAD", so its typed send throws after the frame was begun
struct TFragile {
    static constexpr TMessageId MessageId = 67;
    std::string Value;
};

struct TGo {
    static constexpr TMessageId MessageId = 68;
};

struct TNext {
    static constexpr TMessageId MessageId = 70;
    uint64_t Seq;
};

struct TLocalOnly {
    static constexpr TMessageId MessageId = 71;
    using LocalMessage = void;
    uint64_t Value;
};

namespace NNet::NActors {

template<>
size_t SerializedSize<TText>(const TText& obj) {
    return obj.Value.size();
}

template<>
void DeserializeFrom<TText>(TText& obj, TBlob& blob) {
    obj.Value.assign(static_cast<const char*>(blob.Data.get()), blob.Size);
}

template<>
void DeserializeFrom<TAlignedText>(TAlignedText& obj, TBlob& blob) {
    obj.Value.assign(static_cast<const char*>(blob.Data.get()), blob.Size);
}

template<>
size_t SerializedSize<TTraced>(const TTraced& obj) {
    return obj.Value.size();
}

template<>
void SerializeTo<TTraced>(const TTraced& obj, std::span<char> out) {
    std::memcpy(out.data(), obj.Value.data(), out.size());
}

template<>
void DeserializeFrom<TTraced>(TTraced& obj, TBlob& blob) {
    obj.Value.assign(static_cast<const char*>(blob.Data.get()), blob.Size);
    if (obj.Value == "BAD") {
        throw std::runtime_error("bad payload");
    }
    obj.ReadOn = std::this_thread::get_id();
}

template<>
size_t SerializedSize<TBulk>(const TBulk& obj) {
    return sizeof(obj.Seq) + obj.Value.size();
}

template<>
void SerializeTo<TBulk>(const TBulk& obj, std::span<char> out) {
    std::memcpy(out.data(), &obj.Seq, sizeof(obj.Seq));
    std::memcpy(out.data() + sizeof(obj.Seq), obj.Value.data(), obj.Value.size());
}

template<>
void DeserializeFrom<TBulk>(TBulk& obj, TBlob& blob) {
    if (blob.Size < sizeof(obj.Seq)) {
        throw std::runtime_error("short bulk");
    }
    const char* data = static_cast<const char*>(blob.Data.get());
    std::memcpy(&obj.Seq, data, sizeof(obj.Seq));
    obj.Value.assign(data + sizeof(obj.Seq), blob.Size - sizeof(obj.Seq));
    obj.ReadOn = std::this_thread::get_id();
}

template<>
void SerializeTo<TText>(const TText& obj, std::span<char> out) {
    std::memcpy(out.data(), obj.Value.data(), out.size());
}

template<>
size_t SerializedSize<TAlignedText>(const TAlignedText& obj) {
    return obj.Value.size();
}

template<>
void SerializeTo<TAlignedText>(const TAlignedText& obj, std::span<char> out) {
    std::memcpy(out.data(), obj.Value.data(), out.size());
}

template<>
size_t SerializedSize<TFragile>(const TFragile& obj) {
    if (obj.Value == "BAD") {
        throw std::runtime_error("fragile: no size");
    }
    return obj.Value.size();
}

template<>
void SerializeTo<TFragile>(const TFragile& obj, std::span<char> out) {
    std::memcpy(out.data(), obj.Value.data(), out.size());
}

} // namespace NNet::NActors

namespace {

constexpr TNodeId LocalNode = 1;
constexpr TNodeId RemoteNode = 2;
constexpr TNodeId OtherNode = 3;

// For the blobs of Near objects that the tests send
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

// Mostly small payloads; every 64th one is between 64 and 256 KiB
size_t MixedSize(uint32_t seq) {
    return seq % 64 == 63 ? 64 * 1024 + (seq * 7919) % (192 * 1024) : (seq * 31) % 200;
}

std::string MakePayload(uint32_t connection, uint32_t seq, size_t size) {
    return std::to_string(connection) + ":" + std::to_string(seq) + ":"
        + std::string(size, static_cast<char>('a' + (connection * 7 + seq) % 26));
}

// Odd frames ask for an aligned payload
TMessageId MessageIdOf(uint32_t seq) {
    return seq % 2 ? TAlignedText::MessageId : TText::MessageId;
}

TActorId SenderOf(uint32_t connection) {
    return TActorId(RemoteNode, connection + 1, 1);
}

void WriteFrame(TVectorStream& stream, TActorId recipient, uint32_t connection, uint32_t seq, size_t size) {
    auto payload = MakePayload(connection, seq, size);
    if (MessageIdOf(seq) == TAlignedText::MessageId) {
        SerializeFarInplace<TAlignedText>(stream, SenderOf(connection), recipient, TAlignedText{std::move(payload)});
    } else {
        SerializeFarInplace<TText>(stream, SenderOf(connection), recipient, TText{std::move(payload)});
    }
}

// The stream of one connection: frames 0, 1, ... in order
std::string MakeStream(TActorId recipient, uint32_t connection, uint32_t frames) {
    TVectorStream stream;
    for (uint32_t seq = 0; seq < frames; ++seq) {
        WriteFrame(stream, recipient, connection, seq, MixedSize(seq));
    }
    return stream.Data;
}

// What TRecorder has seen of the connections; one handler at a time writes it
struct TRecord {
    explicit TRecord(size_t connections)
        : Next(connections)
    { }

    void Fail(const std::string& error) {
        if (!Failed.exchange(true)) {
            Error = error;
        }
    }

    std::vector<uint32_t> Next;
    // The inbound deserializes TText and TAlignedText, so the actor gets Near blobs
    bool Near = false;
    // Atomic: the test thread waits for them while actors run on other threads
    std::atomic<size_t> Received = 0;
    std::atomic<bool> Failed = false;
    // Read once the actors have stopped
    std::string Error;
};

// Checks that every connection delivers its frames intact and in order
class TRecorder : public IActor {
public:
    explicit TRecorder(TRecord& record)
        : Record(record)
    { }

    void Receive(TMessageId messageId, TBlob blob, TActorContext::TPtr ctx) override {
        const uint32_t connection = ctx->Sender().ActorId() - 1;
        if (connection >= Record.Next.size()) {
            Record.Fail("unknown sender " + ctx->Sender().ToString());
            return;
        }
        const uint32_t seq = Record.Next[connection]++;
        const std::string expected = MakePayload(connection, seq, MixedSize(seq));
        const std::string frame = "frame " + std::to_string(seq) + " of connection " + std::to_string(connection);
        const bool near = blob.Type == TBlob::PointerType::Near;
        std::string_view payload(static_cast<const char*>(blob.Data.get()), blob.Size);
        if (near) {
            payload = messageId == TText::MessageId
                ? std::string_view(static_cast<const TText*>(blob.Data.get())->Value)
                : std::string_view(static_cast<const TAlignedText*>(blob.Data.get())->Value);
        }
        if (messageId != MessageIdOf(seq) || near != Record.Near || payload != expected) {
            Record.Fail(frame + " differs");
        }
        if (!near && messageId == TAlignedText::MessageId && reinterpret_cast<uintptr_t>(blob.Data.get()) % 16 != 0) {
            Record.Fail(frame + " is not aligned");
        }
        ++Record.Received;
    }

    TRecord& Record;
};

// Waits on the test thread without running any loop
template<typename TPredicate>
bool WaitUntil(TPredicate predicate, std::chrono::milliseconds timeout = std::chrono::seconds(60)) {
    const auto deadline = TClock::now() + timeout;
    while (!predicate()) {
        if (TClock::now() > deadline) {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return true;
}

template<typename TPoller>
typename TPoller::TSocket Listen(TPoller& poller, const TAddress& address) {
    typename TPoller::TSocket listener(poller, address.Domain());
    listener.Bind(address);
    listener.Listen();
    return listener;
}

// Deserializes the payloads of the test streams
void RegisterTexts(TMessagesFactory& factory) {
    factory.RegisterDeserializer<TText>();
    factory.RegisterDeserializer<TAlignedText>();
}

/// Writes prepared streams to `address` from a thread of its own, one connection per
/// stream, in pieces of 64 KiB. After its stream a connection shuts its side down and
/// waits for the inbound to close the other one.
template<typename TPoller>
class TClients {
public:
    using TSocket = typename TPoller::TSocket;

    TClients(const TAddress& address, std::vector<std::string> streams)
        : Streams_(std::move(streams))
        , Written_(Streams_.size())
        , Ended_(Streams_.size())
    {
        Sockets_.reserve(Streams_.size());
        for (size_t i = 0; i < Streams_.size(); ++i) {
            Sockets_.emplace_back(Io_.Poller(), address.Domain());
        }
        for (size_t i = 0; i < Streams_.size(); ++i) {
            Writers_.push_back(Write(i, address));
        }
        Io_.Start();
    }

    ~TClients() {
        Stop();
    }

    void Stop() {
        Io_.Stop();
        Io_.Join();
    }

    /// Bytes of stream `index` written so far. Any thread.
    size_t Written(size_t index) const {
        return Written_[index].load();
    }

    size_t Size(size_t index) const {
        return Streams_[index].size();
    }

    /// The inbound has closed connection `index`. Any thread.
    bool Ended(size_t index) const {
        return Ended_[index].load();
    }

private:
    TFuture<void> Write(size_t index, TAddress address) {
        auto& socket = Sockets_[index];
        const auto& stream = Streams_[index];
        co_await socket.Connect(address);
        constexpr size_t piece = 64 * 1024;
        for (size_t pos = 0; pos < stream.size(); pos += piece) {
            const size_t size = std::min(piece, stream.size() - pos);
            co_await TByteWriter(socket).Write(stream.data() + pos, size);
            Written_[index] += size;
        }
        ::shutdown(socket.Fd(), SHUT_WR);
        char byte;
        while (co_await socket.ReadSome(&byte, 1) != 0) {
        }
        Ended_[index] = true;
        socket.Close();
    }

    TLoopThread<TPoller> Io_;
    std::vector<std::string> Streams_;
    std::vector<std::atomic<size_t>> Written_;
    std::vector<std::atomic<bool>> Ended_;
    std::vector<TSocket> Sockets_;
    std::vector<TFuture<void>> Writers_;
};

// The first failure of actors that run on any thread; read Text once they have stopped
struct TFailure {
    void Fail(const std::string& error) {
        if (!Failed.exchange(true)) {
            Text = error;
        }
    }

    std::atomic<bool> Failed = false;
    std::string Text;
};

// Replies that one handler at a time adds; the test thread waits for their count
struct TReplies {
    // Returns the count with `reply`
    size_t Add(const TPong& reply) {
        Items.push_back(reply);
        Count.store(Items.size(), std::memory_order_release);
        return Items.size();
    }

    // Read once the actors have stopped
    std::vector<TPong> Items;
    std::atomic<size_t> Count = 0;
};

class TPonger : public IBehaviorActor, public TBehavior<TPonger, TPing> {
public:
    TPonger() {
        Become(this);
    }

    void Receive(TPing&& ping, TBlob, TActorContext::TPtr ctx) {
        ctx->Send<TPong>(ctx->Sender(), TPong{ping.Seq, ping.Check});
    }

    void HandleUnknownMessage(TMessageId, TBlob, TActorContext::TPtr) {
    }
};

// Sends `sequential` pings one after another, then `burst` pings at once
class TPinger : public IBehaviorActor, public TBehavior<TPinger, TPong> {
public:
    TPinger(TActorId ponger, uint64_t sequential, uint64_t burst, TReplies& replies)
        : Ponger(ponger)
        , Sequential(sequential)
        , Burst(burst)
        , Replies(replies)
    {
        Become(this);
    }

    void Receive(TPong&& reply, TBlob, TActorContext::TPtr ctx) {
        const uint64_t seq = Replies.Add(reply);
        if (seq < Sequential) {
            ctx->Send<TPing>(Ponger, TPing{seq, seq * 3});
        } else if (seq == Sequential) {
            for (uint64_t i = 0; i < Burst; ++i) {
                ctx->Send<TPing>(Ponger, TPing{seq + i, (seq + i) * 3});
            }
        }
    }

    void HandleUnknownMessage(TMessageId, TBlob, TActorContext::TPtr) {
    }

    TActorId Ponger;
    uint64_t Sequential;
    uint64_t Burst;
    TReplies& Replies;
};

// Checks that every TMark comes after the TBulk of its Seq, which the node of the sender deferred
// and the inbound deserialized on a thread other than `notReadOn`; answers each TMark with a TPong
class TBulkPonger : public IBehaviorActor, public TBehavior<TBulkPonger, TBulk, TMark> {
public:
    TBulkPonger(std::thread::id notReadOn, TFailure& failure)
        : NotReadOn(notReadOn)
        , Failure(failure)
    {
        Become(this);
    }

    void Receive(TBulk&& bulk, TBlob blob, TActorContext::TPtr) {
        if (blob.Type != TBlob::PointerType::Near || bulk.ReadOn == NotReadOn) {
            Failure.Fail("bulk " + std::to_string(bulk.Seq) + " was not deserialized by the inbound");
        }
        if (bulk.Seq != Bulks || bulk.Value != std::string(BulkSize(bulk.Seq), static_cast<char>('a' + bulk.Seq % 26))) {
            Failure.Fail("bulk " + std::to_string(Bulks) + " differs");
        }
        ++Bulks;
    }

    void Receive(TMark&& mark, TBlob, TActorContext::TPtr ctx) {
        if (mark.Seq + 1 != Bulks) {
            Failure.Fail("mark " + std::to_string(mark.Seq) + " after " + std::to_string(Bulks) + " bulks");
        }
        ctx->Send<TPong>(ctx->Sender(), TPong{mark.Seq, mark.Seq * 3});
    }

    void HandleUnknownMessage(TMessageId, TBlob, TActorContext::TPtr) {
    }

    static size_t BulkSize(uint64_t seq) {
        return seq % 16 == 15 ? 100 * 1024 + seq : seq % 300;
    }

private:
    std::thread::id NotReadOn;
    TFailure& Failure;
    uint64_t Bulks = 0;
};

class TPongCollector : public IBehaviorActor, public TBehavior<TPongCollector, TPong> {
public:
    explicit TPongCollector(TReplies& replies)
        : Replies(replies)
    {
        Become(this);
    }

    void Receive(TPong&& reply, TBlob, TActorContext::TPtr) {
        Replies.Add(reply);
    }

    void HandleUnknownMessage(TMessageId, TBlob, TActorContext::TPtr) {
    }

    TReplies& Replies;
};

constexpr size_t Loops = 3;

// The inbound of a pool actor system, read on its loops; counts the failures the transport logs
template<typename TPoller>
struct TServeSetup {
    // With a factory, the loops deserialize what they can
    explicit TServeSetup(const TMessagesFactory* factory = nullptr, size_t loops = Loops)
        : Pool(loops)
        , System(Pool, LocalNode, [this](const std::string& message) {
            Closed += message.find("InboundConnection") != std::string::npos;
            Dropped += message.find("different node") != std::string::npos;
            Undecodable += message.find("Cannot deserialize") != std::string::npos;
        })
        , Address("127.0.0.1", GetFreePort())
    {
        if (factory) {
            System.Serve(Listen(Pool.Poller(0), Address), *factory);
        } else {
            System.Serve(Listen(Pool.Poller(0), Address));
        }
    }

    // The loops stop before the system is destroyed
    ~TServeSetup() {
        Stop();
    }

    void Stop() {
        Pool.Stop();
        Pool.Join();
    }

    TLoopPool<TPoller> Pool;
    std::atomic<int> Closed = 0;
    std::atomic<int> Dropped = 0;
    std::atomic<int> Undecodable = 0;
    TPoolActorSystem<TPoller> System;
    TAddress Address;
};

// A pool actor system of node `id` with the node of its peer on loop 1 % loops, which writes to `peerPort`
template<typename TPoller>
struct TPeerSystem {
    TPeerSystem(TNodeId id, TNodeId peer, int port, int peerPort, TMessagesFactory& factory, size_t loops = Loops)
        : Home(1 % loops)
        , Pool(loops)
        , Resolver(TAddress{"127.0.0.1", 53}, Pool.Poller(Home))
        , System(Pool, id)
    {
        auto& poller = Pool.Poller(Home);
        System.AddNode(peer, std::make_unique<TPoolNode<TPoller>>(Pool, Home, factory, Resolver,
            [&poller](const TAddress& addr) { return typename TPoller::TSocket(poller, addr.Domain()); },
            THostPort("127.0.0.1", peerPort)));
        System.Serve(Listen(Pool.Poller(0), TAddress{"127.0.0.1", port}), factory);
    }

    ~TPeerSystem() {
        Stop();
    }

    void Stop() {
        Pool.Stop();
        Pool.Join();
    }

    const size_t Home;
    TLoopPool<TPoller> Pool;
    TResolver Resolver;
    TPoolActorSystem<TPoller> System;
};

// Two pool actor systems, of nodes 1 and 2, each with the node of the other; `firstLoops` loops for node 1
template<typename TPoller>
struct TPeers {
    explicit TPeers(TMessagesFactory& factory, size_t firstLoops = Loops)
        : Ports{GetFreePort(), GetFreePort()}
        , First(1, 2, Ports[0], Ports[1], factory, firstLoops)
        , Second(2, 1, Ports[1], Ports[0], factory)
    { }

    void Start() {
        First.Pool.Start();
        Second.Pool.Start();
    }

    void Stop() {
        First.Stop();
        Second.Stop();
    }

    int Ports[2];
    TPeerSystem<TPoller> First;
    TPeerSystem<TPoller> Second;
};

} // namespace

// Three connections at once, small and large frames, read on three loops: every connection
// delivers its frames intact, aligned and in order
template<typename TPoller>
void RunPoolDeliversInOrder(bool deserialize) {
    constexpr uint32_t connections = 3;
    constexpr uint32_t frames = 2000;
    TMessagesFactory factory;
    RegisterTexts(factory);
    TServeSetup<TPoller> setup(deserialize ? &factory : nullptr);
    TRecord record(connections);
    record.Near = deserialize;
    const auto recorder = setup.System.Register(std::make_unique<TRecorder>(record));
    setup.Pool.Start();
    std::vector<std::string> streams;
    for (uint32_t c = 0; c < connections; ++c) {
        streams.push_back(MakeStream(recorder, c, frames));
    }
    TClients<TPoller> clients(setup.Address, std::move(streams));

    const bool complete = WaitUntil([&] { return record.Received == connections * frames || record.Failed; });
    const bool closed = WaitUntil([&] { return setup.Closed.load() == int(connections); });
    const bool ended = WaitUntil([&] { return clients.Ended(0) && clients.Ended(1) && clients.Ended(2); });
    clients.Stop();
    setup.Stop();
    ASSERT_TRUE(record.Error.empty()) << record.Error;
    ASSERT_TRUE(complete);
    ASSERT_TRUE(closed);
    ASSERT_TRUE(ended);
}

template<typename TPoller>
void test_pool_transport_delivers_in_order() {
    RunPoolDeliversInOrder<TPoller>(false);
}

// The same with the payloads deserialized on the loops that read them
template<typename TPoller>
void test_pool_transport_deserializes_in_order() {
    RunPoolDeliversInOrder<TPoller>(true);
}

// Registered types arrive as Near blobs deserialized on a loop of the pool, the others as they were
// read; an envelope whose deserializer throws is dropped and logged
template<typename TPoller>
void test_pool_transport_deserializes_registered_types() {
    TMessagesFactory factory;
    factory.RegisterDeserializer<TTraced>();
    TServeSetup<TPoller> setup(&factory);
    struct TSeen {
        TMessageId MessageId;
        bool Near;
        std::string Value;
        std::thread::id ReadOn;
    };
    std::vector<TSeen> seen;
    std::atomic<size_t> count = 0;
    class TCollector : public IActor {
    public:
        TCollector(std::vector<TSeen>& seen, std::atomic<size_t>& count)
            : Seen(seen)
            , Count(count)
        { }

        void Receive(TMessageId messageId, TBlob blob, TActorContext::TPtr) override {
            if (blob.Type == TBlob::PointerType::Near) {
                const auto& traced = *static_cast<const TTraced*>(blob.Data.get());
                Seen.push_back({messageId, true, traced.Value, traced.ReadOn});
            } else {
                Seen.push_back({messageId, false, std::string(static_cast<const char*>(blob.Data.get()), blob.Size), {}});
            }
            Count.store(Seen.size(), std::memory_order_release);
        }

        std::vector<TSeen>& Seen;
        std::atomic<size_t>& Count;
    };
    const auto collector = setup.System.Register(std::make_unique<TCollector>(seen, count));
    setup.Pool.Start();
    TVectorStream stream;
    for (int i = 0; i < 6; ++i) {
        SerializeFarInplace<TTraced>(stream, SenderOf(0), collector, TTraced{.Value = "traced-" + std::to_string(i)});
        SerializeFarInplace<TText>(stream, SenderOf(0), collector, TText{"text-" + std::to_string(i)});
        if (i % 2) {
            SerializeFarInplace<TTraced>(stream, SenderOf(0), collector, TTraced{.Value = "BAD"});
        }
    }
    TClients<TPoller> clients(setup.Address, {stream.Data});

    const bool closed = WaitUntil([&] { return setup.Closed.load() == 1; });
    WaitUntil([&] { return count.load() == 12; }, std::chrono::seconds(10));
    clients.Stop();
    setup.Stop();
    ASSERT_TRUE(closed);
    ASSERT_EQ(seen.size(), 12u);
    ASSERT_EQ(setup.Undecodable.load(), 3);
    for (int i = 0; i < 6; ++i) {
        const auto& traced = seen[2 * i];
        ASSERT_EQ(traced.MessageId, TTraced::MessageId);
        ASSERT_TRUE(traced.Near);
        ASSERT_TRUE(traced.Value == "traced-" + std::to_string(i));
        ASSERT_TRUE(traced.ReadOn != std::thread::id{});
        ASSERT_TRUE(traced.ReadOn != std::this_thread::get_id());
        const auto& text = seen[2 * i + 1];
        ASSERT_EQ(text.MessageId, TText::MessageId);
        ASSERT_FALSE(text.Near);
        ASSERT_TRUE(text.Value == "text-" + std::to_string(i));
    }
}

// Envelopes for another node are dropped and logged; the others arrive
template<typename TPoller>
void test_pool_transport_drops_envelopes_for_other_nodes() {
    TServeSetup<TPoller> setup;
    TRecord record(1);
    const auto recorder = setup.System.Register(std::make_unique<TRecorder>(record));
    setup.Pool.Start();
    const TActorId other(OtherNode, recorder.ActorId(), recorder.Cookie());
    TVectorStream stream;
    for (uint32_t seq = 0; seq < 3; ++seq) {
        WriteFrame(stream, recorder, 0, seq, MixedSize(seq));
        WriteFrame(stream, other, 0, 100 + seq, 10);
    }
    TClients<TPoller> clients(setup.Address, {stream.Data});

    const bool closed = WaitUntil([&] { return setup.Closed.load() == 1; });
    WaitUntil([&] { return record.Received == 3; }, std::chrono::seconds(10));
    clients.Stop();
    setup.Stop();
    ASSERT_TRUE(closed);
    ASSERT_TRUE(record.Error.empty()) << record.Error;
    ASSERT_EQ(record.Received.load(), 3u);
    ASSERT_EQ(setup.Dropped.load(), 3);
}

// A connection that has finished closes its socket at once, on whichever loop read it
template<typename TPoller>
void test_pool_transport_closes_connections() {
    constexpr uint32_t connections = 6;
    TServeSetup<TPoller> setup;
    TRecord record(connections);
    const auto recorder = setup.System.Register(std::make_unique<TRecorder>(record));
    setup.Pool.Start();
    for (uint32_t c = 0; c < connections; ++c) {
        TClients<TPoller> clients(setup.Address, {MakeStream(recorder, c, 10)});
        ASSERT_TRUE(WaitUntil([&] { return setup.Closed.load() == int(c + 1) && record.Received == (c + 1) * 10; }));
        ASSERT_TRUE(WaitUntil([&] { return clients.Ended(0); }, std::chrono::seconds(10)));
    }
    setup.Stop();
    ASSERT_TRUE(record.Error.empty()) << record.Error;
}

// Two pool actor systems talk through their nodes: typed sends from handlers, a sequence
// of pings one after another, then a burst
template<typename TPoller>
void test_pool_transport_actor_systems() {
    constexpr uint64_t sequential = 500;
    constexpr uint64_t burst = 2000;
    TMessagesFactory factory;
    factory.RegisterSerializer<TPing>();
    factory.RegisterSerializer<TPong>();
    TPeers<TPoller> peers(factory);
    TReplies replies;
    const auto ponger = peers.Second.System.RegisterWellKnown(1, std::make_unique<TPonger>());
    const auto pinger = peers.First.System.Register(std::make_unique<TPinger>(ponger, sequential, burst, replies));
    peers.Start();

    peers.First.System.template Send<TPing>(pinger, ponger, TPing{0, 0});
    const bool complete = WaitUntil([&] { return replies.Count.load() == sequential + burst; });
    peers.Stop();
    ASSERT_TRUE(complete);
    for (uint64_t seq = 0; seq < sequential + burst; ++seq) {
        ASSERT_EQ(replies.Items[seq].Seq, seq);
        ASSERT_EQ(replies.Items[seq].Check, seq * 3);
    }
}

// Sends `rounds` pairs to the ponger, 100 per run: a Near TBulk through the blob Send, which the
// node defers, and a TMark through the typed Send, framed at once, from `collector`, which gets
// the pongs. Between the runs it may move to another loop.
class TBulkSender : public IBehaviorActor, public TBehavior<TBulkSender, TNext> {
public:
    TBulkSender(TActorId ponger, TActorId collector, uint64_t rounds)
        : Ponger(ponger)
        , Collector(collector)
        , Rounds(rounds)
    {
        Become(this);
    }

    void Receive(TNext&& next, TBlob, TActorContext::TPtr ctx) {
        const uint64_t end = std::min(next.Seq + 100, Rounds);
        for (uint64_t seq = next.Seq; seq < end; ++seq) {
            TBulk bulk{.Seq = seq, .Value = std::string(TBulkPonger::BulkSize(seq), static_cast<char>('a' + seq % 26))};
            ctx->Send(Ponger, TBulk::MessageId, SerializeNear<TBulk>(Alloc, std::move(bulk)));
            ctx->SendAs<TMark>(Collector, Ponger, TMark{seq});
        }
        if (end < Rounds) {
            ctx->Send<TNext>(ctx->Self(), TNext{end});
        }
    }

    void HandleUnknownMessage(TMessageId, TBlob, TActorContext::TPtr) {
    }

private:
    TActorId Ponger;
    TActorId Collector;
    uint64_t Rounds;
    TAllocator Alloc;
};

// The bulks are written by the writer of the node and deserialized by the loop that reads them;
// every mark arrives after its bulk, and the replies come back in order
template<typename TPoller>
void test_pool_transport_deferred_actor_systems() {
    constexpr uint64_t rounds = 3000;
    TMessagesFactory factory;
    factory.RegisterPayloadWriter<TBulk>();
    factory.RegisterDeserializer<TBulk>();
    factory.RegisterSerializer<TMark>();
    factory.RegisterSerializer<TPong>();
    TPeers<TPoller> peers(factory);
    TFailure failure;
    TReplies replies;
    const auto ponger = peers.Second.System.RegisterWellKnown(1, std::make_unique<TBulkPonger>(std::this_thread::get_id(), failure));
    const auto collector = peers.First.System.Register(std::make_unique<TPongCollector>(replies));
    const auto sender = peers.First.System.Register(std::make_unique<TBulkSender>(ponger, collector, rounds));
    peers.Start();

    peers.First.System.template Send<TNext>(TActorId{}, sender, TNext{0});
    const bool complete = WaitUntil([&] { return replies.Count.load() == rounds || failure.Failed; });
    peers.Stop();
    ASSERT_FALSE(failure.Failed) << failure.Text;
    ASSERT_TRUE(complete);
    for (uint64_t seq = 0; seq < rounds; ++seq) {
        ASSERT_EQ(replies.Items[seq].Seq, seq);
    }
}

// Sends what TGo asks for to the remote `peer`: payloads that fail to size are tried, caught
// or not, among good ones. A frame left begun must not keep the node locked.
class TFragileSender : public IActor {
public:
    TFragileSender(TActorId peer, int part)
        : Peer(peer)
        , Part(part)
    { }

    void Receive(TMessageId, TBlob, TActorContext::TPtr ctx) override {
        const std::string prefix = std::to_string(Part) + ":";
        try {
            ctx->Send<TFragile>(Peer, TFragile{"BAD"});
        } catch (const std::runtime_error&) {
        }
        ctx->Send<TFragile>(Peer, TFragile{prefix + "typed"});
        try {
            ctx->Send<TFragile>(Peer, TFragile{"BAD"});
        } catch (const std::runtime_error&) {
        }
        ctx->Send(Peer, TFragile::MessageId, SerializeNear<TFragile>(Alloc, TFragile{prefix + "blob"}));
        // Not caught: the pool logs it and goes on
        ctx->Send<TFragile>(Peer, TFragile{"BAD"});
    }

private:
    TActorId Peer;
    int Part;
    TAllocator Alloc;
};

// Collects the payloads of what it gets, as text
class TTexts : public IActor {
public:
    TTexts(std::vector<std::string>& texts, std::atomic<size_t>& count)
        : Texts(texts)
        , Count(count)
    { }

    void Receive(TMessageId, TBlob blob, TActorContext::TPtr) override {
        Texts.emplace_back(static_cast<const char*>(blob.Data.get()), blob.Size);
        Count.store(Texts.size(), std::memory_order_release);
    }

    std::vector<std::string>& Texts;
    std::atomic<size_t>& Count;
};

// Handlers on several loops send to one node while their writers throw before Commit: the lock
// of the node is released, and every good frame arrives in the order of its sender
template<typename TPoller>
void test_pool_transport_writer_that_throws_releases_the_node() {
    constexpr int senders = 8;
    TMessagesFactory factory;
    factory.RegisterSerializer<TFragile>();
    TPeers<TPoller> peers(factory);
    std::vector<std::string> texts;
    std::atomic<size_t> count = 0;
    const auto peer = peers.Second.System.RegisterWellKnown(1, std::make_unique<TTexts>(texts, count));
    std::vector<TActorId> ids;
    for (int i = 0; i < senders; ++i) {
        ids.push_back(peers.First.System.Register(std::make_unique<TFragileSender>(peer, i)));
    }
    peers.Start();
    for (int round = 0; round < 3; ++round) {
        for (const auto& id : ids) {
            peers.First.System.template Send<TGo>(id, id);
        }
    }
    const bool complete = WaitUntil([&] { return count.load() == size_t(senders) * 3 * 2; }, std::chrono::seconds(20));
    peers.Stop();
    ASSERT_TRUE(complete);
    std::vector<int> next(senders, 0);
    for (const auto& text : texts) {
        const int part = std::stoi(text);
        ASSERT_TRUE(part >= 0 && part < senders) << text;
        const std::string expected = std::to_string(part) + (next[part] % 2 ? ":blob" : ":typed");
        ASSERT_EQ(text, expected);
        ++next[part];
    }
}

// Sleeps, then sends to `peer`: a typed TFragile and a blob one, from a handler that its timer
// resumed outside a pass of its loop
class TSleepThenSend : public ICoroActor {
public:
    explicit TSleepThenSend(TActorId peer)
        : Peer(peer)
    { }

    TFuture<void> CoReceive(TMessageId, TBlob, TActorContext::TPtr ctx) override {
        co_await ctx->Sleep(std::chrono::milliseconds(1));
        ctx->Send<TFragile>(Peer, TFragile{"typed"});
        ctx->Send(Peer, TFragile::MessageId, SerializeNear<TFragile>(Alloc, TFragile{"blob"}));
    }

private:
    TActorId Peer;
    TAllocator Alloc;
};

// A handler that resumes after Sleep, outside a pass, sends to another node; its loop flushes the node soon
template<typename TPoller>
void test_pool_transport_send_after_suspend() {
    TMessagesFactory factory;
    factory.RegisterSerializer<TFragile>();
    TPeers<TPoller> peers(factory);
    std::vector<std::string> texts;
    std::atomic<size_t> count = 0;
    const auto peer = peers.Second.System.RegisterWellKnown(1, std::make_unique<TTexts>(texts, count));
    const auto sender = peers.First.System.Register(std::make_unique<TSleepThenSend>(peer));
    peers.Start();
    for (int i = 0; i < 20; ++i) {
        peers.First.System.template Send<TGo>(sender, sender);
    }
    const bool complete = WaitUntil([&] { return count.load() == 40; }, std::chrono::seconds(20));
    peers.Stop();
    ASSERT_TRUE(complete);
    for (size_t i = 0; i < texts.size(); ++i) {
        ASSERT_EQ(texts[i], i % 2 ? "blob" : "typed");
    }
}

// On TGo sends `Frames` large frames to `peer`, which keep the writer of the node busy
class TFlooder : public IActor {
public:
    explicit TFlooder(TActorId peer)
        : Peer(peer)
    { }

    void Receive(TMessageId, TBlob, TActorContext::TPtr ctx) override {
        for (int i = 0; i < Frames; ++i) {
            ctx->Send<TFragile>(Peer, TFragile{std::string(64 * 1024, 'f')});
        }
    }

    static constexpr int Frames = 64;
    TActorId Peer;
};

// After a Sleep, so outside a pass, its typed send throws while it is framed: on TGo out of the
// handler, on TNext caught and followed by another Sleep and a good send
class TThrowAfterSleep : public ICoroActor {
public:
    explicit TThrowAfterSleep(TActorId peer)
        : Peer(peer)
    { }

    TFuture<void> CoReceive(TMessageId messageId, TBlob, TActorContext::TPtr ctx) override {
        co_await ctx->Sleep(std::chrono::milliseconds(1));
        if (messageId == TGo::MessageId) {
            ctx->Send<TFragile>(Peer, TFragile{"BAD"});
        }
        try {
            ctx->Send<TFragile>(Peer, TFragile{"BAD"});
        } catch (const std::runtime_error&) {
        }
        co_await ctx->Sleep(std::chrono::milliseconds(1));
        ctx->Send<TFragile>(Peer, TFragile{"good"});
    }

    TActorId Peer;
};

// The handler and the writer of the node share the only loop: a send that throws outside a pass
// must not leave the lock of the node to the writer, which would spin on it for ever
template<typename TPoller>
void test_pool_transport_throw_outside_a_pass_releases_the_node() {
    constexpr int rounds = 5;
    TMessagesFactory factory;
    factory.RegisterSerializer<TFragile>();
    TPeers<TPoller> peers(factory, 1);
    std::vector<std::string> texts;
    std::atomic<size_t> count = 0;
    const auto peer = peers.Second.System.RegisterWellKnown(1, std::make_unique<TTexts>(texts, count));
    const auto flooder = peers.First.System.Register(std::make_unique<TFlooder>(peer));
    const auto thrower = peers.First.System.Register(std::make_unique<TThrowAfterSleep>(peer));
    peers.Start();
    for (int round = 0; round < rounds; ++round) {
        peers.First.System.template Send<TGo>(flooder, flooder);
        peers.First.System.template Send<TGo>(thrower, thrower);
        peers.First.System.template Send<TNext>(thrower, thrower, TNext{0});
    }
    const size_t expected = size_t(rounds) * (TFlooder::Frames + 1);
    const bool complete = WaitUntil([&] { return count.load() == expected; }, std::chrono::seconds(20));
    peers.Stop();
    ASSERT_TRUE(complete) << count.load() << " of " << expected;
    ASSERT_EQ(std::count(texts.begin(), texts.end(), "good"), rounds);
}

// A second node under the id of one already added is refused: the first one's writer may be posted
template<typename TPoller>
void test_pool_transport_rejects_a_node_added_twice() {
    TMessagesFactory factory;
    TPeerSystem<TPoller> system(1, 2, GetFreePort(), GetFreePort(), factory);
    auto& poller = system.Pool.Poller(system.Home);
    auto node = std::make_unique<TPoolNode<TPoller>>(system.Pool, system.Home, factory, system.Resolver,
        [&poller](const TAddress& addr) { return typename TPoller::TSocket(poller, addr.Domain()); },
        THostPort("127.0.0.1", GetFreePort()));
    ASSERT_THROW(system.System.AddNode(2, std::move(node)), std::invalid_argument);
}

// A typed send to another node through Home() from a thread other than loop 0's aborts with a message
void test_pool_transport_home_send_to_another_node_off_loop_0_aborts() {
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    EXPECT_DEATH({
        TMessagesFactory factory;
        factory.RegisterSerializer<TFragile>();
        TPeerSystem<TDefaultPoller> system(1, 2, GetFreePort(), GetFreePort(), factory);
        system.Pool.Start();
        system.System.Home().Send<TFragile>(TActorId{}, TActorId{2, 1, WellKnownCookie}, TFragile{"typed"});
    }, "TPoolActorSystem::Send<T> works from any thread");
}

// A coroutine handler asks an actor of another node and gets its reply back over the network
class TRemoteAsker : public ICoroActor {
public:
    TRemoteAsker(TActorId ponger, TReplies& replies)
        : Ponger(ponger)
        , Replies(replies)
    { }

    TFuture<void> CoReceive(TMessageId, TBlob blob, TActorContext::TPtr ctx) override {
        const auto next = DeserializeNear<TNext>(blob);
        auto pong = co_await ctx->template Ask<TPong>(Ponger, TPing{next.Seq, next.Seq * 3});
        Replies.Add(pong);
    }

    TActorId Ponger;
    TReplies& Replies;
};

template<typename TPoller>
void test_pool_transport_ask_over_the_network() {
    constexpr uint64_t asks = 200;
    TMessagesFactory factory;
    factory.RegisterSerializer<TPing>();
    factory.RegisterSerializer<TPong>();
    TPeers<TPoller> peers(factory);
    TReplies replies;
    const auto ponger = peers.Second.System.RegisterWellKnown(1, std::make_unique<TPonger>());
    const auto asker = peers.First.System.Register(std::make_unique<TRemoteAsker>(ponger, replies));
    peers.Start();
    for (uint64_t seq = 0; seq < asks; ++seq) {
        peers.First.System.template Send<TNext>(TActorId{}, asker, TNext{seq});
    }
    const bool complete = WaitUntil([&] { return replies.Count.load() == asks; }, std::chrono::seconds(20));
    peers.Stop();
    ASSERT_TRUE(complete);
    // One handler at a time: the asks go out and come back in order
    for (uint64_t seq = 0; seq < asks; ++seq) {
        ASSERT_EQ(replies.Items[seq].Seq, seq);
        ASSERT_EQ(replies.Items[seq].Check, seq * 3);
    }
}

// Sends to a node without a TPoolNode, and a local message to another node, are logged and dropped
template<typename TPoller>
void test_pool_transport_drops_sends_to_unknown_nodes() {
    class TStray : public IActor {
    public:
        explicit TStray(std::atomic<int>& done)
            : Done(done)
        { }

        void Receive(TMessageId, TBlob, TActorContext::TPtr ctx) override {
            const TActorId nowhere{7, 200, 1};
            ctx->Send<TPing>(nowhere, TPing{1, 2});
            ctx->Send(nowhere, TPing::MessageId, TBlob{});
            ctx->Send<TLocalOnly>(nowhere, TLocalOnly{3});
            Done.fetch_add(1);
        }

        std::atomic<int>& Done;
    };
    TServeSetup<TPoller> setup;
    std::atomic<int> done = 0;
    const auto stray = setup.System.Register(std::make_unique<TStray>(done));
    setup.Pool.Start();
    setup.System.template Send<TGo>(stray, stray);
    ASSERT_TRUE(WaitUntil([&] { return done.load() == 1; }));
    const TActorId nowhere{7, 200, 1};
    setup.System.template Send<TPing>(stray, nowhere, TPing{1, 2});
    setup.System.Send(stray, nowhere, TPing::MessageId, TBlob{});
    setup.Stop();
    // Two sends to node 7 from the handler and two from outside; the local message is logged apart
    ASSERT_EQ(setup.Dropped.load(), 4);
}

// The pool stops while clients write; then the system is destroyed with envelopes in the
// mailboxes, and the readers go before the blobs of their chunks
template<typename TPoller>
void test_pool_transport_stop_under_load() {
    for (int iteration = 0; iteration < 10; ++iteration) {
        TServeSetup<TPoller> setup;
        TRecord record(2);
        const auto recorder = setup.System.Register(std::make_unique<TRecorder>(record));
        setup.Pool.Start();
        TClients<TPoller> clients(setup.Address, {MakeStream(recorder, 0, 5000), MakeStream(recorder, 1, 5000)});
        const bool running = WaitUntil([&] { return record.Received > size_t(100 + iteration * 200); });
        setup.Stop();
        clients.Stop();
        ASSERT_TRUE(running);
        ASSERT_TRUE(record.Error.empty()) << record.Error;
    }
}

#endif // _WIN32

#define TEST_SUITE_NAME "test_pool_transport"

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
    ADD_TEST(my_unit_poller, test_pool_transport_delivers_in_order);
    ADD_TEST(my_unit_poller, test_pool_transport_deserializes_in_order);
    my_unit_test(test_pool_transport_deserializes_registered_types, TDefaultPoller);
    my_unit_test(test_pool_transport_drops_envelopes_for_other_nodes, TDefaultPoller);
    ADD_TEST(my_unit_poller, test_pool_transport_closes_connections);
    ADD_TEST(my_unit_poller, test_pool_transport_actor_systems);
    ADD_TEST(my_unit_poller, test_pool_transport_deferred_actor_systems);
    ADD_TEST(my_unit_poller, test_pool_transport_writer_that_throws_releases_the_node);
    ADD_TEST(my_unit_poller, test_pool_transport_send_after_suspend);
    ADD_TEST(my_unit_poller, test_pool_transport_throw_outside_a_pass_releases_the_node);
    ADD_TEST(unit_test, test_pool_transport_home_send_to_another_node_off_loop_0_aborts);
    my_unit_test(test_pool_transport_rejects_a_node_added_twice, TDefaultPoller);
    ADD_TEST(my_unit_poller, test_pool_transport_ask_over_the_network);
    my_unit_test(test_pool_transport_drops_sends_to_unknown_nodes, TDefaultPoller);
    ADD_TEST(my_unit_poller, test_pool_transport_stop_under_load);
#endif

    return RUN_ALL_TESTS();
}
