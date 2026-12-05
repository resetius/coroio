#pragma once

#include "actor.hpp"
#include "envelope_reader.hpp"
#include "node.hpp"
#include "queue.hpp"

#include <coroio/accept_errors.hpp>
#include <coroio/sockutils.hpp>

#include <functional>
#include <stack>

#ifdef Yield
#undef Yield
#endif

namespace NNet {
namespace NActors {

struct TActorInternalState
{
    TCookie Cookie = 0;
    std::unique_ptr<TUnboundedVectorQueue<TEnvelope>> Mailbox;
    TFuture<void> Pending;
    IActor::TPtr Actor;

    struct TFlags {
        uint32_t IsReady : 1 = 0; // Is the actor exists in ReadyActors queue
    } Flags = {};
};

/**
 * @brief Single-threaded actor runtime.
 *
 * Manages actor registration, message delivery, timers, and (optionally)
 * distributed communication over TCP. All actors run on the single thread
 * that drives the poller — no locking is required inside handlers.
 *
 * **Local-only setup:**
 * @code
 * TLoop<TDefaultPoller> loop;
 * TActorSystem sys(&loop.Poller(), 1);
 * auto id = sys.Register(std::make_unique<MyActor>());
 * sys.Send<StartMsg>(id, id);
 * sys.Serve();
 * loop.Loop();
 * @endcode
 *
 * **Distributed setup** — call `AddNode` for each peer, then `Serve(socket)`:
 * @code
 * TActorSystem sys(&loop.Poller(), 1);
 * sys.AddNode(2, std::make_unique<TNode<TDefaultPoller>>(loop.Poller(), TAddress{"::", 9002}));
 * sys.Serve(std::move(listeningSocket));  // inbound + outbound coroutines
 * loop.Loop();
 * @endcode
 */
// final: the engine's own calls of Send (one per inbound envelope, one per delayed message)
// stay direct; without it they become virtual calls.
class TActorSystem final : public IActorRuntime
{
public:
    /**
     * @brief Constructs the actor system.
     *
     * @param poller  Poller used for timers and I/O. Must outlive this object.
     * @param nodeId  This node's identifier (default 1). Must be unique across
     *                all processes in a distributed cluster.
     */
    TActorSystem(TPollerBase* poller, TNodeId nodeId = 1, std::function<void(const std::string&)> logger = {})
        : IActorRuntime(poller, nodeId)
        , Logger_(std::move(logger))
    { }

    ~TActorSystem();

    TActorId Register(IActor::TPtr actor) override;

    /// See `NActors::FirstDynamicActorId`.
    static constexpr TLocalActorId FirstDynamicActorId = NActors::FirstDynamicActorId;
    /// See `NActors::WellKnownCookie`.
    static constexpr TCookie WellKnownCookie = NActors::WellKnownCookie;

    /**
     * @brief Registers an actor under a fixed local id in [1, FirstDynamicActorId).
     *
     * The resulting id is `TActorId{nodeId, id, WellKnownCookie}`, so other
     * nodes can address the actor without any discovery. The id must be free.
     */
    TActorId RegisterWellKnown(TLocalActorId id, IActor::TPtr actor);

    // The typed Send<T>, Schedule<T>, Ask<T>, and Sleep, CreateNotifier: see IActorRuntime.
    using IActorRuntime::Send;
    void Send(TActorId sender, TActorId recipient, TMessageId messageId, TBlob blob) override;

    using IActorRuntime::Schedule;
    TEvent Schedule(TTime when, TActorId sender, TActorId recipient, TMessageId messageId, TBlob blob) override;

    void Cancel(TEvent event) override;

    /**
     * @brief Wakes up the internal scheduler to process newly ready nodes.
     *
     * Called automatically after enqueuing a message to a remote node.
     * Not intended for direct use in application code.
     */
    void YieldNotify();

    /// Returns the number of currently registered (alive) actors.
    size_t ActorsSize() const;

