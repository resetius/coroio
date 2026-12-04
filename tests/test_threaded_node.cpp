#include <coroio/actors/threaded_node.hpp>
#include <coroio/loop_thread.hpp>

#include "node_testlib.h"

#ifndef _WIN32

namespace {

// TThreadedNode on its own I/O thread; the test thread is the producer
template<typename TPoller, typename TLock = TNullLock>
struct TThreadedSetup {
    TThreadedSetup(TLoop<TPoller>&, TMessagesFactory& factory, int port)
        : Resolver(TAddress{"127.0.0.1", 53}, Io.Poller())
        , Node(Io.Poller(), factory, Resolver, SocketFactory(Io.Poller()), THostPort("127.0.0.1", port))
    {
        Io.Start();
    }

    // The loop stops before the node and the resolver are destroyed
    ~TThreadedSetup() {
        Stop();
    }

    void Stop() {
        Io.Stop();
        Io.Join();
    }

    INode& Frames() {
        return Node;
    }

    TLoopThread<TPoller> Io;
    TResolver Resolver;
    TThreadedNode<TPoller, TLock> Node;
};

} // namespace

// TThreadedNode writes the bytes TNode writes for the same calls.
template<typename TPoller>
void test_threaded_node_stream_equals_node() {
    RunStreamEqualsNode<TPoller, TThreadedSetup<TPoller>>();
}

// The same with the producer side under a mutex
template<typename TPoller>
void test_threaded_node_stream_equals_node_with_mutex() {
    std::string plain;
    std::string threaded;
    ASSERT_NO_FATAL_FAILURE((RunSingleStream<TPoller, TPlainSetup<TPoller>>(plain)));
    ASSERT_NO_FATAL_FAILURE((RunSingleStream<TPoller, TThreadedSetup<TPoller, std::mutex>>(threaded)));
    ASSERT_TRUE(plain == threaded);
}

template<typename TPoller>
void test_threaded_node_filler_on_reconnect_equals_node() {
    RunFillerOnReconnectEqualsNode<TPoller, TThreadedSetup<TPoller>>();
}

template<typename TPoller>
void test_threaded_node_unaligned_reconnect_equals_node() {
    RunUnalignedReconnectEqualsNode<TPoller, TThreadedSetup<TPoller>>();
}

template<typename TPoller>
void test_threaded_node_reconnects_to_dead_peer() {
    RunReconnectsToDeadPeer<TPoller, TThreadedSetup<TPoller>>();
}

// Like TNode, the node connects at StartConnect() and not before
template<typename TPoller>
void test_threaded_node_connects_on_request() {
    TLoop<TPoller> loop;
    loop.Poller().SetMaxDuration(std::chrono::milliseconds(1));
    TMessagesFactory factory;
    const int port = GetFreePort();
    TPeer<TPoller> peer(loop.Poller(), port);
    TThreadedSetup<TPoller> setup(loop, factory, port);
    // Committed but not drained
    setup.Node.Send(TEnvelope{.Sender = Sender, .Recipient = Recipient, .MessageId = 42});
    PumpFor(loop, std::chrono::milliseconds(100));
    ASSERT_EQ(peer.Accepted(), 0u);

    setup.Node.StartConnect();
    setup.Node.StartConnect();
    ASSERT_TRUE(Pump(loop, [&] { return peer.Accepted() == 1; }));
    PumpFor(loop, std::chrono::milliseconds(50));
    ASSERT_EQ(peer.Bytes(0).size(), 0u);

    setup.Node.Drain();
    ASSERT_TRUE(Pump(loop, [&] { return peer.Bytes(0).size() == sizeof(THeader); }));
    setup.Stop();
    ASSERT_EQ(peer.Accepted(), 1u);
}

template<typename TPoller>
void test_threaded_node_segments_grow_keeping_frames() {
    RunBuffersGrowKeepingFrames<TPoller, TThreadedSetup<TPoller>>();
}

template<typename TPoller>
void test_threaded_node_rejects_message_id_with_padding_bits() {
    RunRejectsMessageIdWithPaddingBits<TPoller, TThreadedSetup<TPoller>>();
}

template<typename TPoller>
void test_threaded_node_destroyed_during_blocked_write() {
    RunDestroyedDuringBlockedWrite<TPoller, TThreadedSetup<TPoller>>();
}

