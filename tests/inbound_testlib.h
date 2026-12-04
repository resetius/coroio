#pragma once

// The tests of the inbound connections of an actor system that are read on other threads: the
// message types, the streams of the clients, the clients and the actors that check what arrives.

#include <atomic>
#include <chrono>
#include <cstring>
#include <functional>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <vector>

#include <coroio/all.hpp>
#include <coroio/actors/actorsystem.hpp>
#include <coroio/loop_thread.hpp>

#include "testlib.h"

using namespace NNet;
using namespace NNet::NActors;

#ifndef _WIN32

struct TText {
    static constexpr TMessageId MessageId = 60;
    std::string Value;
};

struct TAlignedText {
    static constexpr TMessageId MessageId = 61;
    static constexpr size_t PayloadAlignment = 16;
    std::string Value;
};

struct TPing {
    static constexpr TMessageId MessageId = 62;
    static constexpr size_t PayloadAlignment = 16;
    uint64_t Seq;
    uint64_t Check;
};

struct TPong {
    static constexpr TMessageId MessageId = 63;
    uint64_t Seq;
    uint64_t Check;
};

// Remembers the thread that deserialized it; a payload "BAD" does not deserialize
struct TTraced {
    static constexpr TMessageId MessageId = 64;
    std::string Value;
    std::thread::id ReadOn;
};

// Sent as a Near blob, so a TThreadedNode defers it; the TMark of the same Seq follows it
struct TBulk {
    static constexpr TMessageId MessageId = 65;
    uint64_t Seq = 0;
    std::string Value;
    std::thread::id ReadOn;
};

// Aligned: it follows bulks of any size, and the V2 reader leaves an unaligned POD unaligned
struct TMark {
    static constexpr TMessageId MessageId = 66;
    static constexpr size_t PayloadAlignment = 16;
    uint64_t Seq;
};

namespace NNet::NActors {

template<>
size_t SerializedSize<TText>(const TText& obj) {
    return obj.Value.size();
}

template<>
void DeserializeFrom<TText>(TText& obj, TBlob& blob) {
    obj.Value.assign(static_cast<const char*>(blob.Data.get()), blob.Size);
}

template<>
void DeserializeFrom<TAlignedText>(TAlignedText& obj, TBlob& blob) {
    obj.Value.assign(static_cast<const char*>(blob.Data.get()), blob.Size);
}

template<>
size_t SerializedSize<TTraced>(const TTraced& obj) {
    return obj.Value.size();
}

template<>
void SerializeTo<TTraced>(const TTraced& obj, std::span<char> out) {
    std::memcpy(out.data(), obj.Value.data(), out.size());
}

template<>
void DeserializeFrom<TTraced>(TTraced& obj, TBlob& blob) {
    obj.Value.assign(static_cast<const char*>(blob.Data.get()), blob.Size);
    if (obj.Value == "BAD") {
        throw std::runtime_error("bad payload");
    }
    obj.ReadOn = std::this_thread::get_id();
}

template<>
size_t SerializedSize<TBulk>(const TBulk& obj) {
    return sizeof(obj.Seq) + obj.Value.size();
}

template<>
void SerializeTo<TBulk>(const TBulk& obj, std::span<char> out) {
    std::memcpy(out.data(), &obj.Seq, sizeof(obj.Seq));
    std::memcpy(out.data() + sizeof(obj.Seq), obj.Value.data(), obj.Value.size());
}

template<>
void DeserializeFrom<TBulk>(TBulk& obj, TBlob& blob) {
    if (blob.Size < sizeof(obj.Seq)) {
        throw std::runtime_error("short bulk");
    }
    const char* data = static_cast<const char*>(blob.Data.get());
    std::memcpy(&obj.Seq, data, sizeof(obj.Seq));
    obj.Value.assign(data + sizeof(obj.Seq), blob.Size - sizeof(obj.Seq));
    obj.ReadOn = std::this_thread::get_id();
}

template<>
void SerializeTo<TText>(const TText& obj, std::span<char> out) {
    std::memcpy(out.data(), obj.Value.data(), out.size());
}

template<>
size_t SerializedSize<TAlignedText>(const TAlignedText& obj) {
    return obj.Value.size();
}

template<>
void SerializeTo<TAlignedText>(const TAlignedText& obj, std::span<char> out) {
    std::memcpy(out.data(), obj.Value.data(), out.size());
}

} // namespace NNet::NActors

