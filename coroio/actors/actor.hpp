#pragma once

#include <assert.h>
#include <atomic>
#include <cstdint>
#include <memory>
#include <new>
#include <coroio/arena.hpp>
#include <coroio/corochain.hpp>
#include <coroio/notifier.hpp>
#include <coroio/poller.hpp>
#include "messages.hpp"
#include "actorid.hpp"

/**
 * @file actor.hpp
 * @brief Actor system implementation with message passing and behavior support
 *
 * This file contains the core components of an actor-based concurrent system.
 * Actors are lightweight, isolated units of computation that communicate through
 * message passing. The system supports both synchronous and asynchronous message
 * handling, behavior switching, and coroutine-based actors.
 *
 * @section usage Basic Usage Examples
 *
 * @subsection simple_actor Simple Actor Example
 * @code
 * class MyActor : public IActor {
 * public:
 *     void Receive(TMessageId messageId, TBlob blob, TActorContext::TPtr ctx) override {
 *         if (messageId == MyMessage::MessageId) {
 *             auto message = DeserializeNear<MyMessage>(blob);
 *             // Process message and reply to the sender
 *             ctx->Send<ResponseMessage>(ctx->Sender(), message.value * 2);
 *         }
 *     }
 * };
 * @endcode
 *
 * @subsection coro_actor Coroutine Actor Example
 * @code
 * class MyCoroActor : public ICoroActor {
 * public:
 *     TFuture<void> CoReceive(TMessageId messageId, TBlob blob, TActorContext::TPtr ctx) override {
 *         if (messageId == MyMessage::MessageId) {
 *             auto message = DeserializeNear<MyMessage>(blob);
 *             auto sender = ctx->Sender();
 *
 *             // Async sleep — mailbox is paused until this handler finishes
 *             co_await ctx->Sleep(std::chrono::seconds(1));
 *
 *             // Request-reply: blocks this handler, not the event loop
 *             auto response = co_await ctx->Ask<ResponseMessage>(
 *                 someActor, QueryMessage{}
 *             );
 *
 *             ctx->Send<ResponseMessage>(sender, std::move(response));
 *         }
 *     }
 * };
 * @endcode
 *
 * @subsection behavior_actor Behavior-Based Actor Example
 * @code
 * class MyBehaviorActor : public IBehaviorActor,
 *                        public TBehavior<MyBehaviorActor, StartMessage, DataMessage> {
 * public:
 *     MyBehaviorActor() {
 *         Become(this); // Set initial behavior
 *     }
 *
 *     void Receive(StartMessage&& msg, TBlob blob, TActorContext::TPtr ctx) {
 *         // Handle start message
 *         state_ = State::Started;
 *     }
 *
 *     void Receive(DataMessage&& msg, TBlob blob, TActorContext::TPtr ctx) {
 *         // Handle data message
 *         processData(msg.data);
 *     }
 *
 *     void HandleUnknownMessage(TMessageId messageId, TBlob blob, TActorContext::TPtr ctx) {
 *         // Handle unknown messages
 *     }
 *
 * private:
 *     enum class State { Idle, Started };
 *     State state_ = State::Idle;
 * };
 * @endcode
 *
 * @subsection async_behavior Async Behavior Example
 * @code
 * class AsyncBehaviorActor : public IBehaviorActor,
 *                          public TBehavior<AsyncBehaviorActor, ProcessMessage> {
 * public:
 *     AsyncBehaviorActor() { Become(this); }
 *
 *     TFuture<void> Receive(ProcessMessage&& msg, TBlob blob, TActorContext::TPtr ctx) {
 *         // TFuture<void> return type triggers async dispatch automatically
 *         co_await ctx->Sleep(std::chrono::milliseconds(100));
 *
 *         auto result = co_await processAsync(msg.data);
 *         ctx->Send<ResultMessage>(ctx->Sender(), std::move(result));
 *     }
 *
 *     void HandleUnknownMessage(TMessageId messageId, TBlob blob, TActorContext::TPtr ctx) {
 *         // Handle unknown messages
 *     }
 * };
 * @endcode
 */

