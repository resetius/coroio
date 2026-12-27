#include <chrono>
#include <array>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <exception>
#include <functional>
#include <mutex>
#include <random>
#include <stddef.h>
#ifndef _WIN32
#include <netinet/tcp.h>
#endif
#include <signal.h>
#include <iostream>
#include <thread>
#include <unordered_map>
#include <unordered_set>

#include <coroio/all.hpp>
#include <coroio/actors/actorsystem.hpp>
#include <coroio/actors/messages.hpp>
#include <coroio/actors/messages_factory.hpp>
#include <coroio/actors/output_buffer.hpp>
#include <coroio/actors/queue.hpp>
#include <coroio/actors/intrusive_list.hpp>
#ifndef _WIN32
#include <coroio/actors/pool_actorsystem.hpp>
#endif

#include "testlib.h"
#include "perf.h"

using namespace NNet;
using namespace NNet::NActors;

void test_actor_id_equality() {
    const TActorId actor(1, 64, 2);
    const TActorId same(1, 64, 2);
    const TActorId otherNode(2, 64, 2);
    const TActorId otherActor(1, 65, 2);
    const TActorId otherCookie(1, 64, 3);
    ASSERT_TRUE(actor == same);
    ASSERT_FALSE(actor != same);
    ASSERT_TRUE(TActorId{} == TActorId{});
    ASSERT_TRUE(TActorId{} != actor);
    for (const auto& other : {otherNode, otherActor, otherCookie}) {
        ASSERT_FALSE(actor == other);
        ASSERT_FALSE(other == actor);
        ASSERT_TRUE(actor != other);
        ASSERT_TRUE(other != actor);
    }

    struct TCollisionHash {
        size_t operator()(const TActorId&) const { return 0; }
    };
    std::unordered_map<TActorId, int, TCollisionHash> values{
        {actor, 1}, {otherNode, 2}, {otherActor, 3}, {otherCookie, 4},
    };
    ASSERT_EQ(values.size(), 4);
    ASSERT_EQ(values.at(same), 1);
    ASSERT_EQ(values.at(otherNode), 2);
    ASSERT_EQ(values.at(otherActor), 3);
    ASSERT_EQ(values.at(otherCookie), 4);
    ASSERT_EQ(values.erase(same), 1);
    ASSERT_EQ(values.size(), 3);
}

void test_actor_id_hash() {
    static_assert(noexcept(std::hash<TActorId>{}(TActorId{})));
    const TActorId actor(1, 64, 2);
    const TActorId same(1, 64, 2);
    ASSERT_TRUE(std::hash<TActorId>{}(actor) == std::hash<TActorId>{}(same));

    std::unordered_map<TActorId, int> values;
    std::unordered_set<TActorId> actors;
    const std::array ids{
        TActorId{}, actor, TActorId(2, 64, 2), TActorId(1, 65, 2), TActorId(1, 64, 3),
        TActorId(0xffff, 0xffffffff, 0xffff),
    };
    for (size_t i = 0; i < ids.size(); ++i) {
        ASSERT_TRUE(values.emplace(ids[i], i).second);
        ASSERT_TRUE(actors.insert(ids[i]).second);
    }
    ASSERT_FALSE(values.emplace(same, -1).second);
    ASSERT_FALSE(actors.insert(same).second);
    ASSERT_EQ(values.size(), ids.size());
    ASSERT_EQ(actors.size(), ids.size());
    for (size_t i = 0; i < ids.size(); ++i) {
        ASSERT_EQ(values.at(ids[i]), i);
        ASSERT_EQ(actors.count(ids[i]), 1);
    }
    ASSERT_EQ(values.erase(same), 1);
    ASSERT_EQ(actors.erase(same), 1);
    ASSERT_EQ(values.count(actor), 0);
    ASSERT_EQ(actors.count(actor), 0);
}

// The engine a test runs its actors on. Engine tests take its factory as a value, so one
// test body runs on every engine.
class TTestEngine {
public:
    virtual ~TTestEngine() = default;
    /// Register, Send, Schedule and Cancel of the test body go here.
    virtual IActorRuntime& Runtime() = 0;
    virtual size_t ActorsSize() const = 0;
    /// Starts delivering messages.
    virtual void Serve() = 0;
    /// Runs the engine until `ready()` holds or `timeout` passes; returns `ready()`.
    virtual bool RunUntil(const std::function<bool()>& ready, std::chrono::milliseconds timeout = std::chrono::seconds(30)) = 0;

    /// Runs the engine until no actor is left.
    bool RunUntilIdle(std::chrono::milliseconds timeout = std::chrono::seconds(30)) {
        return RunUntil([this] { return ActorsSize() == 0; }, timeout);
    }
};

using TEngineFactory = std::unique_ptr<TTestEngine> (*)();

class TSingleThreadEngine final : public TTestEngine {
public:
    TSingleThreadEngine() {
        // Steps return often enough to check the deadline of RunUntil
        Loop.Poller().SetMaxDuration(std::chrono::milliseconds(1));
    }

    IActorRuntime& Runtime() override {
        return System;
    }

    size_t ActorsSize() const override {
        return System.ActorsSize();
    }

    void Serve() override {
        System.Serve();
    }

    bool RunUntil(const std::function<bool()>& ready, std::chrono::milliseconds timeout) override {
        const auto deadline = TClock::now() + timeout;
        while (!ready() && TClock::now() < deadline) {
            Loop.Step();
        }
        return ready();
    }

private:
    TLoop<TDefaultPoller> Loop;
    TActorSystem System{&Loop.Poller()};
};

std::unique_ptr<TTestEngine> MakeSingleThreadEngine() {
    return std::make_unique<TSingleThreadEngine>();
}

#ifndef _WIN32
class TPoolEngine final : public TTestEngine {
public:
    TPoolEngine()
        : Pool(4)
        , System(Pool)
    { }

    ~TPoolEngine() override {
        Pool.Stop();
        Pool.Join();
    }

    // The test body runs outside the pool: Register, Send, Schedule and Cancel of loop 0 work from any thread
    IActorRuntime& Runtime() override {
        return System.Home();
    }

    size_t ActorsSize() const override {
        return System.ActorsSize();
    }

    void Serve() override {
        Pool.Start();
    }

    bool RunUntil(const std::function<bool()>& ready, std::chrono::milliseconds timeout) override {
        const auto deadline = TClock::now() + timeout;
        while (!ready() && TClock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return ready();
    }

private:
    TLoopPool<TDefaultPoller> Pool;
    TPoolActorSystem<TDefaultPoller> System;
};

std::unique_ptr<TTestEngine> MakePoolEngine() {
    return std::make_unique<TPoolEngine>();
}
#endif

#ifndef _WIN32
void test_actor_system_notifier_factory() {
    TLoop<TDefaultPoller> loop;
    loop.Poller().SetMaxDuration(std::chrono::milliseconds(1));
    TActorSystem system(&loop.Poller());
    auto first = system.CreateNotifier();
    auto second = system.CreateNotifier();
    auto firstWait = first->Wait();
    auto secondWait = second->Wait();
    for (int i = 0; i < 1000; ++i) {
        first->Notify();
    }
    const auto deadline = TClock::now() + std::chrono::seconds(5);
    while (!firstWait.done() && TClock::now() < deadline) {
        loop.Step();
    }
    ASSERT_TRUE(firstWait.done());
    firstWait.await_resume();
    ASSERT_FALSE(secondWait.done());
    auto next = first->Wait();
    ASSERT_FALSE(next.done());
    second->Notify();
    while (!secondWait.done() && TClock::now() < deadline) {
        loop.Step();
    }
    ASSERT_TRUE(secondWait.done());
    secondWait.await_resume();
    ASSERT_FALSE(next.done());
}

struct TNotifierActorState {
    std::unique_ptr<INotifier> Notifier;
    bool Waiting = false;
    int Payload = 0;
    int Observed = 0;
};

class TNotifierActor : public ICoroActor {
public:
    explicit TNotifierActor(TNotifierActorState& state)
        : State_(state)
    {}

    void AfterRegister(TActorContext::TPtr ctx) override {
        State_.Notifier = ctx->CreateNotifier();
    }

    TFuture<void> CoReceive(TMessageId, TBlob, TActorContext::TPtr ctx) override {
        State_.Waiting = true;
        co_await State_.Notifier->Wait();
        State_.Observed = State_.Payload;
        ctx->Send<TPoison>(ctx->Self());
    }

private:
    TNotifierActorState& State_;
};

void test_actor_context_notifier_factory(TEngineFactory makeEngine) {
    auto engine = makeEngine();
    auto& system = engine->Runtime();
    // Declared after the engine, so destroyed before it: the notifiers die before the system and its poller
    TNotifierActorState first;
    TNotifierActorState second;
    const auto firstId = system.Register(std::make_unique<TNotifierActor>(first));
    const auto secondId = system.Register(std::make_unique<TNotifierActor>(second));
    system.Send(firstId, firstId, 100, TBlob{});
    system.Send(secondId, secondId, 100, TBlob{});
    engine->Serve();
    auto stepUntil = [&](auto ready) {
        ASSERT_TRUE(engine->RunUntil(ready, std::chrono::seconds(5)));
    };
    ASSERT_NO_FATAL_FAILURE(stepUntil([&] { return first.Waiting && second.Waiting; }));
    std::thread firstProducer([&] {
        first.Payload = 42;
        for (int i = 0; i < 1000; ++i) {
            first.Notifier->Notify();
        }
    });
    firstProducer.join();
    ASSERT_NO_FATAL_FAILURE(stepUntil([&] { return first.Observed == 42 && engine->ActorsSize() == 1; }));
    ASSERT_EQ(second.Observed, 0);
    std::thread secondProducer([&] {
        second.Payload = 17;
        second.Notifier->Notify();
    });
    secondProducer.join();
    ASSERT_NO_FATAL_FAILURE(stepUntil([&] { return second.Observed == 17 && engine->ActorsSize() == 0; }));
}
#endif

struct TState {
    bool usePerf = false;
    int maxIterations = 1000000;
    int messageSize = 0;
};

struct TPingMessage {
    static constexpr TMessageId MessageId = 100;
};

struct TPongMessage {
    static constexpr TMessageId MessageId = 200;
};

class TPingActor : public ICoroActor {
public:
    TFuture<void> CoReceive(TMessageId messageId, TBlob blob, TActorContext::TPtr ctx) override {
        std::cerr << "Received Pong message from: " << ctx->Sender().ToString() << ", message: " << counter++ << "\n";
        co_await ctx->Sleep(std::chrono::milliseconds(1000));
        ctx->Send<TPingMessage>(ctx->Sender());
        if (counter == 4) {
            ctx->Send<TPoison>(ctx->Self());
        }
        co_return;
    }

    int counter = 0;
};

class TPongActor : public IActor {
public:
    void Receive(TMessageId messageId, TBlob blob, TActorContext::TPtr ctx) override {
        std::cerr << "Received Ping message from: " << ctx->Sender().ToString() << ", message: " << counter++ << "\n";
        ctx->Send<TPongMessage>(ctx->Sender());
        if (counter == 5) {
            ctx->Send<TPoison>(ctx->Self());
        }
    }

    int counter = 0;
};

class TAskerActor : public ICoroActor {
    TFuture<void> CoReceive(TMessageId messageId, TBlob blob, TActorContext::TPtr ctx) override {
        std::cerr << "Asker Received message from: " << ctx->Sender().ToString() << "\n";
        auto result = co_await ctx->Ask<TPongMessage>(ctx->Sender(), TPingMessage{});
        std::cerr << "Reply received from " << ctx->Sender().ToString() << ", message: " << result.MessageId << "\n";

        ctx->Send<TPoison>(ctx->Self());
        std::cerr << "PoisonPill sent\n";

        co_return;
    }
};

class TResponderActor : public ICoroActor {
    TFuture<void> CoReceive(TMessageId messageId, TBlob blob, TActorContext::TPtr ctx) override {
        std::cerr << "Responder Received message from: " << ctx->Sender().ToString() << "\n";
        co_await ctx->Sleep(std::chrono::milliseconds(1000));
        ctx->Send<TPoison>(ctx->Self());
        std::cerr << "PoisonPill sent\n";

        // Last: on the pool the asker prints on another thread as soon as it has the reply
        ctx->Send<TPongMessage>(ctx->Sender());
        co_return;
    }
};

void test_ping_pong(TEngineFactory makeEngine) {
    auto engine = makeEngine();
    auto& actorSystem = engine->Runtime();

    auto pingActorId = actorSystem.Register(std::move(std::make_unique<TPingActor>()));
    auto pongActorId = actorSystem.Register(std::move(std::make_unique<TPongActor>()));
    std::cerr << "PingActor: " << pingActorId.ToString() << "\n";
    std::cerr << "PongActor: " << pongActorId.ToString() << "\n";

    actorSystem.Send<TPingMessage>(pingActorId, pongActorId);

    engine->Serve();

    ASSERT_TRUE(engine->RunUntilIdle());
}

void test_ask_respond(TEngineFactory makeEngine) {
    auto engine = makeEngine();
    auto& actorSystem = engine->Runtime();

    auto askerActorId = actorSystem.Register(std::move(std::make_unique<TAskerActor>()));
    auto responderActorId = actorSystem.Register(std::move(std::make_unique<TResponderActor>()));
    std::cerr << "AskerActor: " << askerActorId.ToString() << "\n";
    std::cerr << "ResponderActor: " << responderActorId.ToString() << "\n";

    actorSystem.Send<TPingMessage>(responderActorId, askerActorId);

    engine->Serve();

    ASSERT_TRUE(engine->RunUntilIdle());
}

struct TAsyncWork { static constexpr TMessageId MessageId = 400; };
struct TAsyncDone { static constexpr TMessageId MessageId = 401; };
struct TAsyncGo { static constexpr TMessageId MessageId = 402; };

struct TAsyncWorker : IBehaviorActor, TBehavior<TAsyncWorker, TAsyncWork> {
    TAsyncWorker() { Become(this); }
    TFuture<void> Receive(TAsyncWork&&, TBlob, TActorContext::TPtr ctx) {
        co_await ctx->Sleep(std::chrono::milliseconds(5));
        ctx->Send<TAsyncDone>(ctx->Sender());
    }
    void HandleUnknownMessage(TMessageId, TBlob, TActorContext::TPtr) {}
};

struct TAsyncBoss : IBehaviorActor, TBehavior<TAsyncBoss, TAsyncGo, TAsyncDone> {
    TAsyncBoss(std::vector<TActorId> workers, std::atomic<int>& done) : Workers(std::move(workers)), Done(done) { Become(this); }
    void Receive(TAsyncGo&&, TBlob, TActorContext::TPtr ctx) {
        for (auto w : Workers) {
            ctx->Send<TAsyncWork>(w);
        }
    }
    void Receive(TAsyncDone&&, TBlob, TActorContext::TPtr) { ++Done; }
    void HandleUnknownMessage(TMessageId, TBlob, TActorContext::TPtr) {}
    std::vector<TActorId> Workers;
    std::atomic<int>& Done;
};

// Async handlers of several actors serving one sender must all complete:
// the pending future belongs to the receiving actor, not to the sender.
void test_async_handler_scatter_gather(TEngineFactory makeEngine) {
    auto engine = makeEngine();
    auto& actorSystem = engine->Runtime();

    std::vector<TActorId> workers;
    for (int i = 0; i < 4; ++i) {
        workers.push_back(actorSystem.Register(std::make_unique<TAsyncWorker>()));
    }
    std::atomic<int> done = 0;
    auto boss = actorSystem.Register(std::make_unique<TAsyncBoss>(workers, done));
    actorSystem.Send<TAsyncGo>(boss, boss);
    engine->Serve();

    engine->RunUntil([&] { return done == 4; }, std::chrono::milliseconds(200));
    ASSERT_EQ(done.load(), 4);
}

class TSingleShotActor : public IActor {
public:
    void Receive(TMessageId messageId, TBlob blob, TActorContext::TPtr ctx) override {
        std::cerr << "Received Pong message from: " << ctx->Sender().ToString() << "\n";
        ctx->Send<TPingMessage>(ctx->Sender());
        ctx->Send<TPoison>(ctx->Self());
    }
};

void test_schedule(TEngineFactory makeEngine) {
    auto engine = makeEngine();
    auto& actorSystem = engine->Runtime();

    auto pingActorId = actorSystem.Register(std::move(std::make_unique<TSingleShotActor>()));
    std::cerr << "PingActor: " << pingActorId.ToString() << "\n";

    auto now = std::chrono::steady_clock::now();
    auto later = now + std::chrono::milliseconds(1000);

    engine->Serve();
    actorSystem.Schedule<TPingMessage>(later, pingActorId, pingActorId);

    ASSERT_TRUE(engine->RunUntilIdle());

    auto elapsed = std::chrono::steady_clock::now() - now;
    std::cerr << "Elapsed time: " << std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count() << " ms\n";
    ASSERT_TRUE(elapsed >= std::chrono::milliseconds(1000));
}

void test_schedule_cancel(TEngineFactory makeEngine) {
    auto engine = makeEngine();
    auto& actorSystem = engine->Runtime();

    auto pingActorId = actorSystem.Register(std::move(std::make_unique<TSingleShotActor>()));
    std::cerr << "PingActor: " << pingActorId.ToString() << "\n";

    auto now = std::chrono::steady_clock::now();
    auto later = now + std::chrono::milliseconds(1000);

    engine->Serve();
    auto timer = actorSystem.Schedule<TPingMessage>(later, pingActorId, pingActorId);
    actorSystem.Cancel(timer);
    later = now + std::chrono::milliseconds(10);

    actorSystem.Schedule<TPingMessage>(later, pingActorId, pingActorId);

    ASSERT_TRUE(engine->RunUntilIdle());

    auto elapsed = std::chrono::steady_clock::now() - now;
    std::cerr << "Elapsed time: " << std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count() << " ms\n";
    ASSERT_TRUE(elapsed >= std::chrono::milliseconds(10) && elapsed < std::chrono::milliseconds(1000));
}

class TSleeper : public ICoroActor {
public:
    explicit TSleeper(std::atomic<bool>& asleep)
        : Asleep(asleep)
    { }

    TFuture<void> CoReceive(TMessageId, TBlob, TActorContext::TPtr ctx) override {
        Asleep = true;
        co_await ctx->Sleep(std::chrono::hours(1));
    }

