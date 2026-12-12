
// Copyright 2020-2025 Victor Smirnov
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

#include <memoria/profiles/common/common.hpp>
#include <memoria/core/tools/generic_error.hpp>
#include <memoria/core/tools/optional.hpp>
#include <memoria/core/tools/block_hash.hpp>

#include <cstring>
#include <span>

#include <functional>

#include <memoria/core/flat_map/flat_hash_map.hpp>

namespace memoria {

template <typename Profile>
using BlockRefCounterFn = std::function<bool(const ProfileBlockID<Profile>&)>;


template <typename Profile>
struct CounterStorage {
    using BlockID = ProfileBlockID<Profile>;

    BlockID block_id;
    int64_t counter;
};


template <typename Profile>
struct SWMRBlockCounters {

    using BlockID = ProfileBlockID<Profile>;

    struct Counter {
        int64_t value;
        void inc()  {
            ++value;
        }

        bool dec()  {
            return --value == 0;
        }
    };

private:
//    ska::flat_hash_set<BlockID> ctr_roots_;
    ska::flat_hash_map<BlockID, Counter> map_;

//    std::unordered_map<BlockID, Counter> map_;

public:
    SWMRBlockCounters() {}

    int ccnt_{};
    int dcnt_{};

    void apply(const BlockID& block_id, int64_t value)
    {
        if (value != 0)
        {
            auto ii = map_.find(block_id);
            // The deltas are this process's own: a counter below zero is a
            // broken invariant (a block freed more often than referenced),
            // not an error to report (docs/error-model.md).
            if (ii != map_.end()) {
                ii->second.value += value;
                if (ii->second.value == 0)
                {
                    map_.erase(ii);
                }
                else if (MMA_UNLIKELY(ii->second.value < 0)) {
                    panic("SWMRStore: the counter of block {} goes below zero: {} after {}",
                          block_id, ii->second.value, value);
                }
            }
            else if (value > 0) {
                map_[block_id] = Counter{value};
            }
            else {
                panic("SWMRStore: block {} has no counter, and a delta of {} is applied to it", block_id, value);
            }
        }
    }

    void clear()  {
        map_.clear();
    }

    auto begin() const  {
        return map_.begin();
    }

    auto end() const  {
        return map_.end();
    }

    size_t size() const  {
        return map_.size();
    }

    // Loaded data: a counter that is not positive fails the open.
    void set(const BlockID& block_id, int64_t counter)  {
        if (MMA_UNLIKELY(counter <= 0)) {
            throw_error(make_error(ErrorCode::CORRUPT_DATA,
                "SWMRStore: the stored counter of block {} is {}", block_id, counter));
        }
        map_[block_id] = Counter{counter};
    }

    int cnt_{};

    bool inc(const BlockID& block_id)
    {
        auto ii = map_.find(block_id);
        if (ii != map_.end()) {
            ii->second.inc();
            return false;
        }
        else {
            map_.insert(std::make_pair(block_id, Counter{1}));
            return true;
        }
    }

    bool dec(const BlockID& block_id)
    {
        auto ii = map_.find(block_id);
        if (ii != map_.end()) {
            bool res = ii->second.dec();
            if (res) {
                map_.erase(ii);
            }
            return res;
        }
        else {
            MEMORIA_MAKE_GENERIC_ERROR("SWMRStore block counter is not found for block {}", block_id).do_throw();
        }
    }

    void for_each(std::function<void (const BlockID&, int64_t)> fn) const
    {
        for (auto ii = map_.begin(); ii != map_.end(); ++ii) {
            fn(ii->first, ii->second.value);
        }
    }

    Optional<int64_t> get(const BlockID& block_id) const  {
        auto ii = map_.find(block_id);
        if (ii != map_.end()) {
            return ii->second.value;
        }
        return Optional<int64_t>{};
    }

