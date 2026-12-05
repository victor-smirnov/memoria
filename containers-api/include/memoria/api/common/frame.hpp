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

// Frames: a leaf's data across the firewall (docs/ctr-api-design.md,
// section 11).
//
// A frame is a leaf in nested columnar form: streams (levels of nesting),
// each of substreams (packed structs), each of columns; between a stream and
// its parent, runs (offsets), derived from the structure column (the
// symbols that interleave the streams). A schema, FrameSpec, describes the
// frames of a container type, once, as a consteval value:
//
//   template <typename K, typename V>
//   constexpr FrameSpec frame_spec<Multimap<K, V>> = FrameSpecBuilder()
//       .stream("keys").substream("key", ^^K)
//       .stream("values").runs_of("keys").substream("value", ^^V)
//       .build();
//
// Both sides of the firewall are made from it: the containers fill a
// FrameABI (plain data, one virtual call per frame); clients read a
// Frame<Name>, typed by the schema: frame.column<"key">(),
// frame.runs<"values">(), frame.stream<"keys">().

#include <memoria/core/datatypes/dt_column.hpp>
#include <memoria/core/datatypes/dt_span.hpp>
#include <memoria/core/datatypes/symbol_span.hpp>
#include <memoria/core/tools/span.hpp>
#include <memoria/profiles/config.hpp>

#include <array>
#include <cstdint>
#include <meta>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

namespace memoria {

// ---------------------------------------------------------------------------
// The schema.

using profiles::fixed_string;

enum class SubstreamKind: uint8_t {
    data,       // a datatype's buffer: columns of values of one datatype
    symbols     // a symbol sequence: one column of symbols
};

struct FrameStreamSpec {
    const char* name;
    int parent;             // a stream before it; -1: the root
    int first_substream;
    int substreams;
};

struct FrameSubstreamSpec {
    const char* name;
    SubstreamKind kind;
    std::meta::info datatype;   // data: the datatype
    size_t alphabet;            // symbols: the alphabet's size
    int stream;
    int first_column;
    int columns;
};

struct FrameColumnSpec {
    const char* name;
    int substream;
    int index;              // in its substream
};

struct FrameSpec {
    std::span<const FrameStreamSpec> streams;
    std::span<const FrameSubstreamSpec> substreams;
    std::span<const FrameColumnSpec> columns;
    // Empty, or what is wrong with the schema (Frame<Name> asserts it).
    std::string_view error;
};

// The schema of a container type's frames; none by default.
template <typename Name>
constexpr FrameSpec frame_spec{};

template <typename Name>
concept HasFrameSpec = !frame_spec<Name>.streams.empty();

class FrameSpecBuilder {
    std::vector<FrameStreamSpec> streams_;
    std::vector<FrameSubstreamSpec> substreams_;
    std::vector<FrameColumnSpec> columns_;
    std::string error_;

    consteval void fail(std::string_view what, std::string_view name) {
        if (error_.empty()) {
            error_ = std::string(what) + ": \"" + std::string(name) + "\"";
        }
    }

    consteval bool named(std::string_view a, const char* b) const {
        return a == std::string_view(b);
    }

    consteval void column(std::string_view name) {
        for (const auto& c: columns_) {
            if (named(name, c.name)) {
                fail("a column's name is repeated", name);
            }
        }
        auto& ss = substreams_.back();
        columns_.push_back(FrameColumnSpec{std::define_static_string(name),
                                           static_cast<int>(substreams_.size()) - 1, ss.columns});
        ++ss.columns;
    }

    consteval bool in_stream() {
        if (streams_.empty()) {
            fail("a substream before any stream", "");
            return false;
        }
        return true;
    }

public:
    consteval FrameSpecBuilder() = default;

    consteval FrameSpecBuilder& stream(std::string_view name)
    {
        for (const auto& s: streams_) {
            if (named(name, s.name)) {
                fail("a stream's name is repeated", name);
            }
        }
        streams_.push_back(FrameStreamSpec{std::define_static_string(name), -1,
                                           static_cast<int>(substreams_.size()), 0});
        return *this;
    }

