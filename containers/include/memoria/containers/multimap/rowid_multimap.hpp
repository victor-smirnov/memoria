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

// Multimap<RowId, Value> (api/multimap/rowid_multimap_api.hpp): a Multimap
// whose key stream is a SUM stream of weights set by the container
// (docs/sql-tables-design.md, T2, C20).
//
// The entries: the rows, then, in a container that is not empty, a terminal
// entry with no values whose weight is the tail gap plus 1, so that its RID is
// next_rid(). Every change keeps the sums of the live rows' entries:
//   - an append inserts after the terminal entry: the first row's values into
//     the terminal entry's run (it becomes the row, its weight kept), the next
//     rows of weight 1, a new terminal entry of weight 1;
//   - a removal of entries adds their weights to the next entry (a row's or
//     the terminal one);
//   - an update inserts the new entry of the same weight after the old one,
//     then removes the old one.

#include <memoria/containers/multimap/multimap_tools.hpp>
#include <memoria/containers/multimap/multimap_keys_chunk_impl.hpp>
#include <memoria/containers/multimap/multimap_values_chunk_impl.hpp>
#include <memoria/api/multimap/rowid_multimap_api.hpp>
#include <memoria/prototypes/bt/factory/assembly.hpp>
#include <memoria/prototypes/bt/container/bt_api.hpp>
#include <memoria/prototypes/bt/rides/standard.hpp>

#include <limits>
#include <vector>

namespace memoria::multimap::rowid {

// The first entry whose sum up to and including it reaches the target (a
// RID): the sum before it is the ride's guide accumulator.
inline constexpr bt::rides::Ride find_rid = bt::rides::ride({
    .name  = "find_rid",
    .start = bt::rides::from_root,
    .guide = bt::rides::ge(bt::rides::sum(bt::rides::path(0, 1))),
});

// The entry number `target`, with the sum of the weights before it.
inline constexpr bt::rides::Ride seek_sum = bt::rides::ride({
    .name  = "seek_sum",
    .start = bt::rides::from_root,
    .guide = bt::rides::gt(bt::rides::size(bt::rides::stream(0))),
    .also  = {bt::rides::sum(bt::rides::path(0, 1))},
});

// An entry's weight as the leaf update takes it (substream IntList<0, 1>).
struct WeightEntry {
    uint64_t weight;
    const uint64_t& get(bt::StreamTag<0>, bt::StreamTag<0>, int32_t) const {
        return weight;
    }
};

template <typename Ctx>
struct MEMORIA_PART(bt::Access::read) RPart {
    using MyType = bt::ReadCtr<Ctx>;

    using Profile = typename Ctx::profile;
    using CtrSizeT = ProfileCtrSizeT<Profile>;
    using ApiProfileT = ApiProfile<Profile>;
    using Value = bt::ctr_param<Ctx, "value">;
    using ValueView = DTTViewType<Value>;
    using BranchNodeExtData = typename Ctx::nodes::BranchNodeExtData;
    using LeafNodeExtData = typename Ctx::nodes::LeafNodeExtData;
    using ContainerTypeName = typename Ctx::name;

    struct RowChunkTypes: bt::ChunkTypes<Ctx> {
        using KeyType = UBigInt;
        using ValueType = Value;
    };
    using KeysChunkImplT = MultimapKeysChunkImpl<RowChunkTypes>;
    using KeysChunkImplPtrT = IterSharedPtr<KeysChunkImplT>;

    using Rid = uint64_t;

    // An entry found by its RID: its chunk and weight, its number.
    struct Found {
        KeysChunkImplPtrT entry;
        uint64_t weight;
        CtrSizeT pos;
    };

    Expected<void> configure_types(this MyType&, const ContainerTypeName&, BranchNodeExtData&, LeafNodeExtData&) {
        return {};
    }

    // The entry number `pos` (the end at the number of entries).
    Expected<KeysChunkImplPtrT> ctr_seek_key(this const MyType& self, CtrSizeT pos) {
        return self.template ctr_ride_root<bt::rides::standard::seek>(std::type_identity<KeysChunkImplT>{},
                                                                       static_cast<uint64_t>(pos));
    }

    // The entry number `pos` and the sum of the weights before it.
    Expected<std::pair<KeysChunkImplPtrT, uint64_t>> rid_seek_sum(this const MyType& self, CtrSizeT pos)
    {
        bt::rides::Result r;
        LOGOS_TRY(auto ii, self.template ctr_ride_root<seek_sum>(std::type_identity<KeysChunkImplT>{},
                                                                 static_cast<uint64_t>(pos), &r));
        return std::pair{std::move(ii), r.acc.also[0]};
    }

