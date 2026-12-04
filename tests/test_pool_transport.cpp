#include <coroio/actors/pool_actorsystem.hpp>
#include <coroio/loop_pool.hpp>

#include "inbound_testlib.h"

#include <algorithm>

#ifndef _WIN32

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
    TRecord record(connections, true);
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
    TRecord record(1, true);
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
    TRecord record(connections, true);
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
    const int ports[] = {GetFreePort(), GetFreePort()};
    TPeerSystem<TPoller> first(1, 2, ports[0], ports[1], factory);
    TPeerSystem<TPoller> second(2, 1, ports[1], ports[0], factory);
    TReplies replies;
    const auto ponger = second.System.RegisterWellKnown(1, std::make_unique<TPonger>());
    const auto pinger = first.System.Register(std::make_unique<TPinger>(ponger, sequential, burst, replies));
    first.Pool.Start();
    second.Pool.Start();

    first.System.template Send<TPing>(pinger, ponger, TPing{0, 0});
    const bool complete = WaitUntil([&] { return replies.Count.load() == sequential + burst; });
    first.Stop();
    second.Stop();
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
    struct TAllocator {
        void* Acquire(size_t size) {
            return ::operator new(size);
        }

        void Release(void* ptr) {
            ::operator delete(ptr);
        }
    };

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
    const int ports[] = {GetFreePort(), GetFreePort()};
    TPeerSystem<TPoller> first(1, 2, ports[0], ports[1], factory);
    TPeerSystem<TPoller> second(2, 1, ports[1], ports[0], factory);
    TFailure failure;
    TReplies replies;
    const auto ponger = second.System.RegisterWellKnown(1, std::make_unique<TBulkPonger>(std::this_thread::get_id(), failure));
    const auto collector = first.System.Register(std::make_unique<TPongCollector>(replies));
    const auto sender = first.System.Register(std::make_unique<TBulkSender>(ponger, collector, rounds));
    first.Pool.Start();
    second.Pool.Start();

    first.System.template Send<TNext>(TActorId{}, sender, TNext{0});
    const bool complete = WaitUntil([&] { return replies.Count.load() == rounds || failure.Failed; });
    first.Stop();
    second.Stop();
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
    struct TAllocator {
        void* Acquire(size_t size) {
            return ::operator new(size);
        }

        void Release(void* ptr) {
            ::operator delete(ptr);
        }
    };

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
    const int ports[] = {GetFreePort(), GetFreePort()};
    TPeerSystem<TPoller> first(1, 2, ports[0], ports[1], factory);
    TPeerSystem<TPoller> second(2, 1, ports[1], ports[0], factory);
    std::vector<std::string> texts;
    std::atomic<size_t> count = 0;
    const auto peer = second.System.RegisterWellKnown(1, std::make_unique<TTexts>(texts, count));
    std::vector<TActorId> ids;
    for (int i = 0; i < senders; ++i) {
        ids.push_back(first.System.Register(std::make_unique<TFragileSender>(peer, i)));
    }
    first.Pool.Start();
    second.Pool.Start();
    for (int round = 0; round < 3; ++round) {
        for (const auto& id : ids) {
            first.System.template Send<TGo>(id, id);
        }
    }
    const bool complete = WaitUntil([&] { return count.load() == size_t(senders) * 3 * 2; }, std::chrono::seconds(20));
    first.Stop();
    second.Stop();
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
    struct TAllocator {
        void* Acquire(size_t size) {
            return ::operator new(size);
        }

        void Release(void* ptr) {
            ::operator delete(ptr);
        }
    };

    TActorId Peer;
    TAllocator Alloc;
};

