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

#include <memoria/core/tools/uid_256.hpp>

#include <boost/unordered/unordered_flat_map.hpp>

#include <cstddef>
#include <cstdint>

namespace memoria {

// Where Cow's committed blocks are (docs/cow-block-ids.md, B7): an ID with
// the store's base, by its counter, to its position (in 4K units) and level.
// Only committed IDs enter it; an ID's position never changes, so an entry
// stays true while the ID lives. Cleared when it reaches its bound.
class BlockPlacementCache {
    static constexpr uint64_t AT_MASK = (uint64_t{1} << 56) - 1;

    boost::unordered_flat_map<uint64_t, uint64_t> map_;
    UID256 base_{};
    bool has_base_{false};
    size_t bound_{size_t{1} << 16};

    bool has_base(const UID256& id) const noexcept {
        return has_base_ && id.atom(1) == base_.atom(1) && id.atom(2) == base_.atom(2) && id.atom(3) == base_.atom(3);
    }

public:
    // The store's ID base (its IDs are TYPE1); a new one clears the cache.
    void set_base(UID256 base) noexcept
    {
        base.set_type(UID256::Type::TYPE1);
        if (!has_base_ || !(base == base_)) {
            map_.clear();
            base_ = base;
            has_base_ = true;
        }
    }

    void set_bound(size_t entries) noexcept {
        bound_ = entries < (size_t{1} << 16) ? (size_t{1} << 16) : entries;
    }

    size_t size() const noexcept { return map_.size(); }

    bool find(const UID256& id, uint64_t& at, int64_t& level) const noexcept
    {
        if (!has_base(id)) {
            return false;
        }
        auto ii = map_.find(id.counter());
        if (ii == map_.end()) {
            return false;
        }
        at = ii->second & AT_MASK;
        level = static_cast<int64_t>(ii->second >> 56);
        return true;
    }

    void insert(const UID256& id, uint64_t at, int64_t level)
    {
        if (!has_base(id) || at > AT_MASK || level < 0 || level > 255) {
            return;
        }
        if (map_.size() >= bound_) {
            map_.clear();
        }
        map_.insert_or_assign(id.counter(), at | (static_cast<uint64_t>(level) << 56));
    }

    void erase(const UID256& id) noexcept
    {
        if (has_base(id)) {
            map_.erase(id.counter());
        }
    }

    void clear() noexcept {
        map_.clear();
    }
};

}
