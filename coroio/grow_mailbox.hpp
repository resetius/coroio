#pragma once

#include <algorithm>
#include <atomic>
#include <bit>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <new>
#include <optional>
#include <stdexcept>
#include <type_traits>
#include <utility>

namespace NNet {

namespace NDetail {

inline constexpr size_t MailboxCacheLine = 64;

/**
 * @brief Bounded ring with many producers and one consumer; a level of `TGrowMailbox`.
 *
 * Every cell carries a sequence number, and the consumer keeps its head to itself, as in
 * SCQ (R. Nikolaev, DISC 2019, doi:10.4230/LIPIcs.DISC.2019.28) with a single consumer.
 * Bit 63 of the tail closes the ring, as the CLOSED bit of CRQ (A. Morrison, Y. Afek,
 * PPoPP 2013, doi:10.1145/2442516.2442527): no push succeeds after `Close`.
 *
 * A cell is free for position `p` when its number is `p`, and holds the value of `p`
 * when it is `p + 1`. Positions are 64-bit and never wrap, so there is no ABA.
 */
template<typename T>
class TMpscRing {
public:
    static constexpr uint64_t ClosedBit = uint64_t(1) << 63;

    enum class EPush {
        Ok,
        Full,
        Closed,
    };

    /// `capacity` is a power of two, at least 2: with one cell "written" and "free" look the same.
    explicit TMpscRing(size_t capacity)
        : Mask_(capacity - 1)
        , Cells_(new TCell[capacity])
    {
        assert(capacity >= 2 && (capacity & Mask_) == 0);
        for (size_t i = 0; i < capacity; ++i) {
            Cells_[i].Seq.store(i, std::memory_order_relaxed);
        }
    }

    /// Destroys the values that were not popped. The producers have stopped.
    ~TMpscRing() {
        const uint64_t tail = Tail_.load(std::memory_order_relaxed) & ~ClosedBit;
        for (uint64_t pos = Head_; pos != tail; ++pos) {
            Value(Cells_[pos & Mask_])->~T();
        }
        delete[] Cells_;
    }

    TMpscRing(const TMpscRing&) = delete;
    TMpscRing& operator=(const TMpscRing&) = delete;

    /// Any thread. Moves from `value` only on `Ok`.
    EPush TryPush(T& value) {
        uint64_t pos = Tail_.load(std::memory_order_relaxed);
        TCell* cell = nullptr;
        while (true) {
            if (pos & ClosedBit) {
                return EPush::Closed;
            }
            cell = &Cells_[pos & Mask_];
            // Acquire: the consumer has moved the previous value out before it freed the cell
            const int64_t diff = static_cast<int64_t>(cell->Seq.load(std::memory_order_acquire) - pos);
            if (diff == 0) {
                // Relaxed: the tail only hands out positions, the cell number orders the data
                if (Tail_.compare_exchange_weak(pos, pos + 1, std::memory_order_relaxed, std::memory_order_relaxed)) {
                    break;
                }
            } else if (diff < 0) {
                return EPush::Full;
            } else {
                pos = Tail_.load(std::memory_order_relaxed);
            }
        }
        new (cell->Storage) T(std::move(value));
        cell->Seq.store(pos + 1, std::memory_order_release);
        return EPush::Ok;
    }

    /// Consumer only. Empty also while the cell at the head is claimed and not written yet.
    std::optional<T> TryPop() {
        TCell& cell = Cells_[Head_ & Mask_];
        if (cell.Seq.load(std::memory_order_acquire) != Head_ + 1) {
            return std::nullopt;
        }
        T* value = Value(cell);
        std::optional<T> result(std::move(*value));
        value->~T();
        // Free for the position one lap ahead
        cell.Seq.store(Head_ + Mask_ + 1, std::memory_order_release);
        ++Head_;
        return result;
    }

    /// Any thread.
    void Close() {
        Tail_.fetch_or(ClosedBit, std::memory_order_acq_rel);
    }

    /// Consumer only: closed, and every value pushed before has been popped.
    bool Finished() const {
        const uint64_t tail = Tail_.load(std::memory_order_acquire);
        return (tail & ClosedBit) && Head_ == (tail & ~ClosedBit);
    }

    size_t Capacity() const {
        return Mask_ + 1;
    }

private:
    // A value and its number in one line, so producers of neighbouring cells do not share lines
    struct alignas(MailboxCacheLine) TCell {
        std::atomic<uint64_t> Seq;
        alignas(T) std::byte Storage[sizeof(T)];
    };

    static T* Value(TCell& cell) {
        return std::launder(reinterpret_cast<T*>(cell.Storage));
    }