    /**
     * @brief Registers a remote node for distributed message routing.
     *
     * Messages sent to an actor whose `NodeId()` equals `id` are serialized
     * and forwarded via this node's outbound buffer. Must be called before
     * `Serve(TSocket)` or `ServeOutbound()`.
     *
     * @param id   Node identifier matching the remote process's `nodeId`.
     * @param node Transport handle (e.g. `TNode<TDefaultPoller>`).
     */
    void AddNode(int id, std::unique_ptr<INode> node);

    /**
     * @brief Starts the actor system event loop for local actors only.
     *
     * Schedules background coroutines that call `ExecuteSync` and
     * `GcIterationSync` on every poller tick. Use when there are no remote
     * nodes. For distributed setups use `Serve(TSocket)` instead.
     */
    void Serve();

    /**
     * @brief Starts the actor system with inbound and outbound network serving.
     *
     * Calls `Serve()` for local processing, then launches:
     * - An inbound accept loop on `socket` for messages from remote nodes.
     * - One outbound coroutine per node registered via `AddNode()` to drain
     *   outbound message buffers.
     *
     * @param socket Bound, listening socket for inbound connections.
     */
    template<typename TSocket, typename TEnvelopeReader = TZeroCopyEnvelopeReader>
    void Serve(TSocket socket) {
        Serve();
        Handles.emplace_back(InboundServe<TSocket, TEnvelopeReader>(std::move(socket)));
        for (int i = 0; i < static_cast<int>(Nodes.size()); ++i) {
            if (Nodes[i].Node) {
                Handles.emplace_back(OutboundServe(i));
            }
        }
    }

    /**
     * @brief Starts the actor system with outbound network serving only.
     *
     * `Serve(TSocket)` without the accept loop, for a system whose inbound connections
     * are served elsewhere: `TThreadedInbound` reads them on an I/O thread and hands
     * their envelopes to `Send`.
     */
    void ServeOutbound() {
        Serve();
        for (int i = 0; i < static_cast<int>(Nodes.size()); ++i) {
            if (Nodes[i].Node) {
                Handles.emplace_back(OutboundServe(i));
            }
        }
    }

private:
    // Logs the exception that is being handled
    static void Report(const char* where);

    void GcIterationSync();
    void ExecuteSync();
    void DrainReadyNodes();
    void AddPendingFuture(TLocalActorId id, TFuture<void>&& future) override;
    // Waits for the suspended handler of `actorId`, then lets the actor take its next message
    TFuture<void> Continue(TLocalActorId actorId, TFuture<void> handler);
    IOutputStream* RemoteStream(TActorId recipient) override;
    void DropLocalMessage(TActorId recipient) override;

    // One thread: a handler of this system resumes the asker after the asker has suspended
    void Resume(THandle handle) override {
        handle.resume();
    }

    TVoidTask OutboundServe(int id) {
        Nodes[id].Node->StartConnect();
        while (true) {
            co_await SuspendExecution(id);
            auto& node = Nodes[id].Node;
            if (node) {
                node->Drain();
            } else {
                if (Logger_) Logger_("Node with id: " + std::to_string(id) + " is not registered");
            }
        }
    }

    // Suspends at the end instead of freeing itself: the destructor destroys Handles.
    template<typename TSocket, typename TEnvelopeReader>
    TVoidSuspendedTask InboundServe(TSocket socket) {
        while (true) {
            auto client = co_await socket.Accept();
            if (client) {
                client->SetNoDelay();
                InboundConnection<TSocket, TEnvelopeReader>(std::move(*client));
            } else if (!IsTransientAcceptError(client.error())) {
                if (Logger_) Logger_("Accept failed: " + std::system_category().message(client.error()));
                co_await Poller->Sleep(std::chrono::milliseconds(100));
            }
        }
    }

