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

#include <memoria/core/flat_map/flat_hash_map.hpp>
#include <memoria/core/tools/uid_64.hpp>
#include <memoria/core/tools/cow.hpp>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <type_traits>
#include <vector>

namespace memoria {

// A writer's state of a block, by its ID (docs/writer-block-state.md). The
// operations of a map: find(), operator[] (made with V{}), erase(), empty(),
// clear(); no iteration.
//
// A block ID that is a position (CowLite: CowBlockID<UID64>, the position in
// 4 KiB units and the level) is kept in an array by position, in pages made
// at the first write to one. Two blocks alive never share a position, so an
// entry whose ID is not the one asked for is a dead block's: absent, and
// overwritten by operator[]. Other IDs are kept in a hash map.
template <typename BlockID, typename V>
class PerBlock {
    ska::flat_hash_map<BlockID, V> map_;
public:
    V* find(const BlockID& id) noexcept {
        auto ii = map_.find(id);
        return ii != map_.end() ? &ii->second : nullptr;
    }
    const V* find(const BlockID& id) const noexcept {
        auto ii = map_.find(id);
        return ii != map_.end() ? &ii->second : nullptr;
    }
    V& operator[](const BlockID& id) { return map_[id]; }
    void erase(const BlockID& id) noexcept { map_.erase(id); }
    bool empty() const noexcept { return map_.empty(); }
    size_t size() const noexcept { return map_.size(); }
    void clear() noexcept { map_ = {}; }
};

template <typename V>
class PerBlock<CowBlockID<UID64>, V> {
    using BlockID = CowBlockID<UID64>;

    static constexpr size_t PAGE_BITS = 14;
    static constexpr size_t PAGE_SIZE = size_t{1} << PAGE_BITS;
    static constexpr uint64_t PAGE_MASK = PAGE_SIZE - 1;

    struct Entry {
        // The block's ID; zero: none.
        uint64_t id{};
        V value{};
    };

    std::vector<std::unique_ptr<Entry[]>> pages_;
    size_t size_{};

    static uint64_t raw(const BlockID& id) noexcept { return id.value().atoms()[0]; }
    static uint64_t position(const BlockID& id) noexcept { return id.value().value(); }

    Entry* slot(const BlockID& id) const noexcept
    {
        const uint64_t pos = position(id);
        const uint64_t page = pos >> PAGE_BITS;
        if (page >= pages_.size() || !pages_[page]) {
            return nullptr;
        }
        return &pages_[page][pos & PAGE_MASK];
    }

public:
    V* find(const BlockID& id) noexcept
    {
        Entry* e = slot(id);
        return e && e->id == raw(id) && e->id ? &e->value : nullptr;
    }

    const V* find(const BlockID& id) const noexcept
    {
        const Entry* e = slot(id);
        return e && e->id == raw(id) && e->id ? &e->value : nullptr;
    }

    V& operator[](const BlockID& id)
    {
        const uint64_t pos = position(id);
        const uint64_t page = pos >> PAGE_BITS;
        if (page >= pages_.size()) {
            pages_.resize(page + 1);
        }
        if (!pages_[page]) {
            pages_[page] = std::make_unique<Entry[]>(PAGE_SIZE);
        }
        Entry& e = pages_[page][pos & PAGE_MASK];
        if (e.id != raw(id)) {
            if (!e.id) {
                size_++;
            }
            e.id = raw(id);
            e.value = V{};
        }
        return e.value;
    }

    void erase(const BlockID& id) noexcept
    {
        Entry* e = slot(id);
        if (e && e->id && e->id == raw(id)) {
            *e = Entry{};
            size_--;
        }
    }

    // Live and stale entries: a stale one (a dead block's, overwritten
    // later) counts until it is.
    bool empty() const noexcept { return size_ == 0; }
    size_t size() const noexcept { return size_; }

    void clear() noexcept
    {
        pages_.clear();
        pages_.shrink_to_fit();
        size_ = 0;
    }
};

}
