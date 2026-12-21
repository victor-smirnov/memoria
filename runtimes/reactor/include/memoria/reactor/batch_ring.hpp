// Copyright 2026 Ralph Montague
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#pragma once

// A bounded MPMC ring where producers and consumers claim whole batches of
// cells with one compare-and-swap each (docs/reactor-queues.md, kind 3).
//
// The cells carry sequence numbers, as in Vyukov's bounded MPMC queue. The
// ring's positions are 64-bit counters that only grow: `tail_` is the next
// position a producer claims, `head_` the next one a consumer claims. The
// cell of position p is cells_[p % capacity], and its sequence number says
// what state that cell is in for position p:
//
//   seq == p              free: a producer may claim position p
//   seq == p + 1          filled: a consumer may claim position p
//   seq == p + capacity   taken: free for position p + capacity
//
// A producer reads `tail_` (pos), counts the cells pos, pos + 1, ... that are
// free for their position (up to the batch it wants), and claims them all
// with one CAS of `tail_` from pos to pos + k. A consumer does the same with
// `head_` and filled cells. After its CAS a producer writes the values and
// stores seq = p + 1 (release) in each cell; a consumer reads the values and
// stores seq = p + capacity (release).
//
// Why this is correct, ABA included:
//
// - A cell's sequence number only grows, and its value names one position
//   exactly: free values are p (= c mod capacity for cell c) and filled values
//   are p + 1 (= c + 1 mod capacity), which differ for a capacity of 2 or
//   more. So a scan that reads seq == p for the cell of p knows that position
//   p, not some earlier or later lap, is free at that moment.
// - Once seq == p (free for p), only the producer that claims position p
//   changes it, and claiming p needs a CAS that moves `tail_` over p. The CAS
//   from pos succeeds only if `tail_` still equals pos, so nobody claimed
//   any of pos .. pos + k - 1 in between, and the cells the scan saw free are
//   still free and now belong to this producer. The same holds for consumers
//   with `head_` and filled cells.
// - A producer with a stale `tail_` may see a cell that another producer has
//   claimed but not written yet (its seq is still p): its CAS fails, because
//   `tail_` has moved. A consumer with a stale `head_` may see a cell another
//   consumer claimed but has not released (seq still p + 1): its CAS fails.
// - The positions are 64-bit and never wrap in practice (2^64 claims), so a
//   CAS can never succeed against a counter that went round to the same
//   value: there is no ABA on `tail_` or `head_`.
// - Ordering: the producer's acquire load of seq == p synchronizes with the
//   release store of the consumer that freed the cell, so the consumer's
//   read of the old value happened before the new write; the consumer's
//   acquire load of seq == p + 1 synchronizes with the producer's release
//   store, so the value is visible. The CASes themselves need no ordering.
//
// No side ever waits for the other. A consumer claims only filled cells, so it
// never spins on a cell a producer claimed and has not written yet (the
// prototype in the removed benchmarks/queues_bench.cpp did); it takes the filled cells
// before it, or nothing. A producer that stops between its CAS and its
// writes holds up the consumers of the positions after it until it writes:
// the ring is not lock-free in that window, as Vyukov's queue is not.
//
// `T` is copied in and out with plain loads and stores: it must be trivially
// copyable (a pointer, an integer).

#include <memoria/core/config.hpp>
#include <memoria/core/error.hpp>

#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <type_traits>

namespace memoria::reactor {

template <typename T>
class BatchRing {
    static_assert(std::is_trivially_copyable_v<T>, "the ring copies values with plain loads and stores");

    // 16 bytes for a pointer: four cells a cache line, so a batch of 32 is
    // eight lines.
    struct Cell {
        std::atomic<uint64_t> seq;
        T value;
    };

    alignas(64) std::atomic<uint64_t> tail_{0};
    alignas(64) std::atomic<uint64_t> head_{0};
    alignas(64) uint64_t capacity_;
    uint64_t mask_;
    std::unique_ptr<Cell[]> cells_;

public:
    // `capacity` is a power of two, 2 or more.
    explicit BatchRing(uint64_t capacity):
        capacity_(capacity), mask_(capacity - 1), cells_(new Cell[capacity])
    {
        if (capacity < 2 || !std::has_single_bit(capacity)) {
            panic("a BatchRing of capacity {}: must be a power of two, 2 or more", capacity);
        }
        for (uint64_t c = 0; c < capacity; c++) {
            cells_[c].seq.store(c, std::memory_order_relaxed);
        }
        std::atomic_thread_fence(std::memory_order_release);
    }

