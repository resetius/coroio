#include <array>
#include <atomic>
#include <chrono>
#include <coroutine>
#include <cstdint>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <coroio/all.hpp>
#include <coroio/grow_mailbox.hpp>
#include <coroio/loop_pool.hpp>
#include <coroio/loop_thread.hpp>
#include <coroio/run_queue.hpp>

#include "testlib.h"

using namespace NNet;

namespace {

// Counts the live copies, so a test sees what the mailbox destroys
struct TItem {
    TItem(int producer, int seq, std::atomic<int>& live)
        : Producer(producer)
        , Seq(seq)
        , Live(live)
    {
        Live.fetch_add(1);
    }

    TItem(TItem&& other) noexcept
        : Producer(other.Producer)
        , Seq(other.Seq)
        , Live(other.Live)
    {
        Live.fetch_add(1);
    }

    ~TItem() {
        Live.fetch_sub(1);
    }

    int Producer;
    int Seq;
    std::atomic<int>& Live;
};

// Polls instead of blocking, so a lost wakeup fails the test and does not hang it
template<typename TPredicate>
bool WaitFor(TPredicate predicate) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while (!predicate()) {
        if (std::chrono::steady_clock::now() > deadline) {
            return false;
        }
        std::this_thread::yield();
    }
    return true;
}

uint64_t Tag(int producer, int seq) {
    return (static_cast<uint64_t>(producer) << 32) | static_cast<uint32_t>(seq);
}

// Checks the order of each producer's values on the consumer side
struct TOrderCheck {
    explicit TOrderCheck(int producers)
        : Next(producers, 0)
    { }

    void Take(int producer, int seq) {
        Ordered = Ordered && seq == Next[producer];
        Next[producer] = seq + 1;
        ++Total;
    }

    void Take(uint64_t tag) {
        Take(static_cast<int>(tag >> 32), static_cast<int>(tag & 0xffffffffu));
    }

    std::vector<int> Next;
    int Total = 0;
    bool Ordered = true;
};

using TRing = NDetail::TMpscRing<uint64_t>;

} // namespace

// A full ring refuses a push, a closed ring refuses every push, and the ring is finished
// once the values pushed before the close are popped
void test_mpsc_ring_full_and_closed() {
    TRing ring(4);
    for (uint64_t i = 0; i < 4; ++i) {
        ASSERT_TRUE(ring.TryPush(i) == TRing::EPush::Ok);
    }
    uint64_t value = 4;
    ASSERT_TRUE(ring.TryPush(value) == TRing::EPush::Full);
    ASSERT_EQ(*ring.TryPop(), 0u);
    // The freed cell takes the position one lap ahead
    ASSERT_TRUE(ring.TryPush(value) == TRing::EPush::Ok);
    ring.Close();
    value = 5;
    ASSERT_TRUE(ring.TryPush(value) == TRing::EPush::Closed);
    for (uint64_t i = 1; i < 5; ++i) {
        ASSERT_FALSE(ring.Finished());
        ASSERT_EQ(*ring.TryPop(), i);
    }
    ASSERT_TRUE(ring.Finished());
    ASSERT_FALSE(ring.TryPop().has_value());
}

// A refused push leaves the value with the caller
void test_mpsc_ring_keeps_refused_value() {
    NDetail::TMpscRing<std::unique_ptr<int>> ring(2);
    for (int i = 0; i < 2; ++i) {
        auto value = std::make_unique<int>(i);
        ASSERT_TRUE(ring.TryPush(value) == NDetail::TMpscRing<std::unique_ptr<int>>::EPush::Ok);
        ASSERT_TRUE(value == nullptr);
    }
    auto value = std::make_unique<int>(2);
    ASSERT_TRUE(ring.TryPush(value) == NDetail::TMpscRing<std::unique_ptr<int>>::EPush::Full);
    ring.Close();
    ASSERT_TRUE(ring.TryPush(value) == NDetail::TMpscRing<std::unique_ptr<int>>::EPush::Closed);
    ASSERT_EQ(*value, 2);
}

// Producers retry a full ring of two cells, so every push meets the consumer at the wrap.
// No more spinning threads than the CI machines have cores.
void test_mpsc_ring_wraparound_race() {
    constexpr int producerCount = 2;
    constexpr int perProducer = 20000;
    TRing ring(2);
    std::atomic<bool> stop = false;
    std::vector<std::thread> producers;
    for (int p = 0; p < producerCount; ++p) {
        producers.emplace_back([&, p] {
            for (int i = 0; i < perProducer; ++i) {
                uint64_t value = Tag(p, i);
                while (ring.TryPush(value) != TRing::EPush::Ok) {
                    // A consumer that gave up pops no more
                    if (stop.load()) {
                        return;
                    }
                    std::this_thread::yield();
                }
            }
        });
    }
    TOrderCheck check(producerCount);
    const bool complete = WaitFor([&] {
        while (auto value = ring.TryPop()) {
            check.Take(*value);
        }
        return check.Total == producerCount * perProducer;
    });
    stop.store(true);
    for (auto& producer : producers) {
        producer.join();
    }
    ASSERT_TRUE(complete);
    ASSERT_TRUE(check.Ordered);
    ASSERT_FALSE(ring.TryPop().has_value());
}

