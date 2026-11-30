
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

#include <tuple>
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

    uint64_t size() const {
        return values_.size();
    }

    void clear() {
        values_.clear();
    }

    void reindex() {}

    DataLengths data_lengths(size_t start, size_t size) const {
        return size * sizeof(DTSpanStorage<DT>);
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

    template <typename T, typename S>
    void append(OSpan<T, S> value) {
        for (auto& vv: value) {
            values_.push_back(vv.value_t());
        }
    }

    void reset_state() {
        values_.clear();
    }
};


// Variable-size datatypes with one data dimension (Varchar, Varbinary): the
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

    std::vector<AtomT> data_;
    std::vector<size_t> offsets_{0};

    using DataLengths = std::tuple<size_t>;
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
        data_.clear();
        offsets_.resize(1);
    }

    void reindex() {}

    DataLengths data_lengths(size_t start, size_t size) const {
        return offsets_[start + size] - offsets_[start];
    }

    void append(const ViewT& value) {
        auto span = std::get<0>(Traits::describe_data(value));
        data_.insert(data_.end(), span.data(), span.data() + span.size());
        offsets_.push_back(data_.size());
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

    template <typename T, typename S>
    void append(OSpan<T, S> value) {
        for (auto& vv: value) {
            if constexpr (std::is_base_of_v<ViewT, std::remove_cvref_t<decltype(vv)>>) {
                // GCC finds ViewT(vv) ambiguous when ViewT has a constructor
                // from one of its own bases (U8StringView(std::string_view)).
                append(static_cast<const ViewT&>(vv));
            }
            else {
                append(ViewT(vv));
            }
        }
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
