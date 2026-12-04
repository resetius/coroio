#include <coroio/actors/threaded_inbound.hpp>
#include <coroio/actors/threaded_node.hpp>

#include "inbound_testlib.h"

#ifndef _WIN32

namespace {

/**
 * An actor system on the loop of the test thread whose inbound connections are read
 * on an I/O thread. The inbound counts the connections it saw closed and the envelopes
 * it dropped.
 */
template<typename TPoller, typename TReader>
struct TInboundSetup {
    using TInbound = TThreadedInbound<TPoller, TQueuedDelivery, TReader>;

    // With a factory, the inbound deserializes what it can
    explicit TInboundSetup(size_t limit = TQueuedDelivery::DefaultLimit, const TMessagesFactory* factory = nullptr)
        : Address("127.0.0.1", GetFreePort())
        , Delivery(System, limit)
    {
        auto logger = [this](const std::string& message) {
            Closed += message.find("InboundConnection") != std::string::npos;
            Dropped += message.find("different node") != std::string::npos;
            Undecodable += message.find("Cannot deserialize") != std::string::npos;
        };
        if (factory) {
            Inbound = std::make_unique<TInbound>(Io.Poller(), Listen(Io.Poller(), Address), LocalNode, Delivery, *factory, logger);
        } else {
            Inbound = std::make_unique<TInbound>(Io.Poller(), Listen(Io.Poller(), Address), LocalNode, Delivery, logger);
        }
        Loop.Poller().SetMaxDuration(std::chrono::milliseconds(1));
        System.Serve();
        Io.Start();
    }

    // The I/O loop stops before the inbound is destroyed
    ~TInboundSetup() {
        Stop();
    }

    void Stop() {
        Io.Stop();
        Io.Join();
    }

    TLoop<TPoller> Loop;
    TActorSystem System{&Loop.Poller(), LocalNode};
    TAddress Address;
    TLoopThread<TPoller> Io;
    std::atomic<int> Closed = 0;
    std::atomic<int> Dropped = 0;
    std::atomic<int> Undecodable = 0;
    TQueuedDelivery Delivery;
    std::unique_ptr<TInbound> Inbound;
};

} // namespace

// Three connections at once, small and large frames: every connection delivers its
// frames intact and in order, and the V2 reader keeps the aligned payloads aligned
template<typename TPoller, typename TReader>
void RunDeliversInOrder(bool deserialize) {
    constexpr uint32_t connections = 3;
    constexpr uint32_t frames = 2000;
    TMessagesFactory factory;
    RegisterTexts(factory);
    TInboundSetup<TPoller, TReader> setup(TQueuedDelivery::DefaultLimit, deserialize ? &factory : nullptr);
    TRecord record(connections, std::is_same_v<TReader, TZeroCopyEnvelopeReaderV2>);
    record.Near = deserialize;
    const auto recorder = setup.System.Register(std::make_unique<TRecorder>(record));
    std::vector<std::string> streams;
    for (uint32_t c = 0; c < connections; ++c) {
        streams.push_back(MakeStream(recorder, c, frames));
    }
    TClients<TPoller> clients(setup.Address, std::move(streams));

    const bool complete = Pump(setup.Loop, [&] { return record.Received == connections * frames || record.Failed; });
    const bool closed = Pump(setup.Loop, [&] { return setup.Closed.load() == int(connections); });
    const bool ended = WaitUntil([&] { return clients.Ended(0) && clients.Ended(1) && clients.Ended(2); });
    clients.Stop();
    setup.Stop();
    ASSERT_TRUE(record.Error.empty()) << record.Error;
    ASSERT_TRUE(complete);
    ASSERT_TRUE(closed);
    ASSERT_TRUE(ended);
    ASSERT_EQ(setup.Delivery.QueuedBytes(), 0u);
}

template<typename TPoller, typename TReader>
void test_threaded_inbound_delivers_in_order() {
    RunDeliversInOrder<TPoller, TReader>(false);
}

// The same with the payloads deserialized on the I/O thread
template<typename TPoller, typename TReader>
void test_threaded_inbound_deserializes_in_order() {
    RunDeliversInOrder<TPoller, TReader>(true);
}

