#include <chrono>
#include <cstring>
#include <iostream>
#include <memory>
#include <thread>
#include <vector>
#include <set>
#include <coroio/all.hpp>
#include <coroio/dns/resolver.hpp>
#include <coroio/corochain.hpp>
#include <coroio/actors/actorsystem.hpp>

#include "ping_actors_io.h"
#include "ping_actors_pool.h"

#include <cstdint>

using namespace NNet;
using namespace NNet::NActors;

template<size_t Size>
struct TPingMessage {
    static constexpr TMessageId MessageId = 100;
    char Data[Size] = {};
};

template<>
struct TPingMessage<0> {
    static constexpr TMessageId MessageId = 100;
    // Empty message, no data
};

// --deferred: a ping whose payload a TThreadedNode writes on its I/O thread and the inbound
// reads there, as QumirDB does with its data chunks. The sender shares one buffer with all
// of its pings; a received ping keeps the bytes it was read into.
struct TBulkPing {
    static constexpr TMessageId MessageId = 101;
    static constexpr size_t PayloadAlignment = 16;
    std::shared_ptr<const void> Bytes;
    uint32_t Size = 0;
};

namespace NNet::NActors {

template<>
size_t SerializedSize<TBulkPing>(const TBulkPing& message) {
    return message.Size;
}

template<>
void SerializeTo<TBulkPing>(const TBulkPing& message, std::span<char> out) {
    if (message.Size > 0) {
        std::memcpy(out.data(), message.Bytes.get(), message.Size);
    }
}

template<>
void DeserializeFrom<TBulkPing>(TBulkPing& message, TBlob& blob) {
    message.Size = blob.Size;
    message.Bytes = std::shared_ptr<void>(std::move(blob.Data));
}

} // namespace NNet::NActors

// TPingActor that sends TBulkPing as a Near blob through the untyped Send
class TBulkPingActor : public IActor {
public:
    TBulkPingActor(bool isFirstNode, int total, int nextNodeId, const std::vector<TNodeId>& nodeIds, uint32_t size)
        : IsFirstNode(isFirstNode)
        , TotalMessages(total)
        , RemainingMessages(total)
        , NextNodeId(nextNodeId)
        , NodeIds(nodeIds)
        , Payload(std::make_shared<std::vector<char>>(size, 'p'))
    { }

    void Receive(TMessageId messageId, TBlob blob, TActorContext::TPtr ctx) override {
        if (IsFirstNode && !TimerStarted) {
            std::cout << "Starting pinging...\n";
            TimerStarted = true;
            StartTime = std::chrono::steady_clock::now();
        }
        if (IsFirstNode && RemainingMessages == 0) {
            return;
        }
        auto nextActorId = TActorId{NextNodeId, ctx->Self().ActorId(), ctx->Self().Cookie()};
        TBulkPing ping{.Bytes = std::shared_ptr<const void>(Payload, Payload->data()), .Size = static_cast<uint32_t>(Payload->size())};
        ctx->Send(nextActorId, TBulkPing::MessageId, SerializeNear<TBulkPing>(Allocator, std::move(ping)));
        if (IsFirstNode) {
            if (ctx->Sender()) {
                --RemainingMessages;
            }
            if (RemainingMessages == 0) {
                auto now = std::chrono::steady_clock::now();
                double secs = std::chrono::duration<double>(now - StartTime).count();
                std::cout << "\nPing throughput: " << (double)(TotalMessages) / secs << " msg/s\n";
                for (auto nodeId : NodeIds) {
                    ctx->Send<TPoison>(TActorId{nodeId, ctx->Self().ActorId(), ctx->Self().Cookie()});
                }
            }
        }
    }

private:
    struct TAllocator {
        void* Acquire(size_t size) {
            return ::operator new(size);
        }

        void Release(void* ptr) {
            ::operator delete(ptr);
        }
    };

    bool IsFirstNode;
    bool TimerStarted = false;
    int TotalMessages;
    int RemainingMessages;
    TNodeId NextNodeId;
    std::chrono::steady_clock::time_point StartTime;
    std::vector<TNodeId> NodeIds;
    std::shared_ptr<std::vector<char>> Payload;
    TAllocator Allocator;
};