// A handler that resumes after Sleep, outside a pass, sends to another node; its loop flushes the node soon
template<typename TPoller>
void test_pool_transport_send_after_suspend() {
    TMessagesFactory factory;
    factory.RegisterSerializer<TFragile>();
    const int ports[] = {GetFreePort(), GetFreePort()};
    TPeerSystem<TPoller> first(1, 2, ports[0], ports[1], factory);
    TPeerSystem<TPoller> second(2, 1, ports[1], ports[0], factory);
    std::vector<std::string> texts;
    std::atomic<size_t> count = 0;
    const auto peer = second.System.RegisterWellKnown(1, std::make_unique<TTexts>(texts, count));
    const auto sender = first.System.Register(std::make_unique<TSleepThenSend>(peer));
    first.Pool.Start();
    second.Pool.Start();
    for (int i = 0; i < 20; ++i) {
        first.System.template Send<TGo>(sender, sender);
    }
    const bool complete = WaitUntil([&] { return count.load() == 40; }, std::chrono::seconds(20));
    first.Stop();
    second.Stop();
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
    const int ports[] = {GetFreePort(), GetFreePort()};
    TPeerSystem<TPoller> first(1, 2, ports[0], ports[1], factory, 1);
    TPeerSystem<TPoller> second(2, 1, ports[1], ports[0], factory);
    std::vector<std::string> texts;
    std::atomic<size_t> count = 0;
    const auto peer = second.System.RegisterWellKnown(1, std::make_unique<TTexts>(texts, count));
    const auto flooder = first.System.Register(std::make_unique<TFlooder>(peer));
    const auto thrower = first.System.Register(std::make_unique<TThrowAfterSleep>(peer));
    first.Pool.Start();
    second.Pool.Start();
    for (int round = 0; round < rounds; ++round) {
        first.System.template Send<TGo>(flooder, flooder);
        first.System.template Send<TGo>(thrower, thrower);
        first.System.template Send<TNext>(thrower, thrower, TNext{0});
    }
    const size_t expected = size_t(rounds) * (TFlooder::Frames + 1);
    const bool complete = WaitUntil([&] { return count.load() == expected; }, std::chrono::seconds(20));
    first.Stop();
    second.Stop();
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
    const int ports[] = {GetFreePort(), GetFreePort()};
    TPeerSystem<TPoller> first(1, 2, ports[0], ports[1], factory);
    TPeerSystem<TPoller> second(2, 1, ports[1], ports[0], factory);
    TReplies replies;
    const auto ponger = second.System.RegisterWellKnown(1, std::make_unique<TPonger>());
    const auto asker = first.System.Register(std::make_unique<TRemoteAsker>(ponger, replies));
    first.Pool.Start();
    second.Pool.Start();
    for (uint64_t seq = 0; seq < asks; ++seq) {
        first.System.template Send<TNext>(TActorId{}, asker, TNext{seq});
    }
    const bool complete = WaitUntil([&] { return replies.Count.load() == asks; }, std::chrono::seconds(20));
    first.Stop();
    second.Stop();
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
        TRecord record(2, true);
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
    ADD_TEST(my_unit_poller, test_pool_transport_deserializes_registered_types);
    ADD_TEST(my_unit_poller, test_pool_transport_drops_envelopes_for_other_nodes);
    ADD_TEST(my_unit_poller, test_pool_transport_closes_connections);
    ADD_TEST(my_unit_poller, test_pool_transport_actor_systems);
    ADD_TEST(my_unit_poller, test_pool_transport_deferred_actor_systems);
    ADD_TEST(my_unit_poller, test_pool_transport_writer_that_throws_releases_the_node);
    ADD_TEST(my_unit_poller, test_pool_transport_send_after_suspend);
    ADD_TEST(my_unit_poller, test_pool_transport_throw_outside_a_pass_releases_the_node);
    ADD_TEST(unit_test, test_pool_transport_home_send_to_another_node_off_loop_0_aborts);
    my_unit_test(test_pool_transport_rejects_a_node_added_twice, TDefaultPoller);
    ADD_TEST(my_unit_poller, test_pool_transport_ask_over_the_network);
    ADD_TEST(my_unit_poller, test_pool_transport_drops_sends_to_unknown_nodes);
    ADD_TEST(my_unit_poller, test_pool_transport_stop_under_load);
#endif

    return RUN_ALL_TESTS();
}
