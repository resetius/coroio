#pragma once
#include <cassert>
#include <coroutine>
#include <cstdlib>
#include <exception>

#include "print_failure.hpp"

namespace NNet {

namespace NDetail {

// For the exception being handled in a detached coroutine that has no loop to report it to
[[noreturn]] inline void AbortDetached(const char* who) noexcept {
    PrintFailure(who, "a detached coroutine", std::current_exception());
    std::abort();
}

} // namespace NDetail

struct TVoidPromise;

/**
 * @brief Fire-and-forget coroutine handle.
 *
 * Cannot be `co_await`-ed. Self-destructs on completion (`final_suspend →
 * suspend_never`). An exception that leaves it is printed and aborts the process:
 * nobody waits for the task, and the program may not work without it. Catch the
 * errors it expects inside it, as below. A task of a `TLoopThread` or `TLoopPool`
 * goes through their `Submit` instead: its exception ends that loop.
 *
 * Use for detached tasks that outlive their caller — e.g. per-connection
 * handlers spawned inside an accept loop.
 *
 * @code
 * TVoidTask handle_client(TSocket sock) {
 *     char buf[4096]; ssize_t n;
 *     try {
 *         while ((n = co_await sock.ReadSome(buf, sizeof(buf))) > 0)
 *             co_await sock.WriteSome(buf, n);
 *     } catch (const std::system_error&) {
 *         // the peer reset the connection
 *     }
 * }
 * @endcode
 */
struct TVoidTask : std::coroutine_handle<TVoidPromise>
{
    using promise_type = TVoidPromise;
};

struct TVoidPromise
{
    TVoidTask get_return_object() { return { TVoidTask::from_promise(*this) }; }
    std::suspend_never initial_suspend() { return {}; }
    std::suspend_never final_suspend() noexcept { return {}; }
    void return_void() {}
    void unhandled_exception() noexcept {
        NDetail::AbortDetached("TVoidTask");
    }
};

template<typename PollerType>
struct TCurrentPoller {
    PollerType* Poller = nullptr;

    bool await_ready() const noexcept {
        return false;
    }

    template<typename TPromise>
        requires requires(TPromise& promise) { static_cast<PollerType*>(promise.Poller); }
    bool await_suspend(std::coroutine_handle<TPromise> handle) noexcept {
        Poller = static_cast<PollerType*>(handle.promise().Poller);
        return false;
    }

    PollerType& await_resume() const noexcept {
        assert(Poller);
        return *Poller;
    }
};

struct TVoidSuspendedPromise;

/**
 * @brief Like TVoidTask but suspends at final_suspend instead of self-destructing.
 *
 * Used internally where the caller needs to manually destroy the coroutine
 * after it completes. Not for general use — prefer TVoidTask or TFuture<void>.
 * An exception that leaves it aborts the process, as with TVoidTask.
 */
struct TVoidSuspendedTask : std::coroutine_handle<TVoidSuspendedPromise>
{
    using promise_type = TVoidSuspendedPromise;
};

struct TVoidSuspendedPromise
{
    TVoidSuspendedTask get_return_object() { return { TVoidSuspendedTask::from_promise(*this) }; }
    std::suspend_never initial_suspend() { return {}; }
    std::suspend_always final_suspend() noexcept { return {}; }
    void return_void() {}
    void unhandled_exception() noexcept {
        NDetail::AbortDetached("TVoidSuspendedTask");
    }
};

/**
 * @brief Awaitable that resumes immediately and yields this coroutine's own handle.
 *
 * `co_await Self{}` never actually suspends (`await_suspend` returns `false`),
 * but it captures the current coroutine handle via `await_suspend`. Used by
 * `Any()` to register the same coroutine as the continuation of multiple futures.
 *
 * @cond INTERNAL
 */
struct Self {
    bool await_ready() {
        return false;
    }

    bool await_suspend(std::coroutine_handle<> h) {
        H = h;
        return false;
    }

    auto await_resume() noexcept {
        return H;
    }

    std::coroutine_handle<> H;
};
/** @endcond */

} // namespace NNet