// The first producer closes the ring after a number of its pushes that grows with the
// round, while the others push. The consumer gets every value whose push succeeded, in
// order, and sees the ring finished only after the last one.
void test_mpsc_ring_close_race() {
    constexpr int producerCount = 3;
    for (int iteration = 0; iteration < 200; ++iteration) {
        TRing ring(64);
        std::atomic<bool> start = false;
        std::vector<int> pushed(producerCount, 0);
        std::vector<std::thread> producers;
        for (int p = 0; p < producerCount; ++p) {
            producers.emplace_back([&, p] {
                while (!start.load()) {
                    std::this_thread::yield();
                }
                for (int i = 0;; ) {
                    if (p == 0 && i == iteration) {
                        ring.Close();
                    }
                    uint64_t value = Tag(p, i);
                    const auto result = ring.TryPush(value);
                    if (result == TRing::EPush::Closed) {
                        break;
                    }
                    if (result == TRing::EPush::Ok) {
                        pushed[p] = ++i;
                    } else {
                        std::this_thread::yield();
                    }
                }
            });
        }
        TOrderCheck check(producerCount);
        start.store(true);
        const bool finished = WaitFor([&] {
            while (auto value = ring.TryPop()) {
                check.Take(*value);
            }
            return ring.Finished();
        });
        for (auto& producer : producers) {
            producer.join();
        }
        ASSERT_TRUE(finished);
        ASSERT_TRUE(check.Ordered);
        ASSERT_FALSE(ring.TryPop().has_value());
        ASSERT_TRUE(check.Next == pushed);
    }
}

void test_grow_mailbox_single_producer_order() {
    std::atomic<int> live = 0;
    TGrowMailbox<TItem> mailbox(2);
    ASSERT_FALSE(mailbox.Pop().has_value());

    int pushed = 0;
    int popped = 0;
    // Pops fall at the wrap of a ring, at its close and in the next ring
    for (int round = 0; round < 200; ++round) {
        for (int i = 0; i < 1 + round % 7; ++i) {
            mailbox.Push(TItem(0, pushed++, live));
        }
        for (int i = 0; i < 1 + round % 5; ++i) {
            auto item = mailbox.Pop();
            if (!item) {
                ASSERT_EQ(popped, pushed);
                break;
            }
            ASSERT_EQ(item->Seq, popped++);
        }
    }
    while (auto item = mailbox.Pop()) {
        ASSERT_EQ(item->Seq, popped++);
    }
    ASSERT_EQ(popped, pushed);
    ASSERT_EQ(live.load(), 0);
}

// An initial capacity below 2 or not a power of two is rounded up
void test_grow_mailbox_rounds_capacity() {
    const std::pair<size_t, size_t> cases[] = {{0, 2}, {1, 2}, {3, 4}, {5, 8}};
    for (const auto& [requested, rounded] : cases) {
        TGrowMailbox<uint64_t> mailbox(requested);
        ASSERT_EQ(mailbox.Capacity(), rounded);
        for (uint64_t i = 0; i < rounded; ++i) {
            mailbox.Push(uint64_t(i));
        }
        ASSERT_EQ(mailbox.Capacity(), rounded);
        for (uint64_t i = 0; i < rounded; ++i) {
            ASSERT_EQ(*mailbox.Pop(), i);
        }
        ASSERT_FALSE(mailbox.Pop().has_value());
    }
}

// A mailbox that keeps up stays in its first ring; a backlog opens larger ones
void test_grow_mailbox_grows() {
    std::atomic<int> live = 0;
    TGrowMailbox<TItem> mailbox(2);
    int seq = 0;
    for (int i = 0; i < 10000; ++i) {
        mailbox.Push(TItem(0, seq, live));
        mailbox.Push(TItem(0, seq + 1, live));
        ASSERT_EQ(mailbox.Pop()->Seq, seq);
        ASSERT_EQ(mailbox.Pop()->Seq, seq + 1);
        seq += 2;
    }
    ASSERT_EQ(mailbox.Capacity(), 2u);

    // The rings of 2, 4, ..., 4096 hold 8190 values, the ring of 8192 the rest
    constexpr int backlog = 10000;
    for (int i = 0; i < backlog; ++i) {
        mailbox.Push(TItem(0, seq + i, live));
    }
    ASSERT_EQ(live.load(), backlog);
    ASSERT_EQ(mailbox.Capacity(), 8192u);
    for (int i = 0; i < backlog; ++i) {
        ASSERT_EQ(mailbox.Pop()->Seq, seq + i);
    }
    ASSERT_FALSE(mailbox.Pop().has_value());
    seq += backlog;

    // The largest ring stays the open one
    for (int i = 0; i < 20000; ++i) {
        mailbox.Push(TItem(0, seq, live));
        ASSERT_EQ(mailbox.Pop()->Seq, seq++);
    }
    ASSERT_EQ(mailbox.Capacity(), 8192u);
    ASSERT_EQ(live.load(), 0);
}

void test_grow_mailbox_destroys_unpopped() {
    std::atomic<int> live = 0;
    {
        TGrowMailbox<TItem> mailbox(2);
        // Rings of 2, 4 and 8: the consumer drains the first and stops in the second
        for (int i = 0; i < 10; ++i) {
            mailbox.Push(TItem(0, i, live));
        }
        for (int i = 0; i < 3; ++i) {
            ASSERT_EQ(mailbox.Pop()->Seq, i);
        }
        ASSERT_EQ(live.load(), 7);
    }
    ASSERT_EQ(live.load(), 0);
}

// The last ring is closed when it is full: every later push throws and leaves the value
// with the caller, and the consumer still pops what was pushed
void test_grow_mailbox_last_level() {
    // Rings of 2, 4, 8 and 16
    TGrowMailbox<std::unique_ptr<int>, 4> mailbox(2);
    constexpr int capacity = 30;
    for (int i = 0; i < capacity; ++i) {
        mailbox.Push(std::make_unique<int>(i));
    }
    ASSERT_EQ(mailbox.Capacity(), 16u);
    auto value = std::make_unique<int>(capacity);
    ASSERT_THROW(mailbox.Push(std::move(value)), std::length_error);
    ASSERT_EQ(*value, capacity);
    for (int i = 0; i < capacity; ++i) {
        ASSERT_EQ(**mailbox.Pop(), i);
    }
    ASSERT_FALSE(mailbox.Pop().has_value());
    ASSERT_THROW(mailbox.Push(std::move(value)), std::length_error);
    ASSERT_EQ(*value, capacity);
}

