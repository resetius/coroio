#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <iostream>
#include <memory>
#include <mutex>
#include <set>
#include <thread>
#include <utility>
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

// The long tests run a tenth of their size where the code is slower: sanitizers, no optimization
#if defined(__SANITIZE_THREAD__) || defined(__SANITIZE_ADDRESS__) || !defined(NDEBUG)
constexpr uint32_t SizeDivisor = 10;
#elif defined(__has_feature)
#if __has_feature(thread_sanitizer) || __has_feature(address_sanitizer)
constexpr uint32_t SizeDivisor = 10;
#else
constexpr uint32_t SizeDivisor = 1;
#endif
#else
constexpr uint32_t SizeDivisor = 1;
#endif

// A message of TNapper. Its blob dies with the frame of the handler, which must happen on the
// handler's loop (its context goes back to that loop's arena): the deleter checks the thread.
struct TNap {
    TCount Count;
    std::atomic<std::thread::id> Handler;
    std::atomic<int>* Faults = nullptr;
};

TBlob NapBlob(uint32_t sender, uint32_t seq, std::atomic<int>& faults) {
    auto* nap = new TNap;
    nap->Count = TCount{sender, seq};
    nap->Faults = &faults;
    return TBlob{TBlob::TRawPtr(nap, TBlobDeleter([](void* ptr) {
        auto* nap = static_cast<TNap*>(ptr);
        if (nap->Handler.load() != std::this_thread::get_id()) {
            nap->Faults->fetch_add(1);
        }
        delete nap;
    })), sizeof(TNap), TBlob::PointerType::Near};
}

// Sleeps `Sleeps` times for 0 ns per message. Checks that each handler wakes on the thread it
// slept on, that no two handlers of the actor overlap, and the order of each sender's messages.
class TNapper : public ICoroActor {
public:
    TNapper(uint32_t sleeps, uint32_t senders, std::atomic<uint64_t>& done, std::atomic<int>& faults)
        : Sleeps(sleeps)
        , Next(senders)
        , Done(done)
        , Faults(faults)
    { }

    TFuture<void> CoReceive(TMessageId, TBlob blob, TActorContext::TPtr ctx) override {
        if (Inside.exchange(true)) {
            Faults.fetch_add(1);
        }
        auto* nap = static_cast<TNap*>(blob.Data.get());
        nap->Handler.store(std::this_thread::get_id());
        const auto message = nap->Count;
        if (Next[message.Sender]++ != message.Seq) {
            Faults.fetch_add(1);
        }
        for (uint32_t i = 0; i < Sleeps; ++i) {
            const auto thread = std::this_thread::get_id();
            co_await ctx->Sleep(std::chrono::nanoseconds(0));
            if (std::this_thread::get_id() != thread) {
                Faults.fetch_add(1);
            }
        }
        Inside.store(false);
        Done.fetch_add(1, std::memory_order_release);
    }

    uint32_t Sleeps;
    // Plain: the handlers of one actor run one at a time, and TSan sees whether they are ordered
    std::vector<uint32_t> Next;
    std::atomic<bool> Inside = false;
    std::atomic<uint64_t>& Done;
    std::atomic<int>& Faults;
};

// 10^6 sleeps of 0 ns in handlers of 8 actors on 4 loops, with messages sent by 4 threads while
// the handlers are parked: each handler wakes where it slept and keeps its actor till it ends
void test_pool_sleep_zero() {
    constexpr uint32_t actors = 8;
    constexpr uint32_t senders = 4;
    constexpr uint32_t sleeps = 10;
    const uint32_t perSender = 12500 / senders / SizeDivisor;
    std::atomic<uint64_t> done = 0;
    std::atomic<int> faults = 0;
    {
        TRunningPool running(4);
        auto& sys = running.System;
        std::vector<TActorId> nappers;
        for (uint32_t a = 0; a < actors; ++a) {
            nappers.push_back(sys.Register(std::make_unique<TNapper>(sleeps, senders, done, faults)));
        }
        running.Pool.Start();
        std::vector<std::thread> threads;
        for (uint32_t t = 0; t < senders; ++t) {
            threads.emplace_back([&, t] {
                for (uint32_t i = 0; i < perSender; ++i) {
                    for (auto napper : nappers) {
                        sys.Send(TActorId{}, napper, TCount::MessageId, NapBlob(t, i, faults));
                    }
                }
            });
        }
        for (auto& thread : threads) {
            thread.join();
        }
        ASSERT_TRUE(WaitFor([&] { return done.load(std::memory_order_acquire) == actors * senders * perSender; }, std::chrono::seconds(60)));
    }
    ASSERT_EQ(faults.load(), 0);
}

