#pragma once

#ifndef _WIN32

#include "actor.hpp"
#include "envelope_reader.hpp"
#include "inbound.hpp"
#include "pool_node.hpp"

#include <coroio/accept_errors.hpp>
#include <coroio/grow_mailbox.hpp>
#include <coroio/loop_pool.hpp>
#include <coroio/notifier.hpp>
#include <coroio/run_queue.hpp>

#include <atomic>
#include <bit>
#include <bitset>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <functional>
#include <iostream>
#include <memory>
#include <mutex>
#include <optional>
#include <queue>
#include <stdexcept>
#include <string>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace NNet {
namespace NActors {

/**
 * @brief Actor runtime on the loops of a `TLoopPool`: any loop runs any actor.
 *
 * An actor is bound to no thread. Each loop of the pool runs actors from its own queue
 * and steals from the queues of the others; a loop with no work sleeps in its poller.
 * One handler of an actor runs at a time, and the next message may run on another loop.
 * A handler reaches the loop it runs on through its context, as on `TActorSystem`.
 *
 * Messages of one sender arrive in the order it sent them, and causal order holds:
 * if A sends m1 to C and then m2 to B, and B on m2 sends m3 to C, C gets m1 before m3.
 *
 * A handler may suspend (`Sleep`, `Ask`, a wait for I/O of its loop). It keeps its actor
 * until it finishes, as on `TActorSystem`: the next message waits. It wakes on the loop
 * where it slept, so it stays on one loop: a timer or socket of that loop wakes it, and the
 * reply to its `Ask` is posted there. `Schedule` sets its timer on the loop whose runtime it
 * is called on, for a handler its own loop; `Cancel` works from any thread, and does not take
 * back a message whose timer has fired.
 *
 * Other nodes are reached through `TPoolNode`s (`AddNode`), one per peer, each writing its socket
 * on its own home loop. A handler frames a message for another node under the lock of the node, and
 * the loop of the handler wakes the node's writer at the end of its pass. `Serve` accepts the
 * inbound connections on loop 0 and hands them to the loops in turn; the loop of a connection reads
 * it, deserializes the types registered with `TMessagesFactory::RegisterDeserializer`, and puts the
 * envelopes straight into the mailboxes, with one wake-up per loop for each read.
 *
 * Not supported yet: a notifier from `CreateNotifier` and a socket owned by an actor must not
 * outlive its handler: the actor may be destroyed on another loop. Nor may a handler start a
 * coroutine of its own (`TVoidTask`, a stored `TFuture`): it would run beside the next handler of
 * its actor.
 *
 * @code
 * TLoopPool<TDefaultPoller> pool(3);
 * TPoolActorSystem<TDefaultPoller> sys(pool, 1);   // before pool.Start()
 * sys.AddNode(2, std::make_unique<TPoolNode<TDefaultPoller>>(pool, 1, factory, resolver, socketFactory, peer));
 * auto id = sys.Register(std::make_unique<MyActor>());
 * sys.Send<StartMsg>(id, id);
 * sys.Serve(std::move(listener));                  // a listening socket on pool.Poller(0)
 * pool.Start();
 * // On the thread of loop 0, as an HTTP handler that runs there:
 * auto reply = co_await sys.Home().Ask<Reply>(id, Question{});
 * ...
 * pool.Stop();
 * pool.Join();
 * // sys is destroyed here, before pool
 * @endcode
 *
 * @tparam TPoller Polling backend of the pool; any POSIX poller.
 */
template<typename TPoller>
class TPoolActorSystem {
public:
    /**
     * @brief Creates the runtime of every loop of `pool`. Call before `pool.Start()`.
     *
     * Destroy the system after `pool.Stop()` and `pool.Join()`, or before `pool.Start()` if
     * the pool is not started afterwards: it destroys the coroutines it left on the pollers of the
     * pool, and a `Schedule` from outside the loops leaves a task in the pool that refers to it.
     *
     * @param logger Optional; called about the failures of the transport, on the loops of the pool,
     *        from several at once, and on the thread of a send to a node that was not added.
     * @throws std::invalid_argument if the pool has no loops or more than 64.
     */
    explicit TPoolActorSystem(TLoopPool<TPoller>& pool, TNodeId nodeId = 1, std::function<void(const std::string&)> logger = {})
        : Pool_(pool)
        , NodeId_(nodeId)
        , Logger_(std::move(logger))
    {
        const size_t size = pool.Size();
        if (size == 0 || size > MaxLoops) {
            throw std::invalid_argument("TPoolActorSystem needs a pool of 1 to 64 loops");
        }
        Loops_.reserve(size);
        for (size_t i = 0; i < size; ++i) {
            Loops_.emplace_back(std::make_unique<TLoopRuntime>(*this, pool.Poller(i), static_cast<uint16_t>(i)));
        }
    }

    TPoolActorSystem(const TPoolActorSystem&) = delete;
    TPoolActorSystem& operator=(const TPoolActorSystem&) = delete;

