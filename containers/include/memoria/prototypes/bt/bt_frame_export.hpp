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

// The containers' side of frames (docs/ctr-api-design.md, section 11, step
// F2): a leaf exported as the FrameABI of its container's schema
// (frame_spec<Name>, api/common/frame.hpp), by the schema alone.
//
// A stream s of the schema is the data stream s of the layout; its
// substream k is the leaf struct IntList<s, k + 1> (the struct 0 of a stream
// is its StreamSize); the structure column is the structure stream's
// sequence. Each struct is checked against the schema at compile time: a
// data substream is a datatype buffer of the schema's datatype and number of
// columns, a symbols substream a sequence of its alphabet.
//
// Columns are exported in their packed layouts, with nothing copied:
// fixed-size values as the array of values, variable-size ones as offsets
// and data, symbols as the sequence's code units.

#include <memoria/api/common/frame.hpp>

#include <utility>

namespace memoria::bt {

namespace frame_detail {

template <typename SO>
concept DataTypeBufferSO = requires {
    typename SO::DataType;
    { SO::Columns } -> std::convertible_to<size_t>;
};

template <typename SO>
concept SymbolSequenceSO = requires {
    typename SO::PkdStructT;
    { SO::AlphabetSize } -> std::convertible_to<size_t>;
} && !DataTypeBufferSO<SO>;

// Column `col` of a datatype buffer, in its packed layout: fixed-size
// values as they are; variable-size ones as byte offsets and data.
template <DataTypeBufferSO SO>
void export_data_column(const SO& so, size_t col, ColumnABI& out)
{
    using DT = typename SO::DataType;
    const auto dim = so.data()->template dimension<0>(col);
    const uint32_t size = static_cast<uint32_t>(so.size());
    if constexpr (FixedSizeDataType<DT>) {
        out = ColumnABI{ColumnKind::fixed, size, dim.data().raw(), nullptr, 0};
    }
    else {
        static_assert(SpanEncodedDataType<DT>, "a column of a datatype of several dimensions");
        static_assert(sizeof(*dim.offsets().raw()) == sizeof(uint32_t), "byte offsets of 32 bits");
        out = ColumnABI{ColumnKind::var, size, dim.data().raw(),
                        reinterpret_cast<const uint32_t*>(dim.offsets().raw()), 0};
    }
}

// A leaf's column of a chunk (keys(), values()): column `col` of the
// substream `so`, typed (DTColumnT), borrowing the leaf through `holder`.
template <DataTypeBufferSO SO>
DTColumnT<typename SO::DataType> leaf_column(const SO& so, size_t col, LWMemHolder* holder)
{
    ColumnABI abi{};
    export_data_column(so, col, abi);
    return column_of<typename SO::DataType>(abi, holder);
}

template <const FrameSpec& Spec, size_t Column>
struct ColumnPlace {
    static constexpr FrameColumnSpec column = Spec.columns[Column];
    static constexpr FrameSubstreamSpec substream = Spec.substreams[column.substream];
    static constexpr int stream = substream.stream;
    static constexpr int local = column.substream - Spec.streams[stream].first_substream;
    using LeafPath = IntList<stream, local + 1>;
};

template <typename SO, const FrameSpec& Spec, size_t Column>
void export_column(const SO& so, ColumnABI& out)
{
    using Place = ColumnPlace<Spec, Column>;
    constexpr FrameSubstreamSpec ss = Place::substream;
    constexpr size_t col = static_cast<size_t>(Place::column.index);

    if constexpr (ss.kind == SubstreamKind::symbols) {
        static_assert(SymbolSequenceSO<SO>, "frame_spec: a symbols substream is not a symbol sequence in the layout");
        static_assert(SO::AlphabetSize == ss.alphabet, "frame_spec: a symbols substream's alphabet is not the sequence's");
        const auto units = so.data()->symbols();
        out = ColumnABI{ColumnKind::symbols, static_cast<uint32_t>(so.size()), units.data(), nullptr,
                        static_cast<uint32_t>(units.size())};
    }
    else {
        using DT = [: ss.datatype :];
        static_assert(DataTypeBufferSO<SO>, "frame_spec: a data substream is not a datatype buffer in the layout");
        static_assert(std::is_same_v<typename SO::DataType, DT>,
                      "frame_spec: a data substream's datatype is not the buffer's");
        static_assert(SO::Columns == static_cast<size_t>(ss.columns),
                      "frame_spec: a data substream's columns are not the buffer's");

        export_data_column(so, col, out);
    }
}

// Visits a leaf: what the request asks for into the ABI.
template <const FrameSpec& Spec, int32_t StructureStreamIdx>
struct ExportFn {
    FrameRequest request;
    FrameABI* abi;