    // The entries: the rows and the terminal entry.
    Expected<CtrSizeT> rid_entries(this const MyType& self) {
        return self.ctr_size();
    }

    static uint64_t weight_of(const KeysChunkImplT& ii) {
        return dt_view<UBigInt>(ii.current_key());
    }

    // The sum of all the weights (0 when empty): one ride past the end.
    Expected<uint64_t> rid_total(this const MyType& self)
    {
        bt::rides::Result r;
        LOGOS_TRY_VOID(self.template ctr_ride_root<find_rid>(std::type_identity<KeysChunkImplT>{},
                                                             std::numeric_limits<uint64_t>::max(), &r));
        return r.acc.guide[0];
    }

    Expected<Rid> ctr_next_rid(this const MyType& self)
    {
        LOGOS_TRY(uint64_t total, self.rid_total());
        return total ? total : 1;
    }

    Expected<CtrSizeT> ctr_rows(this const MyType& self)
    {
        LOGOS_TRY(CtrSizeT entries, self.rid_entries());
        return entries > 0 ? entries - 1 : CtrSizeT{};
    }

    // The live row of `rid`, or nothing.
    Expected<std::optional<Found>> ctr_find_rid(this const MyType& self, Rid rid)
    {
        if (rid == 0) {
            return std::optional<Found>{};
        }
        bt::rides::Result r;
        LOGOS_TRY(auto ii, self.template ctr_ride_root<find_rid>(std::type_identity<KeysChunkImplT>{}, rid, &r));
        if (ii->is_after_end() || ii->is_before_start()) {
            return std::optional<Found>{};
        }
        const uint64_t w = weight_of(*ii);
        if (r.acc.guide[0] + w != rid) {
            return std::optional<Found>{};
        }
        const CtrSizeT pos = ii->entry_offset();
        LOGOS_TRY(CtrSizeT entries, self.rid_entries());
        if (pos + 1 >= entries) {
            return std::optional<Found>{};   // the terminal entry: next_rid(), no row
        }
        return std::optional<Found>{Found{std::move(ii), w, pos}};
    }

    // The values of the entry at `ii` to fn, contiguous.
    template <typename Fn>
    static void rid_row(const KeysChunkImplT& ii, std::vector<ValueView>& scratch, Fn&& fn)
    {
        auto vv = ii.values_chunk();
        const size_t size = static_cast<size_t>(vv->size());
        if (size == 0) {
            fn(Span<const ValueView>());
            return;
        }
        {
            auto storage = vv->values().storage();
            if (static_cast<size_t>(storage.size()) == size) {
                fn(Span<const ValueView>(storage.data(), size));
                return;
            }
        }
        scratch.clear();
        while (scratch.size() < size && !vv->is_after_end()) {
            auto storage = vv->values().storage();
            const size_t n = std::min(static_cast<size_t>(storage.size()), size - scratch.size());
            scratch.insert(scratch.end(), storage.data(), storage.data() + n);
            vv = vv->next_chunk();
        }
        if (MMA_UNLIKELY(scratch.size() != size)) {
            throw_error(make_error(ErrorCode::CORRUPT_DATA, "Multimap<RowId>: a row of {} values has {}", size,
                                   scratch.size()).error());
        }
        fn(Span<const ValueView>(scratch.data(), size));
    }

    template <typename Fn>
    bool rid_read(this const MyType& self, Rid rid, Fn&& fn)
    {
        auto found = value_or_throw(self.ctr_find_rid(rid));
        if (!found) {
            return false;
        }
        std::vector<ValueView> scratch;
        rid_row(*found->entry, scratch, fn);
        return true;
    }

    // The rows from `from` on, a leaf at a time: the leaf's frame (its
    // weights and values in place, docs/ctr-api-design.md, section 11); a row
    // whose values go on past its leaf is gathered from the next leaves'
    // heads. The terminal entry is not a row.
    template <typename Fn>
    CtrSizeT rid_scan(this const MyType& self, Rid from, Fn&& fn)
    {
        if (from == 0) {
            from = 1;
        }
        bt::rides::Result r;
        auto ii = value_or_throw(self.template ctr_ride_root<find_rid>(std::type_identity<KeysChunkImplT>{}, from, &r));
        return self.rid_scan_from(std::move(ii), r.acc.guide[0], std::forward<Fn>(fn));
    }