    // The last stream is in runs of entries of `parent`, a stream before it.
    consteval FrameSpecBuilder& runs_of(std::string_view parent)
    {
        if (!in_stream()) {
            return *this;
        }
        for (size_t c = 0; c + 1 < streams_.size(); c++) {
            if (named(parent, streams_[c].name)) {
                streams_.back().parent = static_cast<int>(c);
                return *this;
            }
        }
        fail("runs_of() a stream that is not before", parent);
        return *this;
    }

    // A substream of values of `datatype`, of one column named as itself.
    consteval FrameSpecBuilder& substream(std::string_view name, std::meta::info datatype)
    {
        if (!in_stream()) {
            return *this;
        }
        substreams_.push_back(FrameSubstreamSpec{std::define_static_string(name), SubstreamKind::data,
                                                 datatype, 0, static_cast<int>(streams_.size()) - 1,
                                                 static_cast<int>(columns_.size()), 0});
        ++streams_.back().substreams;
        column(name);
        return *this;
    }

    // The last substream's columns, by name (instead of one named as it).
    consteval FrameSpecBuilder& columns(std::initializer_list<std::string_view> names)
    {
        if (substreams_.empty() || substreams_.back().kind != SubstreamKind::data) {
            fail("columns() of no data substream", "");
            return *this;
        }
        columns_.pop_back();
        substreams_.back().columns = 0;
        for (auto n: names) {
            column(n);
        }
        return *this;
    }

    // A substream of symbols of an alphabet of `alphabet` (2..256).
    consteval FrameSpecBuilder& symbols(std::string_view name, size_t alphabet)
    {
        if (!in_stream()) {
            return *this;
        }
        if (alphabet < 2 || alphabet > 256) {
            fail("an alphabet of 2 to 256 symbols", name);
        }
        substreams_.push_back(FrameSubstreamSpec{std::define_static_string(name), SubstreamKind::symbols,
                                                 std::meta::info{}, alphabet,
                                                 static_cast<int>(streams_.size()) - 1,
                                                 static_cast<int>(columns_.size()), 0});
        ++streams_.back().substreams;
        column(name);
        return *this;
    }

    consteval FrameSpec build()
    {
        if (streams_.empty()) {
            fail("a schema of no streams", "");
        }
        for (size_t c = 0; c < streams_.size(); c++) {
            if (streams_[c].substreams == 0) {
                fail("a stream of no substreams", streams_[c].name);
            }
            if (c > 0 && streams_[c].parent < 0) {
                fail("a stream other than the first one is in runs of another (runs_of())", streams_[c].name);
            }
        }
        if (columns_.size() > 64) {
            fail("more than 64 columns", "");
        }
        return FrameSpec{
            std::define_static_array(streams_),
            std::define_static_array(substreams_),
            std::define_static_array(columns_),
            std::define_static_string(error_)
        };
    }
};

namespace frame_detail {

consteval int find_name(auto items, std::string_view name)
{
    int idx = 0;
    for (const auto& i: items) {
        if (std::string_view(i.name) == name) {
            return idx;
        }
        ++idx;
    }
    return -1;
}

}

consteval int stream_index(const FrameSpec& spec, std::string_view name) {
    return frame_detail::find_name(spec.streams, name);
}

consteval int column_index(const FrameSpec& spec, std::string_view name) {
    return frame_detail::find_name(spec.columns, name);
}

// ---------------------------------------------------------------------------
// The ABI: plain data the containers fill.

// A column in its native encoding: fixed (data: T[size]), var (offsets:
// size + 1 byte offsets into data), views (data: View[size]), symbols (data:
// SSRLE code units, `units` of them; `size` symbols).
struct ColumnABI {
    ColumnKind kind{ColumnKind::absent};
    uint32_t size{};
    const void* data{};
    const uint32_t* offsets{};
    uint32_t units{};
};

struct StreamABI {
    // `prefix` of a frame exported without the prefixes.
    static constexpr uint64_t NoPrefix = ~uint64_t{};

