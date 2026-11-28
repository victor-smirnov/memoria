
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

#include <memoria/api/allocation_map/allocation_map_api.hpp>
#include <memoria/core/tools/arena_buffer.hpp>

#include <algorithm>
#include <list>

namespace memoria {


template <size_t Size>
class AllocationPoolData {

    using DataT = uint64_t;

    uint64_t size_;
    DataT slots_[Size];

public:
    constexpr AllocationPoolData() {
        reset();
    }

    constexpr void reset()
    {
        for (auto& slot: slots_) {
            slot = {};
        }
        size_ = 0;
    }

    void push_back(DataT data)
    {
        if (MMA_UNLIKELY(size_ >= Size)) {
            MEMORIA_MAKE_GENERIC_ERROR("Allocation pool data overflow: capacity is {}", Size).do_throw();
        }
        slots_[size_++] = data;
    }

    constexpr Span<uint64_t> span() {
        return Span<DataT> {slots_, size_};
    }

    constexpr Span<const uint64_t> span() const {
        return Span<const DataT> {slots_, size_};
    }


    static constexpr size_t capacity() {
        return Size;
    }

    constexpr size_t size() const  {
        return size_;
    }
};




template <typename Profile, size_t Levels>
class AllocationPool {
    using AlcMetadata = AllocationMetadata<Profile>;

    using SizeT = typename AlcMetadata::SizeT;

    class LevelQueue {
        SizeT total_;
        std::list<AlcMetadata> buffer_;

    public:
        void init() {
            clear();
        }

        void clear()  {
            total_ = 0;
            buffer_.clear();
        }

        bool is_empty() const  {
            return buffer_.empty();
        }

        size_t size() const  {
            return buffer_.size();
        }

        SizeT total() const  {
            return total_;
        }

        void add_total(SizeT amt)  {
            total_ += amt;
        }

        void push_at(AlcMetadata* tgt, const AlcMetadata& meta)
        {
            tgt->enlarge1(meta.size_at_level());
            total_ += meta.size_at_level();
        }

        void push(const AlcMetadata& meta)
        {
            buffer_.push_back(meta);
            total_ += meta.size_at_level();
        }

        AlcMetadata* find_exising(const AlcMetadata& meta)
        {
            for (AlcMetadata& mm: buffer_) {
                if (mm.joinable_with(meta)) {
                    return &mm;
                }
            }
            return nullptr;
        }

        AlcMetadata allocate_one()
        {
            AlcMetadata& tail = buffer_.front();
            AlcMetadata meta = tail.take(1);
            --total_;
            if (tail.size_at_level() == 0) {
                buffer_.pop_front();
            }
            return meta;
        }

        auto begin()  {
            return buffer_.begin();
        }

        auto end()  {
            return buffer_.end();
        }

        auto begin() const  {
            return buffer_.cbegin();
        }

        auto end() const  {
            return buffer_.cend();
        }

        auto cbegin() const  {
            return buffer_.cbegin();
        }

        auto cend() const  {
            return buffer_.cend();
        }

        // Removes the extent that starts at the position of 'meta'.
        void remove(const AlcMetadata& meta)
        {
            for (auto ii = buffer_.begin(); ii != buffer_.end(); ++ii)
            {
                if (ii->position() == meta.position()) {
                    total_ -= ii->size_at_level();
                    buffer_.erase(ii);
                    return;
                }
            }
        }
    };

    LevelQueue levels_[Levels];

    uint64_t level0_total_{};

    // L0 blocks that allocate_one() leaves in the pool. Only
    // allocate_reserved() may take them. The owner of the pool sets it, see
    // SWMRStoreWritableSnapshotBase for how it is derived.
    uint64_t reserve_{};

    size_t capacity_{};

public:
    AllocationPool(size_t capacity):
        capacity_(capacity)
    {
        for (int32_t c = 0; c < Levels; c++) {
            levels_[c].init();
        }
    }

    // Entries in the pool. Counted from the queues: borrowing and taking
    // the last unit of an entry change it outside add().
    size_t entries() const
    {
        size_t cnt = 0;
        for (size_t c = 0; c < Levels; c++) {
            cnt += levels_[c].size();
        }
        return cnt;
    }

    // Slots kept for borrow_from_above(), which may start a queue for each
    // level that is empty now (but `level`).
    size_t reserved(size_t level) const
    {
        size_t cnt = 0;
        for (size_t c = 0; c < Levels; c++) {
            if (MMA_LIKELY(c != level)) {
                cnt += levels_[c].is_empty();
            }
        }
        return cnt;
    }


    size_t available_slots(size_t level) const {
        size_t used = entries() + reserved(level);
        return used < capacity_ ? capacity_ - used : 0;
    }

    uint64_t level0_total() const  {
        return level0_total_;
    }

    // Blocks of the level the pool can give, counting the larger extents
    // as split into blocks of this level.
    uint64_t blocks_at(SizeT level) const
    {
        uint64_t cnt = 0;
        for (SizeT ll = level; ll < Levels; ll++) {
            cnt += static_cast<uint64_t>(levels_[ll].total()) << (ll - level);
        }
        return cnt;
    }

    uint64_t reserve() const {
        return reserve_;
    }

    void set_reserve(uint64_t l0_blocks) {
        reserve_ = l0_blocks;
    }

