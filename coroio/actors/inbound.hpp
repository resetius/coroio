#pragma once

#include "actor.hpp"
#include "messages_factory.hpp"
#include "node.hpp"

#include <exception>
#include <functional>
#include <stdexcept>
#include <string>

namespace NNet {
namespace NActors {

/**
 * @brief Reads the envelopes of one inbound connection on the loop of `poller` and hands them to `sink`.
 *
 * Reads `socket` into a `TEnvelopeReader`, as a connection of `TActorSystem::Serve(TSocket)` does.
 * Envelopes for a node other than `nodeId` are dropped and logged. With a `factory`, the payloads of
 * the types registered with `TMessagesFactory::RegisterDeserializer` are deserialized here, on this
 * loop; an envelope whose deserializer throws is dropped and logged. After 1 ms of reads that did not
 * block the connection lets the loop poll (`TYieldClock`). When the stream ends or fails (logged), it
 * closes the socket. It reads whenever the socket has bytes: actors may keep zero-copy blobs as long as
 * they like, so flow control is the application's.
 *
 * `TSink` takes the envelopes:
 * - `void Deliver(TEnvelope&&)` — every envelope;
 * - `void Flush()` — after the envelopes of each read.
 *
 * `logger`, `factory` and `sink` outlive the coroutine.
 */
template<typename TEnvelopeReader, typename TSocket, typename TSink>
TFuture<void> ReadInbound(TSocket& socket, TPollerBase& poller, TNodeId nodeId, const TMessagesFactory* factory,
    const std::function<void(const std::string&)>& logger, TSink& sink)
{
    static constexpr size_t ReadSize = 512 * 1024;
    static constexpr size_t InflightBytes = 16 * 1024 * 1024;
    TEnvelopeReader envelopeReader(InflightBytes, /*lowWatermark = */ 1024);
    // Not restarted by a read that waited: ReadSome does not tell
    TYieldClock yieldClock;
    try {
        while (true) {
            auto buffer = envelopeReader.Acquire(ReadSize);
            auto size = co_await socket.ReadSome(buffer.data(), buffer.size());
            if (size < 0) {
                continue;
            }
            if (size == 0) {
                throw std::runtime_error("Socket closed");
            }
            envelopeReader.Commit(size);

            while (auto envelope = envelopeReader.Pop()) {
                if (envelope->Recipient.NodeId() != nodeId) [[unlikely]] {
                    if (logger) {
                        logger("Received message for different node: " + envelope->Recipient.ToString());
                    }
                    continue;
                }
                if (factory) {
                    try {
                        envelope->Blob = factory->DeserializeFar(envelope->MessageId, std::move(envelope->Blob));
                    } catch (const std::exception& e) {
                        if (logger) {
                            logger("Cannot deserialize message " + std::to_string(envelope->MessageId)
                                + " for " + envelope->Recipient.ToString() + ": " + e.what());
                        }
                        continue;
                    }
                }
                sink.Deliver(std::move(*envelope));
            }
            sink.Flush();

            // A read that does not block does not suspend: without this a busy peer would keep the loop
            // from its other coroutines. Yield() lets the poller poll first (#244 is fixed in ProcessTimers).
            if (yieldClock.Due()) {
                co_await poller.Yield();
                yieldClock.Restart();
            }
        }
    } catch (const std::exception& e) {
        if (logger) {
            logger(std::string("Error in InboundConnection: ") + e.what());
        }
    }
    socket.Close();
}

} // namespace NActors
} // namespace NNet