struct TQuery {
    static constexpr TMessageId MessageId = 503;
    uint64_t Value = 0;
};

struct TReply {
    static constexpr TMessageId MessageId = 504;
    uint64_t Value = 0;
};

// Answers at once
class TEcho : public IActor {
public:
    void Receive(TMessageId, TBlob blob, TActorContext::TPtr ctx) override {
        ctx->Send<TReply>(ctx->Sender(), DeserializeNear<TQuery>(blob).Value + 1);
    }
};

// Asks an echo `Asks` times in one handler; every 16th ask follows a sleep, so the handler asks
// from a resume by the timers, outside a pass of its loop
class TAsker : public ICoroActor {
public:
    TAsker(TActorId echo, uint64_t asks, std::atomic<int>& done, std::atomic<int>& faults)
        : Echo(echo)
        , Asks(asks)
        , Done(done)
        , Faults(faults)
    { }

    TFuture<void> CoReceive(TMessageId, TBlob, TActorContext::TPtr ctx) override {
        for (uint64_t i = 0; i < Asks; ++i) {
            if (i % 16 == 0) {
                co_await ctx->Sleep(std::chrono::nanoseconds(0));
            }
            const auto thread = std::this_thread::get_id();
            const auto reply = co_await ctx->Ask<TReply>(Echo, TQuery{i});
            if (reply.Value != i + 1 || std::this_thread::get_id() != thread) {
                Faults.fetch_add(1);
            }
        }
        Done.fetch_add(1, std::memory_order_release);
    }

    TActorId Echo;
    uint64_t Asks;
    std::atomic<int>& Done;
    std::atomic<int>& Faults;
};

// 10^6 asks of echoes that answer at once, by 8 askers on 4 loops: the one-shot actor of an ask
// runs on the asker's loop or on another one, and the asker wakes on its own loop either way
void test_pool_instant_ask() {
    constexpr int askers = 8;
    constexpr int echoes = 4;
    const uint64_t asks = 125000 / SizeDivisor;
    std::atomic<int> done = 0;
    std::atomic<int> faults = 0;
    {
        TRunningPool running(4);
        auto& sys = running.System;
        std::vector<TActorId> echoIds;
        for (int e = 0; e < echoes; ++e) {
            echoIds.push_back(sys.Register(std::make_unique<TEcho>()));
        }
        for (int a = 0; a < askers; ++a) {
            const auto asker = sys.Register(std::make_unique<TAsker>(echoIds[a % echoes], asks, done, faults));
            sys.Send<TCount>(asker, asker);
        }
        running.Pool.Start();
        ASSERT_TRUE(WaitFor([&] { return done.load(std::memory_order_acquire) == askers; }, std::chrono::seconds(60)));
        // The one-shot actors are gone
        ASSERT_TRUE(WaitFor([&] { return sys.ActorsSize() == echoes + askers; }));
    }
    ASSERT_EQ(faults.load(), 0);
}

// Counts destroyed frames: a coroutine destroys the copy of its parameter with its frame
struct TFrameCount {
    explicit TFrameCount(std::atomic<int>& count)
        : Count(&count)
    { }

    TFrameCount(TFrameCount&& other) noexcept
        : Count(std::exchange(other.Count, nullptr))
    { }

