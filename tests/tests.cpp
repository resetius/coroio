#include <algorithm>
#include <limits>
#include <atomic>
#include <barrier>
#include <thread>
#include <chrono>
#include <array>
#include <deque>
#include <list>
#include <exception>
#include <sstream>
#include <stddef.h>
#include <signal.h>

#include <coroio/all.hpp>
#include <coroio/ws/utils.hpp>
#include <coroio/dns/resolver.hpp>
#include <coroio/completions.hpp>
#include <coroio/http/httpd.hpp>

#ifndef _WIN32
#include <sys/resource.h>
#else
#include <fcntl.h> // for _O_BINARY
#endif

#if defined(__SANITIZE_ADDRESS__) && defined(__linux__)
#include <sanitizer/lsan_interface.h>
#endif

#include <unordered_set>

#include "testlib.h"

#include "server.crt"
#include "server.key"

namespace {

static uint32_t rand_(uint32_t* seed) {
    *seed ^= *seed << 13;
    *seed ^= *seed >> 17;
    *seed ^= *seed << 5;
    return *seed;
}

#ifdef _WIN32
constexpr int ConnRefused = WSAECONNREFUSED;
#else
constexpr int ConnRefused = ECONNREFUSED;
#endif

} // namespace

using namespace NNet;

static constexpr std::chrono::milliseconds maxDiration(10000);

void test_timespec() {
    auto t1 =  std::chrono::seconds(4);
    auto t2 =  std::chrono::seconds(10);
    auto ts = GetTimespec(TTime(t1), TTime(t2), maxDiration);
    ASSERT_EQ(ts.tv_sec, 6);
    ASSERT_EQ(ts.tv_nsec, 0);

    auto t3 =  std::chrono::milliseconds(10001);
    ts = GetTimespec(TTime(t1), TTime(t3), maxDiration);
    ASSERT_EQ(ts.tv_sec, 6);
    ASSERT_EQ(ts.tv_nsec, 1000*1000);

    auto t4 = std::chrono::minutes(10000);
    ts = GetTimespec(TTime(t1), TTime(t4), maxDiration);
    ASSERT_EQ(ts.tv_sec, 10);
    ASSERT_EQ(ts.tv_nsec, 0);
}

void test_addr() {
    int port = GetFreePort();
    TAddress address("127.0.0.1", port);
    auto low = std::get<sockaddr_in>(address.Addr());
    ASSERT_TRUE(low.sin_port == ntohs(port));
    ASSERT_TRUE(low.sin_family == AF_INET);

    unsigned int value = ntohl((127<<24)|(0<<16)|(0<<8)|1);
    ASSERT_TRUE(memcmp(&low.sin_addr, &value, 4) == 0);
}

void test_addr6() {
    int port = GetFreePort();
    TAddress address("::1", port);
    auto low = std::get<sockaddr_in6>(address.Addr());
    ASSERT_TRUE(low.sin6_port == ntohs(port));
    ASSERT_TRUE(low.sin6_family == AF_INET6);
}

void test_bad_addr() {
    int port = GetFreePort();
    int flag = 0;
    try {
        TAddress address("wtf", port);
    } catch (const std::exception& ex) {
        flag = 1;
    }
    ASSERT_EQ(flag, 1);
}

template<typename TPoller>
void test_listen() {
    int port = GetFreePort();
    TLoop<TPoller> loop;
    TAddress address("127.0.0.1", port);
    TSocket socket(loop.Poller(), address.Domain());
    socket.Bind(address);
    socket.Listen();
}

// A socket moved to another poller (as threaded_echo does with accepted sockets) closes there
template<typename TPoller>
void test_reassign_moves_the_socket() {
    TLoop<TPoller> first;
    TLoop<TPoller> second;
    typename TPoller::TSocket socket(first.Poller(), AF_INET);
    socket.Reassign(&second.Poller());
    ASSERT_EQ(socket.Poller(), static_cast<TPollerBase*>(&second.Poller()));
}

template<typename TPoller>
void test_accept() {
    int port = GetFreePort();
    using TLoop = TLoop<TPoller>;
    using TSocket = typename TPoller::TSocket;
    TLoop loop;
    TAddress addr{"127.0.0.1", port};
    TSocket socket(loop.Poller(), addr.Domain());
    TSocket clientSocket{};
    socket.Bind(addr);
    socket.Listen();

    TFuture<void> h1 = [](TPoller& poller, int port) -> TFuture<void>
    {
        try {
            TAddress addr{"127.0.0.1", port};
            TSocket client(poller, addr.Domain());
            co_await client.Connect(addr);
        } catch (const std::exception& ex) {
            std::cerr << "Error on connect: " << ex.what() << std::endl;
        }
        co_return;
    }(loop.Poller(), port);

    TFuture<void> h2 = [](TSocket* socket, TSocket* clientSocket) -> TFuture<void>
    {
        try {
            *clientSocket = std::move((co_await socket->Accept()).value());
        } catch (const std::exception& ex) {
            std::cerr << "Error on accept: " << ex.what() << std::endl;
        }
        co_return;
    }(&socket, &clientSocket);

    while (!(h1.done() && h2.done())) {
        loop.Step();
    }

    in_addr addr1 = std::get<sockaddr_in>(clientSocket.RemoteAddr()->Addr()).sin_addr;
    in_addr addr2 = std::get<sockaddr_in>(socket.LocalAddr()->Addr()).sin_addr;
    ASSERT_EQ(0, memcmp(&addr1, &addr2, 4));
}

#ifndef _WIN32
template<typename TPoller>
void test_cloexec() {
    int port = GetFreePort();
    using TLoop = TLoop<TPoller>;
    using TSocket = typename TPoller::TSocket;
    TLoop loop;
    TAddress addr{"127.0.0.1", port};
    TSocket socket(loop.Poller(), addr.Domain());
    TSocket client(loop.Poller(), addr.Domain());
    TSocket accepted{};
    socket.Bind(addr);
    socket.Listen();

    TFuture<void> h1 = [](TSocket* client, TAddress addr) -> TFuture<void>
    {
        try {
            co_await client->Connect(addr);
        } catch (const std::exception& ex) {
            std::cerr << "Error on connect: " << ex.what() << std::endl;
        }
        co_return;
    }(&client, addr);

    TFuture<void> h2 = [](TSocket* socket, TSocket* accepted) -> TFuture<void>
    {
        try {
            *accepted = std::move((co_await socket->Accept()).value());
        } catch (const std::exception& ex) {
            std::cerr << "Error on accept: " << ex.what() << std::endl;
        }
        co_return;
    }(&socket, &accepted);

    while (!(h1.done() && h2.done())) {
        loop.Step();
    }

    for (int fd : {socket.Fd(), client.Fd(), accepted.Fd()}) {
        int flags = fcntl(fd, F_GETFD);
        ASSERT_TRUE(flags >= 0);
        ASSERT_TRUE(flags & FD_CLOEXEC);
    }
}
#endif

template<typename TPoller>
void test_write_after_connect() {
    using TLoop = TLoop<TPoller>;
    using TSocket = typename TPoller::TSocket;
    int port = GetFreePort();
    TLoop loop;
    TAddress addr{"127.0.0.1", port};
    TSocket socket(loop.Poller(), addr.Domain());
    socket.Bind(addr);
    socket.Listen();
    char send_buf[128] = "Hello";
    char rcv_buf[256] = {0};

    TFuture<void> h1 = [](TPoller& poller, char* buf, int size, int port) -> TFuture<void>
    {
        try {
            TAddress addr{"127.0.0.1", port};
            TSocket client(poller, addr.Domain());
            co_await client.Connect(addr);
            co_await client.WriteSome(buf, size);
        } catch (const std::exception& ex) {
            std::cerr << "Error1: " << ex.what() << "\n";
        }
        co_return;
    }(loop.Poller(), send_buf, sizeof(send_buf), port);

    TFuture<void> h2 = [](TSocket* socket, char* buf, int size) -> TFuture<void>
    {
        try {
            TSocket clientSocket = std::move((co_await socket->Accept()).value());
            co_await clientSocket.ReadSome(buf, size);
        } catch (const std::exception& ex) {
            std::cerr << "Error2: " << ex.what() << "\n";
        }
        co_return;
    }(&socket, rcv_buf, sizeof(rcv_buf));

    while (!(h1.done() && h2.done())) {
        loop.Step();
    }

    ASSERT_TRUE(memcmp(&send_buf, &rcv_buf, sizeof(send_buf))==0);
}

template<typename TPoller>
void test_write_after_accept() {
    using TLoop = TLoop<TPoller>;
    using TSocket = typename TPoller::TSocket;
    int port = GetFreePort();
    TLoop loop;
    TAddress addr{"127.0.0.1", port};
    TSocket socket(loop.Poller(), addr.Domain());
    socket.Bind(addr);
    socket.Listen();
    char send_buf[128] = "Hello";
    char rcv_buf[256] = {0};

    TFuture<void> h1 = [](TPoller& poller, char* buf, int size, int port) -> TFuture<void>
    {
        try {
            TAddress addr{"127.0.0.1", port};
            TSocket client(poller, addr.Domain());
            co_await client.Connect(addr);
            co_await client.ReadSome(buf, size);
        } catch (const std::exception& ex) {
            std::cerr << "Error1: " << ex.what() << "\n";
        }
        co_return;
    }(loop.Poller(), rcv_buf, sizeof(rcv_buf), port);

    TFuture<void> h2 = [](TSocket* socket, char* buf, int size) -> TFuture<void>
    {
        try {
            TSocket clientSocket = std::move((co_await socket->Accept()).value());
            auto s = co_await clientSocket.WriteSome(buf, size);
        } catch (const std::exception& ex) {
            std::cerr << "Error2: " << ex.what() << "\n";
        }
        co_return;
    }(&socket, send_buf, sizeof(send_buf));

    while (!(h1.done() && h2.done())) {
        loop.Step();
    }

    ASSERT_TRUE(memcmp(&send_buf, &rcv_buf, sizeof(send_buf))==0);
}

template<typename TPoller>
void test_read_write_same_socket() {
    using TLoop = TLoop<TPoller>;
    using TSocket = typename TPoller::TSocket;
    int port = GetFreePort();
    TLoop loop;
    TAddress saddr{"127.0.0.1", port};
    TSocket socket(loop.Poller(), saddr.Domain());
    socket.Bind(saddr);
    socket.Listen();
    char buf1[128] = {0};
    char buf2[128] = {0};

    TAddress caddr{"127.0.0.1", port};
    TSocket client(loop.Poller(), caddr.Domain());

    TFuture<void> h1 = [](TSocket& client, TAddress& caddr) -> TFuture<void>
    {
        co_await client.Connect(caddr);
        co_return;
    }(client, caddr);

    TFuture<void> h2 = [](TSocket* socket, char* buf, int size) -> TFuture<void>
    {
        TSocket clientSocket = std::move((co_await socket->Accept()).value());
        char b[128] = "Hello from server";
        co_await clientSocket.WriteSomeYield(b, sizeof(b));
        co_await clientSocket.ReadSomeYield(buf, size);
        co_return;
    }(&socket, buf1, sizeof(buf1));

    while (!h1.done()) {
        loop.Step();
    }

    TFuture<void> h3 = [](TSocket& client) -> TFuture<void>
    {
        char b[128] = "Hello from client";
        co_await client.WriteSomeYield(b, sizeof(b));
        co_return;
    }(client);

    TFuture<void> h4 = [](TSocket& client, char* buf, int size) -> TFuture<void>
    {
        co_await client.ReadSomeYield(buf, size);
        co_return;
    }(client, buf2, sizeof(buf2));

    while (!(h1.done() && h2.done() && h3.done() && h4.done())) {
        loop.Step();
    }

    ASSERT_STREQ(buf1, "Hello from client");
    ASSERT_STREQ(buf2, "Hello from server");
}

template<typename TPoller>
void test_connection_timeout() {
    using TLoop = TLoop<TPoller>;
    using TSocket = typename TPoller::TSocket;
    int port = GetFreePort();
    TLoop loop;
    TAddress addr{"127.0.0.1", port};
    TSocket socket(loop.Poller(), addr.Domain());
    socket.Bind(addr);
    // Once the accept queue is full, a new SYN is dropped (Linux, macOS) or
    // refused and retried for seconds (Windows), so the connect stays pending.
    socket.Listen(1);
    std::vector<TSocket> queued;
    bool timeout = false;

    TFuture<void> h = [](TPoller& poller, std::vector<TSocket>& queued, bool& timeout, int port) -> TFuture<void>
    {
        TAddress addr{"127.0.0.1", port};
        while (!timeout && queued.size() < 16) {
            TSocket client(poller, addr.Domain());
            try {
                co_await client.Connect(addr, TClock::now()+std::chrono::milliseconds(100));
                queued.emplace_back(std::move(client));
            } catch (const std::system_error& ex) {
                if (ex.code() == std::errc::timed_out) {
                    timeout = true;
                } else {
                    throw;
                }
            }
        }
        co_return;
    }(loop.Poller(), queued, timeout, port);

    while (!h.done()) {
        loop.Step();
    }

    ASSERT_TRUE(timeout);
}

template<typename TPoller>
void test_connection_timeout_cleanup() {
    using TLoop = TLoop<TPoller>;
    using TSocket = typename TPoller::TSocket;
    int port = GetFreePort();
    TLoop loop;
    TAddress addr{"127.0.0.1", port};
    TSocket socket(loop.Poller(), addr.Domain());
    socket.Bind(addr);
    socket.Listen();
    TSocket client(loop.Poller(), addr.Domain());
    bool timeout = false;

    {
        // The deadline has already passed: the timer wins, the connect itself succeeds.
        TFuture<void> h = [](TSocket& client, bool& timeout, int port) -> TFuture<void>
        {
            TAddress addr{"127.0.0.1", port};
            try {
                co_await client.Connect(addr, TClock::now());
            } catch (const std::system_error& ex) {
                if (ex.code() == std::errc::timed_out) {
                    timeout = true;
                } else {
                    throw;
                }
            }
            co_return;
        }(client, timeout, port);

        while (!h.done()) {
            loop.Step();
        }
    }

    // A wait left in the poller would resume the destroyed coroutine here.
    loop.Step();

    ASSERT_TRUE(timeout);
}

template<typename TPoller>
void test_remove_connection_timeout() {
    using TLoop = TLoop<TPoller>;
    using TSocket = typename TPoller::TSocket;
    int port = GetFreePort();
    TLoop loop;
    TAddress addr{"127.0.0.1", port};
    TSocket socket(loop.Poller(), addr.Domain());
    socket.Bind(addr);
    socket.Listen();

    bool timeout = false;

    TFuture<void> h = [](TPoller& poller, bool& timeout, int port) -> TFuture<void>
    {
        TAddress addr{"127.0.0.1", port};
        TSocket client(poller, addr.Domain());
        try {
            co_await client.Connect(addr, TClock::now()+std::chrono::milliseconds(10));
            co_await poller.Sleep(std::chrono::milliseconds(100));
        } catch (const std::system_error& ex) {
            if (ex.code() == std::errc::timed_out) {
                timeout = true;
            } else {
                throw;
            }
        }
        co_return;
    }(loop.Poller(), timeout, port);

    while (!h.done()) {
        loop.Step();
    }

    ASSERT_FALSE(timeout);
}

template<typename TPoller>
void test_connection_refused_on_write() {
    using TLoop = TLoop<TPoller>;
    using TSocket = typename TPoller::TSocket;
    int port = GetFreePort();
    TLoop loop;
    std::error_code err;
    bool connected = false;

    TFuture<void> h = [](TPoller& poller, std::error_code* err, bool* connected, int port) -> TFuture<void>
    {
        TAddress addr{"127.0.0.1", port};
        TSocket clientSocket(poller, addr.Domain());
        char buffer[] = "test";
        try {
            // The deadline only guards against a hang: Windows retries a refused SYN for about 2 seconds.
            co_await clientSocket.Connect(addr, TClock::now()+std::chrono::seconds(10));
            *connected = true;
            co_await clientSocket.WriteSome(buffer, sizeof(buffer));
        } catch (const std::system_error& ex) {
            *err = ex.code();
        }
        co_return;
    }(loop.Poller(), &err, &connected, port);

    while (!h.done()) {
        loop.Step();
    }

    ASSERT_FALSE(connected);
    ASSERT_EQ(err.value(), ConnRefused);
}

template<typename TPoller>
void test_connection_refused_on_read() {
    using TLoop = TLoop<TPoller>;
    using TSocket = typename TPoller::TSocket;
    int port = GetFreePort();
    TLoop loop;
    std::error_code err;
    bool connected = false;

    TFuture<void> h = [](TPoller& poller, std::error_code* err, bool* connected, int port) -> TFuture<void>
    {
        TAddress addr{"127.0.0.1", port};
        TSocket clientSocket(poller, addr.Domain());
        char buffer[] = "test";
        try {
            // The deadline only guards against a hang: Windows retries a refused SYN for about 2 seconds.
            co_await clientSocket.Connect(addr, TClock::now()+std::chrono::seconds(10));
            *connected = true;
            co_await clientSocket.ReadSome(buffer, sizeof(buffer));
        } catch (const std::system_error& ex) {
            *err = ex.code();
        }
        co_return;
    }(loop.Poller(), &err, &connected, port);

    while (!h.done()) {
        loop.Step();
    }

    ASSERT_FALSE(connected);
    ASSERT_EQ(err.value(), ConnRefused);
}

template<typename TPoller>
void test_connection_refused() {
    using TLoop = TLoop<TPoller>;
    using TSocket = typename TPoller::TSocket;
    int port = GetFreePort();
    TLoop loop;
    std::error_code err;

    TFuture<void> h = [](TPoller& poller, std::error_code* err, int port) -> TFuture<void>
    {
        TAddress addr{"127.0.0.1", port};
        TSocket clientSocket(poller, addr.Domain());
        try {
            co_await clientSocket.Connect(addr);
        } catch (const std::system_error& ex) {
            *err = ex.code();
        }
        co_return;
    }(loop.Poller(), &err, port);

    while (!h.done()) {
        loop.Step();
    }

    ASSERT_EQ(err.value(), ConnRefused);
}

template<typename TPoller>
void test_timeout() {
    using TLoop = TLoop<TPoller>;
    using TSocket = typename TPoller::TSocket;
    TLoop loop;
    auto now = std::chrono::steady_clock::now();
    auto timeout = std::chrono::milliseconds(100);
    TTime next;
    TFuture<void> h = [](TPollerBase& poller, TTime* next, std::chrono::milliseconds timeout) -> TFuture<void>
    {
        co_await poller.Sleep(timeout);
        *next = std::chrono::steady_clock::now();
        co_return;
    } (loop.Poller(), &next, timeout);

    while (!h.done()) {
        loop.Step();
    }

    ASSERT_TRUE(next >= now + timeout);
}

template<typename TPoller>
void test_timeout2() {
    using TLoop = TLoop<TPoller>;
    using TSocket = typename TPoller::TSocket;
    TLoop loop;
    auto now = std::chrono::steady_clock::now();
    auto timeout1 = std::chrono::milliseconds(100);
    auto timeout2 = std::chrono::milliseconds(200);
    int val1, val2, val;
    val1 = val2 = val = 0;
    TFuture<void> h1 = [](TPollerBase& poller, std::chrono::milliseconds timeout, int* val1, int* val) -> TFuture<void>
    {
        co_await poller.Sleep(timeout);
        (*val)++;
        *val1 = *val;
        co_return;
    } (loop.Poller(), timeout1, &val1, &val);

    TFuture<void> h2 = [](TPollerBase& poller, std::chrono::milliseconds timeout, int* val1, int* val) -> TFuture<void>
    {
        co_await poller.Sleep(timeout);
        (*val)++;
        *val1 = *val;
        co_return;
    } (loop.Poller(), timeout2, &val2, &val);

    while (!h1.done() || !h2.done()) {
        loop.Step();
    }

    ASSERT_TRUE(val1 == 1);
    ASSERT_TRUE(val2 == 2);
    ASSERT_TRUE(val == 2);
}

// A coroutine that yields again from the timers waits for the next poll, and that poll does not block
template<typename TPoller>
void test_yield_again_waits_for_next_poll() {
    TLoop<TPoller> loop;
    loop.Poller().SetMaxDuration(std::chrono::seconds(10));
    int resumed = 0;
    auto task = [](TPoller& poller, int& resumed) -> TFuture<void> {
        co_await poller.Yield();
        ++resumed;
        co_await poller.Yield();
        ++resumed;
    }(loop.Poller(), resumed);
    auto start = TClock::now();
    loop.Step();
    ASSERT_LT(TClock::now() - start, std::chrono::seconds(1));
    ASSERT_EQ(resumed, 1);
    start = TClock::now();
    loop.Step();
    ASSERT_LT(TClock::now() - start, std::chrono::seconds(1));
    ASSERT_EQ(resumed, 2);
    ASSERT_TRUE(task.done());
}

// A coroutine destroyed while it waits in Yield() is not resumed, also when another coroutine of the
// same round destroys it (ASan sees a resume of its frame)
template<typename TPoller>
void test_yield_destroyed_while_waiting() {
    TLoop<TPoller> loop;
    int resumed = 0;
    auto yieldOnce = [](TPoller& poller, int& resumed) -> TFuture<void> {
        co_await poller.Yield();
        ++resumed;
    };
    std::optional<TFuture<void>> early{yieldOnce(loop.Poller(), resumed)};
    auto kept = yieldOnce(loop.Poller(), resumed);
    std::optional<TFuture<void>> victim;
    auto killer = [](TPoller& poller, std::optional<TFuture<void>>& victim) -> TFuture<void> {
        co_await poller.Yield();
        victim.reset();
    }(loop.Poller(), victim);
    victim.emplace(yieldOnce(loop.Poller(), resumed));
    early.reset();
    loop.Step();
    ASSERT_TRUE(kept.done());
    ASSERT_TRUE(killer.done());
    ASSERT_FALSE(victim.has_value());
    ASSERT_EQ(resumed, 1);
    loop.Poller().SetMaxDuration(std::chrono::milliseconds(1));
    loop.Step();
    ASSERT_EQ(resumed, 1);
}

// A coroutine that yields again from the timers waits for the next poll; destroyed in the same round
// of timers, after its new timer was set aside, it is not resumed (ASan sees a resume of its frame)
template<typename TPoller>
void test_yield_destroyed_after_second_yield() {
    TLoop<TPoller> loop;
    int resumed = 0;
    std::optional<TFuture<void>> victim;
    victim.emplace([](TPoller& poller, int& resumed) -> TFuture<void> {
        co_await poller.Yield();
        ++resumed;
        co_await poller.Yield();
        ++resumed;
    }(loop.Poller(), resumed));
    // A due deadline later than Yield()'s: fires after the victim has yielded again
    auto killer = [](TPoller& poller, std::optional<TFuture<void>>& victim) -> TFuture<void> {
        co_await poller.Sleep(TClock::now());
        victim.reset();
    }(loop.Poller(), victim);
    loop.Step();
    ASSERT_EQ(resumed, 1);
    ASSERT_TRUE(killer.done());
    loop.Poller().SetMaxDuration(std::chrono::milliseconds(1));
    loop.Step();
    loop.Step();
    ASSERT_EQ(resumed, 1);
    ASSERT_EQ(loop.Poller().TimersSize(), 0u);
}

template<typename TPoller>
struct TTimerIdsNearWrap : TPoller {
    TTimerIdsNearWrap() {
        this->TimerId_ = std::numeric_limits<unsigned>::max() - 1;
    }
};