// The consumer pops while the producers fill rings, close them and open the next ones
void test_grow_mailbox_many_producers() {
    constexpr int producerCount = 8;
    constexpr int perProducer = 20000;
    std::atomic<int> live = 0;
    TGrowMailbox<TItem> mailbox(2);
    std::atomic<bool> start = false;
    std::vector<std::thread> producers;
    for (int p = 0; p < producerCount; ++p) {
        producers.emplace_back([&, p] {
            while (!start.load()) {
                std::this_thread::yield();
            }
            for (int i = 0; i < perProducer; ++i) {
                mailbox.Push(TItem(p, i, live));
            }
        });
    }

    TOrderCheck check(producerCount);
    start.store(true);
    const bool complete = WaitFor([&] {
        while (auto item = mailbox.Pop()) {
            check.Take(item->Producer, item->Seq);
        }
        return check.Total == producerCount * perProducer;
    });
    for (auto& producer : producers) {
        producer.join();
    }
    ASSERT_TRUE(complete);
    ASSERT_TRUE(check.Ordered);
    ASSERT_FALSE(mailbox.Pop().has_value());
    ASSERT_EQ(live.load(), 0);
}

// Short bursts into a fresh mailbox: every round grows through several levels while the
// consumer chases the producers across the closes
void test_grow_mailbox_growth_race() {
    constexpr int producerCount = 4;
    constexpr int perProducer = 300;
    for (int iteration = 0; iteration < 300; ++iteration) {
        TGrowMailbox<uint64_t> mailbox(2);
        std::atomic<bool> start = false;
        std::vector<std::thread> producers;
        for (int p = 0; p < producerCount; ++p) {
            producers.emplace_back([&, p] {
                while (!start.load()) {
                    std::this_thread::yield();
                }
                for (int i = 0; i < perProducer; ++i) {
                    mailbox.Push(Tag(p, i));
                }
            });
        }
        TOrderCheck check(producerCount);
        start.store(true);
        const bool complete = WaitFor([&] {
            while (auto value = mailbox.Pop()) {
                check.Take(*value);
            }
            return check.Total == producerCount * perProducer;
        });
        for (auto& producer : producers) {
            producer.join();
        }
        ASSERT_TRUE(complete);
        ASSERT_TRUE(check.Ordered);
        ASSERT_FALSE(mailbox.Pop().has_value());
    }
}

namespace {

// Every third value yields in its move, so a producer is often preempted between its
// claim of a cell and its write
struct TSlowMove {
    explicit TSlowMove(uint64_t tag)
        : Tag(tag)
    { }

    TSlowMove(TSlowMove&& other) noexcept
        : Tag(other.Tag)
    {
        if (Tag % 3 == 0) {
            std::this_thread::yield();
        }
    }

    uint64_t Tag;
};

} // namespace

// A push that happens before another is popped first. Each producer but the first pushes
// its i-th value after the previous producer has pushed its own. The rounds are short and
// start from fresh mailboxes, which close their rings most often.
void test_grow_mailbox_causal_order() {
    constexpr int producerCount = 3;
    constexpr int perProducer = 50;
    for (int iteration = 0; iteration < 500; ++iteration) {
        TGrowMailbox<TSlowMove> mailbox(2);
        std::array<std::atomic<int>, producerCount> pushed = {};
        std::atomic<bool> start = false;
        std::vector<std::thread> producers;
        for (int p = 0; p < producerCount; ++p) {
            producers.emplace_back([&, p] {
                while (!start.load()) {
                    std::this_thread::yield();
                }
                for (int i = 0; i < perProducer; ++i) {
                    while (p > 0 && pushed[p - 1].load() <= i) {
                        std::this_thread::yield();
                    }
                    mailbox.Push(TSlowMove(Tag(p, i)));
                    pushed[p].store(i + 1);
                }
            });
        }
        TOrderCheck check(producerCount);
        bool causal = true;
        start.store(true);
        const bool complete = WaitFor([&] {
            while (auto value = mailbox.Pop()) {
                const int producer = static_cast<int>(value->Tag >> 32);
                const int seq = static_cast<int>(value->Tag & 0xffffffffu);
                causal = causal && (producer == 0 || check.Next[producer - 1] > seq);
                check.Take(value->Tag);
            }
            return check.Total == producerCount * perProducer;
        });
        for (auto& producer : producers) {
            producer.join();
        }
        ASSERT_TRUE(complete);
        ASSERT_TRUE(check.Ordered);
        ASSERT_TRUE(causal);
        ASSERT_FALSE(mailbox.Pop().has_value());
    }
}

#ifndef _WIN32

namespace {

// The consumer side of the wakeup protocol from the TGrowMailbox description
template<typename TPoller, typename TFn>
TFuture<void> Consume(TPoller& poller, INotifier& notifier, TGrowMailbox<TItem>& mailbox, TFn fn) {
    while (true) {
        co_await notifier.Wait();
        int batch = 0;
        while (auto item = mailbox.Pop()) {
            fn(*item);
            // Producers may push as fast as this pops: let the loop poll, so that it sees
            // a stop request
            if (++batch % 256 == 0) {
                co_await poller.Yield();
            }
        }
    }
}

void Produce(INotifier& notifier, TGrowMailbox<TItem>& mailbox, TItem item) {
    mailbox.Push(std::move(item));
    notifier.Notify();
}

} // namespace

