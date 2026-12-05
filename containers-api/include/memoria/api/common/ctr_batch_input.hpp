
// Copyright 2022 Victor Smirnov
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

#include <memoria/api/common/ctr_api.hpp>

#include <memoria/core/types/algo/for_each.hpp>

#include <memoria/core/datatypes/traits.hpp>
#include <memoria/core/datatypes/dt_span.hpp>
#include <memoria/core/datatypes/dt_column.hpp>

#include <tuple>
#include <algorithm>
#include <cstring>
#include <vector>

namespace memoria {

namespace detail {

template <size_t Idx>
struct BISubstreamHelper {
    template <typename Tuple>
    static auto& get(Tuple& tuple) noexcept {
        return std::get<Idx - 1>(tuple);
    }
};

template <typename T>
struct BIStreamSize {
    T value;
    T size() const noexcept {
        return value;
    }
};

template <>
struct BISubstreamHelper<0> {
    template <typename Tuple>
    static auto get(Tuple& tuple) noexcept
    {
        auto size = std::get<0>(tuple).size();
        return BIStreamSize<decltype(size)>{size};
    }
};

}

template <typename StreamsList>
class CtrBatchInputBase {
public:
    using Streams = meta::as_tuple<StreamsList>;
protected:
    Streams streams_;
public:
    CtrBatchInputBase() {}
    virtual ~CtrBatchInputBase() noexcept = default;

    Streams& streams() {return streams_;}
    const Streams& streams() const {return streams_;}

    template <size_t Stream, size_t Substream>
    decltype(auto) get() noexcept {
        return detail::BISubstreamHelper<Substream>::get(std::get<Stream>(streams_));
    }

    template <size_t Stream, size_t Substream>
    decltype(auto) get() const noexcept {
        return detail::BISubstreamHelper<Substream>::get(std::get<Stream>(streams_));
    }

    virtual void check() const
    {
        for_each_stream([&](auto stream_idx){
            auto size0 = std::get<0>(std::get<stream_idx>(streams_)).size();

            for_each_substream1<stream_idx>([&](auto, auto substream_idx){
                const auto& substream = std::get<substream_idx>(std::get<stream_idx>(streams_));

                if (substream.size() != size0) {
                    MEMORIA_MAKE_GENERIC_ERROR(
                        "Substream size check failure: expected: {}, actual: {}, stream: {}, substream {}",
                        size0,
                        substream.size(),
                        stream_idx,
                        substream_idx
                    ).do_throw();
                }
            });

        });
    }

    void clear()
    {
        for_each_stream([&](auto stream_idx){
            for_each_substream<stream_idx>([&](auto substream_idx){
                auto& substream = std::get<substream_idx>(std::get<stream_idx>(streams_));
                substream.clear();
            });
        });
    }


    virtual void reindex()
    {
        for_each_stream([&](auto stream_idx){
            for_each_substream<stream_idx>([&](auto substream_idx){
                auto& substream = std::get<substream_idx>(std::get<stream_idx>(streams_));
                substream.reindex();
            });
        });
    }

    void reset_state()
    {
        for_each_stream([&](auto stream_idx){
            for_each_substream<stream_idx>([&](auto substream_idx){
                auto& substream = std::get<substream_idx>(std::get<stream_idx>(streams_));
                substream.reset_state();
            });
        });
    }

    template <typename Fn, typename... Args>
    void for_each_stream(Fn&& fn, Args&&... args) {
        ForEach<0, std::tuple_size_v<Streams>>::process_fn(std::forward<Fn>(fn), std::forward<Args>(args)...);
    }

    template <typename Fn, typename... Args>
    void for_each_stream(Fn&& fn, Args&&... args) const {
        ForEach<0, std::tuple_size_v<Streams>>::process_fn(std::forward<Fn>(fn), std::forward<Args>(args)...);
    }

    template <size_t Idx, typename Fn, typename... Args>
    void for_each_substream(Fn&& fn, Args&&... args) {
        ForEach<
            0,
            std::tuple_size_v<std::tuple_element_t<Idx, Streams>>
        >::process_fn(std::forward<Fn>(fn), std::forward<Args>(args)...);
    }