// The timer ids wrap while a coroutine yields: a timer from before the wrap still fires. A check of
// "added in this round" that is not wrap-safe would set it aside for good.
template<typename TPoller>
void test_yield_across_timer_id_wrap() {
    TLoop<TTimerIdsNearWrap<TPoller>> loop;
    bool fired = false;
    auto timer = [](TPollerBase& poller, bool& fired) -> TFuture<void> {
        co_await poller.Sleep(std::chrono::milliseconds(5)); // id UINT_MAX - 1
        fired = true;
    }(loop.Poller(), fired);
    uint64_t yields = 0;
    auto yielder = [](TPollerBase& poller, const bool& fired, uint64_t& yields) -> TFuture<void> {
        while (!fired && yields < 1000000) { // ids UINT_MAX, 0, 1, ...
            co_await poller.Yield();
            ++yields;
        }
    }(loop.Poller(), fired, yields);
    const auto deadline = TClock::now() + std::chrono::seconds(5);
    while (!fired && TClock::now() < deadline) {
        loop.Step();
    }
    ASSERT_TRUE(fired);
    loop.Step();
    ASSERT_TRUE(yielder.done());
}

template<typename TPoller>
void test_read_write_full() {
    using TLoop = TLoop<TPoller>;
    using TSocket = typename TPoller::TSocket;

    int port = GetFreePort();
    std::vector<char> data(1024*1024);
    int cur = 0;
    for (auto& ch : data) {
        ch = cur + 'a';
        cur = (cur + 1) % ('z' - 'a' + 1);
    }

    TLoop loop;
    TAddress saddr{"127.0.0.1", port};
    TSocket socket(loop.Poller(), saddr.Domain());
    socket.Bind(saddr);
    socket.Listen();

    TAddress caddr{"127.0.0.1", port};
    TSocket client(loop.Poller(), caddr.Domain());

    TFuture<void> h1 = [](TSocket& client, TAddress& caddr, const std::vector<char>& data) -> TFuture<void>
    {
        co_await client.Connect(caddr);
        co_await TByteWriter(client).Write(data.data(), data.size());
        co_return;
    }(client, caddr, data);

    std::vector<char> received(1024*1024);
    TFuture<void> h2 = [](TSocket& server, std::vector<char>& received) -> TFuture<void>
    {
        auto client = std::move((co_await server.Accept()).value());
        co_await TByteReader(client).Read(received.data(), received.size());
        co_return;
    }(socket, received);

    while (!(h1.done() && h2.done())) {
        loop.Step();
    }

    ASSERT_EQ(0, memcmp(data.data(), received.data(), data.size()));
}

template<typename TPoller>
void test_read_until() {
    using TLoop = TLoop<TPoller>;
    using TSocket = typename TPoller::TSocket;

    int port = GetFreePort();
    std::string data = R"__(line1
line2
line3
line4
line9
)__";

    TLoop loop;
    TAddress saddr{"127.0.0.1", port};
    TSocket socket(loop.Poller(), saddr.Domain());
    socket.Bind(saddr);
    socket.Listen();

    TAddress caddr{"127.0.0.1", port};
    TSocket client(loop.Poller(), caddr.Domain());

    TFuture<void> h1 = [](TSocket& client, TAddress& caddr, const auto& data) -> TFuture<void>
    {
        co_await client.Connect(caddr);
        co_await TByteWriter(client).Write(data.data(), data.size());
        co_return;
    }(client, caddr, data);

    std::vector<std::string> received;
    TFuture<void> h2 = [](TSocket& server, auto& received) -> TFuture<void>
    {
        auto client = std::move((co_await server.Accept()).value());
        auto reader = TByteReader(client);
        auto line1 = co_await reader.ReadUntil("\n");
        auto line2 = co_await reader.ReadUntil("\n");
        char byte;
        co_await reader.Read(&byte, 1);
        auto line3 = co_await reader.ReadUntil("\n");
        received.emplace_back(std::move(line1));
        received.emplace_back(std::move(line2));
        received.emplace_back(std::move(line3));
        co_return;
    }(socket, received);

    while (!(h1.done() && h2.done())) {
        loop.Step();
    }

    ASSERT_TRUE(received.size() == 3);
    ASSERT_TRUE(received[0] == "line1\n");
    ASSERT_TRUE(received[1] == "line2\n");
    ASSERT_TRUE(received[2] == "ine3\n");
}

template<typename TPoller>
void test_read_write_struct() {
    using TLoop = TLoop<TPoller>;
    using TSocket = typename TPoller::TSocket;

    struct Test {
        std::array<char, 1024> data;
    };
    Test data;

    int cur = 0;
    for (auto& ch : data.data) {
        ch = cur + 'a';
        cur = (cur + 1) % ('z' - 'a' + 1);
    }

    int port = GetFreePort();
    TLoop loop;
    TAddress saddr{"127.0.0.1", port};
    TSocket socket(loop.Poller(), saddr.Domain());
    socket.Bind(saddr);
    socket.Listen();

    TAddress caddr{"127.0.0.1", port};
    TSocket client(loop.Poller(), caddr.Domain());

    TFuture<void> h1 = [](TSocket& client, TAddress& caddr, auto& data) -> TFuture<void>
    {
        co_await client.Connect(caddr);
        co_await TByteWriter(client).Write(&data, data.data.size());
        co_return;
    }(client, caddr, data);

    Test received;
    TFuture<void> h2 = [](TSocket& server, auto& received) -> TFuture<void>
    {
        auto client = std::move((co_await server.Accept()).value());
        received = co_await TStructReader<Test, TSocket>(client).Read();
        co_return;
    }(socket, received);

    while (!(h1.done() && h2.done())) {
        loop.Step();
    }

    ASSERT_EQ(0, memcmp(data.data.data(), received.data.data(), data.data.size()));
}

template<typename TPoller>
void test_read_write_lines() {
    using TLoop = TLoop<TPoller>;
    using TSocket = typename TPoller::TSocket;
    uint32_t seed = 31337;

    std::vector<std::string> lines;
    for (int i = 0; i < 10; i++) {
        int len = rand_(&seed) % 16 + 1;
        int letter = 'a' + i % ('z' - 'a' + 1);
        std::string line(len, letter); line.back() = '\n';
        lines.emplace_back(std::move(line));
    }

    int port = GetFreePort();
    TLoop loop;
    TAddress saddr{"127.0.0.1", port};
    TSocket socket(loop.Poller(), saddr.Domain());
    socket.Bind(saddr);
    socket.Listen();

    TFuture<void> h1 = [](auto& poller, auto& lines, int port) -> TFuture<void>
    {
        TAddress caddr{"127.0.0.1", port};
        TSocket client(poller, caddr.Domain());
        co_await client.Connect(caddr);
        for (auto& line : lines) {
            co_await TByteWriter(client).Write(line.data(), line.size());
        }
        co_return;
    }(loop.Poller(), lines, port);

    std::vector<std::string> received;
    TFuture<void> h2 = [](TSocket& server, auto& received) -> TFuture<void>
    {
        auto client = std::move((co_await server.Accept()).value());
        auto reader = TLineReader<TSocket>(client, 16);
        TLine line;
        do {
            line = co_await reader.Read();
            if (line) {
                std::string s; s = line.Part1; s += line.Part2;
                received.emplace_back(std::move(s));
            }
        } while (line);
        co_return;
    }(socket, received);

    while (!(h1.done() && h2.done())) {
        loop.Step();
    }

    ASSERT_EQ(lines.size(), received.size());
    for (int i = 0; i < lines.size(); i++) {
        ASSERT_STREQ(lines[i].data(), received[i].data());
    }
}

void test_line_splitter() {
    TLineSplitter splitter(16);
    uint32_t seed = 31337;
    for (int i = 0; i < 10000; i++) {
        int len = rand_(&seed) % 16 + 1;
        int letter = 'a' + i % ('z' - 'a' + 1);
        std::string line(len, letter); line.back() = '\n';
        splitter.Push(line.data(), len);
        auto l = splitter.Pop();
        std::string result = std::string(l.Part1);
        result += l.Part2;
        ASSERT_STREQ(line.data(), result.data());
    }

    for (int i = 0; i < 10000; i++) {
        std::vector<std::string> lines;

        int total = 0;
        while (1) {
            int len = rand_(&seed) % 6 + 1;
            total += len; if (total > 16) break;
            int letter = 'a' + i % ('z' - 'a' + 1);
            std::string line(len, letter); line.back() = '\n';
            splitter.Push(line.data(), len);
            lines.push_back(line);
        }

        for (int i = 0; i < lines.size(); i++) {
            auto l = splitter.Pop();
            std::string result = std::string(l.Part1);
            result += l.Part2;
            ASSERT_STREQ(lines[i].data(), result.data());
        }
    }
}

void test_zero_copy_line_splitter() {
    TZeroCopyLineSplitter splitter(16);
    uint32_t seed = 31337;
    for (int i = 0; i < 1000; i++) {
        int len = rand_(&seed) % 16 + 1;
        int letter = 'a' + i % ('z' - 'a' + 1);
        std::string line(len, letter); line.back() = '\n';
        splitter.Push(line.data(), len);
        auto l = splitter.Pop();
        std::string result = std::string(l.Part1);
        result += l.Part2;
        ASSERT_STREQ(line.data(), result.data());
    }

    for (int i = 0; i < 10000; i++) {
        std::vector<std::string> lines;

        int total = 0;
        while (1) {
            int len = rand_(&seed) % 6 + 1;
            total += len; if (total > 16) break;
            int letter = 'a' + i % ('z' - 'a' + 1);
            std::string line(len, letter); line.back() = '\n';
            splitter.Push(line.data(), len);
            lines.push_back(line);
        }

        for (int i = 0; i < lines.size(); i++) {
            auto l = splitter.Pop();
            std::string result = std::string(l.Part1);
            result += l.Part2;
            ASSERT_STREQ(lines[i].data(), result.data());
        }
    }
}

void test_line_splitter_wrap() {
    TLineSplitter splitter(4); // Cap=8
    splitter.Push("aaa\n", 4);
    splitter.Pop();
    splitter.Push("bbb\n", 4);
    splitter.Pop(); // RPos hits Cap without fix

    splitter.Push("cc\n", 3);
    auto l = splitter.Pop();
    ASSERT_TRUE(static_cast<bool>(l));
    std::string result = std::string(l.Part1) + std::string(l.Part2);
    ASSERT_STREQ("cc\n", result.data());
}

void test_zero_copy_line_splitter_wrap() {
    TZeroCopyLineSplitter splitter(4); // Cap=8
    splitter.Push("aaa\n", 4);
    splitter.Pop();
    splitter.Push("bbb\n", 4);
    splitter.Pop(); // RPos hits Cap without fix

    splitter.Push("cc\n", 3);
    auto l = splitter.Pop();
    ASSERT_TRUE(static_cast<bool>(l));
    std::string result = std::string(l.Part1) + std::string(l.Part2);
    ASSERT_STREQ("cc\n", result.data());
}

void test_self_id() {
    void* id;
    TFuture<void> h = [](void** id) -> TFuture<void> {
        *id = (co_await Self()).address();
        co_return;
    }(&id);

    ASSERT_EQ(id, h.raw().address());
}

void test_resolv_nameservers() {
    std::string data = R"__(nameserver 127.0.0.1
nameserver 192.168.0.2
nameserver 127.0.0.2
    )__";
    std::istringstream iss(data);
    TResolvConf conf(iss);

    ASSERT_EQ(conf.Nameservers.size(), 3);

    data = "";
    iss = std::istringstream(data);
    conf = TResolvConf(iss);
    ASSERT_EQ(conf.Nameservers.size(), 1);
}

template<typename TPoller>
void test_resolver() {
    using TLoop = TLoop<TPoller>;
    using TSocket = typename TPoller::TSocket;

    TLoop loop;
#ifdef _WIN32
    TResolver resolver(TAddress{"8.8.8.8", 53}, loop.Poller());
#else
    TResolver resolver(loop.Poller());
#endif

    std::vector<TAddress> addresses;
    TFuture<void> h1 = [](auto& resolver, std::vector<TAddress>& addresses) -> TFuture<void> {
        addresses = co_await resolver.Resolve("www.google.com");
        //for (auto& addr : addresses) {
        //    std::cout << addr.ToString() << "\n";
        //}
        co_return;
    }(resolver, addresses);

    while (!(h1.done())) {
        loop.Step();
    }

    ASSERT_TRUE(!addresses.empty());
}

template<typename TPoller>
void test_resolve_bad_name() {
    using TLoop = TLoop<TPoller>;
    using TSocket = typename TPoller::TSocket;

    TLoop loop;
    TResolver resolver(loop.Poller());

    std::exception_ptr ex;
    TFuture<void> h1 = [](auto& resolver, auto& ex) -> TFuture<void> {
        try {
            co_await resolver.Resolve("bad.host.name.wtf123");
        } catch (const std::exception& ) {
            ex = std::current_exception();
        }
    }(resolver, ex);

    while (!(h1.done())) {
        loop.Step();
    }

    ASSERT_TRUE(!!ex);
}

#ifndef _WIN32
namespace {

// A nameserver on 127.0.0.1 served by the test thread: answers every query with 10.1.2.3
class TFakeNameserver {
public:
    explicit TFakeNameserver(int port) {
        Fd_ = socket(AF_INET, SOCK_DGRAM, 0);
        TAddress addr{"127.0.0.1", port};
        auto [raw, len] = addr.RawAddr();
        sockaddr_in bound{};
        socklen_t boundLen = sizeof(bound);
        if (Fd_ < 0 || bind(Fd_, raw, len) != 0
            || getsockname(Fd_, reinterpret_cast<sockaddr*>(&bound), &boundLen) != 0
            || fcntl(Fd_, F_SETFL, O_NONBLOCK) != 0)
        {
            throw std::system_error(errno, std::generic_category(), "nameserver");
        }
        Port_ = ntohs(bound.sin_port);
    }

    ~TFakeNameserver() {
        close(Fd_);
    }

    int Port() const {
        return Port_;
    }

    // Answers the queries that have arrived, or drops them
    void Serve(bool reply = true) {
        // The question as asked, flagged as a response without error, and one A record for its name
        const unsigned char answer[] = {0xc0, 0x0c, 0, 1, 0, 1, 0, 0, 0, 60, 0, 4, 10, 1, 2, 3};
        char buf[512];
        sockaddr_storage from{};
        socklen_t fromLen = sizeof(from);
        ssize_t size;
        while ((size = recvfrom(Fd_, buf, sizeof(buf) - sizeof(answer), 0, reinterpret_cast<sockaddr*>(&from), &fromLen)) > 12) {
            buf[2] = static_cast<char>(0x81);
            buf[3] = static_cast<char>(0x80);
            buf[7] = 1;
            std::memcpy(buf + size, answer, sizeof(answer));
            if (reply) {
                sendto(Fd_, buf, size + sizeof(answer), 0, reinterpret_cast<sockaddr*>(&from), fromLen);
            }
            fromLen = sizeof(from);
        }
    }

private:
    int Fd_ = -1;
    int Port_ = 0;
};

} // namespace

// Refused queries (ICMP port unreachable) time out and stop neither the sender nor the receiver:
// once a nameserver listens on the port, the next query is answered
template<typename TPoller>
void test_resolver_survives_refused_query() {
    TLoop<TPoller> loop;
    int port = 0;
    {
        TFakeNameserver probe(0);
        port = probe.Port();
    }
    TResolver resolver(TAddress{"127.0.0.1", port}, loop.Poller());
    auto resolve = [](TResolver& resolver, std::string name, std::string& outcome) -> TFuture<void> {
        try {
            auto addresses = co_await resolver.Resolve(name);
            outcome = addresses.size() == 1 ? addresses[0].ToString() : std::to_string(addresses.size()) + " addresses";
        } catch (const std::exception& ex) {
            outcome = ex.what();
        }
    };

    // Back to back, without a step of the loop: on Linux the refusal of the first query is reported
    // to the write of the second, and the refusal of the third to a read
    std::string first, second, third;
    TFuture<void> firstQuery = resolve(resolver, "first.test", first);
    TFuture<void> secondQuery = resolve(resolver, "second.test", second);
    TFuture<void> thirdQuery = resolve(resolver, "third.test", third);
    while (!firstQuery.done() || !secondQuery.done() || !thirdQuery.done()) {
        loop.Step();
    }
    const auto timedOut = std::make_error_code(std::errc::timed_out).message();
    ASSERT_EQ(first, timedOut);
    ASSERT_EQ(second, timedOut);
    ASSERT_EQ(third, timedOut);

    TFakeNameserver nameserver(port);
    std::string answered;
    TFuture<void> answeredQuery = resolve(resolver, "answered.test", answered);
    while (!answeredQuery.done()) {
        loop.Step();
        nameserver.Serve();
    }
    ASSERT_EQ(answered, "10.1.2.3:0");
}

// The receiver resumes the waiters of an answered lookup, their timers those of a timed out one.
// A waiter destroyed before (#227) or by an earlier waiter is not resumed, nor is one after a waiter
// that destroys the resolver and its tasks with it, until its own timer ends it (ASan sees the freed frames)
template<typename TPoller>
void test_resolver_destroyed_by_waiter() {
    TLoop<TPoller> loop;
    TFakeNameserver nameserver(0);
    for (bool answer : {true, false}) {
        auto resolver = std::make_unique<TResolver>(TAddress{"127.0.0.1", nameserver.Port()}, loop.Poller());
        auto lookup = [](TResolver& resolver) -> TFuture<void> {
            try {
                co_await resolver.Resolve("waiter.test");
            } catch (const std::exception&) {
            }
        };
        std::optional<TFuture<void>> early{lookup(*resolver)};
        std::optional<TFuture<void>> victim;
        auto killer = [](TFuture<void> lookup, std::optional<TFuture<void>>& victim) -> TFuture<void> {
            co_await lookup;
            victim.reset();
        }(lookup(*resolver), victim);
        victim.emplace(lookup(*resolver));
        auto dropper = [](TFuture<void> lookup, std::unique_ptr<TResolver>& resolver) -> TFuture<void> {
            co_await lookup;
            resolver.reset();
        }(lookup(*resolver), resolver);
        auto late = lookup(*resolver);
        early.reset();
        // Without answers the lookup times out
        while (resolver) {
            loop.Step();
            if (answer) {
                nameserver.Serve();
            }
        }
        ASSERT_TRUE(killer.done());
        ASSERT_FALSE(victim.has_value());
        while (!answer && !late.done()) {
            loop.Step();
        }
        ASSERT_EQ(late.done(), !answer);
    }
}

// A deadline ends its lookup at its time, long before the 2 s of the resolver, and only that lookup:
// one of the same name without a deadline gets the answer that comes later. The late answer of a name
// whose lookups all gave up resumes nothing (ASan sees the freed frames)
template<typename TPoller>
void test_resolver_deadline() {
    TLoop<TPoller> loop;
    TFakeNameserver nameserver(0);
    TResolver resolver(TAddress{"127.0.0.1", nameserver.Port()}, loop.Poller());
    auto timedOut = [](auto lookup) {
        try {
            lookup.await_resume();
        } catch (const std::system_error& ex) {
            return ex.code() == std::errc::timed_out;
        }
        return false;
    };
    const auto start = TClock::now();
    const auto deadline = start + std::chrono::milliseconds(100);
    // Asked first, so its answer comes first
    THostPort hostPort("alone.test", 80);
    auto alone = hostPort.Resolve(resolver, deadline);
    auto early = resolver.Resolve("shared.test", EDNSType::DEFAULT, deadline);
    auto patient = resolver.Resolve("shared.test");
    while (!alone.done() || !early.done()) {
        loop.Step();
    }
    const auto elapsed = TClock::now() - start;
    ASSERT_GE(elapsed, std::chrono::milliseconds(100));
    ASSERT_LT(elapsed, std::chrono::seconds(1));
    ASSERT_TRUE(timedOut(std::move(alone)));
    ASSERT_TRUE(timedOut(std::move(early)));
    ASSERT_FALSE(patient.done());
    while (!patient.done()) {
        loop.Step();
        nameserver.Serve();
    }
    ASSERT_EQ(patient.await_resume().at(0).ToString(), "10.1.2.3:0");
}

// A query whose lookups have all given up may be lost: the next lookup of the name asks again
template<typename TPoller>
void test_resolver_asks_again() {
    TLoop<TPoller> loop;
    TFakeNameserver nameserver(0);
    TResolver resolver(TAddress{"127.0.0.1", nameserver.Port()}, loop.Poller());
    auto gaveUp = resolver.Resolve("x.test", EDNSType::DEFAULT, TClock::now() + std::chrono::milliseconds(100));
    while (!gaveUp.done()) {
        loop.Step();
    }
    nameserver.Serve(false);
    auto again = resolver.Resolve("x.test");
    while (!again.done()) {
        nameserver.Serve();
        loop.Step();
    }
    ASSERT_EQ(again.await_resume().size(), 1);
}

// A lookup that is not answered times out 2 s after its own start, not when an earlier lookup of
// the name would have (#324). Its query is lost then: the next lookup asks again, also for a lookup
// that joined that query later and still waits
template<typename TPoller>
void test_resolver_timeout_after_answer() {
    TLoop<TPoller> loop;
    TFakeNameserver nameserver(0);
    TResolver resolver(TAddress{"127.0.0.1", nameserver.Port()}, loop.Poller());
    auto answered = resolver.Resolve("x.test");
    while (!answered.done()) {
        loop.Step();
        nameserver.Serve();
    }
    ASSERT_EQ(answered.await_resume().size(), 1);
    std::this_thread::sleep_for(std::chrono::seconds(1));
    const auto start = TClock::now();
    auto unanswered = resolver.Resolve("x.test");
    // TUring sends the query when it polls
    loop.Step();
    std::this_thread::sleep_for(std::chrono::seconds(1));
    nameserver.Serve(false);
    auto joined = resolver.Resolve("x.test");
    while (!unanswered.done()) {
        loop.Step();
    }
    ASSERT_GE(TClock::now() - start, std::chrono::seconds(2));
    ASSERT_THROW(unanswered.await_resume(), std::system_error);
    auto again = resolver.Resolve("x.test");
    while (!again.done()) {
        nameserver.Serve();
        loop.Step();
    }
    ASSERT_EQ(again.await_resume().size(), 1);
    ASSERT_EQ(joined.await_resume().size(), 1);
}
#endif

#ifdef HAVE_OPENSSL
template<typename TPoller>
void test_read_write_full_ssl() {
    using TLoop = TLoop<TPoller>;
    using TSocket = typename TPoller::TSocket;

    int port = GetFreePort();
    std::vector<char> data(1024);
    int cur = 0;
    for (auto& ch : data) {
        ch = cur + 'a';
        cur = (cur + 1) % ('z' - 'a' + 1);
    }

    TLoop loop;
    TAddress saddr{"127.0.0.1", port};
    TSocket socket(loop.Poller(), saddr.Domain());
    socket.Bind(saddr);
    socket.Listen();

    TAddress caddr{"127.0.0.1", port};
    TSocket client(loop.Poller(), caddr.Domain());

    TFuture<void> h1 = [](TSocket&& client, TAddress& caddr, const std::vector<char>& data) -> TFuture<void>
    {
        TSslContext ctx = TSslContext::Client();
        auto sslClient = TSslSocket(std::move(client), ctx);
        co_await sslClient.Connect(caddr);
        co_await TByteWriter(sslClient).Write(data.data(), data.size());
        // Reading the reply also consumes the TLS 1.3 session tickets;
        // closing with unread data makes the kernel send RST instead of FIN.
        char reply = 0;
        co_await TByteReader(sslClient).Read(&reply, 1);
        if (reply != 'k') {
            throw std::runtime_error("unexpected reply");
        }
        co_return;
    }(std::move(client), caddr, data);

    std::vector<char> received(data.size());
    TFuture<void> h2 = [](TSocket& server, std::vector<char>& received) -> TFuture<void>
    {
        TSslContext ctx = TSslContext::ServerFromMem(testMemCert, testMemKey);
        auto client = std::move((co_await server.Accept()).value());
        auto sslClient = TSslSocket(std::move(client), ctx);
        co_await sslClient.AcceptHandshake();
        co_await TByteReader(sslClient).Read(received.data(), received.size());
        char reply = 'k';
        co_await TByteWriter(sslClient).Write(&reply, 1);
        co_return;
    }(socket, received);

    while (!(h1.done() && h2.done())) {
        loop.Step();
    }

    h1.await_resume();
    h2.await_resume();

    ASSERT_EQ(0, memcmp(data.data(), received.data(), data.size()));
}