namespace NNet {
namespace NActors {

class IActorRuntime;
class IActor;

/**
 * @brief Message envelope containing routing and payload information
 *
 * TEnvelope wraps messages with sender/recipient information and
 * contains the serialized message data.
 */
class TEnvelope
{
public:
    TActorId Sender;        ///< Actor that sent the message
    TActorId Recipient;     ///< Actor that should receive the message
    TMessageId MessageId;   ///< Type identifier of the message
    TBlob Blob;            ///< Serialized message data
};

using TEvent = std::pair<unsigned, TTime>;

/**
 * @brief Context object providing actor communication and scheduling capabilities
 *
 * TActorContext is passed to actors during message dispatch. It provides
 * methods for sending messages, scheduling future messages, sleeping, and
 * performing request-response patterns.
 *
 * The context is valid only for the duration of the `Receive` / `CoReceive`
 * call chain. Capture `ctx->Sender()` / `ctx->Self()` by value if you need
 * them after the first `co_await`.
 *
 * @note `Sleep`, `Ask`, and any coroutine-based methods require `co_await`
 *       and are only meaningful inside `ICoroActor::CoReceive` or an async
 *       `TBehavior::Receive` (one returning `TFuture<void>`).
 */
class TActorContext
{
public:
    using TPtr = std::unique_ptr<TActorContext>;

    /** @brief Get the sender of the current message */
    TActorId Sender() const {
        return Sender_;
    }

    /** @brief Get this actor's ID */
    TActorId Self() const {
        return Self_;
    }

#ifndef _WIN32
    /// Creates a notifier bound to the poller of the loop the handler runs on, on its thread.
    std::unique_ptr<INotifier> CreateNotifier();
#endif

    /**
     * @brief Send a message to another actor
     * @param to Recipient actor ID
     * @param messageId Message type identifier
     * @param blob Serialized message data
     */
    void Send(TActorId to, TMessageId messageId, TBlob blob);

    /**
     * @brief Forward a message to another actor (preserves original sender)
     * @param to Recipient actor ID
     * @param messageId Message type identifier
     * @param blob Serialized message data
     */
    void Forward(TActorId to, TMessageId messageId, TBlob blob);

    /**
     * @brief Send a typed message to another actor (non-blocking)
     *
     * Constructs a `T` in-place from `args` and enqueues it to the recipient.
     * Returns immediately; delivery is deferred to the next event-loop iteration.
     *
     * @tparam T Message type; must have a `static TMessageId MessageId` member
     * @param to Recipient actor ID
     * @param args Constructor arguments forwarded to `T`
     *
     * @code
     * ctx->Send<Pong>(ctx->Sender(), 42);   // Pong{42} delivered to sender
     * @endcode
     */
    template<typename T, typename... Args>
    void Send(TActorId to, Args&&... args);

    /**
     * @brief Forward a typed message to another actor, preserving the original sender
     *
     * Like `Send<T>`, but the recipient sees `ctx->Sender()` equal to the
     * sender of the *current* message rather than this actor's ID. Useful for
     * routing/proxy actors that should not appear in the reply chain.
     *
     * @tparam T Message type; must have a `static TMessageId MessageId` member
     * @param to Recipient actor ID
     * @param args Constructor arguments forwarded to `T`
     */
    template<typename T, typename... Args>
    void Forward(TActorId to, Args&&... args);

    /**
     * @brief Send a message with an explicitly specified sender
     * @param from Actor ID that the recipient will see as `ctx->Sender()`
     * @param to Recipient actor ID
     * @param messageId Message type identifier
     * @param blob Serialized message data
     */
    void SendAs(TActorId from, TActorId to, TMessageId messageId, TBlob blob);

    /**
     * @brief Send a typed message with an explicitly specified sender
     *
     * Like `Send<T>`, but the recipient sees `ctx->Sender()` equal to `from`.
     *
     * @tparam T Message type; must have a `static TMessageId MessageId` member
     * @param from Actor ID that the recipient will see as `ctx->Sender()`
     * @param to Recipient actor ID
     * @param args Constructor arguments forwarded to `T`
     */
    template<typename T, typename... Args>
    void SendAs(TActorId from, TActorId to, Args&&... args);

    /**
     * @brief Schedule a message to be delivered at a specific time
     * @param when Time when the message should be delivered
     * @param sender Sender actor ID for the scheduled message
     * @param recipient Recipient actor ID
     * @param messageId Message type identifier
     * @param blob Serialized message data
     * @return Event handle that can be used to cancel the scheduled message
     */
    TEvent Schedule(TTime when, TActorId sender, TActorId recipient, TMessageId messageId, TBlob blob);

    /**
     * @brief Schedule a typed message to be delivered at a specific time
     * @tparam T Message type that has MessageId static member
     * @param when Time when the message should be delivered
     * @param sender Sender actor ID for the scheduled message
     * @param recipient Recipient actor ID
     * @param args args passed to the Message constructor
     * @return Event handle that can be used to cancel the scheduled message
     */
    template<typename T, typename... Args>
    TEvent Schedule(TTime when, TActorId sender, TActorId recipient, Args&&... args);

    /**
     * @brief Cancel a previously scheduled message
     * @param event Event handle returned by Schedule()
     */
    void Cancel(TEvent event);