    template <size_t Idx, typename Fn, typename... Args>
    void for_each_substream1(Fn&& fn, Args&&... args) {
        ForEach<
            1,
            std::tuple_size_v<std::tuple_element_t<Idx, Streams>>
        >::process_fn(std::forward<Fn>(fn), std::forward<Args>(args)...);
    }


    template <size_t Idx, typename Fn, typename... Args>
    void for_each_substream(Fn&& fn, Args&&... args) const {
        ForEach<
            0,
            std::tuple_size_v<std::tuple_element_t<Idx, Streams>>
        >::process_fn(std::forward<Fn>(fn), ForEachIdx<Idx>{}, std::forward<Args>(args)...);
    }

    template <size_t Idx, typename Fn, typename... Args>
    void for_each_substream1(Fn&& fn, Args&&... args) const {
        ForEach<
            1,
            std::tuple_size_v<std::tuple_element_t<Idx, Streams>>
        >::process_fn(std::forward<Fn>(fn), ForEachIdx<Idx>{}, std::forward<Args>(args)...);
    }
};

template <typename Streams>
void check_ctr_batch_input(const CtrBatchInputBase<Streams>& input) {
    input.check();
}

template <typename T>
void check_ctr_batch_input(const T& input) {}


template <typename Streams>
void clear_ctr_batch_input(CtrBatchInputBase<Streams>& input) {
    input.clear();
}

template <typename Streams>
void reindex_ctr_batch_input(CtrBatchInputBase<Streams>& input) {
    input.reindex();
}

template <size_t StreamIdx, size_t SubstreamIdx, typename Streams>
decltype(auto) get_ctr_batch_input_substream(const CtrBatchInputBase<Streams>& input) {
    return input.template get<StreamIdx, SubstreamIdx>();
}


template <typename BufferT>
using CtrBatchInputFn = std::function<bool (BufferT&)>;

// A container's batch-input column: a native scratch buffer the producer
// appends values to and the packed structures copy from. It is never
// serialized, so it holds plain C++ storage, not a document.
template <typename DT, typename Category = typename DataTypeTraits<DT>::DatumSelector>
class BatchDTBuffer;

// Fixed-size datatypes: the values themselves, contiguous.
template <typename DT>
class BatchDTBuffer<DT, FixedSizeDataTypeTag> {
    using ViewT = DTTViewType<DT>;
    std::vector<ViewT> values_;

    using DataLengths = std::tuple<size_t>;

public:
    BatchDTBuffer() {}

    const ViewT& get(size_t c) const {
        return values_[c];
    }

    // The values, contiguous (an order check runs over them at once).
    Span<const ViewT> span() const noexcept {
        return Span<const ViewT>(values_.data(), values_.size());
    }

    uint64_t size() const {
        return values_.size();
    }

    void clear() {
        values_.clear();
    }

    void reindex() {}

    // In elements, as the packed structs' fixed-size dimensions take it (a
    // variable-size one takes atoms). Bytes here made a prepare ask for
    // sizeof(DT) times the room of the batch (docs/packed-performance.md).
    DataLengths data_lengths(size_t start, size_t size) const {
        return size;
    }

    void append(const ViewT& value) {
        values_.push_back(value);
    }

    template <typename T>
    void append(Span<const T> value) {
        for (auto& vv: value) {
            values_.push_back(vv);
        }
    }

    template <typename T>
    void append(const std::vector<T>& value) {
        for (auto& vv: value) {
            values_.push_back(vv);
        }
    }

    // A leaf's column slice: at once (it was a push_back a value, 10
    // instructions per value of a multimap's clone).
    template <typename DT2>
    void append(const DTSpan<DT2>& span) {
        const auto& storage = span.storage();
        values_.insert(values_.end(), std::ranges::begin(storage), std::ranges::end(storage));
    }