    uint32_t size{};        // the stream's entries in the frame
    uint64_t prefix{};      // the frame's first entry of the stream, in the container;
                            // NoPrefix when not asked (FrameRequest::prefixes)
    uint64_t tail{};        // asked for: entries after the frame of its last parent's run
};

struct FrameABI {
    std::span<StreamABI> streams;
    std::span<ColumnABI> columns;       // of all substreams, in the schema's order
    ColumnABI structure;                // symbols, one per stream; absent with one stream
    LWMemHolder* holder{};              // keeps the leaf alive; the frame takes a reference
};

// The components of a frame to export: columns, the structure column (for
// runs), tails (bits by stream), the streams' prefixes. The prefixes are
// asked by default: they are a sum up the leaf's path, and a reader that
// does not need a leaf's place in the container drops them
// (without_prefixes(); docs/ctr-api-design.md, section 6).
struct FrameRequest {
    uint64_t columns{};
    uint32_t tails{};
    bool structure{};
    bool prefixes{true};

    constexpr bool column(size_t idx) const noexcept { return (columns >> idx) & 1; }
    constexpr bool tail(size_t stream) const noexcept { return (tails >> stream) & 1; }

    constexpr FrameRequest without_prefixes() const noexcept {
        FrameRequest r = *this;
        r.prefixes = false;
        return r;
    }

    friend constexpr FrameRequest operator|(FrameRequest a, FrameRequest b) noexcept {
        return FrameRequest{a.columns | b.columns, a.tails | b.tails, a.structure || b.structure,
                            a.prefixes || b.prefixes};
    }
    friend constexpr bool operator==(const FrameRequest&, const FrameRequest&) = default;
};

// ---------------------------------------------------------------------------
// Typed frames.

// An exported column of DT, typed: DTSpan<DT> of a fixed-size datatype,
// DTColumn<DT> of a variable-size one (DTColumnT). Terminates when it was
// not exported.
template <typename DT>
DTColumnT<DT> column_of(const ColumnABI& c, LWMemHolder* holder)
{
    if constexpr (FixedSizeDataType<DT>) {
        if (c.kind != ColumnKind::fixed) {
            terminate("a column of fixed-size values was not exported");
        }
        return DTSpan<DT>(holder, Span<const DTViewT<DT>>(static_cast<const DTViewT<DT>*>(c.data), c.size));
    }
    else {
        static_assert(SpanEncodedDataType<DT>, "a column of a datatype of several dimensions");
        if (c.kind == ColumnKind::var) {
            return DTColumn<DT>::var(holder, c.offsets, c.data, c.size);
        }
        if (c.kind != ColumnKind::views) {
            terminate("a column of variable-size values was not exported");
        }
        return DTColumn<DT>::views(holder, static_cast<const DTViewT<DT>*>(c.data), c.size);
    }
}

template <typename Name>
    requires HasFrameSpec<Name>
class Frame {
public:
    static constexpr const FrameSpec& Spec = frame_spec<Name>;
    static_assert(Spec.error.empty(), Spec.error);

    static constexpr size_t Streams = Spec.streams.size();
    static constexpr size_t Columns = Spec.columns.size();
    // The structure column's alphabet: a symbol per stream (two at least,
    // SymbolSpan's minimum).
    static constexpr size_t StructureAlphabet = Streams < 2 ? 2 : Streams;

    template <fixed_string N>
    static consteval size_t column_idx()
    {
        constexpr int idx = column_index(Spec, N.view());
        static_assert(idx >= 0, "no column of this name in the frame's schema");
        return static_cast<size_t>(idx);
    }

    template <fixed_string N>
    static consteval size_t stream_idx()
    {
        constexpr int idx = stream_index(Spec, N.view());
        static_assert(idx >= 0, "no stream of this name in the frame's schema");
        return static_cast<size_t>(idx);
    }

    // The request for the named columns, by name: request<"key", "value">().
    template <fixed_string... Ns>
    static constexpr FrameRequest request() noexcept {
        return FrameRequest{((uint64_t{1} << column_idx<Ns>()) | ... | 0), 0, false};
    }