// Small segments pile up while the peer is down, then large batches go out one per
// Drain(). Segments() counts the segments that exist, not the node's own count of spare
// ones: once the backlog is written, only the current segment and the spare ones remain.
template<typename TPoller>
void test_threaded_node_bounds_spare_segments() {
    using TNodeType = TThreadedNode<TPoller>;
    constexpr size_t count = 200;
    constexpr size_t idle = 1 + TNodeType::MaxSpareSegments;
    TLoop<TPoller> loop;
    loop.Poller().SetMaxDuration(std::chrono::milliseconds(1));
    TMessagesFactory factory;
    RegisterTypes(factory);
    const int port = GetFreePort();
    TThreadedSetup<TPoller> setup(loop, factory, port);
    auto& node = setup.Node;
    ASSERT_EQ(node.Segments(), 1u);

    size_t expected = 0;
    for (size_t i = 0; i < count; ++i) {
        SerializeFarInplace<TText>(node, Sender, Recipient, std::string("small"));
        node.Drain();
        expected += TextFrame("small").size();
    }
    // Nothing is written before the node connects: the whole backlog and the current segment
    ASSERT_EQ(node.Segments(), count + 1);

    size_t received = 0;
    TPeer<TPoller> peer(loop.Poller(), port);
    peer.OnData = [&](size_t, const char*, size_t size) {
        received += size;
    };
    // Every queued segment is written and comes back; all but the spare ones are deleted
    ASSERT_TRUE(Pump(loop, [&] { return received == expected && node.Segments() == idle; }, std::chrono::seconds(20)));

    const std::string large(64 * 1024, 'x');
    for (size_t i = 0; i < count; ++i) {
        SerializeFarInplace<TText>(node, Sender, Recipient, large);
        node.Drain();
        expected += TextFrame(large).size();
    }
    ASSERT_TRUE(Pump(loop, [&] { return received == expected && node.Segments() <= idle; }, std::chrono::seconds(20)));
    setup.Stop();
    ASSERT_TRUE(node.Segments() <= idle);
    ASSERT_EQ(peer.Accepted(), 1u);
}

template<typename TPoller>
void test_threaded_node_defers_payloads() {
    RunDefersPayloads<TPoller, TThreadedSetup<TPoller>>();
}

template<typename TPoller>
void test_threaded_node_serializes_other_payloads_at_once() {
    RunSerializesOtherPayloadsAtOnce<TPoller, TThreadedSetup<TPoller>>();
}

template<typename TPoller>
void test_threaded_node_registers_types_while_running() {
    RunRegistersTypesWhileRunning<TPoller, TThreadedSetup<TPoller>>();
}

template<typename TPoller>
void test_threaded_node_destroys_deferred_payloads() {
    RunDestroysDeferredPayloads<TPoller, TThreadedSetup<TPoller>>();
}

class TPonger : public IBehaviorActor, public TBehavior<TPonger, TPing> {
public:
    TPonger() {
        Become(this);
    }

    void Receive(TPing&& ping, TBlob, TActorContext::TPtr ctx) {
        ctx->Send<TText>(ctx->Sender(), std::to_string(ping.Seq) + ":" + std::to_string(ping.Check));
    }

    void HandleUnknownMessage(TMessageId, TBlob, TActorContext::TPtr) {
    }
};

// Sends `sequential` pings one after another, then `burst` pings at once
class TPinger : public IBehaviorActor, public TBehavior<TPinger, TText> {
public:
    TPinger(TActorId ponger, uint64_t sequential, uint64_t burst, std::vector<std::string>& replies)
        : Ponger(ponger)
        , Sequential(sequential)
        , Burst(burst)
        , Replies(replies)
    {
        Become(this);
    }