    // The live rows from the row number `row` (0: the first) on, as rid_scan's.
    template <typename Fn>
    CtrSizeT rid_scan_at(this const MyType& self, CtrSizeT row, Fn&& fn)
    {
        auto [ii, before] = value_or_throw(self.rid_seek_sum(row));
        return self.rid_scan_from(std::move(ii), before, std::forward<Fn>(fn));
    }

    // The rows from the entry `ii` on, `rid` the sum of the weights before it.
    template <typename Fn>
    CtrSizeT rid_scan_from(this const MyType& self, KeysChunkImplPtrT ii, Rid rid, Fn&& fn)
    {
        using FrameT = Frame<ContainerTypeName>;
        const CtrSizeT entries = value_or_throw(self.rid_entries());
        if (ii->is_after_end() || entries == 0) {
            return 0;
        }
        CtrSizeT pos = ii->entry_offset();
        CtrSizeT visited = 0;
        // A function that changes the heap (Q-R3): the scan's frames borrow
        // the leaves it would change. Its mutation is refused (CONFLICT,
        // ctr_mutate_as()), as a batch producer's.
        struct Scanning {
            bool& flag;
            bool was;
            ~Scanning() noexcept { flag = was; }
        } scanning{self.mutating_, self.mutating_};
        self.mutating_ = true;

        auto load = [](const auto& chunk) {
            return ctr::detail::SharedFrame<FrameT>(FrameT::make(FrameT::request_all().without_prefixes(), [&](FrameRequest q, FrameABI& abi) {
                chunk->export_frame(q, abi);
            }));
        };
        using ChunkPtr = decltype(ii->next_chunk());
        ChunkPtr chunk = ii;
        size_t idx = static_cast<size_t>(ii->entry_offset_in_chunk());
        ii.reset();
        auto frame = load(chunk);
        std::vector<ValueView> scratch;
        bool more = true;
        while (more && pos + 1 < entries)
        {
            const size_t n = frame->stream(0).size;
            const auto weights = frame->template column_at<0>();
            const auto values = frame->template column_at<1>().storage();
            for (; idx + 1 < n && more && pos + 1 < entries; idx++, pos++) {
                rid += static_cast<Rid>(weights[idx]);
                const auto [a, b] = frame->template run_at<1>(idx);
                more = fn(rid, Span<const ValueView>(values.data() + a, b - a));
                visited++;
            }
            if (!more || pos + 1 >= entries) {
                break;
            }
            if (idx >= n) {
                // A leaf of no entries left (a run's middle): the next one.
                chunk = chunk->next_chunk();
                if (!chunk) {
                    break;
                }
                frame = load(chunk);
                idx = 0;
                continue;
            }
            // The leaf's last entry: its values here, then the next leaves' heads.
            rid += static_cast<Rid>(weights[idx]);
            const auto [a, b] = frame->template run_at<1>(idx);
            scratch.assign(values.data() + a, values.data() + b);
            bool tail = true;
            while (tail) {
                chunk = chunk->next_chunk();
                if (!chunk) {
                    break;
                }
                frame = load(chunk);
                const auto head = frame->template head_at<1>();
                const auto vs = frame->template column_at<1>().storage();
                scratch.insert(scratch.end(), vs.data(), vs.data() + head);
                tail = frame->stream(0).size == 0;
            }
            more = fn(rid, Span<const ValueView>(scratch.data(), scratch.size()));
            visited++;
            pos++;
            idx = 0;
            if (!chunk) {
                break;
            }
        }
        return visited;
    }
};

template <typename Ctx>
struct MEMORIA_PART(bt::Access::write) WPart {
    using MyType = bt::WriteCtr<Ctx>;

    using Profile = typename Ctx::profile;
    using CtrSizeT = ProfileCtrSizeT<Profile>;
    using Value = bt::ctr_param<Ctx, "value">;
    using ValueView = DTTViewType<Value>;
    using CtrInputBuffer = typename ICtrApiTypes<typename Ctx::name, typename Ctx::profile>::CtrInputBuffer;
    using KeysChunkImplPtrT = typename RPart<Ctx>::KeysChunkImplPtrT;
    using Rid = uint64_t;

    using WeightsPath = IntList<0, 1>;