    /// Destroys the actors that are alive, without `BeforeUnregister`. The destructor of one may join
    /// threads that still send to the actors of this system. Such a thread may only `Send`, not `Register`,
    /// and must be joined by the time the destructor of the last actor returns: the slots are freed then.
    ~TPoolActorSystem() {
        // Every actor before any mailbox, as such sends go to the mailboxes; a handler before its actor,
        // as its frame may still refer to the actor
        for (auto& chunk : Chunks_) {
            if (auto* slots = chunk.load(std::memory_order_relaxed)) {
                for (auto& slot : slots->Slots) {
                    slot.Handler = {};
                    slot.Actor.reset();
                }
            }
        }
        // Before the loop runtimes: a blob may free itself through the allocator of one
        for (auto& chunk : Chunks_) {
            delete chunk.load(std::memory_order_relaxed);
        }
    }

    /**
     * @brief Registers an actor. Any thread.
     *
     * `AfterRegister` runs on a loop of the pool before the actor's first message.
     * @throws std::length_error if all 2^24 actor ids are in use.
     */
    TActorId Register(IActor::TPtr actor) {
        return Loops_[0]->Register(std::move(actor));
    }

    /**
     * @brief Registers an actor under a fixed local id in [1, FirstDynamicActorId).
     *
     * The resulting id is `TActorId{nodeId, id, WellKnownCookie}`, so other nodes can address
     * the actor without any discovery, as on `TActorSystem`. The id is free again once the
     * actor has processed its `TPoison` and `ActorsSize()` has dropped.
     *
     * Only from a thread outside the pool: it may wait for a loop to drop late mail of an
     * earlier actor under the id, which a loop cannot do while it waits. On a loop it aborts.
     * @throws std::invalid_argument if the id is out of that range or taken.
     */
    TActorId RegisterWellKnown(TLocalActorId id, IActor::TPtr actor) {
        for (size_t i = 0; i < Pool_.Size(); ++i) {
            if (Pool_.OnThisThread(i)) {
                Unsupported("RegisterWellKnown on a thread of the pool");
            }
        }
        return Loops_[0]->RegisterWellKnown(id, std::move(actor));
    }

    /// Low-level send with a pre-serialized blob. Any thread.
    void Send(TActorId sender, TActorId recipient, TMessageId messageId, TBlob blob) {
        Loops_[0]->Send(sender, recipient, messageId, std::move(blob));
    }

    /// Sends a typed message, see `IActorRuntime::Send<T>`. Any thread, to any node.
    template<typename T, typename... Args>
    void Send(TActorId sender, TActorId recipient, Args&&... args) {
        if constexpr (!is_local_message_v<T>) {
            if (recipient.NodeId() != NodeId_) {
                // Not through RemoteStream, which aborts off the thread of loop 0: a stream of its own, and a
                // sender outside the loops drains the node itself
                if (auto* node = NodeOf(recipient)) {
                    {
                        typename TPoolNode<TPoller>::TFrames frames(*node);
                        SerializeFarInplace<T>(frames, sender, recipient, std::forward<Args>(args)...);
                    }
                    node->Drain();
                }
                return;
            }
        }
        Loops_[0]->template Send<T>(sender, recipient, std::forward<Args>(args)...);
    }

    /**
     * @brief Adds the node of peer `id`: messages to its actors go through `node`. Call before `pool.Start()`.
     *
     * `node` belongs to the pool of this system and writes on its home loop.
     * @throws std::invalid_argument if `id` is the id of this system or of a node already added: a node
     *         that `Serve` or a send has started may have its writer posted to its home loop.
     */
    void AddNode(TNodeId id, std::unique_ptr<TPoolNode<TPoller>> node) {
        if (id == NodeId_) {
            throw std::invalid_argument("TPoolActorSystem: a node cannot have the id of this system");
        }
        if (Node(id)) {
            throw std::invalid_argument("TPoolActorSystem: node " + std::to_string(id) + " is already added");
        }
        if (Nodes_.size() <= id) {
            Nodes_.resize(id + 1);
            for (auto& loop : Loops_) {
                loop->Dirty_.resize(id + 1);
            }
        }
        Nodes_[id] = std::move(node);
    }

    /**
     * @brief Accepts the connections of other nodes on `listener` and starts connecting the nodes.
     *        Call once, before `pool.Start()`.
     *
     * `listener` is a bound, listening socket on `pool.Poller(0)`. Connection k is read on loop k mod N
     * with `TZeroCopyEnvelopeReaderV2`. As with `TActorSystem::Serve`, a connection does not stop for the
     * blobs that its actors keep: flow control is the application's.
     */
    void Serve(typename TPoller::TSocket listener) {
        for (auto& node : Nodes_) {
            if (node) {
                node->StartConnect();
            }
        }
        Acceptor_ = Accept(std::move(listener));
    }

    /// `Serve`, and the payloads of the types `factory` can deserialize are deserialized on the loop of
    /// their connection. `factory` outlives the system; register its deserializers before `pool.Start()`.
    void Serve(typename TPoller::TSocket listener, const TMessagesFactory& factory) {
        Factory_ = &factory;
        Serve(std::move(listener));
    }

    /// The number of registered actors that have not processed their `TPoison` yet. Any thread.
    size_t ActorsSize() const {
        return Alive_.load(std::memory_order_acquire);
    }

