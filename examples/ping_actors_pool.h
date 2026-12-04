#pragma once

#include <coroio/actors/actor.hpp>
#include <coroio/actors/messages_factory.hpp>
#include <coroio/dns/resolver.hpp>

#include <memory>
#include <tuple>
#include <vector>

/**
 * The actor system of --threads: a TPoolActorSystem on a pool of its own loops. The nodes write
 * on loops 1, 2, ... in turn; the inbound connections are read on loops 0, 1, ... in turn, which
 * deserialize what the factory can.
 *
 * It lives in a translation unit of its own, so the code of the actors is compiled as without it,
 * see ping_actors_io.h.
 */
class IPoolActors {
public:
    virtual ~IPoolActors() = default;

    virtual NNet::NActors::TActorId Register(NNet::NActors::IActor::TPtr actor) = 0;
    virtual void Send(NNet::NActors::TActorId sender, NNet::NActors::TActorId recipient,
        NNet::NActors::TMessageId messageId, NNet::NActors::TBlob blob) = 0;
    virtual size_t ActorsSize() const = 0;
    virtual void Start() = 0;
    /// Stops and joins the loops. Returns false if a loop ended with an exception (it is logged).
    virtual bool Stop() = 0;
};

#ifndef _WIN32
/// Listens on `port`; `nodes` holds this node too. Register the deserializers of `factory` before `Start()`.
template<typename TPoller>
std::unique_ptr<IPoolActors> MakePoolActors(int threads, NNet::NActors::TNodeId nodeId,
    const std::vector<std::tuple<int, NNet::THostPort>>& nodes, int port, NNet::NActors::TMessagesFactory& factory);
#endif