    // `delta` added to the weight of the entry at `ii`.
    Expected<void> rid_add_weight(this MyType& self, KeysChunkImplPtrT ii, uint64_t delta)
    {
        const uint64_t w = RPart<Ctx>::weight_of(*ii);
        auto& path = ii->path();
        const CtrSizeT idx = ii->iter_leaf_position(0);
        LOGOS_TRY(bool done, self.template ctr_try_update_stream_entry<WeightsPath>(path, idx, WeightEntry{w + delta}));
        if (MMA_UNLIKELY(!done)) {
            return make_error(ErrorCode::CORRUPT_DATA, "Multimap<RowId>: the weight of an entry is not updated in place");
        }
        return self.ctr_update_path(path, 0);
    }

    Rid append_rows(this MyType& self, CtrBatchInputFn<CtrInputBuffer> producer)
    {
        return self.ctr_mutate([&]() -> Expected<Rid> {
            bt::rides::Result r;
            LOGOS_TRY(auto ii, self.template ctr_ride_root<find_rid>(
                std::type_identity<typename RPart<Ctx>::KeysChunkImplT>{}, std::numeric_limits<uint64_t>::max(), &r));
            const uint64_t total = r.acc.guide[0];
            const Rid first = total ? total : 1;

            bool begun = false;
            uint64_t rows = 0;
            CtrBatchInputFn<CtrInputBuffer> rows_producer = [&](CtrInputBuffer& buff) {
                if (!begun) {
                    begun = true;
                    buff.rowid_begin(total > 0);
                }
                const uint64_t before = buff.rows();
                const bool done = producer(buff);
                rows += buff.rows() - before;
                if (done && rows > 0) {
                    buff.rowid_terminal();
                }
                return done;
            };
            LOGOS_TRY_VOID(self.ctr_insert_batch(std::move(ii), rows_producer));
            return first;
        });
    }

    bool update(this MyType& self, Rid rid, Span<const ValueView> row)
    {
        return self.ctr_mutate([&]() -> Expected<bool> {
            LOGOS_TRY(auto found, self.ctr_find_rid(rid));
            if (!found) {
                return false;
            }
            LOGOS_TRY(auto jj, found->entry->iter_key_end());
            const uint64_t w = found->weight;
            // Released before the mutation, as remove()'s (its leaf changes).
            found->entry.reset();
            LOGOS_TRY_VOID(self.ctr_insert_batch(std::move(jj), [&](CtrInputBuffer& buff) {
                buff.rowid_begin(false);
                buff.rowid_entry(w, row);
                return true;
            }));
            LOGOS_TRY_VOID(self.ctr_remove_positions(static_cast<uint64_t>(found->pos), 1));
            return true;
        }, 2);
    }

    bool remove(this MyType& self, Rid rid)
    {
        return self.ctr_mutate_freeing([&]() -> Expected<bool> {
            LOGOS_TRY(auto found, self.ctr_find_rid(rid));
            if (!found) {
                return false;
            }
            const uint64_t w = found->weight;
            const CtrSizeT pos = found->pos;
            found->entry.reset();
            LOGOS_TRY_VOID(self.ctr_remove_positions(static_cast<uint64_t>(pos), 1));
            LOGOS_TRY(auto next, self.ctr_seek_key(pos));
            LOGOS_TRY_VOID(self.rid_add_weight(std::move(next), w));
            return true;
        }, 2);
    }

    // The tail gap grown: the terminal entry's weight (made, of weight
    // `next`, in an empty container).
    void advance_next_rid(this MyType& self, Rid next)
    {
        const Rid current = value_or_throw(self.ctr_next_rid());
        if (next <= current) {
            return;
        }
        self.ctr_mutate([&]() -> Expected<void> {
            LOGOS_TRY(CtrSizeT entries, self.rid_entries());
            if (entries == 0) {
                LOGOS_TRY(auto ii, self.ctr_seek_key(CtrSizeT{}));
                LOGOS_TRY_VOID(self.ctr_insert_batch(std::move(ii), [&](CtrInputBuffer& buff) {
                    buff.rowid_begin(false);
                    buff.rowid_entry(next, Span<const ValueView>{});
                    return true;
                }));
                return {};
            }
            LOGOS_TRY(auto last, self.ctr_seek_key(entries - 1));
            return self.rid_add_weight(std::move(last), next - current);
        });
    }