template<typename TPoller>
void test_loop_thread_runs_coroutines() {
    TLoopThread<TPoller> io;
    std::atomic<bool> done = false;
    std::thread::id resumedOn;
    auto task = [](TPoller& poller, std::thread::id& resumedOn, std::atomic<bool>& done) -> TFuture<void> {
        co_await poller.Sleep(std::chrono::milliseconds(1));
        resumedOn = std::this_thread::get_id();
        done.store(true);
    }(io.Poller(), resumedOn, done);
    ASSERT_FALSE(task.done());

    io.Start();
    ASSERT_TRUE(WaitFor([&] { return done.load(); }));
    io.Stop();
    io.Join();
    ASSERT_TRUE(task.done());
    ASSERT_TRUE(resumedOn != std::this_thread::get_id());
    ASSERT_TRUE(resumedOn != std::thread::id());
}

template<typename TPoller>
void test_loop_thread_stop() {
    {
        // Never started
        TLoopThread<TPoller> io;
        io.Stop();
        io.Join();
    }
    {
        // A request made before Start() is kept
        TLoopThread<TPoller> io;
        io.Stop();
        io.Start();
        io.Join();
    }
    {
        // Repeated requests, also after the loop has exited
        TLoopThread<TPoller> io;
        io.Start();
        io.Stop();
        io.Stop();
        io.Join();
        io.Stop();
        io.Join();
    }
    {
        // From another thread, while the loop sleeps in the poller
        TLoopThread<TPoller> io;
        io.Start();
        std::thread stopper([&] {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            io.Stop();
        });
        io.Join();
        stopper.join();
    }
    {
        // The destructor stops a running loop
        TLoopThread<TPoller> io;
        io.Start();
    }
}

namespace {

// Poll() fails on request, as a backend does when its system call fails
struct TFailingPoller : TSelect {
    void Poll() {
        ++Polls;
        if (Fail.load()) {
            throw std::runtime_error("poll failed");
        }
        TSelect::Poll();
    }

    std::atomic<bool> Fail = false;
    // Plain: read by the owner after Join, so TSan reports a loop that was not joined
    int Polls = 0;
};

} // namespace

// An exception that ends the loop reaches the owner through Join(), once
void test_loop_thread_rethrows_loop_exception() {
    {
        TLoopThread<TFailingPoller> io;
        io.Start();
        io.Poller().Fail.store(true);
        std::string error;
        try {
            io.Join();
        } catch (const std::runtime_error& ex) {
            error = ex.what();
        }
        ASSERT_STREQ(error.c_str(), "poll failed");
        io.Join();
    }
    {
        // The destructor drops an exception that nobody asked for
        TLoopThread<TFailingPoller> io;
        io.Poller().Fail.store(true);
        io.Start();
    }
}

// The failure hook gets the exception that ends the loop, on the loop thread, and
// Join() still rethrows it; a loop that is stopped does not call the hook.
void test_loop_thread_calls_failure_hook() {
    {
        TLoopThread<TFailingPoller> io;
        std::string error;
        std::thread::id calledOn;
        int calls = 0;
        io.Start([&](std::exception_ptr exception) {
            ++calls;
            calledOn = std::this_thread::get_id();
            try {
                std::rethrow_exception(exception);
            } catch (const std::runtime_error& ex) {
                error = ex.what();
            }
        });
        io.Poller().Fail.store(true);
        std::string joined;
        try {
            io.Join();
        } catch (const std::runtime_error& ex) {
            joined = ex.what();
        }
        // Join() orders the writes of the hook before these reads
        ASSERT_EQ(calls, 1);
        ASSERT_STREQ(error.c_str(), "poll failed");
        ASSERT_STREQ(joined.c_str(), "poll failed");
        ASSERT_TRUE(calledOn != std::this_thread::get_id());
        ASSERT_TRUE(calledOn != std::thread::id());
    }
    {
        TLoopThread<TFailingPoller> io;
        int calls = 0;
        io.Start([&](std::exception_ptr) {
            ++calls;
        });
        io.Stop();
        io.Join();
        ASSERT_EQ(calls, 0);
    }
}

// Each producer pushes one item and waits until the consumer has seen it: the consumer
// goes to sleep between the rounds, and a lost wakeup stops the test at the deadline.
template<typename TPoller>
void test_grow_mailbox_wakes_consumer() {
    constexpr int producerCount = 3;
    constexpr int rounds = 2000;
    std::atomic<int> live = 0;
    TLoopThread<TPoller> io;
    TNotifier notifier(io.Poller());
    TGrowMailbox<TItem> mailbox;
    std::array<std::atomic<int>, producerCount> seen = {};
    std::atomic<bool> ordered = true;
    auto consumer = Consume(io.Poller(), notifier, mailbox, [&](TItem& item) {
        if (item.Seq != seen[item.Producer].load()) {
            ordered.store(false);
        }
        seen[item.Producer].store(item.Seq + 1);
    });
    io.Start();

    std::atomic<int> completed = 0;
    std::vector<std::thread> producers;
    for (int p = 0; p < producerCount; ++p) {
        producers.emplace_back([&, p] {
            for (int i = 0; i < rounds; ++i) {
                // Long enough for the consumer to block in the poller
                if (i % 100 == p) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(2));
                }
                Produce(notifier, mailbox, TItem(p, i, live));
                if (!WaitFor([&] { return seen[p].load() == i + 1; })) {
                    return;
                }
            }
            completed.fetch_add(1);
        });
    }
    for (auto& producer : producers) {
        producer.join();
    }
    io.Stop();
    io.Join();
    ASSERT_EQ(completed.load(), producerCount);
    ASSERT_TRUE(ordered.load());
    ASSERT_EQ(live.load(), 0);
}