// Pausing AcceptHandshake once leaves ReadSome and WriteSome to resume the handshake.
void PauseFirstClientHello(TSslContext& ctx, bool* paused) {
    SSL_CTX_set_client_hello_cb(ctx.Ctx, [](SSL*, int*, void* arg) {
        return std::exchange(*static_cast<bool*>(arg), true) ? SSL_CLIENT_HELLO_SUCCESS : SSL_CLIENT_HELLO_RETRY;
    }, paused);
}

template<typename TPoller>
void ssl_handshake_failure(bool dropOnError) {
    using TLoop = TLoop<TPoller>;
    using TSocket = typename TPoller::TSocket;

    int port = GetFreePort();
    TLoop loop;
    TAddress addr{"127.0.0.1", port};
    TSocket socket(loop.Poller(), addr.Domain());
    socket.Bind(addr);
    socket.Listen();
    TSocket client(loop.Poller(), addr.Domain());

    TSslContext clientCtx = TSslContext::Client();
    TSslContext serverCtx = TSslContext::ServerFromMem(testMemCert, testMemKey);
    bool paused = false;
    PauseFirstClientHello(serverCtx, &paused);
    // The client has no certificate, so the resumed handshake fails.
    SSL_CTX_set_verify(serverCtx.Ctx, SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT, nullptr);

    TFuture<void> h1 = [](TSocket&& client, TAddress& addr, TSslContext& ctx) -> TFuture<void>
    {
        auto sslClient = TSslSocket(std::move(client), ctx);
        co_await sslClient.Connect(addr);
    }(std::move(client), addr, clientCtx);

    int failed = 0;
    TFuture<void> h2 = [](TSocket& server, TSslContext& ctx, bool dropOnError, int& failed) -> TFuture<void>
    {
        std::optional<TSslSocket<TSocket>> sslServer;
        sslServer.emplace(std::move((co_await server.Accept()).value()), ctx);
        try {
            co_await sslServer->AcceptHandshake();
        } catch (const std::exception&) { }

        char buf[16];
        auto reader = sslServer->ReadSome(buf, sizeof(buf));
        auto writer = sslServer->WriteSome("x", 1);
        try {
            co_await reader;
        } catch (const std::exception&) {
            failed++;
        }
        if (dropOnError) {
            // While the waiters are being resumed, destroy the socket with the writer
            // still waiting, then the writer.
            sslServer.reset();
            co_return;
        }
        try {
            co_await writer;
        } catch (const std::exception&) {
            failed++;
        }

        // A later call fails at once, also on a moved socket.
        auto moved = std::move(*sslServer);
        try {
            co_await moved.ReadSome(buf, sizeof(buf));
        } catch (const std::exception&) {
            failed++;
        }
    }(socket, serverCtx, dropOnError, failed);

    const auto deadline = TClock::now() + std::chrono::seconds(5);
    while (!(h1.done() && h2.done()) && TClock::now() < deadline) {
        loop.Step();
    }

    ASSERT_TRUE(h1.done() && h2.done());
    h2.await_resume();
    ASSERT_TRUE(paused);
    ASSERT_EQ(dropOnError ? 1 : 3, failed);
}

template<typename TPoller>
void test_ssl_handshake_failure_resumes_waiters() {
    ssl_handshake_failure<TPoller>(false);
}

template<typename TPoller>
void test_ssl_handshake_failure_drop_connection() {
    ssl_handshake_failure<TPoller>(true);
}

template<typename TPoller>
void test_ssl_handshake_waiter_reenters() {
    using TLoop = TLoop<TPoller>;
    using TSocket = typename TPoller::TSocket;

    int port = GetFreePort();
    TLoop loop;
    TAddress addr{"127.0.0.1", port};
    TSocket socket(loop.Poller(), addr.Domain());
    socket.Bind(addr);
    socket.Listen();
    TSocket client(loop.Poller(), addr.Domain());

    TSslContext clientCtx = TSslContext::Client();
    TSslContext serverCtx = TSslContext::ServerFromMem(testMemCert, testMemKey);
    bool paused = false;
    PauseFirstClientHello(serverCtx, &paused);

    TFuture<void> h1 = [](TSocket&& client, TAddress& addr, TSslContext& ctx) -> TFuture<void>
    {
        auto sslClient = TSslSocket(std::move(client), ctx);
        co_await sslClient.Connect(addr);
        char ch = 0;
        co_await TByteReader(sslClient).Read(&ch, 1);
        co_await TByteWriter(sslClient).Write(&ch, 1);
    }(std::move(client), addr, clientCtx);

    char echo = 0;
    TFuture<void> h2 = [](TSocket& server, TSslContext& ctx, char& echo) -> TFuture<void>
    {
        auto sslServer = TSslSocket(std::move((co_await server.Accept()).value()), ctx);
        try {
            co_await sslServer.AcceptHandshake();
        } catch (const std::exception&) { }

        // On readiness pollers WriteSome completes inside its resume by the handshake,
        // so the read enters WaitHandshake again while the waiters are being resumed.
        co_await sslServer.WriteSome("k", 1);
        co_await TByteReader(sslServer).Read(&echo, 1);
    }(socket, serverCtx, echo);

    const auto deadline = TClock::now() + std::chrono::seconds(5);
    while (!(h1.done() && h2.done()) && TClock::now() < deadline) {
        loop.Step();
    }

    ASSERT_TRUE(h1.done() && h2.done());
    h1.await_resume();
    h2.await_resume();
    ASSERT_TRUE(paused);
    ASSERT_EQ('k', echo);
}
#endif // HAVE_OPENSSL

template<typename TPoller>
void test_future_chaining() {
    TFuture<int> intFuture = []() -> TFuture<int> {
        co_return 1;
    }();

    TFuture<double> doubleFuture = intFuture.Apply([](int value) -> double {
        return value * 1.5;
    });

    double val = -1;
    [&](TFuture<double>&& f, double* val) -> TFuture<void> {
        *val = co_await f;
    }(std::move(doubleFuture), &val);

    ASSERT_TRUE(std::abs(val - 1.5) < 1e-13);
}

template<typename TPoller>
void test_futures_any() {
    using TLoop = TLoop<TPoller>;
    TLoop loop;

    int ok = 0;
    TFuture<void> h2 = [](TPoller& poller, int* ok) -> TFuture<void> {
        std::vector<TFuture<void>> futures;
        futures.emplace_back([](TPoller& poller) -> TFuture<void> {
            co_await poller.Sleep(std::chrono::milliseconds(100));
            co_return;
        }(poller));
        futures.emplace_back([](TPoller& poller) -> TFuture<void> {
            co_await poller.Sleep(std::chrono::milliseconds(200));
            co_return;
        }(poller));
        futures.emplace_back([](TPoller& poller) -> TFuture<void> {
            co_await poller.Sleep(std::chrono::milliseconds(201));
            co_return;
        }(poller));
        futures.emplace_back([](TPoller& poller) -> TFuture<void> {
            co_await poller.Sleep(std::chrono::milliseconds(202));
            co_return;
        }(poller));
        co_await Any(std::move(futures));
        *ok = 1;
        co_return;
    }(loop.Poller(), &ok);

    while (!h2.done()) {
        loop.Step();
    }

    while (loop.Poller().TimersSize() > 0) {
        loop.Step();
    }

    ASSERT_TRUE(ok == 1);
}

template<typename TPoller>
void test_futures_any_result() {
    using TLoop = TLoop<TPoller>;
    TLoop loop;

    int ok = 0;
    TFuture<void> h2 = [](TPoller& poller, int* ok) -> TFuture<void> {
        std::vector<TFuture<int>> futures;
        futures.emplace_back([](TPoller& poller) -> TFuture<int> {
            co_await poller.Sleep(std::chrono::milliseconds(204));
            co_return 1;
        }(poller));
        futures.emplace_back([](TPoller& poller) -> TFuture<int> {
            co_await poller.Sleep(std::chrono::milliseconds(100));
            co_return 2;
        }(poller));
        futures.emplace_back([](TPoller& poller) -> TFuture<int> {
            co_await poller.Sleep(std::chrono::milliseconds(201));
            co_return 3;
        }(poller));
        futures.emplace_back([](TPoller& poller) -> TFuture<int> {
            co_await poller.Sleep(std::chrono::milliseconds(202));
            co_return 4;
        }(poller));
        *ok = co_await Any(std::move(futures));
        co_return;
    }(loop.Poller(), &ok);

    while (!h2.done()) {
        loop.Step();
    }

    while (loop.Poller().TimersSize() > 0) {
        loop.Step();
    }

    ASSERT_TRUE(ok == 2);
}

template<typename TPoller>
void test_futures_any_same_wakeup() {
    using TLoop = TLoop<TPoller>;
    TLoop loop;

    int ok = 0;
    TFuture<void> h2 = [](TPoller& poller, int* ok) -> TFuture<void> {
        std::vector<TFuture<void>> futures;
        auto until = TClock::now() + std::chrono::milliseconds(100);
        futures.emplace_back([](TPoller& poller, TTime until, int* ok) -> TFuture<void> {
            co_await poller.Sleep(until);
            (*ok)++;
            co_return;
        }(poller, until, ok));
        futures.emplace_back([](TPoller& poller, TTime until, int* ok) -> TFuture<void> {
            co_await poller.Sleep(until);
            (*ok)++;
            co_return;
        }(poller, until, ok));
        futures.emplace_back([](TPoller& poller, TTime until, int* ok) -> TFuture<void> {
            co_await poller.Sleep(until);
            (*ok)++;
            co_return;
        }(poller, until, ok));
        futures.emplace_back([](TPoller& poller, TTime until, int* ok) -> TFuture<void> {
            co_await poller.Sleep(until);
            (*ok)++;
            co_return;
        }(poller, until, ok));
        co_await Any(std::move(futures));
        (*ok)++;
        co_return;
    }(loop.Poller(), &ok);

    while (!h2.done()) {
        loop.Step();
    }

    while (loop.Poller().TimersSize() > 0) {
        loop.Step();
    }

    ASSERT_TRUE(ok == 2);
}

template<typename TPoller>
void test_futures_all() {
    std::vector<int> r;
    TFuture<void> h1 = [](std::vector<int>* r) -> TFuture<void> {
        std::vector<TFuture<int>> futures;
        futures.emplace_back([]() -> TFuture<int> { co_return 1; }());
        futures.emplace_back([]() -> TFuture<int> { co_return 2; }());
        futures.emplace_back([]() -> TFuture<int> { co_return 3; }());
        futures.emplace_back([]() -> TFuture<int> { co_return 4; }());
        *r = co_await All(std::move(futures));
        co_return;
    }(&r);

    ASSERT_TRUE(r == (std::vector<int>{1, 2, 3, 4}));

    int ok = 0;
    TFuture<void> h2 = [](int* ok) -> TFuture<void> {
        std::vector<TFuture<void>> futures;
        futures.emplace_back([]() -> TFuture<void> { co_return; }());
        futures.emplace_back([]() -> TFuture<void> { co_return; }());
        futures.emplace_back([]() -> TFuture<void> { co_return; }());
        futures.emplace_back([]() -> TFuture<void> { co_return; }());
        co_await All(std::move(futures));
        *ok = 1;
        co_return;
    }(&ok);

    ASSERT_TRUE(ok == 1);
}

#ifndef _WIN32
namespace {

template<typename TPoller>
TFuture<int> ReadByteCount(TPoller& poller, int fd, int* resumed) {
    typename TPoller::TFileHandle fh(fd, poller);
    char buf[1];
    int n = co_await fh.ReadSomeYield(buf, 1);
    ++*resumed;
    co_return n;
}

bool IsClosed(int fd) {
    return fcntl(fd, F_GETFD) < 0 && errno == EBADF;
}

} // namespace

template<typename TPoller>
void test_any_simultaneous() {
    TLoop<TPoller> loop;

    int fds1[2], fds2[2];
    ASSERT_EQ(pipe(fds1), 0);
    ASSERT_EQ(pipe(fds2), 0);
    ASSERT_EQ(write(fds1[1], "x", 1), 1);
    ASSERT_EQ(write(fds2[1], "x", 1), 1);

    int resumed = 0;
    int result = 0;
    TFuture<void> task = [](TPoller& poller, int* fds1, int* fds2, int* resumed, int* result) -> TFuture<void> {
        std::vector<TFuture<int>> futures;
        futures.push_back(ReadByteCount(poller, fds1[0], resumed));
        futures.push_back(ReadByteCount(poller, fds2[0], resumed));
        *result = co_await Any(std::move(futures));
    }(loop.Poller(), fds1, fds2, &resumed, &result);

    for (int i = 0; i < 100 && !task.done(); ++i) {
        loop.Step();
    }
    ASSERT_TRUE(task.done());
    ASSERT_EQ(result, 1);
    ASSERT_EQ(resumed, 1);

    // The loser must not be resumed by events left over from the winning iteration.
    loop.Step();

    ASSERT_TRUE(IsClosed(fds1[0]));
    ASSERT_TRUE(IsClosed(fds2[0]));
    close(fds1[1]);
    close(fds2[1]);
}

template<typename TPoller>
void test_all_simultaneous() {
    TLoop<TPoller> loop;

    int fds1[2], fds2[2];
    ASSERT_EQ(pipe(fds1), 0);
    ASSERT_EQ(pipe(fds2), 0);
    ASSERT_EQ(write(fds1[1], "a", 1), 1);
    ASSERT_EQ(write(fds2[1], "b", 1), 1);

    std::vector<int> results;
    TFuture<void> task = [](TPoller& poller, int* fds1, int* fds2, std::vector<int>* results) -> TFuture<void> {
        auto read_char = [](TPoller& poller, int fd) -> TFuture<int> {
            typename TPoller::TFileHandle fh(fd, poller);
            char buf[1];
            co_await fh.ReadSomeYield(buf, 1);
            co_return buf[0];
        };
        std::vector<TFuture<int>> futures;
        futures.push_back(read_char(poller, fds1[0]));
        futures.push_back(read_char(poller, fds2[0]));
        *results = co_await All(std::move(futures));
    }(loop.Poller(), fds1, fds2, &results);

    for (int i = 0; i < 100 && !task.done(); ++i) {
        loop.Step();
    }
    ASSERT_TRUE(task.done());
    ASSERT_TRUE(results == (std::vector<int>{'a', 'b'}));

    loop.Step();

    ASSERT_TRUE(IsClosed(fds1[0]));
    ASSERT_TRUE(IsClosed(fds2[0]));
    close(fds1[1]);
    close(fds2[1]);
}

template<typename TPoller>
void test_any_pending_loser() {
    TLoop<TPoller> loop;

    int fds1[2], fds2[2];
    ASSERT_EQ(pipe(fds1), 0);
    ASSERT_EQ(pipe(fds2), 0);
    ASSERT_EQ(write(fds1[1], "x", 1), 1);
    // Keeps the pipe open after the loser closes its descriptor.
    int keep = dup(fds2[0]);
    ASSERT_TRUE(keep >= 0);

    int resumed = 0;
    int result = 0;
    TFuture<void> task = [](TPoller& poller, int* fds1, int* fds2, int* resumed, int* result) -> TFuture<void> {
        std::vector<TFuture<int>> futures;
        futures.push_back(ReadByteCount(poller, fds1[0], resumed));
        futures.push_back(ReadByteCount(poller, fds2[0], resumed));
        *result = co_await Any(std::move(futures));
    }(loop.Poller(), fds1, fds2, &resumed, &result);

    for (int i = 0; i < 100 && !task.done(); ++i) {
        loop.Step();
    }
    ASSERT_TRUE(task.done());
    ASSERT_EQ(result, 1);
    ASSERT_EQ(resumed, 1);
    // The poller closes the loser's descriptor in its next iteration.
    loop.Step();
    ASSERT_TRUE(IsClosed(fds2[0]));

    // The loser's frame is gone; data arriving for it must not resume anything.
    ASSERT_EQ(write(fds2[1], "y", 1), 1);
    for (int i = 0; i < 3; ++i) {
        loop.Step();
    }
    ASSERT_EQ(resumed, 1);

    ASSERT_TRUE(IsClosed(fds1[0]));
    close(keep);
    close(fds1[1]);
    close(fds2[1]);
}
#endif // _WIN32

template<typename TPoller>
void test_remote_disconnect() {
    using TLoop = TLoop<TPoller>;
    using TSocket = typename TPoller::TSocket;
    int port = GetFreePort();
    TLoop loop;
    TAddress saddr{"127.0.0.1", port};
    TSocket socket(loop.Poller(), saddr.Domain());
    socket.Bind(saddr);
    socket.Listen();
    bool closed = false;
    bool monitored = false;

    TFuture<void> h1 = [](TPoller& poller, int port, const bool* closed, bool* monitored) -> TFuture<void>
    {
        TAddress addr{"127.0.0.1", port};
        auto clientSocket = TSocket(poller, addr.Domain());
        co_await clientSocket.Connect(addr);
        bool hungUp = co_await clientSocket.Monitor();
        *monitored = hungUp && *closed;
        co_return;
    }(loop.Poller(), port, &closed, &monitored);

    TFuture<void> h2 = [](TPoller& poller, TSocket* socket, bool* closed) -> TFuture<void>
    {
        auto clientSocket = (co_await socket->Accept()).value();
        // Monitor() must not complete while the connection is open.
        co_await poller.Sleep(std::chrono::milliseconds(100));
        *closed = true;
        clientSocket.Close();
        co_return;
    }(loop.Poller(), &socket, &closed);

    const auto deadline = TClock::now() + std::chrono::seconds(5);
    while (!(h1.done() && h2.done()) && TClock::now() < deadline) {
        loop.Step();
    }

    ASSERT_TRUE(h1.done() && h2.done());
    h1.await_resume();
    h2.await_resume();
    ASSERT_TRUE(monitored);
}

template<typename TPoller>
void test_monitor_unsupported() {
    using TSocket = typename TPoller::TSocket;
    TLoop<TPoller> loop;
    TSocket socket(loop.Poller(), AF_INET);
    for (bool direct : {false, true}) {
        bool thrown = false;
        try {
            if (direct) {
                loop.Poller().AddRemoteHup(socket.Fd(), {});
            } else {
                socket.Monitor();
            }
        } catch (const std::system_error& ex) {
            thrown = ex.code() == std::errc::operation_not_supported;
        }
        ASSERT_TRUE(thrown);
    }
}

#ifdef __linux__

#ifdef HAVE_URING
void test_uring_create() {
    TUring uring(256);
}

void test_uring_write() {
    TUring uring(256);
    char buf[1] = {'e'};
    char rbuf[1] = {'k'};
    int p[2];
    ASSERT_EQ(0, pipe(p));
    TUring::TOperation op;
    op.Handle = std::noop_coroutine();
    uring.Write(p[1], buf, 1, op);
    ASSERT_EQ(uring.Wait(), 1);
    int err = read(p[0], rbuf, 1);
    ASSERT_TRUE(rbuf[0] == 'e');
}

void test_uring_read() {
    TUring uring(256);
    char buf[1] = {'e'};
    char rbuf[1] = {'k'};
    int p[2];
    ASSERT_EQ(0, pipe(p));
    ASSERT_EQ(1, write(p[1], buf, 1));
    TUring::TOperation op;
    op.Handle = std::noop_coroutine();
    uring.Read(p[0], rbuf, 1, op);
    ASSERT_EQ(uring.Wait(), 1);
    ASSERT_TRUE(rbuf[0] == 'e');
}

void test_uring_read_more_than_write() {
    TUring uring(256);
    char buf[1] = {'e'};
    char rbuf[10] = "test test";
    int p[2];
    ASSERT_EQ(0, pipe(p));
    ASSERT_EQ(1, write(p[1], buf, 1));
    TFuture<void> h = []() -> TFuture<void> { co_return; }();
    TUring::TOperation op;
    op.Handle = h.raw();
    uring.Read(p[0], rbuf, sizeof(rbuf), op);
    ASSERT_EQ(uring.Wait(), 1);
    ASSERT_EQ(op.Result, 1);
    ASSERT_TRUE(rbuf[0] == 'e');
}

void test_uring_write_resume() {
    TUring uring(256);
    char buf[1] = {'e'};
    char rbuf[1] = {'k'};
    int p[2];
    ASSERT_EQ(0, pipe(p));
    int r = 31337;
    TUring::TOperation op;
    TFuture<void> h = [](TUring::TOperation* op, int* r) -> TFuture<void> {
        co_await std::suspend_always();
        *r = op->Result;
        co_return;
    }(&op, &r);
    op.Handle = h.raw();
    uring.Write(p[1], buf, 1, op);
    ASSERT_TRUE(!h.done());
    ASSERT_EQ(uring.Wait(), 1);
    uring.WakeupReadyHandles();
    int err = read(p[0], rbuf, 1);
    ASSERT_TRUE(rbuf[0] == 'e');
    ASSERT_EQ(r, 1);
    ASSERT_TRUE(h.done());
}

void test_uring_read_resume() {
    TUring uring(256);
    char buf[1] = {'e'};
    char rbuf[1] = {'k'};
    int p[2];
    ASSERT_EQ(0, pipe(p));
    int r = 31337;
    TUring::TOperation op;
    TFuture<void> h = [](TUring::TOperation* op, int* r) -> TFuture<void> {
        co_await std::suspend_always();
        *r = op->Result;
        co_return;
    }(&op, &r);
    ASSERT_EQ(1, write(p[1], buf, 1));
    op.Handle = h.raw();
    uring.Read(p[0], rbuf, 1, op);
    ASSERT_TRUE(!h.done());
    ASSERT_EQ(uring.Wait(), 1);
    uring.WakeupReadyHandles();
    ASSERT_TRUE(rbuf[0] == 'e');
    ASSERT_EQ(r, 1);
    ASSERT_TRUE(h.done());
}

void test_uring_file_offset() {
    TUring uring(256);
    char path[] = "/tmp/coroio_uring_offset_XXXXXX";
    int fd = mkstemp(path);
    ASSERT_TRUE(fd >= 0);
    unlink(path);

    const char data[] = "0123456789abcdefghij";
    for (int i = 0; i < 20; i += 5) {
        TUring::TOperation op;
        op.Handle = std::noop_coroutine();
        uring.Write(fd, data + i, 5, op);
        ASSERT_EQ(uring.Wait(), 1);
        uring.WakeupReadyHandles();
        ASSERT_EQ(op.Result, 5);
    }

    char check[sizeof(data)] = {};
    ASSERT_EQ(20, pread(fd, check, 20, 0));
    ASSERT_EQ(0, memcmp(check, data, 20));

    ASSERT_EQ(0, lseek(fd, 0, SEEK_SET));
    char rbuf[20] = {};
    for (int i = 0; i < 20; i += 5) {
        TUring::TOperation op;
        op.Handle = std::noop_coroutine();
        uring.Read(fd, rbuf + i, 5, op);
        ASSERT_EQ(uring.Wait(), 1);
        uring.WakeupReadyHandles();
        ASSERT_EQ(op.Result, 5);
    }
    ASSERT_EQ(0, memcmp(rbuf, data, 20));
    close(fd);
}

