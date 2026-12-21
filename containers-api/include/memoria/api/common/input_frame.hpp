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

// Input frames (docs/ctr-api-design.md, section 11, F5.3): a container's
// batch input buffer typed by the container's frame schema, as Frame<Name>
// types a leaf. Output and input have one shape: what a frame gives, an
// input frame takes.
//
//   InputFrame<C> in(buffer);
//   in.column<"key">()                  the column's buffer, BatchDTBuffer<DT>
//                                       of the schema's datatype
//   in.append_runs<"values">(offsets)   a parent entry, then its run, for each
//                                       of offsets.size() - 1 parents
//   in.append_head<"values">(n)         n entries of the stream's last parent
//                                       of a batch before
//   in.append_structure(symbols)        a frame's structure column, a slice
//                                       of it, as it is
//
// The columns and the structure are appended separately: the producer keeps
// them consistent (each stream's columns as many entries as the structure
// has of the stream's symbol; FLCtrBatchInput::check() checks it).
//
// The shapes: a stream of one substream (Set, Vector: the buffer is the
// column), a stream of several (Map), a root and a stream in runs of it
// (Multimap). Each substream of one column, as the containers' buffers are.

#include <memoria/api/common/ctr_ranges.hpp>
#include <memoria/api/common/ctr_batch_input.hpp>
#include <memoria/core/datatypes/buffer/ssrle_buffer.hpp>

#include <cstddef>
#include <cstdint>
#include <span>
#include <type_traits>

namespace memoria::ctr {

namespace input_detail {

// The substream's position among its stream's substreams.
consteval size_t substream_ordinal(const FrameSpec& spec, size_t substream)
{
    const auto& ss = spec.substreams[substream];
    return substream - static_cast<size_t>(spec.streams[ss.stream].first_substream);
}

// What an input frame supports, or what it does not, in words.
consteval std::string_view input_shape_error(const FrameSpec& spec)
{
    if (!(spec.streams.size() == 1 || (spec.streams.size() == 2 && spec.streams[1].parent == 0))) {
        return "an input frame of more than two streams, or of two not a root and its child: not built yet";
    }
    for (const auto& ss: spec.substreams) {
        if (ss.kind != SubstreamKind::data) {
            return "an input frame of a symbols substream (flags): not built yet";
        }
        if (ss.columns != 1) {
            return "an input frame of a substream of several columns: the containers' buffers have one per substream";
        }
    }
    return {};
}

}

template <Chunked C>
class InputFrame {
public:
    using Name = CtrNameT<C>;
    using Buffer = typename C::CtrInputBuffer;
    static constexpr const FrameSpec& Spec = frame_spec<Name>;
    static constexpr std::string_view ShapeError = input_detail::input_shape_error(Spec);
    static_assert(ShapeError.empty(), ShapeError);

    static constexpr size_t Streams = Spec.streams.size();
    static constexpr size_t Columns = Spec.columns.size();
    // The buffer is the column itself: a stream of one substream.
    static constexpr bool BufferIsColumn = Streams == 1 && Columns == 1;

private:
    Buffer& b_;

public:
    explicit InputFrame(Buffer& b) noexcept: b_(b) {}

    Buffer& buffer() noexcept { return b_; }

    template <fixed_string N>
    static consteval size_t column_idx() { return CtrFrameT<C>::template column_idx<N>(); }

    template <fixed_string N>
    static consteval size_t stream_idx() { return CtrFrameT<C>::template stream_idx<N>(); }

    // The named column's buffer.
    template <fixed_string N>
    auto& column() noexcept {
        return column_at<column_idx<N>()>();
    }

    // The column `idx` of the schema (generic code's).
    template <size_t idx>
    auto& column_at() noexcept
    {
        static_assert(idx < Columns, "no column of this index in the frame's schema");
        constexpr size_t substream = static_cast<size_t>(Spec.columns[idx].substream);
        constexpr size_t stream = static_cast<size_t>(Spec.substreams[substream].stream);
        using DT = [: Spec.substreams[substream].datatype :];

        if constexpr (BufferIsColumn) {
            static_assert(std::is_same_v<Buffer, BatchDTBuffer<DT>>,
                          "the container's input buffer is not a buffer of the schema's datatype");
            return b_;
        }
        else {
            auto& col = b_.template get<stream, input_detail::substream_ordinal(Spec, substream) + 1>();
            static_assert(std::is_same_v<std::remove_cvref_t<decltype(col)>, BatchDTBuffer<DT>>,
                          "the container's input buffer for this column is not a buffer of the schema's datatype");
            return col;
        }
    }

    // The structure: a symbol per entry of each stream (the stream's index),
    // a parent's before its run.
    auto& structure() noexcept
    {
        static_assert(Streams > 1, "a frame of one stream has no structure");
        return b_.symbols();
    }

    // For each of offsets.size() - 1 entries of the parent, the parent's
    // symbol, then offsets[i + 1] - offsets[i] of the named stream's (a
    // frame's runs<N>() or a slice of them).
    template <fixed_string N>
    void append_runs(std::span<const uint32_t> offsets)
    {
        constexpr size_t child = stream_idx<N>();
        constexpr int parent = Spec.streams[child].parent;
        static_assert(parent >= 0, "append_runs() of the root stream, which has no parent");
        auto& s = structure();
        for (size_t i = 0; i + 1 < offsets.size(); i++) {
            s.append_run(static_cast<size_t>(parent), 1);
            if (offsets[i + 1] > offsets[i]) {
                s.append_run(child, offsets[i + 1] - offsets[i]);
            }
        }
    }

    // n entries of the named stream that go on the run of the last parent
    // of a batch before (a frame's head<N>()).
    template <fixed_string N>
    void append_head(uint64_t n)
    {
        constexpr size_t child = stream_idx<N>();
        static_assert(Spec.streams[child].parent >= 0, "append_head() of the root stream, which has no parent");
        if (n > 0) {
            structure().append_run(child, n);
        }
    }

    // Symbols of the structure as they are: a frame's structure(), or a
    // slice of it.
    template <size_t A>
    void append_structure(const SymbolSpan<A>& symbols) {
        structure().append(symbols);
    }
};

}