    template<typename TSocket, typename TEnvelopeReader>
    TVoidTask InboundConnection(TSocket socket) {
        static constexpr size_t ReadSize = 512 * 1024;
        static constexpr size_t InflightBytes = 16 * 1024 * 1024;
        static constexpr size_t MaxBytesBeforeYield = 2 * 1024 * 1024;
        TEnvelopeReader envelopeReader(InflightBytes, /*lowWatermark = */ 1024);
        uint64_t message = 0;

        // Set when the last batch stopped at MaxBytesBeforeYield: complete envelopes
        // may still be buffered, and a read would wait for bytes that may never come.
        bool mayHaveEnvelopes = false;

        try {
            while (true) {
                if (!mayHaveEnvelopes) {
                    auto buffer = envelopeReader.Acquire(ReadSize);
                    auto size = co_await socket.ReadSome(buffer.data(), buffer.size());
                    if (size < 0) {
                        continue;
                    }
                    if (size == 0) {
                        throw std::runtime_error("Socket closed");
                    }
                    envelopeReader.Commit(size);
                }

                //envelopeReader.PrintDebugInfo();

                size_t bytesProcessed = 0;
                mayHaveEnvelopes = false;
                while (auto envelope = envelopeReader.Pop()) {
                    if (envelope->Recipient.NodeId() != NodeId_) [[unlikely]] {
                        if (Logger_) Logger_("Received message for different node: " + envelope->Recipient.ToString());
                        continue;
                    }

                    bytesProcessed += envelope->Blob.Size + sizeof(THeader);
                    Send(envelope->Sender, envelope->Recipient, envelope->MessageId, std::move(envelope->Blob));
                    if (bytesProcessed >= MaxBytesBeforeYield) {
                        mayHaveEnvelopes = true;
                        break;
                    }
                }

                co_await Poller->Yield();
            }
        } catch (const std::exception& e) {
            if (Logger_) Logger_(std::string("Error in InboundConnection: ") + e.what());
        }
    }

    void ShutdownActor(TLocalActorId actorId) {
        if (actorId < Actors.size()) {
            if (auto* actor = Actors[actorId].Actor.get()) {
                TActorId self{NodeId_, actorId, Actors[actorId].Cookie};
                try {
                    actor->BeforeUnregister(MakeContext(self, self));
                } catch (...) {
                    Report("BeforeUnregister");
                }
            }
            AliveActors--;
            Actors[actorId] = {};
            if (actorId >= FirstDynamicActorId) {
                FreeActorIds.push(actorId);
            }
        }
    }

    TFuture<void> SuspendExecution(int nodeId) {
        Nodes[nodeId].Pending = co_await Self();
        co_await std::suspend_always();
        Nodes[nodeId].Pending = {};
        co_return;
    }

    TUnboundedVectorQueue<TLocalActorId> ReadyActors;
    std::vector<TActorInternalState> Actors;
    int AliveActors = 0;

    std::vector<TFuture<void>> CleanupMessages;
    std::stack<TLocalActorId, std::vector<TLocalActorId>> FreeActorIds;

    TActorId Emplace(TLocalActorId id, TCookie cookie, IActor::TPtr actor);

    TLocalActorId NextActorId_ = FirstDynamicActorId;
    TCookie NextCookie_ = 1;
    THandle YieldCoroutine_{};
    THandle ScheduleCoroutine_{};
    bool IsYielding_ = true;
    std::function<void(const std::string&)> Logger_;

    struct TNodeState {
        std::unique_ptr<INode> Node;
        THandle Pending;
        struct TFlags {
            uint32_t IsReady : 1 = 0;
        } Flags = {};
    };
    /// Queues the node for a flush and wakes the loop up; the flush runs on a later pass of the loop.
    // Forced inline: g++ 15 keeps it out of line otherwise, 2 more instructions per remote send.
    [[gnu::always_inline]] inline void ScheduleFlush(TNodeId nodeId, TNodeState& state);
    std::vector<TNodeState> Nodes;
    TUnboundedVectorQueue<TNodeId> ReadyNodes;

    struct TDelayed {
        TTime When;
        unsigned TimerId = 0;
        bool valid = true;
        TActorId Sender;
        TActorId Recipient;
        TMessageId MessageId;
        TBlob Blob;

        bool operator<(const TDelayed& other) const {
            return std::tie(When, TimerId, valid) > std::tie(other.When, other.TimerId, other.valid);
        }
    };

    std::priority_queue<TDelayed> DelayedMessages;

    std::vector<THandle> Handles;
};

} // namespace NActors
} // namespace NNet