// Wait() without WakeupReadyHandles(): each operation still gets its own result.
void test_uring_wait_result_without_wakeup() {
    TUring uring(256);
    char rbuf[10];
    int p[2];
    ASSERT_EQ(0, pipe(p));
    TFuture<void> h1 = []() -> TFuture<void> { co_return; }();
    TFuture<void> h2 = []() -> TFuture<void> { co_return; }();
    TUring::TOperation op1, op2;
    ASSERT_EQ(1, write(p[1], "a", 1));
    op1.Handle = h1.raw();
    uring.Read(p[0], rbuf, sizeof(rbuf), op1);
    ASSERT_EQ(uring.Wait(), 1);
    ASSERT_EQ(op1.Result, 1);
    ASSERT_EQ(3, write(p[1], "bcd", 3));
    op2.Handle = h2.raw();
    uring.Read(p[0], rbuf, sizeof(rbuf), op2);
    ASSERT_EQ(uring.Wait(), 1);
    ASSERT_EQ(op2.Result, 3);
    ASSERT_EQ(op1.Result, 1);
    close(p[0]);
    close(p[1]);
}

void test_uring_no_sqe() {
    TUring uring(1);
    char rbuf[1] = {'k'};
    int p[2]; ASSERT_EQ(0, pipe(p));
    ASSERT_EQ(1, write(p[1], rbuf, 1));
    ASSERT_EQ(1, write(p[1], rbuf, 1));
    TUring::TOperation op1, op2;
    op1.Handle = std::noop_coroutine();
    uring.Read(p[0], rbuf, 1, op1);
    op2.Handle = std::noop_coroutine();
    uring.Read(p[0], rbuf, 1, op2);
    int k = uring.Wait();
    ASSERT_TRUE(k == 1 || k == 2);
    if (k == 1) {
        uring.WakeupReadyHandles();
        ASSERT_EQ(1, uring.Wait());
    }
}
#endif

#endif

namespace {

template<typename TPoller>
void StepUntilDone(TLoop<TPoller>& loop, TFuture<void>& future) {
    const auto deadline = TClock::now() + std::chrono::seconds(5);
    while (!future.done() && TClock::now() < deadline) {
        loop.Step();
    }
    ASSERT_TRUE(future.done());
    future.await_resume();
}

template<typename TSocket>
TFuture<void> AcceptInto(TSocket& listener, std::optional<TSocket>* accepted) {
    accepted->emplace((co_await listener.Accept()).value());
}

template<typename TSocket>
TFuture<void> AcceptResult(TSocket& listener, std::optional<std::expected<TSocket, int>>* result) {
    result->emplace(co_await listener.Accept());
}

template<typename TFile>
TFuture<void> ReadInto(TFile& file, char* buf, size_t size, int* got) {
    *got = co_await file.ReadSome(buf, size);
}

template<typename TFile>
TFuture<void> WriteFrom(TFile& file, const char* buf, size_t size, int* put) {
    *put = co_await file.WriteSome(buf, size);
}

template<typename TFile>
TFuture<void> IoResult(TFile& file, bool write, char* buf, size_t size, int* result) {
    try {
        *result = write ? co_await file.WriteSome(buf, size) : co_await file.ReadSome(buf, size);
    } catch (const std::system_error& ex) {
        *result = -ex.code().value();
    }
}

// Stops after the first read, waiting in the second.
template<typename TSocket>
TFuture<void> ReadTwice(TSocket& socket, char* buf, size_t size, int* got) {
    *got = co_await socket.ReadSome(buf, size);
    *got = co_await socket.ReadSome(buf, size);
}

template<typename TSocket>
TFuture<void> ReadThenDestroy(TSocket& socket, char* buf, size_t size, std::optional<TFuture<void>>* first, std::optional<TFuture<void>>* second) {
    co_await socket.ReadSome(buf, size);
    first->reset();
    second->reset();
}

// Collects the non-zero bytes until the last one.
template<typename TSocket>
TFuture<void> ReadMarkers(TSocket& socket, char last, std::string* markers) {
    char buf[4096];
    while (markers->empty() || markers->back() != last) {
        int n = co_await socket.ReadSome(buf, sizeof(buf));
        if (n == 0) {
            break;
        }
        for (int i = 0; i < n; i++) {
            if (buf[i]) {
                markers->push_back(buf[i]);
            }
        }
    }
}

template<typename TPoller>
std::pair<typename TPoller::TSocket, typename TPoller::TSocket>
ConnectedPair(TLoop<TPoller>& loop, typename TPoller::TSocket& listener, const TAddress& address) {
    using TSocket = typename TPoller::TSocket;
    TSocket client(loop.Poller(), address.Domain());
    std::optional<TSocket> server;
    auto accept = AcceptInto(listener, &server);
    auto connect = client.Connect(address);
    StepUntilDone(loop, connect);
    StepUntilDone(loop, accept);
    if (testing::Test::HasFatalFailure()) {
        return {std::move(client), TSocket()};
    }
    return {std::move(client), std::move(*server)};
}

} // namespace

// For pollers that perform the I/O themselves (io_uring, IOCP).
template<typename TPoller>
void test_destroyed_driven_reader_not_resumed() {
    using TSocket = typename TPoller::TSocket;
    TLoop<TPoller> loop;
    TAddress address{"127.0.0.1", GetFreePort()};
    TSocket listener(loop.Poller(), address.Domain());
    listener.Bind(address);
    listener.Listen();
    std::vector<std::pair<TSocket, TSocket>> pairs; // client, server
    pairs.reserve(4);
    for (int i = 0; i < 4; i++) {
        pairs.emplace_back(ConnectedPair(loop, listener, address));
        ASSERT_FALSE(testing::Test::HasFatalFailure());
    }

    for (bool submitted : {false, true}) {
        char buf[4] = {0};
        int got = -1;
        std::optional<TFuture<void>> reader{ReadInto(pairs[0].second, buf, sizeof(buf), &got)};
        if (submitted) {
            loop.Step();
        }
        reader.reset();
        ASSERT_EQ(send(pairs[0].first.Fd(), "x", 1, 0), 1);
        for (int i = 0; i < 3; i++) {
            loop.Step();
        }
        // The read was cancelled, not completed into buf: the byte is left for the next reader.
        ASSERT_EQ(got, -1);
        ASSERT_EQ(buf[0], 0);
        auto next = ReadInto(pairs[0].second, buf, sizeof(buf), &got);
        ASSERT_NO_FATAL_FAILURE(StepUntilDone(loop, next));
        ASSERT_EQ(got, 1);
        ASSERT_EQ(buf[0], 'x');
    }

    for (bool collected : {true, false}) {
        // Destroyed after the reads complete, with the completions collected or not:
        // they are dropped, and the next one still gets its own result.
        char bufs[3][4] = {};
        int got[3] = {-1, -1, -1};
        std::optional<TFuture<void>> readers[3];
        for (int i = 0; i < 3; i++) {
            readers[i].emplace(ReadInto(pairs[i].second, bufs[i], sizeof(bufs[i]), &got[i]));
        }
        loop.Step();
        ASSERT_EQ(send(pairs[0].first.Fd(), "x", 1, 0), 1);
        ASSERT_EQ(send(pairs[1].first.Fd(), "yy", 2, 0), 2);
        ASSERT_EQ(send(pairs[2].first.Fd(), "zzz", 3, 0), 3);
        if (collected) {
            loop.Poller().Poll();
        }
        readers[0].reset();
        readers[1].reset();
        if (collected) {
            loop.Poller().WakeupReadyHandles();
        }
        ASSERT_NO_FATAL_FAILURE(StepUntilDone(loop, *readers[2]));
        ASSERT_EQ(got[0], -1);
        ASSERT_EQ(got[1], -1);
        ASSERT_EQ(got[2], 3);
        ASSERT_EQ(0, memcmp(bufs[2], "zzz", 3));
    }

    {
        // Destroyed by a coroutine resumed in the same batch: one resumed before it
        // and waiting again, and one whose completion comes after it.
        char bufs[4][4] = {};
        int got[4] = {-1, -1, -1, -1};
        std::optional<TFuture<void>> again{ReadTwice(pairs[0].second, bufs[0], sizeof(bufs[0]), &got[0])};
        std::optional<TFuture<void>> after{ReadInto(pairs[2].second, bufs[2], sizeof(bufs[2]), &got[2])};
        auto destroyer = ReadThenDestroy(pairs[1].second, bufs[1], sizeof(bufs[1]), &again, &after);
        auto last = ReadInto(pairs[3].second, bufs[3], sizeof(bufs[3]), &got[3]);
        loop.Step();
        ASSERT_EQ(send(pairs[0].first.Fd(), "a", 1, 0), 1);
        ASSERT_EQ(send(pairs[1].first.Fd(), "b", 1, 0), 1);
        ASSERT_EQ(send(pairs[2].first.Fd(), "cc", 2, 0), 2);
        ASSERT_EQ(send(pairs[3].first.Fd(), "dddd", 4, 0), 4);
        ASSERT_NO_FATAL_FAILURE(StepUntilDone(loop, destroyer));
        ASSERT_NO_FATAL_FAILURE(StepUntilDone(loop, last));
        ASSERT_FALSE(again.has_value());
        ASSERT_FALSE(after.has_value());
        ASSERT_EQ(got[0], 1);
        ASSERT_EQ(got[3], 4);
        ASSERT_EQ(0, memcmp(bufs[3], "dddd", 4));
    }
}

template<typename TPoller>
void test_destroyed_driven_accept_and_connect_not_resumed() {
    using TSocket = typename TPoller::TSocket;
    TLoop<TPoller> loop;
    TAddress address{"127.0.0.1", GetFreePort()};
    TSocket listener(loop.Poller(), address.Domain());
    listener.Bind(address);
    listener.Listen();

    {
        // Destroyed while waiting: the connection is left for the next Accept.
        std::optional<TSocket> accepted;
        std::optional<TFuture<void>> accept{AcceptInto(listener, &accepted)};
        loop.Step();
        accept.reset();
        TSocket client(loop.Poller(), address.Domain());
        auto connect = client.Connect(address);
        ASSERT_NO_FATAL_FAILURE(StepUntilDone(loop, connect));
        for (int i = 0; i < 3; i++) {
            loop.Step();
        }
        ASSERT_FALSE(accepted.has_value());
        auto next = AcceptInto(listener, &accepted);
        ASSERT_NO_FATAL_FAILURE(StepUntilDone(loop, next));
        ASSERT_TRUE(accepted.has_value());
    }

    {
        // Destroyed after its completion is collected: the accepted connection is closed.
        std::optional<TSocket> accepted;
        std::optional<TFuture<void>> accept{AcceptInto(listener, &accepted)};
        loop.Step();
        TSocket client(loop.Poller(), address.Domain());
        auto [rawAddr, len] = address.RawAddr();
        connect(client.Fd(), rawAddr, len); // in progress, completes without the poller
        loop.Poller().Poll();
        accept.reset();
        loop.Poller().WakeupReadyHandles();
        ASSERT_FALSE(accepted.has_value());
        char buf[1];
        int got = -1;
        auto eof = ReadInto(client, buf, sizeof(buf), &got);
        ASSERT_NO_FATAL_FAILURE(StepUntilDone(loop, eof));
        ASSERT_EQ(got, 0);
    }

    {
        // Destroyed while connecting, kept pending by a full accept queue (see
        // test_connection_timeout): neither the completion nor the deadline resumes it.
        TAddress fullAddress{"127.0.0.1", GetFreePort()};
        TSocket full(loop.Poller(), fullAddress.Domain());
        full.Bind(fullAddress);
        full.Listen(1);
        std::vector<TSocket> clients;
        clients.reserve(16); // a pending Connect refers to its socket
        std::optional<TFuture<void>> connect;
        TTime deadline;
        for (int i = 0; i < 16 && (!connect || connect->done()); i++) {
            clients.emplace_back(loop.Poller(), fullAddress.Domain());
            deadline = TClock::now() + std::chrono::seconds(1);
            connect.emplace(clients.back().Connect(fullAddress, deadline));
            for (int j = 0; j < 3 && !connect->done(); j++) {
                loop.Step();
            }
        }
        ASSERT_FALSE(connect->done());
        connect.reset();
        while (TClock::now() < deadline + std::chrono::milliseconds(100)) {
            loop.Step();
        }
    }
}

// Many reads wait at once. The destroyed ones are found among them, and the
// others still get their own results.
template<typename TPoller>
void test_destroyed_driven_reader_among_many() {
    using TSocket = typename TPoller::TSocket;
    constexpr int count = 64;
    TLoop<TPoller> loop;
    TAddress address{"127.0.0.1", GetFreePort()};
    TSocket listener(loop.Poller(), address.Domain());
    listener.Bind(address);
    listener.Listen();
    std::vector<std::pair<TSocket, TSocket>> pairs; // client, server
    pairs.reserve(count);
    for (int i = 0; i < count; i++) {
        pairs.emplace_back(ConnectedPair(loop, listener, address));
        ASSERT_FALSE(testing::Test::HasFatalFailure());
    }

    char bufs[count][4] = {};
    int got[count];
    std::optional<TFuture<void>> readers[count];
    for (int i = 0; i < count; i++) {
        got[i] = -1;
        readers[i].emplace(ReadInto(pairs[i].second, bufs[i], sizeof(bufs[i]), &got[i]));
    }
    readers[count / 2].reset(); // not submitted yet on uring
    loop.Step();
    for (int i = 1; i < count; i++) {
        char c = 'a' + i % 26;
        ASSERT_EQ(send(pairs[i].first.Fd(), &c, 1, 0), 1);
    }
    // Waits for its own completion, taking the others meanwhile,
    readers[0].reset();
    // so this one is likely dropped from those kept for the next poll.
    readers[count - 1].reset();
    for (int i = 0; i < count; i++) {
        if (readers[i]) {
            ASSERT_NO_FATAL_FAILURE(StepUntilDone(loop, *readers[i]));
        }
    }
    for (int i = 0; i < count; i++) {
        if (i == 0 || i == count / 2 || i == count - 1) {
            ASSERT_EQ(got[i], -1);
        } else {
            ASSERT_EQ(got[i], 1);
            ASSERT_EQ(bufs[i][0], 'a' + i % 26);
        }
    }
    // Destroyed before its byte came: the byte is left for the next reader.
    auto next = ReadInto(pairs[count / 2].second, bufs[0], sizeof(bufs[0]), &got[0]);
    ASSERT_NO_FATAL_FAILURE(StepUntilDone(loop, next));
    ASSERT_EQ(got[0], 1);
    ASSERT_EQ(bufs[0][0], 'a' + (count / 2) % 26);
}

// Accept on a socket that is not listening fails. On IOCP AcceptEx fails at
// once, so nothing is posted and the awaitable has nothing to cancel.
template<typename TPoller>
void test_driven_accept_not_listening() {
    using TSocket = typename TPoller::TSocket;
    TLoop<TPoller> loop;
    TAddress address{"127.0.0.1", GetFreePort()};
    TSocket socket(loop.Poller(), address.Domain());
    socket.Bind(address);
    std::optional<TSocket> accepted;
    bool failed = false;
    auto accept = [](TSocket& socket, std::optional<TSocket>* accepted, bool* failed) -> TFuture<void> {
        try {
            accepted->emplace((co_await socket.Accept()).value());
        } catch (const std::exception&) {
            *failed = true;
        }
    }(socket, &accepted, &failed);
    ASSERT_NO_FATAL_FAILURE(StepUntilDone(loop, accept));
    ASSERT_TRUE(failed);
    ASSERT_FALSE(accepted.has_value());
}

#ifdef _WIN32
// A failed or aborted read or write gets the error in its packet, not 0 bytes
// that look like the end of the stream (#183).
void test_iocp_failed_read_write() {
    using TSocket = TIOCp::TSocket;
    TLoop<TIOCp> loop;
    loop.Poller().SetMaxDuration(std::chrono::milliseconds(10));
    TAddress address{"127.0.0.1", GetFreePort()};
    TSocket listener(loop.Poller(), address.Domain());
    listener.Bind(address);
    listener.Listen();
    const linger reset{1, 0};

    // The peer resets the connection, the socket is closed, its operations are cancelled.
    const int errors[] = {WSAECONNRESET, WSAECONNABORTED, WSA_OPERATION_ABORTED};
    for (int i = 0; i < 3; i++) {
        auto [client, server] = ConnectedPair(loop, listener, address);
        ASSERT_FALSE(testing::Test::HasFatalFailure());
        char buf[1];
        int result = 0;
        auto read = IoResult(server, false, buf, sizeof(buf), &result);
        loop.Step();
        if (i == 0) {
            ASSERT_EQ(setsockopt(client.Fd(), SOL_SOCKET, SO_LINGER, reinterpret_cast<const char*>(&reset), sizeof(reset)), 0);
            client.Close();
        } else if (i == 1) {
            server.Close();
        } else {
            loop.Poller().Cancel(server.Fd());
        }
        ASSERT_NO_FATAL_FAILURE(StepUntilDone(loop, read));
        ASSERT_EQ(result, -errors[i]);
    }

    // A write waits for the peer, which does not read, and the peer resets.
    auto [client, server] = ConnectedPair(loop, listener, address);
    ASSERT_FALSE(testing::Test::HasFatalFailure());
    std::vector<char> data(1 << 20);
    int result = 0;
    std::optional<TFuture<void>> write;
    for (int i = 0; i < 1024 && (!write || write->done()); i++) {
        write.emplace(IoResult(server, true, data.data(), data.size(), &result));
        for (int j = 0; j < 3 && !write->done(); j++) {
            loop.Step();
        }
    }
    ASSERT_FALSE(write->done());
    ASSERT_EQ(setsockopt(client.Fd(), SOL_SOCKET, SO_LINGER, reinterpret_cast<const char*>(&reset), sizeof(reset)), 0);
    client.Close();
    ASSERT_NO_FATAL_FAILURE(StepUntilDone(loop, *write));
    ASSERT_EQ(result, -WSAECONNRESET);
}

// An accept aborted by closing the listener or by Cancel(fd) returns the error
// and closes the socket it prepared, instead of throwing on its empty address.
void test_iocp_aborted_accept() {
    using TSocket = TIOCp::TSocket;
    constexpr int count = 100;
    DWORD before = 0;
    for (int i = 0; i <= count; i++) {
        if (i == 1) { // after the first one, which may set up Winsock state
            ASSERT_TRUE(GetProcessHandleCount(GetCurrentProcess(), &before));
        }
        TLoop<TIOCp> loop;
        loop.Poller().SetMaxDuration(std::chrono::milliseconds(0));
        TAddress address{"127.0.0.1", GetFreePort()};
        TSocket listener(loop.Poller(), address.Domain());
        listener.Bind(address);
        listener.Listen();
        std::optional<std::expected<TSocket, int>> result;
        auto accept = AcceptResult(listener, &result);
        loop.Step();
        if (i % 2) {
            listener.Close();
        } else {
            loop.Poller().Cancel(listener.Fd());
        }
        try {
            ASSERT_NO_FATAL_FAILURE(StepUntilDone(loop, accept));
        } catch (const std::exception& ex) {
            FAIL() << ex.what();
        }
        ASSERT_EQ(result->error_or(0), WSA_OPERATION_ABORTED);
    }
    DWORD after = 0;
    ASSERT_TRUE(GetProcessHandleCount(GetCurrentProcess(), &after));
    ASSERT_LE(after, before + count / 10);
}

namespace {

std::string TempFile(const std::string& content) {
    char dir[MAX_PATH];
    char path[MAX_PATH];
    EXPECT_TRUE(GetTempPathA(sizeof(dir), dir) > 0);
    EXPECT_TRUE(GetTempFileNameA(dir, "cio", 0, path) != 0);
    FILE* f = fopen(path, "wb");
    EXPECT_NE(f, nullptr);
    if (f) {
        EXPECT_EQ(fwrite(content.data(), 1, content.size(), f), content.size());
        fclose(f);
    }
    return path;
}

std::string FileContent(const std::string& path) {
    std::string content;
    FILE* f = fopen(path.c_str(), "rb");
    EXPECT_NE(f, nullptr);
    if (!f) {
        return content;
    }
    char buf[256];
    while (size_t n = fread(buf, 1, sizeof(buf), f)) {
        content.append(buf, n);
    }
    fclose(f);
    return content;
}

// A CRT descriptor of path, as TIOCp::TFileHandle takes: of an overlapped handle, which the
// poller associates with its port, or from _open(), which it reads and writes synchronously.
int OpenFile(const std::string& path, bool overlapped, bool append = false) {
    int fd = -1;
    if (overlapped) {
        // GENERIC_WRITE has FILE_WRITE_DATA, with which overlapped writes do not append.
        DWORD access = append ? FILE_APPEND_DATA : GENERIC_READ | GENERIC_WRITE;
        HANDLE h = CreateFileA(path.c_str(), access, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr);
        EXPECT_TRUE(h != INVALID_HANDLE_VALUE);
        fd = _open_osfhandle(reinterpret_cast<intptr_t>(h), 0);
    } else {
        fd = _open(path.c_str(), (append ? _O_WRONLY | _O_APPEND : _O_RDWR) | _O_BINARY);
    }
    EXPECT_TRUE(fd >= 0);
    return fd;
}

template<typename TFile>
TFuture<void> WriteChunks(TFile& file, std::vector<std::string> chunks, std::vector<int>* results) {
    for (const auto& chunk : chunks) {
        results->push_back(co_await file.WriteSome(chunk.data(), chunk.size()));
    }
}

// Reads chunks of up to size bytes until the end.
template<typename TFile>
TFuture<void> ReadChunks(TFile& file, size_t size, std::vector<std::string>* chunks) {
    char buf[16];
    while (int n = co_await file.ReadSome(buf, size)) {
        chunks->emplace_back(buf, n);
    }
}

} // namespace

// Reads and writes of a regular file use and advance the file pointer, as read() and write()
// do (#156), with an overlapped handle and with a synchronous one.
void test_iocp_file_read_write() {
    for (bool overlapped : {true, false}) {
        auto path = TempFile("");
        {
            TLoop<TIOCp> loop;
            int fd = OpenFile(path, overlapped);
            TIOCp::TFileHandle file(fd, loop.Poller());
            std::vector<int> written;
            auto write = WriteChunks(file, {"AAAA", "BBBB", "CCCC", "DDDD"}, &written);
            ASSERT_NO_FATAL_FAILURE(StepUntilDone(loop, write));
            ASSERT_TRUE(written == std::vector<int>({4, 4, 4, 4}));
            ASSERT_STREQ(FileContent(path).c_str(), "AAAABBBBCCCCDDDD");

            ASSERT_EQ(_lseeki64(fd, 0, SEEK_SET), 0);
            std::vector<std::string> chunks;
            auto read = ReadChunks(file, 4, &chunks);
            ASSERT_NO_FATAL_FAILURE(StepUntilDone(loop, read));
            ASSERT_TRUE(chunks == std::vector<std::string>({"AAAA", "BBBB", "CCCC", "DDDD"}));

            // Reads at and across the end of the file leave the pointer at the end, so the
            // next write leaves no hole.
            auto atEnd = ReadChunks(file, 4, &chunks);
            ASSERT_NO_FATAL_FAILURE(StepUntilDone(loop, atEnd));
            auto next = WriteChunks(file, {"EE"}, &written);
            ASSERT_NO_FATAL_FAILURE(StepUntilDone(loop, next));
            ASSERT_EQ(_lseeki64(fd, -2, SEEK_CUR), 16);
            auto across = ReadChunks(file, 4, &chunks);
            ASSERT_NO_FATAL_FAILURE(StepUntilDone(loop, across));
            ASSERT_TRUE(chunks.back() == "EE");
            auto last = WriteChunks(file, {"FF"}, &written);
            ASSERT_NO_FATAL_FAILURE(StepUntilDone(loop, last));
            ASSERT_STREQ(FileContent(path).c_str(), "AAAABBBBCCCCDDDDEEFF");
        }
        ASSERT_TRUE(DeleteFileA(path.c_str())); // fails while a handle is open
    }
}