    /**
     * @brief Registers a new actor in the same actor system
     * @param actor Actor to register (ownership transferred)
     * @return ID of the new actor; safe to Send to immediately
     */
    TActorId Register(std::unique_ptr<IActor> actor);

    /**
     * @brief Suspend the current handler until a specific time
     *
     * Must be `co_await`-ed inside `ICoroActor::CoReceive` or an async
     * `TBehavior::Receive`. The actor system continues processing other
     * actors while this handler is suspended.
     *
     * @param until Absolute time point to wake up at
     * @return Awaitable future that resumes at `until`
     */
    TFuture<void> Sleep(TTime until);

    /**
     * @brief Suspend the current handler for a duration
     *
     * Convenience overload for relative delays. Must be `co_await`-ed.
     *
     * @code
     * co_await ctx->Sleep(std::chrono::seconds(5));
     * @endcode
     *
     * @tparam Rep   Duration representation type
     * @tparam Period Duration period type
     * @param duration How long to sleep
     * @return Awaitable future that resumes after `duration`
     */
    template<typename Rep, typename Period>
    TFuture<void> Sleep(std::chrono::duration<Rep,Period> duration);

    /**
     * @brief Send a request and suspend until a reply of type `T` arrives
     *
     * Sends `question` to `recipient` and returns a future that resolves to the
     * first reply of type `T` sent back to this actor. Must be `co_await`-ed
     * inside `ICoroActor::CoReceive` or an async `TBehavior::Receive`.
     *
     * @code
     * auto reply = co_await ctx->Ask<Pong>(pingActor, Ping{});
     * @endcode
     *
     * @tparam T       Expected response message type
     * @tparam TQuestion Question message type
     * @param recipient Actor to send the question to
     * @param question  Message forwarded to the recipient
     * @return Awaitable future resolving to `T` when the reply arrives
     */
    template<typename T, typename TQuestion>
    TFuture<T> Ask(TActorId recipient, TQuestion&& question);

    /**
     * @brief Helper class for managing asynchronous operations in actors
     *
     * TAsync allows actors to start asynchronous operations that will
     * continue running even after the actor's Receive method returns.
     * This is essential for non-blocking actor implementations.
     */
    struct TAsync {
        TAsync(IActorRuntime* runtime, TLocalActorId actorId)
            : Runtime_(runtime)
            , ActorId_(actorId)
        { }

        void Commit(TFuture<void>&& future);

    private:
        TLocalActorId ActorId_;
        IActorRuntime* Runtime_;
    };

    /**
     * @brief Start an asynchronous operation context
     * @return TAsync helper for managing the async operation
     */
    TAsync StartAsync();

    static void* operator new(size_t) = delete;
    static void* operator new(size_t size, IActorRuntime* runtime);
    // Destroying: it reads Runtime, and a plain operator delete runs after the object's lifetime,
    // when g++ may have dropped the store of Runtime (-flifetime-dse): a crash under -O3.
    static void operator delete(TActorContext* self, std::destroying_delete_t);

private:
    TActorContext(TActorId sender, TActorId self, IActorRuntime* runtime)
        : Sender_(sender)
        , Self_(self)
        , Runtime(runtime)
    { }

    TActorId Sender_;              ///< Sender of the current message
    TActorId Self_;                ///< This actor's ID
    IActorRuntime* Runtime = nullptr;  ///< What the handler runs on

    friend class IActorRuntime;
    friend class TMockActorContext;
};

// A context is built and freed for every message: each field is a store per receive,
// and a destructor would run per receive too.
static_assert(sizeof(TActorContext) == 2 * sizeof(TActorId) + sizeof(void*));
static_assert(std::is_trivially_destructible_v<TActorContext>);

/**
 * @brief Mock actor context for testing purposes
 *
 * TMockActorContext provides a testable version of TActorContext
 * that can be constructed directly for unit testing actors.
 */
class TMockActorContext final : public TActorContext {
public:
    TMockActorContext(TActorId sender, TActorId self, IActorRuntime* runtime)
        : TActorContext(sender, self, runtime)
    { }
};

// It takes an arena cell of a TActorContext, and the destroying delete runs only ~TActorContext:
// no room for fields and no destructor of its own.
static_assert(sizeof(TMockActorContext) == sizeof(TActorContext));
static_assert(std::is_trivially_destructible_v<TMockActorContext>);

/**
 * @brief Base interface for all actors in the system
 *
 * IActor defines the basic contract that all actors must implement.
 * Actors receive messages through the Receive method and can respond
 * by sending messages back through the provided context.
 *
 * This is the synchronous version of actor interface - the Receive
 * method should complete quickly and not block on I/O operations.
 */
class IActor {
public:
    using TPtr = std::unique_ptr<IActor>;
    friend class TActorSystem;

    IActor() = default;
    virtual ~IActor() = default;