    CtrSizeT remove(this MyType& self, Rid from, Rid to)
    {
        if (from == 0) {
            from = 1;
        }
        if (to <= from) {
            return 0;
        }
        return self.ctr_mutate_freeing([&]() -> Expected<CtrSizeT> {
            LOGOS_TRY(CtrSizeT entries, self.rid_entries());
            if (entries == 0) {
                return CtrSizeT{};
            }
            const CtrSizeT last = entries - 1;   // the terminal entry
            auto first_at_least = [&](Rid rid) -> Expected<CtrSizeT> {
                LOGOS_TRY(auto ii, self.template ctr_ride_root<find_rid>(
                    std::type_identity<typename RPart<Ctx>::KeysChunkImplT>{}, rid));
                if (ii->is_after_end()) {
                    return last;
                }
                return std::min(ii->entry_offset(), last);
            };
            LOGOS_TRY(CtrSizeT k1, first_at_least(from));
            LOGOS_TRY(CtrSizeT k2, first_at_least(to));
            if (k2 <= k1) {
                return CtrSizeT{};
            }
            uint64_t s1, s2;
            {
                LOGOS_TRY(auto a, self.rid_seek_sum(k1));
                LOGOS_TRY(auto b, self.rid_seek_sum(k2));
                s1 = a.second;
                s2 = b.second;
            }
            LOGOS_TRY_VOID(self.ctr_remove_positions(static_cast<uint64_t>(k1), static_cast<uint64_t>(k2 - k1)));
            LOGOS_TRY(auto next, self.ctr_seek_key(k1));
            LOGOS_TRY_VOID(self.rid_add_weight(std::move(next), s2 - s1));
            return k2 - k1;
        }, 3);
    }
};

}

namespace memoria::multimap::rowid {

template <typename Ctx, typename Base>
struct ReadApi: Base {
    using Api      = ICtrApi<typename Ctx::name, ApiProfile<typename Ctx::profile>>;
    using CtrSizeT = typename Api::CtrSizeT;
    using Rid      = typename Api::Rid;
    using RowFn    = typename Api::RowFn;
    using ScanFn   = typename Api::ScanFn;

    CtrSizeT size() const override {
        return value_or_throw(this->adapted().ctr_rows());
    }
    Rid next_rid() const override {
        return value_or_throw(this->adapted().ctr_next_rid());
    }
    bool read(Rid rid, RowFn fn) const override {
        return this->adapted().rid_read(rid, fn);
    }
    bool contains(Rid rid) const override {
        return value_or_throw(this->adapted().ctr_find_rid(rid)).has_value();
    }
    CtrSizeT scan(Rid from, ScanFn fn) const override {
        return this->adapted().rid_scan(from, fn);
    }
    CtrSizeT scan_at(CtrSizeT row, ScanFn fn) const override {
        return this->adapted().rid_scan_at(row, fn);
    }
};

template <typename Ctx, typename Base>
struct WriteApi: Base {
    using Api       = ICtrApi<typename Ctx::name, ApiProfile<typename Ctx::profile>>;
    using CtrSizeT  = typename Api::CtrSizeT;
    using Rid       = typename Api::Rid;
    using ValueView = typename Api::ValueView;
    using CtrInputBuffer = typename Api::CtrInputBuffer;

    Rid append_rows(CtrBatchInputFn<CtrInputBuffer> producer) override {
        return this->adapted().multimap::rowid::WPart<Ctx>::append_rows(std::move(producer));
    }
    bool update(Rid rid, Span<const ValueView> row) override {
        return this->adapted().multimap::rowid::WPart<Ctx>::update(rid, row);
    }
    bool remove(Rid rid) override {
        return this->adapted().multimap::rowid::WPart<Ctx>::remove(rid);
    }
    CtrSizeT remove(Rid from, Rid to) override {
        return this->adapted().multimap::rowid::WPart<Ctx>::remove(from, to);
    }
    void advance_next_rid(Rid next) override {
        this->adapted().multimap::rowid::WPart<Ctx>::advance_next_rid(next);
    }
};

}

namespace memoria::bt::factory {

template <typename Value>
constexpr ContainerSpec ctr_spec<Multimap<RowId, Value>> = SpecBuilder(^^Multimap<RowId, Value>)
    .param("key", ^^RowId)
    .param("value", ^^Value)
    .stream(^^multimap::MMapBranchStructTF)
        .group({^^StreamSize})
        .group({^^typename multimap::MMapSumKeyStructTF<UBigInt>::Type})
    .stream(^^multimap::MMapBranchStructTF)
        .group({^^StreamSize})
        .group({^^typename multimap::MMapValueStructTF<Value>::Type})
    .structure_stream(^^multimap::MMapBranchStructTF)
    .parts({^^multimap::rowid::RPart, ^^multimap::rowid::WPart})
    .api(^^multimap::rowid::ReadApi, ^^multimap::rowid::WriteApi)
    .build();

}