// Writes go to the end of a file opened for appending.
void test_iocp_file_append() {
    for (bool overlapped : {true, false}) {
        auto path = TempFile("XXXX");
        {
            TLoop<TIOCp> loop;
            TIOCp::TFileHandle file(OpenFile(path, overlapped, true), loop.Poller());
            std::vector<int> written;
            auto write = WriteChunks(file, {"AAAA", "BBBB"}, &written);
            ASSERT_NO_FATAL_FAILURE(StepUntilDone(loop, write));
            ASSERT_TRUE(written == std::vector<int>({4, 4}));
        }
        ASSERT_STREQ(FileContent(path).c_str(), "XXXXAAAABBBB");
        ASSERT_TRUE(DeleteFileA(path.c_str()));
    }
}

// Close() closes the file's handle in the next iteration, and the closed TFileHandle gives EBADF.
void test_iocp_file_close() {
    for (bool overlapped : {true, false}) {
        auto path = TempFile("");
        TLoop<TIOCp> loop;
        TIOCp::TFileHandle file(OpenFile(path, overlapped), loop.Poller());
        std::vector<int> written;
        auto write = WriteChunks(file, {"AAAA"}, &written);
        ASSERT_NO_FATAL_FAILURE(StepUntilDone(loop, write));
        ASSERT_TRUE(written == std::vector<int>({4}));
        file.Close();
        loop.Step();
        // Opening without sharing fails while another handle is open.
        HANDLE h = CreateFileA(path.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, 0, nullptr);
        ASSERT_TRUE(h != INVALID_HANDLE_VALUE);
        CloseHandle(h);
        char buf[4];
        int result = 0;
        auto read = IoResult(file, false, buf, sizeof(buf), &result);
        ASSERT_NO_FATAL_FAILURE(StepUntilDone(loop, read));
        ASSERT_EQ(result, -EBADF);
        ASSERT_TRUE(DeleteFileA(path.c_str()));
    }
}

// Operations posted together take consecutive ranges of the file: two writers and two readers
// lose and repeat nothing, and the readers that stop at the end leave the pointer there.
void test_iocp_file_concurrent() {
    const std::vector<std::string> expected = {"AAAA", "BBBB", "CCCC", "DDDD"};
    for (bool overlapped : {true, false}) {
        auto path = TempFile("");
        {
            TLoop<TIOCp> loop;
            int fd = OpenFile(path, overlapped);
            TIOCp::TFileHandle file(fd, loop.Poller());
            std::vector<int> written;
            auto first = WriteChunks(file, {"AAAA", "CCCC"}, &written);
            auto second = WriteChunks(file, {"BBBB", "DDDD"}, &written);
            ASSERT_NO_FATAL_FAILURE(StepUntilDone(loop, first));
            ASSERT_NO_FATAL_FAILURE(StepUntilDone(loop, second));
            ASSERT_TRUE(written == std::vector<int>({4, 4, 4, 4}));
            std::string content = FileContent(path);
            ASSERT_EQ(content.size(), 16);
            std::vector<std::string> chunks;
            for (size_t i = 0; i < content.size(); i += 4) {
                chunks.push_back(content.substr(i, 4));
            }
            std::sort(chunks.begin(), chunks.end());
            ASSERT_TRUE(chunks == expected);

            ASSERT_EQ(_lseeki64(fd, 0, SEEK_SET), 0);
            std::vector<std::string> read[2];
            auto reader1 = ReadChunks(file, 4, &read[0]);
            auto reader2 = ReadChunks(file, 4, &read[1]);
            ASSERT_NO_FATAL_FAILURE(StepUntilDone(loop, reader1));
            ASSERT_NO_FATAL_FAILURE(StepUntilDone(loop, reader2));
            chunks = read[0];
            chunks.insert(chunks.end(), read[1].begin(), read[1].end());
            std::sort(chunks.begin(), chunks.end());
            ASSERT_TRUE(chunks == expected);
            ASSERT_EQ(_lseeki64(fd, 0, SEEK_CUR), 16);
        }
        ASSERT_TRUE(DeleteFileA(path.c_str()));
    }
}

// Pipes have no file pointer. A destroyed pending read is cancelled and leaves the data for
// the next read, a message longer than the buffer is read in parts, and a closed writer gives
// the end. A pipe without FILE_FLAG_OVERLAPPED, e.g. an inherited stdin, is read synchronously.
void test_iocp_pipe() {
    const std::string name = "\\\\.\\pipe\\coroio-test-" + std::to_string(GetCurrentProcessId());
    for (DWORD mode : {PIPE_TYPE_BYTE | PIPE_READMODE_BYTE, PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE}) {
        HANDLE server = CreateNamedPipeA(name.c_str(), PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED, mode, 1, 4096, 4096, 0, nullptr);
        ASSERT_TRUE(server != INVALID_HANDLE_VALUE);
        HANDLE client = CreateFileA(name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr);
        ASSERT_TRUE(client != INVALID_HANDLE_VALUE);
        TLoop<TIOCp> loop;
        loop.Poller().SetMaxDuration(std::chrono::milliseconds(10));
        TIOCp::TFileHandle reading(_open_osfhandle(reinterpret_cast<intptr_t>(server), 0), loop.Poller());
        TIOCp::TFileHandle writing(_open_osfhandle(reinterpret_cast<intptr_t>(client), 0), loop.Poller());

        char buf[4] = {};
        int got = -1;
        std::optional<TFuture<void>> cancelled{ReadInto(reading, buf, sizeof(buf), &got)};
        loop.Step();
        ASSERT_FALSE(cancelled->done());
        cancelled.reset();

        std::vector<int> written;
        auto write = WriteChunks(writing, {"pingpong"}, &written);
        ASSERT_NO_FATAL_FAILURE(StepUntilDone(loop, write));
        ASSERT_TRUE(written == std::vector<int>({8}));
        std::vector<std::string> chunks;
        auto read = ReadChunks(reading, 4, &chunks);
        for (int i = 0; i < 100 && chunks.size() < 2; i++) {
            loop.Step();
        }
        writing.Close();
        ASSERT_NO_FATAL_FAILURE(StepUntilDone(loop, read));
        ASSERT_EQ(got, -1);
        ASSERT_EQ(buf[0], 0);
        ASSERT_TRUE(chunks == std::vector<std::string>({"ping", "pong"}));
    }

    int p[2];
    ASSERT_EQ(_pipe(p, 4096, _O_BINARY), 0);
    TLoop<TIOCp> loop;
    TIOCp::TFileHandle reading(p[0], loop.Poller());
    TIOCp::TFileHandle writing(p[1], loop.Poller());
    std::vector<int> written;
    auto write = WriteChunks(writing, {"ping"}, &written);
    ASSERT_NO_FATAL_FAILURE(StepUntilDone(loop, write));
    writing.Close();
    loop.Step();
    std::vector<std::string> chunks;
    auto read = ReadChunks(reading, 4, &chunks);
    ASSERT_NO_FATAL_FAILURE(StepUntilDone(loop, read));
    ASSERT_TRUE(chunks == std::vector<std::string>({"ping"}));
}

std::string SocketName(int fd, bool peer) {
    sockaddr_storage addr = {};
    int len = sizeof(addr);
    auto* raw = reinterpret_cast<sockaddr*>(&addr);
    if ((peer ? getpeername(fd, raw, &len) : getsockname(fd, raw, &len)) != 0) {
        return "error " + std::to_string(WSAGetLastError());
    }
    return TAddress{raw, len}.ToString();
}

// An accepted socket has the listener's family and accept context, so its
// addresses and shutdown() work, on IPv4 and IPv6 (#158).
void test_iocp_accepted_socket() {
    using TSocket = TIOCp::TSocket;
    for (const char* host : {"127.0.0.1", "::1"}) {
        TLoop<TIOCp> loop;
        TAddress address{host, GetFreePort()};
        TSocket listener(loop.Poller(), address.Domain());
        listener.Bind(address);
        listener.Listen();
        auto [client, server] = ConnectedPair(loop, listener, address);
        ASSERT_FALSE(testing::Test::HasFatalFailure());
        ASSERT_STREQ(SocketName(server.Fd(), true).c_str(), SocketName(client.Fd(), false).c_str());
        ASSERT_STREQ(SocketName(server.Fd(), true).c_str(), server.RemoteAddr()->ToString().c_str());
        ASSERT_STREQ(SocketName(server.Fd(), false).c_str(), address.ToString().c_str());
        ASSERT_EQ(shutdown(server.Fd(), SD_SEND), 0);
        char buf[1];
        int got = -1;
        auto eof = ReadInto(client, buf, sizeof(buf), &got);
        ASSERT_NO_FATAL_FAILURE(StepUntilDone(loop, eof));
        ASSERT_EQ(got, 0);
    }
}
#endif

template<typename TPoller>
void test_accept_closed_listener() {
    using TSocket = typename TPoller::TSocket;
    TLoop<TPoller> loop;
    TSocket listener(loop.Poller(), AF_INET);
    listener.Close();
    std::optional<std::expected<TSocket, int>> result;
    auto accept = AcceptResult(listener, &result);
    try {
        ASSERT_NO_FATAL_FAILURE(StepUntilDone(loop, accept));
        FAIL() << "no exception";
    } catch (const std::system_error& ex) {
        ASSERT_EQ(ex.code().value(), EBADF);
    }
}

#ifndef _WIN32
int ConnectTo(const TAddress& address) {
    int fd = socket(address.Domain(), SOCK_STREAM, 0);
    auto [addr, len] = address.RawAddr();
    if (connect(fd, addr, len) != 0) {
        ADD_FAILURE() << "connect failed";
        close(fd);
        return -1;
    }
    return fd;
}

// Readiness of a connection that someone else accepts first is returned as EAGAIN.
template<typename TPoller>
void test_accept_after_spurious_readiness() {
    using TSocket = typename TPoller::TSocket;
    TLoop<TPoller> loop;
    TAddress address{"127.0.0.1", GetFreePort()};
    TSocket listener(loop.Poller(), address.Domain());
    listener.Bind(address);
    listener.Listen();
    std::optional<std::expected<TSocket, int>> result;
    auto accept = AcceptResult(listener, &result);
    int first = ConnectTo(address);
    ASSERT_GE(first, 0);
    loop.Poller().Poll();
    int stolen = ::accept(listener.Fd(), nullptr, nullptr);
    loop.Poller().WakeupReadyHandles();
    ASSERT_NO_FATAL_FAILURE(StepUntilDone(loop, accept));
    if (stolen >= 0) { // a completion-based poller accepts before the steal
        ASSERT_EQ(result->error_or(0), EAGAIN);
        int second = ConnectTo(address);
        ASSERT_GE(second, 0);
        auto next = AcceptResult(listener, &result);
        ASSERT_NO_FATAL_FAILURE(StepUntilDone(loop, next));
        close(second);
        close(stolen);
    }
    ASSERT_TRUE(result->has_value());
    close(first);
}

struct TOkRouter: IRouter {
    TFuture<void> HandleRequest(TRequest&, TResponse& response) override {
        co_await response.WriteBodyFull("ok");
    }
};

// The web server goes on accepting after the descriptors have run out.
template<typename TPoller>
void test_accept_after_descriptor_shortage() {
    // The detached accept loop and the handler of the refused connection are left suspended.
#if defined(__SANITIZE_ADDRESS__) && defined(__linux__)
    __lsan::ScopedDisabler lsanDisabler;
#endif
    using TSocket = typename TPoller::TSocket;
    TLoop<TPoller> loop;
    TAddress address{"127.0.0.1", GetFreePort()};
    TSocket listener(loop.Poller(), address.Domain());
    listener.Bind(address);
    listener.Listen();
    TOkRouter router;
    std::vector<std::string> log;
    TWebServer<TSocket> server(std::move(listener), router, [&log](const std::string& line) {
        log.push_back(line);
    });
    server.Start();

    // Nothing is asserted until the limit is restored: the tests share the process.
    int refused = socket(address.Domain(), SOCK_STREAM, 0);
    rlimit saved, low;
    getrlimit(RLIMIT_NOFILE, &saved);
    low = saved;
    low.rlim_cur = std::min<rlim_t>(saved.rlim_cur, refused + 32);
    setrlimit(RLIMIT_NOFILE, &low);
    std::vector<int> filler;
    for (int fd; (fd = dup(refused)) >= 0; ) {
        filler.push_back(fd);
    }
    auto [addr, len] = address.RawAddr();
    int connected = connect(refused, addr, len);
    const auto deadline = TClock::now() + std::chrono::seconds(5);
    while (log.empty() && TClock::now() < deadline) {
        loop.Step();
    }
    for (int fd : filler) {
        close(fd);
    }
    setrlimit(RLIMIT_NOFILE, &saved);
    ASSERT_EQ(connected, 0);

    int client = ConnectTo(address);
    ASSERT_GE(client, 0);

    const char request[] = "GET / HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n";
    ASSERT_EQ(send(client, request, sizeof(request) - 1, 0), sizeof(request) - 1);
    char response[16] = {};
    while (recv(client, response, sizeof(response) - 1, MSG_DONTWAIT) < 0 && TClock::now() < deadline) {
        loop.Step();
    }
    ASSERT_STREQ(response, "HTTP/1.1 200 OK");
    ASSERT_TRUE(log.front().starts_with("Accept failed: "));
    close(client);
    close(refused);
}
#endif

namespace {

TFuture<void> CountResumes(int* count) {
    while (true) {
        co_await std::suspend_always();
        ++*count;
    }
}

// Resumed by Wakeup(), posts its next operation at the same address and cancels it.
TFuture<void> RepostAndDrop(NDetail::TCompletions* completions, NDetail::TOperationState* op, bool* dropped) {
    co_await std::suspend_always();
    op->Index = 0;
    *dropped = completions->Drop(*op);
}

} // namespace

// Completions moved between the lists are still found by their positions.
void test_completions() {
    constexpr int count = 6;
    int resumed[count] = {};
    std::vector<TFuture<void>> coroutines;
    coroutines.reserve(count);
    NDetail::TOperationState ops[count];
    for (int i = 0; i < count; i++) {
        coroutines.emplace_back(CountResumes(&resumed[i]));
        ops[i].Handle = coroutines.back().raw();
    }
    NDetail::TCompletions completions;
    ASSERT_FALSE(completions.Drop(ops[0])); // pending
    for (int i = 0; i < 3; i++) {
        completions.Collect(&ops[i], 10 + i);
    }
    for (int i = 3; i < count; i++) {
        completions.Reap(&ops[i], 10 + i);
    }
    ASSERT_TRUE(completions.Drop(ops[0]));
    ASSERT_TRUE(completions.Drop(ops[4]));
    // Not delivered: the collected completions are kept, and the reaped ones join them.
    ASSERT_TRUE(completions.Carry());
    ASSERT_TRUE(completions.Drop(ops[2]));
    ASSERT_TRUE(completions.Drop(ops[5]));
    ASSERT_TRUE(completions.Carry());
    completions.Wakeup();
    int expected[count] = {0, 1, 0, 1, 0, 0};
    for (int i = 0; i < count; i++) {
        ASSERT_EQ(resumed[i], expected[i]);
    }
    ASSERT_TRUE(!ops[1].Handle);
    ASSERT_EQ(ops[1].Result, 11);
    ASSERT_EQ(ops[3].Result, 13);
    ASSERT_FALSE(completions.Carry());

    // The delivered completion is not taken for the next operation's.
    NDetail::TOperationState op;
    bool dropped = true;
    auto repost = RepostAndDrop(&completions, &op, &dropped);
    op.Handle = repost.raw();
    completions.Collect(&op, 1);
    completions.Wakeup();
    ASSERT_TRUE(repost.done());
    ASSERT_FALSE(dropped);
}

#ifdef HAVE_URING
// An operation not submitted yet is dropped without reaching the kernel, so
// nothing is consumed on behalf of the destroyed coroutine.
void test_uring_destroyed_before_submit() {
    using TSocket = TUring::TSocket;
    TLoop<TUring> loop;
    TAddress address{"127.0.0.1", GetFreePort()};
    TSocket listener(loop.Poller(), address.Domain());
    listener.Bind(address);
    listener.Listen();
    auto [client, server] = ConnectedPair(loop, listener, address);
    ASSERT_FALSE(testing::Test::HasFatalFailure());

    ASSERT_EQ(send(client.Fd(), "x", 1, 0), 1);
    char buf[4] = {0};
    int got = -1;
    std::optional<TFuture<void>> reader{ReadInto(server, buf, sizeof(buf), &got)};
    reader.reset();
    auto next = ReadInto(server, buf, sizeof(buf), &got);
    ASSERT_NO_FATAL_FAILURE(StepUntilDone(loop, next));
    ASSERT_EQ(got, 1);
    ASSERT_EQ(buf[0], 'x');

    TSocket other(loop.Poller(), address.Domain());
    auto connect = other.Connect(address);
    ASSERT_NO_FATAL_FAILURE(StepUntilDone(loop, connect));
    std::optional<TSocket> accepted;
    std::optional<TFuture<void>> accept{AcceptInto(listener, &accepted)};
    accept.reset();
    auto nextAccept = AcceptInto(listener, &accepted);
    ASSERT_NO_FATAL_FAILURE(StepUntilDone(loop, nextAccept));
    ASSERT_TRUE(accepted.has_value());
    ASSERT_EQ(send(other.Fd(), "y", 1, 0), 1);
    auto check = ReadInto(*accepted, buf, sizeof(buf), &got);
    ASSERT_NO_FATAL_FAILURE(StepUntilDone(loop, check));
    ASSERT_EQ(got, 1);
    ASSERT_EQ(buf[0], 'y');
}

void test_uring_destroyed_file_reader_and_writer() {
    TLoop<TUring> loop;
    int p[2];
    ASSERT_EQ(pipe(p), 0);
    TUring::TFileHandle in(p[0], loop.Poller());
    TUring::TFileHandle out(p[1], loop.Poller());

    // The byte comes before the read is submitted, or after.
    for (bool submitted : {false, true}) {
        char buf[4] = {0};
        int got = -1;
        std::optional<TFuture<void>> reader{ReadInto(in, buf, sizeof(buf), &got)};
        if (submitted) {
            loop.Step();
        } else {
            ASSERT_EQ(write(p[1], "x", 1), 1);
        }
        reader.reset();
        if (submitted) {
            ASSERT_EQ(write(p[1], "x", 1), 1);
        }
        for (int i = 0; i < 3; i++) {
            loop.Step();
        }
        ASSERT_EQ(got, -1);
        ASSERT_EQ(buf[0], 0);
        auto next = ReadInto(in, buf, sizeof(buf), &got);
        ASSERT_NO_FATAL_FAILURE(StepUntilDone(loop, next));
        ASSERT_EQ(got, 1);
        ASSERT_EQ(buf[0], 'x');
    }

    // Destroyed while the pipe is full: its byte is not written.
    int size = fcntl(p[1], F_GETPIPE_SZ);
    ASSERT_TRUE(size > 0);
    std::vector<char> fill(size, 0);
    ASSERT_EQ(write(p[1], fill.data(), size), size);
    int put = -1;
    std::optional<TFuture<void>> writer{WriteFrom(out, "w", 1, &put)};
    loop.Step();
    writer.reset();
    for (int done = 0; done < size; ) {
        auto n = read(p[0], fill.data(), size - done);
        ASSERT_TRUE(n > 0);
        done += n;
    }
    ASSERT_EQ(put, -1);
    auto next = WriteFrom(out, "v", 1, &put);
    ASSERT_NO_FATAL_FAILURE(StepUntilDone(loop, next));
    char buf[4] = {0};
    int got = -1;
    auto reader = ReadInto(in, buf, sizeof(buf), &got);
    ASSERT_NO_FATAL_FAILURE(StepUntilDone(loop, reader));
    ASSERT_EQ(got, 1);
    ASSERT_EQ(buf[0], 'v');
}

void test_uring_destroyed_socket_writer() {
    using TSocket = TUring::TSocket;
    TLoop<TUring> loop;
    TAddress address{"127.0.0.1", GetFreePort()};
    TSocket listener(loop.Poller(), address.Domain());
    listener.Bind(address);
    listener.Listen();
    auto [client, server] = ConnectedPair(loop, listener, address);
    ASSERT_FALSE(testing::Test::HasFatalFailure());

    char fill[4096] = {0};
    while (send(client.Fd(), fill, sizeof(fill), MSG_DONTWAIT) > 0) { }
    ASSERT_TRUE(errno == EAGAIN || errno == EWOULDBLOCK);
    int put = -1;
    std::optional<TFuture<void>> writer{WriteFrom(client, "w", 1, &put)};
    loop.Step();
    writer.reset();

    // Only the next writer's byte follows the filler.
    std::string markers;
    auto drain = ReadMarkers(server, 'v', &markers);
    auto next = WriteFrom(client, "v", 1, &put);
    ASSERT_NO_FATAL_FAILURE(StepUntilDone(loop, next));
    ASSERT_NO_FATAL_FAILURE(StepUntilDone(loop, drain));
    ASSERT_STREQ(markers.c_str(), "v");
}

// Completions collected by a Wait() not followed by WakeupReadyHandles() are
// kept by the next Wait(): a destroyed coroutine drops its completion there
// instead of waiting for one that will not come again.
void test_uring_destroyed_after_repeated_wait() {
    using TSocket = TUring::TSocket;
    TLoop<TUring> loop;
    TAddress address{"127.0.0.1", GetFreePort()};
    TSocket listener(loop.Poller(), address.Domain());
    listener.Bind(address);
    listener.Listen();
    auto [client, server] = ConnectedPair(loop, listener, address);
    ASSERT_FALSE(testing::Test::HasFatalFailure());
    auto [otherClient, otherServer] = ConnectedPair(loop, listener, address);
    ASSERT_FALSE(testing::Test::HasFatalFailure());

    char buf[4] = {0};
    int got = -1;
    char otherBuf[4] = {0};
    int otherGot = -1;
    std::optional<TFuture<void>> reader{ReadInto(server, buf, sizeof(buf), &got)};
    auto other = ReadInto(otherServer, otherBuf, sizeof(otherBuf), &otherGot);
    loop.Step();
    ASSERT_EQ(send(client.Fd(), "x", 1, 0), 1);
    ASSERT_EQ(send(otherClient.Fd(), "yy", 2, 0), 2);
    loop.Poller().Poll();
    loop.Poller().Poll();
    reader.reset();
    loop.Poller().WakeupReadyHandles();
    ASSERT_NO_FATAL_FAILURE(StepUntilDone(loop, other));
    ASSERT_EQ(got, -1);
    ASSERT_EQ(otherGot, 2);
    ASSERT_EQ(0, memcmp(otherBuf, "yy", 2));
}

struct TSmallCqUring: public TUring {
    TSmallCqUring()
        : TUring(4, 8)
    { }
};

