#pragma once

#include <coroio/actors/actor.hpp>
#include <coroio/actors/messages_factory.hpp>
#include <coroio/dns/resolver.hpp>

#include <tuple>
#include <vector>

#ifndef _WIN32
/**
 * --threads: runs `actor` on a TPoolActorSystem with a pool of `threads` loops until the actor is gone.
 * The nodes write on loops 1, 2, ... in turn; the inbound connections are read on loops 0, 1, ... in
 * turn, which deserialize what `factory` can. `nodes` holds this node too; the system listens on
 * `port`. After `delayMs`, `firstPings` empty blobs of message `ping` go to the actor from this thread.
 * Returns 0, or 1 if a loop failed.
 *
 * It lives in a translation unit of its own, so the code of the actors is compiled as without it:
 * gcc devirtualizes the calls through INode speculatively when the unit defines one implementation,
 * and TPoolNode would be a second one.
 */
template<typename TPoller>
int RunPingPool(int threads, NNet::NActors::TNodeId nodeId, const std::vector<std::tuple<int, NNet::THostPort>>& nodes,
    int port, NNet::NActors::TMessagesFactory& factory, NNet::NActors::IActor::TPtr actor,
    NNet::NActors::TMessageId ping, int firstPings, int delayMs);
#endif
