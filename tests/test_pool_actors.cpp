#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <set>
#include <thread>
#include <vector>

#include <coroio/all.hpp>
#ifndef _WIN32
#include <coroio/actors/pool_actorsystem.hpp>
#endif

#include "testlib.h"

using namespace NNet;

namespace {

#ifndef _WIN32

using namespace NNet::NActors;

using TPool = TLoopPool<TDefaultPoller>;
using TSystem = TPoolActorSystem<TDefaultPoller>;

// A pool with its actor system. It stops and joins the loops before the system dies, also when
// an assertion returns early, which would otherwise destroy the system under running loops.
template<typename TPoller = TDefaultPoller>
struct TRunningPool {
    explicit TRunningPool(int loops)
        : Pool(loops)
        , System(Pool)
    { }

    ~TRunningPool() {
        Pool.Stop();
        Pool.Join();
    }

    TLoopPool<TPoller> Pool;
    TPoolActorSystem<TPoller> System;
};

struct TCount {
    static constexpr TMessageId MessageId = 500;
    uint32_t Sender = 0;
    uint32_t Seq = 0;
};

class TCounter : public IActor {
public:
    explicit TCounter(std::atomic<uint64_t>& count)
        : Count(count)
    { }

    void Receive(TMessageId, TBlob, TActorContext::TPtr) override {
        Count.fetch_add(1, std::memory_order_release);
        // A random pause: the sender, which waits for the count, sends its next message at a random
        // point of the end of this run, of the release of the token and of the parking of the loop
        Random ^= Random << 13;
        Random ^= Random >> 7;
        Random ^= Random << 17;
        for (uint32_t i = 0; i < Random % 64; ++i) {
            Spin = i;
        }
    }

    std::atomic<uint64_t>& Count;
    uint64_t Random = 0x9E3779B97F4A7C15ull;
    volatile uint32_t Spin = 0;
};

bool WaitFor(auto ready, std::chrono::milliseconds timeout = std::chrono::seconds(10)) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (!ready()) {
        if (std::chrono::steady_clock::now() > deadline) {
            return false;
        }
        std::this_thread::yield();
    }
    return true;
}

// Each thread outside the pool sends one message to its own actor and spins until the actor
// has taken it, then sends the next: a send lands while the loop that ran the actor gives its
// token back and parks. A lost wake-up, or a message left in a released mailbox, hangs the test.
template<typename TPoller>
void test_pool_no_lost_wakeup() {
    constexpr size_t threads = 2;
    constexpr uint64_t rounds = 20000;
    std::array<std::atomic<uint64_t>, threads> counts = {};
    std::atomic<bool> stuck = false;
    {
        TRunningPool<TPoller> running(2);
        auto& sys = running.System;
        std::vector<TActorId> counters;
        for (auto& count : counts) {
            counters.push_back(sys.Register(std::make_unique<TCounter>(count)));
        }
        running.Pool.Start();
        std::vector<std::thread> senders;
        for (size_t t = 0; t < threads; ++t) {
            senders.emplace_back([&, t] {
                for (uint64_t i = 0; i < rounds && !stuck.load(); ++i) {
                    sys.Send(TActorId{}, counters[t], TCount::MessageId, TBlob{});
                    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
                    // No yield: the next send must come while the loop is still finishing this run
                    for (uint32_t spins = 1; counts[t].load(std::memory_order_acquire) != i + 1; ++spins) {
                        if (spins % 65536 == 0 && std::chrono::steady_clock::now() > deadline) {
                            stuck.store(true);
                            return;
                        }
                    }
                }
            });
        }
        for (auto& sender : senders) {
            sender.join();
        }
    }
    ASSERT_FALSE(stuck.load());
}

class TSeqChecker : public IActor {
public:
    TSeqChecker(std::vector<uint32_t>& next, std::atomic<uint64_t>& count, std::atomic<int>& disorder)
        : Next(next)
        , Count(count)
        , Disorder(disorder)
    { }

