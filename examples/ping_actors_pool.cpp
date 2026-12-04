#include "ping_actors_pool.h"

#ifndef _WIN32

#include <coroio/all.hpp>
#include <coroio/actors/pool_actorsystem.hpp>
#include <coroio/loop_pool.hpp>

#include <chrono>
#include <exception>
#include <iostream>
#include <thread>

using namespace NNet;
using namespace NNet::NActors;

namespace {

template<typename TPoller>
class TPoolActors final : public IPoolActors {
public:
    using TSocket = typename TPoller::TSocket;

    TPoolActors(int threads, TNodeId nodeId, const std::vector<std::tuple<int, THostPort>>& nodes, int port, TMessagesFactory& factory)
        : Pool_(threads)
        , Resolvers_(Pool_.Size())
        , System_(Pool_, nodeId)
    {
        size_t peers = 0;
        for (const auto& [id, hostPort] : nodes) {
            if (id == nodeId) {
                continue;
            }
            // Loop 0 reads the first inbound connection, so the first node writes on loop 1
            const size_t home = ++peers % Pool_.Size();
            auto& poller = Pool_.Poller(home);
            if (!Resolvers_[home]) {
                Resolvers_[home] = std::make_unique<TResolver>(poller);
            }
            System_.AddNode(id, std::make_unique<TPoolNode<TPoller>>(Pool_, home, factory, *Resolvers_[home],
                [&poller](const TAddress& addr) {
                    return TSocket(poller, addr.Domain());
                },
                hostPort));
        }
        TAddress address{"::", port};
        TSocket listener(Pool_.Poller(0), address.Domain());
        listener.Bind(address);
        listener.Listen();
        System_.Serve(std::move(listener), factory);
    }

    ~TPoolActors() override {
        Stop();
    }

    TActorId Register(IActor::TPtr actor) override {
        return System_.Register(std::move(actor));
    }

    void Send(TActorId sender, TActorId recipient, TMessageId messageId, TBlob blob) override {
        System_.Send(sender, recipient, messageId, std::move(blob));
    }

    size_t ActorsSize() const override {
        return System_.ActorsSize();
    }

    void Start() override {
        Pool_.Start();
        Started_ = true;
    }

    bool Stop() override {
        if (Started_) {
            // The nodes have no "written everything" signal, so give them time to write
            // what the actors sent last (the poison pills). Best effort, not a guarantee.
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            Started_ = false;
        }
        Pool_.Stop();
        try {
            Pool_.Join();
        } catch (const std::exception& e) {
            std::cerr << "A loop of the pool failed: " << e.what() << "\n";
            return false;
        }
        return true;
    }

private:
    TLoopPool<TPoller> Pool_;
    // One per loop with a node, on its poller
    std::vector<std::unique_ptr<TResolver>> Resolvers_;
    TPoolActorSystem<TPoller> System_;
    bool Started_ = false;
};

} // namespace

template<typename TPoller>
std::unique_ptr<IPoolActors> MakePoolActors(int threads, TNodeId nodeId, const std::vector<std::tuple<int, THostPort>>& nodes, int port, TMessagesFactory& factory) {
    return std::make_unique<TPoolActors<TPoller>>(threads, nodeId, nodes, port, factory);
}

template std::unique_ptr<IPoolActors> MakePoolActors<TSelect>(int, TNodeId, const std::vector<std::tuple<int, THostPort>>&, int, TMessagesFactory&);
template std::unique_ptr<IPoolActors> MakePoolActors<TPoll>(int, TNodeId, const std::vector<std::tuple<int, THostPort>>&, int, TMessagesFactory&);
#ifdef HAVE_EPOLL
template std::unique_ptr<IPoolActors> MakePoolActors<TEPoll>(int, TNodeId, const std::vector<std::tuple<int, THostPort>>&, int, TMessagesFactory&);
#endif
#ifdef HAVE_URING
template std::unique_ptr<IPoolActors> MakePoolActors<TUring>(int, TNodeId, const std::vector<std::tuple<int, THostPort>>&, int, TMessagesFactory&);
#endif
#ifdef HAVE_KQUEUE
template std::unique_ptr<IPoolActors> MakePoolActors<TKqueue>(int, TNodeId, const std::vector<std::tuple<int, THostPort>>&, int, TMessagesFactory&);
#endif

#endif // _WIN32