    /**
     * @brief Process an incoming message
     * @param messageId Type identifier of the message
     * @param blob Serialized message data
     * @param ctx Actor context for sending responses and accessing actor system
     *
     * This method should process the message quickly and not perform
     * blocking operations. For async operations, use
     * ICoroActor instead.
     */
    virtual void Receive(TMessageId messageId, TBlob blob, TActorContext::TPtr ctx) = 0;

    /**
     * @brief Called once right after the actor is registered in the system
     * @param ctx Context whose recipient is the actor itself; safe to Send/Schedule from here
     *
     * Default implementation does nothing.
     */
    virtual void AfterRegister(TActorContext::TPtr) { }

    /**
     * @brief Called once on PoisonPill, right before the actor is destroyed
     * @param ctx Context whose recipient is the actor itself
     *
     * Not called when the whole TActorSystem is destroyed. Default does nothing.
     */
    virtual void BeforeUnregister(TActorContext::TPtr) { }
};

/**
 * @brief Coroutine-based actor interface for asynchronous message processing
 *
 * Extends `IActor` so that `CoReceive` can `co_await` timers, `Ask`, or I/O
 * without blocking the event loop thread.
 *
 * **One async handler at a time.** When `CoReceive` returns a pending
 * `TFuture<void>`, the actor's mailbox is paused: no further messages are
 * dispatched until that future completes. This removes the need for internal
 * locking — state can be mutated freely inside the handler.
 *
 * @code
 * class Throttled : public ICoroActor {
 *     TFuture<void> CoReceive(TMessageId id, TBlob blob, TActorContext::TPtr ctx) override {
 *         auto msg = DeserializeNear<Work>(blob);
 *         co_await ctx->Sleep(std::chrono::milliseconds(50)); // next msg waits here
 *         process(msg);
 *     }
 * };
 * @endcode
 */
class ICoroActor : public IActor {
public:
    /**
     * @brief IActor bridge — invokes CoReceive and parks pending futures
     *
     * Called by the actor system. Not meant to be overridden; override
     * `CoReceive` instead.
     */
    void Receive(TMessageId messageId, TBlob blob, TActorContext::TPtr ctx) final;

    /**
     * @brief Asynchronous message handler (override in subclass)
     *
     * May freely use `co_await ctx->Sleep(...)`, `co_await ctx->Ask<T>(...)`,
     * or any other coroutine primitive. While this coroutine is suspended,
     * the actor's mailbox is paused — subsequent messages queue up and are
     * delivered only after this handler returns (i.e. its future completes).
     *
     * @param messageId Type identifier of the incoming message
     * @param blob      Serialized message payload
     * @param ctx       Actor context (valid for the duration of this handler)
     * @return Future that signals completion of message processing
     */
    virtual TFuture<void> CoReceive(TMessageId messageId, TBlob blob, TActorContext::TPtr ctx) = 0;
};

/**
 * @brief Base interface for actor behaviors
 *
 * IBehavior defines a pluggable message handling strategy that can be
 * switched at runtime. This allows actors to change their behavior
 * dynamically based on their current state or external conditions.
 */
class IBehavior {
public:
    virtual ~IBehavior() = default;