namespace {

constexpr TNodeId LocalNode = 1;
constexpr TNodeId RemoteNode = 2;
constexpr TNodeId OtherNode = 3;
// The bound of one read of an inbound connection
constexpr size_t ReadSize = 512 * 1024;

// For the blobs of Near objects that the tests send
struct TAllocator {
    void* Acquire(size_t size) {
        return ::operator new(size);
    }

    void Release(void* ptr) {
        ::operator delete(ptr);
    }
};

struct TVectorStream {
    std::string Data;

    std::span<char> Acquire(size_t size) {
        const size_t committed = Data.size();
        Data.resize(committed + size);
        return {Data.data() + committed, size};
    }

    void Commit(size_t) {
    }

    uint64_t Offset() const {
        return Data.size();
    }
};

// Mostly small payloads; every 64th one is between 64 and 256 KiB
size_t MixedSize(uint32_t seq) {
    return seq % 64 == 63 ? 64 * 1024 + (seq * 7919) % (192 * 1024) : (seq * 31) % 200;
}

std::string MakePayload(uint32_t connection, uint32_t seq, size_t size) {
    return std::to_string(connection) + ":" + std::to_string(seq) + ":"
        + std::string(size, static_cast<char>('a' + (connection * 7 + seq) % 26));
}

// Odd frames ask for an aligned payload
TMessageId MessageIdOf(uint32_t seq) {
    return seq % 2 ? TAlignedText::MessageId : TText::MessageId;
}

TActorId SenderOf(uint32_t connection) {
    return TActorId(RemoteNode, connection + 1, 1);
}

void WriteFrame(TVectorStream& stream, TActorId recipient, uint32_t connection, uint32_t seq, size_t size) {
    auto payload = MakePayload(connection, seq, size);
    if (MessageIdOf(seq) == TAlignedText::MessageId) {
        SerializeFarInplace<TAlignedText>(stream, SenderOf(connection), recipient, TAlignedText{std::move(payload)});
    } else {
        SerializeFarInplace<TText>(stream, SenderOf(connection), recipient, TText{std::move(payload)});
    }
}

size_t LargeSize(uint32_t) {
    return 64 * 1024;
}

// The stream of one connection: frames 0, 1, ... in order
std::string MakeStream(TActorId recipient, uint32_t connection, uint32_t frames, size_t (*size)(uint32_t) = MixedSize) {
    TVectorStream stream;
    for (uint32_t seq = 0; seq < frames; ++seq) {
        WriteFrame(stream, recipient, connection, seq, size(seq));
    }
    return stream.Data;
}

// What TRecorder has seen of the connections; one handler at a time writes it
struct TRecord {
    TRecord(size_t connections, bool aligned, size_t (*size)(uint32_t) = MixedSize)
        : Next(connections)
        , Aligned(aligned)
        , Size(size)
    { }

    void Fail(const std::string& error) {
        if (!Failed.exchange(true)) {
            Error = error;
        }
    }

    std::vector<uint32_t> Next;
    bool Aligned;
    size_t (*Size)(uint32_t);
    // The inbound deserializes TText and TAlignedText, so the actor gets Near blobs
    bool Near = false;
    // Atomic: the test thread waits for them while actors run on other threads
    std::atomic<size_t> Received = 0;
    std::atomic<bool> Failed = false;
    // Read once the actors have stopped
    std::string Error;
};

// Checks that every connection delivers its frames intact and in order
class TRecorder : public IActor {
public:
    explicit TRecorder(TRecord& record)
        : Record(record)
    { }

    void Receive(TMessageId messageId, TBlob blob, TActorContext::TPtr ctx) override {
        const uint32_t connection = ctx->Sender().ActorId() - 1;
        if (connection >= Record.Next.size()) {
            Record.Fail("unknown sender " + ctx->Sender().ToString());
            return;
        }
        const uint32_t seq = Record.Next[connection]++;
        const std::string expected = MakePayload(connection, seq, Record.Size(seq));
        const std::string frame = "frame " + std::to_string(seq) + " of connection " + std::to_string(connection);
        const bool near = blob.Type == TBlob::PointerType::Near;
        std::string_view payload(static_cast<const char*>(blob.Data.get()), blob.Size);
        if (near) {
            payload = messageId == TText::MessageId
                ? std::string_view(static_cast<const TText*>(blob.Data.get())->Value)
                : std::string_view(static_cast<const TAlignedText*>(blob.Data.get())->Value);
        }
        if (messageId != MessageIdOf(seq) || near != Record.Near || payload != expected) {
            Record.Fail(frame + " differs");
        }
        if (Record.Aligned && !near && messageId == TAlignedText::MessageId && reinterpret_cast<uintptr_t>(blob.Data.get()) % 16 != 0) {
            Record.Fail(frame + " is not aligned");
        }
        ++Record.Received;
    }