    /**
     * @brief The runtime of loop 0, for code that is not a handler.
     *
     * `Register`, `Send`, `Schedule` and `Cancel` through it work from any thread, except a typed
     * `Send<T>` to another node: that one aborts off the thread of loop 0, and
     * `TPoolActorSystem::Send<T>` is the way from other threads. `Ask` resumes the asker on loop 0,
     * and `Sleep` and `CreateNotifier` use the poller of loop 0: call them on the thread of loop 0,
     * as a server whose sockets are on loop 0 does.
     */
    IActorRuntime& Home() {
        return *Loops_[0];
    }

private:
    using TSocket = typename TPoller::TSocket;

    static constexpr size_t MaxLoops = 64;
    // Messages one run of an actor takes before it goes to the tail of the queue
    static constexpr uint32_t MessagesPerRun = 64;
    // Runs per pass of a loop; then Yield() gives its poller a turn: sockets and timers of the loop. One
    // turn per pass costs a ping-pong of 2 actors (one message per run) 37 -> 13.4 M msg/s on the Mac
    // (a 12 us kevent), 1.5% with epoll on the rpi5; a ring of 100 actors x 1024 messages is unchanged.
    static constexpr uint32_t RunsPerPass = 256;
    // Runs in a row from the LIFO slot before the FIFO queue gets a turn
    static constexpr uint32_t MaxLifoRuns = 3;
    // Capacity of the first ring of a mailbox
    static constexpr size_t MailboxCapacity = 8;

    // TSlot::State: the token and its mail flag
    static constexpr uint32_t Owned = 1; // one thread runs the actor or holds it in a queue
    static constexpr uint32_t Mail = 2;  // a message came after the holder last looked

    // One line per slot, so that senders to neighbouring actors do not share lines
    struct alignas(64) TSlot {
        ~TSlot() {
            // Handler and Actor are empty here: ~TPoolActorSystem destroys every actor before any chunk
            delete Mailbox.load(std::memory_order_relaxed);
        }

        std::atomic<uint32_t> State = 0;
        // The generation of the slot
        std::atomic<TCookie> Cookie = 0;
        // A hint: the loop that last ran the actor gets its mail from other threads
        std::atomic<uint16_t> LastLoop = 0;
        // Set once, when the slot is first used, and kept for its next actors
        std::atomic<TGrowMailbox<TEnvelope>*> Mailbox = nullptr;
        // The holder of the token only
        IActor::TPtr Actor;
        // The handler that suspended, and what runs after it; it holds the token till then.
        // ~TPoolActorSystem destroys it before Actor, as its frame may still refer to the actor.
        TFuture<void> Handler;
        bool Started = false;
    };

    static_assert(sizeof(TSlot) == 64);

    static constexpr uint32_t ChunkBits = 12;
    static constexpr uint32_t ChunkSize = 1u << ChunkBits;
    static constexpr uint32_t ChunkCount = 4096;
    static constexpr uint64_t MaxActors = uint64_t(ChunkSize) * ChunkCount;

    // Slots never move or die while the system lives: a sender reads one without a lock
    struct TChunk {
        TSlot Slots[ChunkSize];
    };

    [[noreturn]] static void Unsupported(const char* what) {
        std::cerr << "TPoolActorSystem does not support " << what << " yet\n";
        std::abort();
    }

    // Logs the exception that is being handled
    static void Report(const char* where) {
        try {
            throw;
        } catch (const std::exception& ex) {
            // Loops may report at once: one fprintf each, as operator<< on one std::cerr from two
            // threads is a data race in libc++ (TSan)
            std::fprintf(stderr, "TPoolActorSystem: %s threw: %s\n", where, ex.what());
        } catch (...) {
            std::fprintf(stderr, "TPoolActorSystem: %s threw\n", where);
        }
    }

    // An exception of the loop's own work, not of a handler: see Work
    [[noreturn]] static void Fail() {
        Report("a loop");
        std::abort();
    }

    static void Guarded(const char* where, auto&& call) {
        try {
            call();
        } catch (...) {
            Report(where);
        }
    }

    TSlot* Find(TLocalActorId id) {
        const uint32_t chunk = id >> ChunkBits;
        if (chunk >= ChunkCount) {
            return nullptr;
        }
        TChunk* slots = Chunks_[chunk].load(std::memory_order_acquire);
        return slots ? &slots->Slots[id & (ChunkSize - 1)] : nullptr;
    }

    // The slot of an id that was handed out, so its chunk exists
    TSlot& Slot(TLocalActorId id) {
        return Chunks_[id >> ChunkBits].load(std::memory_order_acquire)->Slots[id & (ChunkSize - 1)];
    }

    // The slot of a new id, with its chunk made if this id is the first one in it
    TSlot& FreshSlot(TLocalActorId id) {
        auto& entry = Chunks_[id >> ChunkBits];
        TChunk* slots = entry.load(std::memory_order_acquire);
        if (!slots) {
            auto* fresh = new TChunk;
            if (entry.compare_exchange_strong(slots, fresh, std::memory_order_acq_rel, std::memory_order_acquire)) {
                slots = fresh;
            } else {
                delete fresh;
            }
        }
        return slots->Slots[id & (ChunkSize - 1)];
    }