// Cancel() reaps more completions than the CQ holds; the ones of live
// coroutines are delivered by the next Wait(), each with its own result.
void test_uring_destroyed_reader_with_full_cq() {
    TSmallCqUring uring; // room for 8 completions
    constexpr int count = 16;
    std::vector<TUring::TSocket> sockets;
    sockets.reserve(count);
    int peers[count];
    for (int i = 0; i < count; i++) {
        int sp[2];
        ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM, 0, sp), 0);
        sockets.emplace_back(sp[0], uring);
        peers[i] = sp[1];
    }
    char bufs[count][1] = {};
    int got[count];
    std::optional<TFuture<void>> readers[count];
    for (int i = 0; i < count; i++) {
        got[i] = -1;
        readers[i].emplace(ReadInto(sockets[i], bufs[i], 1, &got[i]));
    }
    uring.Wait({0, 0});
    for (int i = 0; i < count; i++) {
        char c = 'a' + i;
        ASSERT_EQ(write(peers[i], &c, 1), 1);
    }
    readers[count - 2].reset();
    readers[1].reset();
    for (int i = 0; i < 3; i++) {
        uring.Wait({0, 0});
        uring.WakeupReadyHandles();
    }
    for (int i = 0; i < count; i++) {
        if (i == 1 || i == count - 2) {
            ASSERT_EQ(got[i], -1);
        } else {
            ASSERT_EQ(got[i], 1);
            ASSERT_EQ(bufs[i][0], 'a' + i);
        }
        close(peers[i]);
    }
}

// The SQ wraps around while the reads wait: a destroyed reader is found by
// its SQ position whether its SQE is still queued or submitted already.
void test_uring_destroyed_queued_and_submitted_readers() {
    TUring uring(16); // a full SQ is submitted
    constexpr int count = 64;
    std::vector<TUring::TSocket> sockets;
    sockets.reserve(count);
    int peers[count];
    for (int i = 0; i < count; i++) {
        int sp[2];
        ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM, 0, sp), 0);
        sockets.emplace_back(sp[0], uring);
        peers[i] = sp[1];
    }
    char bufs[count][1] = {};
    int got[count];
    std::optional<TFuture<void>> readers[count];
    for (int i = 0; i < count; i++) {
        got[i] = -1;
        readers[i].emplace(ReadInto(sockets[i], bufs[i], 1, &got[i]));
    }
    // The last 16 SQEs are queued, the others are submitted.
    const int queued = count - 5;
    const int submitted = 5;
    readers[queued].reset();
    readers[submitted].reset();
    for (int i = 0; i < count; i++) {
        char c = 'a' + i % 26;
        ASSERT_EQ(write(peers[i], &c, 1), 1);
    }
    auto waiting = [&]() {
        for (auto& reader : readers) {
            if (reader && !reader->done()) {
                return true;
            }
        }
        return false;
    };
    const auto deadline = TClock::now() + std::chrono::seconds(5);
    while (waiting() && TClock::now() < deadline) {
        uring.Wait({0, 1000000});
        uring.WakeupReadyHandles();
    }
    for (int i = 0; i < count; i++) {
        char c = 'a' + i % 26;
        if (i == queued || i == submitted) {
            // Cancelled before the byte came: it is left in the socket.
            ASSERT_EQ(got[i], -1);
            char left = 0;
            ASSERT_EQ(recv(sockets[i].Fd(), &left, 1, MSG_DONTWAIT), 1);
            ASSERT_EQ(left, c);
        } else {
            ASSERT_TRUE(readers[i]->done());
            ASSERT_EQ(got[i], 1);
            ASSERT_EQ(bufs[i][0], c);
        }
        close(peers[i]);
    }
}

// Closing a socket cancels its pending read and write (CANCEL_ALL) before the
// number is released, so a descriptor opened meanwhile keeps its read (#180).
void test_uring_close_cancels_only_its_operations() {
    TLoop<TUring> loop;
    int fds[2];
    ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM, 0, fds), 0);
    int size = 4096;
    ASSERT_EQ(setsockopt(fds[0], SOL_SOCKET, SO_SNDBUF, &size, sizeof(size)), 0);
    auto handle = std::make_unique<TUring::TSocket>(fds[0], loop.Poller());
    static char data[65536];
    while (write(fds[0], data, sizeof(data)) > 0) { }
    char bufs[2] = {0, 0};
    int results[3] = {0, 0, 0};
    auto reader = IoResult(*handle, false, &bufs[0], 1, &results[0]);
    auto writer = IoResult(*handle, true, data, sizeof(data), &results[1]);
    loop.Step();
    handle.reset();
    int next[2];
    ASSERT_EQ(pipe(next), 0);
    TUring::TFileHandle nextHandle(next[0], loop.Poller());
    auto nextRead = IoResult(nextHandle, false, &bufs[1], 1, &results[2]);
    loop.Step();
    ASSERT_EQ(write(next[1], "n", 1), 1);
    ASSERT_NO_FATAL_FAILURE(StepUntilDone(loop, nextRead));
    ASSERT_EQ(results[2], 1);
    ASSERT_NO_FATAL_FAILURE(StepUntilDone(loop, reader));
    ASSERT_NO_FATAL_FAILURE(StepUntilDone(loop, writer));
    ASSERT_EQ(results[0], -ECANCELED);
    ASSERT_EQ(results[1], -ECANCELED);
    close(fds[1]);
    close(next[1]);
}

// A close cancels the pending read of its descriptor after earlier operations
// on it completed, were cancelled or were dropped before they were submitted,
// so their count goes back down.
void test_uring_close_cancels_after_finished_operations() {
    TLoop<TUring> loop;
    int p[2];
    ASSERT_EQ(pipe(p), 0);
    auto handle = std::make_unique<TUring::TFileHandle>(p[0], loop.Poller());
    char buf[1] = {0};
    int results[3] = {0, 0, 0};
    ASSERT_EQ(write(p[1], "x", 1), 1);
    auto completed = IoResult(*handle, false, buf, 1, &results[0]);
    ASSERT_NO_FATAL_FAILURE(StepUntilDone(loop, completed));
    ASSERT_EQ(results[0], 1);
    {
        auto cancelled = IoResult(*handle, false, buf, 1, &results[1]);
        loop.Step();
    }
    {
        auto dropped = IoResult(*handle, false, buf, 1, &results[1]);
    }
    auto pending = IoResult(*handle, false, buf, 1, &results[2]);
    loop.Step();
    handle.reset();
    ASSERT_NO_FATAL_FAILURE(StepUntilDone(loop, pending));
    ASSERT_EQ(results[2], -ECANCELED);
    close(p[1]);
}

// The two linked SQEs of a close are never split, even on the smallest queue.
void test_uring_closes_on_small_queues() {
    for (int size : {1, 8}) {
        TUring uring(size);
        int fds[20][2];
        std::vector<std::unique_ptr<TUring::TFileHandle>> handles;
        for (auto& pair : fds) {
            ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM, 0, pair), 0);
            handles.push_back(std::make_unique<TUring::TFileHandle>(pair[0], uring));
        }
        char buf[1] = {0};
        int result = 0;
        auto read = IoResult(*handles[0], false, buf, 1, &result);
        uring.Wait({0, 0});
        handles.clear();
        for (int i = 0; i < 100 && !read.done(); i++) {
            uring.Wait({0, 1000000});
            uring.WakeupReadyHandles();
        }
        ASSERT_EQ(result, -ECANCELED);
        for (auto& pair : fds) {
            ASSERT_TRUE(IsClosed(pair[0]));
            close(pair[1]);
        }
    }
}
#endif

void test_base64() {
    std::string data = "test string";
    std::string encoded = NNet::NUtils::Base64Encode((const unsigned char*)data.data(), data.size());
    ASSERT_STREQ(encoded.data(), "dGVzdCBzdHJpbmc=");
    ASSERT_EQ(encoded.size(), 16);

    data = "test string1";
    encoded = NNet::NUtils::Base64Encode((const unsigned char*)data.data(), data.size());
    ASSERT_STREQ(encoded.data(), "dGVzdCBzdHJpbmcx");
    ASSERT_EQ(encoded.size(), 16);

    data = "test string12";
    encoded = NNet::NUtils::Base64Encode((const unsigned char*)data.data(), data.size());
    ASSERT_STREQ(encoded.data(), "dGVzdCBzdHJpbmcxMg==");
    ASSERT_EQ(encoded.size(), 20);
}

void test_sha1() {
    std::string digest;
    std::string data = "test string";
    digest.resize(40);
    NNet::NUtils::SHA1Digest((const unsigned char*)data.data(), data.size(), (unsigned char*)digest.data());
    ASSERT_STREQ(digest.data(), "661295c9cbf9d6b2f6428414504a8deed3020641");

    data = "test string1";
    NNet::NUtils::SHA1Digest((const unsigned char*)data.data(), data.size(), (unsigned char*)digest.data());
    ASSERT_STREQ(digest.data(), "3567ba6828093bdf2a25c425bc3b6c21f7bfdc53");
}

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
#elif defined(_WIN32)
#define my_unit_poller(f) my_unit_test4(f, TSelect, TPoll, TEPoll, TIOCp)
#else
#define my_unit_poller(f) my_unit_test2(f, TSelect, TPoll)
#endif

#ifndef _WIN32
namespace {

template<typename TPoller>
void Complete(TLoop<TPoller>& loop, TFuture<void>& wait) {
    const auto deadline = TClock::now() + std::chrono::seconds(5);
    while (!wait.done() && TClock::now() < deadline) {
        loop.Step();
    }
    ASSERT_TRUE(wait.done());
    wait.await_resume();
}

template<typename TPoller>
constexpr bool kDriven = !std::is_same_v<typename TPoller::TFileHandle, TFileHandle>;

template<typename TPoller>
void test_notifier_factory() {
    TLoop<TPoller> loop;
    loop.Poller().SetMaxDuration(std::chrono::milliseconds(1));
    TPollerBase& poller = loop.Poller();
    auto notifier = poller.CreateNotifier();
    for (int i = 0; i < 1000; ++i) {
        notifier->Notify();
    }
    auto first = notifier->Wait();
    ASSERT_NO_FATAL_FAILURE(Complete(loop, first));

    auto next = notifier->Wait();
    ASSERT_FALSE(next.done());
    std::thread producer([&] { notifier->Notify(); });
    ASSERT_NO_FATAL_FAILURE(Complete(loop, next));
    producer.join();

    {
        auto cancelled = notifier->Wait();
        ASSERT_FALSE(cancelled.done());
        loop.Step();
    }
    notifier->Notify();
    auto last = notifier->Wait();
    ASSERT_NO_FATAL_FAILURE(Complete(loop, last));
}

#ifndef _WIN32
template<typename TPoller>
void test_poll_signal() {
    struct sigaction sa = {}, old;
    sa.sa_handler = [](int) {};
    sigaction(SIGUSR1, &sa, &old); // no SA_RESTART: the wait is interrupted
    TLoop<TPoller> loop;
    loop.Poller().SetMaxDuration(std::chrono::seconds(5));
    pthread_t self = pthread_self();
    std::thread t([self] {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        pthread_kill(self, SIGUSR1);
    });
    auto start = std::chrono::steady_clock::now();
    EXPECT_NO_THROW(loop.Poller().Poll()); // must not throw; non-fatal so the join below runs
    t.join();
    sigaction(SIGUSR1, &old, nullptr);
    ASSERT_TRUE(std::chrono::steady_clock::now() - start < std::chrono::seconds(4));
}

#endif

template<typename TPoller>
void test_notifier_wait_signal() {
    TLoop<TPoller> loop;
    loop.Poller().SetMaxDuration(std::chrono::milliseconds(1));
    TNotifier notifier(loop.Poller());
    auto wait = notifier.Wait();
    ASSERT_FALSE(wait.done());
    notifier.Notify();
    ASSERT_NO_FATAL_FAILURE(Complete(loop, wait));

    auto next = notifier.Wait();
    ASSERT_FALSE(next.done());
    notifier.Notify();
    ASSERT_NO_FATAL_FAILURE(Complete(loop, next));
}

template<typename TPoller>
void test_notifier_notify_before_wait() {
    TLoop<TPoller> loop;
    TNotifier notifier(loop.Poller());
    notifier.Notify();
    auto wait = notifier.Wait();
    if constexpr (!kDriven<TPoller>) {
        ASSERT_TRUE(wait.done());
    }
    ASSERT_NO_FATAL_FAILURE(Complete(loop, wait));
}

template<typename TPoller>
void test_notifier_coalesces() {
    TLoop<TPoller> loop;
    TNotifier notifier(loop.Poller());
    for (int i = 0; i < 10000; ++i) {
        notifier.Notify();
    }
    auto wait = notifier.Wait();
    if constexpr (!kDriven<TPoller>) {
        ASSERT_TRUE(wait.done());
    }
    ASSERT_NO_FATAL_FAILURE(Complete(loop, wait));
    auto next = notifier.Wait();
    ASSERT_FALSE(next.done());
}

template<typename TPoller>
void test_notifier_concurrent_producers() {
    TLoop<TPoller> loop;
    TNotifier notifier(loop.Poller());
    constexpr size_t producerCount = 8;
    std::barrier start(producerCount);
    std::vector<std::jthread> producers;
    for (size_t i = 0; i < producerCount; ++i) {
        producers.emplace_back([&] {
            start.arrive_and_wait();
            for (int j = 0; j < 10000; ++j) {
                notifier.Notify();
            }
        });
    }
    producers.clear();
    auto wait = notifier.Wait();
    if constexpr (!kDriven<TPoller>) {
        ASSERT_TRUE(wait.done());
    }
    ASSERT_NO_FATAL_FAILURE(Complete(loop, wait));
    auto next = notifier.Wait();
    ASSERT_FALSE(next.done());
}

TFuture<void> Observe(INotifier& notifier, const int& payload, int& observed) {
    co_await notifier.Wait();
    observed = payload;
}

template<typename TPoller>
void test_notifier_cross_thread_wakeup() {
    TLoop<TPoller> loop;
    loop.Poller().SetMaxDuration(std::chrono::milliseconds(10));
    TNotifier notifier(loop.Poller());
    int payload = 0;
    int observed = 0;
    auto wait = Observe(notifier, payload, observed);
    std::jthread producer([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        payload = 42;
        notifier.Notify();
    });
    ASSERT_NO_FATAL_FAILURE(Complete(loop, wait));
    ASSERT_EQ(observed, 42);
}

TFuture<void> Drain(INotifier& notifier, const std::atomic<int>& published, int total) {
    int consumed = 0;
    while (consumed != total) {
        co_await notifier.Wait();
        consumed = published.load(std::memory_order_acquire);
    }
}

template<typename TPoller>
void test_notifier_notify_while_draining() {
    TLoop<TPoller> loop;
    loop.Poller().SetMaxDuration(std::chrono::milliseconds(1));
    TNotifier notifier(loop.Poller());
    constexpr int producerCount = 4;
    constexpr int perProducer = 10000;
    std::atomic<int> published = 0;
    auto wait = Drain(notifier, published, producerCount * perProducer);
    std::vector<std::jthread> producers;
    for (int i = 0; i < producerCount; ++i) {
        producers.emplace_back([&] {
            for (int j = 0; j < perProducer; ++j) {
                published.fetch_add(1, std::memory_order_release);
                notifier.Notify();
                if (j % 16 == 0) {
                    std::this_thread::yield();
                }
            }
        });
    }
    ASSERT_NO_FATAL_FAILURE(Complete(loop, wait));
    producers.clear();
    ASSERT_EQ(published.load(), producerCount * perProducer);
}

template<typename TPoller>
void test_notifier_rejects_second_listener() {
    TLoop<TPoller> loop;
    loop.Poller().SetMaxDuration(std::chrono::milliseconds(1));
    TNotifier notifier(loop.Poller());
    auto first = notifier.Wait();
    auto second = notifier.Wait();
    ASSERT_TRUE(second.done());
    bool rejected = false;
    try {
        second.await_resume();
    } catch (const std::logic_error&) {
        rejected = true;
    }
    ASSERT_TRUE(rejected);
    notifier.Notify();
    ASSERT_NO_FATAL_FAILURE(Complete(loop, first));
}

template<typename TPoller>
void test_notifier_interface() {
    TLoop<TPoller> loop;
    loop.Poller().SetMaxDuration(std::chrono::milliseconds(1));
    std::unique_ptr<INotifier> notifier = std::make_unique<TNotifier<TPoller>>(loop.Poller());
    auto wait = notifier->Wait();
    ASSERT_FALSE(wait.done());
    notifier->Notify();
    ASSERT_NO_FATAL_FAILURE(Complete(loop, wait));
    auto next = notifier->Wait();
    ASSERT_FALSE(next.done());
}

template<typename TPoller>
void test_notifier_cancel_wait() {
    TLoop<TPoller> loop;
    loop.Poller().SetMaxDuration(std::chrono::milliseconds(0));
    TNotifier notifier(loop.Poller());
    {
        auto cancelled = notifier.Wait();
        loop.Step();
        ASSERT_FALSE(cancelled.done());
    }
    loop.Step();
    auto wait = notifier.Wait();
    notifier.Notify();
    ASSERT_NO_FATAL_FAILURE(Complete(loop, wait));
}

TFuture<void> CancelNotifierWait(
    TPollerBase& poller,
    std::optional<TFuture<void>>& wait)
{
    co_await poller.Sleep(TClock::now());
    wait.reset();
}

template<typename TPoller>
void test_notifier_cancel_ready_from_timer() {
    TLoop<TPoller> loop;
    loop.Poller().SetMaxDuration(std::chrono::milliseconds(0));
    TNotifier notifier(loop.Poller());
    std::optional<TFuture<void>> wait{notifier.Wait()};
    auto cancel = CancelNotifierWait(loop.Poller(), wait);
    notifier.Notify();
    loop.Step();
    ASSERT_TRUE(cancel.done());
    cancel.await_resume();
    ASSERT_FALSE(wait.has_value());

    auto next = notifier.Wait();
    if constexpr (!kDriven<TPoller>) {
        ASSERT_TRUE(next.done());
    }
    ASSERT_NO_FATAL_FAILURE(Complete(loop, next));
    loop.Step();
}

template<typename TPoller>
void test_notifier_cancel_collected_event() {
    TLoop<TPoller> loop;
    loop.Poller().SetMaxDuration(std::chrono::milliseconds(0));
    TNotifier notifier(loop.Poller());
    std::optional<TFuture<void>> wait{notifier.Wait()};
    notifier.Notify();
    loop.Poller().Poll();
    wait.reset();

    auto next = notifier.Wait();
    if constexpr (!kDriven<TPoller>) {
        ASSERT_TRUE(next.done());
    }
    ASSERT_NO_FATAL_FAILURE(Complete(loop, next));
    auto pending = notifier.Wait();
    loop.Poller().WakeupReadyHandles();
    ASSERT_FALSE(pending.done());
    notifier.Notify();
    ASSERT_NO_FATAL_FAILURE(Complete(loop, pending));
}

template<typename TPoller>
void test_notifier_cancel_retains_signal() {
    TLoop<TPoller> loop;
    loop.Poller().SetMaxDuration(std::chrono::milliseconds(1));
    TNotifier notifier(loop.Poller());
    std::optional<TFuture<void>> wait{notifier.Wait()};
    notifier.Notify();
    loop.Poller().Poll();
    wait.reset();
    // No new Notify(): the signal sent before the cancel must still be delivered.
    auto next = notifier.Wait();
    ASSERT_NO_FATAL_FAILURE(Complete(loop, next));
}

int CountOpenFds() {
    int count = 0;
    for (int fd = 0; fd < 1024; ++fd) {
        if (fcntl(fd, F_GETFD) >= 0) {
            ++count;
        }
    }
    return count;
}

template<typename TPoller>
void test_notifier_closes_descriptors() {
    TLoop<TPoller> loop;
    loop.Poller().SetMaxDuration(std::chrono::milliseconds(0));
    const int before = CountOpenFds();
    for (int mode = 0; mode < 3; ++mode) {
        {
            TNotifier notifier(loop.Poller());
            if (mode > 0) {
                auto wait = notifier.Wait();
                if (mode == 2) {
                    notifier.Notify();
                    loop.Step();
                }
            }
        }
        loop.Step();
        ASSERT_EQ(CountOpenFds(), before);
    }
}

template<typename TPoller>
void test_notifier_destroy_before_poll() {
    TLoop<TPoller> loop;
    loop.Poller().SetMaxDuration(std::chrono::milliseconds(0));
    for (bool registered : {false, true}) {
        {
            TNotifier notifier(loop.Poller());
            auto wait = notifier.Wait();
            if (registered) {
                loop.Step();
            }
        }
        loop.Step();
        TNotifier replacement(loop.Poller());
        auto wait = replacement.Wait();
        replacement.Notify();
        ASSERT_NO_FATAL_FAILURE(Complete(loop, wait));
    }
    loop.Step();
}

void SetNonBlocking(int fd) {
    int flags = fcntl(fd, F_GETFL);
    ASSERT_TRUE(flags >= 0);
    ASSERT_EQ(fcntl(fd, F_SETFL, flags | O_NONBLOCK), 0);
}

void FillSendBuffer(int fd) {
    char buf[4096] = {0};
    for (size_t size : {sizeof(buf), size_t(1)}) {
        while (write(fd, buf, size) > 0) { }
        ASSERT_TRUE(errno == EAGAIN || errno == EWOULDBLOCK);
    }
}

void Drain(int fd) {
    char buf[4096];
    while (read(fd, buf, sizeof(buf)) > 0) { }
}

// Gives a waiter on the other end something to read, or room to write.
void MakeReady(bool write, int peer) {
    if (write) {
        Drain(peer);
    } else {
        ASSERT_EQ(::write(peer, "r", 1), 1);
    }
}

template<typename TFileHandle>
TFuture<void> ReadByte(TFileHandle& handle, char* byte) {
    co_await handle.ReadSome(byte, 1);
}

template<typename TFileHandle>
TFuture<void> WriteByte(TFileHandle& handle) {
    char byte = 'w';
    co_await handle.WriteSome(&byte, 1);
}

// The inner frame, the one the poller resumes, is freed as soon as it completes.
template<typename TFileHandle>
TFuture<void> CountRead(TFileHandle& handle, char* byte, int* resumed) {
    try {
        co_await ReadByte(handle, byte);
    } catch (const std::system_error&) {
        // ECONNRESET after hangup
    }
    ++*resumed;
}

template<typename TFileHandle>
TFuture<void> CountWrite(TFileHandle& handle, int* resumed) {
    try {
        co_await WriteByte(handle);
    } catch (const std::system_error&) {
        // EPIPE after hangup
    }
    ++*resumed;
}

template<typename TPoller>
void test_destroyed_waiter_not_resumed() {
    using TFileHandle = typename TPoller::TFileHandle;
    enum { PENDING, REGISTERED, COLLECTED, CANCELLED_BY_TIMER, REPLACED };
    TLoop<TPoller> loop;
    loop.Poller().SetMaxDuration(std::chrono::milliseconds(0));
    for (bool write : {false, true}) {
        for (int stage : {PENDING, REGISTERED, COLLECTED, CANCELLED_BY_TIMER, REPLACED}) {
            int fds[2];
            ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM, 0, fds), 0);
            TFileHandle handle(fds[0], loop.Poller());
            ASSERT_NO_FATAL_FAILURE(SetNonBlocking(fds[1]));
            char byte = 0;
            auto wait = [&]() {
                return write ? WriteByte(handle) : ReadByte(handle, &byte);
            };
            if (write) {
                ASSERT_NO_FATAL_FAILURE(FillSendBuffer(fds[0]));
            }
            std::optional<TFuture<void>> waiter{wait()};
            ASSERT_FALSE(waiter->done());
            if (stage != PENDING) {
                loop.Step();
            }
            switch (stage) {
            case PENDING:
            case REGISTERED:
                waiter.reset();
                ASSERT_NO_FATAL_FAILURE(MakeReady(write, fds[1]));
                loop.Step();
                loop.Step();
                break;
            case COLLECTED:
                ASSERT_NO_FATAL_FAILURE(MakeReady(write, fds[1]));
                loop.Poller().Poll();
                waiter.reset();
                loop.Poller().WakeupReadyHandles();
                break;
            case CANCELLED_BY_TIMER: {
                auto cancel = CancelNotifierWait(loop.Poller(), waiter);
                ASSERT_NO_FATAL_FAILURE(MakeReady(write, fds[1]));
                loop.Step();
                ASSERT_TRUE(cancel.done());
                cancel.await_resume();
                ASSERT_FALSE(waiter.has_value());
                break;
            }
            case REPLACED:
                // The new waiter registers before the old one is destroyed.
                *waiter = wait();
                ASSERT_NO_FATAL_FAILURE(MakeReady(write, fds[1]));
                ASSERT_NO_FATAL_FAILURE(Complete(loop, *waiter));
                break;
            }

            // The descriptor still serves the next waiter.
            if (write) {
                ASSERT_NO_FATAL_FAILURE(FillSendBuffer(fds[0]));
            } else {
                Drain(fds[0]);
            }
            auto next = wait();
            ASSERT_FALSE(next.done());
            loop.Step();
            ASSERT_NO_FATAL_FAILURE(MakeReady(write, fds[1]));
            ASSERT_NO_FATAL_FAILURE(Complete(loop, next));
            close(fds[1]);
        }
    }
}