template<size_t Size>
class TPingActor : public IActor {
public:
    TPingActor(bool isFirstNode, int total, int nextNodeId, const std::vector<TNodeId>& nodeIds)
        : IsFirstNode(isFirstNode)
        , TotalMessages(total)
        , RemainingMessages(total)
        , NextNodeId(nextNodeId)
        , NodeIds(nodeIds)
    { }

    void Receive(TMessageId messageId, TBlob blob, TActorContext::TPtr ctx) override {
        if (IsFirstNode && !TimerStarted) {
            std::cout << "Starting pinging...\n";
            TimerStarted = true;
            StartTime = std::chrono::steady_clock::now();
        }

        if (IsFirstNode && RemainingMessages == 0) {
            return;
        }

        auto nextActorId = TActorId{NextNodeId, ctx->Self().ActorId(), ctx->Self().Cookie()};
        ctx->Send<TPingMessage<Size>>(nextActorId);

        if (IsFirstNode) {
            if (ctx->Sender()) {
                --RemainingMessages;
            }
            PrintProgress();

            if (RemainingMessages == 0) {
                auto now = std::chrono::steady_clock::now();
                double secs = std::chrono::duration<double>(now - StartTime).count();
                std::cout << "\nPing throughput: "
                            << (double)(TotalMessages) / secs
                            << " msg/s\n";

                for (auto nodeId : NodeIds) {
                    auto actorId = TActorId{nodeId, ctx->Self().ActorId(), ctx->Self().Cookie()};
                    std::cerr << "Sending poison pill to actor: " << actorId << "\n";
                    ctx->Send<TPoison>(actorId);
                }
            }
        }
        return;
    }

    void PrintProgress() {
        size_t processed = TotalMessages - RemainingMessages;
        int percent = int((processed * 100) / TotalMessages);
        if (percent != LastPercent_) {
            LastPercent_ = percent;
            const int barWidth = 50;
            int pos = (percent * barWidth) / 100;
            std::cerr << "\r[";
            for (int i = 0; i < barWidth; ++i) {
                if (i < pos) {
                    std::cerr << "=";
                }
                else if (i == pos) {
                    std::cerr << ">";
                }
                else {
                    std::cerr << " ";
                }
            }
            std::cerr << "] " << percent << "%";
            std::cerr.flush();
        }
    }

    bool IsFirstNode;
    bool TimerStarted = false;
    int TotalMessages;
    int RemainingMessages;
    TNodeId NextNodeId;
    std::chrono::steady_clock::time_point StartTime;
    int LastPercent_ = -1;
    std::vector<TNodeId> NodeIds;
};

// Calls run.template operator()<Size>() with the Size of --message-size; false for another size
template<typename TRun>
bool WithMessageSize(int messageSize, TRun&& run) {
    switch (messageSize) {
    case 0: run.template operator()<0>(); return true;
    case 8: run.template operator()<8>(); return true;
    case 16: run.template operator()<16>(); return true;
    case 32: run.template operator()<32>(); return true;
    case 64: run.template operator()<64>(); return true;
    case 128: run.template operator()<128>(); return true;
    case 256: run.template operator()<256>(); return true;
    case 512: run.template operator()<512>(); return true;
    case 1024: run.template operator()<1024>(); return true;
    case 2048: run.template operator()<2048>(); return true;
    case 4096: run.template operator()<4096>(); return true;
    case 65536: run.template operator()<65536>(); return true;
    case 262144: run.template operator()<262144>(); return true;
    default: return false;
    }
}

// The ping actor of this node, with its message types registered in `factory`
template<size_t Size>
IActor::TPtr MakePingActor(TMessagesFactory& factory, bool deferred, bool isFirstNode, int messages, TNodeId nextNodeId, const std::vector<TNodeId>& nodeIds) {
    factory.RegisterSerializer<TPingMessage<Size>>();
    if (deferred) {
        factory.RegisterPayloadWriter<TBulkPing>();
        factory.RegisterDeserializer<TBulkPing>();
        return std::make_unique<TBulkPingActor>(isFirstNode, messages, nextNodeId, nodeIds, Size);
    }
    return std::make_unique<TPingActor<Size>>(isFirstNode, messages, nextNodeId, nodeIds);
}