    void diff(const SWMRBlockCounters& other) const
    {
        for (const auto& entry: map_)
        {
            auto val = other.get(entry.first);
            if (!val) {
                println("Counter for block {} is missing in the computed map", entry.first);
            }
            else if (*val != entry.second.value) {
                println("Counter value mismatch for block {}. Expected {}, actual {}", entry.first, entry.second.value, *val);
            }
        }

        for (const auto& entry: other.map_)
        {
            auto val = get(entry.first);
            if (!val) {
                println("Counter for block {} is missing in the loaded map", entry.first);
            }
            else if (*val != entry.second.value) {
                println("Counter value mismatch for block {}. Expected {}, actual {}", entry.first, *val, entry.second.value);
            }
        }
    }
};


// What the block cache seals before it writes a block of an SWMR store
// (docs/merkle-design.md S2).
enum SWMRSealKind: uint8_t {
    SEAL_NONE = 0,
    SEAL_NODE = 1,          // a tree's node: its header's seal
    SEAL_SUPERBLOCK = 2,    // a snapshot's superblock copy: its check word
    SEAL_CHAIN = 3,         // a counters or eviction queue block: its last 16 bytes
};

// A chain block (counters, the eviction queue) is sealed in its last 16
// bytes: XXH3-128 of the bytes before them (docs/merkle-design.md S1-S3).
inline constexpr size_t CHAIN_SEAL_SIZE = sizeof(Hash128);

inline void seal_chain_block(std::span<uint8_t> bytes) noexcept
{
    const Hash128 h = block_hash(std::span<const uint8_t>(bytes.data(), bytes.size() - CHAIN_SEAL_SIZE));
    std::memcpy(bytes.data() + bytes.size() - CHAIN_SEAL_SIZE, &h, sizeof(h));
}

inline bool chain_block_sealed(std::span<const uint8_t> bytes) noexcept
{
    Hash128 stored;
    std::memcpy(&stored, bytes.data() + bytes.size() - CHAIN_SEAL_SIZE, sizeof(stored));
    return stored == block_hash(std::span<const uint8_t>(bytes.data(), bytes.size() - CHAIN_SEAL_SIZE));
}

// A chain block names the consistency point whose header lists it (format 9):
// a block the area kept from an older one, its write lost, is sealed but not
// this one's (review M-R12), and a read refuses it.
template <typename Profile>
class SWMRCounterBlock {
    using CounterStorageT = CounterStorage<Profile>;
    uint64_t next_block_pos_;
    uint64_t size_;
    uint64_t capacity_;
    uint64_t cp_;
    CounterStorageT counters_[1];
public:
    void init(int32_t block_size, uint64_t cp)
    {
        capacity_ = capacity_for(block_size);
        size_ = 0;
        next_block_pos_ = 0;
        cp_ = cp;
    }

    uint64_t cp() const {return cp_;}

    uint64_t size() const  {
        return size_;
    }

    uint64_t next_block_pos() const  {
        return next_block_pos_;
    }

    void set_next_block_pos(uint64_t val)  {
        next_block_pos_ = val;
    }

    Span<CounterStorageT> counters()  {
        return Span<CounterStorageT>{counters_, size_};
    }

    Span<const CounterStorageT> counters() const  {
        return Span<const CounterStorageT>{counters_, size_};
    }

    bool add_counter(const CounterStorageT& cnt)
    {
        if (size_ < capacity_) {
            counters_[size_++] = cnt;
            return true;
        }
        return false;
    }

    uint64_t capacity() const  {
        return capacity_;
    }

    uint64_t available() const  {
        return capacity_ - size_;
    }

    static uint64_t capacity_for(int32_t block_size)
    {
        return (block_size - CHAIN_SEAL_SIZE - offsetof(SWMRCounterBlock, counters_)) / sizeof(CounterStorageT);
    }
};



// A QUEUE store's consistency point leaves the eviction queue's unreleased
// entries in the counters area of its header slot (docs/oltp-store-design.md,
// P3): blocks of a counter block's size and header, each entry the raw
// allocation metadata of one block.
class SWMREvictionBlock {
    uint64_t next_block_pos_;
    uint64_t size_;
    uint64_t capacity_;
    uint64_t cp_;                   // as SWMRCounterBlock's
    uint64_t entries_[1];
public:
    void init(int32_t block_size, uint64_t cp) noexcept
    {
        capacity_ = capacity_for(block_size);
        size_ = 0;
        next_block_pos_ = 0;
        cp_ = cp;
    }

    uint64_t cp() const noexcept {return cp_;}

    uint64_t size() const noexcept {return size_;}
    uint64_t capacity() const noexcept {return capacity_;}
    uint64_t available() const noexcept {return capacity_ - size_;}

    uint64_t next_block_pos() const noexcept {return next_block_pos_;}
    void set_next_block_pos(uint64_t val) noexcept {next_block_pos_ = val;}

    Span<const uint64_t> entries() const noexcept {
        return Span<const uint64_t>{entries_, size_};
    }

    void add(uint64_t raw_alc) noexcept {
        entries_[size_++] = raw_alc;
    }

    static uint64_t capacity_for(int32_t block_size) noexcept {
        return (block_size - CHAIN_SEAL_SIZE - offsetof(SWMREvictionBlock, entries_)) / sizeof(uint64_t);
    }
};

}