    // A slot whose token the caller holds, for a new actor
    std::pair<TLocalActorId, TSlot*> TakeSlot() {
        {
            std::lock_guard guard(FreeLock_);
            if (!FreeIds_.empty()) {
                const TLocalActorId id = FreeIds_.back();
                TSlot& slot = Slot(id);
                uint32_t idle = 0;
                if (slot.State.compare_exchange_strong(idle, Owned, std::memory_order_acq_rel, std::memory_order_relaxed)) {
                    FreeIds_.pop_back();
                    return {id, &slot};
                }
                // Late mail of the previous actor holds the token for a moment: a fresh id now
            }
        }
        const uint64_t id = NextId_.fetch_add(1, std::memory_order_relaxed);
        if (id >= MaxActors) {
            throw std::length_error("TPoolActorSystem: all actor ids are in use");
        }
        TSlot& slot = FreshSlot(static_cast<TLocalActorId>(id));
        slot.State.store(Owned, std::memory_order_relaxed);
        MakeMailbox(slot);
        return {static_cast<TLocalActorId>(id), &slot};
    }

    // The slot of well-known `id`, whose token the caller holds then, for a new actor
    TSlot& TakeWellKnownSlot(TLocalActorId id) {
        if (id == 0 || id >= FirstDynamicActorId) {
            throw std::invalid_argument("TPoolActorSystem: a well-known id must be in [1, FirstDynamicActorId)");
        }
        {
            std::lock_guard guard(FreeLock_);
            if (WellKnown_[id]) {
                throw std::invalid_argument("TPoolActorSystem: well-known id " + std::to_string(id) + " is taken");
            }
            WellKnown_[id] = true;
        }
        TSlot& slot = FreshSlot(id);
        // Late mail of an earlier actor under this id may hold the token until its loop drops it
        uint32_t idle = 0;
        while (!slot.State.compare_exchange_weak(idle, Owned, std::memory_order_acq_rel, std::memory_order_relaxed)) {
            idle = 0;
            std::this_thread::yield();
        }
        slot.Cookie.store(WellKnownCookie, std::memory_order_relaxed);
        MakeMailbox(slot);
        return slot;
    }

    // The mailbox of a slot used for the first time, whose token the caller holds
    static void MakeMailbox(TSlot& slot) {
        if (!slot.Mailbox.load(std::memory_order_relaxed)) {
            // Release: a sender that finds the mailbox finds the token taken
            slot.Mailbox.store(new TGrowMailbox<TEnvelope>(MailboxCapacity), std::memory_order_release);
        }
    }

    void FreeId(TLocalActorId id) {
        std::lock_guard guard(FreeLock_);
        // Well-known ids are never handed out by Register
        if (id < FirstDynamicActorId) {
            WellKnown_[id] = false;
        } else {
            FreeIds_.push_back(id);
        }
    }

    // A message of Schedule, until its timer fires or Cancel takes it
    struct TTimer {
        TActorId Sender;
        TActorId Recipient;
        TMessageId MessageId;
        TBlob Blob;
    };

    unsigned AddTimer(TTimer timer) {
        std::lock_guard guard(TimerLock_);
        // Not 0, the id of an empty TEvent
        do {
            ++LastTimerId_;
        } while (LastTimerId_ == 0 || Timers_.contains(LastTimerId_));
        Timers_.emplace(LastTimerId_, std::move(timer));
        return LastTimerId_;
    }

    // The timer fires or is cancelled by taking it: the first to take it wins
    std::optional<TTimer> TakeTimer(unsigned id) {
        std::lock_guard guard(TimerLock_);
        auto node = Timers_.extract(id);
        if (!node) {
            return std::nullopt;
        }
        return std::move(node.mapped());
    }

    TPoolNode<TPoller>* Node(TNodeId id) const {
        return id < Nodes_.size() ? Nodes_[id].get() : nullptr;
    }

    // The node of `recipient`, or nullptr with a log line, as TActorSystem does
    TPoolNode<TPoller>* NodeOf(TActorId recipient) const {
        auto* node = Node(recipient.NodeId());
        if (!node) [[unlikely]] {
            LogNoNode(recipient);
        }
        return node;
    }

    // Out of line: the string would cost every remote send a larger stack frame
    [[gnu::noinline]] void LogNoNode(TActorId recipient) const {
        Log("Cannot send message to actor on different node: " + recipient.ToString());
    }

    void Log(const std::string& message) const {
        if (Logger_) {
            Logger_(message);
        }
    }

    // Wakes the loops of `mask` that sleep, after the pushes into their inboxes. Pairs with the park of
    // TLoopRuntime::Work: both sides change IdleMask_ with a read-modify-write, so one of them sees the other.
    void WakeLoops(uint64_t mask) {
        if (!mask) {
            return;
        }
        uint64_t idle = IdleMask_.fetch_and(~mask, std::memory_order_acq_rel) & mask;
        while (idle) {
            Loops_[std::countr_zero(idle)]->Notifier_.Notify();
            idle &= idle - 1;
        }
    }

    // Wakes one sleeping loop other than `self` to steal; a hint, so a plain load first. Not self:
    // a pass that a reader runs leaves its loop's idle bit set, and a notify to itself costs a poll round.
    void WakeThief(uint16_t self) {
        const uint64_t others = ~(uint64_t(1) << self);
        uint64_t idle = IdleMask_.load(std::memory_order_relaxed) & others;
        while (idle) {
            const uint64_t bit = idle & (~idle + 1);
            if (IdleMask_.fetch_and(~bit, std::memory_order_acq_rel) & bit) {
                Loops_[std::countr_zero(bit)]->Notifier_.Notify();
                return;
            }
            idle = IdleMask_.load(std::memory_order_relaxed) & others;
        }
    }