    // ... and for the runs of the named streams (the structure column).
    template <fixed_string... Ns>
    static constexpr FrameRequest request_runs() noexcept {
        (stream_idx<Ns>(), ...);
        return FrameRequest{0, 0, true};
    }

    // ... and for the tails of the named streams.
    template <fixed_string... Ns>
    static constexpr FrameRequest request_tails() noexcept {
        return FrameRequest{0, ((uint32_t{1} << stream_idx<Ns>()) | ... | 0), true};
    }

    static constexpr FrameRequest request_all() noexcept {
        return FrameRequest{Columns == 64 ? ~uint64_t{} : (uint64_t{1} << Columns) - 1, 0, Streams > 1};
    }

private:
    std::array<StreamABI, Streams> streams_{};
    std::array<ColumnABI, Columns> columns_{};
    ColumnABI structure_{};
    detail::HolderRef holder_{};
    FrameRequest request_{};

    // Derived when asked, once per frame: the runs of each stream in its
    // parent.
    mutable std::array<std::vector<uint32_t>, Streams> runs_{};
    mutable std::array<bool, Streams> runs_ready_{};
    // A stream's runs read alone (run(), head()) before they were derived:
    // the first by a pass that stops at it; the second derives them all.
    mutable std::array<bool, Streams> run_read_{};

    template <typename Fill>
    explicit Frame(FrameRequest request, Fill&& fill): request_(request)
    {
        FrameABI abi{std::span<StreamABI>(streams_), std::span<ColumnABI>(columns_), ColumnABI{}, nullptr};
        std::forward<Fill>(fill)(request, abi);
        structure_ = abi.structure;
        holder_ = detail::HolderRef(abi.holder);
    }

    static void check(bool cond, const char* what) {
        if (!cond) {
            terminate(what);
        }
    }

public:
    Frame() = default;

    // A frame `fill(request, abi)` fills: a chunk's export_frame, or a test's
    // own data.
    template <typename Fill>
        requires std::invocable<Fill&, FrameRequest, FrameABI&>
    static Frame make(FrameRequest request, Fill&& fill) {
        return Frame(request, std::forward<Fill>(fill));
    }

    FrameRequest request() const noexcept { return request_; }
    LWMemHolder* holder() const noexcept { return holder_.get(); }

    template <fixed_string N>
    const StreamABI& stream() const noexcept {
        return streams_[stream_idx<N>()];
    }

    const StreamABI& stream(size_t idx) const noexcept {
        return streams_[idx];
    }

    // The named column: DTSpan<DT> of a fixed-size datatype, DTColumn<DT>
    // of a variable-size one, SymbolSpan<A> of symbols. Terminates when it
    // was not asked for.
    template <fixed_string N>
    auto column() const {
        return column_at<column_idx<N>()>();
    }

    // The column `idx` of the schema (generic code's).
    template <size_t idx>
    auto column_at() const
    {
        static_assert(idx < Columns, "no column of this index in the frame's schema");
        constexpr FrameSubstreamSpec ss = Spec.substreams[Spec.columns[idx].substream];
        const ColumnABI& c = columns_[idx];

        if constexpr (ss.kind == SubstreamKind::symbols) {
            using SpanT = SymbolSpan<ss.alphabet>;
            check(c.kind == ColumnKind::symbols, "a frame's column of symbols was not exported");
            return SpanT(holder_.get(), Span<const typename SpanT::CodeUnitT>(
                static_cast<const typename SpanT::CodeUnitT*>(c.data), c.units), c.size);
        }
        else {
            using DT = [: ss.datatype :];
            return column_of<DT>(c, holder_.get());
        }
    }

    // The structure column: a symbol per entry of every stream, a parent's
    // before its run.
    SymbolSpan<StructureAlphabet> structure() const
    {
        using SpanT = SymbolSpan<StructureAlphabet>;
        check(structure_.kind == ColumnKind::symbols, "a frame's structure column was not exported");
        return SpanT(holder_.get(), Span<const typename SpanT::CodeUnitT>(
            static_cast<const typename SpanT::CodeUnitT*>(structure_.data), structure_.units), structure_.size);
    }