#ifndef _WIN32
// --threads: the same actors on a TPoolActorSystem, see ping_actors_pool.h; the first pings come from this thread
template<typename TPoller>
int RunOnPool(int threads, TNodeId myNodeId, const std::vector<std::tuple<int, THostPort>>& nodes, int port, TMessagesFactory& factory,
    int messageSize, bool deferred, int messages, int inflight, int delay, TNodeId nextNodeId, const std::vector<TNodeId>& nodeIds)
{
    auto pool = MakePoolActors<TPoller>(threads, myNodeId, nodes, port, factory);
    const bool isFirstNode = myNodeId == nodeIds.front();
    TActorId pingActorId;
    const bool known = WithMessageSize(messageSize, [&]<size_t Size>() {
        pingActorId = pool->Register(MakePingActor<Size>(factory, deferred, isFirstNode, messages, nextNodeId, nodeIds));
    });
    if (!known) {
        std::cerr << "Unsupported message size: " << messageSize << "\n";
        return -1;
    }
    pool->Start();
    if (isFirstNode) {
        std::this_thread::sleep_for(std::chrono::milliseconds(delay));
        const TActorId from{0, 0, 0};
        const TActorId to{myNodeId, pingActorId.ActorId(), pingActorId.Cookie()};
        std::cerr << "Sending first ping from: " << from.ToString() << " to: " << to.ToString() << "\n";
        // The actors do not read the payload of a ping
        for (int i = 0; i < inflight; ++i) {
            pool->Send(from, to, TPingMessage<0>::MessageId, TBlob{});
        }
    }
    while (pool->ActorsSize() > 0) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return pool->Stop() ? 0 : 1;
}
#endif