// The loop stops while the producers keep pushing. What the consumer got is a prefix
// of each producer's sequence, and the mailbox destroys the rest.
template<typename TPoller>
void test_grow_mailbox_stop_under_load() {
    constexpr int producerCount = 4;
    for (int iteration = 0; iteration < 30; ++iteration) {
        std::atomic<int> live = 0;
        std::atomic<bool> stopProducers = false;
        std::atomic<int> consumed = 0;
        std::vector<int> next(producerCount, 0);
        bool ordered = true;
        std::vector<std::thread> producers;
        {
            TLoopThread<TPoller> io;
            TNotifier notifier(io.Poller());
            TGrowMailbox<TItem> mailbox;
            // next and ordered belong to the loop thread until Join()
            auto consumer = Consume(io.Poller(), notifier, mailbox, [&](TItem& item) {
                ordered = ordered && item.Seq == next[item.Producer];
                next[item.Producer] = item.Seq + 1;
                consumed.fetch_add(1);
            });
            io.Start();
            for (int p = 0; p < producerCount; ++p) {
                producers.emplace_back([&, p] {
                    for (int i = 0; !stopProducers.load(); ++i) {
                        Produce(notifier, mailbox, TItem(p, i, live));
                        if (i % 64 == 0) {
                            std::this_thread::yield();
                        }
                    }
                });
            }
            const bool running = WaitFor([&] { return consumed.load() > 1000 * (1 + iteration % 3); });
            io.Stop();
            io.Join();
            // The producers outlive the loop, but not the mailbox and the notifier.
            // Nobody pops this item any more.
            Produce(notifier, mailbox, TItem(0, -1, live));
            stopProducers.store(true);
            for (auto& producer : producers) {
                producer.join();
            }
            ASSERT_TRUE(running);
            ASSERT_TRUE(ordered);
            ASSERT_TRUE(live.load() > 0);
        }
        ASSERT_EQ(live.load(), 0);
    }
}

namespace {

// Records what a task or a posted coroutine of one producer saw on the loop thread
struct TRunCheck {
    explicit TRunCheck(int producers)
        : Next(producers, 0)
    { }

    // Loop thread only
    void Ran(int producer, int seq, bool onLoop) {
        Ordered = Ordered && seq == Next[producer];
        Next[producer] = seq + 1;
        OnLoop = OnLoop && onLoop;
        Done.fetch_add(1);
    }

    std::vector<int> Next;
    bool Ordered = true;
    bool OnLoop = true;
    std::atomic<int> Done = 0;
};

template<typename TPoller>
TFuture<void, TLazyDetachedPolicy> Submitted(TPoller* loopPoller, std::thread::id caller, TRunCheck& check, int producer, int seq) {
    auto& poller = co_await TCurrentPoller<TPoller>{};
    check.Ran(producer, seq, &poller == loopPoller && std::this_thread::get_id() != caller);
}

template<typename TPoller>
struct TSwitchTo {
    TLoopThread<TPoller>& Loop;

    bool await_ready() const noexcept {
        return false;
    }

    void await_suspend(std::coroutine_handle<> handle) {
        Loop.Post(handle);
    }

    void await_resume() const noexcept {
    }
};

// Started lazily, so it posts itself from a resume, after its ramp has returned (see Post).
// Destroys itself on the loop thread when it ends there.
template<typename TPoller>
TFuture<void, TLazyDetachedPolicy> Posted(TLoopThread<TPoller>& io, TRunCheck& check, int producer, int seq) {
    const auto caller = std::this_thread::get_id();
    co_await TSwitchTo<TPoller>{io};
    check.Ran(producer, seq, std::this_thread::get_id() != caller);
}

struct TDestroyCounter {
    explicit TDestroyCounter(std::atomic<int>& count)
        : Count(&count)
    { }

    TDestroyCounter(TDestroyCounter&& other) noexcept
        : Count(std::exchange(other.Count, nullptr))
    { }

    ~TDestroyCounter() {
        if (Count) {
            Count->fetch_add(1);
        }
    }

    std::atomic<int>* Count;
};

TFuture<void, TLazyDetachedPolicy> Counted(TDestroyCounter) {
    co_return;
}

} // namespace

// Submitted tasks and posted coroutines run on the loop thread, the tasks with its poller
// as the current one, in the order in which each thread passed them
template<typename TPoller>
void test_loop_thread_submit_and_post() {
    constexpr int producerCount = 3;
    constexpr int perProducer = 2000;
    TLoopThread<TPoller> io;
    TRunCheck check(producerCount);
    io.Start();
    std::vector<std::thread> producers;
    for (int p = 0; p < producerCount; ++p) {
        producers.emplace_back([&, p] {
            for (int i = 0; i < perProducer; ++i) {
                if (i % 2 == 0) {
                    io.Submit(Submitted(&io.Poller(), std::this_thread::get_id(), check, p, i));
                } else {
                    Posted(io, check, p, i).Start(nullptr);
                }
            }
        });
    }
    for (auto& producer : producers) {
        producer.join();
    }
    const bool complete = WaitFor([&] { return check.Done.load() == producerCount * perProducer; });
    io.Stop();
    io.Join();
    ASSERT_TRUE(complete);
    ASSERT_TRUE(check.Ordered);
    ASSERT_TRUE(check.OnLoop);
}