    void Receive(TMessageId, TBlob blob, TActorContext::TPtr) override {
        const auto message = DeserializeNear<TCount>(blob);
        if (Next[message.Sender] != message.Seq) {
            Disorder.fetch_add(1);
        }
        Next[message.Sender] = message.Seq + 1;
        Count.fetch_add(1, std::memory_order_release);
    }

    std::vector<uint32_t>& Next;
    std::atomic<uint64_t>& Count;
    std::atomic<int>& Disorder;
};

// Threads outside the pool send to one actor: all of it arrives, each thread's in order
void test_pool_external_senders() {
    constexpr uint32_t threads = 4;
    constexpr uint32_t perThread = 20000;
    std::vector<uint32_t> next(threads);
    std::atomic<uint64_t> count = 0;
    std::atomic<int> disorder = 0;
    {
        TRunningPool running(4);
        auto& sys = running.System;
        const auto checker = sys.Register(std::make_unique<TSeqChecker>(next, count, disorder));
        running.Pool.Start();
        std::vector<std::thread> senders;
        for (uint32_t t = 0; t < threads; ++t) {
            senders.emplace_back([&, t] {
                for (uint32_t i = 0; i < perThread; ++i) {
                    sys.Send<TCount>(TActorId{}, checker, t, i);
                }
            });
        }
        for (auto& sender : senders) {
            sender.join();
        }
        ASSERT_TRUE(WaitFor([&] { return count.load(std::memory_order_acquire) == threads * perThread; }));
    }
    ASSERT_EQ(disorder.load(), 0);
}

struct TLifeCounts {
    std::atomic<int> Registered = 0;
    std::atomic<int> Unregistered = 0;
    std::atomic<int> Received = 0;
};

class TShortLived : public IActor {
public:
    explicit TShortLived(TLifeCounts& counts)
        : Counts(counts)
    { }

    void AfterRegister(TActorContext::TPtr) override {
        Counts.Registered.fetch_add(1);
    }

    void Receive(TMessageId, TBlob, TActorContext::TPtr) override {
        Counts.Received.fetch_add(1);
    }

    void BeforeUnregister(TActorContext::TPtr) override {
        Counts.Unregistered.fetch_add(1);
    }

    TLifeCounts& Counts;
};

// Threads outside the pool register actors and poison them at once, racing with the loops
// that free and reuse their slots
void test_pool_register_and_poison_from_threads() {
    constexpr int threads = 4;
    constexpr int perThread = 3000;
    TLifeCounts counts;
    {
        TRunningPool running(4);
        auto& sys = running.System;
        running.Pool.Start();
        std::vector<std::thread> registrars;
        for (int t = 0; t < threads; ++t) {
            registrars.emplace_back([&] {
                for (int i = 0; i < perThread; ++i) {
                    const auto id = sys.Register(std::make_unique<TShortLived>(counts));
                    sys.Send(TActorId{}, id, TCount::MessageId, TBlob{});
                    sys.Send<TPoison>(TActorId{}, id);
                    // Stale: dropped by the cookie, also when the slot has a new actor by now
                    sys.Send(TActorId{}, id, TCount::MessageId, TBlob{});
                }
            });
        }
        for (auto& registrar : registrars) {
            registrar.join();
        }
        ASSERT_TRUE(WaitFor([&] { return sys.ActorsSize() == 0; }));
    }
    ASSERT_EQ(counts.Registered.load(), threads * perThread);
    ASSERT_EQ(counts.Unregistered.load(), threads * perThread);
    ASSERT_EQ(counts.Received.load(), threads * perThread);
}

class TBusy : public IActor {
public:
    TBusy(std::mutex& lock, std::set<std::thread::id>& threads)
        : Lock(lock)
        , Threads(threads)
    { }