// The actor loop does not run: the delivery fills up to its limit plus at most one read,
// the inbound stops reading, and TCP stops the client. Then the actor loop runs, and
// everything arrives in order.
template<typename TPoller>
void RunBackpressure(bool deserialize) {
    constexpr size_t limit = 1024 * 1024;
    constexpr uint32_t frames = 1024;
    TMessagesFactory factory;
    RegisterTexts(factory);
    TInboundSetup<TPoller, TZeroCopyEnvelopeReaderV2> setup(limit, deserialize ? &factory : nullptr);
    TRecord record(1, true, LargeSize);
    record.Near = deserialize;
    const auto recorder = setup.System.Register(std::make_unique<TRecorder>(record));
    TClients<TPoller> clients(setup.Address, {MakeStream(recorder, 0, frames, LargeSize)});

    const bool filled = WaitUntil([&] { return setup.Delivery.QueuedBytes() >= limit; });
    // The client is stopped once it writes nothing for a while
    size_t written = clients.Written(0);
    auto since = TClock::now();
    const bool stopped = WaitUntil([&] {
        if (clients.Written(0) != written) {
            written = clients.Written(0);
            since = TClock::now();
        }
        return TClock::now() - since > std::chrono::milliseconds(300);
    });
    const size_t queued = setup.Delivery.QueuedBytes();

    const bool complete = Pump(setup.Loop, [&] { return record.Received == frames || record.Failed; });
    clients.Stop();
    setup.Stop();
    ASSERT_TRUE(filled);
    ASSERT_TRUE(stopped);
    ASSERT_GE(queued, limit);
    // One read beyond the limit, and the frame that the previous read began
    ASSERT_LE(queued, limit + ReadSize + LargeSize(0) + 64);
    ASSERT_LT(written, clients.Size(0));
    ASSERT_TRUE(record.Error.empty()) << record.Error;
    ASSERT_TRUE(complete);
}

template<typename TPoller>
void test_threaded_inbound_backpressure() {
    RunBackpressure<TPoller>(false);
}

// Deserialized envelopes count the bytes read, not the size of their objects
template<typename TPoller>
void test_threaded_inbound_backpressure_deserialized() {
    RunBackpressure<TPoller>(true);
}