    size_t capacity() const {
        return capacity_;
    }

    // The data was written by store() from a pool of the same capacity, so
    // every extent fits. One that does not means the data is corrupted, and
    // dropping it would leak its blocks.
    template <size_t Size>
    void load(const AllocationPoolData<Size>& data)
    {
        for (auto raw: data.span())
        {
            AlcMetadata meta = AlcMetadata::from_raw(raw);
            if (MMA_UNLIKELY(meta.level() >= Levels || !add(meta))) {
                MEMORIA_MAKE_GENERIC_ERROR(
                    "Can't load allocation pool entry {}: invalid level or the pool is full", meta
                ).do_throw();
            }
        }
    }

    template <size_t Size>
    void store(AllocationPoolData<Size>& data) const
    {
        data.reset();
        for (const LevelQueue& level: levels_) {
            for (const AlcMetadata& meta: level) {
                data.push_back(meta.raw_data());
            }
        }
    }

    bool add(const AlcMetadata& meta)
    {
        AlcMetadata* tgt = levels_[meta.level()].find_exising(meta);
        if (tgt && tgt->fits(meta.size_at_level()))
        {
            levels_[meta.level()].push_at(tgt, meta);
            level0_total_ += meta.size1();
            return true;
        }
        else if (available_slots(meta.level()) > 0) {
            levels_[meta.level()].push(meta);
            level0_total_ += meta.size1();
            return true;
        }
        else {
            return false;
        }
    }

    bool add(int64_t position, int64_t size, int32_t level)
    {
        return add(AlcMetadata::from_l0(position, size, level));
    }

    void clear()
    {
        for (int32_t ll = 0; ll < Levels; ll++) {
            levels_[ll].clear();
        }

        level0_total_ = 0;
    }

    void reset()  {
        clear();
    }

    void dump(std::ostream& out = std::cout) const
    {
        for_each([&](auto alc){
           out << alc << std::endl;
        });

        out << std::endl;
    }



    // True if a block of the level can be taken: an extent exists at this
    // level or above (a larger one is split), and, unless 'from_reserve' is
    // set, taking the block leaves the reserve in the pool.
    bool can_allocate(SizeT level, bool from_reserve = false) const
    {
        SizeT l0_size = SizeT{1} << level;
        if (!from_reserve && level0_total_ < reserve_ + l0_size) {
            return false;
        }

        for (SizeT ll = level; ll < Levels; ll++) {
            if (!levels_[ll].is_empty()) {
                return true;
            }
        }

        return false;
    }

    // Takes a block of the level, leaving the reserve in the pool.
    Optional<AlcMetadata> allocate_one(SizeT level)
    {
        if (can_allocate(level)) {
            return do_allocate_one(level);
        }

        return {};
    }

    // Takes a block of the level, using the reserve if necessary.
    Optional<AlcMetadata> allocate_reserved(SizeT level)
    {
        if (can_allocate(level, true)) {
            return do_allocate_one(level);
        }

        return {};
    }


    void for_each(const std::function<void (const AlcMetadata& meta)>& fn) const
    {
        for (size_t ll = 0; ll < Levels; ll++) {
            for (const AlcMetadata& meta: levels_[ll]) {
                fn(meta);
            }
        }
    }

    bool has_room(size_t level) const {
        return available_slots(level) > 0;
    }

    // Removes up to 'max_extents' extents from the pool, smallest first, to
    // free their slots. Freed blocks come back to the pool as small extents,
    // and they can fill all slots while holding few blocks. Stops before the
    // pool would hold less than 'keep_l0' blocks. Returns the removed
    // extents. They must be returned to the allocation map, and that update
    // is paid from the blocks kept.
    ArenaBuffer<AlcMetadata> drain(size_t max_extents, SizeT keep_l0)
    {
        ArenaBuffer<AlcMetadata> all;
        for_each([&](const AlcMetadata& meta) {
            all.push_back(meta);
        });

        std::stable_sort(all.begin(), all.end(), [](const AlcMetadata& one, const AlcMetadata& two) {
            return one.size1() < two.size1();
        });

        ArenaBuffer<AlcMetadata> drained;
        for (const AlcMetadata& meta: all)
        {
            if (drained.size() == max_extents || level0_total_ < keep_l0 + meta.size1()) {
                break;
            }

            levels_[meta.level()].remove(meta);
            level0_total_ -= meta.size1();
            drained.push_back(meta);
        }

        return drained;
    }

private:

    Optional<AlcMetadata> do_allocate_one(SizeT level)
    {
        if (MMA_UNLIKELY(levels_[level].is_empty())) {
            borrow_from_above(level);
        }

        if (!levels_[level].is_empty())
        {
            AlcMetadata alc = levels_[level].allocate_one();
            level0_total_ -= alc.size1();
            return alc;
        }

        return {};
    }

    void borrow_from_above(SizeT level)
    {
        if (level < Levels - 1) {
            if (MMA_UNLIKELY(levels_[level + 1].is_empty())) {
                borrow_from_above(level + 1);
            }

            if (!levels_[level + 1].is_empty())
            {
                AlcMetadata alc = levels_[level + 1].allocate_one();
                levels_[level].push(alc.as_level(level));
            }
        }
    }
};





}