    /**
     * @brief Process an incoming message according to this behavior
     * @param messageId Type identifier of the message
     * @param blob Serialized message data
     * @param ctx Actor context for communication
     */
    virtual void Receive(TMessageId messageId, TBlob blob, TActorContext::TPtr ctx) = 0;
};

/**
 * @brief Template for type-safe behavior implementations
 * @tparam TBaseBehavior The concrete behavior class that inherits from this template
 * @tparam TMessages List of message types this behavior can handle
 *
 * TBehavior provides automatic message deserialization and type-safe
 * message handling. It supports both synchronous and asynchronous
 * message handlers, automatically detecting the return type.
 *
 * The handler return type determines dispatch mode automatically:
 * - `void`           → synchronous, called inline
 * - `TFuture<void>`  → asynchronous, mailbox pauses until the future completes
 *
 * Usage example:
 * @code
 * class MyBehavior : public TBehavior<MyBehavior, Ping, Upload> {
 * public:
 *     void Receive(Ping&& msg, TBlob, TActorContext::TPtr ctx) {
 *         ctx->Send<Pong>(ctx->Sender());          // synchronous reply
 *     }
 *
 *     TFuture<void> Receive(Upload&& msg, TBlob, TActorContext::TPtr ctx) {
 *         auto sender = ctx->Sender();
 *         co_await ctx->Sleep(std::chrono::seconds(1)); // async — mailbox pauses
 *         ctx->Send<UploadDone>(sender);
 *     }
 *
 *     void HandleUnknownMessage(TMessageId id, TBlob, TActorContext::TPtr) {}
 * };
 * @endcode
 */
template<typename TBaseBehavior, typename... TMessages>
class TBehavior : public IBehavior
{
public:
    /**
     * @brief Process incoming message with automatic type dispatch
     * @param messageId Type identifier of the message
     * @param blob Serialized message data
     * @param ctx Actor context for communication
     *
     * This method automatically deserializes the message and calls the
     * appropriate typed Receive method on the derived class.
     */
    void Receive(TMessageId messageId, TBlob blob, TActorContext::TPtr ctx) final {
        bool handled = (TryHandleMessage<TMessages>(
            messageId,
            blob,
            ctx
        ) || ...);

        if (!handled) {
            static_cast<TBaseBehavior*>(this)->HandleUnknownMessage(messageId, std::move(blob), std::move(ctx));
        }
    }

private:
    template<typename TMessage>
    bool TryHandleMessage(TMessageId messageId, TBlob& blob, TActorContext::TPtr& ctx) {
        if (TMessage::MessageId == messageId) {
            if (blob.Type == TBlob::PointerType::Near) {
                auto&& mes = DeserializeNear<TMessage>(blob);
                HandleMessage<TMessage>(
                    std::move(mes),
                    std::move(blob),
                    std::move(ctx)
                );
            } else if constexpr (is_local_message_v<TMessage>) {
                return false;
            } else {
                auto&& mes = DeserializeFar<TMessage>(blob);
                HandleMessage<TMessage>(
                    std::move(mes),
                    std::move(blob),
                    std::move(ctx)
                );
            }
            return true;
        }
        return false;
    }

    template<typename TMessage>
    void HandleMessage(TMessage&& message, TBlob blob, TActorContext::TPtr ctx)
    {
        using ReturnType = decltype(static_cast<TBaseBehavior*>(this)->Receive(
            std::declval<TMessage>(),
            std::declval<TBlob>(),
            std::declval<TActorContext::TPtr>()
        ));

        if constexpr (std::is_same_v<ReturnType, void>) {
            static_cast<TBaseBehavior*>(this)->Receive(
                std::move(message),
                std::move(blob),
                std::move(ctx)
            );
        } else {
            auto async = ctx->StartAsync();
            auto future = static_cast<TBaseBehavior*>(this)->Receive(
                std::move(message),
                std::move(blob),
                std::move(ctx)
            );
            if (!future.done()) {
                async.Commit(std::move(future));
            }
        }
    }
};

/**
 * @brief Actor that delegates message handling to a pluggable behavior
 *
 * Enables runtime behavior switching — useful for state machines and protocol
 * handlers. Most commonly the actor itself is the initial behavior (`Become(this)`),
 * but separate `TBehavior` objects can be stored as members and swapped in.
 *
 * Usage example:
 * @code
 * struct IdleBehavior;
 * struct ActiveBehavior;
 *
 * class Connection : public IBehaviorActor,
 *                    public TBehavior<Connection, Connect, Data, Disconnect> {
 * public:
 *     Connection() { Become(this); }
 *
 *     void Receive(Connect&&, TBlob, TActorContext::TPtr ctx) {
 *         connected_ = true;
 *         // next message will already use this actor as behavior (no switch needed)
 *     }
 *
 *     void Receive(Data&& msg, TBlob, TActorContext::TPtr ctx) {
 *         if (!connected_) return;
 *         process(msg.payload);
 *     }
 *
 *     void Receive(Disconnect&&, TBlob, TActorContext::TPtr) {
 *         connected_ = false;
 *     }
 *
 *     void HandleUnknownMessage(TMessageId, TBlob, TActorContext::TPtr) {}
 *
 * private:
 *     bool connected_ = false;
 * };
 * @endcode
 */
class IBehaviorActor : public IActor {
public:
    /**
     * @brief Switch to a new behavior
     *
     * The switch takes effect on the **next** incoming message. The behavior
     * pointer must remain valid for the lifetime of the actor — storing
     * behaviors as member variables is the typical pattern.
     *
     * @param behavior Non-owning pointer to the new behavior; must not be null
     */
    void Become(IBehavior* behavior) {
        CurrentBehavior_ = behavior;
    }

