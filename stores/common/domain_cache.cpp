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

#include <memoria/store/device/domain_cache.hpp>

#include <cstring>

namespace memoria::store {

namespace {
thread_local int thread_domain = -1;
}

void set_current_domain(int id) noexcept
{
    thread_domain = id;
}

int current_domain() noexcept
{
    return thread_domain;
}

DomainCache::DomainCache(size_t bound, size_t alignment, size_t max_block_size, size_t shards):
    bound_(bound),
    shard_bound_(bound / (shards ? shards : 1)),
    alignment_(alignment),
    max_block_size_(max_block_size),
    shards_(shards ? shards : 1)
{}

DomainCache::~DomainCache() noexcept
{
    for (auto& s: shards_) {
        for (auto* e: s.ring) delete e;
    }
}

DomainCache::Shard& DomainCache::shard_of(uint64_t pos) noexcept
{
    // The position's unit (the alignment), mixed: neighbours spread.
    uint64_t x = pos / alignment_;
    x ^= x >> 33;
    x *= 0xff51afd7ed558ccdull;
    x ^= x >> 33;
    return shards_[x % shards_.size()];
}

void DomainCache::remove(Shard& s, Entry* e) noexcept
{
    s.map.erase(e->pos);
    const size_t i = e->ring_index;
    Entry* last = s.ring.back();
    s.ring[i] = last;
    last->ring_index = i;
    s.ring.pop_back();
    if (s.hand >= s.ring.size()) s.hand = 0;
    s.bytes -= e->size;
    delete e;
}

bool DomainCache::evict_one(Shard& s) noexcept
{
    if (s.ring.empty()) return false;
    // CLOCK: a referenced block gets a second chance.
    for (size_t steps = 0; steps < 2 * s.ring.size() + 1; steps++) {
        if (s.hand >= s.ring.size()) s.hand = 0;
        Entry* e = s.ring[s.hand];
        if (e->referenced) {
            e->referenced = false;
            s.hand++;
            continue;
        }
        remove(s, e);
        s.evictions++;
        return true;
    }
    return false;
}

bool DomainCache::get(uint64_t pos, std::span<uint8_t> out) noexcept
{
    Shard& s = shard_of(pos);
    std::lock_guard lk(s.mutex);
    auto it = s.map.find(pos);
    if (it == s.map.end() || it->second->size != out.size()) {
        s.misses++;
        return false;
    }
    Entry* e = it->second;
    std::memcpy(out.data(), e->bytes.get(), e->size);
    e->referenced = true;
    s.hits++;
    return true;
}

void DomainCache::put(uint64_t pos, std::span<const uint8_t> bytes)
{
    const size_t size = bytes.size();
    Shard& s = shard_of(pos);
    const size_t shard_bound = shard_bound_.load(std::memory_order_relaxed);
    if (size > shard_bound) return;   // D2: not kept
    // The copy made outside the lock.
    auto* e = new Entry{pos, size, std::unique_ptr<uint8_t[]>(new uint8_t[size]), 0, false};
    std::memcpy(e->bytes.get(), bytes.data(), size);
    std::lock_guard lk(s.mutex);
    if (auto it = s.map.find(pos); it != s.map.end()) remove(s, it->second);
    while (s.bytes + size > shard_bound && evict_one(s)) {}
    e->ring_index = s.ring.size();
    s.ring.push_back(e);
    s.map.emplace(pos, e);
    s.bytes += size;
    s.puts++;
}

void DomainCache::set_bound(size_t bound) noexcept
{
    const size_t share = bound / (shards_.empty() ? 1 : shards_.size());
    bound_.store(bound, std::memory_order_relaxed);
    shard_bound_.store(share, std::memory_order_relaxed);
    for (auto& s: shards_) {
        std::lock_guard lk(s.mutex);
        while (s.bytes > share && evict_one(s)) {}
    }
}

void DomainCache::drop(uint64_t from, uint64_t to) noexcept
{
    if (from >= to) return;
    // A block of size z overlapping [from, to) starts at a multiple of z in
    // [from rounded down to z, to).
    for (size_t z = alignment_; z <= max_block_size_; z <<= 1) {
        for (uint64_t p = from / z * z; p < to; p += z) {
            Shard& s = shard_of(p);
            std::lock_guard lk(s.mutex);
            auto it = s.map.find(p);
            if (it != s.map.end() && it->second->size == z) {
                remove(s, it->second);
                s.dropped++;
            }
        }
    }
}

size_t DomainCache::resident_bytes() const noexcept
{
    size_t n = 0;
    for (auto& s: shards_) {
        std::lock_guard lk(s.mutex);
        n += s.bytes;
    }
    return n;
}

DomainCacheStats DomainCache::stats() const noexcept
{
    DomainCacheStats r;
    r.bound = bound_.load(std::memory_order_relaxed);
    for (auto& s: shards_) {
        std::lock_guard lk(s.mutex);
        r.resident_bytes += s.bytes;
        r.blocks += s.ring.size();
        r.hits += s.hits;
        r.misses += s.misses;
        r.puts += s.puts;
        r.dropped += s.dropped;
        r.evictions += s.evictions;
    }
    return r;
}

}