    /// One loop of the pool: what the handlers that run on it reach through their context.
    class TLoopRuntime final : public IActorRuntime {
    public:
        TLoopRuntime(TPoolActorSystem& system, TPoller& poller, uint16_t index)
            : IActorRuntime(&poller, system.NodeId_)
            , System_(system)
            , Index_(index)
            , Notifier_(poller)
            , Random_(0x9E3779B97F4A7C15ull * (index + 1))
            , Timer_(FireTimers())
            , Worker_(Work())
        { }

        using IActorRuntime::Send;
        void Send(TActorId sender, TActorId recipient, TMessageId messageId, TBlob blob) override {
            if (recipient.NodeId() != NodeId_) {
                SendRemote(TEnvelope{sender, recipient, messageId, std::move(blob)});
                return;
            }
            uint64_t wake = 0;
            Deliver(TEnvelope{sender, recipient, messageId, std::move(blob)}, wake);
            System_.WakeLoops(wake);
        }

        using IActorRuntime::Schedule;
        TEvent Schedule(TTime when, TActorId sender, TActorId recipient, TMessageId messageId, TBlob blob) override {
            const unsigned id = System_.AddTimer({sender, recipient, messageId, std::move(blob)});
            if (RunsHere()) {
                Arm(when, id);
            } else {
                // The timers of a loop change on its own thread
                System_.Pool_.Submit(Index_, ArmLater(this, when, id));
            }
            return {id, when};
        }

        void Cancel(TEvent event) override {
            System_.TakeTimer(event.first);
        }

        TActorId Register(IActor::TPtr actor) override {
            auto [id, slot] = System_.TakeSlot();
            return Start(id, *slot, std::move(actor));
        }

        TActorId RegisterWellKnown(TLocalActorId id, IActor::TPtr actor) {
            return Start(id, System_.TakeWellKnownSlot(id), std::move(actor));
        }

    private:
        // The new actor of `slot`, whose token the caller holds
        TActorId Start(TLocalActorId id, TSlot& slot, IActor::TPtr actor) {
            slot.Actor = std::move(actor);
            slot.Started = false;
            slot.LastLoop.store(Index_, std::memory_order_relaxed);
            System_.Alive_.fetch_add(1, std::memory_order_relaxed);
            const TActorId actorId{NodeId_, id, slot.Cookie.load(std::memory_order_relaxed)};
            // The first run calls AfterRegister. Through the inbox: no loop runs the actor before a
            // handler that registers it is back, as on TActorSystem, where it runs after that handler.
            uint64_t wake = 0;
            PushInbox(id, wake);
            System_.WakeLoops(wake);
            return actorId;
        }

        // The handler that Run runs on this loop has suspended: its actor keeps the token, and the
        // next message waits until the handler finishes, see Continue
        void AddPendingFuture(TLocalActorId id, TFuture<void>&& future) override {
            auto& handler = System_.Slot(id).Handler;
            assert(!handler.raw() && "an actor has one suspended handler at a time");
            handler = Continue(id, std::move(future));
        }

        // A handler wakes where it slept (see Resume), so this runs on its loop too
        TFuture<void> Continue(TLocalActorId id, TFuture<void> handler) {
            try {
                co_await handler;
            } catch (...) {
                Report("Receive");
            }
            // Its frame frees its context into the arena of this loop: on this thread
            handler = {};
            // Not to a queue that other loops steal from: the next run destroys this frame, so it
            // must not start before this coroutine has finished
            try {
                uint64_t wake = 0;
                PushInbox(id, wake);
                System_.WakeLoops(wake);
            } catch (...) {
                Fail();
            }
        }

        void Resume(THandle handle) override {
            if (RunsHere()) {
                // A handler of this loop answers: the asker has suspended here, its stack is gone
                handle.resume();
            } else {
                System_.Pool_.Post(Index_, handle);
            }
        }

        // Puts timer `id` in the queue of this loop. On its thread.
        void Arm(TTime when, unsigned id) {
            Due_.emplace(when, id);
            Poller->AddTimer(when, Timer_.raw());
        }

        static TFuture<void, TLazyDetachedPolicy> ArmLater(TLoopRuntime* self, TTime when, unsigned id) {
            try {
                self->Arm(when, id);
            } catch (...) {
                Fail();
            }
            co_return;
        }

        // Resumed by the poller of this loop when a timer of Arm is due
        TFuture<void> FireTimers() {
            while (true) {
                co_await std::suspend_always{};
                try {
                    const auto now = TClock::now();
                    while (!Due_.empty() && Due_.top().first <= now) {
                        const unsigned id = Due_.top().second;
                        Due_.pop();
                        if (auto timer = System_.TakeTimer(id)) {
                            Send(timer->Sender, timer->Recipient, timer->MessageId, std::move(timer->Blob));
                        }
                    }
                } catch (...) {
                    Fail();
                }
            }
        }

