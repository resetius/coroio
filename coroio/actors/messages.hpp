#pragma once

#include <memory>
#include <cstring>
#include <limits>
#include <span>
#include <stdexcept>
#include <type_traits>
#include <functional>

#include "actorid.hpp"

namespace NNet {
namespace NActors {

struct TContextDeleter {
    TContextDeleter() = default;

    TContextDeleter(void (*func)(void*, void*), void* ctx)
        : Release(func)
        , Context(ctx)
    { }

    void operator()(void* ptr) {
        Release(Context, ptr);
    }

    void (*Release)(void*, void*) = nullptr;
    void* Context = nullptr;
};

template<typename TLambda>
struct TLambdaToContextDeleter {
    static_assert(
        std::is_empty_v<TLambda> || sizeof(TLambda) <= sizeof(void*),
        "Lambda must be stateless or capture only one pointer-sized value");

    // Stateless lambda to context deleter conversion
    template<typename F>
    static std::enable_if_t<std::is_empty_v<std::decay_t<F>>, TContextDeleter>
    Convert(F&& lambda) {
        auto func_ptr = +[](void* /*unused*/, void* ptr) {
            std::decay_t<F>{}(ptr);
        };
        return TContextDeleter{func_ptr, nullptr};
    }

    template<typename F>
    static std::enable_if_t<!std::is_empty_v<std::decay_t<F>>, TContextDeleter>
    Convert(F&& lambda) {
        void* captured_ptr = ExtractCapturedPointer(lambda);

        auto func_ptr = +[](void* ctx, void* ptr) {
            using LambdaType = std::decay_t<F>;
            alignas(LambdaType) char buffer[sizeof(LambdaType)];
            *reinterpret_cast<void**>(buffer) = ctx;
            auto* lambda_ptr = reinterpret_cast<LambdaType*>(buffer);
            (*lambda_ptr)(ptr);
        };

        return TContextDeleter{func_ptr, captured_ptr};
    }

private:
    template<typename F>
    static void* ExtractCapturedPointer(const F& lambda) {
        return *reinterpret_cast<void* const*>(&lambda);
    }
};

struct TBlobDeleter {
    TBlobDeleter() = default;

    template<typename TFunc>
    TBlobDeleter(TFunc&& func)
        : Release(TLambdaToContextDeleter<TFunc>::Convert(std::forward<TFunc>(func)))
    { }

    void operator()(void* ptr) {
        Release(ptr);
    }