// Registered types arrive as Near blobs deserialized on the I/O thread, the others as
// they were read; an envelope whose deserializer throws is dropped and logged
template<typename TPoller, typename TReader>
void test_threaded_inbound_deserializes_registered_types() {
    TMessagesFactory factory;
    factory.RegisterDeserializer<TTraced>();
    TInboundSetup<TPoller, TReader> setup(TQueuedDelivery::DefaultLimit, &factory);
    struct TSeen {
        TMessageId MessageId;
        bool Near;
        std::string Value;
        std::thread::id ReadOn;
    };
    std::vector<TSeen> seen;
    class TCollector : public IActor {
    public:
        explicit TCollector(std::vector<TSeen>& seen)
            : Seen(seen)
        { }

        void Receive(TMessageId messageId, TBlob blob, TActorContext::TPtr) override {
            if (blob.Type == TBlob::PointerType::Near) {
                const auto& traced = *static_cast<const TTraced*>(blob.Data.get());
                Seen.push_back({messageId, true, traced.Value, traced.ReadOn});
            } else {
                Seen.push_back({messageId, false, std::string(static_cast<const char*>(blob.Data.get()), blob.Size), {}});
            }
        }

        std::vector<TSeen>& Seen;
    };
    const auto collector = setup.System.Register(std::make_unique<TCollector>(seen));
    TVectorStream stream;
    for (int i = 0; i < 6; ++i) {
        SerializeFarInplace<TTraced>(stream, SenderOf(0), collector, TTraced{.Value = "traced-" + std::to_string(i)});
        SerializeFarInplace<TText>(stream, SenderOf(0), collector, TText{"text-" + std::to_string(i)});
        if (i % 2) {
            SerializeFarInplace<TTraced>(stream, SenderOf(0), collector, TTraced{.Value = "BAD"});
        }
    }
    TClients<TPoller> clients(setup.Address, {stream.Data});

    const bool closed = Pump(setup.Loop, [&] { return setup.Closed.load() == 1; });
    Pump(setup.Loop, [&] { return seen.size() == 12; }, std::chrono::seconds(10));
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
void test_threaded_inbound_drops_envelopes_for_other_nodes() {
    TInboundSetup<TPoller, TZeroCopyEnvelopeReaderV2> setup;
    TRecord record(1, true);
    const auto recorder = setup.System.Register(std::make_unique<TRecorder>(record));
    const TActorId other(OtherNode, recorder.ActorId(), recorder.Cookie());
    TVectorStream stream;
    for (uint32_t seq = 0; seq < 3; ++seq) {
        WriteFrame(stream, recorder, 0, seq, MixedSize(seq));
        WriteFrame(stream, other, 0, 100 + seq, 10);
    }
    TClients<TPoller> clients(setup.Address, {stream.Data});

    const bool closed = Pump(setup.Loop, [&] { return setup.Closed.load() == 1; });
    // The last envelopes may still be on their way
    Pump(setup.Loop, [&] { return record.Received == 3; }, std::chrono::seconds(10));
    clients.Stop();
    setup.Stop();
    ASSERT_TRUE(closed);
    ASSERT_TRUE(record.Error.empty()) << record.Error;
    ASSERT_EQ(record.Received.load(), 3u);
    ASSERT_EQ(setup.Dropped.load(), 3);
}

// A connection that has finished closes its socket at once; the inbound forgets it
// when it accepts the next one
template<typename TPoller>
void test_threaded_inbound_closes_and_forgets_connections() {
    constexpr uint32_t connections = 6;
    TInboundSetup<TPoller, TZeroCopyEnvelopeReaderV2> setup;
    TRecord record(connections, true);
    const auto recorder = setup.System.Register(std::make_unique<TRecorder>(record));
    for (uint32_t c = 0; c < connections; ++c) {
        TClients<TPoller> clients(setup.Address, {MakeStream(recorder, c, 10)});
        ASSERT_TRUE(Pump(setup.Loop, [&] { return setup.Closed.load() == int(c + 1) && record.Received == (c + 1) * 10; }));
        ASSERT_TRUE(WaitUntil([&] { return clients.Ended(0); }, std::chrono::seconds(10)));
    }
    setup.Stop();
    ASSERT_TRUE(record.Error.empty()) << record.Error;
    ASSERT_EQ(setup.Inbound->Connections(), 1u);
}

// Two actor systems on the test thread: their nodes write on one I/O thread, their
// inbound connections are read on another one, and ServeOutbound() starts the nodes
template<typename TPoller, typename TReader>
void test_threaded_inbound_actor_systems() {
    using TSocket = typename TPoller::TSocket;
    constexpr uint64_t sequential = 500;
    constexpr uint64_t burst = 2000;
    TLoop<TPoller> loop;
    loop.Poller().SetMaxDuration(std::chrono::milliseconds(1));
    auto nodesIo = std::make_unique<TLoopThread<TPoller>>();
    auto inboundIo = std::make_unique<TLoopThread<TPoller>>();
    auto resolver = std::make_unique<TResolver>(TAddress{"127.0.0.1", 53}, nodesIo->Poller());
    TMessagesFactory factory;
    factory.RegisterSerializer<TPing>();
    factory.RegisterSerializer<TPong>();
    TActorSystem first(&loop.Poller(), 1);
    TActorSystem second(&loop.Poller(), 2);
    TActorSystem* systems[] = {&first, &second};

    const int ports[] = {GetFreePort(), GetFreePort()};
    std::unique_ptr<TQueuedDelivery> deliveries[2];
    std::unique_ptr<TThreadedInbound<TPoller, TQueuedDelivery, TReader>> inbounds[2];
    for (int i = 0; i < 2; ++i) {
        auto& poller = nodesIo->Poller();
        systems[i]->AddNode(2 - i, std::make_unique<TThreadedNode<TPoller>>(
            poller, factory, *resolver,
            [&poller](const TAddress& addr) { return TSocket(poller, addr.Domain()); },
            THostPort("127.0.0.1", ports[1 - i])));
        deliveries[i] = std::make_unique<TQueuedDelivery>(*systems[i]);
        inbounds[i] = std::make_unique<TThreadedInbound<TPoller, TQueuedDelivery, TReader>>(
            inboundIo->Poller(), Listen(inboundIo->Poller(), TAddress{"127.0.0.1", ports[i]}), i + 1, *deliveries[i]);
    }
    TReplies replies;
    const auto ponger = second.RegisterWellKnown(1, std::make_unique<TPonger>());
    const auto pinger = first.Register(std::make_unique<TPinger>(ponger, sequential, burst, replies));
    first.ServeOutbound();
    second.ServeOutbound();
    nodesIo->Start();
    inboundIo->Start();

    first.Send<TPing>(pinger, ponger, TPing{0, 0});
    const bool complete = Pump(loop, [&] { return replies.Count.load() == sequential + burst; });
    nodesIo->Stop();
    inboundIo->Stop();
    nodesIo->Join();
    inboundIo->Join();
    // Everything that belongs to an I/O thread goes before it
    first.AddNode(2, nullptr);
    second.AddNode(1, nullptr);
    for (int i = 0; i < 2; ++i) {
        inbounds[i].reset();
        deliveries[i].reset();
    }
    resolver.reset();
    nodesIo.reset();
    inboundIo.reset();

    ASSERT_TRUE(complete);
    for (uint64_t seq = 0; seq < sequential + burst; ++seq) {
        ASSERT_EQ(replies.Items[seq].Seq, seq);
        ASSERT_EQ(replies.Items[seq].Check, seq * 3);
    }
}

// Two actor systems: one sends Near TBulk objects through TActorSystem::Send(blob), each
// followed by a TMark framed at once. The node serializes the bulks on its I/O thread, the
// inbound of the other system deserializes them on another one, and every mark arrives
// after its bulk.
template<typename TPoller, typename TReader>
void test_threaded_inbound_deferred_actor_systems() {
    using TSocket = typename TPoller::TSocket;
    constexpr uint64_t rounds = 3000;
    TLoop<TPoller> loop;
    loop.Poller().SetMaxDuration(std::chrono::milliseconds(1));
    auto nodesIo = std::make_unique<TLoopThread<TPoller>>();
    auto inboundIo = std::make_unique<TLoopThread<TPoller>>();
    auto resolver = std::make_unique<TResolver>(TAddress{"127.0.0.1", 53}, nodesIo->Poller());
    TMessagesFactory factory;
    factory.RegisterPayloadWriter<TBulk>();
    factory.RegisterDeserializer<TBulk>();
    factory.RegisterSerializer<TMark>();
    factory.RegisterSerializer<TPong>();
    TActorSystem first(&loop.Poller(), 1);
    TActorSystem second(&loop.Poller(), 2);
    TActorSystem* systems[] = {&first, &second};

    const int ports[] = {GetFreePort(), GetFreePort()};
    std::unique_ptr<TQueuedDelivery> deliveries[2];
    std::unique_ptr<TThreadedInbound<TPoller, TQueuedDelivery, TReader>> inbounds[2];
    for (int i = 0; i < 2; ++i) {
        auto& poller = nodesIo->Poller();
        systems[i]->AddNode(2 - i, std::make_unique<TThreadedNode<TPoller>>(
            poller, factory, *resolver,
            [&poller](const TAddress& addr) { return TSocket(poller, addr.Domain()); },
            THostPort("127.0.0.1", ports[1 - i])));
        deliveries[i] = std::make_unique<TQueuedDelivery>(*systems[i]);
        inbounds[i] = std::make_unique<TThreadedInbound<TPoller, TQueuedDelivery, TReader>>(
            inboundIo->Poller(), Listen(inboundIo->Poller(), TAddress{"127.0.0.1", ports[i]}), i + 1, *deliveries[i], factory);
    }
    TFailure failure;
    TReplies replies;
    const auto ponger = second.RegisterWellKnown(1, std::make_unique<TBulkPonger>(std::this_thread::get_id(), failure));
    const auto collector = first.Register(std::make_unique<TPongCollector>(replies));
    first.ServeOutbound();
    second.ServeOutbound();
    nodesIo->Start();
    inboundIo->Start();

    struct TAllocator {
        void* Acquire(size_t size) {
            return ::operator new(size);
        }

        void Release(void* ptr) {
            ::operator delete(ptr);
        }
    } alloc;
    for (uint64_t seq = 0; seq < rounds; ++seq) {
        TBulk bulk{.Seq = seq, .Value = std::string(TBulkPonger::BulkSize(seq), static_cast<char>('a' + seq % 26))};
        first.Send(collector, ponger, TBulk::MessageId, SerializeNear<TBulk>(alloc, std::move(bulk)));
        first.Send<TMark>(collector, ponger, TMark{seq});
        if (seq % 100 == 99) {
            loop.Step();
        }
    }
    const bool complete = Pump(loop, [&] { return replies.Count.load() == rounds || failure.Failed; });
    nodesIo->Stop();
    inboundIo->Stop();
    nodesIo->Join();
    inboundIo->Join();
    first.AddNode(2, nullptr);
    second.AddNode(1, nullptr);
    for (int i = 0; i < 2; ++i) {
        inbounds[i].reset();
        deliveries[i].reset();
    }
    resolver.reset();
    nodesIo.reset();
    inboundIo.reset();

    ASSERT_FALSE(failure.Failed) << failure.Text;
    ASSERT_TRUE(complete);
    for (uint64_t seq = 0; seq < rounds; ++seq) {
        ASSERT_EQ(replies.Items[seq].Seq, seq);
    }
}

// The I/O loop stops while clients write; then the inbound and the delivery are destroyed
// with envelopes in the queue, and with V2 the reader goes before the blobs of its chunks.
// The actor side runs only when the test pumps its loop, so every third iteration, which
// does not pump after the stop, destroys a queue that is not empty.
template<typename TPoller, typename TReader>
void test_threaded_inbound_stop_under_load() {
    int nonEmpty = 0;
    for (int iteration = 0; iteration < 10; ++iteration) {
        TInboundSetup<TPoller, TReader> setup(4 * 1024 * 1024);
        TRecord record(2, std::is_same_v<TReader, TZeroCopyEnvelopeReaderV2>);
        const auto recorder = setup.System.Register(std::make_unique<TRecorder>(record));
        TClients<TPoller> clients(setup.Address, {MakeStream(recorder, 0, 5000), MakeStream(recorder, 1, 5000)});
        const bool running = Pump(setup.Loop, [&] { return record.Received > size_t(100 + iteration * 200); });
        // The last step may have emptied the queue; the clients still have megabytes to write
        const bool handed = WaitUntil([&] { return setup.Delivery.QueuedBytes() > 0; });
        setup.Stop();
        // The actor side takes some of what was handed over before the stop
        if (iteration % 3) {
            Pump(setup.Loop, [] { return false; }, std::chrono::milliseconds(iteration % 3));
        }
        clients.Stop();
        nonEmpty += setup.Delivery.QueuedBytes() > 0;
        ASSERT_TRUE(running);
        ASSERT_TRUE(handed);
        ASSERT_TRUE(record.Error.empty()) << record.Error;
    }
    ASSERT_GT(nonEmpty, 0);
}

#endif // _WIN32

#define my_unit_test(f, a) RegisterTest(#f, #a, f<a>)
#define my_unit_test2(f, a, b) my_unit_test(f, a); my_unit_test(f, b)
#define my_unit_test3(f, a, b, c) my_unit_test2(f, a, b); my_unit_test(f, c)
#define my_unit_test4(f, a, b, c, d) my_unit_test3(f, a, b, c); my_unit_test(f, d)

#define my_reader_test(f, a) \
    RegisterTest(#f, #a "_v1", f<a, TZeroCopyEnvelopeReader>); \
    RegisterTest(#f, #a "_v2", f<a, TZeroCopyEnvelopeReaderV2>)
#define my_reader_test2(f, a, b) my_reader_test(f, a); my_reader_test(f, b)
#define my_reader_test3(f, a, b, c) my_reader_test2(f, a, b); my_reader_test(f, c)
#define my_reader_test4(f, a, b, c, d) my_reader_test3(f, a, b, c); my_reader_test(f, d)

#ifdef __linux__
#ifdef HAVE_URING
#define my_unit_poller(f) my_unit_test4(f, TSelect, TPoll, TEPoll, TUring)
#define my_reader_poller(f) my_reader_test4(f, TSelect, TPoll, TEPoll, TUring)
#else
#define my_unit_poller(f) my_unit_test3(f, TSelect, TPoll, TEPoll)
#define my_reader_poller(f) my_reader_test3(f, TSelect, TPoll, TEPoll)
#endif
#elif defined(__APPLE__) || defined(__FreeBSD__)
#define my_unit_poller(f) my_unit_test3(f, TSelect, TPoll, TKqueue)
#define my_reader_poller(f) my_reader_test3(f, TSelect, TPoll, TKqueue)
#else
#define my_unit_poller(f) my_unit_test2(f, TSelect, TPoll)
#define my_reader_poller(f) my_reader_test2(f, TSelect, TPoll)
#endif

int main(int argc, char* argv[]) {
    TInitializer init;

    testing::InitGoogleTest(&argc, argv);

#ifndef _WIN32
    ADD_TEST(my_reader_poller, test_threaded_inbound_delivers_in_order);
    ADD_TEST(my_reader_poller, test_threaded_inbound_deserializes_in_order);
    ADD_TEST(my_unit_poller, test_threaded_inbound_backpressure);
    ADD_TEST(my_unit_poller, test_threaded_inbound_backpressure_deserialized);
    ADD_TEST(my_reader_poller, test_threaded_inbound_deserializes_registered_types);
    ADD_TEST(my_unit_poller, test_threaded_inbound_drops_envelopes_for_other_nodes);
    ADD_TEST(my_unit_poller, test_threaded_inbound_closes_and_forgets_connections);
    ADD_TEST(my_reader_poller, test_threaded_inbound_actor_systems);
    ADD_TEST(my_reader_poller, test_threaded_inbound_deferred_actor_systems);
    ADD_TEST(my_reader_poller, test_threaded_inbound_stop_under_load);
#endif

    return RUN_ALL_TESTS();
}