        // Puts an envelope for a local actor into its mailbox; a loop that has to be woken goes to `wake`
        void Deliver(TEnvelope&& envelope, uint64_t& wake) {
            const TActorId recipient = envelope.Recipient;
            TSlot* slot = System_.Find(recipient.ActorId());
            if (!slot) {
                return;
            }
            auto* mailbox = slot->Mailbox.load(std::memory_order_acquire);
            // The cookie is checked again when the message is taken: the slot may get a new actor in between
            if (!mailbox || slot->Cookie.load(std::memory_order_relaxed) != recipient.Cookie()) {
                return;
            }
            mailbox->Push(std::move(envelope));
            // The token goes to the sender that finds it free; it schedules the actor
            if (!(slot->State.fetch_or(Owned | Mail, std::memory_order_acq_rel) & Owned)) {
                Enqueue(recipient.ActorId(), *slot, wake);
            }
        }

        // Frames a blob for another node. A handler leaves the flush to the end of the pass.
        void SendRemote(TEnvelope&& envelope) {
            const TNodeId nodeId = envelope.Recipient.NodeId();
            auto* node = System_.NodeOf(envelope.Recipient);
            if (!node) {
                return;
            }
            const bool inPass = RunsHere();
            if (inPass || System_.Pool_.OnThisThread(Index_)) {
                node->Send(std::move(envelope));
                MarkDirty(nodeId, inPass);
            } else {
                node->Send(std::move(envelope));
                node->Drain();
            }
        }

        // Stream_ holds the lock of the node for the frame, and its Commit releases it: SendFar builds,
        // sizes and serializes the message under the lock (see TFrameLock)
        IOutputStream* RemoteStream(TActorId recipient) override {
            auto* node = System_.NodeOf(recipient);
            if (!node) {
                return nullptr;
            }
            // The next pass flushes the node
            const bool inPass = RunsHere();
            if (!inPass && !System_.Pool_.OnThisThread(Index_)) {
                Unsupported("a typed send to another node from another thread through Home() or a context "
                    "(TPoolActorSystem::Send<T> works from any thread)");
            }
            MarkDirty(recipient.NodeId(), inPass);
            Stream_.Begin(*node);
            return &Stream_;
        }

        // Not later: a handler outside a pass may suspend after the throw, and the writer of the node
        // on this loop would wait for the lock for ever
        void AbandonRemoteStream() override {
            Stream_.Release();
        }

        void DropLocalMessage(TActorId recipient) override {
            System_.Log("Local message cannot be sent to a remote actor: " + recipient.ToString());
        }

        // This loop only: the node gets a Drain at the end of the pass. A handler that resumed outside
        // a pass (after Sleep, Ask, I/O) gets one soon: the loop runs a pass when it polls next.
        void MarkDirty(TNodeId id, bool inPass) {
            if (!Dirty_[id]) {
                Dirty_[id] = 1;
                DirtyNodes_.push_back(id);
                if (!inPass) {
                    System_.WakeLoops(uint64_t(1) << Index_);
                }
            }
        }

        // This loop only, at the end of a pass: the writers of the nodes on this loop write at once
        void DrainNodes() {
            for (TNodeId id : DirtyNodes_) {
                Dirty_[id] = 0;
                System_.Nodes_[id]->Drain();
            }
            DirtyNodes_.clear();
        }

        // What a connection of this loop hands its envelopes to, see ReadInbound
        struct TInbound {
            // Never, as in TActorSystem::Serve and io2: actors may keep zero-copy blobs as long as they like,
            // and flow control is the application's (qdbd bounds the data in flight with its stream window)
            bool Full() const {
                return false;
            }

            // The work of the system, not of the connection: what it throws stops the process, as in Work
            void Deliver(TEnvelope&& envelope, size_t) {
                try {
                    Loop.Deliver(std::move(envelope), Wake);
                } catch (...) {
                    Fail();
                }
            }

            // One wake-up per loop for the envelopes of a read. This loop runs its own share at once: a notify
            // to itself costs a poll round and two syscalls, -60% for a 0 B ping with --threads 1 on the Mac
            // (26k vs 65k msg/s at --inflight 1). A pass that leaves work behind wakes the loop as usual.
            void Flush() {
                try {
                    const uint64_t self = uint64_t(1) << Loop.Index_;
                    const uint64_t wake = std::exchange(Wake, 0);
                    Loop.System_.WakeLoops(wake & ~self);
                    if ((wake & self) && Loop.Pass()) {
                        Loop.System_.WakeLoops(self);
                    }
                } catch (...) {
                    Fail();
                }
            }

            TLoopRuntime& Loop;
            uint64_t Wake = 0;
        };

        // The frame owns the socket: it outlives the frame of ReadInbound, which is destroyed first
        TFuture<void> Read(TSocket socket) {
            TInbound inbound{*this};
            co_await ReadInbound<TZeroCopyEnvelopeReaderV2>(socket, *Poller, NodeId_, System_.Factory_, System_.Logger_, inbound);
        }

        // True on the thread of this loop while it runs actors: a handler of this loop is the caller
        bool RunsHere() const {
            return Running_.load(std::memory_order_relaxed) == std::this_thread::get_id();
        }