template<typename TPoller>
void test_reused_descriptor_wakes_new_waiter() {
    using TFileHandle = typename TPoller::TFileHandle;
    TLoop<TPoller> loop;
    loop.Poller().SetMaxDuration(std::chrono::milliseconds(0));
    // shared: the old description stays open in another process, like a forked child
    for (bool shared : {false, true}) {
        for (bool registered : {false, true}) {
            // Closes the descriptors of the previous round, so that the number below is reused.
            loop.Step();
            int oldFds[2];
            ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM, 0, oldFds), 0);
            auto oldHandle = std::make_unique<TFileHandle>(oldFds[0], loop.Poller());
            char oldByte = 0;
            int oldResumed = 0;
            auto oldWait = CountRead(*oldHandle, &oldByte, &oldResumed);
            if (registered) {
                loop.Step();
            }
            int kept = shared ? fcntl(oldFds[0], F_DUPFD, 64) : -1;
            oldHandle.reset();
            // The poller closes the descriptor in its next iteration.
            loop.Step();

            int newFds[2];
            ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM, 0, newFds), 0);
            ASSERT_EQ(newFds[0], oldFds[0]);
            TFileHandle newHandle(newFds[0], loop.Poller());
            char newByte = 0;
            int newResumed = 0;
            auto newWait = CountRead(newHandle, &newByte, &newResumed);
            if (shared) {
                ASSERT_EQ(write(oldFds[1], "o", 1), 1);
            }
            ASSERT_EQ(write(newFds[1], "n", 1), 1);
            ASSERT_NO_FATAL_FAILURE(Complete(loop, newWait));
            loop.Step();
            loop.Step();
            ASSERT_EQ(newResumed, 1);
            ASSERT_EQ(newByte, 'n');
            ASSERT_EQ(oldResumed, 0);
            ASSERT_FALSE(oldWait.done());

            if (kept >= 0) {
                close(kept);
            }
            close(oldFds[1]);
            close(newFds[1]);
        }
    }
}

// The file stays open in a dup (as in a forked child) after the handle is
// closed: its epoll registration must not keep firing (#150).
template<typename TPoller>
void test_close_unregisters_shared_file() {
    using TFileHandle = typename TPoller::TFileHandle;
    TLoop<TPoller> loop;
    loop.Poller().SetMaxDuration(std::chrono::milliseconds(0));
    int fds[2];
    ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM, 0, fds), 0);
    auto handle = std::make_unique<TFileHandle>(fds[0], loop.Poller());
    char byte = 0;
    auto wait = ReadByte(*handle, &byte);
    loop.Step();
    int holder = dup(fds[0]);
    ASSERT_TRUE(holder >= 0);
    ASSERT_EQ(write(fds[1], "x", 1), 1);
    handle.reset();
    loop.Step();
    // With nothing registered, each step waits for the whole 10 ms timeout.
    loop.Poller().SetMaxDuration(std::chrono::milliseconds(10));
    int steps = 0;
    for (auto deadline = TClock::now() + std::chrono::milliseconds(100); TClock::now() < deadline; steps++) {
        loop.Step();
    }
    close(holder);
    close(fds[1]);
    ASSERT_FALSE(wait.done());
    ASSERT_TRUE(steps < 50);
}

template<typename TFileHandle>
TFuture<void> WaitAndClose(std::unique_ptr<TFileHandle>& handle, bool write, int* resumed) {
    char byte = 'w';
    if (write) {
        co_await handle->WriteSome(&byte, 1);
    } else {
        co_await handle->ReadSome(&byte, 1);
    }
    ++*resumed;
    handle.reset();
}

// Events collected for a descriptor are dropped once it is closed: by the first
// of two ready waiters to be woken, or by a timer, which fires in Poll() after
// the events are collected.
template<typename TPoller>
void test_close_skips_collected_events() {
    using TFileHandle = typename TPoller::TFileHandle;
    for (bool timer : {false, true}) {
        TLoop<TPoller> loop;
        loop.Poller().SetMaxDuration(std::chrono::milliseconds(0));
        int fds[2];
        ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM, 0, fds), 0);
        ASSERT_NO_FATAL_FAILURE(SetNonBlocking(fds[1]));
        auto handle = std::make_unique<TFileHandle>(fds[0], loop.Poller());
        ASSERT_NO_FATAL_FAILURE(FillSendBuffer(fds[0]));
        int resumed = 0;
        auto reader = WaitAndClose(handle, false, &resumed);
        auto writer = WaitAndClose(handle, true, &resumed);
        loop.Step();
        ASSERT_NO_FATAL_FAILURE(MakeReady(false, fds[1]));
        ASSERT_NO_FATAL_FAILURE(MakeReady(true, fds[1]));
        std::optional<TFuture<void>> closer;
        if (timer) {
            closer.emplace([](TPoller& poller, std::unique_ptr<TFileHandle>& handle) -> TFuture<void> {
                co_await poller.Yield();
                handle.reset();
            }(loop.Poller(), handle));
        }
        for (int i = 0; i < 3; i++) {
            loop.Step();
        }
        ASSERT_EQ(resumed, timer ? 0 : 1);
        ASSERT_TRUE(IsClosed(fds[0]));
        close(fds[1]);
    }
}

// A closed listener's address is released by the next iteration: rebinding
// it before co_await Yield() fails with EADDRINUSE, after it works.
template<typename TPoller>
void test_rebind_after_close_and_yield() {
    TLoop<TPoller> loop;
    TAddress address{"127.0.0.1", GetFreePort()};
    auto task = [](TPoller& poller, TAddress address) -> TFuture<void> {
        auto listener = std::make_unique<typename TPoller::TSocket>(poller, address.Domain());
        listener->Bind(address);
        listener->Listen();
        listener.reset();
        co_await poller.Yield();
        typename TPoller::TSocket next(poller, address.Domain());
        next.Bind(address);
        next.Listen();
    }(loop.Poller(), address);
    ASSERT_NO_FATAL_FAILURE(StepUntilDone(loop, task));
}

// A coroutine that keeps yielding leaves the loop to a descriptor read and a timer
template<typename TPoller>
void test_yield_does_not_starve() {
    TLoop<TPoller> loop;
    TNotifier notifier(loop.Poller());
    uint64_t yields = 0;
    bool stop = false;
    // Bounded: if it starved the loop, it would end first, and the check below would see it
    auto yielder = [](TPoller& poller, const bool& stop, uint64_t& yields) -> TFuture<void> {
        while (!stop && yields < 1000000) {
            co_await poller.Yield();
            ++yields;
        }
    }(loop.Poller(), stop, yields);
    auto read = notifier.Wait();
    bool fired = false;
    auto timer = [](TPoller& poller, bool& fired) -> TFuture<void> {
        co_await poller.Sleep(std::chrono::milliseconds(5));
        fired = true;
    }(loop.Poller(), fired);
    notifier.Notify();
    const auto deadline = TClock::now() + std::chrono::seconds(5);
    while (!(read.done() && fired) && TClock::now() < deadline) {
        loop.Step();
    }
    ASSERT_TRUE(read.done());
    read.await_resume();
    ASSERT_TRUE(fired);
    ASSERT_FALSE(yielder.done());
    ASSERT_GT(yields, 0u);
    stop = true;
    loop.Step();
    ASSERT_TRUE(yielder.done());
}

#ifdef __linux__
// A close applied before Poll() throws is not applied again once its number is reused.
void test_epoll_close_applied_once_after_throw() {
    TLoop<TEPoll> loop;
    loop.Poller().SetMaxDuration(std::chrono::milliseconds(0));
    char path[] = "/tmp/coroio_close_XXXXXX";
    int file = mkstemp(path);
    unlink(path);
    int fds[2], again[2];
    ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM, 0, fds), 0);
    loop.Poller().Close(fds[0], TEvent::CLOSE_SOCKET);
    loop.Poller().AddRead(file, std::noop_coroutine()); // EPOLL_CTL_ADD fails with EPERM, after the close
    bool threw = false;
    try {
        loop.Step();
    } catch (const std::system_error&) {
        threw = true;
    }
    ASSERT_TRUE(threw);
    ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM, 0, again), 0);
    ASSERT_EQ(again[0], fds[0]);
    loop.Step();
    ASSERT_FALSE(IsClosed(again[0]));
    for (int fd : {again[0], again[1], fds[1], file}) {
        close(fd);
    }
}
#endif

template<typename TSocket>
TFuture<void> AcceptOne(TSocket& listener) {
    co_await listener.Accept();
}

template<typename TSocket>
TFuture<void> ConnectUntil(TSocket& socket, TAddress address, TTime deadline) {
    co_await socket.Connect(address, deadline);
}

template<typename TSocket>
TFuture<void> CountConnect(TSocket& socket, TAddress address, TTime deadline, int* resumed) {
    try {
        co_await ConnectUntil(socket, address, deadline);
    } catch (const std::system_error&) {
        // timed out
    }
    ++*resumed;
}

template<typename TPoller>
void test_destroyed_accept_and_connect_not_resumed() {
    using TSocket = typename TPoller::TSocket;
    TLoop<TPoller> loop;
    loop.Poller().SetMaxDuration(std::chrono::milliseconds(0));
    TAddress address{"127.0.0.1", GetFreePort()};
    TSocket listener(loop.Poller(), address.Domain());
    listener.Bind(address);
    listener.Listen();

    std::optional<TFuture<void>> accept{AcceptOne(listener)};
    loop.Step();
    accept.reset();
    TSocket client(loop.Poller(), address.Domain());
    std::optional<TFuture<void>> connect{ConnectUntil(client, address, TTime::max())};
    connect.reset();
    for (int i = 0; i < 3; i++) {
        loop.Step();
    }

    // The timer fires in the same iteration in which the connection is writable.
    TSocket other(loop.Poller(), address.Domain());
    int resumed = 0;
    auto timedOut = CountConnect(other, address, TClock::now(), &resumed);
    for (int i = 0; i < 3; i++) {
        loop.Step();
    }
    ASSERT_TRUE(timedOut.done());
    ASSERT_EQ(resumed, 1);
}

template<typename TPoller>
void test_reuse_after_closing_several() {
    using TFileHandle = typename TPoller::TFileHandle;
    TLoop<TPoller> loop;
    loop.Poller().SetMaxDuration(std::chrono::milliseconds(0));
    int oldFds[2][2];
    std::unique_ptr<TFileHandle> oldHandles[2];
    std::optional<TFuture<void>> oldWaits[2];
    char oldBytes[2] = {0};
    for (int i = 0; i < 2; i++) {
        ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM, 0, oldFds[i]), 0);
        oldHandles[i] = std::make_unique<TFileHandle>(oldFds[i][0], loop.Poller());
        oldWaits[i].emplace(ReadByte(*oldHandles[i], &oldBytes[i]));
    }
    loop.Step();
    // Both registrations are removed in one iteration, the later one first.
    oldHandles[1].reset();
    oldHandles[0].reset();
    loop.Step();

    int newFds[2];
    ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM, 0, newFds), 0);
    TFileHandle newHandles[2] = {{newFds[0], loop.Poller()}, {newFds[1], loop.Poller()}};
    char newBytes[2] = {0};
    int resumed[2] = {0};
    TFuture<void> newWaits[2] = {
        CountRead(newHandles[0], &newBytes[0], &resumed[0]),
        CountRead(newHandles[1], &newBytes[1], &resumed[1]),
    };
    loop.Step();
    ASSERT_EQ(write(newFds[0], "0", 1), 1);
    ASSERT_EQ(write(newFds[1], "1", 1), 1);
    ASSERT_NO_FATAL_FAILURE(Complete(loop, newWaits[0]));
    ASSERT_NO_FATAL_FAILURE(Complete(loop, newWaits[1]));
    ASSERT_EQ(newBytes[0], '1');
    ASSERT_EQ(newBytes[1], '0');
    ASSERT_FALSE(oldWaits[0]->done());
    ASSERT_FALSE(oldWaits[1]->done());

    close(oldFds[0][1]);
    close(oldFds[1][1]);
}

template<typename TPoller>
void test_hangup_wakes_reader_and_writer_once() {
    using TFileHandle = typename TPoller::TFileHandle;
    TLoop<TPoller> loop;
    loop.Poller().SetMaxDuration(std::chrono::milliseconds(0));
    int fds[2];
    ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM, 0, fds), 0);
    TFileHandle handle(fds[0], loop.Poller());
    ASSERT_NO_FATAL_FAILURE(FillSendBuffer(fds[0]));
    char byte = 0;
    int reads = 0;
    int writes = 0;
    auto reader = CountRead(handle, &byte, &reads);
    auto writer = CountWrite(handle, &writes);
    loop.Step();
    close(fds[1]);
    const auto deadline = TClock::now() + std::chrono::seconds(5);
    while (!(reader.done() && writer.done()) && TClock::now() < deadline) {
        loop.Step();
    }
    loop.Step();
    loop.Step();
    ASSERT_EQ(reads, 1);
    ASSERT_EQ(writes, 1);
}

template<typename TPoller>
void test_reader_beside_blocked_writer() {
    using TFileHandle = typename TPoller::TFileHandle;
    TLoop<TPoller> loop;
    loop.Poller().SetMaxDuration(std::chrono::milliseconds(0));
    // The writer registers in the same iteration as the reader, or in the next one.
    for (bool sameIteration : {true, false}) {
        int fds[2];
        ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM, 0, fds), 0);
        TFileHandle handle(fds[0], loop.Poller());
        ASSERT_NO_FATAL_FAILURE(SetNonBlocking(fds[1]));
        ASSERT_NO_FATAL_FAILURE(FillSendBuffer(fds[0]));
        char byte = 0;
        int reads = 0;
        int writes = 0;
        auto reader = CountRead(handle, &byte, &reads);
        if (!sameIteration) {
            loop.Step();
        }
        auto writer = CountWrite(handle, &writes);
        loop.Step();

        ASSERT_EQ(write(fds[1], "r", 1), 1);
        ASSERT_NO_FATAL_FAILURE(Complete(loop, reader));
        ASSERT_EQ(byte, 'r');
        ASSERT_FALSE(writer.done());
        Drain(fds[1]);
        ASSERT_NO_FATAL_FAILURE(Complete(loop, writer));
        ASSERT_EQ(reads, 1);
        ASSERT_EQ(writes, 1);
        close(fds[1]);
    }
}

template<typename TFileHandle>
TFuture<void> WaitHangup(TFileHandle& handle) {
    co_await handle.Monitor();
}

template<typename TFileHandle>
TFuture<void> CountHangup(TFileHandle& handle, int* resumed) {
    co_await WaitHangup(handle);
    ++*resumed;
}

template<typename TPoller>
void test_monitor_with_reader_and_writer() {
    using TFileHandle = typename TPoller::TFileHandle;
    TLoop<TPoller> loop;
    loop.Poller().SetMaxDuration(std::chrono::milliseconds(0));
    int fds[2];
    ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM, 0, fds), 0);
    TFileHandle handle(fds[0], loop.Poller());
    ASSERT_NO_FATAL_FAILURE(SetNonBlocking(fds[1]));
    ASSERT_NO_FATAL_FAILURE(FillSendBuffer(fds[0]));
    char byte = 0;
    int hangups = 0;
    int reads = 0;
    int writes = 0;
    auto monitor = CountHangup(handle, &hangups);
    loop.Step();
    // Both join the registered monitor in one iteration.
    auto reader = CountRead(handle, &byte, &reads);
    auto writer = CountWrite(handle, &writes);
    loop.Step();

    // Data and room to write wake only their own waiters.
    ASSERT_EQ(write(fds[1], "r", 1), 1);
    ASSERT_NO_FATAL_FAILURE(Complete(loop, reader));
    ASSERT_EQ(byte, 'r');
    Drain(fds[1]);
    ASSERT_NO_FATAL_FAILURE(Complete(loop, writer));
    loop.Step();
    loop.Step();
    ASSERT_FALSE(monitor.done());

    // The hang-up wakes the monitor and a new reader, each once.
    auto last = CountRead(handle, &byte, &reads);
    loop.Step();
    close(fds[1]);
    ASSERT_NO_FATAL_FAILURE(Complete(loop, monitor));
    ASSERT_NO_FATAL_FAILURE(Complete(loop, last));
    loop.Step();
    loop.Step();
    ASSERT_EQ(hangups, 1);
    ASSERT_EQ(reads, 2);
    ASSERT_EQ(writes, 1);
}

template<typename TPoller>
void test_monitor_ignores_unread_data() {
    using TFileHandle = typename TPoller::TFileHandle;
    TLoop<TPoller> loop;
    loop.Poller().SetMaxDuration(std::chrono::milliseconds(50));
    int fds[2];
    ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM, 0, fds), 0);
    TFileHandle handle(fds[0], loop.Poller());
    int hangups = 0;
    auto monitor = CountHangup(handle, &hangups);
    loop.Step();
    ASSERT_EQ(write(fds[1], "x", 1), 1);
    loop.Step();
    // The byte nobody reads must not make every poll return at once.
    auto start = TClock::now();
    loop.Step();
    ASSERT_TRUE(TClock::now() - start >= std::chrono::milliseconds(25));
    ASSERT_FALSE(monitor.done());

    close(fds[1]);
    ASSERT_NO_FATAL_FAILURE(Complete(loop, monitor));
    ASSERT_EQ(hangups, 1);
}

template<typename TFileHandle>
TFuture<void> CountHangups(TFileHandle& handle, int count, int* resumed) {
    for (int i = 0; i < count; i++) {
        co_await handle.Monitor();
        ++*resumed;
    }
}

template<typename TPoller>
void test_monitor_after_hangup() {
    using TFileHandle = typename TPoller::TFileHandle;
    TLoop<TPoller> loop;
    loop.Poller().SetMaxDuration(std::chrono::milliseconds(0));
    int fds[2];
    ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM, 0, fds), 0);
    TFileHandle handle(fds[0], loop.Poller());
    int hangups = 0;
    // The second wait starts when the first one is resumed.
    auto twice = CountHangups(handle, 2, &hangups);
    loop.Step();
    loop.Step();
    ASSERT_EQ(hangups, 0);
    ASSERT_EQ(shutdown(fds[1], SHUT_WR), 0);
    ASSERT_NO_FATAL_FAILURE(Complete(loop, twice));
    ASSERT_EQ(hangups, 2);

    auto late = CountHangups(handle, 1, &hangups);
    ASSERT_NO_FATAL_FAILURE(Complete(loop, late));
    ASSERT_EQ(hangups, 3);
    close(fds[1]);
}

template<typename TPoller>
void test_monitor_pipe() {
    using TFileHandle = typename TPoller::TFileHandle;
    TLoop<TPoller> loop;
    loop.Poller().SetMaxDuration(std::chrono::milliseconds(0));
    int p[2];
    ASSERT_EQ(pipe(p), 0);
    TFileHandle handle(p[0], loop.Poller());
    int hangups = 0;
    auto monitor = CountHangup(handle, &hangups);
    loop.Step();
    loop.Step();
    ASSERT_FALSE(monitor.done());
    close(p[1]);
    ASSERT_NO_FATAL_FAILURE(Complete(loop, monitor));
    ASSERT_EQ(hangups, 1);
}

template<typename TPoller>
void test_monitor_pipe_write_end() {
    using TFileHandle = typename TPoller::TFileHandle;
    TLoop<TPoller> loop;
    for (bool registered : {false, true}) {
        loop.Poller().SetMaxDuration(std::chrono::milliseconds(0));
        int p[2];
        ASSERT_EQ(pipe(p), 0);
        TFileHandle handle(p[1], loop.Poller());
        ASSERT_NO_FATAL_FAILURE(FillSendBuffer(p[1]));
        if (!registered) {
            close(p[0]);
        }
        int hangups = 0;
        int writes = 0;
        auto monitor = CountHangup(handle, &hangups);
        auto writer = CountWrite(handle, &writes);
        if (registered) {
            loop.Step();
            loop.Step();
            ASSERT_FALSE(monitor.done());
            ASSERT_FALSE(writer.done());
            close(p[0]);
        }
        // Linux reports only an error on the write end.
        for (int i = 0; i < 3 && !(monitor.done() && writer.done()); i++) {
            loop.Step();
        }
        ASSERT_TRUE(monitor.done() && writer.done());
        loop.Step();
        loop.Step();
        ASSERT_EQ(hangups, 1);
        ASSERT_EQ(writes, 1);

        // With both waiters gone the error is not reported any more.
        loop.Poller().SetMaxDuration(std::chrono::milliseconds(50));
        auto start = TClock::now();
        loop.Step();
        ASSERT_TRUE(TClock::now() - start >= std::chrono::milliseconds(25));
    }
}

template<typename TPoller>
void test_destroyed_monitor_not_resumed() {
    using TFileHandle = typename TPoller::TFileHandle;
    enum { PENDING, REGISTERED, COLLECTED, REPLACED };
    TLoop<TPoller> loop;
    loop.Poller().SetMaxDuration(std::chrono::milliseconds(0));
    for (int stage : {PENDING, REGISTERED, COLLECTED, REPLACED}) {
        int fds[2];
        ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM, 0, fds), 0);
        TFileHandle handle(fds[0], loop.Poller());
        char byte = 0;
        int reads = 0;
        int hangups = 0;
        auto reader = CountRead(handle, &byte, &reads);
        std::optional<TFuture<void>> monitor{CountHangup(handle, &hangups)};
        if (stage != PENDING) {
            loop.Step();
        }
        switch (stage) {
        case PENDING:
        case REGISTERED:
            monitor.reset();
            break;
        case COLLECTED:
            ASSERT_EQ(shutdown(fds[1], SHUT_WR), 0);
            loop.Poller().Poll();
            monitor.reset();
            loop.Poller().WakeupReadyHandles();
            break;
        case REPLACED:
            // The new waiter registers before the old one is destroyed.
            *monitor = CountHangup(handle, &hangups);
            break;
        }
        loop.Step();

        // The reader keeps its registration.
        if (stage != COLLECTED) {
            ASSERT_EQ(write(fds[1], "r", 1), 1);
        }
        ASSERT_NO_FATAL_FAILURE(Complete(loop, reader));
        ASSERT_EQ(reads, 1);

        // The descriptor still serves a new waiter, also after the hang-up.
        if (!monitor) {
            monitor.emplace(CountHangup(handle, &hangups));
        }
        loop.Step();
        if (stage != COLLECTED) {
            ASSERT_EQ(hangups, 0);
            ASSERT_EQ(shutdown(fds[1], SHUT_WR), 0);
        }
        ASSERT_NO_FATAL_FAILURE(Complete(loop, *monitor));
        loop.Step();
        loop.Step();
        ASSERT_EQ(hangups, 1);
        close(fds[1]);
    }
}