    // The runs of the named stream in its parent: parent's size + 1 offsets
    // into the stream's entries of the frame. runs[0] is the head (entries of
    // the last parent of a frame before), runs[i]..runs[i + 1] the run of
    // the parent's i-th entry of the frame; the last one may go on in the
    // heads of the frames after.
    template <fixed_string N>
    std::span<const uint32_t> runs() const MEMORIA_LIFETIMEBOUND {
        return runs_at<stream_idx<N>()>();
    }

    template <size_t child>
    std::span<const uint32_t> runs_at() const MEMORIA_LIFETIMEBOUND
    {
        static_assert(child < Streams, "no stream of this index in the frame's schema");
        constexpr int parent = Spec.streams[child].parent;
        static_assert(parent >= 0, "runs() of the root stream, which has no parent");

        if (!runs_ready_[child]) {
            derive_runs(child, static_cast<size_t>(parent));
        }
        return std::span<const uint32_t>(runs_[child]);
    }

    // One parent's run, {runs[entry], runs[entry + 1]} of runs_at(), entry <
    // the parent's size. The first run or head read of a frame's stream
    // is a pass over the structure's runs that stops at the run's end (a
    // point read does not derive the runs of the whole frame); a second one
    // derives them (a scan reads the runs of a frame one by one).
    template <fixed_string N>
    std::pair<uint32_t, uint32_t> run(size_t entry) const {
        return run_at<stream_idx<N>()>(entry);
    }

    template <size_t child>
    std::pair<uint32_t, uint32_t> run_at(size_t entry) const
    {
        static_assert(child < Streams, "no stream of this index in the frame's schema");
        constexpr int parent = Spec.streams[child].parent;
        static_assert(parent >= 0, "run() of the root stream, which has no parent");

        if (std::exchange(run_read_[child], true) && !runs_ready_[child]) {
            derive_runs(child, static_cast<size_t>(parent));
        }
        if (runs_ready_[child]) {
            return {runs_[child][entry], runs_[child][entry + 1]};
        }
        uint32_t bounds[2];
        entries_before(child, static_cast<size_t>(parent), entry, bounds);
        return {bounds[0], bounds[1]};
    }

    // The head, runs_at()[0]: the named stream's entries before its parent's
    // first entry of the frame.
    template <fixed_string N>
    uint32_t head() const {
        return head_at<stream_idx<N>()>();
    }

    template <size_t child>
    uint32_t head_at() const
    {
        static_assert(child < Streams, "no stream of this index in the frame's schema");
        constexpr int parent = Spec.streams[child].parent;
        static_assert(parent >= 0, "head() of the root stream, which has no parent");

        if (std::exchange(run_read_[child], true) && !runs_ready_[child]) {
            derive_runs(child, static_cast<size_t>(parent));
        }
        if (runs_ready_[child]) {
            return runs_[child][0];
        }
        uint32_t bounds[1];
        entries_before(child, static_cast<size_t>(parent), 0, bounds);
        return bounds[0];
    }

    // The child's entries before the parent's entries `first` and `last`
    // (first <= last <= the parent's size; of the parent's size, the child's
    // entries of the frame): where the runs of the parent's entries
    // [first, last) start and end. One pass over the structure's runs, to
    // the last one asked for, deriving nothing: a copy of a range of entries
    // with their runs (a batch source's) asks it once per range.
    template <size_t child>
    std::pair<uint32_t, uint32_t> runs_span_at(size_t first, size_t last) const
    {
        static_assert(child < Streams, "no stream of this index in the frame's schema");
        constexpr int parent = Spec.streams[child].parent;
        static_assert(parent >= 0, "runs_span_at() of the root stream, which has no parent");

        if (runs_ready_[child]) {
            return {runs_[child][first], runs_[child][last]};
        }
        // To the frame's end: the child's entries of the frame, and the
        // scan stops at `first`. A copy of a source takes its frames whole
        // mostly, and the scan went over all of the structure for the end
        // (docs/packed-performance.md, 5.22).
        if (last == streams_[static_cast<size_t>(parent)].size) {
            const size_t at[1]{first};
            uint32_t out[1];
            entries_before_each(child, static_cast<size_t>(parent), at, out);
#ifndef NDEBUG
            uint32_t all[1];
            const size_t end[1]{last};
            entries_before_each(child, static_cast<size_t>(parent), end, all);
            check(all[0] == streams_[child].size, "a frame's structure does not hold its child stream's entries");
#endif
            return {out[0], streams_[child].size};
        }
        const size_t at[2]{first, last};
        uint32_t out[2];
        entries_before_each(child, static_cast<size_t>(parent), at, out);
        return {out[0], out[1]};
    }