    TContextDeleter Release;
};

/**
 * @brief Opaque message payload with Near/Far duality.
 *
 * Wraps an arbitrary message value for routing through the actor system.
 * Two modes exist depending on whether the message stays in-process or
 * crosses a node boundary:
 *
 * - **Near** — a live C++ object pointer. Zero-copy for local delivery.
 *   POD types use a pool allocator; non-POD types use `new`.
 * - **Far** — a flat byte buffer for network transmission. POD: the Near
 *   pointer is reused as-is (bytes are already contiguous). Non-POD:
 *   written by `SerializeTo` (see `SerializeFar` / `SerializeFarInplace`).
 *
 * Move-only; owns the payload via `TRawPtr`.
 */
struct TBlob {
    using TRawPtr = std::unique_ptr<void, TBlobDeleter>;
    TRawPtr Data = {};   ///< Owned payload (Near: object ptr; Far: byte buffer)
    uint32_t Size = 0;   ///< Payload size in bytes (0 for empty/sentinel blobs)
    enum class PointerType {
        Near,  ///< Live object pointer — valid only within the same process
        Far    ///< Serialized byte buffer — safe to copy across the network
    } Type;
};

/**
 * @brief `true` if `T` qualifies for zero-overhead Near↔Far conversion.
 *
 * Requires `std::is_trivially_copyable_v<T> && std::is_standard_layout_v<T>`.
 * For POD types `SerializeFar` is a no-op and `SerializeFarInplace` writes
 * raw bytes directly into the network buffer without any extra allocation.
 */
template<typename T>
constexpr bool is_pod_v = std::is_trivially_copyable_v<T> && std::is_standard_layout_v<T>;

/**
 * @brief `true` if `T` declares `using LocalMessage = ...;` (any type).
 *
 * Local messages are never sent to remote nodes, so no Far serialization
 * (`SerializedSize<T>` / `SerializeTo<T>`) is required for them. Sending one to an actor on
 * another node is dropped (and logged).
 */
template<typename T, typename = void>
struct is_local_message : std::false_type {};

template<typename T>
struct is_local_message<T, std::void_t<typename T::LocalMessage>> : std::true_type {};

template<typename T>
constexpr bool is_local_message_v = is_local_message<T>::value;

template<typename T, typename = void>
struct has_data_members : std::true_type {};

template<typename T>
struct has_data_members<T, std::enable_if_t<
    std::is_empty_v<T> &&
    std::is_trivial_v<T> &&
    std::is_standard_layout_v<T>
>> : std::false_type {};

template<typename T>
constexpr bool has_data_members_v = has_data_members<T>::value;

template<typename T>
constexpr size_t sizeof_data() {
    if constexpr (has_data_members_v<T>) {
        return sizeof(T);
    } else {
        return 0;
    }
}

template<typename T, typename TAllocator, typename... Args>
typename std::enable_if_t<is_pod_v<T>, TBlob>
SerializePodNear(TAllocator& alloc, Args&&... args)
{
    constexpr uint32_t size = sizeof_data<T>();

    TBlob::TRawPtr rawPtr = nullptr;

    if constexpr (size > 0) {
        auto* data = alloc.Acquire(size);
        new (data) T(std::forward<Args>(args)...);

        rawPtr = TBlob::TRawPtr(data, TBlobDeleter{[&alloc](void* ptr) {
            alloc.Release(ptr);
        }});
    }

    return TBlob{std::move(rawPtr), size, TBlob::PointerType::Near};
}

template<typename T, typename TAllocator, typename... Args>
typename std::enable_if_t<!is_pod_v<T>, TBlob>
SerializeNonPodNear(TAllocator& alloc, Args&&... args)
{
    T* obj = new T(std::forward<Args>(args)...);

    auto rawPtr = TBlob::TRawPtr(obj, TBlobDeleter{[](void* ptr) {
        delete reinterpret_cast<T*>(ptr);
    }});

    return TBlob{std::move(rawPtr), sizeof(T), TBlob::PointerType::Near};
}

/**
 * @brief Creates a Near blob containing a newly constructed `T`.
 *
 * POD types are placed into `alloc` (arena/pool); non-POD types use `new`.
 * The returned blob is the canonical form for local actor message delivery.
 *
 * @tparam T          Message type.
 * @tparam TAllocator Allocator with `Acquire(size_t) → void*` / `Release(void*)`.
 * @param alloc       Allocator used for POD objects (non-POD always use `new`).
 * @param args        Constructor arguments forwarded to `T`.
 */
template<typename T, typename TAllocator, typename... Args>
TBlob SerializeNear(TAllocator& alloc, Args&&... args)
{
    if constexpr (is_pod_v<T>) {
        return SerializePodNear<T>(alloc, std::forward<Args>(args)...);
    } else {
        return SerializeNonPodNear<T>(alloc, std::forward<Args>(args)...);
    }
}

/**
 * @brief User-provided hooks that write the Far form of a non-POD message.
 *
 * Specialize both to let a non-POD message cross node boundaries (and
 * `DeserializeFrom<T>` for the receiving side). `SerializedSize` returns the
 * exact payload size; `SerializeTo` then writes exactly that many bytes into
 * `out`, which is a region of the node's outbound buffer (`out.size()` equals
 * `SerializedSize(obj)`; it may be unaligned and it is not zeroed: it holds whatever the
 * buffer held before, and a byte that `SerializeTo` skips is sent as it is; a build without
 * `NDEBUG` fills it with `0xA5` first). The unspecialized templates
 * trigger a `static_assert` when a non-POD type is sent to a remote node.
 *
 * @code
 * template<>
 * size_t SerializedSize<MyMsg>(const MyMsg& msg) {
 *     return msg.Text.size();
 * }
 *
 * template<>
 * void SerializeTo<MyMsg>(const MyMsg& msg, std::span<char> out) {
 *     std::memcpy(out.data(), msg.Text.data(), out.size());
 * }
 * @endcode
 */
template<typename T>
size_t SerializedSize(const T& obj)
{
    static_assert(sizeof(T) == 0, "Serialization not implemented for this type");
    return 0;
}

template<typename T>
void SerializeTo(const T& obj, std::span<char> out)
{
    static_assert(sizeof(T) == 0, "Serialization not implemented for this type");
}

/// `SerializedSize(obj)`, checked against the 32-bit size field of `THeader`.
template<typename T>
uint32_t FarPayloadSize(const T& obj)
{
    const size_t size = SerializedSize(obj);
    if (size > std::numeric_limits<uint32_t>::max()) {
        throw std::length_error("far message payload exceeds 4 GiB");
    }
    return static_cast<uint32_t>(size);
}

/**
 * @brief Converts a Near blob to a Far (wire-safe) blob.
 *
 * POD: marks the existing blob as Far without copying — raw bytes are already
 * contiguous and safe to transmit. Non-POD: allocates `SerializedSize<T>`
 * bytes and fills them with `SerializeTo<T>`.
 *
 * @param blob Near blob to convert (moved in).
 * @return Far blob ready for sending over the network.
 */
template<typename T>
TBlob SerializeFar(TBlob blob)
{
    if constexpr (is_pod_v<T>) {
        blob.Type = TBlob::PointerType::Far;
        return blob; // For POD, far == near, just share the pointer
    } else {
        T* obj = reinterpret_cast<T*>(blob.Data.get());
        const uint32_t size = FarPayloadSize(*obj);
        auto rawPtr = TBlob::TRawPtr(::operator new(size), TBlobDeleter{[](void* ptr) {
            ::operator delete(ptr);
        }});
        SerializeTo(*obj, std::span<char>(static_cast<char*>(rawPtr.get()), size));
        return TBlob{std::move(rawPtr), size, TBlob::PointerType::Far};
    }
}

/**
 * @brief Wire alignment of the payload of `T`: `T::PayloadAlignment` if declared, else 1.
 *
 * A type declares `static constexpr size_t PayloadAlignment = N;` (a power of two up
 * to `MaxPayloadAlignment`) to get its payload at a stream offset that is a multiple
 * of N: the writer puts zero padding after the header and stores its length in the
 * top bits of `THeader::MessageId`. `TZeroCopyEnvelopeReaderV2` keeps chunk addresses
 * congruent to stream offsets modulo `MaxPayloadAlignment`, so the payload is N-aligned
 * in memory; the other readers copy payloads into `operator new` memory. Frames of
 * types without it are written exactly as before.
 */
template<typename T, typename = void>
struct payload_alignment : std::integral_constant<size_t, 1> {};

template<typename T>
struct payload_alignment<T, std::void_t<decltype(T::PayloadAlignment)>>
    : std::integral_constant<size_t, T::PayloadAlignment> {};

template<typename T>
constexpr size_t payload_alignment_v = payload_alignment<T>::value;

/// Padding after a header written at stream offset `offset` that aligns the payload to `alignment`.
inline uint32_t PayloadPadding(uint64_t offset, size_t alignment) {
    return static_cast<uint32_t>((0 - (offset + sizeof(THeader))) & (alignment - 1));
}

/// Payload size of the filler frame: the header and the payload take a multiple of
/// `MaxPayloadAlignment` (24 + 8), so the padding alone sets the frame size modulo it.
constexpr uint32_t FillerPayloadSize = static_cast<uint32_t>((0 - sizeof(THeader)) % MaxPayloadAlignment);
/// Largest frame written by `WriteFiller`.
constexpr size_t MaxFillerSize = sizeof(THeader) + MaxPayloadAlignment - 1 + FillerPayloadSize;

/**
 * @brief Writes the first frame of a new stream whose next frames were padded for stream offset `offset`.
 *
 * The frame is the header, `offset % MaxPayloadAlignment` bytes of padding and `FillerPayloadSize`
 * bytes, so its size is congruent to `offset` and the next frames keep their padding. Returns the
 * size, 0 when `offset` is a multiple of `MaxPayloadAlignment`. The id is `FillerMessageId`, and the
 * padding is never empty: readers look for the filler only on the padded path and drop it.
 */
inline size_t WriteFiller(char (&out)[MaxFillerSize], uint64_t offset) {
    const uint32_t padding = static_cast<uint32_t>(offset % MaxPayloadAlignment);
    if (padding == 0) {
        return 0;
    }
    const THeader header{.MessageId = FillerMessageId | (padding << HeaderPaddingShift), .Size = FillerPayloadSize};
    const size_t size = sizeof(header) + padding + FillerPayloadSize;
    std::memset(out, 0, size);
    std::memcpy(out, &header, sizeof(header));
    return size;
}

/**
 * @brief Abstract write-buffer interface used by the actor transport layer.
 *
 * Follows an acquire/commit pattern: call `Acquire` to reserve contiguous
 * space, write into it, then call `Commit` with the number of bytes actually
 * written. This allows zero-copy serialization directly into network buffers.
 */
class IOutputStream {
public:
    virtual ~IOutputStream() = default;
    /// Reserves `size` contiguous bytes after the committed ones and returns a span over them.
    /// A reservation that is not committed (its writer threw) is reused by the next `Acquire`.
    virtual std::span<char> Acquire(size_t size) = 0;
    /// Marks `size` previously acquired bytes as ready to send.
    virtual void Commit(size_t size) = 0;
    /// Stream offset of the next `Acquire`, or a value congruent to it mod `MaxPayloadAlignment`:
    /// payloads with `PayloadAlignment` are padded relative to it, and only their writers call it.
    /// The default suits a stream that keeps each frame in its own buffer.
    virtual uint64_t Offset() const {
        return 0;
    }
};

/**
 * @brief Serializes a message directly into a stream buffer with a `THeader` prefix.
 *
 * Used by `IActorRuntime::SendFar` when routing to a remote node. Writes
 * `THeader + payload` into the node's outbound buffer in one contiguous
 * region — no intermediate allocation.
 *
 * POD: copies raw bytes. Non-POD: reserves `SerializedSize<T>` bytes after the
 * header and lets `SerializeTo<T>` write them in place. A type with
 * `PayloadAlignment` gets zero padding between the header and the payload.
 *
 * @tparam T       Message type.
 * @tparam TStream Stream with `Acquire(size_t) → span<char>` / `Commit(size_t)`,
 *                 and `Offset()` (the stream offset of the next `Acquire`) for
 *                 types with `PayloadAlignment`.
 * @param stream    Output stream (e.g. `TNode`'s outbound buffer).
 * @param sender    Actor ID written into the `THeader`.
 * @param recipient Actor ID written into the `THeader`.
 * @param args      Constructor arguments forwarded to `T`.
 */
template<typename T, typename TStream, typename... Args>
void SerializeFarInplace(TStream& stream, TActorId sender, TActorId recipient, Args&&... args)
{
    static_assert(T::MessageId <= MaxMessageId, "the top bits of THeader::MessageId hold the payload padding");
    static_assert(T::MessageId != FillerMessageId, "the id of the filler frame is reserved");
    constexpr size_t alignment = payload_alignment_v<T>;
    static_assert(alignment > 0 && (alignment & (alignment - 1)) == 0 && alignment <= MaxPayloadAlignment,
        "PayloadAlignment must be a power of two up to MaxPayloadAlignment");
    uint32_t padding = 0;
    if constexpr (alignment > 1) {
        padding = PayloadPadding(stream.Offset(), alignment);
    }
    const TMessageId messageId = T::MessageId | (padding << HeaderPaddingShift);
    if constexpr (is_pod_v<T>) {
        const size_t size = sizeof(THeader) + padding + sizeof_data<T>();
        auto buf = stream.Acquire(size);
        char* p = static_cast<char*>(buf.data());
        // The buffer position follows the previous payload, so it may be unaligned for THeader.
        const THeader header{sender, recipient, messageId, sizeof_data<T>()};
        std::memcpy(p, &header, sizeof(header));
        p += sizeof(THeader);
        std::memset(p, 0, padding);
        p += padding;
        // The buffer may be unaligned for T too: T is built aside and copied, like the header.
        const T obj(std::forward<Args>(args)...);
        std::memcpy(p, &obj, sizeof_data<T>());
        stream.Commit(size);
    } else {
        const T obj(std::forward<Args>(args)...);
        const uint32_t payload = FarPayloadSize(obj);
        const size_t size = sizeof(THeader) + padding + payload;
        auto buf = stream.Acquire(size);
        const THeader header{sender, recipient, messageId, payload};
        std::memcpy(buf.data(), &header, sizeof(header));
        std::memset(buf.data() + sizeof(THeader), 0, padding);
        SerializeTo(obj, std::span<char>(buf.data() + sizeof(THeader) + padding, payload));
        stream.Commit(size);
    }
}

/**
 * @brief Returns a reference (or value for empty types) to `T` inside a Near blob.
 *
 * For types with data members: returns `T&` — zero-copy cast from `blob.Data.get()`.
 * For empty types (no data members): returns a default-constructed `T` by value
 * (no storage is allocated for empty messages).
 *
 * @param blob Near blob to read from.
 * @return `T&` if `T` has data members; `T` by value if `T` is empty.
 */
template<typename T>
auto DeserializeNear(const TBlob& blob) -> std::conditional_t<sizeof_data<T>() == 0, T, T&> {
    if constexpr (sizeof_data<T>() == 0) {
        return T{};
    } else {
        return *reinterpret_cast<T*>(blob.Data.get());
    }
}

/**
 * @brief User-provided hook that builds a non-POD message from its Far form.
 *
 * Specialize alongside `SerializedSize<T>` / `SerializeTo<T>`. The payload is
 * `blob.Data.get()` / `blob.Size` as delivered by the envelope reader. The
 * message may keep pointers into it by taking `blob.Data`: `DeserializeFar`
 * then leaves the blob empty (`Size` 0), so it can no longer be forwarded.
 * Otherwise the caller frees the blob. The default `TZeroCopyEnvelopeReader`
 * allocates every payload with `operator new` (16-byte aligned);
 * `TZeroCopyEnvelopeReaderV2` hands out bytes inside its chunks, aligned only
 * for a type with `PayloadAlignment`; such a blob may outlive the reader and be
 * released on any thread. The unspecialized template triggers a `static_assert`
 * when called without a specialization.
 *
 * @code
 * template<>
 * void DeserializeFrom<MyMsg>(MyMsg& msg, TBlob& blob) {
 *     msg.Text.assign(static_cast<const char*>(blob.Data.get()), blob.Size);
 * }
 * @endcode
 */
template<typename T>
void DeserializeFrom(T& obj, TBlob& blob) {
    static_assert(sizeof(T) == 0, "Deserialization not implemented for this type");
}

/**
 * @brief Deserializes a Far blob back into a `T`.
 *
 * POD: same as `DeserializeNear` — `T&` into the bytes for a type with data
 * members, a default-constructed `T` for an empty one. Non-POD: calls
 * `DeserializeFrom<T>` and returns `T` by value; when it takes the blob's
 * bytes, the blob is left empty.
 *
 * @param blob Far blob received from the network.
 * @return `T&` for POD types with data; `T` by value for non-POD or empty types.
 */
template<typename T>
auto DeserializeFar(TBlob& blob) -> std::conditional_t<is_pod_v<T> && (sizeof_data<T>()>0), T&, T> {
    if constexpr (is_pod_v<T>) {
        return DeserializeNear<T>(blob);
    } else {
        T obj;
        DeserializeFrom(obj, blob);
        if (!blob.Data) {
            blob.Size = 0;
        }
        return obj;
    }
}

} // namespace NActors
} // namespace NNet