    ~TFrameCount() {
        if (Count) {
            Count->fetch_add(1);
        }
    }

    std::atomic<int>* Count;
};

// Its first co_await is an Ask through loop 0 from another thread: it moves to loop 0 there. So it
// starts lazily: with g++ 15 an eager one races its ramp on the frame (a TSan report, lost frames).
TFuture<void, TLazyDetachedPolicy> AskFromOutside(IActorRuntime& home, TActorId echo, uint64_t value,
    std::atomic<std::thread::id>& loop0, std::atomic<int>& faults, TFrameCount)
{
    const auto caller = std::this_thread::get_id();
    const auto reply = co_await home.Ask<TReply>(echo, TQuery{value});
    // On loop 0, or here if the reply came before the asker suspended
    const auto thread = std::this_thread::get_id();
    if (reply.Value != value + 1 || (thread != loop0.load() && thread != caller)) {
        faults.fetch_add(1);
    }
}

// Coroutines of a thread outside the pool ask through Home() and go on on loop 0
void test_pool_external_ask() {
    const int asks = 100000 / SizeDivisor;
    std::atomic<std::thread::id> loop0;
    std::atomic<int> faults = 0;
    std::atomic<int> frames = 0;
    {
        TRunningPool running(4);
        auto& sys = running.System;
        const auto echo = sys.Register(std::make_unique<TEcho>());
        running.Pool.Submit(0, [](std::atomic<std::thread::id>& loop0) -> TFuture<void, TLazyDetachedPolicy> {
            loop0.store(std::this_thread::get_id());
            co_return;
        }(loop0));
        running.Pool.Start();
        ASSERT_TRUE(WaitFor([&] { return loop0.load() != std::thread::id(); }));
        for (int i = 0; i < asks; ++i) {
            AskFromOutside(sys.Home(), echo, i, loop0, faults, TFrameCount(frames)).Start(nullptr);
        }
        ASSERT_TRUE(WaitFor([&] { return frames.load() == asks; }));
        ASSERT_TRUE(WaitFor([&] { return sys.ActorsSize() == 1; }));
    }
    ASSERT_EQ(faults.load(), 0);
}

// As the HTTP router of qdbd: Ask, other work, then co_await. A reply that came first is
// taken without a suspension, on the asker's thread.
void test_pool_ask_answered_before_await() {
    constexpr int asks = 1000;
    std::atomic<int> faults = 0;
    std::atomic<int> frames = 0;
    {
        TRunningPool running(4);
        auto& sys = running.System;
        const auto echo = sys.Register(std::make_unique<TEcho>());
        running.Pool.Start();
        [](TSystem& sys, TActorId echo, std::atomic<int>& faults, TFrameCount) -> TFuture<void, TLazyDetachedPolicy> {
            const auto caller = std::this_thread::get_id();
            for (int i = 0; i < asks; ++i) {
                auto reply = sys.Home().Ask<TReply>(echo, TQuery{uint64_t(i)});
                // The one-shot actor is gone once it has answered
                while (sys.ActorsSize() != 1) {
                    std::this_thread::yield();
                }
                if ((co_await reply).Value != uint64_t(i) + 1 || std::this_thread::get_id() != caller) {
                    faults.fetch_add(1);
                }
            }
        }(sys, echo, faults, TFrameCount(frames)).Start(nullptr);
        // It never suspended: it is done
        ASSERT_EQ(frames.load(), 1);
    }
    ASSERT_EQ(faults.load(), 0);
}

struct TTicket {
    static constexpr TMessageId MessageId = 505;
    uint32_t Id = 0;
};

// Counts the tickets it gets, by id
class TTicketBox : public IActor {
public:
    explicit TTicketBox(std::vector<std::atomic<int>>& got)
        : Got(got)
    { }

    void Receive(TMessageId, TBlob blob, TActorContext::TPtr) override {
        Got[DeserializeNear<TTicket>(blob).Id].fetch_add(1);
    }