    /**
     * @brief Delegate message handling to the current behavior
     * @param messageId Type identifier of the message
     * @param blob Serialized message data
     * @param ctx Actor context for communication
     */
    void Receive(TMessageId messageId, TBlob blob, TActorContext::TPtr ctx) final {
        assert(CurrentBehavior_);
        CurrentBehavior_->Receive(messageId, std::move(blob), std::move(ctx));
    }

private:
    IBehavior* CurrentBehavior_ = nullptr;
};

enum class ESystemMessages : TMessageId {
    PoisonPill = 1,
    // The envelope readers drop a padded frame with this id, which is how TNode writes it
    Filler = FillerMessageId
};

/**
 * @brief System message that terminates the receiving actor.
 *
 * Sending `TPoison` to any actor removes it from the system. Its destructor
 * is called on the next GC cycle. The actor slot is then recycled with a
 * bumped cookie so stale messages cannot reach its successor.
 *
 * @code
 * ctx->Send<TPoison>(actorToKill);
 * @endcode
 */
struct TPoison {
    static constexpr TMessageId MessageId = static_cast<TMessageId>(ESystemMessages::PoisonPill);
};

template<typename T>
class TAskState
{
public:
    // Of Waiter: no asker suspended and no reply yet, or the reply came; otherwise the asker's frame.
    // Unscoped: the word holds a state or an address, and compares and stores need no casts.
    enum EWaiter : uintptr_t {
        Waiting = 0,
        Answered = 1,
    };

    // The reply may come on another thread before the asker suspends: of the two, the one that
    // comes second goes on, the asker without suspending or the reply by resuming the asker
    std::atomic<uintptr_t> Waiter = Waiting;
    // The runtime that Ask was called on: the asker resumes on its loop
    IActorRuntime* ResumeOn = nullptr;
    TMessageId MessageId = 0;
    TBlob Blob;
};

template<typename T>
class TAsk final : public IActor {
public:
    TAsk(const std::shared_ptr<TAskState<T>>& state)
        : State(state)
    { }

    void Receive(TMessageId messageId, TBlob blob, TActorContext::TPtr ctx) override;

private:
    std::shared_ptr<TAskState<T>> State;
};

/**
 * @brief What a handler runs on: `TActorSystem`, or one loop of an engine that has several.
 *
 * `TActorContext` reaches its engine only through this class. An engine implements the
 * blob-level virtual methods; the typed `Send<T>`, `Schedule<T>` and `Ask<T>` are written
 * here once on top of them. The poller and the arena of the contexts belong to the loop,
 * so `Sleep`, `CreateNotifier` and freeing a context need no virtual call.
 */
class IActorRuntime {
public:
    /// Low-level send with a pre-serialized blob. Prefer the typed `Send<T>` overload.
    virtual void Send(TActorId sender, TActorId recipient, TMessageId messageId, TBlob blob) = 0;

    /**
     * @brief Sends a typed message from `sender` to `recipient` (non-blocking).
     *
     * Routes automatically: local actors receive via their mailbox; remote
     * actors (different `NodeId`) are serialized and queued to the outbound
     * node buffer. Delivery happens on the next event-loop iteration.
     *
     * @tparam T Message type; must have `static TMessageId MessageId`. If it declares
     *           `using LocalMessage = ...;` it is never serialized for the wire and
     *           sending it to another node is dropped (logged).
     * @param sender    Actor ID that appears as `ctx->Sender()` in the handler.
     * @param recipient Destination actor ID.
     * @param args      Constructor arguments forwarded to `T`.
     */
    template<typename T, typename... Args>
    void Send(TActorId sender, TActorId recipient, Args&&... args) {
        if (recipient.NodeId() == NodeId_) {
            // One call into the engine, the virtual Send below: 2-3 instructions per message more than a
            // direct call with g++ 15; a second one (a virtual NodeId(), say) adds another indirect call.
            // g++ 15 inlines Send<T> into handlers; Apple clang 21 keeps it out of line, one copy per T.
            auto blob = SerializeNear<T>(PodAllocator, std::forward<Args>(args)...);
            Send(sender, recipient, T::MessageId, std::move(blob));
        } else {
            SendFar<T>(sender, recipient, std::forward<Args>(args)...);
        }
    }

    /// Low-level schedule with a pre-serialized blob. Prefer the typed `Schedule<T>` overload.
    virtual TEvent Schedule(TTime when, TActorId sender, TActorId recipient, TMessageId messageId, TBlob blob) = 0;

    /**
     * @brief Schedules a typed message to be delivered at `when`.
     *
     * @param when      Absolute time point for delivery.
     * @param sender    Actor ID for the scheduled message.
     * @param recipient Destination actor ID.
     * @param args      Constructor arguments forwarded to `T`.
     * @return Event handle — pass to `Cancel()` to abort before delivery.
     */
    template<typename T, typename... Args>
    TEvent Schedule(TTime when, TActorId sender, TActorId recipient, Args&&... args) {
        auto blob = SerializeNear<T>(PodAllocator, std::forward<Args>(args)...);
        return Schedule(when, sender, recipient, T::MessageId, std::move(blob));
    }