    std::atomic<bool>& Asleep;
};

// The frame of a suspended handler frees its context when the system is destroyed:
// the context arena must still be alive then (a use-after-free under ASan otherwise).
void test_system_destroyed_while_handler_sleeps(TEngineFactory makeEngine) {
    std::atomic<bool> asleep = false;
    auto engine = makeEngine();
    auto& actorSystem = engine->Runtime();
    auto sleeper = actorSystem.Register(std::make_unique<TSleeper>(asleep));
    actorSystem.Send<TPingMessage>(sleeper, sleeper);
    engine->Serve();
    ASSERT_TRUE(engine->RunUntil([&] { return asleep.load(); }));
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
void test_suspended_handler_exception(TEngineFactory makeEngine) {
    std::atomic<int> received = 0;
    auto engine = makeEngine();
    auto& actorSystem = engine->Runtime();
    const auto id = actorSystem.Register(std::make_unique<TLateThrower>(received));
    for (int i = 0; i < 3; ++i) {
        actorSystem.Send<TPingMessage>(TActorId{}, id);
    }
    actorSystem.Send<TPoison>(TActorId{}, id);
    engine->Serve();
    ASSERT_TRUE(engine->RunUntilIdle());
    ASSERT_EQ(received.load(), 3);
}

struct TValueMessage {
    static constexpr TMessageId MessageId = 410;
    int Value = 0;
};

class TValueRecorder : public IActor {
public:
    explicit TValueRecorder(std::vector<int>& values)
        : Values(values)
    { }

    void Receive(TMessageId, TBlob blob, TActorContext::TPtr ctx) override {
        Values.push_back(DeserializeNear<TValueMessage>(blob).Value);
        if (Values.back() == 3) {
            ctx->Send<TPoison>(ctx->Self());
        }
    }

    std::vector<int>& Values;
};

// The context reaches TActorSystem's Register, Schedule and Cancel through IActorRuntime.
class TRuntimeUser : public IActor {
public:
    explicit TRuntimeUser(std::vector<int>& values)
        : Values(values)
    { }

    void Receive(TMessageId, TBlob, TActorContext::TPtr ctx) override {
        auto child = ctx->Register(std::make_unique<TValueRecorder>(Values));
        ctx->Send<TValueMessage>(child, 1);
        auto now = TClock::now();
        ctx->Cancel(ctx->Schedule<TValueMessage>(now + std::chrono::milliseconds(5), ctx->Self(), child, 2));
        ctx->Schedule<TValueMessage>(now + std::chrono::milliseconds(10), ctx->Self(), child, 3);
        ctx->Send<TPoison>(ctx->Self());
    }

    std::vector<int>& Values;
};

void test_actor_context_register_schedule_cancel(TEngineFactory makeEngine) {
    auto engine = makeEngine();
    auto& actorSystem = engine->Runtime();
    std::vector<int> values;
    auto user = actorSystem.Register(std::make_unique<TRuntimeUser>(values));
    actorSystem.Send<TValueMessage>(user, user);
    engine->Serve();
    ASSERT_TRUE(engine->RunUntilIdle());
    ASSERT_EQ(values, (std::vector<int>{1, 3}));
}

// TVectorStream as the IOutputStream that RemoteStream returns
struct TFrameStream final : IOutputStream, TVectorStream {
    std::span<char> Acquire(size_t size) override {
        return TVectorStream::Acquire(size);
    }

    void Commit(size_t size) override {
        TVectorStream::Commit(size);
    }

    uint64_t Offset() const override {
        return TVectorStream::Offset();
    }
};

// An engine other than TActorSystem, with actors and a queue of its own, stepped by hand:
// handlers reach it only through IActorRuntime.
class TQueueRuntime final : public IActorRuntime {
public:
    static constexpr TLocalActorId FirstId = 200;

    explicit TQueueRuntime(TPollerBase* poller)
        : IActorRuntime(poller, 1)
    { }

    using IActorRuntime::Send;
    void Send(TActorId sender, TActorId recipient, TMessageId messageId, TBlob blob) override {
        Queue.push_back({sender, recipient, messageId, std::move(blob)});
    }

    NActors::TEvent Schedule(TTime when, TActorId sender, TActorId recipient, TMessageId messageId, TBlob blob) override {
        Scheduled.push_back({sender, recipient, messageId, std::move(blob)});
        return {static_cast<unsigned>(Scheduled.size()), when};
    }

    void Cancel(NActors::TEvent event) override {
        Cancelled.push_back(event.first);
    }

    TActorId Register(IActor::TPtr actor) override {
        TActorId id{1, static_cast<TLocalActorId>(FirstId + Actors.size()), 1};
        Actors.push_back(std::move(actor));
        Actors.back()->AfterRegister(MakeContext(id, id));
        return id;
    }

    // Delivers one queued message; false if there is none.
    bool Step() {
        if (Queue.empty()) {
            return false;
        }
        auto envelope = std::move(Queue.front());
        Queue.pop_front();
        auto& actor = Actors.at(envelope.Recipient.ActorId() - FirstId);
        if (envelope.MessageId == TPoison::MessageId) {
            actor.reset();
        } else if (actor) {
            actor->Receive(envelope.MessageId, std::move(envelope.Blob), MakeContext(envelope.Sender, envelope.Recipient));
        }
        return true;
    }

    std::deque<TEnvelope> Queue;
    std::vector<TEnvelope> Scheduled;
    std::vector<unsigned> Cancelled;
    std::vector<IActor::TPtr> Actors;
    std::vector<TFuture<void>> Parked;
    TFrameStream Remote;
    std::vector<TActorId> Flushed;
    std::vector<TActorId> Dropped;

private:
    void AddPendingFuture(TLocalActorId, TFuture<void>&& future) override {
        Parked.emplace_back(std::move(future));
    }

    IOutputStream* RemoteStream(TActorId recipient) override {
        Flushed.push_back(recipient);
        return &Remote;
    }

    void DropLocalMessage(TActorId recipient) override {
        Dropped.push_back(recipient);
    }

    void Resume(THandle handle) override {
        handle.resume();
    }
};

struct TTextMessage {
    static constexpr TMessageId MessageId = 411;
    using LocalMessage = void;
    std::string Text;
};

class TEchoActor : public IActor {
public:
    void Receive(TMessageId, TBlob, TActorContext::TPtr ctx) override {
        ctx->Send<TPongMessage>(ctx->Sender());
    }
};

// Uses every part of the context: typed and blob sends, a remote recipient, a local-only
// message to it, Sleep, Ask, Schedule, Cancel and Register.
class TTraveller : public ICoroActor {
public:
    TTraveller(TActorId echo, std::vector<int>& values, bool& done)
        : Echo(echo)
        , Values(values)
        , Done(done)
    { }

    TFuture<void> CoReceive(TMessageId, TBlob, TActorContext::TPtr ctx) override {
        const TActorId remote{2, 300, 9};
        co_await ctx->Sleep(std::chrono::milliseconds(1));
        // The awaiter of Ask throws unless the reply is a TPongMessage.
        co_await ctx->Ask<TPongMessage>(Echo, TPingMessage{});
        ctx->Send<TValueMessage>(remote, 7);
        ctx->Send<TTextMessage>(remote, "stays here");
        auto child = ctx->Register(std::make_unique<TValueRecorder>(Values));
        TAllocator alloc;
        ctx->Send(child, TValueMessage::MessageId, SerializeNear<TValueMessage>(alloc, 1));
        ctx->Send<TValueMessage>(child, 2);
        ctx->Forward<TValueMessage>(child, 4);
        ctx->SendAs<TValueMessage>(Echo, child, 3);
        ctx->Cancel(ctx->Schedule<TValueMessage>(TClock::now(), ctx->Self(), child, 5));
        Done = true;
    }

    TActorId Echo;
    std::vector<int>& Values;
    bool& Done;
};

void test_actors_on_another_runtime() {
    TLoop<TDefaultPoller> loop;
    TQueueRuntime runtime(&loop.Poller());
    std::vector<int> values;
    bool done = false;
    auto echo = runtime.Register(std::make_unique<TEchoActor>());
    auto traveller = runtime.Register(std::make_unique<TTraveller>(echo, values, done));
    const TActorId starter{1, 150, 3};
    runtime.Send<TPingMessage>(starter, traveller);
    while (!done) {
        while (runtime.Step()) { }
        if (!done) {
            loop.Step();
        }
    }
    while (runtime.Step()) { }

    // The traveller, the echo, the one-shot actor of Ask (gone after its TPoison) and the recorder (gone after 3)
    ASSERT_EQ(runtime.Actors.size(), 4);
    ASSERT_TRUE(runtime.Actors[0] && runtime.Actors[1] && !runtime.Actors[2] && !runtime.Actors[3]);
    ASSERT_EQ(runtime.Parked.size(), 1);
    ASSERT_TRUE(runtime.Parked[0].done());
    ASSERT_EQ(values, (std::vector<int>{1, 2, 4, 3}));

    const TActorId remote{2, 300, 9};
    ASSERT_EQ(runtime.Flushed, (std::vector<TActorId>{remote}));
    ASSERT_EQ(runtime.Dropped, (std::vector<TActorId>{remote}));
    ASSERT_EQ(runtime.Remote.Committed, sizeof(THeader) + sizeof(int));
    THeader header;
    std::memcpy(&header, runtime.Remote.Data.data(), sizeof(header));
    ASSERT_EQ(header.Sender, traveller);
    ASSERT_EQ(header.Recipient, remote);
    ASSERT_EQ(header.MessageId, TValueMessage::MessageId);
    int value = 0;
    std::memcpy(&value, runtime.Remote.Data.data() + sizeof(header), sizeof(value));
    ASSERT_EQ(value, 7);

    ASSERT_EQ(runtime.Scheduled.size(), 1);
    ASSERT_EQ(runtime.Scheduled[0].Sender, traveller);
    ASSERT_EQ(DeserializeNear<TValueMessage>(runtime.Scheduled[0].Blob).Value, 5);
    ASSERT_EQ(runtime.Cancelled, (std::vector<unsigned>{1}));
}

// Engine tests with synchronous actors that send from their handlers only: the single-thread
// engine runs them as they are, and on the pool the same actors race across its loops.
// The state a test reads is declared before its engine, so the loops stop before it dies.

struct TBall {
    static constexpr TMessageId MessageId = 430;
    uint32_t Hits = 0;
};

// Returns the ball to its sender until it has been hit `Total` times
class TBouncer : public IActor {
public:
    TBouncer(uint32_t total, std::vector<uint32_t>& hits)
        : Total(total)
        , Hits(hits)
    { }

    void Receive(TMessageId, TBlob blob, TActorContext::TPtr ctx) override {
        const uint32_t hits = DeserializeNear<TBall>(blob).Hits;
        Hits.push_back(hits);
        if (hits < Total) {
            ctx->Send<TBall>(ctx->Sender(), hits + 1);
        } else {
            ctx->Send<TPoison>(ctx->Sender());
            ctx->Send<TPoison>(ctx->Self());
        }
    }

    uint32_t Total;
    std::vector<uint32_t>& Hits;
};

void test_sync_ping_pong(TEngineFactory makeEngine) {
    constexpr uint32_t total = 20000;
    std::vector<uint32_t> first;
    std::vector<uint32_t> second;
    auto engine = makeEngine();
    auto& sys = engine->Runtime();
    const auto a = sys.Register(std::make_unique<TBouncer>(total, first));
    const auto b = sys.Register(std::make_unique<TBouncer>(total, second));
    sys.Send<TBall>(b, a, 0u);
    engine->Serve();
    ASSERT_TRUE(engine->RunUntilIdle());
    ASSERT_EQ(first.size() + second.size(), total + 1);
    for (size_t i = 0; i < first.size(); ++i) {
        ASSERT_EQ(first[i], 2 * i);
    }
    for (size_t i = 0; i < second.size(); ++i) {
        ASSERT_EQ(second[i], 2 * i + 1);
    }
}

struct TToken {
    static constexpr TMessageId MessageId = 431;
    uint32_t HopsLeft = 0;
};

struct TTokenDone {
    static constexpr TMessageId MessageId = 432;
};

class TRingMember : public IActor {
public:
    TRingMember(size_t index, const std::vector<TActorId>& ring, TActorId collector, uint64_t& received)
        : Index(index)
        , Ring(ring)
        , Collector(collector)
        , Received(received)
    { }

    void Receive(TMessageId, TBlob blob, TActorContext::TPtr ctx) override {
        ++Received;
        const uint32_t hops = DeserializeNear<TToken>(blob).HopsLeft;
        if (hops == 0) {
            ctx->Send<TTokenDone>(Collector);
        } else {
            ctx->Send<TToken>(Ring[(Index + 1) % Ring.size()], hops - 1);
        }
    }

    size_t Index;
    const std::vector<TActorId>& Ring;
    TActorId Collector;
    uint64_t& Received;
};

class TTokenCollector : public IActor {
public:
    TTokenCollector(uint32_t expected, const std::vector<TActorId>& ring, uint32_t& done)
        : Expected(expected)
        , Ring(ring)
        , Done(done)
    { }

    void Receive(TMessageId, TBlob, TActorContext::TPtr ctx) override {
        if (++Done == Expected) {
            for (auto member : Ring) {
                ctx->Send<TPoison>(member);
            }
            ctx->Send<TPoison>(ctx->Self());
        }
    }

    uint32_t Expected;
    const std::vector<TActorId>& Ring;
    uint32_t& Done;
};

// Many tokens go round a ring at once: on the pool the loops steal the members from each other
void test_ring_of_actors(TEngineFactory makeEngine) {
    constexpr size_t members = 64;
    constexpr uint32_t tokens = 256;
    constexpr uint32_t hops = 40;
    std::vector<TActorId> ring(members);
    std::vector<uint64_t> received(members);
    uint32_t done = 0;
    auto engine = makeEngine();
    auto& sys = engine->Runtime();
    const auto collector = sys.Register(std::make_unique<TTokenCollector>(tokens, ring, done));
    for (size_t i = 0; i < members; ++i) {
        ring[i] = sys.Register(std::make_unique<TRingMember>(i, ring, collector, received[i]));
    }
    for (uint32_t i = 0; i < tokens; ++i) {
        sys.Send<TToken>(TActorId{}, ring[i % members], hops);
    }
    engine->Serve();
    ASSERT_TRUE(engine->RunUntilIdle());
    ASSERT_EQ(done, tokens);
    uint64_t total = 0;
    for (auto count : received) {
        total += count;
    }
    ASSERT_EQ(total, uint64_t(tokens) * (hops + 1));
}

struct THello {
    static constexpr TMessageId MessageId = 433;
};

struct TStartChildren {
    static constexpr TMessageId MessageId = 434;
};

struct TLifecycle {
    std::atomic<int> Unregistered = 0;
    std::atomic<int> Early = 0;
    int Hellos = 0;
    int Pongs = 0;
    int Disorder = 0;
};

class TChild : public IActor {
public:
    TChild(TActorId parent, TLifecycle& state)
        : Parent(parent)
        , State(state)
    { }

    void AfterRegister(TActorContext::TPtr ctx) override {
        Started = true;
        ctx->Send<THello>(Parent);
    }

    void Receive(TMessageId, TBlob, TActorContext::TPtr ctx) override {
        if (!Started) {
            ++State.Early;
        }
        ctx->Send<TPongMessage>(Parent);
        ctx->Send<TPoison>(ctx->Self());
    }

    void BeforeUnregister(TActorContext::TPtr) override {
        ++State.Unregistered;
    }

    TActorId Parent;
    TLifecycle& State;
    bool Started = false;
};

class TParent : public IActor {
public:
    TParent(int children, TLifecycle& state)
        : Children(children)
        , State(state)
    { }

    void Receive(TMessageId messageId, TBlob, TActorContext::TPtr ctx) override {
        if (messageId == TStartChildren::MessageId) {
            for (int i = 0; i < Children; ++i) {
                // The ping may come first: AfterRegister still runs before it
                const auto child = ctx->Register(std::make_unique<TChild>(ctx->Self(), State));
                ctx->Send<TPingMessage>(child);
            }
        } else if (messageId == THello::MessageId) {
            ++State.Hellos;
        } else if (messageId == TPongMessage::MessageId) {
            // A child says hello in AfterRegister, before its pong
            if (State.Hellos < ++State.Pongs) {
                ++State.Disorder;
            }
            if (State.Pongs == Children) {
                ctx->Send<TPoison>(ctx->Self());
            }
        }
    }

    void BeforeUnregister(TActorContext::TPtr) override {
        ++State.Unregistered;
    }

    int Children;
    TLifecycle& State;
};

// AfterRegister runs once, before the first message; BeforeUnregister runs once, on TPoison
void test_actor_lifecycle(TEngineFactory makeEngine) {
    constexpr int children = 500;
    TLifecycle state;
    auto engine = makeEngine();
    auto& sys = engine->Runtime();
    const auto parent = sys.Register(std::make_unique<TParent>(children, state));
    sys.Send<TStartChildren>(parent, parent);
    engine->Serve();
    ASSERT_TRUE(engine->RunUntilIdle());
    ASSERT_EQ(state.Hellos, children);
    ASSERT_EQ(state.Pongs, children);
    ASSERT_EQ(state.Disorder, 0);
    ASSERT_EQ(state.Early.load(), 0);
    ASSERT_EQ(state.Unregistered.load(), children + 1);
}

struct THandlerFaults {
    std::atomic<int> Received = 0;
    std::atomic<int> Unregistered = 0;
};

// Throws what is not a std::exception from its first Receive and from BeforeUnregister
class TNonStdThrower : public IActor {
public:
    explicit TNonStdThrower(THandlerFaults& faults)
        : Faults(faults)
    { }

    void Receive(TMessageId, TBlob, TActorContext::TPtr) override {
        if (Faults.Received.fetch_add(1) == 0) {
            throw 42;
        }
    }

    void BeforeUnregister(TActorContext::TPtr) override {
        Faults.Unregistered.fetch_add(1);
        throw 43;
    }

    THandlerFaults& Faults;
};

// A handler that throws what is not a std::exception is logged, and its actor goes on;
// the system is destroyed cleanly after that
void test_non_std_handler_exception(TEngineFactory makeEngine) {
    THandlerFaults faults;
    {
        auto engine = makeEngine();
        auto& sys = engine->Runtime();
        const auto id = sys.Register(std::make_unique<TNonStdThrower>(faults));
        for (int i = 0; i < 3; ++i) {
            sys.Send<TPingMessage>(TActorId{}, id);
        }
        sys.Send<TPoison>(TActorId{}, id);
        engine->Serve();
        ASSERT_TRUE(engine->RunUntilIdle());
    }
    ASSERT_EQ(faults.Received.load(), 3);
    ASSERT_EQ(faults.Unregistered.load(), 1);
}

struct TSeqMessage {
    static constexpr TMessageId MessageId = 435;
    uint32_t Sender = 0;
    uint32_t Seq = 0;
};

struct TTick {
    static constexpr TMessageId MessageId = 436;
};

// Sends `Total` numbered messages to `Target`, a burst per tick, so that the bursts of several senders interleave
class TBurstSender : public IActor {
public:
    TBurstSender(uint32_t index, uint32_t total, TActorId target)
        : Index(index)
        , Total(total)
        , Target(target)
    { }

    void Receive(TMessageId, TBlob, TActorContext::TPtr ctx) override {
        for (uint32_t i = 0; i < 16 && Next < Total; ++i) {
            ctx->Send<TSeqMessage>(Target, Index, Next++);
        }
        ctx->Send(ctx->Self(), Next < Total ? TTick::MessageId : TPoison::MessageId, TBlob{});
    }

    uint32_t Index;
    uint32_t Total;
    TActorId Target;
    uint32_t Next = 0;
};

struct THotState {
    std::atomic<bool> Busy = false;
    std::atomic<int> Overlaps = 0;
    std::vector<uint32_t> NextSeq;
    int Disorder = 0;
    uint32_t Received = 0;
};

class THotReceiver : public IActor {
public:
    THotReceiver(uint32_t expected, THotState& state)
        : Expected(expected)
        , State(state)
    { }

    void Receive(TMessageId, TBlob blob, TActorContext::TPtr ctx) override {
        if (State.Busy.exchange(true, std::memory_order_acquire)) {
            ++State.Overlaps;
        }
        const auto message = DeserializeNear<TSeqMessage>(blob);
        if (message.Seq != State.NextSeq[message.Sender]) {
            ++State.Disorder;
        }
        State.NextSeq[message.Sender] = message.Seq + 1;
        // A wider window for a second handler of this actor, if one ever ran at the same time
        for (int i = 0; i < 32; ++i) {
            Spin = i;
        }
        State.Busy.store(false, std::memory_order_release);
        if (++State.Received == Expected) {
            ctx->Send<TPoison>(ctx->Self());
        }
    }

    uint32_t Expected;
    THotState& State;
    volatile int Spin = 0;
};

// Senders on different loops flood one actor: one handler at a time, and each sender's messages in order
void test_one_handler_at_a_time_and_sender_fifo(TEngineFactory makeEngine) {
    constexpr uint32_t senders = 8;
    constexpr uint32_t perSender = 4000;
    THotState state;
    state.NextSeq.resize(senders);
    auto engine = makeEngine();
    auto& sys = engine->Runtime();
    const auto receiver = sys.Register(std::make_unique<THotReceiver>(senders * perSender, state));
    for (uint32_t i = 0; i < senders; ++i) {
        const auto sender = sys.Register(std::make_unique<TBurstSender>(i, perSender, receiver));
        sys.Send<TTick>(sender, sender);
    }
    engine->Serve();
    ASSERT_TRUE(engine->RunUntilIdle());
    ASSERT_EQ(state.Received, senders * perSender);
    ASSERT_EQ(state.Overlaps.load(), 0);
    ASSERT_EQ(state.Disorder, 0);
}

struct TFirstLink {
    static constexpr TMessageId MessageId = 437;
    uint32_t Chain = 0;
    uint32_t Seq = 0;
};

struct TRelayLink {
    static constexpr TMessageId MessageId = 438;
    uint32_t Chain = 0;
    uint32_t Seq = 0;
};

struct TSecondLink {
    static constexpr TMessageId MessageId = 439;
    uint32_t Chain = 0;
    uint32_t Seq = 0;
};

// On a tick, sends m1 to the sink and then m2 to its relay, a burst at a time
class TCausalSource : public IActor {
public:
    TCausalSource(uint32_t chain, uint32_t total, TActorId relay, TActorId sink)
        : Chain(chain)
        , Total(total)
        , Relay(relay)
        , Sink(sink)
    { }

    void Receive(TMessageId, TBlob, TActorContext::TPtr ctx) override {
        for (uint32_t i = 0; i < 8 && Next < Total; ++i, ++Next) {
            ctx->Send<TFirstLink>(Sink, Chain, Next);
            ctx->Send<TRelayLink>(Relay, Chain, Next);
        }
        ctx->Send(ctx->Self(), Next < Total ? TTick::MessageId : TPoison::MessageId, TBlob{});
    }

    uint32_t Chain;
    uint32_t Total;
    TActorId Relay;
    TActorId Sink;
    uint32_t Next = 0;
};

// On m2, sends m3 to the sink: the sink must have m1 by then
class TCausalRelay : public IActor {
public:
    TCausalRelay(uint32_t total, TActorId sink)
        : Total(total)
        , Sink(sink)
    { }

    void Receive(TMessageId, TBlob blob, TActorContext::TPtr ctx) override {
        const auto link = DeserializeNear<TRelayLink>(blob);
        ctx->Send<TSecondLink>(Sink, link.Chain, link.Seq);
        if (link.Seq + 1 == Total) {
            ctx->Send<TPoison>(ctx->Self());
        }
    }

    uint32_t Total;
    TActorId Sink;
};

struct TCausalState {
    std::vector<uint32_t> FirstSeen;
    uint32_t Seconds = 0;
    int Violations = 0;
    int Disorder = 0;
};

class TCausalSink : public IActor {
public:
    TCausalSink(uint32_t expected, TCausalState& state)
        : Expected(expected)
        , State(state)
    { }

    void Receive(TMessageId messageId, TBlob blob, TActorContext::TPtr ctx) override {
        if (messageId == TFirstLink::MessageId) {
            const auto link = DeserializeNear<TFirstLink>(blob);
            if (State.FirstSeen[link.Chain] != link.Seq) {
                ++State.Disorder;
            }
            State.FirstSeen[link.Chain] = link.Seq + 1;
            return;
        }
        const auto link = DeserializeNear<TSecondLink>(blob);
        if (State.FirstSeen[link.Chain] <= link.Seq) {
            ++State.Violations;
        }
        if (++State.Seconds == Expected) {
            ctx->Send<TPoison>(ctx->Self());
        }
    }

    uint32_t Expected;
    TCausalState& State;
};

// A sends m1 to C and then m2 to B, and B on m2 sends m3 to C: C gets m1 before m3
void test_causal_order(TEngineFactory makeEngine) {
    constexpr uint32_t chains = 6;
    constexpr uint32_t perChain = 3000;
    TCausalState state;
    state.FirstSeen.resize(chains);
    auto engine = makeEngine();
    auto& sys = engine->Runtime();
    const auto sink = sys.Register(std::make_unique<TCausalSink>(chains * perChain, state));
    for (uint32_t chain = 0; chain < chains; ++chain) {
        const auto relay = sys.Register(std::make_unique<TCausalRelay>(perChain, sink));
        const auto source = sys.Register(std::make_unique<TCausalSource>(chain, perChain, relay, sink));
        sys.Send<TTick>(source, source);
    }
    engine->Serve();
    ASSERT_TRUE(engine->RunUntilIdle());
    ASSERT_EQ(state.Seconds, chains * perChain);
    ASSERT_EQ(state.Disorder, 0);
    ASSERT_EQ(state.Violations, 0);
}

struct TStamp {
    static constexpr TMessageId MessageId = 440;
    TActorId Target;
};

struct TVictimGone {
    static constexpr TMessageId MessageId = 441;
};

struct TNewVictim {
    static constexpr TMessageId MessageId = 442;
    TActorId Victim;
};

struct TChurnState {
    std::atomic<int> Misdelivered = 0;
    std::atomic<int> Stamped = 0;
    int Reused = 0;
};

// Counts the stamps it gets; a stamp for another id means a stale message reached it
class TVictim : public IActor {
public:
    TVictim(TActorId manager, TChurnState& state)
        : Manager(manager)
        , State(state)
    { }

    void Receive(TMessageId, TBlob blob, TActorContext::TPtr ctx) override {
        if (DeserializeNear<TStamp>(blob).Target != ctx->Self()) {
            ++State.Misdelivered;
        } else {
            ++State.Stamped;
        }
    }

    void BeforeUnregister(TActorContext::TPtr ctx) override {
        ctx->Send<TVictimGone>(Manager);
    }

    TActorId Manager;
    TChurnState& State;
};

// Stamps every new victim and, again, the one before it, which is dead by then or dies meanwhile
class THammer : public IActor {
public:
    void Receive(TMessageId messageId, TBlob blob, TActorContext::TPtr ctx) override {
        if (messageId == TPoison::MessageId) {
            return;
        }
        const auto victim = DeserializeNear<TNewVictim>(blob).Victim;
        for (int i = 0; i < 4; ++i) {
            if (Previous) {
                ctx->Send<TStamp>(Previous, Previous);
            }
            ctx->Send<TStamp>(victim, victim);
        }
        Previous = victim;
    }

    TActorId Previous;
};

// Registers a victim when the previous one is gone, so that its slot is free for the next one,
// stamps it, tells the hammers, and poisons it at once
class TChurnManager : public IActor {
public:
    TChurnManager(int rounds, const std::vector<TActorId>& hammers, TChurnState& state)
        : Rounds(rounds)
        , Hammers(hammers)
        , State(state)
    { }

    void Receive(TMessageId, TBlob, TActorContext::TPtr ctx) override {
        if (Round == Rounds) {
            for (auto hammer : Hammers) {
                ctx->Send<TPoison>(hammer);
            }
            ctx->Send<TPoison>(ctx->Self());
            return;
        }
        ++Round;
        const auto victim = ctx->Register(std::make_unique<TVictim>(ctx->Self(), State));
        if (Previous) {
            if (Previous.ActorId() == victim.ActorId()) {
                ++State.Reused;
            }
            // Stale: the cookie of the old actor keeps it from the new one
            ctx->Send<TStamp>(Previous, Previous);
        }
        ctx->Send<TStamp>(victim, victim);
        for (auto hammer : Hammers) {
            ctx->Send<TNewVictim>(hammer, victim);
        }
        ctx->Send<TPoison>(victim);
        Previous = victim;
    }

    int Rounds;
    const std::vector<TActorId>& Hammers;
    TChurnState& State;
    int Round = 0;
    TActorId Previous;
};

// Slots are reused while messages to their previous actors are still being sent
void test_slot_reuse_under_sends(TEngineFactory makeEngine) {
    constexpr int rounds = 2000;
    TChurnState state;
    std::vector<TActorId> hammers(3);
    auto engine = makeEngine();
    auto& sys = engine->Runtime();
    for (auto& hammer : hammers) {
        hammer = sys.Register(std::make_unique<THammer>());
    }
    const auto manager = sys.Register(std::make_unique<TChurnManager>(rounds, hammers, state));
    sys.Send<TTick>(manager, manager);
    engine->Serve();
    ASSERT_TRUE(engine->RunUntilIdle());
    ASSERT_EQ(state.Misdelivered.load(), 0);
    ASSERT_GE(state.Stamped.load(), rounds);
    ASSERT_GT(state.Reused, 0);
}

struct TEmptyMessage {
    bool operator==(const TEmptyMessage&) const = default;
};

void test_serialize_zero_size() {
    TAllocator allocator;

    // Serialize
    auto blob = SerializeNear<TEmptyMessage>(allocator);
    ASSERT_TRUE(blob.Size == 0);
    ASSERT_TRUE(blob.Data.get() == nullptr);

    // Deserialize
    auto deserialized = DeserializeNear<TEmptyMessage>(blob);
    ASSERT_TRUE(deserialized == TEmptyMessage{});

    void* ptr = blob.Data.get();
    auto farBlob = SerializeFar<TEmptyMessage>(std::move(blob));
    ASSERT_TRUE(farBlob.Data.get() == ptr);
    ASSERT_TRUE(farBlob.Size == 0);

    auto deserializedFar = DeserializeFar<TEmptyMessage>(farBlob);
    ASSERT_TRUE(deserializedFar == TEmptyMessage{});
}

struct TPodMessage {
    static constexpr TMessageId MessageId = 42;
    int field1;
    double field2;
    char field3;
    double field4;
    double field5;
};

void test_serialize_pod() {
    TPodMessage msg{1, 2.0, 'c', 4.0, 5.0};
    TAllocator allocator;

    // Serialize
    auto blob = SerializeNear<TPodMessage>(allocator, std::move(msg));
    ASSERT_TRUE(blob.Size == sizeof(TPodMessage));

    // Deserialize
    auto& deserialized = DeserializeNear<TPodMessage>(blob);
    ASSERT_TRUE(deserialized.field1 == 1);
    ASSERT_TRUE(deserialized.field2 == 2.0);
    ASSERT_TRUE(deserialized.field3 == 'c');
    ASSERT_TRUE(deserialized.field4 == 4.0);
    ASSERT_TRUE(deserialized.field5 == 5.0);

    void* ptr = blob.Data.get();
    auto farBlob = SerializeFar<TPodMessage>(std::move(blob));
    ASSERT_TRUE(farBlob.Data.get() == ptr);

    auto& deserializedFar = DeserializeFar<TPodMessage>(farBlob);
    ASSERT_TRUE(deserializedFar.field1 == 1);
    ASSERT_TRUE(deserializedFar.field2 == 2.0);
    ASSERT_TRUE(deserializedFar.field3 == 'c');
    ASSERT_TRUE(deserializedFar.field4 == 4.0);
    ASSERT_TRUE(deserializedFar.field5 == 5.0);
}

struct TWrappedString {
    static constexpr TMessageId MessageId = 43;
    std::string Value;
};

namespace NNet::NActors {

template<>
size_t SerializedSize<std::string>(const std::string& obj) {
    return obj.size();
}

template<>
void SerializeTo<std::string>(const std::string& obj, std::span<char> out) {
    std::memcpy(out.data(), obj.data(), out.size());
}

template<>
void DeserializeFrom<std::string>(std::string& obj, TBlob& blob) {
    obj.assign(static_cast<const char*>(blob.Data.get()), blob.Size);
}

template<>
size_t SerializedSize<TWrappedString>(const TWrappedString& obj) {
    return obj.Value.size();
}

template<>
void SerializeTo<TWrappedString>(const TWrappedString& obj, std::span<char> out) {
    std::memcpy(out.data(), obj.Value.data(), out.size());
}

template<>
void DeserializeFrom<TWrappedString>(TWrappedString& obj, TBlob& blob) {
    obj.Value.assign(static_cast<const char*>(blob.Data.get()), blob.Size);
}

} // namespace NNet::NActors

void test_serialize_non_pod() {
    TAllocator allocator;
    std::string str = "Hello, World!";
    auto size = str.size();
    auto blob = SerializeNear<std::string>(allocator, std::move(str));

    std::string& deserialized = DeserializeNear<std::string>(blob);
    ASSERT_STREQ(deserialized.c_str(), "Hello, World!");

    void* ptr = blob.Data.get();
    auto farBlob = SerializeFar<std::string>(std::move(blob));
    ASSERT_TRUE(farBlob.Data.get() != ptr);
    ASSERT_TRUE(farBlob.Size == size);

    std::string deserializedFar = DeserializeFar<std::string>(farBlob);
    ASSERT_STREQ(deserializedFar.c_str(), "Hello, World!");
}

void test_serialize_messages_factory() {
    TMessagesFactory factory;
    TAllocator alloc;

    factory.RegisterSerializer<TPodMessage>();

    auto blob = SerializeNear<TPodMessage>(alloc, 1, 2.0, 'c', 4.0, 5.0);
    auto blobSize = blob.Size;
    auto farBlob = factory.SerializeFar(TPodMessage::MessageId, std::move(blob));
    ASSERT_TRUE(farBlob.Size == blobSize);

    auto& mes = DeserializeFar<TPodMessage>(farBlob);
    ASSERT_TRUE(mes.field1 == 1);
    ASSERT_TRUE(mes.field2 == 2.0);
    ASSERT_TRUE(mes.field3 == 'c');
    ASSERT_TRUE(mes.field4 == 4.0);
    ASSERT_TRUE(mes.field5 == 5.0);
}

void test_serialize_messages_factory_non_pod() {
    TMessagesFactory factory;
    TAllocator alloc;

    factory.RegisterSerializer<TWrappedString>();

    auto blob = SerializeNear<TWrappedString>(alloc, "Hello, World!");
    auto blobSize = blob.Size;
    auto farBlob = factory.SerializeFar(TWrappedString::MessageId, std::move(blob));

    auto mes = DeserializeFar<TWrappedString>(farBlob);
    ASSERT_STREQ(mes.Value.c_str(), "Hello, World!");
}

void test_serialize_far_inplace_round_trip() {
    TVectorStream stream;
    const TActorId sender(1, 2, 3);
    const TActorId recipient(2, 5, 7);
    SerializeFarInplace<TWrappedString>(stream, sender, recipient, std::string("Hello, World!"));
    SerializeFarInplace<TWrappedString>(stream, sender, recipient, std::string());

    // The payload is exactly SerializedSize bytes after the header.
    ASSERT_EQ(stream.Committed, 2 * sizeof(THeader) + 13);
    THeader header;
    std::memcpy(&header, stream.Data.data(), sizeof(header));
    ASSERT_TRUE(header.Sender == sender);
    ASSERT_TRUE(header.Recipient == recipient);
    ASSERT_EQ(header.MessageId, TWrappedString::MessageId);
    ASSERT_EQ(header.Size, 13);

    TZeroCopyEnvelopeReader reader;
    reader.Push(stream.Data.data(), stream.Committed);
    auto first = reader.Pop();
    ASSERT_TRUE(first.has_value());
    ASSERT_STREQ(DeserializeFar<TWrappedString>(first->Blob).Value.c_str(), "Hello, World!");
    auto second = reader.Pop();
    ASSERT_TRUE(second.has_value());
    ASSERT_EQ(second->Blob.Size, 0);
    ASSERT_TRUE(DeserializeFar<TWrappedString>(second->Blob).Value.empty());
    ASSERT_FALSE(reader.Pop().has_value());
}

// Keeps the received bytes instead of copying them.
struct TBlobView {
    static constexpr TMessageId MessageId = 44;
    TBlob::TRawPtr Bytes;
    uint32_t Size = 0;
};

namespace NNet::NActors {

template<>
void DeserializeFrom<TBlobView>(TBlobView& obj, TBlob& blob) {
    obj.Size = blob.Size;
    obj.Bytes = std::move(blob.Data);
}

} // namespace NNet::NActors

void test_deserialize_far_takes_blob() {
    const std::string text = "kept, not copied";
    TBlob blob{
        .Data = TBlob::TRawPtr(::operator new(text.size()), TBlobDeleter{[](void* ptr) {
            ::operator delete(ptr);
        }}),
        .Size = static_cast<uint32_t>(text.size()),
        .Type = TBlob::PointerType::Far,
    };
    std::memcpy(blob.Data.get(), text.data(), text.size());
    void* bytes = blob.Data.get();

    auto message = DeserializeFar<TBlobView>(blob);
    ASSERT_TRUE(message.Bytes.get() == bytes);
    ASSERT_EQ(message.Size, text.size());
    ASSERT_TRUE(blob.Data.get() == nullptr);
    ASSERT_EQ(blob.Size, 0);
    ASSERT_EQ(0, memcmp(message.Bytes.get(), text.data(), text.size()));
}

// Claims a payload one byte over the 32-bit size field of THeader.
struct TOversizedMessage {
    static constexpr TMessageId MessageId = 46;
    std::string Text;
};

namespace NNet::NActors {

template<>
size_t SerializedSize<TOversizedMessage>(const TOversizedMessage&) {
    return size_t(1) << 32;
}

template<>
void SerializeTo<TOversizedMessage>(const TOversizedMessage&, std::span<char>) {
    FAIL() << "SerializeTo must not run for an oversized payload";
}

} // namespace NNet::NActors

void test_serialize_far_rejects_oversized_payload() {
    TVectorStream stream;
    bool thrown = false;
    try {
        SerializeFarInplace<TOversizedMessage>(stream, TActorId(1, 2, 3), TActorId(2, 5, 7), std::string("x"));
    } catch (const std::length_error&) {
        thrown = true;
    }
    ASSERT_TRUE(thrown);
    // The size is checked before anything is reserved.
    ASSERT_TRUE(stream.Data.empty());
    ASSERT_EQ(stream.Committed, 0);
}

void test_unbounded_vector_queue() {
    NNet::NActors::TUnboundedVectorQueue<int> queue(8);

    for (int i = 0; i < 10; ++i) {
        queue.Push(int(i));
    }

    ASSERT_TRUE(queue.Size() == 10);
    ASSERT_FALSE(queue.Empty());

    ASSERT_TRUE(queue.Front() == 0);

    for (int i = 0; i < 10; ++i) {
        ASSERT_TRUE(queue.Front() == i);
        queue.Pop();
    }

    ASSERT_TRUE(queue.Size() == 0);
    ASSERT_TRUE(queue.Empty());


    for (int j = 5; j < 15; ++j) {
        for (int i = 0; i < j; ++i) {
            queue.Push(int(i));
        }

        ASSERT_TRUE(queue.Size() == j);

        for (int i = 0; i < j; ++i) {
            ASSERT_TRUE(queue.Front() == i);
            queue.Pop();
        }

        ASSERT_TRUE(queue.Size() == 0);
        ASSERT_TRUE(queue.Empty());
    }
}

struct TLocalMessage {
    using LocalMessage = void;
    static constexpr TMessageId MessageId = 300;
    std::unique_ptr<int> Value;
};

static_assert(is_local_message_v<TLocalMessage>);
static_assert(!is_pod_v<TLocalMessage>);

struct TLocalBehavior : public TBehavior<TLocalBehavior, TLocalMessage> {
    int Received = 0;
    int Unknown = 0;

    void Receive(TLocalMessage&& message, TBlob, TActorContext::TPtr) {
        Received = *message.Value;
    }

    void HandleUnknownMessage(TMessageId, TBlob, TActorContext::TPtr) {
        ++Unknown;
    }
};

void test_local_message() {
    TAllocator alloc;
    TMessagesFactory factory;
    factory.RegisterSerializer<TLocalMessage>();

    TLocalBehavior behavior;
    IBehavior& dispatcher = behavior;
    dispatcher.Receive(TLocalMessage::MessageId,
        SerializeNear<TLocalMessage>(alloc, std::make_unique<int>(42)), {});
    ASSERT_EQ(behavior.Received, 42);

    dispatcher.Receive(TLocalMessage::MessageId,
        TBlob{nullptr, 0, TBlob::PointerType::Far}, {});
    ASSERT_EQ(behavior.Unknown, 1);

    bool rejected = false;
    try {
        factory.SerializeFar(TLocalMessage::MessageId,
            SerializeNear<TLocalMessage>(alloc, std::make_unique<int>(7)));
    } catch (const std::runtime_error&) {
        rejected = true;
    }
    ASSERT_TRUE(rejected);

    TActorSystem actorSystem(nullptr);
    actorSystem.Send<TLocalMessage>(TActorId(), TActorId(2, 1, 1), std::make_unique<int>(7));
}

struct TRichBehavior : public TBehavior<TRichBehavior, TWrappedString, TPodMessage> {
    TPodMessage PodReceived;
    TWrappedString StrReceived;

    void Receive(TWrappedString&& message, TBlob blob, TActorContext::TPtr ctx) {
        StrReceived = std::move(message);
    }

    TFuture<void> Receive(TPodMessage&& message, TBlob blob, TActorContext::TPtr ctx) {
        PodReceived = std::move(message);
        co_return;
    }

    void HandleUnknownMessage(TMessageId messageId, TBlob blob, TActorContext::TPtr ctx) {
        std::cerr << "Unknown message received: " << messageId << "\n";
    }
};

void test_behavior() {
    TAllocator alloc;
    TActorSystem actorSystem(nullptr);
    auto behavior = std::unique_ptr<IBehavior>(new TRichBehavior());
    auto strNearBlob = SerializeNear<TWrappedString>(alloc, "Hello, World!");

    TActorContext::TPtr ctx;
    ctx.reset(new (&actorSystem) TMockActorContext(TActorId(), TActorId(), &actorSystem));
    behavior->Receive(TWrappedString::MessageId, std::move(strNearBlob), std::move(ctx));

    auto podNearBlob = SerializeNear<TPodMessage>(alloc, 42, 3.14, 'x', 2.71, 1.618);
    ctx.reset(new (&actorSystem) TMockActorContext(TActorId(), TActorId(), &actorSystem));
    behavior->Receive(TPodMessage::MessageId, std::move(podNearBlob), std::move(ctx));

    auto& richBehavior = static_cast<TRichBehavior&>(*behavior);
    ASSERT_TRUE(richBehavior.StrReceived.Value == "Hello, World!");
    ASSERT_TRUE(richBehavior.PodReceived.field1 == 42);
    ASSERT_TRUE(richBehavior.PodReceived.field2 == 3.14);
    ASSERT_TRUE(richBehavior.PodReceived.field3 == 'x');
    ASSERT_TRUE(richBehavior.PodReceived.field4 == 2.71);
    ASSERT_TRUE(richBehavior.PodReceived.field5 == 1.618);
}

struct TMyActor : public IBehaviorActor,
                  public TBehavior<TMyActor, TWrappedString, TPodMessage> {

    TPodMessage PodReceived;
    TWrappedString StrReceived;

    struct TEmptyBehavior : public TBehavior<TEmptyBehavior> {
        void HandleUnknownMessage(TMessageId messageId, TBlob blob, TActorContext::TPtr ctx) {
            std::cerr << "EmptyBehavior received unknown message: " << messageId << "\n";
        }
    };

    TEmptyBehavior EmptyBehavior;

    TMyActor() {
        Become(this);
    }

    void Receive(TWrappedString&& message, TBlob blob, TActorContext::TPtr ctx) {
        StrReceived = std::move(message);
    }
    TFuture<void> Receive(TPodMessage&& message, TBlob blob, TActorContext::TPtr ctx) {
        PodReceived = std::move(message);
        Become(&EmptyBehavior);
        co_return;
    }
    void HandleUnknownMessage(TMessageId messageId, TBlob blob, TActorContext::TPtr ctx) {}
};

void test_behavior_actor() {
    TAllocator alloc;
    TActorSystem actorSystem(nullptr);

    IActor::TPtr actor = std::make_unique<TMyActor>();

    TActorContext::TPtr ctx;
    ctx.reset(new (&actorSystem) TMockActorContext(TActorId(), TActorId(), &actorSystem));
    auto strNearBlob = SerializeNear<TWrappedString>(alloc, "Hello, World!");
    actor->Receive(TWrappedString::MessageId, std::move(strNearBlob), std::move(ctx));

    auto podNearBlob = SerializeNear<TPodMessage>(alloc, 42, 3.14, 'x', 2.71, 1.618);
    ctx.reset(new (&actorSystem) TMockActorContext(TActorId(), TActorId(), &actorSystem));
    actor->Receive(TPodMessage::MessageId, std::move(podNearBlob), std::move(ctx));

    auto check = [&] () {
        auto& myActor = static_cast<TMyActor&>(*actor);
        ASSERT_TRUE(myActor.StrReceived.Value == "Hello, World!");
        ASSERT_TRUE(myActor.PodReceived.field1 == 42);
        ASSERT_TRUE(myActor.PodReceived.field2 == 3.14);
        ASSERT_TRUE(myActor.PodReceived.field3 == 'x');
        ASSERT_TRUE(myActor.PodReceived.field4 == 2.71);
        ASSERT_TRUE(myActor.PodReceived.field5 == 1.618);
    };

    ASSERT_NO_FATAL_FAILURE(check());

    podNearBlob = SerializeNear<TPodMessage>(alloc, 41, 1.14, 'y', 1.71, 2.618);
    ctx.reset(new (&actorSystem) TMockActorContext(TActorId(), TActorId(), &actorSystem));
    actor->Receive(TPodMessage::MessageId, std::move(podNearBlob), std::move(ctx));

    ASSERT_NO_FATAL_FAILURE(check());
}

void test_context_freed_with_inlined_lifetime() {
    // g++ -O2 sees the whole lifetime of this context: an operator delete that read it after
    // the lifetime ended found the store of its pointer dropped (-flifetime-dse) and crashed.
    TActorSystem actorSystem(nullptr);
    TActorContext::TPtr ctx(new (&actorSystem) TMockActorContext(TActorId(), TActorId(), &actorSystem));
}

void test_envelope_reader() {
    TAllocator alloc;
    TZeroCopyEnvelopeReader reader(64);
    ASSERT_TRUE(reader.Size() == 0);

    for (int i = 0; i < 2; ++i) {
        THeader header {
            .Sender = TActorId(1, 1, 1),
            .Recipient = TActorId(1, 2, 2),
            .MessageId = TMessageId(i),
        };
        auto buffer = reader.Acquire(sizeof(THeader));
        ASSERT_TRUE(buffer.size() == sizeof(THeader));
        std::memcpy(buffer.data(), &header, sizeof(THeader));
        reader.Commit(sizeof(THeader));
    }

    auto envelope = reader.Pop();
    ASSERT_TRUE(envelope.has_value());
    ASSERT_TRUE(envelope->Sender == TActorId(1, 1, 1));
    ASSERT_TRUE(envelope->Recipient == TActorId(1, 2, 2));
    ASSERT_TRUE(envelope->MessageId == 0);
    ASSERT_TRUE(envelope->Blob.Size == 0);

    envelope = reader.Pop();
    ASSERT_TRUE(envelope.has_value());
    ASSERT_TRUE(envelope->Sender == TActorId(1, 1, 1));
    ASSERT_TRUE(envelope->Recipient == TActorId(1, 2, 2));
    ASSERT_TRUE(envelope->MessageId == 1);
    ASSERT_TRUE(envelope->Blob.Size == 0);

    {
        THeader header {
            .Sender = TActorId(1, 1, 1),
            .Recipient = TActorId(1, 2, 2),
            .MessageId = TMessageId(2),
            .Size = 0
        };
        auto buffer = reader.Acquire(sizeof(THeader));
        ASSERT_TRUE(buffer.size() == 16);
        std::memcpy(buffer.data(), &header, 16);
        reader.Commit(buffer.size());

        buffer = reader.Acquire(8);
        ASSERT_TRUE(buffer.size() == 8);
        std::memcpy(buffer.data(), ((char*)&header) + 16, 8);
        reader.Commit(buffer.size());
    }

    envelope = reader.Pop();
    ASSERT_TRUE(envelope.has_value());
    ASSERT_TRUE(envelope->Sender == TActorId(1, 1, 1));
    ASSERT_TRUE(envelope->Recipient == TActorId(1, 2, 2));
    ASSERT_TRUE(envelope->MessageId == 2);
    ASSERT_TRUE(envelope->Blob.Size == 0);

    for (int i = 0; i < 10; ++i) {
        auto nearBlob = SerializeNear<TWrappedString>(alloc, "Message " + std::to_string(i));
        auto farBlob = SerializeFar<TWrappedString>(std::move(nearBlob));
        THeader header {
            .Sender = TActorId(1, 1, 1),
            .Recipient = TActorId(1, 2, 2),
            .MessageId = TMessageId(i),
            .Size = farBlob.Size
        };
        reader.Push(reinterpret_cast<const char*>(&header), sizeof(THeader));
        reader.Push(static_cast<const char*>(farBlob.Data.get()), farBlob.Size);
    }

    for (int i = 0; i < 10; ++i) {
        auto envelope = reader.Pop();
        ASSERT_TRUE(envelope.has_value());
        ASSERT_TRUE(envelope->MessageId == i);
        auto&& str = DeserializeFar<TWrappedString>(envelope->Blob);
        ASSERT_STREQ(str.Value.c_str(), ("Message " + std::to_string(i)).c_str());
    }
}

void test_envelope_reader_v2() {
    TAllocator alloc;
    TZeroCopyEnvelopeReaderV2 reader(64, 32);
    ASSERT_TRUE(reader.Size() == 0);

    for (int i = 0; i < 2; ++i) {
        THeader header {
            .Sender = TActorId(1, 1, 1),
            .Recipient = TActorId(1, 2, 2),
            .MessageId = TMessageId(i),
        };
        auto buffer = reader.Acquire(sizeof(THeader));
        ASSERT_TRUE(buffer.size() == sizeof(THeader));
        std::memcpy(buffer.data(), &header, sizeof(THeader));
        reader.Commit(sizeof(THeader));
    }

    ASSERT_TRUE(reader.Size() == 2*sizeof(THeader));

    ASSERT_TRUE(reader.UsedChunksCount() == 0);
    auto envelope = reader.Pop();
    ASSERT_TRUE(reader.UsedChunksCount() == 0);

    ASSERT_TRUE(envelope.has_value());
    ASSERT_TRUE(envelope->Sender == TActorId(1, 1, 1));
    ASSERT_TRUE(envelope->Recipient == TActorId(1, 2, 2));
    ASSERT_TRUE(envelope->MessageId == 0);
    ASSERT_TRUE(envelope->Blob.Size == 0);

    envelope = reader.Pop();
    ASSERT_TRUE(reader.UsedChunksCount() == 0);

    ASSERT_TRUE(envelope.has_value());
    ASSERT_TRUE(envelope->Sender == TActorId(1, 1, 1));
    ASSERT_TRUE(envelope->Recipient == TActorId(1, 2, 2));
    ASSERT_TRUE(envelope->MessageId == 1);
    ASSERT_TRUE(envelope->Blob.Size == 0);

    {
        THeader header {
            .Sender = TActorId(1, 1, 1),
            .Recipient = TActorId(1, 2, 2),
            .MessageId = TMessageId(2),
            .Size = 0
        };
        auto buffer = reader.Acquire(sizeof(THeader));
        ASSERT_TRUE(buffer.size() == 24);
        std::memcpy(buffer.data(), &header, sizeof(THeader));
        reader.Commit(buffer.size());
    }

    envelope = reader.Pop();
    ASSERT_TRUE(reader.UsedChunksCount() == 0);
    ASSERT_TRUE(envelope.has_value());
    ASSERT_TRUE(envelope->Sender == TActorId(1, 1, 1));
    ASSERT_TRUE(envelope->Recipient == TActorId(1, 2, 2));
    ASSERT_TRUE(envelope->MessageId == 2);
    ASSERT_TRUE(envelope->Blob.Size == 0);

    for (int i = 0; i < 10; ++i) {
        auto nearBlob = SerializeNear<TWrappedString>(alloc, "Message " + std::to_string(i));
        auto farBlob = SerializeFar<TWrappedString>(std::move(nearBlob));
        THeader header {
            .Sender = TActorId(1, 1, 1),
            .Recipient = TActorId(1, 2, 2),
            .MessageId = TMessageId(i),
            .Size = farBlob.Size
        };
        reader.Push(reinterpret_cast<const char*>(&header), sizeof(THeader));
        reader.Push(static_cast<const char*>(farBlob.Data.get()), farBlob.Size);
    }

    for (int i = 0; i < 10; ++i) {
        auto envelope = reader.Pop();
        if (i == 0) {
            ASSERT_EQ(reader.UsedChunksCount(), 1);
        }
        ASSERT_TRUE(envelope.has_value());
        ASSERT_TRUE(envelope->MessageId == i);
        auto&& str = DeserializeFar<TWrappedString>(envelope->Blob);
        ASSERT_STREQ(str.Value.c_str(), ("Message " + std::to_string(i)).c_str());
    }
}

void test_envelope_reader_microbenchmark(TState* state) {
    TAllocator alloc;
    TZeroCopyEnvelopeReader v1;
    TZeroCopyEnvelopeReaderV2 v2(1024 * 1024 * 1024, 2 * sizeof(THeader));
    const int maxIterations = state->maxIterations;

    std::vector<char> testBuffer(state->messageSize);

    auto pushLambda = [&](auto& reader) {
        for (int i = 0; i < maxIterations; ++i) {
            THeader header {
                .Sender = TActorId(1, 1, 1),
                .Recipient = TActorId(1, 2, 2),
                .MessageId = 1000,
                .Size = static_cast<uint32_t>(state->messageSize)
            };
            reader.Push(reinterpret_cast<const char*>(&header), sizeof(THeader));
            reader.Push(reinterpret_cast<const char*>(testBuffer.data()), state->messageSize);
        }
    };

    auto popLambda = [&](auto& reader) {
        for (int i = 0; i < maxIterations; ++i) {
            auto envelope = reader.Pop();
        }
    };

    TPerfWrapper perf1("v1_pop.data", {});

    auto t1 = std::chrono::steady_clock::now();
    pushLambda(v1);
    auto t2 = std::chrono::steady_clock::now();
    if (state->usePerf) {
        perf1.Profile([&]() {
            popLambda(v1);
        });
    } else {
        popLambda(v1);
    }
    auto t3 = std::chrono::steady_clock::now();

    auto elapsedV1 = std::chrono::duration_cast<std::chrono::milliseconds>(t2 - t1).count();
    auto elapsedV1Pop = std::chrono::duration_cast<std::chrono::milliseconds>(t3 - t2).count();
    std::cerr << "V1 Push: " << elapsedV1 << " ms, Pop: " << elapsedV1Pop << " ms\n";

    TPerfWrapper perf2("v2_pop.data", {});

    auto t4 = std::chrono::steady_clock::now();
    pushLambda(v2);
    auto t5 = std::chrono::steady_clock::now();
    if (state->usePerf) {
        perf2.Profile([&]() {
            popLambda(v2);
        });
    } else {
        popLambda(v2);
    }
    auto t6 = std::chrono::steady_clock::now();

    auto elapsedV2 = std::chrono::duration_cast<std::chrono::milliseconds>(t5 - t4).count();
    auto elapsedV2Pop = std::chrono::duration_cast<std::chrono::milliseconds>(t6 - t5).count();
    std::cerr << "V2 Push: " << elapsedV2 << " ms, Pop: " << elapsedV2Pop << " ms\n";
}

void test_envelope_reader_v2_recycled_chunk() {
    constexpr size_t payloadSize = 32;
    // A chunk holds exactly one header and one payload
    TZeroCopyEnvelopeReaderV2 reader(sizeof(THeader) + payloadSize, 16);

    auto feed = [&](int id) {
        THeader header {
            .Sender = TActorId(1, 1, 1),
            .Recipient = TActorId(1, 2, 2),
            .MessageId = TMessageId(id),
            .Size = payloadSize,
        };
        char buf[sizeof(THeader) + payloadSize];
        std::memset(buf, 'x', sizeof(buf));
        std::memcpy(buf, &header, sizeof(THeader));
        reader.Push(buf, sizeof(buf));
    };

    feed(1);
    auto e1 = reader.Pop();
    ASSERT_TRUE(e1.has_value());
    feed(2);
    ASSERT_TRUE(reader.UsedChunksCount() == 1);
    e1.reset();
    ASSERT_TRUE(reader.UsedChunksCount() == 0);
    feed(3);
    auto e2 = reader.Pop();
    ASSERT_TRUE(e2.has_value());
    auto e3 = reader.Pop();
    ASSERT_TRUE(e3.has_value());
    ASSERT_TRUE(e3->MessageId == 3);
    e3.reset();
    e2.reset();
    ASSERT_TRUE(reader.UsedChunksCount() == 0);
}

void test_envelope_reader_v2_copyout_live_blob() {
    constexpr size_t H = sizeof(THeader);
    constexpr size_t P = 32;

    auto makeMessage = [](int id, char fill) {
        THeader header {
            .Sender = TActorId(1, 1, 1),
            .Recipient = TActorId(1, 2, 2),
            .MessageId = TMessageId(id),
            .Size = P,
        };
        std::string msg(H + P, fill);
        std::memcpy(msg.data(), &header, H);
        return msg;
    };

    auto check = [](const TEnvelope& e, char expected) {
        const char* data = static_cast<const char*>(e.Blob.Data.get());
        for (size_t i = 0; i < P; ++i) {
            ASSERT_TRUE(data[i] == expected);
        }
    };

    // The header is split across chunks, CopyOut drains a chunk with a live blob
    {
        TZeroCopyEnvelopeReaderV2 r(H + P + 8, 4);
        auto m1 = makeMessage(1, 'A');
        auto m2 = makeMessage(2, 'B');
        auto m3 = makeMessage(3, 'C');
        r.Push(m1.data(), m1.size());
        r.Push(m2.data(), 8);
        auto e1 = r.Pop();
        ASSERT_TRUE(e1.has_value());
        r.Push(m2.data() + 8, m2.size() - 8);
        auto e2 = r.Pop();
        ASSERT_TRUE(e2.has_value());
        r.Push(m3.data(), m3.size());
        r.Push(m3.data(), m3.size());
        ASSERT_NO_FATAL_FAILURE(check(*e1, 'A'));
        ASSERT_TRUE(r.UsedChunksCount() == 1);
        e1.reset();
        ASSERT_TRUE(r.UsedChunksCount() == 0);
    }

    // The payload is split across chunks, the copying CopyOut drains a chunk with a live blob
    {
        TZeroCopyEnvelopeReaderV2 r(H + P + H + 8, 4);
        auto m1 = makeMessage(1, 'A');
        auto m2 = makeMessage(2, 'B');
        auto m3 = makeMessage(3, 'C');
        r.Push(m1.data(), m1.size());
        r.Push(m2.data(), H + 8);
        auto e1 = r.Pop();
        ASSERT_TRUE(e1.has_value());
        ASSERT_TRUE(!r.Pop().has_value());
        r.Push(m2.data() + H + 8, P - 8);
        auto e2 = r.Pop();
        ASSERT_TRUE(e2.has_value());
        ASSERT_NO_FATAL_FAILURE(check(*e2, 'B'));
        for (int i = 0; i < 3; ++i) {
            r.Push(m3.data(), m3.size());
        }
        ASSERT_NO_FATAL_FAILURE(check(*e1, 'A'));
        ASSERT_TRUE(r.UsedChunksCount() == 1);
        e1.reset();
        ASSERT_TRUE(r.UsedChunksCount() == 0);
    }

    // The header ends exactly at the chunk end, the template CopyOut drains a chunk with a live blob
    {
        TZeroCopyEnvelopeReaderV2 r(H + P + H, 4);
        auto m1 = makeMessage(1, 'A');
        auto m2 = makeMessage(2, 'B');
        auto m3 = makeMessage(3, 'C');
        r.Push(m1.data(), m1.size());
        r.Push(m2.data(), H);
        auto e1 = r.Pop();
        ASSERT_TRUE(e1.has_value());
        r.Push(m2.data() + H, P);
        auto e2 = r.Pop();
        ASSERT_TRUE(e2.has_value());
        ASSERT_NO_FATAL_FAILURE(check(*e2, 'B'));
        r.Push(m3.data(), m3.size());
        r.Push(m3.data(), m3.size());
        ASSERT_NO_FATAL_FAILURE(check(*e1, 'A'));
        ASSERT_TRUE(r.UsedChunksCount() == 1);
        e1.reset();
        ASSERT_TRUE(r.UsedChunksCount() == 0);
    }
}

void test_envelope_reader_v2_blob_outlives_reader() {
    constexpr size_t H = sizeof(THeader);
    constexpr size_t P = 32;

    auto makeMessage = [](int id, char fill) {
        std::vector<char> m(H + P, fill);
        THeader header {
            .Sender = TActorId(1, 1, 1),
            .Recipient = TActorId(1, 2, 2),
            .MessageId = TMessageId(id),
            .Size = P,
        };
        std::memcpy(m.data(), &header, H);
        return m;
    };
    auto check = [](const TEnvelope& e, char fill) {
        ASSERT_TRUE(e.Blob.Size == P);
        const char* d = static_cast<const char*>(e.Blob.Data.get());
        for (size_t i = 0; i < P; ++i) {
            ASSERT_TRUE(d[i] == fill);
        }
    };

    // One chunk per message: blobs live in the used, sealed and current chunks
    std::optional<TEnvelope> e1, e2, e3;
    {
        TZeroCopyEnvelopeReaderV2 r(H + P, 4);
        auto m1 = makeMessage(1, 'A');
        auto m2 = makeMessage(2, 'B');
        auto m3 = makeMessage(3, 'C');
        r.Push(m1.data(), m1.size());
        e1 = r.Pop();
        r.Push(m2.data(), m2.size());
        e2 = r.Pop();
        r.Push(m3.data(), m3.size());
        e3 = r.Pop();
        ASSERT_TRUE(e1 && e2 && e3);
    }
    ASSERT_NO_FATAL_FAILURE(check(*e3, 'C'));
    ASSERT_NO_FATAL_FAILURE(check(*e1, 'A'));
    e1.reset();
    ASSERT_NO_FATAL_FAILURE(check(*e2, 'B'));
    e2.reset();
    e3.reset();
}

void test_envelope_reader_v2_sealed_blob_outlives_reader() {
    constexpr size_t H = sizeof(THeader);
    constexpr size_t P = 32;

    auto makeMessage = [](int id, char fill) {
        std::vector<char> m(H + P, fill);
        THeader header {
            .Sender = TActorId(1, 1, 1),
            .Recipient = TActorId(1, 2, 2),
            .MessageId = TMessageId(id),
            .Size = P,
        };
        std::memcpy(m.data(), &header, H);
        return m;
    };

    // Two messages per chunk: the third one seals the chunk with the unread second message
    std::optional<TEnvelope> e1;
    {
        TZeroCopyEnvelopeReaderV2 r(2 * (H + P), 4);
        auto m1 = makeMessage(1, 'A');
        auto m2 = makeMessage(2, 'B');
        auto m3 = makeMessage(3, 'C');
        r.Push(m1.data(), m1.size());
        r.Push(m2.data(), m2.size());
        e1 = r.Pop();
        ASSERT_TRUE(e1.has_value());
        r.Push(m3.data(), m3.size());
    }
    ASSERT_TRUE(e1->Blob.Size == P);
    const char* d = static_cast<const char*>(e1->Blob.Data.get());
    for (size_t i = 0; i < P; ++i) {
        ASSERT_TRUE(d[i] == 'A');
    }
    e1.reset();
}

// Payload of message `id`: V2PayloadSize(id) bytes equal to char(id)
static size_t V2PayloadSize(uint32_t id) {
    return (id * 37) % 301;
}

static void AppendV2Message(std::vector<char>& stream, uint32_t id) {
    THeader header {
        .Sender = TActorId(1, 1, 1),
        .Recipient = TActorId(1, 2, 2),
        .MessageId = TMessageId(id),
        .Size = static_cast<uint32_t>(V2PayloadSize(id)),
    };
    const char* p = reinterpret_cast<const char*>(&header);
    stream.insert(stream.end(), p, p + sizeof(header));
    stream.insert(stream.end(), header.Size, static_cast<char>(id));
}

static bool V2PayloadIsValid(const TEnvelope& e) {
    if (e.Blob.Size != V2PayloadSize(e.MessageId)) {
        return false;
    }
    const char* d = static_cast<const char*>(e.Blob.Data.get());
    for (size_t i = 0; i < e.Blob.Size; ++i) {
        if (d[i] != static_cast<char>(e.MessageId)) {
            return false;
        }
    }
    return true;
}

// Commits bytes in pieces of random size, like socket reads
static size_t FeedV2(TZeroCopyEnvelopeReaderV2& reader, const std::vector<char>& stream, size_t pos, std::mt19937& rng) {
    size_t piece = std::min<size_t>(1 + rng() % 1500, stream.size() - pos);
    auto buf = reader.Acquire(piece);
    size_t size = std::min(piece, buf.size());
    std::memcpy(buf.data(), stream.data() + pos, size);
    reader.Commit(size);
    return pos + size;
}

void test_envelope_reader_v2_blobs_released_on_other_threads() {
    constexpr int messages = 100000;
    constexpr int workers = 3;
    // Blobs held by each worker, so they outlive chunk rotations
    constexpr size_t held = 64;

    std::vector<char> stream;
    for (int i = 0; i < messages; ++i) {
        AppendV2Message(stream, i);
    }

    std::mutex mutex;
    std::condition_variable cv;
    std::deque<TEnvelope> queue;
    bool done = false;
    std::atomic<int> received = 0;
    std::atomic<int> invalid = 0;

    std::vector<std::thread> threads;
    for (int w = 0; w < workers; ++w) {
        threads.emplace_back([&] {
            std::deque<TEnvelope> blobs;
            while (true) {
                std::unique_lock lock(mutex);
                cv.wait(lock, [&] { return done || !queue.empty(); });
                if (queue.empty()) {
                    break;
                }
                blobs.push_back(std::move(queue.front()));
                queue.pop_front();
                lock.unlock();
                cv.notify_all();
                if (!V2PayloadIsValid(blobs.back())) {
                    ++invalid;
                }
                ++received;
                if (blobs.size() > held) {
                    blobs.pop_front();
                }
            }
        });
    }

    TZeroCopyEnvelopeReaderV2 reader(4096, 64);
    std::mt19937 rng(42);
    size_t pos = 0;
    while (pos < stream.size()) {
        pos = FeedV2(reader, stream, pos, rng);
        while (auto e = reader.Pop()) {
            std::unique_lock lock(mutex);
            cv.wait(lock, [&] { return queue.size() < 1024; });
            queue.push_back(std::move(*e));
            lock.unlock();
            cv.notify_all();
        }
    }
    {
        std::lock_guard lock(mutex);
        done = true;
    }
    cv.notify_all();
    for (auto& t : threads) {
        t.join();
    }
    ASSERT_EQ(received.load(), messages);
    ASSERT_EQ(invalid.load(), 0);
    ASSERT_EQ(reader.UsedChunksCount(), 0);
}

void test_envelope_reader_v2_reader_dies_while_blobs_released() {
    constexpr int rounds = 200;
    constexpr int workers = 3;

    std::vector<char> stream;
    for (int i = 0; i < 400; ++i) {
        AppendV2Message(stream, i);
    }

    std::mt19937 rng(7);
    std::atomic<int> invalid = 0;
    for (int round = 0; round < rounds; ++round) {
        auto reader = std::make_unique<TZeroCopyEnvelopeReaderV2>(2048, 64);
        // Cut the stream inside a message, so a sealed chunk may keep unread bytes
        std::vector<char> prefix(stream.begin(), stream.begin() + stream.size() / 2 + rng() % (stream.size() / 2));
        std::vector<std::vector<TEnvelope>> batches(workers);
        size_t pos = 0;
        int count = 0;
        while (pos < prefix.size()) {
            pos = FeedV2(*reader, prefix, pos, rng);
            while (auto e = reader->Pop()) {
                batches[count++ % workers].push_back(std::move(*e));
            }
        }

        std::atomic<bool> start = false;
        std::atomic<int> released = 0;
        std::vector<std::thread> threads;
        for (auto& batch : batches) {
            threads.emplace_back([&] {
                while (!start.load()) {
                    std::this_thread::yield();
                }
                for (auto& e : batch) {
                    if (!V2PayloadIsValid(e)) {
                        ++invalid;
                    }
                    e = {};
                    released.fetch_add(1, std::memory_order_relaxed);
                }
            });
        }
        start = true;
        // Relaxed on purpose: no happens-before from the workers to the destructor
        while (released.load(std::memory_order_relaxed) < count / 2) {
        }
        reader.reset();
        for (auto& t : threads) {
            t.join();
        }
    }
    ASSERT_EQ(invalid.load(), 0);
}

struct TMyNode : public TIntrusiveListNode<TMyNode> {
    int Value;

    TMyNode(int value) : Value(value) {}
};

void test_intrusive_list() {
    using TList = TIntrusiveList<TMyNode>;
    TList list;

    for (int i = 0; i < 10; ++i) {
        list.PushBack(std::make_unique<TMyNode>(i));
    }

    int i = 0;
    while (list.Front()) {
        auto node = list.Erase(list.Front());
        ASSERT_EQ(node->Value, i);
        i++;
    }
    ASSERT_TRUE(list.Size() == 0);
}

void test_node_reconnects_to_dead_peer() {
    using TPoller = TDefaultPoller;
    TLoop<TPoller> loop;
    auto& poller = loop.Poller();
    TResolver resolver(TAddress{"127.0.0.1", 53}, poller);
    TMessagesFactory factory;
    int port = GetFreePort();

    TNode<TPoller> node(poller, factory, resolver,
        [&poller](const TAddress& addr) { return TPoller::TSocket(poller, addr.Domain()); },
        THostPort("127.0.0.1", port));

    const TActorId sender(1, 2, 3);
    const TActorId recipient(2, 5, 7);
    node.Send(TEnvelope{.Sender = sender, .Recipient = recipient, .MessageId = 42});
    // Nobody listens yet: the connect is refused and the node keeps retrying.
    node.Drain();

    THeader received;
    bool done = false;
    // The listener appears only after the first attempts have failed.
    auto server = [](TPoller& poller, int port, THeader& received, bool& done) -> TFuture<void> {
        co_await poller.Sleep(TClock::now() + std::chrono::milliseconds(300));
        TAddress addr{"127.0.0.1", port};
        TPoller::TSocket listener(poller, addr.Domain());
        listener.Bind(addr);
        listener.Listen();
        auto client = (co_await listener.Accept()).value();
        TByteReader reader(client);
        co_await reader.Read(&received, sizeof(received));
        done = true;
    }(poller, port, received, done);

    auto deadline = TClock::now() + std::chrono::seconds(10);
    while (!done && TClock::now() < deadline) {
        loop.Step();
        node.Drain();
    }

    ASSERT_TRUE(done);
    // The first bytes on the wire are the real message, not a connection probe.
    ASSERT_TRUE(received.Sender == sender);
    ASSERT_TRUE(received.Recipient == recipient);
    ASSERT_EQ(received.MessageId, 42);
    ASSERT_EQ(received.Size, 0);
}

// Bytes queued while the node connects are flushed when the connection completes,
// without another Drain() call.
void test_node_flushes_bytes_queued_while_connecting() {
    using TPoller = TDefaultPoller;
    TLoop<TPoller> loop;
    auto& poller = loop.Poller();
    TResolver resolver(TAddress{"127.0.0.1", 53}, poller);
    TMessagesFactory factory;
    int port = GetFreePort();

    TNode<TPoller> node(poller, factory, resolver,
        [&poller](const TAddress& addr) { return TPoller::TSocket(poller, addr.Domain()); },
        THostPort("127.0.0.1", port));

    const TActorId sender(1, 2, 3);
    const TActorId recipient(2, 5, 7);
    node.Send(TEnvelope{.Sender = sender, .Recipient = recipient, .MessageId = 42});
    // The only Drain(): it starts connecting while nobody listens yet.
    node.Drain();

    THeader received;
    bool done = false;
    auto server = [](TPoller& poller, int port, THeader& received, bool& done) -> TFuture<void> {
        co_await poller.Sleep(TClock::now() + std::chrono::milliseconds(300));
        TAddress addr{"127.0.0.1", port};
        TPoller::TSocket listener(poller, addr.Domain());
        listener.Bind(addr);
        listener.Listen();
        auto client = (co_await listener.Accept()).value();
        TByteReader reader(client);
        co_await reader.Read(&received, sizeof(received));
        done = true;
    }(poller, port, received, done);

    auto deadline = TClock::now() + std::chrono::seconds(10);
    while (!done && TClock::now() < deadline) {
        loop.Step();
    }

    ASSERT_TRUE(done);
    ASSERT_EQ(received.MessageId, 42);
}

void test_node_sets_tcp_nodelay() {
    using TPoller = TDefaultPoller;
    TLoop<TPoller> loop;
    auto& poller = loop.Poller();
    TResolver resolver(TAddress{"127.0.0.1", 53}, poller);
    TMessagesFactory factory;
    const int port = GetFreePort();
    TAddress address{"127.0.0.1", port};
    TPoller::TSocket listener(poller, address.Domain());
    listener.Bind(address);
    listener.Listen();

    int fd = -1;
    TNode<TPoller> node(poller, factory, resolver,
        [&poller, &fd](const TAddress& addr) {
            TPoller::TSocket socket(poller, addr.Domain());
            fd = socket.Fd();
            return socket;
        },
        THostPort("127.0.0.1", port));
    node.Send(TEnvelope{.Sender = TActorId(1, 2, 3), .Recipient = TActorId(2, 5, 7), .MessageId = 42});

    bool done = false;
    auto server = [](TPoller::TSocket& listener, bool& done) -> TFuture<void> {
        auto client = (co_await listener.Accept()).value();
        THeader header;
        TByteReader reader(client);
        co_await reader.Read(&header, sizeof(header));
        done = true;
    }(listener, done);

    const auto deadline = TClock::now() + std::chrono::seconds(10);
    while (!done && TClock::now() < deadline) {
        loop.Step();
        node.Drain();
    }
    ASSERT_TRUE(done);

    int value = 0;
    socklen_t len = sizeof(value);
    ASSERT_EQ(getsockopt(fd, IPPROTO_TCP, TCP_NODELAY, (char*) &value, &len), 0);
    ASSERT_TRUE(value != 0);
}

// Destroying a node whose write is blocked must cancel the write before the send buffer
// is freed (the kernel reads it on io_uring); run under ASan on every poller.
void test_node_destroyed_during_blocked_write() {
    using TPoller = TDefaultPoller;
    TLoop<TPoller> loop;
    auto& poller = loop.Poller();
    TResolver resolver(TAddress{"127.0.0.1", 53}, poller);
    TMessagesFactory factory;
    const int port = GetFreePort();
    TAddress address{"127.0.0.1", port};
    TPoller::TSocket listener(poller, address.Domain());
    listener.Bind(address);
    listener.Listen();

    std::optional<TPoller::TSocket> accepted;
    auto server = [](TPoller::TSocket& listener, std::optional<TPoller::TSocket>& accepted) -> TFuture<void> {
        // The peer accepts and never reads, so the node's write stays blocked.
        accepted.emplace((co_await listener.Accept()).value());
    }(listener, accepted);

    {
        TNode<TPoller> node(poller, factory, resolver,
            [&poller](const TAddress& addr) { return TPoller::TSocket(poller, addr.Domain()); },
            THostPort("127.0.0.1", port));
        node.Acquire(64 << 20);
        node.Commit(64 << 20);
        const auto deadline = TClock::now() + std::chrono::milliseconds(500);
        while (TClock::now() < deadline) {
            node.Drain();
            loop.Step();
        }
        ASSERT_TRUE(accepted.has_value());
    }
    loop.Step();
}

// Its serializer fails after the node reserved room for it.
struct TFailingMessage {
    static constexpr TMessageId MessageId = 45;
    std::string Text;
};

namespace NNet::NActors {

template<>
size_t SerializedSize<TFailingMessage>(const TFailingMessage&) {
    return 64;
}

template<>
void SerializeTo<TFailingMessage>(const TFailingMessage&, std::span<char>) {
    throw std::runtime_error("cannot serialize");
}

} // namespace NNet::NActors

void test_node_drops_failed_serialization() {
    using TPoller = TDefaultPoller;
    TLoop<TPoller> loop;
    auto& poller = loop.Poller();
    TResolver resolver(TAddress{"127.0.0.1", 53}, poller);
    TMessagesFactory factory;
    const int port = GetFreePort();
    TAddress address{"127.0.0.1", port};
    TPoller::TSocket listener(poller, address.Domain());
    listener.Bind(address);
    listener.Listen();

    TNode<TPoller> node(poller, factory, resolver,
        [&poller](const TAddress& addr) { return TPoller::TSocket(poller, addr.Domain()); },
        THostPort("127.0.0.1", port));
    const TActorId sender(1, 2, 3);
    const TActorId recipient(2, 5, 7);
    bool thrown = false;
    try {
        SerializeFarInplace<TFailingMessage>(node, sender, recipient, std::string("x"));
    } catch (const std::runtime_error&) {
        thrown = true;
    }
    node.Send(TEnvelope{.Sender = sender, .Recipient = recipient, .MessageId = 42});

    THeader received;
    bool done = false;
    auto server = [](TPoller::TSocket& listener, THeader& received, bool& done) -> TFuture<void> {
        auto client = (co_await listener.Accept()).value();
        TByteReader reader(client);
        co_await reader.Read(&received, sizeof(received));
        done = true;
    }(listener, received, done);

    const auto deadline = TClock::now() + std::chrono::seconds(10);
    while (!done && TClock::now() < deadline) {
        node.Drain();
        loop.Step();
    }

    ASSERT_TRUE(thrown);
    ASSERT_TRUE(done);
    // The bytes reserved for the failed message never reach the wire.
    ASSERT_EQ(received.MessageId, 42);
    ASSERT_EQ(received.Size, 0);
}

class TRecordingActor : public IActor {
public:
    explicit TRecordingActor(std::vector<TMessageId>& received)
        : Received(received)
    { }

    void Receive(TMessageId messageId, TBlob, TActorContext::TPtr) override {
        Received.push_back(messageId);
    }

    std::vector<TMessageId>& Received;
};

// A read that stops at the per-turn byte budget may leave complete envelopes
// buffered; they must be delivered without waiting for more bytes.
void test_inbound_envelope_after_yield() {
    using TPoller = TDefaultPoller;
    TLoop<TPoller> loop;
    auto& poller = loop.Poller();
    // The inbound connection reports the peer's close here when it ends.
    bool inboundClosed = false;
    TActorSystem sys(&poller, 1, [&](const std::string& message) {
        inboundClosed = inboundClosed || message.find("InboundConnection") != std::string::npos;
    });
    std::vector<TMessageId> received;
    const auto recipient = sys.Register(std::make_unique<TRecordingActor>(received));

    TAddress address{"127.0.0.1", GetFreePort()};
    TPoller::TSocket listener(poller, address.Domain());
    listener.Bind(address);
    listener.Listen();
    sys.Serve(std::move(listener));

    std::vector<char> bytes;
    auto append = [&](TMessageId messageId, uint32_t size) {
        const THeader header{.Sender = TActorId(2, 1, 1), .Recipient = recipient, .MessageId = messageId, .Size = size};
        const auto* p = reinterpret_cast<const char*>(&header);
        bytes.insert(bytes.end(), p, p + sizeof(header));
        bytes.insert(bytes.end(), size, 'x');
    };
    // Above the 2 MiB budget of one turn.
    append(100, 3 * 1024 * 1024);
    append(200, 16);
    const size_t small = sizeof(THeader) + 16;

    TPoller::TSocket client(poller, address.Domain());
    bool written = false;
    // The tail of the large envelope arrives in one read with the small one.
    auto writer = [](TPoller& poller, TPoller::TSocket& client, TAddress address, std::vector<char>& bytes, size_t tail, bool& written) -> TFuture<void> {
        co_await client.Connect(address);
        const size_t head = bytes.size() - tail;
        co_await TByteWriter(client).Write(bytes.data(), head);
        co_await poller.Sleep(std::chrono::milliseconds(200));
        co_await TByteWriter(client).Write(bytes.data() + head, tail);
        written = true;
    }(poller, client, address, bytes, small + 64, written);

    const auto deadline = TClock::now() + std::chrono::seconds(5);
    while (received.size() < 2 && TClock::now() < deadline) {
        loop.Step();
    }
    // Let the inbound coroutine see EOF and free itself before the system goes away.
    client.Close();
    const auto closeDeadline = TClock::now() + std::chrono::seconds(5);
    while (!inboundClosed && TClock::now() < closeDeadline) {
        loop.Step();
    }

    ASSERT_TRUE(written);
    ASSERT_TRUE(inboundClosed);
    ASSERT_EQ(received.size(), 2);
    ASSERT_EQ(received[0], 100);
    ASSERT_EQ(received[1], 200);
}

class TStringCollector : public IBehaviorActor, public TBehavior<TStringCollector, TWrappedString> {
public:
    explicit TStringCollector(std::vector<std::string>& received)
        : Received(received)
    {
        Become(this);
    }

    void Receive(TWrappedString&& message, TBlob, TActorContext::TPtr) {
        Received.push_back(std::move(message.Value));
    }

    void HandleUnknownMessage(TMessageId, TBlob, TActorContext::TPtr) { }

    std::vector<std::string>& Received;
};

// A far message larger than the per-turn read budget is written in place by
// SerializeFarInplace and read back by TBehavior through DeserializeFrom.
void test_far_message_across_yield() {
    using TPoller = TDefaultPoller;
    TLoop<TPoller> loop;
    auto& poller = loop.Poller();
    bool inboundClosed = false;
    TActorSystem sys(&poller, 1, [&](const std::string& message) {
        inboundClosed = inboundClosed || message.find("InboundConnection") != std::string::npos;
    });
    std::vector<std::string> received;
    const auto recipient = sys.Register(std::make_unique<TStringCollector>(received));

    TAddress address{"127.0.0.1", GetFreePort()};
    TPoller::TSocket listener(poller, address.Domain());
    listener.Bind(address);
    listener.Listen();
    sys.Serve(std::move(listener));

    // Above the 2 MiB budget of one turn.
    std::string large(5 * 1024 * 1024, '\0');
    for (size_t i = 0; i < large.size(); ++i) {
        large[i] = static_cast<char>('a' + i % 23);
    }
    TVectorStream stream;
    SerializeFarInplace<TWrappedString>(stream, TActorId(2, 1, 1), recipient, large);
    SerializeFarInplace<TWrappedString>(stream, TActorId(2, 1, 1), recipient, std::string("tail"));

    TPoller::TSocket client(poller, address.Domain());
    bool written = false;
    auto writer = [](TPoller::TSocket& client, TAddress address, TVectorStream& stream, bool& written) -> TFuture<void> {
        co_await client.Connect(address);
        co_await TByteWriter(client).Write(stream.Data.data(), stream.Committed);
        written = true;
    }(client, address, stream, written);

    const auto deadline = TClock::now() + std::chrono::seconds(10);
    while (received.size() < 2 && TClock::now() < deadline) {
        loop.Step();
    }
    client.Close();
    const auto closeDeadline = TClock::now() + std::chrono::seconds(5);
    while (!inboundClosed && TClock::now() < closeDeadline) {
        loop.Step();
    }

    ASSERT_TRUE(written);
    ASSERT_TRUE(inboundClosed);
    ASSERT_EQ(received.size(), 2);
    ASSERT_TRUE(received[0] == large);
    ASSERT_STREQ(received[1].c_str(), "tail");
}

// A node that only records what is sent to it
class TRecordingNode final : public INode {
public:
    void Send(TEnvelope&& envelope) override {
        Sent.push_back(envelope.Recipient);
    }

    void StartConnect() override { }

    void Drain() override { }

    THostPort GetHostPort() const override {
        return THostPort("127.0.0.1", 0);
    }

    std::span<char> Acquire(size_t size) override {
        Frame.resize(size);
        return {Frame.data(), size};
    }

    void Commit(size_t size) override {
        Committed += size;
    }

    std::vector<TActorId> Sent;
    std::string Frame;
    size_t Committed = 0;
};

// The remote branch of Send and RemoteStream indexed Nodes with the node id of the recipient before it
// looked for the node, so an id that AddNode never reached was read past the end of the vector.
void test_send_to_node_that_was_never_added() {
    TLoop<TDefaultPoller> loop;
    TActorSystem sys(&loop.Poller(), 1);
    // No AddNode: Nodes is empty
    sys.Send(TActorId(1, 1, 1), TActorId(5, 1, 1), TWrappedString::MessageId, TBlob{});
}

void test_send_to_node_past_the_added_ones() {
    TLoop<TDefaultPoller> loop;
    TActorSystem sys(&loop.Poller(), 1);
    auto node = std::make_unique<TRecordingNode>();
    auto& recorded = *node;
    sys.AddNode(2, std::move(node));

    // Past the end of Nodes, which has the size of the largest id added plus one
    sys.Send(TActorId(1, 1, 1), TActorId(5, 1, 1), TWrappedString::MessageId, TBlob{});
    // Inside Nodes, but never added
    sys.Send(TActorId(1, 1, 1), TActorId(0, 1, 1), TWrappedString::MessageId, TBlob{});
    ASSERT_TRUE(recorded.Sent.empty());

    sys.Send(TActorId(1, 1, 1), TActorId(2, 1, 1), TWrappedString::MessageId, TBlob{});
    ASSERT_EQ(recorded.Sent.size(), 1);
    ASSERT_EQ(recorded.Sent[0].NodeId(), 2);
}

void test_typed_send_to_node_that_was_never_added() {
    TLoop<TDefaultPoller> loop;
    std::vector<std::string> logged;
    TActorSystem sys(&loop.Poller(), 1, [&](const std::string& message) {
        logged.push_back(message);
    });
    // No AddNode: Nodes is empty
    sys.Send<TWrappedString>(TActorId(1, 1, 1), TActorId(5, 1, 1), std::string("lost"));
    ASSERT_EQ(logged.size(), 1);
    ASSERT_TRUE(logged[0].find("Cannot send message to actor on different node") != std::string::npos);
}

void test_typed_send_to_node_past_the_added_ones() {
    TLoop<TDefaultPoller> loop;
    std::vector<std::string> logged;
    TActorSystem sys(&loop.Poller(), 1, [&](const std::string& message) {
        logged.push_back(message);
    });
    auto node = std::make_unique<TRecordingNode>();
    auto& recorded = *node;
    sys.AddNode(2, std::move(node));

    // Past the end of Nodes, which has the size of the largest id added plus one
    sys.Send<TWrappedString>(TActorId(1, 1, 1), TActorId(5, 1, 1), std::string("lost"));
    // Inside Nodes, but never added
    sys.Send<TWrappedString>(TActorId(1, 1, 1), TActorId(0, 1, 1), std::string("lost"));
    ASSERT_EQ(logged.size(), 2);
    ASSERT_EQ(recorded.Committed, 0);

    sys.Send<TWrappedString>(TActorId(1, 1, 1), TActorId(2, 1, 1), std::string("kept"));
    ASSERT_EQ(logged.size(), 2);
    ASSERT_TRUE(recorded.Committed > 0);
}

// Payloads that ask for 16-byte alignment on the wire
struct TAlignedPod {
    static constexpr TMessageId MessageId = 47;
    static constexpr size_t PayloadAlignment = 16;
    uint64_t Values[3];
};

struct TAlignedBytes {
    static constexpr TMessageId MessageId = 48;
    static constexpr size_t PayloadAlignment = 16;
    std::string Value;
};

struct TPlainPod {
    static constexpr TMessageId MessageId = 49;
    uint64_t Values[2];
};

namespace NNet::NActors {

template<>
size_t SerializedSize<TAlignedBytes>(const TAlignedBytes& obj) {
    return obj.Value.size();
}

template<>
void SerializeTo<TAlignedBytes>(const TAlignedBytes& obj, std::span<char> out) {
    std::memcpy(out.data(), obj.Value.data(), out.size());
}

} // namespace NNet::NActors

struct TExpectedFrame {
    TMessageId MessageId;
    std::string Payload;
    bool Aligned;
};

// Rounds of: a string of 0..40 bytes, an aligned POD, aligned bytes of 1..60 bytes
template<typename TStream>
static void WriteAlignedFrames(TStream& stream, int rounds, std::mt19937& rng, std::vector<TExpectedFrame>& frames) {
    const TActorId sender(1, 1, 1);
    const TActorId recipient(1, 2, 2);
    for (int r = 0; r < rounds; ++r) {
        std::string text(rng() % 41, static_cast<char>('a' + r % 26));
        SerializeFarInplace<TWrappedString>(stream, sender, recipient, text);
        frames.push_back({TWrappedString::MessageId, text, false});
        const TAlignedPod pod{{uint64_t(r), uint64_t(r) * 3, uint64_t(r) * 7}};
        SerializeFarInplace<TAlignedPod>(stream, sender, recipient, pod);
        frames.push_back({TAlignedPod::MessageId, std::string(reinterpret_cast<const char*>(&pod), sizeof(pod)), true});
        std::string bytes(1 + rng() % 60, static_cast<char>('A' + r % 26));
        SerializeFarInplace<TAlignedBytes>(stream, sender, recipient, TAlignedBytes{bytes});
        frames.push_back({TAlignedBytes::MessageId, bytes, true});
    }
}

static void CheckAlignedFrames(const std::vector<TEnvelope>& envelopes, const std::vector<TExpectedFrame>& frames) {
    ASSERT_EQ(envelopes.size(), frames.size());
    for (size_t i = 0; i < frames.size(); ++i) {
        const auto& e = envelopes[i];
        ASSERT_EQ(e.MessageId, frames[i].MessageId);
        ASSERT_EQ(e.Blob.Size, frames[i].Payload.size());
        if (e.Blob.Size > 0) {
            ASSERT_EQ(0, memcmp(e.Blob.Data.get(), frames[i].Payload.data(), e.Blob.Size));
            if (frames[i].Aligned) {
                ASSERT_EQ(reinterpret_cast<uintptr_t>(e.Blob.Data.get()) % 16, 0);
            }
        }
    }
}

// Commits the stream in pieces of 1..maxPiece bytes and pops all envelopes
template<typename TReader>
static std::vector<TEnvelope> ReadInPieces(TReader& reader, const char* data, size_t size, size_t maxPiece, std::mt19937& rng) {
    std::vector<TEnvelope> envelopes;
    size_t pos = 0;
    while (pos < size) {
        const size_t piece = std::min<size_t>(1 + rng() % maxPiece, size - pos);
        auto buf = reader.Acquire(piece);
        const size_t n = std::min(piece, buf.size());
        std::memcpy(buf.data(), data + pos, n);
        reader.Commit(n);
        pos += n;
        while (auto e = reader.Pop()) {
            envelopes.push_back(std::move(*e));
        }
    }
    return envelopes;
}

void test_payload_alignment_v2() {
    std::mt19937 rng(11);
    for (size_t chunkSize : {64, 100, 129, 256, 1000, 4096}) {
        // A leading string of 0..15 bytes shifts every later frame
        for (int shift = 0; shift < 16; ++shift) {
            TVectorStream stream;
            std::vector<TExpectedFrame> frames;
            std::string lead(shift, 'z');
            SerializeFarInplace<TWrappedString>(stream, TActorId(1, 1, 1), TActorId(1, 2, 2), lead);
            frames.push_back({TWrappedString::MessageId, lead, false});
            ASSERT_NO_FATAL_FAILURE(WriteAlignedFrames(stream, 50, rng, frames));

            TZeroCopyEnvelopeReaderV2 reader(chunkSize, 8);
            auto envelopes = ReadInPieces(reader, stream.Data.data(), stream.Committed, chunkSize, rng);
            ASSERT_NO_FATAL_FAILURE(CheckAlignedFrames(envelopes, frames));
        }
    }
}

void test_payload_alignment_v1_and_plain_reader() {
    std::mt19937 rng(12);
    TVectorStream stream;
    std::vector<TExpectedFrame> frames;
    ASSERT_NO_FATAL_FAILURE(WriteAlignedFrames(stream, 200, rng, frames));

    TZeroCopyEnvelopeReader v1(64);
    ASSERT_NO_FATAL_FAILURE(CheckAlignedFrames(ReadInPieces(v1, stream.Data.data(), stream.Committed, 300, rng), frames));

    TEnvelopeReader plain;
    plain.Push(stream.Data.data(), stream.Committed);
    std::vector<TEnvelope> envelopes;
    while (auto e = plain.Pop()) {
        envelopes.push_back(std::move(*e));
    }
    ASSERT_NO_FATAL_FAILURE(CheckAlignedFrames(envelopes, frames));
}

void test_payload_alignment_wire_format() {
    const TActorId sender(1, 2, 3);
    const TActorId recipient(2, 5, 7);
    TVectorStream stream;
    // The stream offset is not a multiple of 16
    stream.Acquire(3);
    stream.Commit(3);

    // A type without PayloadAlignment: the header and the payload, as before
    SerializeFarInplace<TWrappedString>(stream, sender, recipient, std::string("abc"));
    const THeader plain{sender, recipient, TWrappedString::MessageId, 3};
    ASSERT_EQ(stream.Committed, 3 + sizeof(THeader) + 3);
    ASSERT_EQ(0, memcmp(stream.Data.data() + 3, &plain, sizeof(plain)));
    ASSERT_EQ(0, memcmp(stream.Data.data() + 3 + sizeof(THeader), "abc", 3));

    const TPlainPod pod{{1, 2}};
    const size_t podStart = stream.Committed;
    SerializeFarInplace<TPlainPod>(stream, sender, recipient, pod);
    const THeader podHeader{sender, recipient, TPlainPod::MessageId, sizeof(TPlainPod)};
    ASSERT_EQ(stream.Committed, podStart + sizeof(THeader) + sizeof(TPlainPod));
    ASSERT_EQ(0, memcmp(stream.Data.data() + podStart, &podHeader, sizeof(podHeader)));
    ASSERT_EQ(0, memcmp(stream.Data.data() + podStart + sizeof(THeader), &pod, sizeof(pod)));

    // An aligned type: zero padding up to the next multiple of 16, its length in the top bits of the id
    const size_t start = stream.Committed;
    SerializeFarInplace<TAlignedBytes>(stream, sender, recipient, TAlignedBytes{"xyz"});
    const uint32_t padding = (16 - (start + sizeof(THeader)) % 16) % 16;
    ASSERT_TRUE(padding > 0);
    const THeader aligned{sender, recipient, TAlignedBytes::MessageId | (padding << 28), 3};
    ASSERT_EQ(stream.Committed, start + sizeof(THeader) + padding + 3);
    ASSERT_EQ(0, memcmp(stream.Data.data() + start, &aligned, sizeof(aligned)));
    for (uint32_t i = 0; i < padding; ++i) {
        ASSERT_EQ(stream.Data[start + sizeof(THeader) + i], 0);
    }
    ASSERT_EQ((start + sizeof(THeader) + padding) % 16, 0);
    ASSERT_EQ(0, memcmp(stream.Data.data() + start + sizeof(THeader) + padding, "xyz", 3));
}

// A new stream starts with a filler and then frames padded for the old stream offset:
// every reader drops the filler, and V2 still gets the aligned payloads aligned
void test_filler_frame() {
    std::mt19937 rng(15);
    for (uint64_t old = 0; old < 32; ++old) {
        char filler[MaxFillerSize];
        const size_t fillerSize = WriteFiller(filler, old);
        if (old % 16 == 0) {
            ASSERT_EQ(fillerSize, 0);
        } else {
            ASSERT_EQ(fillerSize % 16, old % 16);
            THeader header;
            std::memcpy(&header, filler, sizeof(header));
            ASSERT_EQ(HeaderMessageId(header), FillerMessageId);
            ASSERT_TRUE(HeaderPadding(header) > 0);
            ASSERT_EQ(sizeof(header) + HeaderPadding(header) + header.Size, fillerSize);
        }

        TVectorStream queued;
        queued.Acquire(old);
        queued.Commit(old);
        std::vector<TExpectedFrame> frames;
        ASSERT_NO_FATAL_FAILURE(WriteAlignedFrames(queued, 20, rng, frames));
        std::string wire(filler, fillerSize);
        wire.append(queued.Data.data() + old, queued.Committed - old);

        for (size_t chunkSize : {64, 100, 256}) {
            TZeroCopyEnvelopeReaderV2 v2(chunkSize, 8);
            ASSERT_NO_FATAL_FAILURE(CheckAlignedFrames(ReadInPieces(v2, wire.data(), wire.size(), chunkSize, rng), frames));
        }
        TZeroCopyEnvelopeReader v1(64);
        ASSERT_NO_FATAL_FAILURE(CheckAlignedFrames(ReadInPieces(v1, wire.data(), wire.size(), 300, rng), frames));
        TEnvelopeReader plain;
        plain.Push(wire.data(), wire.size());
        std::vector<TEnvelope> envelopes;
        while (auto e = plain.Pop()) {
            envelopes.push_back(std::move(*e));
        }
        ASSERT_NO_FATAL_FAILURE(CheckAlignedFrames(envelopes, frames));
    }
}

// A filler after a lead frame of 0..40 bytes: its header, padding or payload crosses the
// boundary of 64-byte V2 chunks, and V2 still drops all of it
void test_filler_frame_across_v2_chunks() {
    std::mt19937 rng(16);
    for (size_t lead = 0; lead <= 40; ++lead) {
        for (uint64_t shift = 1; shift < 16; ++shift) {
            TVectorStream stream;
            std::vector<TExpectedFrame> frames;
            const std::string text(lead, 'l');
            SerializeFarInplace<TWrappedString>(stream, TActorId(1, 1, 1), TActorId(1, 2, 2), text);
            frames.push_back({TWrappedString::MessageId, text, false});
            char filler[MaxFillerSize];
            const size_t fillerSize = WriteFiller(filler, shift);
            std::memcpy(stream.Acquire(fillerSize).data(), filler, fillerSize);
            stream.Commit(fillerSize);
            ASSERT_NO_FATAL_FAILURE(WriteAlignedFrames(stream, 2, rng, frames));

            // Fills each chunk up to its end, so chunk boundaries are at multiples of 64
            TZeroCopyEnvelopeReaderV2 reader(64, 1);
            reader.Push(stream.Data.data(), stream.Committed);
            std::vector<TEnvelope> envelopes;
            while (auto e = reader.Pop()) {
                envelopes.push_back(std::move(*e));
            }
            ASSERT_NO_FATAL_FAILURE(CheckAlignedFrames(envelopes, frames));
        }
    }
}

// TNode pads relative to its own stream offset, across several drains and both send paths
void test_node_aligns_payloads() {
    using TPoller = TDefaultPoller;
    TLoop<TPoller> loop;
    auto& poller = loop.Poller();
    TResolver resolver(TAddress{"127.0.0.1", 53}, poller);
    TMessagesFactory factory;
    factory.RegisterSerializer<TAlignedBytes>();
    TAllocator alloc;
    const int port = GetFreePort();
    TAddress address{"127.0.0.1", port};
    TPoller::TSocket listener(poller, address.Domain());
    listener.Bind(address);
    listener.Listen();

    TNode<TPoller> node(poller, factory, resolver,
        [&poller](const TAddress& addr) { return TPoller::TSocket(poller, addr.Domain()); },
        THostPort("127.0.0.1", port));
    INode& stream = node;

    std::mt19937 rng(13);
    std::vector<TExpectedFrame> frames;
    for (int batch = 0; batch < 3; ++batch) {
        ASSERT_NO_FATAL_FAILURE(WriteAlignedFrames(stream, 10, rng, frames));
        std::string bytes(1 + rng() % 60, 'e');
        node.Send(TEnvelope{
            .Sender = TActorId(1, 1, 1),
            .Recipient = TActorId(1, 2, 2),
            .MessageId = TAlignedBytes::MessageId,
            .Blob = SerializeNear<TAlignedBytes>(alloc, bytes),
        });
        frames.push_back({TAlignedBytes::MessageId, bytes, true});
        node.Drain();
        const auto until = TClock::now() + std::chrono::milliseconds(100);
        while (TClock::now() < until) {
            loop.Step();
        }
    }

    // Reads like InboundConnection, in small pieces
    TZeroCopyEnvelopeReaderV2 reader(256, 8);
    std::vector<TEnvelope> envelopes;
    auto server = [](TPoller::TSocket& listener, TZeroCopyEnvelopeReaderV2& reader, std::vector<TEnvelope>& envelopes, size_t count) -> TFuture<void> {
        auto client = (co_await listener.Accept()).value();
        while (envelopes.size() < count) {
            auto buf = reader.Acquire(64);
            auto size = co_await client.ReadSome(buf.data(), buf.size());
            if (size < 0) {
                continue;
            }
            if (size == 0) {
                break;
            }
            reader.Commit(size);
            while (auto e = reader.Pop()) {
                envelopes.push_back(std::move(*e));
            }
        }
    }(listener, reader, envelopes, frames.size());

    const auto deadline = TClock::now() + std::chrono::seconds(10);
    while (envelopes.size() < frames.size() && TClock::now() < deadline) {
        loop.Step();
    }
    ASSERT_NO_FATAL_FAILURE(CheckAlignedFrames(envelopes, frames));
}

// The buffer grows without losing the bytes in use, along both paths of its growth
void test_output_buffer_grows_keeping_bytes() {
    TOutputBuffer buf;
    ASSERT_EQ(buf.Capacity(), 0);
    buf.Reserve(0, 0);
    ASSERT_EQ(buf.Capacity(), 0);

    std::mt19937 rng(21);
    std::vector<char> expected;
    for (int i = 0; i < 2000; ++i) {
        const size_t size = 1 + rng() % 700;
        const size_t used = expected.size();
        buf.Reserve(used, used + size);
        ASSERT_TRUE(buf.Capacity() >= used + size);
        for (size_t j = 0; j < size; ++j) {
            const char c = static_cast<char>(rng());
            buf.Data()[used + j] = c;
            expected.push_back(c);
        }
        ASSERT_EQ(0, memcmp(buf.Data(), expected.data(), expected.size()));
    }

    // Room that is there is not reallocated
    const size_t cap = buf.Capacity();
    char* data = buf.Data();
    buf.Reserve(expected.size(), cap);
    ASSERT_EQ(buf.Capacity(), cap);
    ASSERT_TRUE(buf.Data() == data);
    // Growth is geometric
    buf.Reserve(expected.size(), cap + 1);
    ASSERT_TRUE(buf.Capacity() >= 2 * cap);

    // A block that is mostly stale bytes: only the bytes in use are kept
    TOutputBuffer stale;
    stale.Reserve(0, 1 << 20);
    std::memset(stale.Data(), 0x5a, 1 << 20);
    stale.Reserve(10, (1 << 20) + 1);
    ASSERT_TRUE(stale.Capacity() > (1 << 20));
    for (int i = 0; i < 10; ++i) {
        ASSERT_EQ(stale.Data()[i], 0x5a);
    }
    // A request far above the doubling
    stale.Reserve(10, 8 << 20);
    ASSERT_TRUE(stale.Capacity() >= (8 << 20));
    for (int i = 0; i < 10; ++i) {
        ASSERT_EQ(stale.Data()[i], 0x5a);
    }

    // Swap exchanges the blocks
    TOutputBuffer small;
    small.Reserve(0, 100);
    const size_t smallCap = small.Capacity();
    const size_t largeCap = stale.Capacity();
    small.Swap(stale);
    ASSERT_EQ(small.Capacity(), largeCap);
    ASSERT_EQ(stale.Capacity(), smallCap);

    // A moved-from buffer is empty and grows again
    TOutputBuffer moved(std::move(small));
    ASSERT_EQ(moved.Capacity(), largeCap);
    ASSERT_EQ(small.Capacity(), 0);
    ASSERT_TRUE(small.Data() == nullptr);
    small.Reserve(0, 100);
    ASSERT_EQ(small.Capacity(), TOutputBuffer::MinCapacity);
    small.Data()[0] = 1;
    small = std::move(moved);
    ASSERT_EQ(small.Capacity(), largeCap);
    ASSERT_EQ(moved.Capacity(), 0);
    ASSERT_TRUE(moved.Data() == nullptr);
}

// Walks the raw stream frame by frame, from `pos`, up to an incomplete frame. The stream
// offset of an aligned payload must be a multiple of 16, and the padding must be zeros.
static void ParseWire(const std::string& wire, size_t& pos, std::vector<TExpectedFrame>& frames) {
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

// The outbound buffer of TNode grows through many sizes and is reused dirty, with
// bursts of several MiB: the frames arrive whole, aligned, and padded with zeros
void test_node_output_buffer_growth_keeps_frames() {
    using TPoller = TDefaultPoller;
    TLoop<TPoller> loop;
    auto& poller = loop.Poller();
    TResolver resolver(TAddress{"127.0.0.1", 53}, poller);
    TMessagesFactory factory;
    factory.RegisterSerializer<TAlignedPod>();
    factory.RegisterSerializer<TAlignedBytes>();
    TAllocator alloc;
    const int port = GetFreePort();
    TAddress address{"127.0.0.1", port};
    TPoller::TSocket listener(poller, address.Domain());
    listener.Bind(address);
    listener.Listen();

    TNode<TPoller> node(poller, factory, resolver,
        [&poller](const TAddress& addr) { return TPoller::TSocket(poller, addr.Domain()); },
        THostPort("127.0.0.1", port));
    INode& stream = node;

    std::string wire;
    auto server = [](TPoller::TSocket& listener, std::string& wire) -> TFuture<void> {
        auto client = (co_await listener.Accept()).value();
        std::vector<char> buf(1 << 16);
        while (true) {
            auto size = co_await client.ReadSome(buf.data(), buf.size());
            if (size < 0) {
                continue;
            }
            if (size == 0) {
                break;
            }
            wire.append(buf.data(), size);
        }
    }(listener, wire);

    std::mt19937 rng(22);
    std::vector<TExpectedFrame> frames;
    std::vector<TExpectedFrame> received;
    size_t parsed = 0;
    // Sends the queued frames and waits until all of them are in `received`
    auto flush = [&]() {
        node.Drain();
        const auto deadline = TClock::now() + std::chrono::seconds(30);
        while (received.size() < frames.size() && TClock::now() < deadline) {
            loop.Step();
            ASSERT_NO_FATAL_FAILURE(ParseWire(wire, parsed, received));
        }
        ASSERT_EQ(received.size(), frames.size());
    };
    auto sendBytes = [&](size_t size, char fill) {
        std::string bytes(size, fill);
        node.Send(TEnvelope{
            .Sender = TActorId(1, 1, 1),
            .Recipient = TActorId(1, 2, 2),
            .MessageId = TAlignedBytes::MessageId,
            .Blob = SerializeNear<TAlignedBytes>(alloc, bytes),
        });
        frames.push_back({TAlignedBytes::MessageId, bytes, true});
    };
    // A string of 0..40 bytes moves the offset, then aligned bytes get padding of any length
    auto writeShifted = [&]() {
        const TActorId sender(1, 1, 1);
        const TActorId recipient(1, 2, 2);
        std::string text(rng() % 41, 'l');
        SerializeFarInplace<TWrappedString>(stream, sender, recipient, text);
        frames.push_back({TWrappedString::MessageId, text, false});
        std::string bytes(1 + rng() % 60, 'm');
        SerializeFarInplace<TAlignedBytes>(stream, sender, recipient, TAlignedBytes{bytes});
        frames.push_back({TAlignedBytes::MessageId, bytes, true});
    };
    // A frame with a payload of 0xff bytes, written without padding: leaves them in the buffer
    auto sendDirty = [&](size_t size) {
        auto buf = node.Acquire(sizeof(THeader) + size);
        const THeader header{TActorId(1, 1, 1), TActorId(1, 2, 2), TWrappedString::MessageId, static_cast<uint32_t>(size)};
        std::memcpy(buf.data(), &header, sizeof(header));
        std::memset(buf.data() + sizeof(header), 0xff, size);
        node.Commit(sizeof(THeader) + size);
        frames.push_back({TWrappedString::MessageId, std::string(size, '\xff'), false});
    };

    // Phase 1: a burst of about 1 MiB from an empty buffer, a few bytes at a time
    for (int batch = 0; batch < 40; ++batch) {
        ASSERT_NO_FATAL_FAILURE(WriteAlignedFrames(stream, 100, rng, frames));
        sendBytes(1 + rng() % 60, 'q');
    }
    ASSERT_NO_FATAL_FAILURE(flush());

    // Phase 2: fill both buffers of the node with 0xff
    sendDirty(512 << 10);
    ASSERT_NO_FATAL_FAILURE(flush());
    sendDirty(512 << 10);
    ASSERT_NO_FATAL_FAILURE(flush());

    // Phase 3: frames written over the stale bytes; their padding is explicit
    for (int batch = 0; batch < 10; ++batch) {
        ASSERT_NO_FATAL_FAILURE(WriteAlignedFrames(stream, 20, rng, frames));
        sendBytes(1 + rng() % 60, 'w');
        for (int i = 0; i < 20; ++i) {
            writeShifted();
        }
    }
    ASSERT_NO_FATAL_FAILURE(flush());

    // Phase 4: bursts of 10 MiB grow the blocks through the large-block path, and the next
    // bursts reuse them
    const size_t large = (1 << 20) + 5;
    for (int burst = 0; burst < 3; ++burst) {
        for (int i = 0; i < 10; ++i) {
            sendBytes(large, static_cast<char>('a' + i));
            sendBytes(7, 'y');
        }
        ASSERT_NO_FATAL_FAILURE(flush());
    }

    // Phase 5: small bursts over the stale bytes of the large blocks
    for (int batch = 0; batch < 8; ++batch) {
        ASSERT_NO_FATAL_FAILURE(WriteAlignedFrames(stream, 5, rng, frames));
        ASSERT_NO_FATAL_FAILURE(flush());
    }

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
void test_node_rejects_message_id_with_padding_bits() {
    using TPoller = TDefaultPoller;
    TLoop<TPoller> loop;
    auto& poller = loop.Poller();
    TResolver resolver(TAddress{"127.0.0.1", 53}, poller);
    TMessagesFactory factory;
    TNode<TPoller> node(poller, factory, resolver,
        [&poller](const TAddress& addr) { return TPoller::TSocket(poller, addr.Domain()); },
        THostPort("127.0.0.1", GetFreePort()));

    bool thrown = false;
    try {
        node.Send(TEnvelope{.Sender = TActorId(1, 1, 1), .Recipient = TActorId(2, 2, 2), .MessageId = MaxMessageId + 1});
    } catch (const std::invalid_argument&) {
        thrown = true;
    }
    ASSERT_TRUE(thrown);
    ASSERT_EQ(node.Offset(), 0);
    node.Send(TEnvelope{.Sender = TActorId(1, 1, 1), .Recipient = TActorId(2, 2, 2), .MessageId = MaxMessageId});
    ASSERT_EQ(node.Offset(), sizeof(THeader));
}

// Frames queued during a write that fails keep their alignment on the next connection.
void test_node_filler_keeps_queue_aligned_on_reconnect() {
    using TPoller = TDefaultPoller;
    TLoop<TPoller> loop;
    auto& poller = loop.Poller();
    TResolver resolver(TAddress{"127.0.0.1", 53}, poller);
    TMessagesFactory factory;
    factory.RegisterSerializer<TAlignedPod>();
    factory.RegisterSerializer<TAlignedBytes>();
    const int port = GetFreePort();
    TAddress address{"127.0.0.1", port};
    TPoller::TSocket listener(poller, address.Domain());
    listener.Bind(address);
    listener.Listen();

    std::optional<TPoller::TSocket> first;
    auto stall = [](TPoller::TSocket& listener, std::optional<TPoller::TSocket>& first) -> TFuture<void> {
        // Never reads, so the node's write stays blocked
        first.emplace((co_await listener.Accept()).value());
    }(listener, first);

    TNode<TPoller> node(poller, factory, resolver,
        [&poller](const TAddress& addr) {
            TPoller::TSocket s(poller, addr.Domain());
#ifdef _WIN32
            // Otherwise Winsock takes the whole send into its buffer and the write does not stay blocked
            int zero = 0;
            setsockopt(s.Fd(), SOL_SOCKET, SO_SNDBUF, (const char*) &zero, sizeof(zero));
#endif
            return s;
        },
        THostPort("127.0.0.1", port));
    INode& stream = node;

    // A frame too large for the socket buffers; its size is not a multiple of 16
    const uint32_t large = (64 << 20) + 3;
    auto buf = node.Acquire(sizeof(THeader) + large);
    const THeader header{TActorId(1, 1, 1), TActorId(1, 2, 2), TWrappedString::MessageId, large};
    std::memcpy(buf.data(), &header, sizeof(header));
    node.Commit(sizeof(THeader) + large);
    node.Drain();
    const auto blocked = TClock::now() + std::chrono::milliseconds(500);
    while (TClock::now() < blocked) {
        loop.Step();
    }
    ASSERT_TRUE(first.has_value());
    ASSERT_EQ(node.Offset() % 16, (sizeof(THeader) + large) % 16);

    // Queued behind the blocked write, padded for the old stream
    std::mt19937 rng(14);
    std::vector<TExpectedFrame> frames;
    ASSERT_NO_FATAL_FAILURE(WriteAlignedFrames(stream, 20, rng, frames));

    // Reading resumes on the second connection; 10 more rounds come after the reconnect
    const size_t total = frames.size() + 30;
    TZeroCopyEnvelopeReaderV2 reader(256, 8);
    std::vector<TEnvelope> envelopes;
    bool reconnected = false;
    auto server = [](TPoller::TSocket& listener, TZeroCopyEnvelopeReaderV2& reader, std::vector<TEnvelope>& envelopes, size_t count, bool& reconnected) -> TFuture<void> {
        auto client = (co_await listener.Accept()).value();
        reconnected = true;
        while (envelopes.size() < count) {
            auto buf = reader.Acquire(64);
            auto size = co_await client.ReadSome(buf.data(), buf.size());
            if (size < 0) {
                continue;
            }
            if (size == 0) {
                break;
            }
            reader.Commit(size);
            while (auto e = reader.Pop()) {
                envelopes.push_back(std::move(*e));
            }
        }
    }(listener, reader, envelopes, total, reconnected);

    // An abortive close resets the connection on every platform, the blocked write fails
    linger reset{};
    reset.l_onoff = 1;
    reset.l_linger = 0;
    ASSERT_EQ(setsockopt(first->Fd(), SOL_SOCKET, SO_LINGER, (const char*) &reset, sizeof(reset)), 0);
    first->Close();
    const auto deadline = TClock::now() + std::chrono::seconds(10);
    while (!reconnected && TClock::now() < deadline) {
        loop.Step();
    }
    ASSERT_TRUE(reconnected);
    // Padded relative to the new stream
    ASSERT_NO_FATAL_FAILURE(WriteAlignedFrames(stream, 10, rng, frames));
    node.Drain();
    while (envelopes.size() < total && TClock::now() < deadline) {
        loop.Step();
    }
    ASSERT_NO_FATAL_FAILURE(CheckAlignedFrames(envelopes, frames));
}

// A node that has written no aligned frames starts the reconnected stream at 0 without a
// filler, byte for byte as a writer from before PayloadAlignment
void test_node_reconnects_without_filler_when_unaligned() {
    using TPoller = TDefaultPoller;
    TLoop<TPoller> loop;
    auto& poller = loop.Poller();
    TResolver resolver(TAddress{"127.0.0.1", 53}, poller);
    TMessagesFactory factory;
    const int port = GetFreePort();
    TAddress address{"127.0.0.1", port};
    TPoller::TSocket listener(poller, address.Domain());
    listener.Bind(address);
    listener.Listen();

    TNode<TPoller> node(poller, factory, resolver,
        [&poller](const TAddress& addr) { return TPoller::TSocket(poller, addr.Domain()); },
        THostPort("127.0.0.1", port));
    INode& stream = node;

    // A 27-byte frame, then 32-byte ones: the old stream offset stays 11 mod 16
    const TActorId sender(1, 1, 1);
    const TActorId recipient(1, 2, 2);
    TVectorStream head;
    SerializeFarInplace<TWrappedString>(head, sender, recipient, std::string("abc"));
    TVectorStream frame;
    SerializeFarInplace<TWrappedString>(frame, sender, recipient, std::string("12345678"));
    ASSERT_EQ(frame.Committed, 32);

    std::vector<char> first(head.Committed);
    std::vector<char> second(frame.Committed);
    int stage = 0;
    auto server = [](TPoller::TSocket& listener, std::vector<char>& first, std::vector<char>& second, int& stage) -> TFuture<void> {
        auto old = (co_await listener.Accept()).value();
        co_await TByteReader(old).Read(first.data(), first.size());
        // An abortive close, so the next writes of the node fail
        linger reset{};
        reset.l_onoff = 1;
        reset.l_linger = 0;
        setsockopt(old.Fd(), SOL_SOCKET, SO_LINGER, (const char*) &reset, sizeof(reset));
        old.Close();
        stage = 1;
        auto client = (co_await listener.Accept()).value();
        co_await TByteReader(client).Read(second.data(), second.size());
        stage = 2;
    }(listener, first, second, stage);

    SerializeFarInplace<TWrappedString>(stream, sender, recipient, std::string("abc"));
    node.Drain();
    const auto deadline = TClock::now() + std::chrono::seconds(10);
    while (stage < 2 && TClock::now() < deadline) {
        if (stage == 1) {
            SerializeFarInplace<TWrappedString>(stream, sender, recipient, std::string("12345678"));
            node.Drain();
        }
        const auto until = TClock::now() + std::chrono::milliseconds(10);
        while (TClock::now() < until) {
            loop.Step();
        }
    }
    ASSERT_EQ(stage, 2);
    ASSERT_EQ(0, memcmp(first.data(), head.Data.data(), first.size()));
    // A filler would come first on the new connection
    ASSERT_EQ(0, memcmp(second.data(), frame.Data.data(), second.size()));
}

void test_intrusive_list_stale_tag() {
    using TList = TIntrusiveList<TMyNode>;
    TList first(1);
    TList second(2);

    first.PushBack(std::make_unique<TMyNode>(0));
    first.PushBack(std::make_unique<TMyNode>(1));

    auto erased = first.Erase(first.Front());
    ASSERT_TRUE(erased->Tag == 0);
    auto popped = first.PopFront();
    ASSERT_TRUE(popped->Tag == 0);

    TMyNode* erasedPtr = erased.get();
    TMyNode* poppedPtr = popped.get();
    second.PushBack(std::move(erased));
    second.PushBack(std::move(popped));

    ASSERT_TRUE(first.Erase(erasedPtr) == nullptr);
    ASSERT_TRUE(first.Erase(poppedPtr) == nullptr);
    ASSERT_TRUE(second.Size() == 2);
}

#define TEST_SUITE_NAME "test_actors"
#define unit_test_prestate(f, s) RegisterTest(TEST_SUITE_NAME, #f, [s]() { f(s); })
#define engine_test(f) RegisterTest(TEST_SUITE_NAME, #f, [] { f(MakeSingleThreadEngine); })
#define pool_engine_test(f) RegisterTest(TEST_SUITE_NAME, #f "_pool", [] { f(MakePoolEngine); })

int main(int argc, char** argv) {
    TInitializer init;

    TState state;

    testing::InitGoogleTest(&argc, argv);

    for (int i = 1; i < argc; ++i) {
        if (!strcmp(argv[i], "--perf")) {
            state.usePerf = true;
        } else if (!strcmp(argv[i], "--max-iterations")) {
            if (i + 1 < argc) {
                state.maxIterations = std::atoi(argv[++i]);
            } else {
                std::cerr << "Error: --max-iterations requires a value\n";
                return 1;
            }
        } else if (!strcmp(argv[i], "--message-size")) {
            if (i + 1 < argc) {
                state.messageSize = std::atoi(argv[++i]);
            } else {
                std::cerr << "Error: --message-size requires a value\n";
                return 1;
            }
        }
    }

    ADD_TEST(unit_test, test_actor_id_equality);
    ADD_TEST(unit_test, test_actor_id_hash);
#ifndef _WIN32
    ADD_TEST(unit_test, test_actor_system_notifier_factory);
    ADD_TEST(engine_test, test_actor_context_notifier_factory);
#endif
    ADD_TEST(engine_test, test_ping_pong);
    ADD_TEST(engine_test, test_ask_respond);
    ADD_TEST(engine_test, test_async_handler_scatter_gather);
    ADD_TEST(engine_test, test_schedule);
    ADD_TEST(engine_test, test_schedule_cancel);
    ADD_TEST(engine_test, test_system_destroyed_while_handler_sleeps);
    ADD_TEST(engine_test, test_suspended_handler_exception);
    ADD_TEST(engine_test, test_actor_context_register_schedule_cancel);
    ADD_TEST(unit_test, test_actors_on_another_runtime);
    ADD_TEST(engine_test, test_sync_ping_pong);
    ADD_TEST(engine_test, test_ring_of_actors);
    ADD_TEST(engine_test, test_actor_lifecycle);
    ADD_TEST(engine_test, test_non_std_handler_exception);
    ADD_TEST(engine_test, test_one_handler_at_a_time_and_sender_fifo);
    ADD_TEST(engine_test, test_causal_order);
    ADD_TEST(engine_test, test_slot_reuse_under_sends);
#ifndef _WIN32
    // The other engine tests come to the pool with handlers that suspend and with Schedule
    ADD_TEST(pool_engine_test, test_ping_pong);
    ADD_TEST(pool_engine_test, test_ask_respond);
    ADD_TEST(pool_engine_test, test_async_handler_scatter_gather);
    ADD_TEST(pool_engine_test, test_schedule);
    ADD_TEST(pool_engine_test, test_schedule_cancel);
    ADD_TEST(pool_engine_test, test_system_destroyed_while_handler_sleeps);
    ADD_TEST(pool_engine_test, test_suspended_handler_exception);
    ADD_TEST(pool_engine_test, test_actor_context_register_schedule_cancel);
    ADD_TEST(pool_engine_test, test_sync_ping_pong);
    ADD_TEST(pool_engine_test, test_ring_of_actors);
    ADD_TEST(pool_engine_test, test_actor_lifecycle);
    ADD_TEST(pool_engine_test, test_non_std_handler_exception);
    ADD_TEST(pool_engine_test, test_one_handler_at_a_time_and_sender_fifo);
    ADD_TEST(pool_engine_test, test_causal_order);
    ADD_TEST(pool_engine_test, test_slot_reuse_under_sends);
#endif
    ADD_TEST(unit_test, test_serialize_zero_size);
    ADD_TEST(unit_test, test_serialize_pod);
    ADD_TEST(unit_test, test_serialize_non_pod);
    ADD_TEST(unit_test, test_serialize_messages_factory);
    ADD_TEST(unit_test, test_serialize_far_inplace_round_trip);
    ADD_TEST(unit_test, test_deserialize_far_takes_blob);
    ADD_TEST(unit_test, test_serialize_far_rejects_oversized_payload);
    ADD_TEST(unit_test, test_envelope_reader);
    ADD_TEST(unit_test, test_envelope_reader_v2);
    ADD_TEST(unit_test, test_envelope_reader_v2_recycled_chunk);
    ADD_TEST(unit_test, test_envelope_reader_v2_copyout_live_blob);
    ADD_TEST(unit_test, test_envelope_reader_v2_blob_outlives_reader);
    ADD_TEST(unit_test, test_envelope_reader_v2_sealed_blob_outlives_reader);
    ADD_TEST(unit_test, test_envelope_reader_v2_blobs_released_on_other_threads);
    ADD_TEST(unit_test, test_envelope_reader_v2_reader_dies_while_blobs_released);
    ADD_TEST(unit_test_prestate, test_envelope_reader_microbenchmark, &state);
    ADD_TEST(unit_test, test_serialize_messages_factory_non_pod);
    ADD_TEST(unit_test, test_unbounded_vector_queue);
    ADD_TEST(unit_test, test_behavior);
    ADD_TEST(unit_test, test_local_message);
    ADD_TEST(unit_test, test_behavior_actor);
    ADD_TEST(unit_test, test_context_freed_with_inlined_lifetime);
    ADD_TEST(unit_test, test_intrusive_list);
    ADD_TEST(unit_test, test_node_reconnects_to_dead_peer);
    ADD_TEST(unit_test, test_node_drops_failed_serialization);
    ADD_TEST(unit_test, test_node_flushes_bytes_queued_while_connecting);
    ADD_TEST(unit_test, test_node_sets_tcp_nodelay);
    ADD_TEST(unit_test, test_node_destroyed_during_blocked_write);
    ADD_TEST(unit_test, test_inbound_envelope_after_yield);
    ADD_TEST(unit_test, test_far_message_across_yield);
    ADD_TEST(unit_test, test_send_to_node_that_was_never_added);
    ADD_TEST(unit_test, test_send_to_node_past_the_added_ones);
    ADD_TEST(unit_test, test_typed_send_to_node_that_was_never_added);
    ADD_TEST(unit_test, test_typed_send_to_node_past_the_added_ones);
    ADD_TEST(unit_test, test_intrusive_list_stale_tag);
    ADD_TEST(unit_test, test_payload_alignment_v2);
    ADD_TEST(unit_test, test_payload_alignment_v1_and_plain_reader);
    ADD_TEST(unit_test, test_payload_alignment_wire_format);
    ADD_TEST(unit_test, test_filler_frame);
    ADD_TEST(unit_test, test_filler_frame_across_v2_chunks);
    ADD_TEST(unit_test, test_node_aligns_payloads);
    ADD_TEST(unit_test, test_output_buffer_grows_keeping_bytes);
    ADD_TEST(unit_test, test_node_output_buffer_growth_keeps_frames);
    ADD_TEST(unit_test, test_node_rejects_message_id_with_padding_bits);
    ADD_TEST(unit_test, test_node_filler_keeps_queue_aligned_on_reconnect);
    ADD_TEST(unit_test, test_node_reconnects_without_filler_when_unaligned);

    return RUN_ALL_TESTS();
}