// Tasks that never ran are destroyed with the TLoopThread
template<typename TPoller>
void test_loop_thread_destroys_unstarted_tasks() {
    std::atomic<int> destroyed = 0;
    {
        TLoopThread<TPoller> io;
        for (int i = 0; i < 100; ++i) {
            io.Submit(Counted(TDestroyCounter(destroyed)));
        }
        ASSERT_EQ(destroyed.load(), 0);
    }
    ASSERT_EQ(destroyed.load(), 100);
}

// A coroutine that posts itself again and again leaves its loop to the poller between passes:
// a timer of the loop fires meanwhile
template<typename TPoller>
void test_loop_thread_self_post_does_not_starve() {
    std::atomic<bool> stop = false;
    std::atomic<bool> stopped = false;
    std::atomic<bool> fired = false;
    TLoopThread<TPoller> io;
    // Lazy: it posts itself from a resume, after its ramp has returned (see Post)
    io.Submit([](TLoopThread<TPoller>& io, std::atomic<bool>& stop, std::atomic<bool>& stopped) -> TFuture<void, TLazyDetachedPolicy> {
        while (!stop.load()) {
            co_await TSwitchTo<TPoller>{io};
        }
        stopped.store(true);
    }(io, stop, stopped));
    io.Submit([](TPoller& poller, std::atomic<bool>& fired) -> TFuture<void, TLazyDetachedPolicy> {
        co_await poller.Sleep(std::chrono::milliseconds(10));
        fired.store(true);
    }(io.Poller(), fired));
    io.Start();
    const bool timerFired = WaitFor([&] { return fired.load(); });
    stop.store(true);
    // It ends on the loop before the loop stops: left in the inbox, a detached coroutine leaks
    const bool yielderEnded = WaitFor([&] { return stopped.load(); });
    io.Stop();
    io.Join();
    ASSERT_TRUE(timerFired);
    ASSERT_TRUE(yielderEnded);
}

// Join waits for every loop and, if the failure hook returns, rethrows the exception that ended one of them
void test_loop_pool_stop_and_join() {
    {
        TLoopPool<TSelect> pool(3);
        ASSERT_EQ(pool.Size(), 3u);
        ASSERT_NE(&pool.Poller(0), &pool.Poller(2));
        pool.Start();
        pool.Stop();
        pool.Join();
    }
    {
        TLoopPool<TFailingPoller> pool(3);
        pool.Poller(0).Fail.store(true);
        pool.Start([](std::exception_ptr) {});
        pool.Stop();
        std::string error;
        try {
            pool.Join();
        } catch (const std::runtime_error& ex) {
            error = ex.what();
        }
        ASSERT_STREQ(error.c_str(), "poll failed");
        // The loops after the failed one are joined too
        ASSERT_GT(pool.Poller(2).Polls, 0);
        pool.Join();
    }
    {
        // The destructor stops and joins the loops, and drops their exceptions
        TLoopPool<TFailingPoller> pool(3);
        pool.Poller(1).Fail.store(true);
        pool.Start([](std::exception_ptr) {});
    }
}

namespace {

// Its exception leaves resume(), as with any promise that rethrows, and ends the loop that resumed it.
// The frame stays at its final suspend point, for the owner to destroy.
struct TRethrowingTask {
    struct promise_type {
        TRethrowingTask get_return_object() {
            return {std::coroutine_handle<promise_type>::from_promise(*this)};
        }

        std::suspend_always initial_suspend() noexcept {
            return {};
        }

        std::suspend_always final_suspend() noexcept {
            return {};
        }

        void return_void() {
        }

        void unhandled_exception() {
            throw;
        }
    };

    std::coroutine_handle<promise_type> Handle;
};

// Throws from its first resume(), in the task runner of its loop, or, after a yield, from a resume by the poller
TRethrowingTask ThrowOnLoop(TSelect* yieldOn) {
    if (yieldOn) {
        co_await yieldOn->Yield();
    }
    throw std::runtime_error("task failed");
}

// As ThrowOnLoop, as a task of Submit: its promise does not rethrow, its loop raises the exception
TFuture<void, TLazyDetachedPolicy> ThrowSubmitted(bool yieldFirst) {
    if (yieldFirst) {
        auto& poller = co_await TCurrentPoller<TSelect>{};
        co_await poller.Yield();
    }
    throw std::runtime_error("task failed");
}

} // namespace

// A posted coroutine or a submitted task that throws ends its loop: the failure hook gets the exception on
// the thread of that loop; the other loops run on until Stop, and Join rethrows the exception after a hook that returns
void CheckFailureHook(bool yieldFirst, bool submit) {
    TLoopPool<TSelect> pool(3);
    std::coroutine_handle<> posted;
    std::atomic<int> calls = 0;
    bool onFailedLoop = false;
    std::string error;
    pool.Start([&](std::exception_ptr exception) {
        onFailedLoop = pool.OnThisThread(1);
        try {
            std::rethrow_exception(exception);
        } catch (const std::runtime_error& ex) {
            error = ex.what();
        }
        calls.fetch_add(1);
    });
    if (submit) {
        pool.Submit(1, ThrowSubmitted(yieldFirst));
    } else {
        posted = ThrowOnLoop(yieldFirst ? &pool.Poller(1) : nullptr).Handle;
        pool.Post(1, posted);
    }
    const bool called = WaitFor([&] { return calls.load() > 0; });
    std::atomic<int> ran = 0;
    auto mark = [](std::atomic<int>& ran) -> TFuture<void, TLazyDetachedPolicy> {
        ran.fetch_add(1);
        co_return;
    };
    pool.Submit(0, mark(ran));
    pool.Submit(2, mark(ran));
    const bool othersRun = WaitFor([&] { return ran.load() == 2; });
    pool.Stop();
    std::string joined;
    try {
        pool.Join();
    } catch (const std::runtime_error& ex) {
        joined = ex.what();
    }
    if (posted) {
        posted.destroy();
    }
    ASSERT_TRUE(called);
    ASSERT_TRUE(othersRun);
    ASSERT_EQ(calls.load(), 1);
    ASSERT_TRUE(onFailedLoop);
    ASSERT_STREQ(error.c_str(), "task failed");
    ASSERT_STREQ(joined.c_str(), "task failed");
}

