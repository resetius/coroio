#pragma once

#include <atomic>
#include <cassert>
#include <cstdint>

namespace NNet {

/**
 * @brief Bounded FIFO of ids that one thread runs and other threads steal from.
 *
 * Each loop of the actor pool keeps the actors it will run in one. The owner
 * pushes at the tail without a read-modify-write. The owner and the thieves take
 * from the head with a CAS, and a thief takes about half of the queue at once. FIFO and not
 * a LIFO deque (D. Chase, Y. Lev, SPAA 2005, doi:10.1145/1073970.1073974): what was
 * queued first runs first; a pool that wants locality keeps a LIFO slot of its own.
 *
 * Values are nonzero ids; `Pop` returns 0 when the queue is empty.
 */
class TRunQueue {
public:
    static constexpr uint32_t Capacity = 256;
    // The indices wrap at 2^32, which Capacity divides. A thief that sleeps between its read
    // of the head and its CAS while the head moves by a multiple of 2^32 would win: accepted.
    static_assert((Capacity & (Capacity - 1)) == 0);

    /// Owner only. False if the queue is full.
    bool Push(uint32_t id) {
        assert(id != 0 && "0 is what Pop returns for an empty queue");
        const uint32_t tail = Tail_.load(std::memory_order_relaxed);
        // Acquire: a thief has read a cell before it moved the head past it
        const uint32_t head = Head_.load(std::memory_order_acquire);
        if (tail - head >= Capacity) {
            return false;
        }
        Cells_[tail % Capacity].store(id, std::memory_order_relaxed);
        Tail_.store(tail + 1, std::memory_order_release);
        return true;
    }

    /// Owner or thief: the oldest id, or 0.
    uint32_t Pop() {
        uint32_t head = Head_.load(std::memory_order_acquire);
        while (true) {
            const uint32_t tail = Tail_.load(std::memory_order_acquire);
            if (head == tail) {
                return 0;
            }
            // Atomic: with a stale head this cell may be written again; the CAS then fails
            const uint32_t id = Cells_[head % Capacity].load(std::memory_order_relaxed);
            if (Head_.compare_exchange_weak(head, head + 1, std::memory_order_acq_rel, std::memory_order_acquire)) {
                return id;
            }
        }
    }

    /**
     * @brief Thief: moves the older half of this queue (rounded up) to `into`. Returns how many.
     *
     * `into` belongs to the calling thread and is empty.
     */
    uint32_t StealInto(TRunQueue& into) {
        assert(&into != this && into.Size() == 0 && "steal into the caller's own empty queue");
        uint32_t head = Head_.load(std::memory_order_acquire);
        while (true) {
            const uint32_t tail = Tail_.load(std::memory_order_acquire);
            const uint32_t size = tail - head;
            if (size == 0) {
                return 0;
            }
            if (size > Capacity) {
                // The head was read long before the tail
                head = Head_.load(std::memory_order_acquire);
                continue;
            }
            const uint32_t count = size - size / 2;
            const uint32_t intoTail = into.Tail_.load(std::memory_order_relaxed);
            for (uint32_t i = 0; i < count; ++i) {
                const uint32_t id = Cells_[(head + i) % Capacity].load(std::memory_order_relaxed);
                into.Cells_[(intoTail + i) % Capacity].store(id, std::memory_order_relaxed);
            }
            if (Head_.compare_exchange_weak(head, head + count, std::memory_order_acq_rel, std::memory_order_acquire)) {
                into.Tail_.store(intoTail + count, std::memory_order_release);
                return count;
            }
        }
    }

    /// Owner only: an upper bound, as thieves only make the queue shorter; 0 after its Pop returned 0.
    uint32_t Size() const {
        return Tail_.load(std::memory_order_relaxed) - Head_.load(std::memory_order_relaxed);
    }

private:
    std::atomic<uint32_t> Head_ = 0;
    std::atomic<uint32_t> Tail_ = 0;
    std::atomic<uint32_t> Cells_[Capacity] = {};
};

} // namespace NNet