    void Receive(TMessageId, TBlob, TActorContext::TPtr ctx) override {
        {
            std::lock_guard guard(Lock);
            Threads.insert(std::this_thread::get_id());
        }
        const auto until = std::chrono::steady_clock::now() + std::chrono::microseconds(50);
        while (std::chrono::steady_clock::now() < until) { }
        if (++Runs == 20) {
            ctx->Send<TPoison>(ctx->Self());
        } else {
            ctx->Send<TCount>(ctx->Self());
        }
    }

    std::mutex& Lock;
    std::set<std::thread::id>& Threads;
    int Runs = 0;
};

// Work that starts on one loop spreads to the others
void test_pool_spreads_work() {
    std::mutex lock;
    std::set<std::thread::id> threads;
    {
        TRunningPool running(4);
        auto& sys = running.System;
        for (int i = 0; i < 200; ++i) {
            const auto id = sys.Register(std::make_unique<TBusy>(lock, threads));
            sys.Send<TCount>(id, id);
        }
        running.Pool.Start();
        ASSERT_TRUE(WaitFor([&] { return sys.ActorsSize() == 0; }, std::chrono::seconds(30)));
    }
    ASSERT_GT(threads.size(), 1u);
}

struct THandlerFaults {
    std::atomic<int> Received = 0;
    std::atomic<int> Unregistered = 0;
};

class TThrower : public IActor {
public:
    explicit TThrower(THandlerFaults& faults)
        : Faults(faults)
    { }

    void AfterRegister(TActorContext::TPtr) override {
        throw std::runtime_error("AfterRegister fails");
    }

    void Receive(TMessageId, TBlob, TActorContext::TPtr) override {
        if (Faults.Received.fetch_add(1) == 0) {
            throw std::runtime_error("the first Receive fails");
        }
    }

    void BeforeUnregister(TActorContext::TPtr) override {
        Faults.Unregistered.fetch_add(1);
        throw std::runtime_error("BeforeUnregister fails");
    }

    THandlerFaults& Faults;
};

// A handler that throws is logged, and its actor goes on: it gets its next messages and its TPoison
void test_pool_handler_exceptions() {
    THandlerFaults faults;
    {
        TRunningPool running(2);
        auto& sys = running.System;
        const auto id = sys.Register(std::make_unique<TThrower>(faults));
        for (int i = 0; i < 3; ++i) {
            sys.Send(TActorId{}, id, TCount::MessageId, TBlob{});
        }
        sys.Send<TPoison>(TActorId{}, id);
        running.Pool.Start();
        ASSERT_TRUE(WaitFor([&] { return sys.ActorsSize() == 0; }));
    }
    ASSERT_EQ(faults.Received.load(), 3);
    ASSERT_EQ(faults.Unregistered.load(), 1);
}

// Sends itself the next message until it is told to stop: its loop never runs out of work
class TSpinner : public IActor {
public:
    explicit TSpinner(std::atomic<bool>& stop)
        : Stop(stop)
    { }

    void Receive(TMessageId, TBlob, TActorContext::TPtr ctx) override {
        if (Stop.load()) {
            ctx->Send<TPoison>(ctx->Self());
        } else {
            ctx->Send<TCount>(ctx->Self());
        }
    }

    std::atomic<bool>& Stop;
};

// A loop that always has an actor to run still polls between its passes: a task submitted to it runs
template<typename TPoller>
void test_pool_busy_loop_polls() {
    std::atomic<bool> stop = false;
    std::atomic<bool> ran = false;
    TRunningPool<TPoller> running(1);
    const auto id = running.System.Register(std::make_unique<TSpinner>(stop));
    running.System.template Send<TCount>(id, id);
    running.Pool.Submit([](std::atomic<bool>& ran) -> TFuture<void, TLazyDetachedPolicy> {
        ran.store(true);
        co_return;
    }(ran));
    running.Pool.Start();
    const bool polled = WaitFor([&] { return ran.load(); });
    stop.store(true);
    ASSERT_TRUE(WaitFor([&] { return running.System.ActorsSize() == 0; }));
    ASSERT_TRUE(polled);
}

struct TWhat {
    static constexpr TMessageId MessageId = 501;
};