    const uint64_t Mask_;
    TCell* const Cells_;
    alignas(MailboxCacheLine) std::atomic<uint64_t> Tail_ = 0;
    alignas(MailboxCacheLine) uint64_t Head_ = 0;
};

} // namespace NDetail

/**
 * @brief Unbounded lock-free queue with many producers and one consumer, without links.
 *
 * Values are moved into the cells of a ring (`NDetail::TMpscRing`), so a push neither
 * allocates nor links a node. When the open ring is full, the producer that sees it
 * closes it and opens the next ring, twice as large, from a fixed directory of `Levels`
 * rings. Rings are never freed while the mailbox lives: a slow producer may still hold
 * a pointer to a closed ring, and a level is allocated once, so no reclamation scheme
 * is needed. A mailbox that keeps up stays in one ring.
 *
 * All rings together are smaller than twice the largest one. While a level opens, every
 * producer that finds it without a ring allocates one, so that none waits for another,
 * and all but one free theirs again: with P producers in `Push` at once, the memory
 * briefly stays below P + 1 times the new ring.
 *
 * `Push` may be called from any thread, `Pop` from one thread at a time. Values of one
 * producer are popped in the order it pushed them, and a push that happens before
 * another is popped first: the producers go to later rings only, and the consumer
 * leaves a ring only when it is closed and empty.
 *
 * The mailbox does not wake the consumer. A producer notifies after every push, and
 * an `INotifier` coalesces the notifications:
 *
 * @code
 * // Any producer thread
 * mailbox.Push(std::move(value));
 * notifier.Notify();
 *
 * // Consumer coroutine on the notifier's poller
 * while (true) {
 *     co_await notifier.Wait();
 *     while (auto value = mailbox.Pop()) {
 *         Process(*value);
 *     }
 * }
 * @endcode
 *
 * `Pop` may miss a value whose producer has claimed a cell and not written it yet; that
 * producer notifies after it writes.
 *
 * @tparam T      Value type; its move constructor must not throw.
 * @tparam Levels Size of the directory: the mailbox holds up to `initialCapacity * (2^Levels - 1)` values.
 *
 * @note Stop the producers and the consumer before destroying the mailbox. The destructor
 *       destroys the values that were not popped.
 */
template<typename T, size_t Levels = 32>
class TGrowMailbox {
    static_assert(std::is_nothrow_move_constructible_v<T>,
        "a producer must not leave a claimed cell unwritten");

    using TRing = NDetail::TMpscRing<T>;

public:
    /// `initialCapacity` is the size of the first ring, rounded up to a power of two, at least 2.
    explicit TGrowMailbox(size_t initialCapacity = 64)
        : Initial_(std::bit_ceil(std::max<size_t>(initialCapacity, 2)))
        , Consuming_(new TRing(Initial_))
    {
        Rings_[0].store(Consuming_, std::memory_order_relaxed);
    }

    ~TGrowMailbox() {
        for (auto& ring : Rings_) {
            delete ring.load(std::memory_order_relaxed);
        }
    }

    TGrowMailbox(const TGrowMailbox&) = delete;
    TGrowMailbox& operator=(const TGrowMailbox&) = delete;

    /**
     * @brief Appends a value. Any thread.
     *
     * @throws std::bad_alloc if the next ring cannot be allocated, std::length_error if the
     *         directory is exhausted. `value` is left as it was.
     */
    void Push(T&& value) {
        while (true) {
            // Acquire pairs with the CAS in Grow: the ring of a level is set before the level opens
            const uint32_t open = Open_.load(std::memory_order_acquire);
            TRing* ring = Rings_[open].load(std::memory_order_acquire);
            const auto result = ring->TryPush(value);
            if (result == TRing::EPush::Ok) {
                return;
            }
            if (result == TRing::EPush::Full) {
                ring->Close();
            }
            Grow(open);
        }
    }

    /// Removes the oldest value, or returns nothing if there is none. Consumer only.
    std::optional<T> Pop() {
        while (true) {
            if (auto value = Consuming_->TryPop()) {
                return value;
            }
            // A level opens only after the ring below it is closed
            if (Open_.load(std::memory_order_acquire) <= Current_ || !Consuming_->Finished()) {
                return std::nullopt;
            }
            ++Current_;
            Consuming_ = Rings_[Current_].load(std::memory_order_acquire);
        }
    }

    /// Capacity of the ring that producers push to now. Any thread; for diagnostics and tests.
    size_t Capacity() const {
        return Initial_ << Open_.load(std::memory_order_relaxed);
    }

private:
    // Any producer that saw the ring of `open` closed helps to open the next level
    void Grow(uint32_t open) {
        if (open + 1 == Levels) {
            throw std::length_error("TGrowMailbox: all levels are used");
        }
        if (!Rings_[open + 1].load(std::memory_order_acquire)) {
            auto* fresh = new TRing(Initial_ << (open + 1));
            TRing* expected = nullptr;
            if (!Rings_[open + 1].compare_exchange_strong(expected, fresh,
                    std::memory_order_acq_rel, std::memory_order_acquire))
            {
                delete fresh;
            }
        }
        uint32_t expected = open;
        Open_.compare_exchange_strong(expected, open + 1, std::memory_order_acq_rel, std::memory_order_relaxed);
    }

    const size_t Initial_;
    // Read by every push, changed once per level
    alignas(NDetail::MailboxCacheLine) std::atomic<uint32_t> Open_ = 0;
    std::atomic<TRing*> Rings_[Levels];
    // Consumer only
    alignas(NDetail::MailboxCacheLine) uint32_t Current_ = 0;
    TRing* Consuming_;
};

} // namespace NNet
