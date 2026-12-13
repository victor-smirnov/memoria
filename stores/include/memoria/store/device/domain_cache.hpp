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

// A domain's block cache (docs/msqld-parallelism-design.md, P3.3): the second
// level under the threads' own caches (BlockCache), shared by the threads of
// one domain (a NUMA node). It holds clean, validated copies of a device's
// blocks, keyed by position:
//
// - get() copies a block's bytes out (a miss: false), put() copies them in;
//   nothing of the cache is referenced outside its locks, so it needs no pins
//   and no epochs.
// - It is sharded by position, each shard its mutex, its map, its CLOCK ring
//   and its share of the byte bound.
// - drop() forgets every block overlapping a run of positions: a block is
//   buddy-placed (its size a power of two times the alignment, its position a
//   multiple of its size), so the blocks a run overlaps are found by size class.
//
// Laws (tests/unit/domain_cache_test.cpp):
//   D1 get() gives the bytes last put for the position and size, unless the
//      position was dropped or evicted since (then a miss);
//   D2 resident_bytes() <= bound() (a block above a shard's share is not kept);
//   D3 after drop(from, to) no block overlapping [from, to) is resident.

#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <span>
#include <unordered_map>
#include <vector>

namespace memoria::store {

struct DomainCacheStats {
    size_t bound{};
    size_t resident_bytes{};
    size_t blocks{};
    uint64_t hits{};
    uint64_t misses{};
    uint64_t puts{};
    uint64_t dropped{};     // blocks forgotten by drop()
    uint64_t evictions{};
};

class DomainCache {
public:
    // `bound`: bytes; `alignment`, `max_block_size`: the blocks' placement
    // (powers of two, a block's size from one to the other).
    explicit DomainCache(size_t bound, size_t alignment = 4096, size_t max_block_size = 1 << 20, size_t shards = 64);
    ~DomainCache() noexcept;

    DomainCache(const DomainCache&) = delete("a domain's cache is shared by reference");
    DomainCache& operator=(const DomainCache&) = delete("a domain's cache is shared by reference");

    // The block at `pos` of out.size() bytes copied to `out`: false when it is
    // not resident (or resident with another size).
    bool get(uint64_t pos, std::span<uint8_t> out) noexcept;
    // The block's bytes kept (a copy), replacing what was at `pos`.
    void put(uint64_t pos, std::span<const uint8_t> bytes);
    // Every block overlapping [from, to) forgotten.
    void drop(uint64_t from, uint64_t to) noexcept;

    size_t bound() const noexcept { return bound_.load(std::memory_order_relaxed); }
    // A new bound (docs/msqld-cache-budget-design.md): each shard evicts down
    // to its share at once (D2 holds after the call), any thread.
    void set_bound(size_t bound) noexcept;
    size_t resident_bytes() const noexcept;
    DomainCacheStats stats() const noexcept;

private:
    struct Entry {
        uint64_t pos;
        size_t size;
        std::unique_ptr<uint8_t[]> bytes;
        size_t ring_index;
        bool referenced;
    };
    struct alignas(64) Shard {
        mutable std::mutex mutex;
        std::unordered_map<uint64_t, Entry*> map;
        std::vector<Entry*> ring;
        size_t hand{};
        size_t bytes{};
        uint64_t hits{}, misses{}, puts{}, dropped{}, evictions{};
    };

    Shard& shard_of(uint64_t pos) noexcept;
    static void remove(Shard& s, Entry* e) noexcept;
    bool evict_one(Shard& s) noexcept;

    std::atomic<size_t> bound_;
    std::atomic<size_t> shard_bound_;
    size_t alignment_;
    size_t max_block_size_;
    std::vector<Shard> shards_;
};

// The calling thread's domain (P3.4): set by what binds the thread to its
// domain's cores (msqld); -1 (the default): none, a read context then takes
// its NUMA node's cache.
void set_current_domain(int id) noexcept;
int current_domain() noexcept;

}