    BatchRing(const BatchRing&) = delete;
    BatchRing& operator=(const BatchRing&) = delete;

    uint64_t capacity() const noexcept {
        return capacity_;
    }

    // Claims up to `n` free cells with one CAS and writes values[0 .. k) into
    // them, in order. Returns k: 0 if the ring is full. Never waits.
    size_t try_push(const T* values, size_t n) noexcept
    {
        uint64_t pos = tail_.load(std::memory_order_relaxed);
        uint64_t k;
        while (true) {
            k = 0;
            while (k < n && cells_[(pos + k) & mask_].seq.load(std::memory_order_acquire) == pos + k) {
                k++;
            }
            if (k == 0) {
                // The cell of `pos` is not free for `pos`. If `tail_` is
                // still `pos`, nobody claimed it: the previous lap's value is
                // still there (or being read), and the ring is full.
                uint64_t now = tail_.load(std::memory_order_relaxed);
                if (now == pos) {
                    return 0;
                }
                pos = now;
                continue;
            }
            if (tail_.compare_exchange_weak(pos, pos + k, std::memory_order_relaxed, std::memory_order_relaxed)) {
                break;
            }
        }
        for (uint64_t i = 0; i < k; i++) {
            Cell& c = cells_[(pos + i) & mask_];
            c.value = values[i];
            c.seq.store(pos + i + 1, std::memory_order_release);
        }
        return k;
    }

    // Claims up to `n` filled cells with one CAS and copies their values to
    // out[0 .. k), in order, releasing the cells. Returns k: 0 if no cell at
    // the head is filled. Never waits.
    size_t try_pop(T* out, size_t n) noexcept
    {
        uint64_t pos = head_.load(std::memory_order_relaxed);
        uint64_t k;
        while (true) {
            k = 0;
            while (k < n && cells_[(pos + k) & mask_].seq.load(std::memory_order_acquire) == pos + k + 1) {
                k++;
            }
            if (k == 0) {
                uint64_t now = head_.load(std::memory_order_relaxed);
                if (now == pos) {
                    return 0;
                }
                pos = now;
                continue;
            }
            if (head_.compare_exchange_weak(pos, pos + k, std::memory_order_relaxed, std::memory_order_relaxed)) {
                break;
            }
        }
        for (uint64_t i = 0; i < k; i++) {
            Cell& c = cells_[(pos + i) & mask_];
            out[i] = c.value;
            c.seq.store(pos + i + capacity_, std::memory_order_release);
        }
        return k;
    }

    // True if the cell at the head is not filled. A hint while others push.
    bool empty() const noexcept
    {
        uint64_t pos = head_.load(std::memory_order_relaxed);
        return cells_[pos & mask_].seq.load(std::memory_order_acquire) != pos + 1;
    }

    // Positions claimed by producers and by consumers so far.
    uint64_t pushed() const noexcept {
        return tail_.load(std::memory_order_acquire);
    }

    uint64_t popped() const noexcept {
        return head_.load(std::memory_order_acquire);
    }

    // Claimed by producers and not yet by consumers; approximate while others
    // use the ring.
    uint64_t size() const noexcept
    {
        uint64_t h = head_.load(std::memory_order_acquire);
        uint64_t t = tail_.load(std::memory_order_acquire);
        return t > h ? t - h : 0;
    }

    // The sequence number of cell `c`, for state dumps.
    uint64_t cell_seq(uint64_t c) const noexcept {
        return cells_[c & mask_].seq.load(std::memory_order_acquire);
    }

    // With no other thread using the ring: calls fn(value) on every filled
    // cell from the head on and releases it.
    template <typename Fn>
    size_t drain_unsynchronized(Fn&& fn)
    {
        T v;
        size_t n = 0;
        while (try_pop(&v, 1)) {
            fn(v);
            n++;
        }
        return n;
    }
};

}