// A throw from the first resume(), in the task runner of the loop
void test_loop_pool_calls_failure_hook() {
    CheckFailureHook(false, false);
}

// A throw from a resume by the poller, after a yield
void test_loop_pool_calls_failure_hook_from_poller() {
    CheckFailureHook(true, false);
}

void test_loop_pool_submit_failure_calls_hook() {
    CheckFailureHook(false, true);
}

void test_loop_pool_submit_failure_calls_hook_from_poller() {
    CheckFailureHook(true, true);
}

namespace {

// Keeps the handle of the coroutine that awaits it, for another coroutine to resume inline
struct TParked {
    std::coroutine_handle<>& Handle;

    bool await_ready() const noexcept {
        return false;
    }

    void await_suspend(std::coroutine_handle<> handle) noexcept {
        Handle = handle;
    }

    void await_resume() const noexcept {
    }
};

} // namespace

// A submitted task that another coroutine resumes inline, as a resolver resumes its waiters, does not
// throw into that coroutine: it runs on, and the loop ends after the step
void test_loop_thread_submit_failure_skips_resumer() {
    TLoopThread<TSelect> io;
    std::coroutine_handle<> parked;
    std::atomic<bool> resumerRanOn = false;
    io.Submit([](std::coroutine_handle<>& parked) -> TFuture<void, TLazyDetachedPolicy> {
        co_await TParked{parked};
        throw std::runtime_error("task failed");
    }(parked));
    io.Submit([](std::coroutine_handle<>& parked, std::atomic<bool>& ranOn) -> TFuture<void, TLazyDetachedPolicy> {
        parked.resume();
        ranOn.store(true);
        co_return;
    }(parked, resumerRanOn));
    io.Start();
    const bool ranOn = WaitFor([&] { return resumerRanOn.load(); });
    io.Stop();
    std::string joined;
    try {
        io.Join();
    } catch (const std::runtime_error& ex) {
        joined = ex.what();
    }
    ASSERT_TRUE(ranOn);
    ASSERT_STREQ(joined.c_str(), "task failed");
}

namespace {

TFuture<void, TLazyDetachedPolicy> ThrowAfterMove(TLoopThread<TSelect>& other) {
    co_await TSwitchTo<TSelect>{other};
    throw std::runtime_error("moved task failed");
}

} // namespace

// A submitted task that throws on the thread of another loop has no loop to report to: it aborts the process
void test_moved_task_aborts_on_exception() {
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    EXPECT_DEATH({
        TLoopThread<TSelect> home;
        TLoopThread<TSelect> other;
        home.Submit(ThrowAfterMove(other));
        other.Start();
        home.Start();
        std::this_thread::sleep_for(std::chrono::seconds(10));
    }, "TLazyDetachedPolicy: a detached coroutine threw: moved task failed");
}

// By default a failed loop stops the process: the other loops would serve on without it
void test_loop_pool_aborts_on_failure_by_default() {
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    EXPECT_DEATH({
        TLoopPool<TFailingPoller> pool(2);
        pool.Poller(1).Fail.store(true);
        pool.Start();
        std::this_thread::sleep_for(std::chrono::seconds(10));
    }, "TLoopPool: a loop threw: poll failed");
}

#endif // _WIN32

namespace {

TVoidTask ThrowDetached() {
    throw std::runtime_error("detached task failed");
    co_return;
}

TFuture<void, TLazyDetachedPolicy> ThrowLazy() {
    throw std::runtime_error("lazy task failed");
    co_return;
}

} // namespace

// A detached coroutine with no loop to report to prints its exception and aborts the process:
// a TVoidTask, and a lazy task started without a poller
void test_detached_coroutine_aborts_on_exception() {
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    EXPECT_DEATH(ThrowDetached(), "TVoidTask: a detached coroutine threw: detached task failed");
    EXPECT_DEATH(ThrowLazy().Start(nullptr), "TLazyDetachedPolicy: a detached coroutine threw: lazy task failed");
}

void test_run_queue_fifo_and_capacity() {
    TRunQueue queue;
    ASSERT_EQ(queue.Pop(), 0u);
    for (uint32_t id = 1; id <= TRunQueue::Capacity; ++id) {
        ASSERT_TRUE(queue.Push(id));
    }
    ASSERT_FALSE(queue.Push(1000));
    ASSERT_EQ(queue.Size(), TRunQueue::Capacity);
    for (uint32_t id = 1; id <= 10; ++id) {
        ASSERT_EQ(queue.Pop(), id);
    }
    // The freed cells take new ids at the tail, past the wrap of the ring
    for (uint32_t id = 1001; id <= 1010; ++id) {
        ASSERT_TRUE(queue.Push(id));
    }
    for (uint32_t id = 11; id <= TRunQueue::Capacity; ++id) {
        ASSERT_EQ(queue.Pop(), id);
    }
    for (uint32_t id = 1001; id <= 1010; ++id) {
        ASSERT_EQ(queue.Pop(), id);
    }
    ASSERT_EQ(queue.Pop(), 0u);
}

