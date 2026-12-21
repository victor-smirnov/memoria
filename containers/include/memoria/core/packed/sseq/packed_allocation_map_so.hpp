
// Copyright 2019-2025 Victor Smirnov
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

#include <memoria/core/packed/tools/packed_ref.hpp>
#include <memoria/core/types.hpp>
#include <memoria/profiles/common/block_operations.hpp>
#include <memoria/core/packed/tools/packed_allocator_types.hpp>
#include <memoria/api/allocation_map/allocation_map_api.hpp>
#include <memoria/prototypes/bt/rides/coords.hpp>

namespace memoria {

template <typename ExtData, typename PkdStruct>
class PackedAllocationMapSO {
    ExtData* ext_data_;
    PkdRef<PkdStruct> data_;

    using MyType = PackedAllocationMapSO;

public:
    using PkdStructT = PkdStruct;
    static constexpr size_t LEVELS = PkdStruct::Indexes;
    static constexpr size_t Indexes = PkdStruct::Indexes;

    using UpdateState = PkdStructUpdate<MyType>;

    PackedAllocationMapSO() noexcept: ext_data_(), data_() {}
    PackedAllocationMapSO(ExtData* ext_data, PkdRef<PkdStruct> data) noexcept:
        ext_data_(ext_data), data_(data)
    {}

    void setup() noexcept {
        ext_data_ = nullptr;
        data_ = nullptr;
    }

    void setup(ExtData* ext_data, PkdRef<PkdStruct> data) noexcept {
        ext_data_ = ext_data;
        data_ = data;
    }

    void setup(ExtData* ext_data) noexcept {
        ext_data_ = ext_data;
    }

    void setup(PkdRef<PkdStruct> data) noexcept {
        data_ = data;
    }


    operator bool() const noexcept {
        return bool(data_);
    }

    const ExtData* ext_data() const noexcept {return ext_data_;}
    ExtData* ext_data() noexcept {return ext_data_;}

    PkdPtr<const PkdStruct> data() const {return data_.cptr();}
    PkdPtr<PkdStruct> data() {return data_.ptr();}

    void set_bits(size_t level, size_t idx, size_t size)
    {
        return data_->set_bits(level, idx, size);
    }

    void clear_bits(size_t level, size_t idx, size_t size)
    {
        return data_->clear_bits(level, idx, size);
    }


    void clear_bits_opt(size_t level, size_t idx, size_t size) {
        return data_->clear_bits_opt(level, idx, size);
    }

    void rebuild_bitmaps(size_t level) noexcept {
        data_->rebuild_bitmaps(level);
    }

    void reindex(bool recompute_bitmaps) noexcept {
        return data_->reindex(recompute_bitmaps);
    }

    size_t size() const noexcept {
        return data_->size();
    }

    auto count_fw(size_t start, size_t level) const noexcept {
        return data_->count_fw(start, level);
    }

    auto select_fw(size_t start, size_t rank, size_t level) const noexcept {
        return data_->select_fw(start, rank, level);
    }

    // The shuttles' select: `start` is a level-0 position, as the iterator's,
    // and the search starts at its unit of the level. The result is in
    // level-0 positions.
    auto select_fw(size_t start, size_t rank, size_t level, SeqOpType) const noexcept
    {
        using namespace bt::rides;
        UnitSelect r = select0(units_at(StreamPos<0>{start}, Level{static_cast<uint32_t>(level)}), Rank{rank});
        return typename PkdStruct::SelectResult{
            static_cast<size_t>(level0(r.unit).value()),
            static_cast<size_t>(data_->size()),
            static_cast<size_t>(r.passed.value())
        };
    }

    size_t rank(size_t pos, size_t level) const noexcept {
        return data_->rank(pos, level);
    }

    // The typed queries of the rides (bt/rides/coords.hpp). Positions of the
    // leaf are level-0 bits, its counts are units of a level: the two meet
    // only through units_at() and level0().

    // The units of a level the leaf holds.
    bt::rides::UnitCount units(bt::rides::Level level) const noexcept {
        return bt::rides::UnitCount{data_->size() >> level.value(), level};
    }

    // The free units of the level before `end`.
    bt::rides::Rank rank(bt::rides::UnitPos end) const noexcept {
        return bt::rides::Rank{data_->rank(end.value(), end.level.value())};
    }

    // The free units of a level in the leaf.
    bt::rides::Rank total(bt::rides::Level level) const noexcept {
        return bt::rides::Rank{data_->sum(level.value())};
    }

    // The free unit number `rank` (from 0) at or after `start`, and the free
    // units passed before it. Not found: the end of the leaf's units, all
    // free units from `start` on passed.
    struct UnitSelect {
        bt::rides::UnitPos unit;
        bt::rides::Rank passed;
        bool found;
    };

    UnitSelect select0(bt::rides::UnitPos start, bt::rides::Rank rank) const noexcept
    {
        using namespace bt::rides;
        const Level level = start.level;
        const UnitCount units = this->units(level);
        if (start.value() >= units.value()) {
            return UnitSelect{UnitPos{units.value(), level}, Rank{0}, false};
        }
        auto r = data_->select_fw(start.value(), rank.value(), level.value());
        if (r.idx < r.size) {
            return UnitSelect{units_at(StreamPos<0>{r.idx}, level), rank, true};
        }
        return UnitSelect{UnitPos{units.value(), level}, total(level) - this->rank(start), false};
    }

    // The length of the run of free units from `start`.
    bt::rides::UnitCount count_free(bt::rides::UnitPos start) const noexcept {
        return bt::rides::UnitCount{data_->count_fw(start.value(), start.level.value()).count(), start.level};
    }

    void generateDataEvents(IBlockDataEventHandler* handler) const {
        return data_->generateDataEvents(handler);
    }

    Expected<void> check() const {
        return data_->check();
    }

    auto sum(size_t level) const noexcept {
        return data_->sum(level);
    }

    template <typename AllocationPool>
    bool populate_allocation_pool(int64_t base, AllocationPool& pool, size_t level)
    {
        return data_->populate_allocation_pool(base, pool, level);
    }

    MMA_MAKE_UPDATE_STATE_METHOD
};



}