        // The caller holds the token of `id`
        void Enqueue(TLocalActorId id, TSlot& slot, uint64_t& wake) {
            if (RunsHere()) {
                // Sent by a handler of this loop: the LIFO slot, its previous actor to the tail
                if (Lifo_) {
                    PushLocal(Lifo_);
                }
                Lifo_ = id;
            } else {
                System_.Loops_[slot.LastLoop.load(std::memory_order_relaxed)]->PushInbox(id, wake);
            }
        }

        // Any thread. The loop goes to `wake` unless the caller runs its pass.
        void PushInbox(TLocalActorId id, uint64_t& wake) {
            Inbox_.Push(TLocalActorId{id});
            if (!RunsHere()) {
                wake |= uint64_t(1) << Index_;
            }
        }

        // This loop only
        void PushLocal(TLocalActorId id) {
            if (!Local_.Push(id)) {
                Inbox_.Push(TLocalActorId{id});
                return;
            }
            if (Local_.Size() > 1) {
                System_.WakeThief(Index_);
            }
        }

        bool DrainInbox() {
            bool any = false;
            while (Local_.Size() < TRunQueue::Capacity) {
                auto id = Inbox_.Pop();
                if (!id) {
                    break;
                }
                Local_.Push(*id);
                any = true;
            }
            if (Local_.Size() > 1) {
                System_.WakeThief(Index_);
            }
            return any;
        }

        TLocalActorId Steal() {
            const size_t size = System_.Loops_.size();
            Random_ ^= Random_ << 13;
            Random_ ^= Random_ >> 7;
            Random_ ^= Random_ << 17;
            const size_t start = Random_ % size;
            for (size_t i = 0; i < size; ++i) {
                auto& victim = *System_.Loops_[(start + i) % size];
                if (&victim != this && victim.Local_.StealInto(Local_)) {
                    return Local_.Pop();
                }
            }
            return 0;
        }

        TLocalActorId Next() {
            if (Lifo_ && LifoRuns_ < MaxLifoRuns) {
                ++LifoRuns_;
                return std::exchange(Lifo_, 0);
            }
            LifoRuns_ = 0;
            if (auto id = Local_.Pop()) {
                return id;
            }
            if (Lifo_) {
                return std::exchange(Lifo_, 0);
            }
            if (DrainInbox()) {
                if (auto id = Local_.Pop()) {
                    return id;
                }
            }
            return Steal();
        }

        // Runs the actor of `id`, whose token this thread holds
        void Run(TLocalActorId id, TSlot& slot) {
            slot.LastLoop.store(Index_, std::memory_order_relaxed);
            // What ran after the last handler that suspended has finished, see Continue
            slot.Handler = {};
            auto* mailbox = slot.Mailbox.load(std::memory_order_relaxed);
            const TCookie cookie = slot.Cookie.load(std::memory_order_relaxed);
            const TActorId self{NodeId_, id, cookie};
            if (slot.Actor && !slot.Started) {
                slot.Started = true;
                Guarded("AfterRegister", [&] {
                    slot.Actor->AfterRegister(MakeContext(self, self));
                });
                if (slot.Handler.raw()) {
                    // It committed a handler that suspended: the messages wait for it, as on TActorSystem
                    return;
                }
            }
            // A message pushed from now on is popped below, or sets Mail and fails the release
            slot.State.fetch_and(~Mail, std::memory_order_acq_rel);
            for (uint32_t n = 0; n < MessagesPerRun; ++n) {
                auto envelope = mailbox->Pop();
                if (!envelope) {
                    if (Release(slot)) {
                        return;
                    }
                    continue;
                }
                if (!slot.Actor || envelope->Recipient.Cookie() != cookie) {
                    // For an actor that is gone: the blob dies here
                    continue;
                }
                if (envelope->MessageId == TPoison::MessageId) [[unlikely]] {
                    Shutdown(id, slot, self);
                    return;
                }
                Guarded("Receive", [&] {
                    slot.Actor->Receive(envelope->MessageId, std::move(envelope->Blob), MakeContext(envelope->Sender, self));
                });
                if (slot.Handler.raw()) {
                    // It suspended: the token stays with it
                    return;
                }
            }
            // The budget is spent: to the tail, with the token
            PushLocal(id);
        }

        // Gives the token back if no message came since the holder last cleared Mail
        static bool Release(TSlot& slot) {
            uint32_t owned = Owned;
            if (slot.State.compare_exchange_strong(owned, 0, std::memory_order_acq_rel, std::memory_order_acquire)) {
                return true;
            }
            slot.State.fetch_and(~Mail, std::memory_order_acq_rel);
            return false;
        }

        void Shutdown(TLocalActorId id, TSlot& slot, TActorId self) {
            Guarded("BeforeUnregister", [&] {
                slot.Actor->BeforeUnregister(MakeContext(self, self));
            });
            slot.Actor.reset();
            // Senders that still see the old cookie push mail that the next holder drops
            slot.Cookie.store(static_cast<TCookie>(self.Cookie() + 1), std::memory_order_relaxed);
            auto* mailbox = slot.Mailbox.load(std::memory_order_relaxed);
            do {
                while (mailbox->Pop()) { }
            } while (!Release(slot));
            System_.FreeId(id);
            // Last: once ActorsSize() counts the actor out, its id may be registered again
            System_.Alive_.fetch_sub(1, std::memory_order_acq_rel);
        }