template<typename TPoller>
int templatedMain(int argc, char** argv) {
    TInitializer init;
    TLoop<TPoller> loop;
    TResolver resolver(loop.Poller());
    TMessagesFactory factory;
    int messageSize = 0;
    std::set<int> allowedMessageSizes = {0, 8, 16, 32, 64, 128, 256, 512, 1024, 2048, 4096, 65536, 262144};

    std::vector<std::tuple<int, THostPort>> nodes;
    TNodeId myNodeId = 1;
    int port = 0;
    int delay = 5000;
    int inflight = 2;
    int messages = 100000;
    int readerType = 0;
    int ioThreads = 0;
    int ioInbound = 1;
    int deferred = 0;
    int threads = 0;

    for (int i = 1; i < argc; ++i) {
        if (!strcmp(argv[i], "--node") && i + 1 < argc) {
            // Parse host:port:nodeId
            std::string hostPortNode(argv[++i]);
            size_t colon1 = hostPortNode.find(':');
            size_t colon2 = hostPortNode.find(':', colon1 + 1);
            if (colon1 != std::string::npos && colon2 != std::string::npos) {
                std::string host = hostPortNode.substr(0, colon1);
                int port = std::stoi(hostPortNode.substr(colon1 + 1, colon2 - colon1 - 1));
                int nodeId = std::stoi(hostPortNode.substr(colon2 + 1));
                nodes.emplace_back(nodeId, THostPort(host, port));
                std::cerr << "Node: " << host << ":" << port << " with id: " << nodeId << "\n";
            } else {
                std::cerr << "Invalid node format. Use host:port:nodeId\n";
                return -1;
            }
        } else if (!strcmp(argv[i], "--node-id") && i + 1 < argc) {
            myNodeId = std::stoi(argv[++i]);
        } else if (!strcmp(argv[i], "--delay") && i + 1 < argc) {
            delay = std::stoi(argv[++i]);
        } else if (!strcmp(argv[i], "--inflight") && i + 1 < argc) {
            inflight = std::stoi(argv[++i]);
        } else if (!strcmp(argv[i], "--messages") && i + 1 < argc) {
            messages = std::stoi(argv[++i]);
        } else if (!strcmp(argv[i], "--message-size") && i + 1 < argc) {
            messageSize = std::stoi(argv[++i]);
            if (allowedMessageSizes.find(messageSize) == allowedMessageSizes.end()) {
                std::cerr << "Invalid message size. Allowed sizes: ";
                for (int size : allowedMessageSizes) {
                    std::cerr << size << " ";
                }
                std::cerr << "\n";
                return -1;
            }
        } else if (!strcmp(argv[i], "--reader-type") && i + 1 < argc) {
            readerType = std::stoi(argv[++i]);
            if (readerType < 0 || readerType > 1) {
                std::cerr << "Invalid reader type. Use 0 for TZeroCopyEnvelopeReader or 1 for TZeroCopyEnvelopeReaderV2.\n";
                return -1;
            }
        } else if (!strcmp(argv[i], "--io-threads") && i + 1 < argc) {
            ioThreads = std::stoi(argv[++i]);
            if (ioThreads < 0 || ioThreads > 2) {
                std::cerr << "Invalid number of I/O threads. Use 0 (none), 1 (nodes and inbound connections) or 2 (nodes on one, inbound connections on the other).\n";
                return -1;
            }
#ifdef _WIN32
            if (ioThreads > 0) {
                std::cerr << "I/O threads are not available on Windows.\n";
                return -1;
            }
#endif
        } else if (!strcmp(argv[i], "--io-inbound") && i + 1 < argc) {
            ioInbound = std::stoi(argv[++i]);
            if (ioInbound < 0 || ioInbound > 1) {
                std::cerr << "Invalid --io-inbound. Use 1 to read the inbound connections on an I/O thread or 0 to read them on the actor thread.\n";
                return -1;
            }
        } else if (!strcmp(argv[i], "--deferred") && i + 1 < argc) {
            deferred = std::stoi(argv[++i]);
            if (deferred < 0 || deferred > 1) {
                std::cerr << "Invalid --deferred. Use 1 to serialize and read the pings on the I/O threads.\n";
                return -1;
            }
        } else if (!strcmp(argv[i], "--threads") && i + 1 < argc) {
            threads = std::stoi(argv[++i]);
            if (threads < 1) {
                std::cerr << "Invalid --threads. Use 1 or more loops of a TPoolActorSystem.\n";
                return -1;
            }
#ifdef _WIN32
            std::cerr << "--threads is not available on Windows.\n";
            return -1;
#endif
        } else if (!strcmp(argv[i], "--help")) {
            std::cout << "Usage: " << argv[0] << " [--node host:port:nodeId] [--node-id id] [--delay ms] [--inflight n] [--messages n] [--message-size size]"
                << " [--reader-type 0|1] [--io-threads 0|1|2] [--io-inbound 0|1] [--deferred 0|1] [--threads n]\n";
            return 0;
        } else if (!strcmp(argv[i], "--method")) {
            if (i + 1 < argc) {
                i++; // skip
            }
        } else {
            std::cerr << "Unknown argument: " << argv[i] << "\n";
            return -1;
        }
    }

    if (ioThreads == 2 && !ioInbound) {
        std::cerr << "--io-threads 2 reads the inbound connections on the second thread.\n";
        return -1;
    }
    if (deferred && ioThreads == 0 && threads == 0) {
        std::cerr << "--deferred 1 needs --io-threads 1 or 2, or --threads.\n";
        return -1;
    }
    if (threads > 0 && (ioThreads > 0 || readerType != 1)) {
        std::cerr << "--threads reads with --reader-type 1 and has no --io-threads.\n";
        return -1;
    }
#ifndef _WIN32
    // Declared before the actor system: it destroys its nodes first
    std::unique_ptr<IIoThreads> io;
    if (ioThreads > 0) {
        io = MakeIoThreads<TPoller>(ioThreads);
    }
#endif
    auto makeNode = [&](const THostPort& hostPort) -> std::unique_ptr<INode> {
#ifndef _WIN32
        if (io) {
            return io->MakeNode(factory, hostPort);
        }
#endif
        return std::make_unique<TNode<TPoller>>(
            loop.Poller(),
            factory,
            resolver,
            [&](const TAddress& addr) {
                return typename TPoller::TSocket(loop.Poller(), addr.Domain());
            },
            hostPort
        );
    };

    std::vector<TNodeId> nodeIds;
    for (auto&& [nodeId, hostPort] : nodes) {
        if (nodeId == myNodeId) {
            port = hostPort.GetPort();
        }
        nodeIds.push_back(nodeId);
    }
    std::sort(nodeIds.begin(), nodeIds.end());
    auto it = std::find(nodeIds.begin(), nodeIds.end(), myNodeId);
    if (it == nodeIds.end()) {
        std::cerr << "Node with id: " << myNodeId << " is not registered.\n";
        return -1;
    }
    int myIdx = std::distance(nodeIds.begin(), it);
    int nextIdx = (myIdx + 1) % nodeIds.size();
    TNodeId nextNodeId = nodeIds[nextIdx];
#ifndef _WIN32
    if (threads > 0) {
        return RunOnPool<TPoller>(threads, myNodeId, nodes, port, factory, messageSize, deferred, messages, inflight, delay, nextNodeId, nodeIds);
    }
#endif

    TActorSystem sys(&loop.Poller(), myNodeId);
    for (auto&& [nodeId, hostPort] : nodes) {
        if (nodeId != myNodeId) {
            std::cerr << "Adding node with id: " << nodeId << "\n";
            sys.AddNode(nodeId, makeNode(hostPort));
        }
    }

    TAddress address{"::", port};
    auto serve = [&]<typename TEnvelopeReader>() {
#ifndef _WIN32
        if (io && ioInbound) {
            io->ServeInbound(sys, myNodeId, address, readerType, deferred ? &factory : nullptr);
            sys.ServeOutbound();
            return;
        }
#endif
        typename TPoller::TSocket socket(loop.Poller(), address.Domain());
        socket.Bind(address);
        socket.Listen();
        sys.Serve<decltype(socket), TEnvelopeReader>(std::move(socket));
    };

    switch (readerType) {
    case 0:
        serve.template operator()<TZeroCopyEnvelopeReader>();
        break;
    case 1:
        serve.template operator()<TZeroCopyEnvelopeReaderV2>();
        break;
    default:
        std::cerr << "Unsupported reader type: " << readerType << "\n";
        return -1;
    }

    auto runner = [&]<size_t MessageSize>() {
        using TPingMessageType = TPingMessage<MessageSize>;

        const TActorId pingActorId = sys.Register(MakePingActor<MessageSize>(factory, deferred, myNodeId == nodeIds.front(), messages, nextNodeId, nodeIds));

        if (myNodeId == nodeIds.front()) {
            auto firstPing = [&]() -> TVoidTask {
                auto from = TActorId{0, 0, 0};
                auto to = TActorId{myNodeId, pingActorId.ActorId(), pingActorId.Cookie()};
                auto maxPings = inflight;
                auto& currentSys = sys;
                co_await sys.Sleep(std::chrono::milliseconds(delay));
                std::cerr << "Sending first ping from: " << from.ToString() << " to: " << to.ToString() << "\n";
                for (int i = 0; i < maxPings; ++i) {
                    currentSys.Send<TPingMessageType>(from, to);
                }
                co_return;
            }();
        }
    };

    if (!WithMessageSize(messageSize, runner)) {
        std::cerr << "Unsupported message size: " << messageSize << "\n";
#ifndef _WIN32
        // As on the normal path: the inbound and the delivery go before the actor system
        if (io) {
            io->Stop();
        }
#endif
        return -1;
    }

#ifndef _WIN32
    if (io) {
        io->Start();
    }
#endif
    while (sys.ActorsSize() > 0) {
        loop.Step();
    }
#ifndef _WIN32
    if (io && !io->Stop()) {
        return 1;
    }
#endif

    return 0;
}

int main(int argc, char** argv) {
    std::string method = "default";
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--method")) {
            if (i + 1 < argc) {
                method = argv[++i];
            }
        }
    }
    std::cerr << "Method: " << method << "\n";
    if (method == "select") {
        return templatedMain<TSelect>(argc, argv);
    }
    else if (method == "poll") {
        return templatedMain<TPoll>(argc, argv);
    }
#ifdef HAVE_EPOLL
    else if (method == "epoll") {
        return templatedMain<TEPoll>(argc, argv);
    }
#endif
#ifdef HAVE_URING
    else if (method == "uring") {
        return templatedMain<TUring>(argc, argv);
    }
#endif
#ifdef HAVE_KQUEUE
    else if (method == "kqueue") {
        return templatedMain<TKqueue>(argc, argv);
    }
#endif
#ifdef HAVE_IOCP
    else if (method == "iocp") {
        return templatedMain<TIOCp>(argc, argv);
    }
#endif
    else {
        return templatedMain<TDefaultPoller>(argc, argv);
    }
}