    /**
     * @brief Cancels a previously scheduled message.
     *
     * Safe to call even if the message has already been delivered.
     * @param event Handle returned by `Schedule()`.
     */
    virtual void Cancel(TEvent event) = 0;

    /**
     * @brief Registers an actor and returns its system-wide ID.
     *
     * Takes ownership of the actor. The returned `TActorId` is valid until
     * `TPoison` is delivered or the system is destroyed. Slots are reused
     * with a bumped cookie to prevent stale delivery.
     *
     * @param actor Unique pointer to the actor (ownership transferred).
     * @return Globally unique ID for this actor.
     */
    virtual TActorId Register(IActor::TPtr actor) = 0;

    /**
     * @brief Sends a request and returns an awaitable for the reply of type `T`.
     *
     * Registers a temporary one-shot actor that captures the reply and
     * self-destructs via `TPoison`. Must be `co_await`-ed inside
     * `ICoroActor::CoReceive` or an async `TBehavior::Receive`.
     *
     * The awaiting coroutine resumes on the loop of this runtime, for a handler the loop it
     * runs on. A coroutine that awaits it on another thread moves to that loop, so it must
     * have been started lazily (see `TLoopThread::Post`).
     *
     * @tparam T         Expected reply message type.
     * @tparam TQuestion Request message type.
     * @param recepient  Actor to send the question to.
     * @param message    Request message forwarded to `Send`.
     * @return Awaitable that resolves to `T` when the reply arrives.
     *
     * @code
     * auto reply = co_await sys.Ask<Pong>(pingActor, Ping{});
     * @endcode
     */
    template<typename T, typename TQuestion>
    auto Ask(TActorId recepient, TQuestion&& message) {
        class TAskAwaiter
        {
        public:
            TAskAwaiter(const std::shared_ptr<TAskState<T>>& state)
                : State(state)
            { }

            bool await_ready() const noexcept {
                return false;
            }

            bool await_suspend(THandle h) {
                uintptr_t waiting = TAskState<T>::Waiting;
                // Fails if the reply has come: the asker goes on without suspending
                return State->Waiter.compare_exchange_strong(waiting, reinterpret_cast<uintptr_t>(h.address()),
                    std::memory_order_acq_rel, std::memory_order_acquire);
            }

            T await_resume() {
                if (T::MessageId != State->MessageId) {
                    throw std::runtime_error("MessageId mismatch in Ask awaiter");
                }

                return DeserializeNear<T>(State->Blob);
            }

        private:
            std::shared_ptr<TAskState<T>> State;
        };

        auto state = std::make_shared<TAskState<T>>();
        state->ResumeOn = this;
        auto askActor = std::make_unique<TAsk<T>>(state);
        auto actorId = Register(std::move(askActor));
        Send(actorId, recepient, TQuestion::MessageId, SerializeNear<TQuestion>(PodAllocator, std::forward<TQuestion>(message)));
        return TAskAwaiter{state};
    }

    /// Suspends the current coroutine until `until`. Delegates to the poller.
    auto Sleep(TTime until) {
        return Poller->Sleep(until);
    }

    /// Suspends the current coroutine for `duration`. Delegates to the poller.
    template<typename Rep, typename Period>
    auto Sleep(std::chrono::duration<Rep,Period> duration) {
        return Poller->Sleep(duration);
    }

#ifndef _WIN32
    /// Creates a notifier on the poller thread. The poller must outlive it.
    std::unique_ptr<INotifier> CreateNotifier();
#endif

protected:
    IActorRuntime(TPollerBase* poller, TNodeId nodeId)
        : Poller(poller)
        , NodeId_(nodeId)
    { }

    ~IActorRuntime() = default;

    /// The context of a handler that runs here. Inline: called for every message, so out of
    /// line it would add a function call to every receive.
    TActorContext::TPtr MakeContext(TActorId sender, TActorId self) {
        return TActorContext::TPtr(new (this) TActorContext(sender, self, this));
    }

    // Fields, not virtual getters: every typed send compares NodeId_, and a virtual NodeId() would add
    // an indirect call to it (one costs 2-3 instructions per message with g++ 15, see Send<T>);
    // Sleep and CreateNotifier reach the poller of the loop without a call into the engine.
    TPollerBase* Poller;
    TNodeId NodeId_;

private:
    // Out of line on purpose: inlined into handlers, the remote branch costs every local send
    // 11-18 instructions with g++ 15 and up to 9 with clang 22 (more callee-saved registers).
    template<typename T, typename... Args>
    [[gnu::noinline]] void SendFar(TActorId sender, TActorId recipient, Args&&... args) {
        if constexpr (is_local_message_v<T>) {
            DropLocalMessage(recipient);
        } else if (auto* stream = RemoteStream(recipient)) {
            try {
                SerializeFarInplace<T>(*stream, sender, recipient, std::forward<Args>(args)...);
            } catch (...) {
                // Off the normal path: a stream that holds a lock gives it back before the throw goes on
                AbandonRemoteStream();
                throw;
            }
        }
    }