    template <size_t... Cs, typename LeafNodeSO>
    void columns(const LeafNodeSO& node, std::index_sequence<Cs...>) {
        ((request.column(Cs)
              ? export_column<std::remove_cvref_t<decltype(node.template substream<
                    typename ColumnPlace<Spec, Cs>::LeafPath>())>, Spec, Cs>(
                    node.template substream<typename ColumnPlace<Spec, Cs>::LeafPath>(), abi->columns[Cs])
              : void()), ...);
    }

    template <size_t... Ss, typename LeafNodeSO>
    void sizes(const LeafNodeSO& node, std::index_sequence<Ss...>) {
        ((abi->streams[Ss].size = static_cast<uint32_t>(
              node.template substream<IntList<static_cast<int>(Ss), 1>>().size())), ...);
    }

    template <typename LeafNodeSO>
    void treeNode(const LeafNodeSO& node)
    {
        constexpr size_t Streams = Spec.streams.size();
        sizes(node, std::make_index_sequence<Streams>{});
        columns(node, std::make_index_sequence<Spec.columns.size()>{});

        if constexpr (Streams > 1) {
            if (request.structure) {
                using SO = std::remove_cvref_t<decltype(node.template substream<IntList<StructureStreamIdx, 1>>())>;
                static_assert(SO::AlphabetSize == Streams, "frame_spec: the structure's alphabet is not the streams'");
                const auto so = node.template substream<IntList<StructureStreamIdx, 1>>();
                const auto units = so.data()->symbols();
                abi->structure = ColumnABI{ColumnKind::symbols, static_cast<uint32_t>(so.size()), units.data(),
                                           nullptr, static_cast<uint32_t>(units.size())};
            }
        }
    }
};

}

// The leaf of a chunk (`state`: its BlockIterState) as a frame of `Name`'s
// schema; the holder and the tails are the chunk's to set.
template <typename Name, int32_t DataStreams, int32_t StructureStreamIdx, typename IterState>
void export_frame(const IterState& state, FrameRequest request, FrameABI& abi)
{
    static_assert(HasFrameSpec<Name>, "no frame_spec for the container");
    static_assert(frame_spec<Name>.error.empty(), frame_spec<Name>.error);
    constexpr size_t Streams = frame_spec<Name>.streams.size();
    static_assert(Streams == static_cast<size_t>(DataStreams),
                  "frame_spec: the streams are not the layout's data streams");

    state.ctr().leaf_dispatcher().dispatch(state.path().leaf(),
        frame_detail::ExportFn<frame_spec<Name>, StructureStreamIdx>{request, &abi});

    // One read of the prefixes (a read of an invalid one is a ride up),
    // when they are asked for.
    if (request.prefixes) {
        const auto& prefix = state.iter_leaf_prefix();
        for (size_t s = 0; s < Streams; s++) {
            abi.streams[s].prefix = static_cast<uint64_t>(prefix[s]);
        }
    }
    else {
        for (size_t s = 0; s < Streams; s++) {
            abi.streams[s].prefix = StreamABI::NoPrefix;
        }
    }
}

}