void test_run_queue_steals_older_half() {
    TRunQueue victim;
    TRunQueue thief;
    for (uint32_t id = 1; id <= 5; ++id) {
        ASSERT_TRUE(victim.Push(id));
    }
    ASSERT_EQ(victim.StealInto(thief), 3u);
    ASSERT_EQ(thief.Pop(), 1u);
    ASSERT_EQ(thief.Pop(), 2u);
    ASSERT_EQ(thief.Pop(), 3u);
    ASSERT_EQ(thief.Pop(), 0u);
    ASSERT_EQ(victim.Pop(), 4u);
    ASSERT_EQ(victim.StealInto(thief), 1u);
    ASSERT_EQ(thief.Pop(), 5u);
    ASSERT_EQ(victim.StealInto(thief), 0u);
}

// Workers push to, pop from and steal into their own queues, as the loops of the actor pool
// do: every queue is an owner's queue, a thief's target and a victim. Each id is taken once.
void test_run_queue_steal_race() {
    constexpr uint32_t workers = 4;
    constexpr uint32_t perWorker = 50000;
    constexpr uint32_t total = workers * perWorker;
    std::vector<TRunQueue> queues(workers);
    std::vector<std::atomic<uint8_t>> taken(total + 1);
    std::atomic<uint32_t> takenCount = 0;
    // A lost id would keep the workers looking for it: stop them and report it
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
    std::vector<std::thread> threads;
    for (uint32_t w = 0; w < workers; ++w) {
        threads.emplace_back([&, w] {
            auto& own = queues[w];
            auto take = [&](uint32_t id) {
                taken[id].fetch_add(1, std::memory_order_relaxed);
                takenCount.fetch_add(1, std::memory_order_relaxed);
            };
            uint32_t next = w * perWorker + 1;
            const uint32_t last = (w + 1) * perWorker;
            uint32_t victim = w;
            for (uint32_t spins = 1; takenCount.load(std::memory_order_relaxed) < total; ++spins) {
                if (spins % 4096 == 0 && std::chrono::steady_clock::now() > deadline) {
                    break;
                }
                // More pushes than pops: the queue fills up, and the others find something to steal
                for (int i = 0; i < 3 && next <= last && own.Push(next); ++i) {
                    ++next;
                }
                if (auto id = own.Pop()) {
                    take(id);
                    continue;
                }
                victim = (victim + 1) % workers;
                if (victim != w && queues[victim].StealInto(own)) {
                    // The rest stays in the queue, for others to steal again
                    if (auto id = own.Pop()) {
                        take(id);
                    }
                }
            }
        });
    }
    for (auto& thread : threads) {
        thread.join();
    }
    for (uint32_t id = 1; id <= total; ++id) {
        ASSERT_EQ(taken[id].load(), 1) << id;
    }
}

#define TEST_SUITE_NAME "test_threads"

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

    ADD_TEST(unit_test, test_mpsc_ring_full_and_closed);
    ADD_TEST(unit_test, test_mpsc_ring_keeps_refused_value);
    ADD_TEST(unit_test, test_mpsc_ring_wraparound_race);
    ADD_TEST(unit_test, test_mpsc_ring_close_race);
    ADD_TEST(unit_test, test_grow_mailbox_single_producer_order);
    ADD_TEST(unit_test, test_grow_mailbox_rounds_capacity);
    ADD_TEST(unit_test, test_grow_mailbox_grows);
    ADD_TEST(unit_test, test_grow_mailbox_destroys_unpopped);
    ADD_TEST(unit_test, test_grow_mailbox_last_level);
    ADD_TEST(unit_test, test_grow_mailbox_many_producers);
    ADD_TEST(unit_test, test_grow_mailbox_growth_race);
    ADD_TEST(unit_test, test_grow_mailbox_causal_order);
    ADD_TEST(unit_test, test_run_queue_fifo_and_capacity);
    ADD_TEST(unit_test, test_run_queue_steals_older_half);
    ADD_TEST(unit_test, test_run_queue_steal_race);
    ADD_TEST(unit_test, test_detached_coroutine_aborts_on_exception);
#ifndef _WIN32
    ADD_TEST(my_unit_poller, test_loop_thread_runs_coroutines);
    ADD_TEST(my_unit_poller, test_loop_thread_stop);
    ADD_TEST(unit_test, test_loop_thread_rethrows_loop_exception);
    ADD_TEST(unit_test, test_loop_thread_calls_failure_hook);
    ADD_TEST(my_unit_poller, test_loop_thread_submit_and_post);
    ADD_TEST(my_unit_poller, test_loop_thread_destroys_unstarted_tasks);
    ADD_TEST(my_unit_poller, test_loop_thread_self_post_does_not_starve);
    ADD_TEST(my_unit_poller, test_grow_mailbox_wakes_consumer);
    ADD_TEST(my_unit_poller, test_grow_mailbox_stop_under_load);
    ADD_TEST(unit_test, test_loop_pool_stop_and_join);
    ADD_TEST(unit_test, test_loop_pool_calls_failure_hook);
    ADD_TEST(unit_test, test_loop_pool_calls_failure_hook_from_poller);
    ADD_TEST(unit_test, test_loop_pool_aborts_on_failure_by_default);
    ADD_TEST(unit_test, test_loop_pool_submit_failure_calls_hook);
    ADD_TEST(unit_test, test_loop_pool_submit_failure_calls_hook_from_poller);
    ADD_TEST(unit_test, test_loop_thread_submit_failure_skips_resumer);
    ADD_TEST(unit_test, test_moved_task_aborts_on_exception);
#endif

    return RUN_ALL_TESTS();
}