// Runs `use` in a handler on the pool
void RunOnPool(std::function<void(TActorContext::TPtr&)> use) {
    class TUser : public IActor {
    public:
        explicit TUser(std::function<void(TActorContext::TPtr&)> use)
            : Use(std::move(use))
        { }

        void Receive(TMessageId, TBlob, TActorContext::TPtr ctx) override {
            Use(ctx);
        }

        std::function<void(TActorContext::TPtr&)> Use;
    };

    TRunningPool running(2);
    const auto id = running.System.Register(std::make_unique<TUser>(std::move(use)));
    running.System.Send<TWhat>(id, id);
    running.Pool.Start();
    std::this_thread::sleep_for(std::chrono::seconds(10));
}

class TSleepy : public ICoroActor {
public:
    TFuture<void> CoReceive(TMessageId, TBlob, TActorContext::TPtr ctx) override {
        co_await ctx->Sleep(std::chrono::milliseconds(1));
    }
};

class TAsking : public IBehaviorActor, public TBehavior<TAsking, TWhat> {
public:
    explicit TAsking(TActorId& self)
        : Self(self)
    {
        Become(this);
    }

    TFuture<void> Receive(TWhat&&, TBlob, TActorContext::TPtr ctx) {
        // Asks itself: the reply cannot run before this handler is back
        co_await ctx->Ask<TWhat>(Self, TWhat{});
    }

    void HandleUnknownMessage(TMessageId, TBlob, TActorContext::TPtr) { }

    TActorId& Self;
};

// What the pool does not support yet stops the process with a message
void test_pool_unsupported_features_abort() {
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    EXPECT_DEATH(RunOnPool([](auto& ctx) {
        ctx->template Schedule<TWhat>(TClock::now(), ctx->Self(), ctx->Self());
    }), "does not support Schedule");
    EXPECT_DEATH(RunOnPool([](auto& ctx) {
        ctx->Cancel({1, TClock::now()});
    }), "does not support Cancel");
    EXPECT_DEATH(RunOnPool([](auto& ctx) {
        ctx->template Send<TWhat>(TActorId{2, 200, 1});
    }), "does not support actors on other nodes");
    EXPECT_DEATH(RunOnPool([](auto& ctx) {
        ctx->Send(TActorId{2, 200, 1}, TWhat::MessageId, TBlob{});
    }), "does not support actors on other nodes");
    EXPECT_DEATH({
        TRunningPool running(2);
        const auto id = running.System.Register(std::make_unique<TSleepy>());
        running.System.Send<TWhat>(id, id);
        running.Pool.Start();
        std::this_thread::sleep_for(std::chrono::seconds(10));
    }, "does not support handlers that suspend");
    EXPECT_DEATH({
        TRunningPool running(2);
        TActorId self;
        self = running.System.Register(std::make_unique<TAsking>(self));
        running.System.Send<TWhat>(self, self);
        running.Pool.Start();
        std::this_thread::sleep_for(std::chrono::seconds(10));
    }, "does not support handlers that suspend");
}

void test_pool_rejects_bad_size() {
    TPool empty(0);
    ASSERT_THROW(TSystem{empty}, std::invalid_argument);
    TPool large(65);
    ASSERT_THROW(TSystem{large}, std::invalid_argument);
}

#endif // _WIN32

} // namespace

#define TEST_SUITE_NAME "test_pool_actors"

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
    ADD_TEST(my_unit_poller, test_pool_no_lost_wakeup);
    ADD_TEST(unit_test, test_pool_external_senders);
    ADD_TEST(unit_test, test_pool_register_and_poison_from_threads);
    ADD_TEST(unit_test, test_pool_spreads_work);
    ADD_TEST(unit_test, test_pool_handler_exceptions);
    ADD_TEST(my_unit_poller, test_pool_busy_loop_polls);
    ADD_TEST(unit_test, test_pool_unsupported_features_abort);
    ADD_TEST(unit_test, test_pool_rejects_bad_size);
#endif

    return RUN_ALL_TESTS();
}
