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

// What an OLTP store shares with its read contexts on other threads
// (docs/msqld-parallelism-design.md, P3.1). The store and each context run
// on one thread each, their caches their own; only this crosses threads:
// - the published head: the last consistency point, durable; of a store
//   of branches (COUNTERS, docs/sql-branches-design.md 5.0) the head of
//   each branch at it too;
// - each context's announcement: the sequences it may read (its snapshots
//   in use and the head it is about to open); a QUEUE writer frees a block
//   for reuse only past the least of them, a COUNTERS writer evicts no
//   snapshot announced or published;
// - the freed log: the positions the writer gave back for reuse, by the
//   head's sequence when it did; a context drops them from its cache before
//   it opens a later head;
// - the domains' caches (P3.3): a second level shared by the contexts of a
//   domain (a NUMA node). The writer drops the positions it gives back from
//   them at once (before it can write them again), so they never hold a
//   block of a position reused.

#pragma once

#include <memoria/store/device/domain_cache.hpp>

#include <algorithm>
#include <atomic>
#include <map>
#include <optional>
#include <cstdint>
#include <deque>
#include <limits>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace memoria {

class OLTPReaderHub {
public:
    static constexpr uint64_t NONE = std::numeric_limits<uint64_t>::max();

    struct Head {
        uint64_t sequence{};
        uint64_t superblock_pos{};   // bytes
        uint64_t file_size{};        // bytes, at least what the head reaches
    };

    // A context's: the oldest sequence it may read (NONE: none), and the
    // head it follows (the freed log is kept back to the least of these).
    struct Slot {
        std::atomic<uint64_t> oldest{NONE};
        std::vector<uint64_t> held;   // exact (COUNTERS); under the hub's mutex
        std::atomic<uint64_t> followed{0};
        // Its cache's resident bytes at its last apply_cache_bounds() (B-R3).
        std::atomic<uint64_t> resident{0};
    };

    using Run = std::pair<uint64_t, uint64_t>;   // bytes: position, length

    OLTPReaderHub(std::string path, Head head):
        path_(std::move(path)), head_(head), sequence_(head.sequence)
    {}

    const std::string& path() const noexcept { return path_; }

    // The writer's thread.

    // A consistency point committed: what the contexts open next. `branches`:
    // each branch's head at it (a store of branches; none: QUEUE's one).
    void publish(const Head& head, std::vector<std::pair<std::string, Head>> branches = {})
    {
        std::lock_guard lk(mutex_);
        head_ = head;
        branches_ = std::move(branches);
        sequence_.store(head.sequence, std::memory_order_seq_cst);
    }

    // The writer's (COUNTERS): the sequences of the snapshots the contexts
    // announced or may open (the published heads), sorted.
    std::vector<uint64_t> protected_sequences() const
    {
        std::vector<uint64_t> r;
        std::lock_guard lk(mutex_);
        for (const Slot* s: slots_) {
            r.insert(r.end(), s->held.begin(), s->held.end());
        }
        r.push_back(head_.sequence);
        for (const auto& [name, h]: branches_) r.push_back(h.sequence);
        std::ranges::sort(r);
        r.erase(std::unique(r.begin(), r.end()), r.end());
        return r;
    }

    bool has_readers() const noexcept {
        return readers_.load(std::memory_order_seq_cst) > 0;
    }

    // The least of the contexts' announcements; NONE without one.
    uint64_t oldest_announced() const
    {
        std::lock_guard lk(mutex_);
        uint64_t oldest = NONE;
        for (const Slot* s: slots_) {
            oldest = std::min(oldest, s->oldest.load(std::memory_order_seq_cst));
        }
        return oldest;
    }

    // Positions given back for reuse while the head was `head_sequence`:
    // a block there is written again by a later snapshot only.
    void log_freed(uint64_t head_sequence, std::span<const Run> runs)
    {
        if (runs.empty()) {
            return;
        }
        std::lock_guard lk(mutex_);
        for (auto it = domains_.begin(); it != domains_.end();) {
            if (auto d = it->second.lock()) {
                for (const Run& r: runs) {
                    d->drop(r.first, r.first + r.second);
                }
                ++it;
            }
            else {
                it = domains_.erase(it);
            }
        }
        if (slots_.empty()) {
            return;
        }
        uint64_t keep_from = NONE;
        for (const Slot* s: slots_) {
            keep_from = std::min(keep_from, s->followed.load(std::memory_order_seq_cst));
        }
        while (!freed_.empty() && freed_.front().first < keep_from) {
            freed_.pop_front();
        }
        if (!freed_.empty() && freed_.back().first == head_sequence) {
            freed_.back().second.insert(freed_.back().second.end(), runs.begin(), runs.end());
        }
        else {
            freed_.emplace_back(head_sequence, std::vector<Run>(runs.begin(), runs.end()));
        }
    }

    // A context's thread.

    uint64_t published_sequence() const noexcept {
        return sequence_.load(std::memory_order_seq_cst);
    }

    Head head() const
    {
        std::lock_guard lk(mutex_);
        return head_;
    }

    // A branch's published head and the published sequence it goes with;
    // none: the branch has none (not there, or made after the last point).
    std::optional<std::pair<Head, uint64_t>> head(std::string_view branch) const
    {
        std::lock_guard lk(mutex_);
        const uint64_t g = sequence_.load(std::memory_order_seq_cst);
        if (branches_.empty() && branch == "main") return std::pair{head_, g};
        for (const auto& [name, h]: branches_) {
            if (name == branch) return std::pair{h, g};
        }
        return std::nullopt;
    }

