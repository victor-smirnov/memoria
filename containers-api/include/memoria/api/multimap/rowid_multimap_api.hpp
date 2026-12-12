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

// Multimap<RowId, Value>: a heap of rows whose ids the container gives
// (docs/sql-tables-design.md, T2 and C20). An entry is a row, its values the
// row's; each entry has a weight greater than 0, set by the container, and a
// row's id (RID) is the sum of the weights up to and including its entry. No
// operation takes or gives a weight.
//
// Laws (tests/unit/ctr_rowid_multimap_test.cpp), against a model of RIDs and
// rows: a row's RID does not change while the row lives (stable); a RID given
// is greater than every RID given before by the container, across commits
// and reopens (monotone); read(rid) is the row of a live RID and nothing for
// 0, a deleted or a never given one; scan() gives the live rows in increasing
// RID order with their RIDs; scan_at(n) gives them from the n-th on, the
// rows scan() gives after its first n; update() keeps the RID; next_rid() is the RID the
// next append gives; no RID is 0.

#include <memoria/api/multimap/multimap_api.hpp>

#include <cstdint>
#include <functional>
#include <vector>

namespace memoria {

// The input of append_rows(): the producer adds rows; the weights, the
// structure of the entries and the terminal entry are the container's.
template <typename Value>
class RowIdMultimapInputBuffer: public FLCtrBatchInput<TL<
        TL<BatchDTBuffer<UBigInt>>,
        TL<BatchDTBuffer<Value>>
>> {
    using Base = FLCtrBatchInput<TL<
        TL<BatchDTBuffer<UBigInt>>,
        TL<BatchDTBuffer<Value>>
    >>;
    using ValueView = DTTViewType<Value>;

    bool continues_{};
    uint64_t rows_{};

public:
    RowIdMultimapInputBuffer(): Base() {}

    // A row: its values (none too).
    void add_row(Span<const ValueView> row)
    {
        // The first row of an append to a non-empty container continues the
        // terminal entry: its values go to that entry's run, which becomes
        // the row with its weight (docs/sql-tables-design.md, T2).
        if (continues_) {
            continues_ = false;
        }
        else {
            this->symbols().append_run(0, 1);
            weights().append(uint64_t{1});
        }
        if (!row.empty()) {
            this->symbols().append_run(1, row.size());
            values().append(row);
        }
        rows_++;
    }

    // The rows added since the container began the append.
    uint64_t rows() const noexcept {
        return rows_;
    }

    // The container's: an append begins (the first row continues the
    // terminal entry or not), and ends with a terminal entry of weight 1.
    void rowid_begin(bool continues) noexcept
    {
        continues_ = continues;
        rows_ = 0;
    }

    void rowid_terminal()
    {
        this->symbols().append_run(0, 1);
        weights().append(uint64_t{1});
    }

    // The container's: an entry of weight `weight` and its values.
    void rowid_entry(uint64_t weight, Span<const ValueView> row)
    {
        this->symbols().append_run(0, 1);
        weights().append(weight);
        if (!row.empty()) {
            this->symbols().append_run(1, row.size());
            values().append(row);
        }
    }

    BatchDTBuffer<UBigInt>& weights() {
        return Base::template get<0, 1>();
    }
    const BatchDTBuffer<UBigInt>& weights() const {
        return Base::template get<0, 1>();
    }

    BatchDTBuffer<Value>& values() {
        return Base::template get<1, 1>();
    }
    const BatchDTBuffer<Value>& values() const {
        return Base::template get<1, 1>();
    }
};

template <typename Value, typename Profile>
struct ICtrApiTypes<Multimap<RowId, Value>, Profile> {
    using CtrInputBuffer = RowIdMultimapInputBuffer<Value>;
};

template <typename Value_, typename Profile>
struct ICtrApi<Multimap<RowId, Value_>, Profile>: public CtrReferenceable<Profile> {
    static_assert(DTTIsNDFixedSize<Value_>,
                  "Multimap<RowId, Value>: a row's values are of a fixed size (UTinyInt for a row's bytes); "
                  "a row is read as a span of them");
public:
    using Key = RowId;
    using Value = Value_;
    using ValueView = DTTViewType<Value>;
    using ApiTypes = ICtrApiTypes<Multimap<RowId, Value>, Profile>;
    using CtrInputBuffer = typename ApiTypes::CtrInputBuffer;

    static constexpr int32_t DataStreams = 2;
    using CtrSizeT  = ApiProfileCtrSizeT<Profile>;
    using CtrSizesT = ApiProfileCtrSizesT<Profile, DataStreams + 1>;

    // A row id; 0 is no row (NULL).
    using Rid = uint64_t;

    // A row's values, contiguous: in place when the row is in one leaf,
    // gathered otherwise. Valid during the call.
    using RowFn  = std::function_ref<void(Span<const ValueView>)>;
    // A row of a scan and its RID; false stops the scan.
    using ScanFn = std::function_ref<bool(Rid, Span<const ValueView>)>;

    // The rows.
    virtual CtrSizeT size() const = 0;

    // The RID the next append gives: the sum of the weights (1 when empty).
    virtual Rid next_rid() const = 0;

    // The row of `rid` to `fn`; false (fn not called) for 0, a deleted or a
    // never given RID.
    virtual bool read(Rid rid, RowFn fn) const = 0;

    virtual bool contains(Rid rid) const = 0;

    // The live rows of RID `from` and after, in RID order, until fn returns
    // false: the rows given to fn.
    virtual CtrSizeT scan(Rid from, ScanFn fn) const = 0;

    // The live rows from the row number `row` (0: the first, in RID order)
    // on, as scan()'s: a reader resumes where it stopped without the RID
    // (seek(N), as every container's cursor). A row number names a row of
    // this state only: an insert or a removal renumbers the rows after it,
    // so a reader resuming by number reads a container that does not change
    // (a committed snapshot); fn's mutations are refused (CONFLICT).
    virtual CtrSizeT scan_at(CtrSizeT row, ScanFn fn) const = 0;

    // The rows the producer adds (buff.add_row()), at the end: the RID of
    // the first (next_rid() before), the next ones following by 1.
    virtual Rid append_rows(CtrBatchInputFn<CtrInputBuffer> producer) MEMORIA_READ_ONLY_API

    Rid append(Span<const ValueView> row)
    {
        return append_rows([&](CtrInputBuffer& buff) {
            buff.add_row(row);
            return true;
        });
    }

    // The row of `rid` replaced by `row`, its RID kept; false for no row.
    virtual bool update(Rid rid, Span<const ValueView> row) MEMORIA_READ_ONLY_API

    // The row of `rid` removed; false for no row. The RIDs of the others do
    // not change.
    virtual bool remove(Rid rid) MEMORIA_READ_ONLY_API

    // The live rows of RIDs [from, to) removed: how many.
    virtual CtrSizeT remove(Rid from, Rid to) MEMORIA_READ_ONLY_API

    // next_rid() becomes `next` when it is greater: the RIDs before it are
    // never given (a rewrite of a table appends its rows at their RIDs,
    // docs/sql-tables-design.md, T2). Nothing when it is not greater.
    virtual void advance_next_rid(Rid next) MEMORIA_READ_ONLY_API

    MMA_DECLARE_ICTRAPI();
};

template <typename Value>
constexpr FrameSpec frame_spec<Multimap<RowId, Value>> = FrameSpecBuilder()
    .stream("keys").substream("weight", ^^UBigInt)
    .stream("values").runs_of("keys").substream("value", ^^Value)
    .build();

}