    TRecord& Record;
};

template<typename TPoller, typename TPredicate>
bool Pump(TLoop<TPoller>& loop, TPredicate predicate, std::chrono::milliseconds timeout = std::chrono::seconds(60)) {
    const auto deadline = TClock::now() + timeout;
    while (!predicate()) {
        if (TClock::now() > deadline) {
            return false;
        }
        loop.Step();
    }
    return true;
}

// Waits on the test thread without running any loop
template<typename TPredicate>
bool WaitUntil(TPredicate predicate, std::chrono::milliseconds timeout = std::chrono::seconds(60)) {
    const auto deadline = TClock::now() + timeout;
    while (!predicate()) {
        if (TClock::now() > deadline) {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return true;
}

template<typename TPoller>
typename TPoller::TSocket Listen(TPoller& poller, const TAddress& address) {
    typename TPoller::TSocket listener(poller, address.Domain());
    listener.Bind(address);
    listener.Listen();
    return listener;
}

// Deserializes the payloads of the test streams
void RegisterTexts(TMessagesFactory& factory) {
    factory.RegisterDeserializer<TText>();
    factory.RegisterDeserializer<TAlignedText>();
}

/// Writes prepared streams to `address` from a thread of its own, one connection per
/// stream, in pieces of 64 KiB. After its stream a connection shuts its side down and
/// waits for the inbound to close the other one.
template<typename TPoller>
class TClients {
public:
    using TSocket = typename TPoller::TSocket;

    TClients(const TAddress& address, std::vector<std::string> streams)
        : Streams_(std::move(streams))
        , Written_(Streams_.size())
        , Ended_(Streams_.size())
    {
        Sockets_.reserve(Streams_.size());
        for (size_t i = 0; i < Streams_.size(); ++i) {
            Sockets_.emplace_back(Io_.Poller(), address.Domain());
        }
        for (size_t i = 0; i < Streams_.size(); ++i) {
            Writers_.push_back(Write(i, address));
        }
        Io_.Start();
    }

    ~TClients() {
        Stop();
    }

    void Stop() {
        Io_.Stop();
        Io_.Join();
    }

    /// Bytes of stream `index` written so far. Any thread.
    size_t Written(size_t index) const {
        return Written_[index].load();
    }

    size_t Size(size_t index) const {
        return Streams_[index].size();
    }

    /// The inbound has closed connection `index`. Any thread.
    bool Ended(size_t index) const {
        return Ended_[index].load();
    }

private:
    TFuture<void> Write(size_t index, TAddress address) {
        auto& socket = Sockets_[index];
        const auto& stream = Streams_[index];
        co_await socket.Connect(address);
        constexpr size_t piece = 64 * 1024;
        for (size_t pos = 0; pos < stream.size(); pos += piece) {
            const size_t size = std::min(piece, stream.size() - pos);
            co_await TByteWriter(socket).Write(stream.data() + pos, size);
            Written_[index] += size;
        }
        ::shutdown(socket.Fd(), SHUT_WR);
        char byte;
        while (co_await socket.ReadSome(&byte, 1) != 0) {
        }
        Ended_[index] = true;
        socket.Close();
    }

    TLoopThread<TPoller> Io_;
    std::vector<std::string> Streams_;
    std::vector<std::atomic<size_t>> Written_;
    std::vector<std::atomic<bool>> Ended_;
    std::vector<TSocket> Sockets_;
    std::vector<TFuture<void>> Writers_;
};

// The first failure of actors that run on any thread; read Text once they have stopped
struct TFailure {
    void Fail(const std::string& error) {
        if (!Failed.exchange(true)) {
            Text = error;
        }
    }

    std::atomic<bool> Failed = false;
    std::string Text;
};

// Replies that one handler at a time adds; the test thread waits for their count
struct TReplies {
    // Returns the count with `reply`
    size_t Add(const TPong& reply) {
        Items.push_back(reply);
        Count.store(Items.size(), std::memory_order_release);
        return Items.size();
    }

    // Read once the actors have stopped
    std::vector<TPong> Items;
    std::atomic<size_t> Count = 0;
};

class TPonger : public IBehaviorActor, public TBehavior<TPonger, TPing> {
public:
    TPonger() {
        Become(this);
    }

    void Receive(TPing&& ping, TBlob, TActorContext::TPtr ctx) {
        ctx->Send<TPong>(ctx->Sender(), TPong{ping.Seq, ping.Check});
    }

    void HandleUnknownMessage(TMessageId, TBlob, TActorContext::TPtr) {
    }
};

// Sends `sequential` pings one after another, then `burst` pings at once
class TPinger : public IBehaviorActor, public TBehavior<TPinger, TPong> {
public:
    TPinger(TActorId ponger, uint64_t sequential, uint64_t burst, TReplies& replies)
        : Ponger(ponger)
        , Sequential(sequential)
        , Burst(burst)
        , Replies(replies)
    {
        Become(this);
    }

    void Receive(TPong&& reply, TBlob, TActorContext::TPtr ctx) {
        const uint64_t seq = Replies.Add(reply);
        if (seq < Sequential) {
            ctx->Send<TPing>(Ponger, TPing{seq, seq * 3});
        } else if (seq == Sequential) {
            for (uint64_t i = 0; i < Burst; ++i) {
                ctx->Send<TPing>(Ponger, TPing{seq + i, (seq + i) * 3});
            }
        }
    }

    void HandleUnknownMessage(TMessageId, TBlob, TActorContext::TPtr) {
    }

    TActorId Ponger;
    uint64_t Sequential;
    uint64_t Burst;
    TReplies& Replies;
};

// Checks that every TMark comes after the TBulk of its Seq, which the node of the sender deferred
// and the inbound deserialized on a thread other than `notReadOn`; answers each TMark with a TPong
class TBulkPonger : public IBehaviorActor, public TBehavior<TBulkPonger, TBulk, TMark> {
public:
    TBulkPonger(std::thread::id notReadOn, TFailure& failure)
        : NotReadOn(notReadOn)
        , Failure(failure)
    {
        Become(this);
    }

    void Receive(TBulk&& bulk, TBlob blob, TActorContext::TPtr) {
        if (blob.Type != TBlob::PointerType::Near || bulk.ReadOn == NotReadOn) {
            Failure.Fail("bulk " + std::to_string(bulk.Seq) + " was not deserialized by the inbound");
        }
        if (bulk.Seq != Bulks || bulk.Value != std::string(BulkSize(bulk.Seq), static_cast<char>('a' + bulk.Seq % 26))) {
            Failure.Fail("bulk " + std::to_string(Bulks) + " differs");
        }
        ++Bulks;
    }

    void Receive(TMark&& mark, TBlob, TActorContext::TPtr ctx) {
        if (mark.Seq + 1 != Bulks) {
            Failure.Fail("mark " + std::to_string(mark.Seq) + " after " + std::to_string(Bulks) + " bulks");
        }
        ctx->Send<TPong>(ctx->Sender(), TPong{mark.Seq, mark.Seq * 3});
    }

    void HandleUnknownMessage(TMessageId, TBlob, TActorContext::TPtr) {
    }

    static size_t BulkSize(uint64_t seq) {
        return seq % 16 == 15 ? 100 * 1024 + seq : seq % 300;
    }

private:
    std::thread::id NotReadOn;
    TFailure& Failure;
    uint64_t Bulks = 0;
};

class TPongCollector : public IBehaviorActor, public TBehavior<TPongCollector, TPong> {
public:
    explicit TPongCollector(TReplies& replies)
        : Replies(replies)
    {
        Become(this);
    }

    void Receive(TPong&& reply, TBlob, TActorContext::TPtr) {
        Replies.Add(reply);
    }

    void HandleUnknownMessage(TMessageId, TBlob, TActorContext::TPtr) {
    }

    TReplies& Replies;
};

} // namespace

#endif // _WIN32