    // Entries after the frame that belong to the run of the named stream's
    // last parent of the frame. Terminates when it was not asked for.
    template <fixed_string N>
    uint64_t tail() const {
        return tail_at<stream_idx<N>()>();
    }

    template <size_t idx>
    uint64_t tail_at() const
    {
        check(request_.tail(idx), "a frame's tail was not asked for");
        return streams_[idx].tail;
    }

private:
    void derive_runs(size_t child, size_t parent) const
    {
        auto& out = runs_[child];
        out.clear();
        out.reserve(streams_[parent].size + 1);
        uint32_t entries = 0;
        for (const auto& run: structure().runs()) {
            if (run.uniform()) {
                const size_t s = run.symbol();
                if (s == parent) {
                    out.insert(out.end(), run.length, entries);
                }
                else if (s == child) {
                    entries += static_cast<uint32_t>(run.length);
                }
            }
            else {
                // A parent's offset: the child's entries before it, by the
                // run's select and rank, not symbol by symbol.
                const uint64_t parents = run.count(static_cast<uint8_t>(parent));
                for (uint64_t k = 0; k < parents; k++) {
                    const uint64_t at = run.select(k, static_cast<uint8_t>(parent));
                    out.push_back(entries + static_cast<uint32_t>(run.count(static_cast<uint8_t>(child), at)));
                }
                entries += static_cast<uint32_t>(run.count(static_cast<uint8_t>(child)));
            }
        }
        out.push_back(entries);
        runs_ready_[child] = true;
    }

    // The child's entries before each of the parent's entries `at` (in
    // order) into `out`; the child's entries of the frame for a parent's
    // entry past the frame's. One pass over the structure's runs.
    template <size_t N>
    void entries_before_each(size_t child, size_t parent, const size_t (&at)[N], uint32_t (&out)[N]) const
    {
        const auto p = static_cast<uint8_t>(parent);
        const auto c = static_cast<uint8_t>(child);
        uint64_t parents = 0;
        uint64_t entries = 0;
        size_t found = 0;
        for (const auto& run: structure().runs()) {
            const uint64_t here = run.count(p);
            while (found < N && at[found] < parents + here) {
                const uint64_t pos = run.select(at[found] - parents, p);
                out[found++] = static_cast<uint32_t>(entries + run.count(c, pos));
            }
            if (found == N) {
                return;
            }
            parents += here;
            entries += run.count(c);
        }
        for (; found < N; found++) {
            out[found] = static_cast<uint32_t>(entries);
        }
    }

    // The child's entries before the parent's entries first, first + 1, ...
    // (N of them) into `out`; the child's entries of the frame for a parent's
    // entry past the frame's. One pass over the structure's runs, to the
    // last one asked for.
    template <size_t N>
    void entries_before(size_t child, size_t parent, size_t first, uint32_t (&out)[N]) const
    {
        const auto p = static_cast<uint8_t>(parent);
        const auto c = static_cast<uint8_t>(child);
        uint64_t parents = 0;
        uint64_t entries = 0;
        size_t found = 0;
        for (const auto& run: structure().runs()) {
            const uint64_t here = run.count(p);
            while (found < N && first + found < parents + here) {
                const uint64_t at = run.select(first + found - parents, p);
                out[found++] = static_cast<uint32_t>(entries + run.count(c, at));
            }
            if (found == N) {
                return;
            }
            parents += here;
            entries += run.count(c);
        }
        for (; found < N; found++) {
            out[found] = static_cast<uint32_t>(entries);
        }
    }
};

}