    std::vector<std::atomic<int>>& Got;
};

struct TArm {
    static constexpr TMessageId MessageId = 506;
    uint32_t Id = 0;
    uint32_t DelayUs = 0;
};

// Schedules a ticket for the box and publishes its event. For odd ids it sleeps first, so it
// schedules from a resume by the timers, outside a pass of its loop.
class TTicketScheduler : public ICoroActor {
public:
    TTicketScheduler(TActorId box, std::vector<NActors::TEvent>& events, std::vector<std::atomic<bool>>& ready)
        : Box(box)
        , Events(events)
        , Ready(ready)
    { }

    TFuture<void> CoReceive(TMessageId, TBlob blob, TActorContext::TPtr ctx) override {
        const auto arm = DeserializeNear<TArm>(blob);
        if (arm.Id % 2) {
            co_await ctx->Sleep(std::chrono::nanoseconds(0));
        }
        Events[arm.Id] = ctx->Schedule<TTicket>(TClock::now() + std::chrono::microseconds(arm.DelayUs), Box, Box, arm.Id);
        Ready[arm.Id].store(true, std::memory_order_release);
    }

    TActorId Box;
    std::vector<NActors::TEvent>& Events;
    std::vector<std::atomic<bool>>& Ready;
};

// Cancel from another thread at about the time the timer fires: a ticket arrives at most once.
// Tickets cancelled long before their time never arrive, and tickets not cancelled all arrive.
void test_pool_cancel_races_fire() {
    const uint32_t raced = 20000 / SizeDivisor;
    constexpr uint32_t kept = 1000;
    constexpr uint32_t early = 1000;
    std::vector<std::atomic<int>> got(raced + kept + early);
    std::vector<NActors::TEvent> events(raced);
    std::vector<std::atomic<bool>> ready(raced);
    {
        TRunningPool running(4);
        auto& sys = running.System;
        auto& home = sys.Home();
        const auto box = sys.Register(std::make_unique<TTicketBox>(got));
        const auto scheduler = sys.Register(std::make_unique<TTicketScheduler>(box, events, ready));
        running.Pool.Start();
        for (uint32_t i = raced; i < raced + kept; ++i) {
            home.Schedule<TTicket>(TClock::now() + std::chrono::milliseconds(1), box, box, i);
        }
        for (uint32_t i = raced + kept; i < raced + kept + early; ++i) {
            home.Cancel(home.Schedule<TTicket>(TClock::now() + std::chrono::milliseconds(100), box, box, i));
        }
        for (uint32_t i = 0; i < raced; ++i) {
            sys.Send<TArm>(TActorId{}, scheduler, i, i % 64);
            while (!ready[i].load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
            // From before the timer is due to well after it has fired
            const auto cancelAt = events[i].second + std::chrono::microseconds(int(i % 97) - 16);
            while (TClock::now() < cancelAt) {
            }
            home.Cancel(events[i]);
        }
        ASSERT_TRUE(WaitFor([&] {
            for (uint32_t i = raced; i < raced + kept; ++i) {
                if (got[i].load() == 0) {
                    return false;
                }
            }
            return true;
        }));
        // Past the time of the tickets cancelled early
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
    }
    uint32_t arrived = 0;
    for (uint32_t i = 0; i < raced; ++i) {
        ASSERT_LE(got[i].load(), 1) << i;
        arrived += got[i].load();
    }
    for (uint32_t i = raced; i < raced + kept; ++i) {
        ASSERT_EQ(got[i].load(), 1) << i;
    }
    for (uint32_t i = raced + kept; i < raced + kept + early; ++i) {
        ASSERT_EQ(got[i].load(), 0) << i;
    }
    std::cerr << "raced tickets that arrived: " << arrived << " of " << raced << "\n";
}

// Throws after its sleep on the first message
class TLateThrower : public ICoroActor {
public:
    explicit TLateThrower(std::atomic<int>& received)
        : Received(received)
    { }

    TFuture<void> CoReceive(TMessageId, TBlob, TActorContext::TPtr ctx) override {
        co_await ctx->Sleep(std::chrono::nanoseconds(0));
        if (Received.fetch_add(1) == 0) {
            throw std::runtime_error("the first handler fails after its sleep");
        }
    }

    std::atomic<int>& Received;
};

// A handler that throws after it suspended is logged, and its actor goes on
void test_pool_suspended_handler_exception() {
    std::atomic<int> received = 0;
    {
        TRunningPool running(2);
        auto& sys = running.System;
        const auto id = sys.Register(std::make_unique<TLateThrower>(received));
        for (int i = 0; i < 3; ++i) {
            sys.Send(TActorId{}, id, TCount::MessageId, TBlob{});
        }
        sys.Send<TPoison>(TActorId{}, id);
        running.Pool.Start();
        ASSERT_TRUE(WaitFor([&] { return sys.ActorsSize() == 0; }));
    }
    ASSERT_EQ(received.load(), 3);
}

// Counts what it gets; the count of its first incarnation goes on in the second
class TWellKnown : public IActor {
public:
    explicit TWellKnown(std::atomic<int>& count)
        : Count(count)
    { }

    void Receive(TMessageId, TBlob, TActorContext::TPtr) override {
        Count.fetch_add(1);
    }

    std::atomic<int>& Count;
};

// A well-known actor has a fixed id with WellKnownCookie; its id is free again after its TPoison
void test_pool_register_well_known() {
    std::atomic<int> count = 0;
    TRunningPool running(2);
    auto& sys = running.System;
    const auto id = sys.RegisterWellKnown(5, std::make_unique<TWellKnown>(count));
    ASSERT_TRUE(id == TActorId(1, 5, WellKnownCookie));
    ASSERT_THROW(sys.RegisterWellKnown(5, std::make_unique<TWellKnown>(count)), std::invalid_argument);
    ASSERT_THROW(sys.RegisterWellKnown(0, std::make_unique<TWellKnown>(count)), std::invalid_argument);
    ASSERT_THROW(sys.RegisterWellKnown(FirstDynamicActorId, std::make_unique<TWellKnown>(count)), std::invalid_argument);
    // Dynamic ids never take the reserved ones
    const auto dynamic = sys.Register(std::make_unique<TWellKnown>(count));
    ASSERT_GE(dynamic.ActorId(), FirstDynamicActorId);
    running.Pool.Start();
    sys.Send<TWhat>(TActorId{}, TActorId(1, 5, WellKnownCookie));
    ASSERT_TRUE(WaitFor([&] { return count.load() == 1; }));
    sys.Send<TPoison>(TActorId{}, id);
    ASSERT_TRUE(WaitFor([&] { return sys.ActorsSize() == 1; }));
    ASSERT_TRUE(sys.RegisterWellKnown(5, std::make_unique<TWellKnown>(count)) == id);
    sys.Send<TWhat>(TActorId{}, id);
    ASSERT_TRUE(WaitFor([&] { return count.load() == 2; }));
}

// Re-registers a well-known id from outside right after each TPoison while another thread keeps
// sending to it: late mail of the old actor may hold the token, and the registration waits for it
void test_pool_reregister_well_known_under_mail() {
    std::atomic<int> count = 0;
    std::atomic<bool> stop = false;
    TRunningPool running(2);
    auto& sys = running.System;
    const auto id = sys.RegisterWellKnown(5, std::make_unique<TWellKnown>(count));
    running.Pool.Start();
    std::thread sender([&] {
        while (!stop.load(std::memory_order_relaxed)) {
            sys.Send<TWhat>(TActorId{}, id);
        }
    });
    bool ok = true;
    for (int round = 0; ok && round < 2000; ++round) {
        sys.Send<TPoison>(TActorId{}, id);
        ok = WaitFor([&] { return sys.ActorsSize() == 0; });
        if (ok) {
            ok = sys.RegisterWellKnown(5, std::make_unique<TWellKnown>(count)) == id;
        }
    }
    const int before = count.load();
    ok = ok && WaitFor([&] { return count.load() > before; });
    stop = true;
    sender.join();
    ASSERT_TRUE(ok);
}

// Calls `Call` on its message
class TCall : public IActor {
public:
    explicit TCall(std::function<void()> call)
        : Call(std::move(call))
    { }

    void Receive(TMessageId, TBlob, TActorContext::TPtr) override {
        Call();
    }

    std::function<void()> Call;
};

// A handler would wait for its own loop to drop late mail of the old actor: it aborts instead
void test_pool_register_well_known_on_a_loop_aborts() {
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    EXPECT_DEATH({
        std::atomic<int> count = 0;
        TRunningPool running(2);
        auto& sys = running.System;
        const auto id = sys.Register(std::make_unique<TCall>([&] {
            sys.RegisterWellKnown(5, std::make_unique<TWellKnown>(count));
        }));
        sys.Send<TWhat>(id, id);
        running.Pool.Start();
        std::this_thread::sleep_for(std::chrono::seconds(10));
    }, "does not support RegisterWellKnown on a thread of the pool");
}

// Sends to itself and to `Peer` from a thread that its destructor joins, as qdbd's compute actor
// joins its workers. The destructor lets the thread send more before the join.
class TJoinsSender : public IActor {
public:
    TJoinsSender(TSystem& sys, const TActorId& peer)
        : Sys(sys)
        , Peer(peer)
    { }

    ~TJoinsSender() override {
        if (!Sender.joinable()) {
            return;
        }
        // These land while the system destroys the actor
        const uint64_t from = Sent.load();
        while (Sent.load() < from + 100) {
            std::this_thread::yield();
        }
        Stop = true;
        Sender.join();
    }

    void AfterRegister(TActorContext::TPtr ctx) override {
        Sender = std::thread([this, self = ctx->Self()] {
            while (!Stop.load()) {
                Sys.Send(TActorId{}, self, TCount::MessageId, TBlob{});
                Sys.Send(TActorId{}, Peer, TCount::MessageId, TBlob{});
                Sent.fetch_add(1);
                std::this_thread::yield();
            }
        });
    }

    void Receive(TMessageId, TBlob, TActorContext::TPtr) override { }

    TSystem& Sys;
    const TActorId& Peer;
    std::atomic<bool> Stop = false;
    std::atomic<uint64_t> Sent = 0;
    std::thread Sender;
};

// The system is destroyed mid-run with an actor whose destructor joins a thread that sends to it and to
// an actor registered after it, whose slot dies first: no mailbox may die before the last actor
void test_pool_destroys_actors_before_mailboxes() {
    std::atomic<uint64_t> count = 0;
    TActorId peer;
    TRunningPool running(2);
    auto& sys = running.System;
    sys.Register(std::make_unique<TJoinsSender>(sys, peer));
    peer = sys.Register(std::make_unique<TCounter>(count));
    running.Pool.Start();
    ASSERT_TRUE(WaitFor([&] { return count.load() > 100; }));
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
    ADD_TEST(unit_test, test_pool_sleep_zero);
    ADD_TEST(unit_test, test_pool_instant_ask);
    ADD_TEST(unit_test, test_pool_external_ask);
    ADD_TEST(unit_test, test_pool_ask_answered_before_await);
    ADD_TEST(unit_test, test_pool_cancel_races_fire);
    ADD_TEST(unit_test, test_pool_suspended_handler_exception);
    ADD_TEST(unit_test, test_pool_register_well_known);
    ADD_TEST(unit_test, test_pool_reregister_well_known_under_mail);
    ADD_TEST(unit_test, test_pool_register_well_known_on_a_loop_aborts);
    ADD_TEST(unit_test, test_pool_destroys_actors_before_mailboxes);
    ADD_TEST(unit_test, test_pool_rejects_bad_size);
#endif

    return RUN_ALL_TESTS();
}
