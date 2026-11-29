#include <coroio/all.hpp>
#include <coroio/loop_pool.hpp>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstdint>
#include <iomanip>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <syncstream>
#include <thread>
#include <vector>

using namespace NNet;
using namespace std::chrono_literals;

using TPoller = TDefaultPoller;
using TClientSocket = TPoller::TSocket;

constexpr size_t PacketSize = 64;
using TPacket = std::array<char, PacketSize>;

TFuture<void> Echo(TClientSocket& socket) {
    socket.SetNoDelay();
    char buffer[4096];
    TByteWriter writer(socket);

    try {
        while (true) {
            auto n = co_await socket.ReadSome(buffer, sizeof(buffer));
            if (n == 0)
                break;
            if (n < 0)
                continue;
            co_await writer.Write(buffer, n);
        }
    } catch (const std::exception& e) {
        std::osyncstream(std::cerr) << "Echo: " << e.what() << '\n';
    }
}

TVoidTask HandleClient(TClientSocket socket) {
    co_await Echo(socket);
}

TFuture<void, TLazyDetachedPolicy> HandleClientThreaded(TClientSocket socket) {
    auto& poller = co_await TCurrentPoller<TPoller>{};
    socket.Reassign(&poller);
    co_await Echo(socket);
}

TVoidTask Server(TClientSocket& listener, TLoopPool<TPoller>* pool) {
    while (true) {
        auto client = co_await listener.Accept();
        if (!client) {
            // Transient accept failure; don't spin on a persistent error.
            co_await listener.Poller()->Sleep(1ms);
            continue;
        }

        if (pool) {
            pool->Submit(HandleClientThreaded(std::move(*client)));
        } else {
            HandleClient(std::move(*client));
        }
    }
}

void RunServer(const TAddress& address, int threads) {
    TLoop<TPoller> loop;
    TClientSocket listener(loop.Poller(), address.Domain());
    listener.Bind(address);
    listener.Listen();

    std::unique_ptr<TLoopPool<TPoller>> pool;
    if (threads > 0) {
        pool = std::make_unique<TLoopPool<TPoller>>(threads);
        pool->Start();
    }

    std::cout << "Listening on " << address.ToString()
              << ", workers=" << threads << std::endl;
    Server(listener, pool.get());
    loop.Loop();
}

// One writer and one reader per cache line. Written only by Publish().
struct alignas(64) TPublishedStats {
    std::atomic<uint64_t> Requests{0};
};

TVoidTask Client(TPoller& poller, TAddress address, uint64_t& requests) {
    try {
        TClientSocket socket(poller, address.Domain());
        co_await socket.Connect(address, TClock::now() + 5s);
        socket.SetNoDelay();

        TPacket request{};
        TPacket response{};
        TByteWriter writer(socket);
        TByteReader reader(socket);
        unsigned budget = 0;

        while (true) {
            co_await writer.Write(request.data(), request.size());
            co_await reader.Read(response.data(), response.size());
            ++requests; // Ordinary increment, shared only within this event loop.

            // Guarantee a scheduling point even if both I/O operations
            // repeatedly complete synchronously.
            if (++budget == 256) {
                budget = 0;
                co_await poller.Sleep(1ns);
            }
        }
    } catch (const std::exception& e) {
        std::osyncstream(std::cerr) << "Client: " << e.what() << '\n';
        std::exit(EXIT_FAILURE);
    }
}

TFuture<void> Publish(TPoller& poller, const uint64_t& requests,
                      TPublishedStats& stats) {
    while (true) {
        co_await poller.Sleep(200ms);
        stats.Requests.store(requests, std::memory_order_relaxed);
    }
}

void ClientWorker(TAddress address, size_t connections,
                  TPublishedStats& stats) {
    TLoop<TPoller> loop;
    uint64_t requests = 0;
    auto publisher = Publish(loop.Poller(), requests, stats);

    for (size_t i = 0; i < connections; ++i) {
        Client(loop.Poller(), address, requests);
    }

    loop.Loop();
}

void RunClient(const TAddress& address, int threads, size_t connections) {
    std::vector<TPublishedStats> stats(threads);
    std::vector<std::thread> workers;
    workers.reserve(threads);

    std::cout << "Client: " << threads << " workers, " << connections
              << " connections, " << PacketSize << " bytes/request" << std::endl;

    uint64_t previous = 0;
    auto last = std::chrono::steady_clock::now();

    for (int i = 0; i < threads; ++i) {
        size_t n = connections / threads + (size_t(i) < connections % threads);
        workers.emplace_back([&, i, n] {
            ClientWorker(address, n, stats[i]);
        });
    }

    // The example runs until Ctrl-C. Only this thread prints statistics.
    while (true) {
        std::this_thread::sleep_for(1s);

        uint64_t total = 0;
        for (auto& s : stats)
            total += s.Requests.load(std::memory_order_relaxed);

        auto now = std::chrono::steady_clock::now();
        double elapsed = std::chrono::duration<double>(now - last).count();
        double rps = double(total - previous) / elapsed;

        std::cout << std::fixed << std::setprecision(0)
                  << rps << " RPS, total=" << total << std::endl;

        previous = total;
        last = now;
    }
}

int main(int argc, char** argv) {
    TInitializer init;

    auto usage = [&] {
        std::cerr << "Usage: " << argv[0]
                  << " server|client [--threads N] [--connections M]"
                     " [--addr IP] [--port P]\n";
        return 1;
    };

    if (argc < 2) {
        return usage();
    }

    std::string mode = argv[1];
    if (mode != "server" && mode != "client") {
        return usage();
    }

    int threads = mode == "server" ? 0 : 1;
    int connections = 100;
    int port = 8888;
    std::string addr = "127.0.0.1";

    try {
        for (int i = 2; i < argc; ++i) {
            std::string arg = argv[i];
            if (i + 1 >= argc) {
                return usage();
            }
            std::string value = argv[++i];
            if (arg == "--threads") {
                threads = std::stoi(value);
            } else if (arg == "--connections") {
                connections = std::stoi(value);
            } else if (arg == "--port") {
                port = std::stoi(value);
            }
            else if (arg == "--addr") {
                addr = value;
            }
            else {
                return usage();
            }
        }

        if (threads < 0 || connections <= 0 || port <= 0 || port > 65535 ||
            (mode == "client" && threads == 0)) {
            return usage();
        }

        TAddress address{addr, port};
        if (mode == "server") {
            RunServer(address, threads);
        } else {
            RunClient(address, threads, connections);
        }
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