template<typename TSocket>
TFuture<void> AcceptAfterReset(TSocket& listener, int* resets, int* accepted) {
    auto reset = (co_await listener.Accept()).value();
    char byte;
    try {
        co_await reset.ReadSome(&byte, 1);
    } catch (const std::system_error& ex) {
        *resets += ex.code().value() == ECONNRESET;
    }
    co_await listener.Accept();
    ++*accepted;
}

template<typename TPoller>
void test_accept_reset_connection() {
    using TSocket = typename TPoller::TSocket;
    TLoop<TPoller> loop;
    TAddress address{"127.0.0.1", GetFreePort()};
    TSocket listener(loop.Poller(), address.Domain());
    listener.Bind(address);
    listener.Listen();
    auto [addr, len] = address.RawAddr();
    // The peer resets the first connection before the server accepts it.
    int aborted = socket(address.Domain(), SOCK_STREAM, 0);
    ASSERT_EQ(connect(aborted, addr, len), 0);
    linger reset{1, 0};
    ASSERT_EQ(setsockopt(aborted, SOL_SOCKET, SO_LINGER, &reset, sizeof(reset)), 0);
    close(aborted);
    // Loopback keeps the order, so the reset arrives before this handshake.
    int next = socket(address.Domain(), SOCK_STREAM, 0);
    ASSERT_EQ(connect(next, addr, len), 0);

    int resets = 0;
    int accepted = 0;
    auto accept = AcceptAfterReset(listener, &resets, &accepted);
    for (int i = 0; i < 10 && !accept.done(); i++) {
        loop.Step();
    }
    close(next);
    ASSERT_TRUE(accept.done());
    try {
        accept.await_resume();
    } catch (const std::exception& ex) {
        FAIL() << ex.what();
    }
    ASSERT_EQ(resets, 1);
    ASSERT_EQ(accepted, 1);
}

template<typename TSocket>
TFuture<void> WriteUntilBrokenPipe(TSocket& listener, int* brokenPipes) {
    auto socket = (co_await listener.Accept()).value();
    char buf[1024] = {};
    while (true) {
        try {
            co_await socket.WriteSome(buf, sizeof(buf));
        } catch (const std::system_error& ex) {
            // A reset may fail a write first; EPIPE, the error that raises SIGPIPE, follows it.
            if (ex.code().value() != ECONNRESET) {
                *brokenPipes += ex.code().value() == EPIPE;
                co_return;
            }
        }
    }
}

// A write to a socket whose peer is gone fails with EPIPE, also where SIGPIPE has the default action.
template<typename TPoller>
void test_write_to_closed_peer_without_sigpipe() {
    using TSocket = typename TPoller::TSocket;
    TLoop<TPoller> loop;
    TAddress address{"127.0.0.1", GetFreePort()};
    TSocket listener(loop.Poller(), address.Domain());
    listener.Bind(address);
    listener.Listen();
    auto [addr, len] = address.RawAddr();
    int peer = socket(address.Domain(), SOCK_STREAM, 0);
    ASSERT_EQ(connect(peer, addr, len), 0);
    close(peer);

    auto previous = signal(SIGPIPE, SIG_DFL);
    int brokenPipes = 0;
    auto writer = WriteUntilBrokenPipe(listener, &brokenPipes);
    const auto deadline = TClock::now() + std::chrono::seconds(5);
    while (!writer.done() && TClock::now() < deadline) {
        loop.Step();
    }
    signal(SIGPIPE, previous);
    ASSERT_TRUE(writer.done());
    try {
        writer.await_resume();
    } catch (const std::exception& ex) {
        FAIL() << ex.what();
    }
    ASSERT_EQ(brokenPipes, 1);
}

struct TShortRequest {
    const char* Kind = "";
    const char* Stage = "";
    TTime Start = TClock::now();
    TFuture<void> Future;
};

template<typename TSocket>
TFuture<void> ServeRequest(TSocket client, const char** stage) {
    try {
        *stage = "read header";
        auto header = co_await TByteReader(client).ReadUntil("\r\n\r\n");
        if (header.starts_with("GET /slow")) {
            // The response comes later, e.g. from a child process.
            *stage = "slow";
            co_await client.Poller()->Yield();
        }
        *stage = "write";
        co_await TByteWriter(client).Write("OK", 2);
    } catch (const std::exception&) {
        // the client went away
    }
}

template<typename TPoller>
TFuture<void> AcceptRequests(
    typename TPoller::TSocket& listener,
    std::list<TShortRequest>& handlers,
    std::deque<int>& inherited)
{
    while (true) {
        auto client = (co_await listener.Accept()).value();
        // A child forked meanwhile holds the descriptor until it exits.
        inherited.push_back(dup(client.Fd()));
        auto& handler = handlers.emplace_back();
        handler.Kind = "handler";
        handler.Future = ServeRequest(std::move(client), &handler.Stage);
    }
}

template<typename TPoller>
TFuture<void> SendRequest(TPoller& poller, TAddress address, std::string path, bool abort, int* completed, const char** stage) {
    using TSocket = typename TPoller::TSocket;
    TSocket socket(poller, address.Domain());
    // Reset on close: no TIME_WAIT, so repeated runs do not run out of ports.
    linger reset{1, 0};
    if (setsockopt(socket.Fd(), SOL_SOCKET, SO_LINGER, &reset, sizeof(reset)) < 0) {
        throw std::system_error(errno, std::generic_category(), "setsockopt");
    }
    *stage = "connect";
    co_await socket.Connect(address);
    // The header terminator is split between the two parts.
    std::string start = "GET " + path + " HTTP/1.1\r\nHost: x\r\n";
    *stage = "write";
    co_await TByteWriter(socket).Write(start.data(), start.size());
    // Let the server accept and wait for the rest of the request.
    *stage = "sleep";
    co_await poller.Sleep(std::chrono::milliseconds(1));
    if (abort) {
        co_return;
    }
    *stage = "write rest";
    co_await TByteWriter(socket).Write("\r\n", 2);
    char response[2];
    *stage = "read";
    co_await TByteReader(socket).Read(response, sizeof(response));
    *stage = "yield";
    co_await poller.Yield();
    ++*completed;
}

template<typename TPoller>
void test_short_connections() {
    using TSocket = typename TPoller::TSocket;
    TLoop<TPoller> loop;
    loop.Poller().SetMaxDuration(std::chrono::milliseconds(1));
    TAddress address{"127.0.0.1", GetFreePort()};
    TSocket listener(loop.Poller(), address.Domain());
    listener.Bind(address);
    listener.Listen(1024);
    std::list<TShortRequest> handlers;
    std::list<TShortRequest> clients;
    std::deque<int> inherited;
    auto server = AcceptRequests<TPoller>(listener, handlers, inherited);
    auto reap = [](std::list<TShortRequest>& requests) {
        for (auto it = requests.begin(); it != requests.end(); ) {
            if (it->Future.done()) {
                try {
                    it->Future.await_resume();
                } catch (const std::exception& ex) {
                    FAIL() << ex.what();
                }
                it = requests.erase(it);
            } else {
                ++it;
            }
        }
    };
    // The accept loop ends only with an error.
    auto checkServer = [&server]() {
        if (server.done()) {
            try {
                server.await_resume();
            } catch (const std::exception& ex) {
                FAIL() << "accept loop: " << ex.what();
            }
        }
    };

    uint32_t seed = 31337;
    int requests = 0;
    int started = 0;
    int completed = 0;
    const auto deadline = TClock::now() + std::chrono::seconds(5);
    while (requests < 300 && TClock::now() < deadline) {
        while (clients.size() < 8 && requests < 300) {
            auto kind = rand_(&seed) % 3;
            bool abort = kind == 0;
            requests++;
            started += !abort;
            auto& client = clients.emplace_back();
            client.Kind = abort ? "aborted client" : kind == 1 ? "slow client" : "normal client";
            client.Future = SendRequest(loop.Poller(), address, kind == 1 ? "/slow" : "/", abort, &completed, &client.Stage);
        }
        loop.Step();
        ASSERT_NO_FATAL_FAILURE(reap(clients));
        ASSERT_NO_FATAL_FAILURE(reap(handlers));
        ASSERT_NO_FATAL_FAILURE(checkServer());
        while (inherited.size() > 16) {
            close(inherited.front());
            inherited.pop_front();
        }
    }
    const auto drain = TClock::now() + std::chrono::seconds(5);
    while (!clients.empty() && TClock::now() < drain) {
        loop.Step();
        ASSERT_NO_FATAL_FAILURE(reap(clients));
        ASSERT_NO_FATAL_FAILURE(reap(handlers));
        ASSERT_NO_FATAL_FAILURE(checkServer());
    }
    if (!clients.empty()) {
        const auto now = TClock::now();
        auto age = [&now](const TShortRequest& request) {
            return std::chrono::duration_cast<std::chrono::milliseconds>(now - request.Start).count();
        };
        std::ostringstream report;
        report << "stuck: requests=" << requests << " started=" << started << " completed=" << completed
            << " clients=" << clients.size() << " handlers=" << handlers.size();
        for (const auto* pending : {&clients, &handlers}) {
            for (const auto& request : *pending) {
                report << "\n" << request.Kind << ": " << request.Stage << " for " << age(request) << " ms";
            }
        }
        FAIL() << report.str();
    }
    ASSERT_EQ(completed, started);
    for (int fd : inherited) {
        close(fd);
    }
}

} // namespace
#endif // _WIN32

namespace {

bool IsSocketClosed(int fd) {
#ifdef _WIN32
    int type = 0;
    int len = sizeof(type);
    return getsockopt(static_cast<SOCKET>(fd), SOL_SOCKET, SO_TYPE, reinterpret_cast<char*>(&type), &len) != 0;
#else
    return fcntl(fd, F_GETFD) < 0;
#endif
}

// The poller closes a closed socket in its next iteration, also with a removal
// queued after the close, or else in its destructor.
template<typename TPoller>
void test_close_applied_by_poll_and_destructor() {
    for (bool step : {true, false}) {
        int fd = -1;
        {
            TLoop<TPoller> loop;
            loop.Poller().SetMaxDuration(std::chrono::milliseconds(0));
            typename TPoller::TSocket socket(loop.Poller(), AF_INET);
            fd = socket.Fd();
            socket.Close();
            if (step) {
                loop.Poller().RemoveEvent(fd);
                loop.Step();
                ASSERT_TRUE(IsSocketClosed(fd));
            } else {
                ASSERT_FALSE(IsSocketClosed(fd));
            }
        }
        ASSERT_TRUE(IsSocketClosed(fd));
    }
}

} // namespace

#define TEST_SUITE_NAME "tests"

int main(int argc, char* argv[]) {
    TInitializer init;

    testing::InitGoogleTest(&argc, argv);

#ifndef _WIN32
    ADD_TEST(my_unit_poller, test_notifier_factory);
    ADD_TEST(my_unit_poller, test_poll_signal);
    ADD_TEST(my_unit_poller, test_notifier_wait_signal);
    ADD_TEST(my_unit_poller, test_notifier_notify_before_wait);
    ADD_TEST(my_unit_poller, test_notifier_coalesces);
    ADD_TEST(my_unit_poller, test_notifier_concurrent_producers);
    ADD_TEST(my_unit_poller, test_notifier_cross_thread_wakeup);
    ADD_TEST(my_unit_poller, test_notifier_notify_while_draining);
    ADD_TEST(my_unit_poller, test_notifier_interface);
    ADD_TEST(my_unit_poller, test_notifier_rejects_second_listener);
    ADD_TEST(my_unit_poller, test_notifier_cancel_wait);
    ADD_TEST(my_unit_poller, test_notifier_cancel_ready_from_timer);
    ADD_TEST(my_unit_poller, test_notifier_cancel_collected_event);
    ADD_TEST(my_unit_poller, test_notifier_cancel_retains_signal);
    ADD_TEST(my_unit_poller, test_notifier_closes_descriptors);
    ADD_TEST(my_unit_poller, test_notifier_destroy_before_poll);
    ADD_TEST(my_unit_poller, test_rebind_after_close_and_yield);
    ADD_TEST(my_unit_poller, test_yield_does_not_starve);
    ADD_TEST(my_unit_test2, test_destroyed_waiter_not_resumed, TSelect, TPoll);
    ADD_TEST(my_unit_test2, test_reused_descriptor_wakes_new_waiter, TSelect, TPoll);
    ADD_TEST(my_unit_test2, test_close_unregisters_shared_file, TSelect, TPoll);
    ADD_TEST(my_unit_test2, test_close_skips_collected_events, TSelect, TPoll);
    ADD_TEST(my_unit_test2, test_reuse_after_closing_several, TSelect, TPoll);
    ADD_TEST(my_unit_test2, test_destroyed_accept_and_connect_not_resumed, TSelect, TPoll);
    ADD_TEST(my_unit_test2, test_hangup_wakes_reader_and_writer_once, TSelect, TPoll);
    ADD_TEST(my_unit_test2, test_reader_beside_blocked_writer, TSelect, TPoll);
    ADD_TEST(my_unit_test2, test_short_connections, TSelect, TPoll);
#ifdef __linux__
    ADD_TEST(my_unit_test, test_destroyed_waiter_not_resumed, TEPoll);
    ADD_TEST(my_unit_test, test_reused_descriptor_wakes_new_waiter, TEPoll);
    ADD_TEST(my_unit_test, test_close_unregisters_shared_file, TEPoll);
    ADD_TEST(my_unit_test, test_close_skips_collected_events, TEPoll);
    ADD_TEST(unit_test, test_epoll_close_applied_once_after_throw);
    ADD_TEST(my_unit_test, test_reuse_after_closing_several, TEPoll);
    ADD_TEST(my_unit_test, test_destroyed_accept_and_connect_not_resumed, TEPoll);
    ADD_TEST(my_unit_test, test_hangup_wakes_reader_and_writer_once, TEPoll);
    ADD_TEST(my_unit_test, test_reader_beside_blocked_writer, TEPoll);
    ADD_TEST(my_unit_test, test_short_connections, TEPoll);
    ADD_TEST(my_unit_test2, test_monitor_with_reader_and_writer, TPoll, TEPoll);
    ADD_TEST(my_unit_test2, test_monitor_ignores_unread_data, TPoll, TEPoll);
    ADD_TEST(my_unit_test2, test_monitor_after_hangup, TPoll, TEPoll);
    ADD_TEST(my_unit_test2, test_monitor_pipe, TPoll, TEPoll);
    ADD_TEST(my_unit_test2, test_monitor_pipe_write_end, TPoll, TEPoll);
    ADD_TEST(my_unit_test2, test_destroyed_monitor_not_resumed, TPoll, TEPoll);
#elif defined(__APPLE__) || defined(__FreeBSD__)
    ADD_TEST(my_unit_test, test_destroyed_waiter_not_resumed, TKqueue);
    ADD_TEST(my_unit_test, test_reused_descriptor_wakes_new_waiter, TKqueue);
    ADD_TEST(my_unit_test, test_close_unregisters_shared_file, TKqueue);
    ADD_TEST(my_unit_test, test_close_skips_collected_events, TKqueue);
    ADD_TEST(my_unit_test, test_reuse_after_closing_several, TKqueue);
    ADD_TEST(my_unit_test, test_destroyed_accept_and_connect_not_resumed, TKqueue);
    ADD_TEST(my_unit_test, test_hangup_wakes_reader_and_writer_once, TKqueue);
    ADD_TEST(my_unit_test, test_reader_beside_blocked_writer, TKqueue);
    ADD_TEST(my_unit_test, test_short_connections, TKqueue);
    ADD_TEST(my_unit_test, test_monitor_with_reader_and_writer, TKqueue);
    ADD_TEST(my_unit_test, test_monitor_ignores_unread_data, TKqueue);
    ADD_TEST(my_unit_test, test_monitor_after_hangup, TKqueue);
    ADD_TEST(my_unit_test, test_monitor_pipe, TKqueue);
    ADD_TEST(my_unit_test, test_monitor_pipe_write_end, TKqueue);
    ADD_TEST(my_unit_test, test_destroyed_monitor_not_resumed, TKqueue);
#endif
#endif

    ADD_TEST(unit_test, test_base64);
    ADD_TEST(unit_test, test_sha1);
    ADD_TEST(unit_test, test_addr);
    ADD_TEST(unit_test, test_addr6);
    ADD_TEST(unit_test, test_bad_addr);
    ADD_TEST(unit_test, test_timespec);
    ADD_TEST(unit_test, test_line_splitter);
    ADD_TEST(unit_test, test_zero_copy_line_splitter);
    ADD_TEST(unit_test, test_line_splitter_wrap);
    ADD_TEST(unit_test, test_zero_copy_line_splitter_wrap);
    ADD_TEST(unit_test, test_self_id);
    ADD_TEST(unit_test, test_resolv_nameservers);
    ADD_TEST(my_unit_poller, test_listen);
    ADD_TEST(my_unit_poller, test_reassign_moves_the_socket);
    ADD_TEST(my_unit_poller, test_timeout);
    ADD_TEST(my_unit_poller, test_timeout2);
    ADD_TEST(my_unit_poller, test_yield_again_waits_for_next_poll);
    ADD_TEST(my_unit_poller, test_yield_destroyed_while_waiting);
    ADD_TEST(my_unit_poller, test_yield_destroyed_after_second_yield);
    ADD_TEST(my_unit_poller, test_yield_across_timer_id_wrap);
    ADD_TEST(my_unit_poller, test_accept);
#ifndef _WIN32
    ADD_TEST(my_unit_poller, test_accept_after_spurious_readiness);
    ADD_TEST(my_unit_poller, test_accept_after_descriptor_shortage);
#endif
    ADD_TEST(my_unit_poller, test_accept_closed_listener);
    ADD_TEST(my_unit_poller, test_write_after_connect);
    ADD_TEST(my_unit_poller, test_write_after_accept);
    ADD_TEST(my_unit_poller, test_connection_timeout);
    ADD_TEST(my_unit_poller, test_connection_timeout_cleanup);
    ADD_TEST(my_unit_poller, test_remove_connection_timeout);
    ADD_TEST(my_unit_poller, test_connection_refused);
    ADD_TEST(my_unit_poller, test_connection_refused_on_write);
    ADD_TEST(my_unit_poller, test_connection_refused_on_read);
    ADD_TEST(my_unit_poller, test_read_write_same_socket);
    ADD_TEST(my_unit_poller, test_read_write_full);
    ADD_TEST(my_unit_poller, test_read_until);
    ADD_TEST(my_unit_poller, test_read_write_struct);
    ADD_TEST(my_unit_poller, test_read_write_lines);
    ADD_TEST(my_unit_poller, test_future_chaining);
    ADD_TEST(my_unit_poller, test_futures_any);
    ADD_TEST(my_unit_poller, test_futures_any_result);
    ADD_TEST(my_unit_poller, test_futures_any_same_wakeup);
    ADD_TEST(my_unit_poller, test_futures_all);
    ADD_TEST(my_unit_poller, test_close_applied_by_poll_and_destructor);
#ifndef _WIN32
    ADD_TEST(my_unit_poller, test_cloexec);
    ADD_TEST(my_unit_poller, test_any_simultaneous);
    ADD_TEST(my_unit_poller, test_all_simultaneous);
    ADD_TEST(my_unit_poller, test_any_pending_loser);
    ADD_TEST(my_unit_poller, test_accept_reset_connection);
    ADD_TEST(my_unit_poller, test_write_to_closed_peer_without_sigpipe);
    ADD_TEST(my_unit_poller, test_resolver_survives_refused_query);
    ADD_TEST(my_unit_poller, test_resolver_destroyed_by_waiter);
    ADD_TEST(my_unit_poller, test_resolver_deadline);
    ADD_TEST(my_unit_poller, test_resolver_asks_again);
    ADD_TEST(my_unit_poller, test_resolver_timeout_after_answer);
#ifdef HAVE_OPENSSL
    ADD_TEST(my_unit_poller, test_read_write_full_ssl);
    ADD_TEST(my_unit_poller, test_ssl_handshake_failure_resumes_waiters);
    ADD_TEST(my_unit_poller, test_ssl_handshake_failure_drop_connection);
    ADD_TEST(my_unit_poller, test_ssl_handshake_waiter_reenters);
#endif
#endif
    ADD_TEST(my_unit_test2, test_resolver, TSelect, TPoll);
    ADD_TEST(my_unit_test2, test_resolve_bad_name, TSelect, TPoll);
    ADD_TEST(my_unit_test, test_monitor_unsupported, TSelect);
#if defined(__APPLE__) || defined(__FreeBSD__)
    ADD_TEST(my_unit_test, test_remote_disconnect, TKqueue);
    ADD_TEST(my_unit_test, test_monitor_unsupported, TPoll);
#elif defined(_WIN32)
    ADD_TEST(my_unit_test, test_remote_disconnect, TEPoll);
    ADD_TEST(my_unit_test2, test_monitor_unsupported, TPoll, TIOCp);
#endif
#ifdef __linux__
    ADD_TEST(my_unit_test2, test_remote_disconnect, TPoll, TEPoll);
#ifdef HAVE_URING
    ADD_TEST(my_unit_test, test_monitor_unsupported, TUring);
    ADD_TEST(unit_test, test_uring_create);
    ADD_TEST(unit_test, test_uring_write);
    ADD_TEST(unit_test, test_uring_read);
    ADD_TEST(unit_test, test_uring_read_more_than_write);
    ADD_TEST(unit_test, test_uring_write_resume);
    ADD_TEST(unit_test, test_uring_read_resume);
    ADD_TEST(unit_test, test_uring_file_offset);
    ADD_TEST(unit_test, test_uring_no_sqe);
    ADD_TEST(unit_test, test_uring_wait_result_without_wakeup);
    ADD_TEST(my_unit_test, test_destroyed_driven_reader_not_resumed, TUring);
    ADD_TEST(my_unit_test, test_destroyed_driven_accept_and_connect_not_resumed, TUring);
    ADD_TEST(unit_test, test_uring_destroyed_before_submit);
    ADD_TEST(unit_test, test_uring_destroyed_file_reader_and_writer);
    ADD_TEST(unit_test, test_uring_destroyed_socket_writer);
    ADD_TEST(unit_test, test_uring_destroyed_after_repeated_wait);
    ADD_TEST(unit_test, test_uring_destroyed_reader_with_full_cq);
    ADD_TEST(my_unit_test, test_destroyed_driven_reader_among_many, TUring);
    ADD_TEST(my_unit_test, test_driven_accept_not_listening, TUring);
    ADD_TEST(unit_test, test_uring_destroyed_queued_and_submitted_readers);
    ADD_TEST(unit_test, test_uring_close_cancels_only_its_operations);
    ADD_TEST(unit_test, test_uring_close_cancels_after_finished_operations);
    ADD_TEST(unit_test, test_uring_closes_on_small_queues);
#endif
#endif
#ifdef _WIN32
    ADD_TEST(my_unit_test, test_destroyed_driven_reader_not_resumed, TIOCp);
    ADD_TEST(my_unit_test, test_destroyed_driven_accept_and_connect_not_resumed, TIOCp);
    ADD_TEST(my_unit_test, test_destroyed_driven_reader_among_many, TIOCp);
    ADD_TEST(my_unit_test, test_driven_accept_not_listening, TIOCp);
    ADD_TEST(unit_test, test_iocp_failed_read_write);
    ADD_TEST(unit_test, test_iocp_aborted_accept);
    ADD_TEST(unit_test, test_iocp_file_read_write);
    ADD_TEST(unit_test, test_iocp_file_append);
    ADD_TEST(unit_test, test_iocp_file_close);
    ADD_TEST(unit_test, test_iocp_file_concurrent);
    ADD_TEST(unit_test, test_iocp_pipe);
    ADD_TEST(unit_test, test_iocp_accepted_socket);
#endif
    ADD_TEST(unit_test, test_completions);

    return RUN_ALL_TESTS();
}
