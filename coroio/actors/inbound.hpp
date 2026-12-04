#pragma once

#include "actor.hpp"
#include "messages_factory.hpp"
#include "node.hpp"

#include <chrono>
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
 * closes the socket.
 *
 * `TSink` takes the envelopes:
 * - `bool Full()` — asked before each read: while it is true, the connection does not read, so the
 *   bytes stay in the socket and TCP slows the sender down; it asks again every millisecond;
 * - `void Deliver(TEnvelope&&, size_t bytes)` — every envelope, with the bytes of its frame;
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
            while (sink.Full()) {
                co_await poller.Sleep(std::chrono::milliseconds(1));
            }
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
                const size_t bytes = envelope->Blob.Size + sizeof(THeader);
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
                sink.Deliver(std::move(*envelope), bytes);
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
