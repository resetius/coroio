#include "ping_actors_pool.h"

#ifndef _WIN32

#include <coroio/all.hpp>
#include <coroio/actors/pool_actorsystem.hpp>
#include <coroio/loop_pool.hpp>

#include <chrono>
#include <exception>
#include <iostream>
#include <memory>
#include <thread>

using namespace NNet;
using namespace NNet::NActors;

template<typename TPoller>
int RunPingPool(int threads, TNodeId nodeId, const std::vector<std::tuple<int, THostPort>>& nodes, int port,
    TMessagesFactory& factory, IActor::TPtr actor, TMessageId ping, int firstPings, int delayMs)
{
    using TSocket = typename TPoller::TSocket;
    TLoopPool<TPoller> pool(threads);
    // One per loop with a node, on its poller; they outlive the nodes of the system
    std::vector<std::unique_ptr<TResolver>> resolvers(pool.Size());
    TPoolActorSystem<TPoller> system(pool, nodeId);
    size_t peers = 0;
    for (const auto& [id, hostPort] : nodes) {
        if (id == nodeId) {
            continue;
        }
        // Loop 0 reads the first inbound connection, so the first node writes on loop 1
        const size_t home = ++peers % pool.Size();
        auto& poller = pool.Poller(home);
        if (!resolvers[home]) {
            resolvers[home] = std::make_unique<TResolver>(poller);
        }
        system.AddNode(id, std::make_unique<TPoolNode<TPoller>>(pool, home, factory, *resolvers[home],
            [&poller](const TAddress& addr) {
                return TSocket(poller, addr.Domain());
            },
            hostPort));
    }
    TAddress address{"::", port};
    TSocket listener(pool.Poller(0), address.Domain());
    listener.Bind(address);
    listener.Listen();
    system.Serve(std::move(listener), factory);
    const TActorId id = system.Register(std::move(actor));
    pool.Start();

    if (firstPings > 0) {
        std::this_thread::sleep_for(std::chrono::milliseconds(delayMs));
        const TActorId from{0, 0, 0};
        std::cerr << "Sending first ping from: " << from.ToString() << " to: " << id.ToString() << "\n";
        for (int i = 0; i < firstPings; ++i) {
            system.Send(from, id, ping, TBlob{});
        }
    }
    while (system.ActorsSize() > 0) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    // The nodes have no "written everything" signal, so give them time to write what the
    // actors sent last (the poison pills). Best effort, not a guarantee.
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    pool.Stop();
    try {
        pool.Join();
    } catch (const std::exception& e) {
        std::cerr << "A loop of the pool failed: " << e.what() << "\n";
        return 1;
    }
    return 0;
}

#define INSTANTIATE(TPoller) \
    template int RunPingPool<TPoller>(int, TNodeId, const std::vector<std::tuple<int, THostPort>>&, int, \
        TMessagesFactory&, IActor::TPtr, TMessageId, int, int);

INSTANTIATE(TSelect)
INSTANTIATE(TPoll)
#ifdef HAVE_EPOLL
INSTANTIATE(TEPoll)
#endif
#ifdef HAVE_URING
INSTANTIATE(TUring)
#endif
#ifdef HAVE_KQUEUE
INSTANTIATE(TKqueue)
#endif

#endif // _WIN32