    void reset_state() {
        values_.clear();
    }
};


// Variable-size datatypes with one data dimension (Varchar): the
// values' bytes back to back, and each value's start offset; get() rebuilds the
// view with DataTypeTraits<DT>::make_view.
template <typename DT>
class BatchDTBuffer<DT, EmptyType> {
    using Traits   = DataTypeTraits<DT>;
    using ViewT    = DTTViewType<DT>;
    using DataSpan = std::tuple_element_t<0, typename Traits::DataDimensionsTuple>;
    using AtomT    = std::remove_const_t<typename DataSpan::value_type>;
    static_assert(std::tuple_size_v<typename Traits::DataDimensionsTuple> == 1,
                  "BatchDTBuffer: a variable-size datatype with one data dimension");

    // The bytes: [0, size_) of data_, which is the room (it grows by
    // doubling, and a clear keeps it). Appended by a copy into the room;
    // vector::insert at the end is the general range insert, out of line,
    // and whether it was inlined into a producer's loop changed with
    // unrelated code: 21 to 59 instructions a value of a build of
    // Multimap<Varchar> geo 1 (docs/packed-performance.md, 5.22).
    std::vector<AtomT> data_;
    size_t size_{};
    std::vector<size_t> offsets_{0};

    using DataLengths = std::tuple<size_t>;

    [[gnu::noinline]] void grow(size_t need) {
        data_.resize(std::max(need, data_.size() * 2));
    }

    void append_atoms(const AtomT* atoms, size_t n)
    {
        if (data_.size() - size_ < n) [[unlikely]] {
            grow(size_ + n);
        }
        if (n) {
            std::memcpy(data_.data() + size_, atoms, n * sizeof(AtomT));
        }
        size_ += n;
    }

public:
    BatchDTBuffer() {}

    ViewT get(size_t c) const {
        return Traits::make_view(std::make_tuple(
            DataSpan(data_.data() + offsets_[c], offsets_[c + 1] - offsets_[c])
        ));
    }

    uint64_t size() const {
        return offsets_.size() - 1;
    }

    void clear() {
        size_ = 0;
        offsets_.resize(1);
    }

    void reindex() {}

    DataLengths data_lengths(size_t start, size_t size) const {
        return offsets_[start + size] - offsets_[start];
    }

    void append(const ViewT& value) {
        auto span = std::get<0>(Traits::describe_data(value));
        append_atoms(span.data(), span.size());
        offsets_.push_back(size_);
    }

    template <typename T>
    void append(Span<const T> value) {
        for (auto& vv: value) {
            append(ViewT(vv));
        }
    }

    template <typename T>
    void append(const std::vector<T>& value) {
        for (auto& vv: value) {
            append(ViewT(vv));
        }
    }

    template <typename DT2>
    void append(const DTSpan<DT2>& span) {
        for (const auto& vv: span.storage()) {
            append(ViewT(vv));
        }
    }

    // A column in the packed layout (a frame's): its bytes at once, its
    // offsets moved to the buffer's.
    void append(const VarColumn<DT>& col)
    {
        const size_t n = col.size();
        if (n == 0) {
            return;
        }
        const uint32_t* o = col.offsets();
        const size_t base = size_;
        const auto* atoms = reinterpret_cast<const AtomT*>(col.data() + o[0]);
        append_atoms(atoms, (o[n] - o[0]) / sizeof(AtomT));
        const size_t at = offsets_.size();
        offsets_.resize(at + n);
        size_t* out = offsets_.data() + at;
        for (size_t c = 1; c <= n; c++) {
            out[c - 1] = base + (o[c] - o[0]) / sizeof(AtomT);
        }
    }

    void append(const DTColumn<DT>& col) {
        col.visit([&](const auto& c) { append(c); });
    }

    void reset_state() {
        clear();
    }
};

template <typename DT>
void clear_ctr_batch_input(BatchDTBuffer<DT>& input) {
    input.clear();
}


template <typename DT>
void reindex_ctr_batch_input(BatchDTBuffer<DT>& input) {
    input.reindex();
}

}