        // Returns whether it spent the whole budget of the pass, so that more work may wait
        bool Pass() {
            Running_.store(std::this_thread::get_id(), std::memory_order_relaxed);
            DrainInbox();
            uint32_t runs = 0;
            for (; runs < RunsPerPass; ++runs) {
                const TLocalActorId id = Next();
                if (!id) {
                    break;
                }
                Run(id, System_.Slot(id));
            }
            DrainNodes();
            Running_.store(std::thread::id{}, std::memory_order_relaxed);
            return runs == RunsPerPass;
        }

        TFuture<void> Work() {
            // Woken on the loop's own thread: an eager coroutine must not be resumed elsewhere
            // from its first suspension (see TLoopThread::Post)
            co_await Poller->Yield();
            const uint64_t bit = uint64_t(1) << Index_;
            // A loop that stopped here would leave its actors without a word: stop the process
            try {
                while (true) {
                    if (Pass()) {
                        // Sockets and timers of this loop run between passes
                        co_await Poller->Yield();
                        continue;
                    }
                    System_.IdleMask_.fetch_or(bit, std::memory_order_acq_rel);
                    // Look again after announcing the sleep, see Wake
                    if (auto id = Inbox_.Pop()) {
                        Local_.Push(*id);
                        System_.IdleMask_.fetch_and(~bit, std::memory_order_acq_rel);
                        continue;
                    }
                    co_await Notifier_.Wait();
                    System_.IdleMask_.fetch_and(~bit, std::memory_order_acq_rel);
                }
            } catch (...) {
                Fail();
            }
        }

        TPoolActorSystem& System_;
        const uint16_t Index_;
        // The id of the loop's thread while it runs a pass, see RunsHere
        std::atomic<std::thread::id> Running_;
        TNotifier<TPoller> Notifier_;
        TGrowMailbox<TLocalActorId> Inbox_;
        TRunQueue Local_;
        TLocalActorId Lifo_ = 0;
        uint32_t LifoRuns_ = 0;
        uint64_t Random_;
        // The timers of Arm, earliest first
        std::priority_queue<std::pair<TTime, unsigned>, std::vector<std::pair<TTime, unsigned>>, std::greater<>> Due_;
        TFuture<void> Timer_;
        // This loop only: the frame being written by a handler, and the nodes to drain at the end of the pass
        typename TPoolNode<TPoller>::TFrames Stream_;
        std::vector<uint8_t> Dirty_;
        std::vector<TNodeId> DirtyNodes_;
        // The readers of the connections of this loop
        std::vector<TFuture<void>> Connections_;
        // Last: it starts in the constructor and is destroyed first
        TFuture<void> Worker_;

        friend class TPoolActorSystem;
    };

    // Loop 0. Connection k goes to loop k mod N.
    TFuture<void> Accept(TSocket listener) {
        size_t next = 0;
        while (true) {
            auto client = co_await listener.Accept();
            if (client) {
                client->SetNoDelay();
                // Fresh from accept, so no registration is left on this poller. Moved here, not in Adopt: a task
                // that a stopped loop never ran then closes the socket on that loop, which outlives its tasks.
                client->Reassign(&Pool_.Poller(next));
                Pool_.Submit(next, Adopt(*Loops_[next], std::move(*client)));
                next = (next + 1) % Loops_.size();
            } else if (!IsTransientAcceptError(client.error())) {
                Log("Accept failed: " + std::system_category().message(client.error()));
                co_await Pool_.Poller(0).Sleep(std::chrono::milliseconds(100));
            }
        }
    }

    // Reads an accepted socket on `loop`, whose poller it already has, and forgets the finished readers there
    static TFuture<void, TLazyDetachedPolicy> Adopt(TLoopRuntime& loop, TSocket socket) {
        std::erase_if(loop.Connections_, [](const auto& reader) {
            return reader.done();
        });
        loop.Connections_.push_back(loop.Read(std::move(socket)));
        co_return;
    }

    TLoopPool<TPoller>& Pool_;
    const TNodeId NodeId_;
    const std::function<void(const std::string&)> Logger_;
    // Set before the pool starts, read-only then
    std::vector<std::unique_ptr<TPoolNode<TPoller>>> Nodes_;
    const TMessagesFactory* Factory_ = nullptr;
    std::vector<std::unique_ptr<TLoopRuntime>> Loops_;
    // Read by every send, so next to the fields that are only read, not to those written below
    std::atomic<TChunk*> Chunks_[ChunkCount] = {};
    // Bit i: loop i sleeps or is about to
    std::atomic<uint64_t> IdleMask_ = 0;
    std::atomic<size_t> Alive_ = 0;
    std::atomic<uint64_t> NextId_ = FirstDynamicActorId;
    // Guards the ids that are free and the well-known ones that are taken
    std::mutex FreeLock_;
    std::vector<TLocalActorId> FreeIds_;
    std::bitset<FirstDynamicActorId> WellKnown_;
    std::mutex TimerLock_;
    std::unordered_map<unsigned, TTimer> Timers_;
    unsigned LastTimerId_ = 0;
    // Last: it accepts on loop 0 until the system is destroyed
    TFuture<void> Acceptor_;
};

} // namespace NActors
} // namespace NNet

#endif // _WIN32
