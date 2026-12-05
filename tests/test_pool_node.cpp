#include <coroio/actors/pool_node.hpp>
#include <coroio/loop_pool.hpp>

#include "node_testlib.h"

#ifndef _WIN32

namespace {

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

    typename TPoolNode<TPoller>::TFrames& Frames() {
        return Out;
    }

    TLoopPool<TPoller> Pool{Loops};
    TResolver Resolver;
    TPoolNode<TPoller> Node;
    typename TPoolNode<TPoller>::TFrames Out;
};

} // namespace

// TPoolNode writes the bytes TNode writes for the same calls.
template<typename TPoller>
void test_pool_node_stream_equals_node() {
    RunStreamEqualsNode<TPoller, TPoolSetup<TPoller>>();
}

template<typename TPoller>
void test_pool_node_filler_on_reconnect_equals_node() {
    RunFillerOnReconnectEqualsNode<TPoller, TPoolSetup<TPoller>>();
}

template<typename TPoller>
void test_pool_node_unaligned_reconnect_equals_node() {
    RunUnalignedReconnectEqualsNode<TPoller, TPoolSetup<TPoller>>();
}

template<typename TPoller>
void test_pool_node_reconnects_to_dead_peer() {
    RunReconnectsToDeadPeer<TPoller, TPoolSetup<TPoller>>();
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

template<typename TPoller>
void test_pool_node_buffers_grow_keeping_frames() {
    RunBuffersGrowKeepingFrames<TPoller, TPoolSetup<TPoller>>();
}

template<typename TPoller>
void test_pool_node_rejects_message_id_with_padding_bits() {
    RunRejectsMessageIdWithPaddingBits<TPoller, TPoolSetup<TPoller>>();
}

template<typename TPoller>
void test_pool_node_destroyed_during_blocked_write() {
    RunDestroyedDuringBlockedWrite<TPoller, TPoolSetup<TPoller>>();
}

template<typename TPoller>
void test_pool_node_defers_payloads() {
    RunDefersPayloads<TPoller, TPoolSetup<TPoller>>();
}

template<typename TPoller>
void test_pool_node_serializes_other_payloads_at_once() {
    RunSerializesOtherPayloadsAtOnce<TPoller, TPoolSetup<TPoller>>();
}

template<typename TPoller>
void test_pool_node_registers_types_while_running() {
    RunRegistersTypesWhileRunning<TPoller, TPoolSetup<TPoller>>();
}

template<typename TPoller>
void test_pool_node_destroys_deferred_payloads() {
    RunDestroysDeferredPayloads<TPoller, TPoolSetup<TPoller>>();
}

template<typename TPoller>
void test_pool_node_stress_many_producers() {
    RunStress<TPoller, TPoolSetup<TPoller>>(4, 2000);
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

template<typename TPoller>
void test_pool_node_stress_reconnects() {
    RunStressReconnects<TPoller, TPoolSetup<TPoller>>();
}

template<typename TPoller>
void test_pool_node_stop_under_load() {
    RunStopUnderLoad<TPoller, TPoolSetup<TPoller>>();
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