    // A context's announcement: what it may read (its least too, QUEUE's).
    void announce(Slot& slot, std::vector<uint64_t> held)
    {
        uint64_t oldest = NONE;
        for (uint64_t s: held) oldest = std::min(oldest, s);
        std::lock_guard lk(mutex_);
        slot.held = std::move(held);
        slot.oldest.store(oldest, std::memory_order_seq_cst);
    }

    // A context's slot, announcing `oldest` from the start; removed with
    // the last reference.
    std::shared_ptr<Slot> add_slot(uint64_t oldest)
    {
        auto* slot = new Slot();
        slot->oldest.store(oldest, std::memory_order_seq_cst);
        {
            std::lock_guard lk(mutex_);
            slots_.push_back(slot);
            readers_.fetch_add(1, std::memory_order_seq_cst);
        }
        return std::shared_ptr<Slot>(slot, [hub = this](Slot* s) {
            {
                std::lock_guard lk(hub->mutex_);
                std::erase(hub->slots_, s);
                hub->readers_.fetch_sub(1, std::memory_order_seq_cst);
            }
            delete s;
        });
    }

    // X2 (docs/sql-fts-extensions-design.md 8): a point a snapshot reads now
    // (its context announced it) kept from reuse and eviction while the pin
    // lives, for a context of another thread to open (IOLTPReadContext::open_at).
    // It follows no head: the freed log is not kept for it.
    std::shared_ptr<Slot> pin(uint64_t sequence)
    {
        auto slot = add_slot(sequence);
        slot->followed.store(NONE, std::memory_order_seq_cst);
        announce(*slot, {sequence});
        return slot;
    }

    // The runs freed while the head was in [from, to).
    template <typename Fn>
    void for_each_freed(uint64_t from, uint64_t to, Fn&& fn) const
    {
        std::lock_guard lk(mutex_);
        for (const auto& [seq, runs]: freed_) {
            if (seq >= from && seq < to) {
                for (const Run& r: runs) {
                    fn(r);
                }
            }
        }
    }

    size_t freed_entries() const
    {
        std::lock_guard lk(mutex_);
        return freed_.size();
    }

    // The cache of a domain (`key`), made at the first ask with `bound`
    // bytes; its contexts own it (a domain no context uses any more is gone:
    // a change of the domains, P3.4). The writer gives back positions
    // through log_freed() while a context exists (has_readers()).
    std::shared_ptr<store::DomainCache> domain(int key, size_t bound)
    {
        std::lock_guard lk(mutex_);
        auto& w = domains_[key];
        auto d = w.lock();
        if (!d) {
            // A bound set for the store's contexts (set_cache_bounds) first.
            if (const auto set = domain_bound_.load(std::memory_order_relaxed)) bound = set;
            d = std::make_shared<store::DomainCache>(bound);
            w = d;
        }
        return d;
    }

    // The domain's cache's counters, if it exists.
    std::optional<store::DomainCacheStats> domain_stats(int key) const
    {
        std::lock_guard lk(mutex_);
        auto it = domains_.find(key);
        if (it == domains_.end()) return std::nullopt;
        auto d = it->second.lock();
        if (!d) return std::nullopt;
        return d->stats();
    }

    // The bounds of the store's read contexts' caches (docs/msqld-cache-budget-design.md,
    // C2): a context's own first level (applied by the context on its thread,
    // at its next open() or apply_cache_bounds()) and each domain's second
    // (applied here at once). 0: the context's parameters'.
    void set_cache_bounds(uint64_t reader, uint64_t domain)
    {
        std::lock_guard lk(mutex_);
        reader_bound_.store(reader, std::memory_order_relaxed);
        domain_bound_.store(domain, std::memory_order_relaxed);
        if (domain) {
            for (auto& [key, w]: domains_) {
                if (auto d = w.lock()) d->set_bound(domain);
            }
        }
        bounds_generation_.fetch_add(1, std::memory_order_release);
    }
    uint64_t bounds_generation() const noexcept { return bounds_generation_.load(std::memory_order_acquire); }
    uint64_t reader_bound() const noexcept { return reader_bound_.load(std::memory_order_relaxed); }
    uint64_t domain_bound() const noexcept { return domain_bound_.load(std::memory_order_relaxed); }

    // The blocks the contexts read from the device (their caches' misses
    // past the domain's), reported by each context as it goes (C3).
    void add_device_reads(uint64_t n) noexcept { device_reads_.fetch_add(n, std::memory_order_relaxed); }
    uint64_t device_reads() const noexcept { return device_reads_.load(std::memory_order_relaxed); }

    // The bytes the contexts' caches hold (B-R3): each context's own, as it
    // last reported, and the domains' now.
    uint64_t resident_bytes() const
    {
        std::vector<std::shared_ptr<store::DomainCache>> ds;
        uint64_t n = 0;
        {
            std::lock_guard lk(mutex_);
            for (const Slot* s: slots_) n += s->resident.load(std::memory_order_relaxed);
            for (auto& [key, w]: domains_) {
                if (auto d = w.lock()) ds.push_back(std::move(d));
            }
        }
        for (auto& d: ds) n += d->resident_bytes();
        return n;
    }

private:
    const std::string path_;
    std::atomic<uint64_t> reader_bound_{0};
    std::atomic<uint64_t> domain_bound_{0};
    std::atomic<uint64_t> bounds_generation_{0};
    std::atomic<uint64_t> device_reads_{0};
    mutable std::mutex mutex_;
    Head head_;
    std::vector<std::pair<std::string, Head>> branches_;
    std::atomic<uint64_t> sequence_;
    std::atomic<int64_t> readers_{0};
    std::vector<Slot*> slots_;
    std::deque<std::pair<uint64_t, std::vector<Run>>> freed_;
    std::map<int, std::weak_ptr<store::DomainCache>> domains_;
};

}