    void Receive(TText&& reply, TBlob, TActorContext::TPtr ctx) {
        Replies.push_back(std::move(reply.Value));
        const uint64_t seq = Replies.size();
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
    std::vector<std::string>& Replies;
};

// Two actor systems on the test thread talk through two TThreadedNode on one I/O thread
template<typename TPoller>
void test_threaded_node_actor_systems() {
    using TSocket = typename TPoller::TSocket;
    constexpr uint64_t sequential = 500;
    constexpr uint64_t burst = 2000;
    TLoop<TPoller> loop;
    auto& poller = loop.Poller();
    poller.SetMaxDuration(std::chrono::milliseconds(1));
    auto io = std::make_unique<TLoopThread<TPoller>>();
    auto resolver = std::make_unique<TResolver>(TAddress{"127.0.0.1", 53}, io->Poller());
    TMessagesFactory factory;
    RegisterTypes(factory);
    int closed = 0;
    auto logger = [&](const std::string& message) {
        closed += message.find("InboundConnection") != std::string::npos;
    };
    TActorSystem first(&poller, 1, logger);
    TActorSystem second(&poller, 2, logger);

    const int ports[] = {GetFreePort(), GetFreePort()};
    TActorSystem* systems[] = {&first, &second};
    for (int i = 0; i < 2; ++i) {
        systems[i]->AddNode(2 - i, std::make_unique<TThreadedNode<TPoller>>(
            io->Poller(), factory, *resolver, SocketFactory(io->Poller()), THostPort("127.0.0.1", ports[1 - i])));
    }
    std::vector<std::string> replies;
    const auto ponger = second.RegisterWellKnown(1, std::make_unique<TPonger>());
    const auto pinger = first.Register(std::make_unique<TPinger>(ponger, sequential, burst, replies));
    for (int i = 0; i < 2; ++i) {
        TAddress address{"127.0.0.1", ports[i]};
        TSocket listener(poller, address.Domain());
        listener.Bind(address);
        listener.Listen();
        systems[i]->template Serve<TSocket, TZeroCopyEnvelopeReaderV2>(std::move(listener));
    }
    io->Start();

    first.Send<TPing>(pinger, ponger, TPing{0, 0});
    const bool complete = Pump(loop, [&] { return replies.size() == sequential + burst; });
    io->Stop();
    io->Join();
    // Destroys the nodes and then their poller, which closes the sockets: the inbound
    // connections of both systems see the end of their streams and finish before the
    // systems are destroyed
    first.AddNode(2, nullptr);
    second.AddNode(1, nullptr);
    resolver.reset();
    io.reset();
    const bool finished = Pump(loop, [&] { return closed == 2; }, std::chrono::seconds(10));

    ASSERT_TRUE(complete);
    ASSERT_TRUE(finished);
    for (uint64_t seq = 0; seq < sequential + burst; ++seq) {
        ASSERT_TRUE(replies[seq] == std::to_string(seq) + ":" + std::to_string(seq * 3));
    }
}

template<typename TPoller>
void test_threaded_node_stress() {
    RunStress<TPoller, TThreadedSetup<TPoller, TNullLock>>(1, 6000);
}

template<typename TPoller>
void test_threaded_node_stress_many_producers() {
    RunStress<TPoller, TThreadedSetup<TPoller, std::mutex>>(4, 2000);
}

template<typename TPoller>
void test_threaded_node_stress_reconnects() {
    RunStressReconnects<TPoller, TThreadedSetup<TPoller>>();
}

template<typename TPoller>
void test_threaded_node_stop_under_load() {
    RunStopUnderLoad<TPoller, TThreadedSetup<TPoller>>();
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
    ADD_TEST(my_unit_poller, test_threaded_node_stream_equals_node);
    ADD_TEST(my_unit_poller, test_threaded_node_stream_equals_node_with_mutex);
    ADD_TEST(my_unit_poller, test_threaded_node_filler_on_reconnect_equals_node);
    ADD_TEST(my_unit_poller, test_threaded_node_unaligned_reconnect_equals_node);
    ADD_TEST(my_unit_poller, test_threaded_node_reconnects_to_dead_peer);
    ADD_TEST(my_unit_poller, test_threaded_node_connects_on_request);
    ADD_TEST(my_unit_poller, test_threaded_node_segments_grow_keeping_frames);
    ADD_TEST(my_unit_poller, test_threaded_node_rejects_message_id_with_padding_bits);
    ADD_TEST(my_unit_poller, test_threaded_node_destroyed_during_blocked_write);
    ADD_TEST(my_unit_poller, test_threaded_node_bounds_spare_segments);
    ADD_TEST(my_unit_poller, test_threaded_node_defers_payloads);
    ADD_TEST(my_unit_poller, test_threaded_node_serializes_other_payloads_at_once);
    ADD_TEST(my_unit_poller, test_threaded_node_registers_types_while_running);
    ADD_TEST(my_unit_poller, test_threaded_node_destroys_deferred_payloads);
    ADD_TEST(my_unit_poller, test_threaded_node_actor_systems);
    ADD_TEST(my_unit_poller, test_threaded_node_stress);
    ADD_TEST(my_unit_poller, test_threaded_node_stress_many_producers);
    ADD_TEST(my_unit_poller, test_threaded_node_stress_reconnects);
    ADD_TEST(my_unit_poller, test_threaded_node_stop_under_load);
#endif

    return RUN_ALL_TESTS();
}