    /// Pauses the mailbox of `actorId` until `future` completes.
    virtual void AddPendingFuture(TLocalActorId actorId, TFuture<void>&& future) = 0;
    /// The outbound stream of the node of a remote `recipient`, for one frame, with the flush
    /// of the node scheduled; nullptr (logged) if there is no such node. The flush runs on a later
    /// pass of the loop, so after the caller has written its frame: never inline or from another thread.
    // One hook per remote send on purpose: a second one after the write costs 8-18 instructions
    // per send, a callback that writes the frame 18-23 (about 3% of an empty ping on the rpi5).
    virtual IOutputStream* RemoteStream(TActorId recipient) = 0;
    /// The frame of the last `RemoteStream` threw before its `Commit`: the stream gives back what it
    /// holds. The single-thread engine holds nothing; the frame stays uncommitted.
    virtual void AbandonRemoteStream() { }
    /// A `LocalMessage` type was sent to a remote `recipient`.
    virtual void DropLocalMessage(TActorId recipient) = 0;
    /// Resumes `handle`, which suspended on the loop of this runtime, on that loop. Any thread.
    virtual void Resume(THandle handle) = 0;

    // TODO: rewrite
    struct TPodAllocator {
        void* Acquire(size_t size) {
            return ::operator new(size);
        }

        void Release(void* ptr) {
            ::operator delete(ptr);
        }
    };

    // A field, so that a context is allocated and freed inline, once per message each:
    // freeing it through a virtual call costs 5 instructions per message with g++ 15. In the base
    // class it outlives the engine's members, whose suspended handlers free their contexts into it.
    TArenaAllocator<TActorContext> ContextAllocator;
    TPodAllocator PodAllocator;

    friend class TActorContext;
    template<typename T>
    friend class TAsk;
};

template<typename T>
void TAsk<T>::Receive(TMessageId messageId, TBlob blob, TActorContext::TPtr ctx) {
    // A second reply is dropped: the asker may be reading the first. Only this actor writes Answered.
    if (State->Waiter.load(std::memory_order_relaxed) == TAskState<T>::Answered) {
        return;
    }
    State->MessageId = messageId;
    State->Blob = std::move(blob);
    const uintptr_t waiter = State->Waiter.exchange(TAskState<T>::Answered, std::memory_order_acq_rel);
    if (waiter != TAskState<T>::Waiting) {
        State->ResumeOn->Resume(THandle::from_address(reinterpret_cast<void*>(waiter)));
    }
    ctx->Send<TPoison>(ctx->Self());
}

inline TFuture<void> TActorContext::Sleep(TTime until) {
    co_return co_await Runtime->Sleep(until);
}

template<typename Rep, typename Period>
inline TFuture<void> TActorContext::Sleep(std::chrono::duration<Rep,Period> duration) {
    co_return co_await Runtime->Sleep(duration);
}

template<typename T, typename TQuestion>
inline TFuture<T> TActorContext::Ask(TActorId recipient, TQuestion&& question) {
    co_return co_await Runtime->Ask<T>(recipient, std::forward<TQuestion>(question));
}

template<typename T, typename... Args>
inline void TActorContext::Send(TActorId to, Args&&... args) {
    Runtime->Send<T>(Self(), to, std::forward<Args>(args)...);
}
template<typename T, typename... Args>
inline void TActorContext::Forward(TActorId to, Args&&... args) {
    Runtime->Send<T>(Sender(), to, std::forward<Args>(args)...);
}

template<typename T, typename... Args>
inline void TActorContext::SendAs(TActorId from, TActorId to, Args&&... args) {
    Runtime->Send<T>(from, to, std::forward<Args>(args)...);
}

template<typename T, typename... Args>
inline TEvent TActorContext::Schedule(TTime when, TActorId sender, TActorId recipient, Args&&... args) {
    return Runtime->Schedule<T>(when, sender, recipient, std::forward<Args>(args)...);
}

// Inline and not virtual, both of them: see IActorRuntime::ContextAllocator.
inline void* TActorContext::operator new(size_t size, IActorRuntime* runtime) {
    // The cell fits a TActorContext only: a derived class with fields would overflow it.
    assert(size == sizeof(TActorContext));
    return runtime->ContextAllocator.Allocate();
}

inline void TActorContext::operator delete(TActorContext* self, std::destroying_delete_t) {
    auto* runtime = self->Runtime;
    self->~TActorContext();
    runtime->ContextAllocator.Deallocate(self);
}

} // namespace NActors
} // namespace NNet
