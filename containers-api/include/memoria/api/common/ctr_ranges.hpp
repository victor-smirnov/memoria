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

// L3 of the containers' API (docs/ctr-api-design.md, sections 5, 6 and 11):
// concepts of containers, a cursor, ranges, and the operations derived from
// the virtual functions of L0.
//
// As in Hana, a concept has a minimal complete definition (functions of
// ICtrApi), laws (tests/unit/ctr_laws_test.cpp checks them on every
// container), and operations derived from it, here, as function objects in
// memoria::ctr that work on every model:
//
//   Sized       size()                     empty
//   Chunked     seek_entry(pos), chunks    cursor, entries, chunks, at, front, back
//               that export frames
//   Searchable  find(key): the first entry lower_bound, upper_bound, contains, get,
//               whose key is not less      key_range
//   Removable   remove(from, to)           clear, erase
//
// A container is passed as itself or as the pointer the store gives
// (CtrSharedPtr<ICtrApi<...>>).
//
// What a container's entries are comes from the schema of its frames
// (frame_spec, api/common/frame.hpp; section 11), not from its chunks: the
// root stream's columns are an entry (one: the key; two: a map's key and
// value); a stream in runs of the root is a run of values per entry (a
// multimap's).
//
// Cursor<C>: a position in a container, as a value: copies are cheap (the
// chunk and its frame are reference-counted), moving along a leaf allocates
// nothing. entries(c, from, to) is a forward, sized, common, borrowed view
// of the entries [from, to): of a map, std::pair<DTRef<K>, DTRef<V>> (its
// value type the pair of owned values, so ranges::to<std::map<...>>() copies
// it); of a set or a vector, DTRef<K>; of a multimap, std::pair<DTRef<K>,
// RunRange<...>> (its value type the key and a std::vector of the values).
// chunks(c, from, to) is the fast path of linear reads: the same entries as
// columns, one per leaf (of a multimap, its keys).
//
// Errors are the virtual functions' (thrown, docs/error-model.md: the
// containers' API throws today); the ranges add none.

#include <memoria/api/common/ctr_api.hpp>
#include <memoria/api/common/dt_input.hpp>
#include <memoria/api/common/frame.hpp>
#include <memoria/core/datatypes/dt_column.hpp>
#include <memoria/core/datatypes/dt_span.hpp>
#include <memoria/core/datatypes/dt_values.hpp>
#include <memoria/core/tools/optional.hpp>

#include <algorithm>
#include <array>
#include <compare>
#include <concepts>
#include <cstddef>
#include <generator>
#include <iterator>
#include <memory>
#include <ranges>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

namespace memoria::ctr {

// ---------------------------------------------------------------------------
// Containers.

namespace detail {

// The container a value or a pointer refers to.
template <typename C>
constexpr decltype(auto) ctr_of(C&& c) noexcept
{
    if constexpr (requires { c.size(); }) {
        return std::forward<C>(c);
    }
    else {
        return *c;
    }
}

template <typename C>
using CtrT = std::remove_cvref_t<decltype(ctr_of(std::declval<C&>()))>;

// A container that may be changed: not a const one, as a read-only
// snapshot gives (docs/ctr-api-design.md, section 9). Mutations require
// it, so a mutation of a read-only container is a compile error.
template <typename C>
concept Writable = !std::is_const_v<std::remove_reference_t<decltype(ctr_of(std::declval<C&>()))>>;

template <typename Name, typename Profile>
Name name_of(const ICtrApi<Name, Profile>*);

template <typename Name, typename Profile>
Profile profile_of(const ICtrApi<Name, Profile>*);

template <typename C>
concept CtrInterface = requires { detail::name_of(static_cast<const C*>(nullptr)); };

}

// The container type's name (Map<K, V>, ...) and API profile, of its
// interface.
template <typename C>
using CtrNameT = decltype(detail::name_of(static_cast<const C*>(nullptr)));

template <typename C>
using CtrProfileT = decltype(detail::profile_of(static_cast<const C*>(nullptr)));

template <typename C>
concept Sized = requires(const C& c) {
    { c.size() } -> std::integral;
};

// A container whose leaves its chunks export as frames of its schema.
template <typename C>
concept Chunked = Sized<C> && detail::CtrInterface<C> &&
    requires(const C& c, FrameRequest r, FrameABI& abi) {
        c.seek_entry(0)->export_frame(r, abi);
        { c.seek_entry(0)->next_chunk() } -> std::convertible_to<decltype(c.seek_entry(0))>;
        { c.seek_entry(0)->entry_offset_in_chunk() } -> std::convertible_to<size_t>;
        { c.seek_entry(0)->chunk_offset() } -> std::convertible_to<decltype(c.size())>;
        { c.seek_entry(0)->is_before_start() } -> std::same_as<bool>;
        requires HasFrameSpec<CtrNameT<C>>;
    };

template <Chunked C>
using CtrChunkPtrT = decltype(std::declval<const C&>().seek_entry(0));

template <Chunked C>
using CtrFrameT = Frame<CtrNameT<C>>;

namespace detail {

template <typename Name>
consteval size_t stream_columns(size_t stream)
{
    size_t n = 0;
    for (const auto& c: frame_spec<Name>.columns) {
        n += frame_spec<Name>.substreams[c.substream].stream == static_cast<int>(stream);
    }
    return n;
}

// The schema's column `idx` of the stream (columns of a stream are
// consecutive, in the schema's order).
template <typename Name>
consteval size_t first_column(size_t stream) {
    const auto& spec = frame_spec<Name>;
    return static_cast<size_t>(spec.substreams[spec.streams[stream].first_substream].first_column);
}

template <typename Name>
consteval std::meta::info column_datatype(size_t column) {
    const auto& spec = frame_spec<Name>;
    return spec.substreams[spec.columns[column].substream].datatype;
}

// The shapes L3 knows: a stream of entries; or one in runs of another.
template <typename Name>
consteval bool known_shape() {
    const auto& spec = frame_spec<Name>;
    return spec.streams.size() == 1 || (spec.streams.size() == 2 && spec.streams[1].parent == 0);
}

template <typename Name>
constexpr size_t RootColumns = stream_columns<Name>(0);

}

// A container whose entries have runs of values: a stream in runs of the
// root (a multimap).
template <typename C>
concept Grouped = Chunked<C> && CtrFrameT<C>::Streams == 2;

// A container whose entries are a key and a value: a map.
template <typename C>
concept Paired = Chunked<C> && !Grouped<C> && detail::RootColumns<CtrNameT<C>> == 2;

// The datatypes: of the key (the first column), of a map's value, of a
// multimap's values.
template <Chunked C>
using CtrKeyT = [: detail::column_datatype<CtrNameT<C>>(0) :];

template <Paired C>
using CtrValueT = [: detail::column_datatype<CtrNameT<C>>(1) :];

template <Grouped C>
using CtrRunValueT = [: detail::column_datatype<CtrNameT<C>>(detail::first_column<CtrNameT<C>>(1)) :];

// A key the container's API profile takes (ValueFor, dt_input.hpp).
template <typename K, typename C>
concept KeyFor = Chunked<C> && ValueFor<K, CtrKeyT<C>, CtrProfileT<C>>;

template <typename C>
concept Searchable = Chunked<C> && requires(const C& c, const DTViewT<CtrKeyT<C>>& k) {
    { c.find(k) } -> std::same_as<decltype(c.seek_entry(0))>;
    { c.find(k)->is_found(k) } -> std::same_as<bool>;
};

template <typename C>
concept Removable = Sized<C> && requires(C& c, decltype(std::declval<const C&>().size()) n) {
    c.remove(n, n);
};

namespace detail {

// A frame shared by the cursors and runs that read its leaf: counted, not
// atomically. As chunks, frames are of the thread that reads them (an
// atomic count was most of what an entry cost, frames_bench).
template <typename FrameT>
class SharedFrame {
    struct Box {
        FrameT frame;
        size_t refs;
    };
    Box* box_{};

    void unref() noexcept {
        if (box_ && --box_->refs == 0) {
            delete box_;
        }
    }

public:
    SharedFrame() noexcept = default;
    explicit SharedFrame(FrameT&& frame): box_(new Box{std::move(frame), 1}) {}

    SharedFrame(const SharedFrame& other) noexcept: box_(other.box_) {
        if (box_) {
            ++box_->refs;
        }
    }
    SharedFrame(SharedFrame&& other) noexcept: box_(std::exchange(other.box_, nullptr)) {}
    ~SharedFrame() noexcept { unref(); }

    SharedFrame& operator=(SharedFrame other) noexcept {
        std::swap(box_, other.box_);
        return *this;
    }

    void reset() noexcept {
        unref();
        box_ = nullptr;
    }

    const FrameT* get() const noexcept { return box_ ? &box_->frame : nullptr; }
    const FrameT& operator*() const noexcept { return box_->frame; }
    const FrameT* operator->() const noexcept { return &box_->frame; }
    explicit operator bool() const noexcept { return box_ != nullptr; }

    friend bool operator==(const SharedFrame& a, const SharedFrame& b) noexcept { return a.box_ == b.box_; }
};

template <typename C>
using FramePtr = SharedFrame<CtrFrameT<C>>;

// A chunk's leaf as a frame.
template <typename C>
FramePtr<C> load_frame(const CtrChunkPtrT<C>& chunk, FrameRequest request)
{
    using FrameT = CtrFrameT<C>;
    return FramePtr<C>(FrameT::make(request, [&](FrameRequest r, FrameABI& abi) {
        chunk->export_frame(r, abi);
    }));
}

template <typename C>
using ColumnOf = decltype(std::declval<const CtrFrameT<C>&>().template column_at<0>());

}

// ---------------------------------------------------------------------------
// Runs of values (multimaps).

// The values of one entry: from its frame, then the heads of the frames
// after it, until a frame with entries of the root. A forward, sized,
// borrowed view of DTRef<V>; spans() gives it a column at a time. Converts
// to the owned values (a std::vector of DTValue<V>), the value type of a
// multimap's entries.
template <Grouped C>
class RunRange: public std::ranges::view_interface<RunRange<C>> {
    using FrameT = CtrFrameT<C>;
    using FramePtr = detail::FramePtr<C>;
    using ChunkPtr = CtrChunkPtrT<C>;
    using ValueDT = CtrRunValueT<C>;
    static constexpr size_t ValueColumn = detail::first_column<CtrNameT<C>>(1);
    using Column = decltype(std::declval<const FrameT&>().template column_at<ValueColumn>());

    ChunkPtr chunk_{};
    FramePtr frame_{};
    size_t entry_{};
    mutable Optional<size_t> size_{};

    // A piece of the run: values [from, to) of a frame's column; `more`, the
    // run goes on in the next frames.
    struct Piece {
        ChunkPtr chunk;
        FramePtr frame;
        Column column;
        uint32_t from{}, to{};
        bool more{};

        // The next frame's head, if the run goes on; false at its end.
        bool next()
        {
            while (more) {
                chunk = chunk->next_chunk();
                if (!chunk) {
                    more = false;
                    break;
                }
                frame = detail::load_frame<C>(chunk, FrameT::request_all().without_prefixes());
                column = frame->template column_at<ValueColumn>();
                from = 0;
                to = frame->template head_at<1>();
                more = frame->stream(0).size == 0;    // a frame of no entries: all head
                if (from < to) {
                    return true;
                }
            }
            return false;
        }
    };

    Piece first() const
    {
        if (!frame_) {
            return Piece{};
        }
        const auto [from, to] = frame_->template run_at<1>(entry_);
        Piece p{chunk_, frame_, frame_->template column_at<ValueColumn>(),
                from, to, entry_ + 1 == frame_->stream(0).size};
        if (p.from == p.to) {
            p.next();
        }
        return p;
    }

public:
    class iterator {
        Piece piece_{};
        bool done_{true};

    public:
        using iterator_concept = std::forward_iterator_tag;
        using difference_type  = std::ptrdiff_t;
        using value_type = DTValue<ValueDT>;

        iterator() = default;
        explicit iterator(Piece piece): piece_(std::move(piece)), done_(piece_.from == piece_.to) {}

        DTRef<ValueDT> operator*() const {
            return piece_.column[piece_.from];
        }

        iterator& operator++() {
            if (++piece_.from == piece_.to && !piece_.next()) {
                done_ = true;
            }
            return *this;
        }

        iterator operator++(int) {
            auto tmp = *this;
            ++*this;
            return tmp;
        }

        friend bool operator==(const iterator& a, const iterator& b) noexcept {
            if (a.done_ || b.done_) {
                return a.done_ == b.done_;
            }
            return a.piece_.frame == b.piece_.frame && a.piece_.from == b.piece_.from;
        }
    };

    RunRange() = default;

    // The run of the frame's root entry `entry`.
    RunRange(ChunkPtr chunk, FramePtr frame, size_t entry):
        chunk_(std::move(chunk)), frame_(std::move(frame)), entry_(entry) {}

    iterator begin() const { return iterator(first()); }
    iterator end() const { return iterator(); }

    // The values in the frame, and, of its last entry, the tail after it
    // (one ride, asked for once).
    size_t size() const
    {
        if (!size_) {
            if (!frame_) {
                size_ = 0;
            }
            else {
                const auto [from, to] = frame_->template run_at<1>(entry_);
                size_t n = to - from;
                if (entry_ + 1 == frame_->stream(0).size) {
                    const auto tail = detail::load_frame<C>(chunk_, FrameRequest{0, uint32_t{1} << 1, true}.without_prefixes());
                    n += tail->template tail_at<1>();
                }
                size_ = n;
            }
        }
        return *size_;
    }

    bool empty() const {
        return begin() == end();
    }

    // The values a column at a time: the frames' parts of the run.
    std::generator<Column> spans() const
    {
        Piece p = first();
        if (p.from == p.to) {
            co_return;
        }
        do {
            co_yield p.column.subspan(p.from, p.to - p.from);
        }
        while (p.next());
    }

    operator std::vector<DTValue<ValueDT>>() const {
        std::vector<DTValue<ValueDT>> out;
        for (auto v: *this) {
            out.emplace_back(v);
        }
        return out;
    }
};

// ---------------------------------------------------------------------------
// Cursor.

enum class CursorState {
    before_start, at, after_end
};

template <Chunked C>
class Cursor {
public:
    using ChunkPtr = CtrChunkPtrT<C>;
    using FrameT   = CtrFrameT<C>;
    using SizeT    = decltype(std::declval<const C&>().size());
    using KeyDT    = CtrKeyT<C>;

    static_assert(detail::known_shape<CtrNameT<C>>(),
                  "L3 reads frames of one stream, or of a stream in runs of another");

private:
    using FramePtr = detail::FramePtr<C>;
    static constexpr size_t RootColumns = detail::RootColumns<CtrNameT<C>>;

    template <size_t... Is>
    static auto columns_of(const FrameT& f, std::index_sequence<Is...>) {
        return std::make_tuple(f.template column_at<Is>()...);
    }
    using Columns = decltype(columns_of(std::declval<const FrameT&>(), std::make_index_sequence<RootColumns>{}));

    ChunkPtr chunk_{};
    FramePtr frame_{};
    Columns columns_{};
    size_t idx_{};
    size_t size_{};
    CursorState state_{CursorState::after_end};

    // After the end: the last leaf the cursor saw and its entries, whose end
    // is the cursor's position (none: the position is 0).
    ChunkPtr end_chunk_{};
    size_t end_size_{};

    // The chunk's leaf, at its entry idx; an entry past the leaf's entries
    // is the first of the next leaf with entries (find() of a key above a
    // leaf's gives one; a multimap's leaf may have no keys), or the end.
    // Frames without the prefixes: the position is derived on demand
    // (position(); docs/ctr-api-design.md, section 6).
    void load(ChunkPtr chunk, size_t idx)
    {
        // The leaf whose end is the end, if no leaf with entries follows.
        ChunkPtr end_chunk;
        size_t end_size = 0;
        if (state_ == CursorState::at) {
            end_chunk = std::move(chunk_);
            end_size = size_;
        }
        else if (state_ == CursorState::after_end) {
            end_chunk = std::move(end_chunk_);
            end_size = end_size_;
        }
        end_chunk_ = ChunkPtr{};
        end_size_ = 0;

        while (true) {
            chunk_ = std::move(chunk);
            frame_.reset();
            columns_ = Columns{};
            idx_ = 0;
            size_ = 0;
            if (!chunk_) {
                end_chunk_ = std::move(end_chunk);
                end_size_ = end_size;
                state_ = CursorState::after_end;
                return;
            }
            if (chunk_->is_before_start()) {
                state_ = CursorState::before_start;
                return;
            }
            frame_ = detail::load_frame<C>(chunk_, FrameT::request_all().without_prefixes());
            size_ = frame_->stream(0).size;
            if (idx < size_) {
                columns_ = columns_of(*frame_, std::make_index_sequence<RootColumns>{});
                idx_ = idx;
                state_ = CursorState::at;
                return;
            }
            end_chunk = chunk_;
            end_size = size_;
            chunk = chunk_->next_chunk_with_entries();
            idx = 0;
        }
    }

public:
    Cursor() noexcept = default;

    // At the chunk's entry.
    explicit Cursor(ChunkPtr chunk) {
        const size_t idx = chunk ? static_cast<size_t>(chunk->entry_offset_in_chunk()) : 0;
        load(std::move(chunk), idx);
    }

    CursorState state() const noexcept { return state_; }
    explicit operator bool() const noexcept { return state_ == CursorState::at; }

    // In the container: of a cursor after the end, the size. Derived on
    // demand: a virtual call and, the first time for a leaf, a sum up its
    // path; a scan does not ask for it.
    SizeT position() const
    {
        switch (state_) {
            case CursorState::at:
                return static_cast<SizeT>(chunk_->chunk_offset()) + static_cast<SizeT>(idx_);
            case CursorState::after_end:
                return end_chunk_ ? static_cast<SizeT>(end_chunk_->chunk_offset()) + static_cast<SizeT>(end_size_)
                                  : SizeT{};
            default:
                return SizeT{};
        }
    }

    const ChunkPtr& chunk() const noexcept { return chunk_; }
    const FramePtr& frame() const noexcept { return frame_; }
    size_t index_in_chunk() const noexcept { return idx_; }

    auto key() const MEMORIA_LIFETIMEBOUND {
        return std::get<0>(columns_)[idx_];
    }

    auto value() const MEMORIA_LIFETIMEBOUND requires Paired<C> {
        return std::get<1>(columns_)[idx_];
    }

    // The run of values of the key: a multimap's.
    auto run() const MEMORIA_LIFETIMEBOUND requires Grouped<C> {
        return RunRange<C>(chunk_, frame_, idx_);
    }

    // The entry: a map's, a pair of refs; a multimap's, the key and its run;
    // a set's or a vector's, the key; of more columns, a tuple.
    auto entry() const MEMORIA_LIFETIMEBOUND
    {
        if constexpr (Grouped<C>) {
            return std::pair<decltype(key()), RunRange<C>>(key(), run());
        }
        else if constexpr (RootColumns == 1) {
            return key();
        }
        else if constexpr (RootColumns == 2) {
            return std::pair<decltype(key()), decltype(value())>(key(), value());
        }
        else {
            return std::apply([&](const auto&... cols) { return std::make_tuple(cols[idx_]...); }, columns_);
        }
    }

    // The keys of the leaf from here to its end.
    auto keys_rest() const MEMORIA_LIFETIMEBOUND {
        return std::get<0>(columns_).subspan(idx_);
    }

    auto values_rest() const MEMORIA_LIFETIMEBOUND requires Paired<C> {
        return std::get<1>(columns_).subspan(idx_);
    }

    size_t rest_in_chunk() const noexcept {
        return state_ == CursorState::at ? size_ - idx_ : 0;
    }

    // n entries on: within the leaf in place; across leaves, leaf by leaf.
    void advance(SizeT n = 1)
    {
        while (n > 0 && state_ == CursorState::at) {
            const size_t rest = size_ - idx_;
            if (static_cast<SizeT>(rest) > n) {
                idx_ += static_cast<size_t>(n);
                return;
            }
            n -= static_cast<SizeT>(rest);
            next_chunk();
        }
    }

    // To the first entry of the next leaf with entries: leaves of none (a
    // multimap's, filled by a run) are passed by the tree's sizes, not
    // visited (next_chunk_with_entries()).
    void next_chunk()
    {
        if (state_ != CursorState::at) {
            return;
        }
        load(chunk_->next_chunk_with_entries(), 0);
    }

    friend bool operator==(const Cursor& a, const Cursor& b) {
        return a.position() == b.position();
    }
};

namespace detail {

// An entry, owned (a range's value type), and a leaf's columns. Of more
// than two columns, the entry's tuple as it is (its elements own or are
// values: fixed-size data, symbols).
template <typename C>
struct EntryTypes {
    using Value = std::conditional_t<RootColumns<CtrNameT<C>> == 1, DTValue<CtrKeyT<C>>,
                                     decltype(std::declval<const Cursor<C>&>().entry())>;
    using Spans = decltype(std::declval<const Cursor<C>&>().keys_rest());
};

template <Paired C>
struct EntryTypes<C> {
    using Value = std::pair<DTValue<CtrKeyT<C>>, DTValue<CtrValueT<C>>>;
    using Spans = std::pair<decltype(std::declval<const Cursor<C>&>().keys_rest()),
                            decltype(std::declval<const Cursor<C>&>().values_rest())>;
};

template <Grouped C>
struct EntryTypes<C> {
    using Value = std::pair<DTValue<CtrKeyT<C>>, std::vector<DTValue<CtrRunValueT<C>>>>;
    using Spans = decltype(std::declval<const Cursor<C>&>().keys_rest());
};

}

// ---------------------------------------------------------------------------
// Ranges.

// The entries [from, from + count) after a cursor at `from`.
template <Chunked C>
class EntryRange: public std::ranges::view_interface<EntryRange<C>> {
    using CursorT = Cursor<C>;
    using SizeT = typename CursorT::SizeT;

    CursorT first_{};
    SizeT count_{};

public:
    class iterator {
        CursorT cursor_{};
        SizeT rest_{};

    public:
        using iterator_concept = std::forward_iterator_tag;
        using difference_type  = std::ptrdiff_t;
        using value_type = typename detail::EntryTypes<C>::Value;

        iterator() = default;
        iterator(CursorT cursor, SizeT rest): cursor_(std::move(cursor)), rest_(rest) {}

        auto operator*() const {
            return cursor_.entry();
        }

        iterator& operator++() {
            --rest_;
            if (rest_ > 0) {
                cursor_.advance();
            }
            return *this;
        }

        iterator operator++(int) {
            auto tmp = *this;
            ++*this;
            return tmp;
        }

        const CursorT& cursor() const noexcept { return cursor_; }

        // Iterators of one range: equal when as many entries are left.
        friend bool operator==(const iterator& a, const iterator& b) noexcept {
            return a.rest_ == b.rest_;
        }
    };

    EntryRange() = default;
    EntryRange(CursorT first, SizeT count): first_(std::move(first)), count_(first_ ? count : 0) {}

    iterator begin() const { return iterator(first_, count_); }
    iterator end() const { return iterator(CursorT(), 0); }

    size_t size() const noexcept { return static_cast<size_t>(count_); }
    bool empty() const noexcept { return count_ == 0; }
};

// The entries [from, from + count) as columns, one element per leaf: of a
// map, a pair of columns of keys and of values; else a column of keys.
template <Chunked C>
class ChunkRange: public std::ranges::view_interface<ChunkRange<C>> {
    using CursorT = Cursor<C>;
    using SizeT = typename CursorT::SizeT;

    CursorT first_{};
    SizeT count_{};

public:
    class iterator {
        CursorT cursor_{};
        SizeT rest_{};

        size_t take() const noexcept {
            const size_t in_chunk = cursor_.rest_in_chunk();
            return static_cast<SizeT>(in_chunk) < rest_ ? in_chunk : static_cast<size_t>(rest_);
        }

    public:
        using iterator_concept = std::forward_iterator_tag;
        using difference_type  = std::ptrdiff_t;
        using value_type = typename detail::EntryTypes<C>::Spans;

        iterator() = default;
        iterator(CursorT cursor, SizeT rest): cursor_(std::move(cursor)), rest_(rest) {}

        value_type operator*() const
        {
            const size_t n = take();
            if constexpr (Paired<C>) {
                return value_type(cursor_.keys_rest().subspan(0, n), cursor_.values_rest().subspan(0, n));
            }
            else {
                return cursor_.keys_rest().subspan(0, n);
            }
        }

        iterator& operator++() {
            rest_ -= static_cast<SizeT>(take());
            if (rest_ > 0) {
                cursor_.next_chunk();
            }
            return *this;
        }

        iterator operator++(int) {
            auto tmp = *this;
            ++*this;
            return tmp;
        }

        friend bool operator==(const iterator& a, const iterator& b) noexcept {
            return a.rest_ == b.rest_;
        }
    };

    ChunkRange() = default;
    ChunkRange(CursorT first, SizeT count): first_(std::move(first)), count_(first_ ? count : 0) {}

    iterator begin() const { return iterator(first_, count_); }
    iterator end() const { return iterator(CursorT(), 0); }
};

// ---------------------------------------------------------------------------
// Derived operations.

namespace detail {

template <typename C>
using SizeOf = decltype(std::declval<const C&>().size());

template <typename CtrT, typename K>
constexpr auto key_view(const K& key MEMORIA_LIFETIMEBOUND) noexcept {
    return dt_input<CtrKeyT<CtrT>, CtrProfileT<CtrT>>(key);
}

// [from, to) clamped to [0, size].
template <typename SizeT>
constexpr std::pair<SizeT, SizeT> clamp_range(SizeT from, SizeT to, SizeT size) noexcept {
    const SizeT f = std::min(from, size);
    return {f, std::clamp(to, f, size)};
}

}

struct empty_fn {
    template <typename C>
        requires Sized<detail::CtrT<C>>
    bool operator()(const C& c) const {
        return detail::ctr_of(c).size() == 0;
    }
};
inline constexpr empty_fn empty{};

// A cursor at the entry `pos`; at pos >= size, after the end.
struct cursor_fn {
    template <typename C>
        requires Chunked<detail::CtrT<C>>
    auto operator()(const C& c, detail::SizeOf<detail::CtrT<C>> pos = 0) const {
        using CtrT = detail::CtrT<C>;
        const auto& ctr = detail::ctr_of(c);
        const auto size = ctr.size();
        Cursor<CtrT> cur(ctr.seek_entry(pos < size ? pos : size));
        return cur;
    }
};
inline constexpr cursor_fn cursor{};

struct entries_fn {
    template <typename C>
        requires Chunked<detail::CtrT<C>>
    auto operator()(const C& c) const {
        return (*this)(c, 0, detail::ctr_of(c).size());
    }

    // [from, to), clamped to the container.
    template <typename C>
        requires Chunked<detail::CtrT<C>>
    auto operator()(const C& c, detail::SizeOf<detail::CtrT<C>> from, detail::SizeOf<detail::CtrT<C>> to) const {
        using CtrT = detail::CtrT<C>;
        const auto [f, t] = detail::clamp_range(from, to, detail::ctr_of(c).size());
        if (f == t) {
            return EntryRange<CtrT>();
        }
        return EntryRange<CtrT>(cursor(c, f), t - f);
    }
};
inline constexpr entries_fn entries{};

struct chunks_fn {
    template <typename C>
        requires Chunked<detail::CtrT<C>>
    auto operator()(const C& c) const {
        return (*this)(c, 0, detail::ctr_of(c).size());
    }

    template <typename C>
        requires Chunked<detail::CtrT<C>>
    auto operator()(const C& c, detail::SizeOf<detail::CtrT<C>> from, detail::SizeOf<detail::CtrT<C>> to) const {
        using CtrT = detail::CtrT<C>;
        const auto [f, t] = detail::clamp_range(from, to, detail::ctr_of(c).size());
        if (f == t) {
            return ChunkRange<CtrT>();
        }
        return ChunkRange<CtrT>(cursor(c, f), t - f);
    }
};
inline constexpr chunks_fn chunks{};

// The entry at `pos`, if there is one.
struct at_fn {
    template <typename C>
        requires Chunked<detail::CtrT<C>>
    auto operator()(const C& c, detail::SizeOf<detail::CtrT<C>> pos) const {
        auto cur = cursor(c, pos);
        using E = decltype(cur.entry());
        return cur ? Optional<E>(cur.entry()) : Optional<E>();
    }
};
inline constexpr at_fn at{};

struct front_fn {
    template <typename C>
        requires Chunked<detail::CtrT<C>>
    auto operator()(const C& c) const {
        return at(c, 0);
    }
};
inline constexpr front_fn front{};

struct back_fn {
    template <typename C>
        requires Chunked<detail::CtrT<C>>
    auto operator()(const C& c) const {
        const auto size = detail::ctr_of(c).size();
        return at(c, size ? size - 1 : size);
    }
};
inline constexpr back_fn back{};

// The first entry whose key is not less than `key`; after the end if none.
struct lower_bound_fn {
    template <typename C, typename K>
        requires Searchable<detail::CtrT<C>> && KeyFor<K, detail::CtrT<C>>
    auto operator()(const C& c, const K& key) const {
        using CtrT = detail::CtrT<C>;
        return Cursor<CtrT>(detail::ctr_of(c).find(detail::key_view<CtrT>(key)));
    }
};
inline constexpr lower_bound_fn lower_bound{};

// The first entry whose key is greater than `key` (keys are unique).
struct upper_bound_fn {
    template <typename C, typename K>
        requires Searchable<detail::CtrT<C>> && KeyFor<K, detail::CtrT<C>>
    auto operator()(const C& c, const K& key) const {
        auto cur = lower_bound(c, key);
        if (cur && cur.key() == detail::key_view<detail::CtrT<C>>(key)) {
            cur.advance();
        }
        return cur;
    }
};
inline constexpr upper_bound_fn upper_bound{};

namespace detail {

// Where find() stays in its leaf, its chunk answers a point read: is_found()
// is exact there. Past the leaf's entries (a key above a leaf's, a
// multimap's leaf of no keys) the read is a cursor's, which goes on to the
// next leaf with entries (docs/ctr-api-design.md, section 6).
// What get() gives: a map's value, a multimap's run, as the cursor's.
template <typename C>
consteval auto point_value() {
    if constexpr (Grouped<C>) {
        return std::type_identity<decltype(std::declval<const Cursor<C>&>().run())>{};
    }
    else {
        return std::type_identity<decltype(std::declval<const Cursor<C>&>().value())>{};
    }
}

template <typename Chunk>
bool in_leaf(const Chunk& chunk) {
    return chunk && !chunk->is_before_start() &&
           static_cast<size_t>(chunk->entry_offset_in_chunk()) < static_cast<size_t>(chunk->chunk_size());
}

}

struct contains_fn {
    template <typename C, typename K>
        requires Searchable<detail::CtrT<C>> && KeyFor<K, detail::CtrT<C>>
    bool operator()(const C& c, const K& key) const {
        using CtrT = detail::CtrT<C>;
        const auto kv = detail::key_view<CtrT>(key);
        auto chunk = detail::ctr_of(c).find(kv);
        if (detail::in_leaf(chunk)) {
            return chunk->is_found(kv);
        }
        auto cur = Cursor<CtrT>(std::move(chunk));
        return cur && cur.key() == kv;
    }
};
inline constexpr contains_fn contains{};

// The value of the key, if the map has it; of a multimap, its run of
// values (empty, when the key has none).
struct get_fn {
    template <typename C, typename K>
        requires Searchable<detail::CtrT<C>> && KeyFor<K, detail::CtrT<C>> &&
                 (Paired<detail::CtrT<C>> || Grouped<detail::CtrT<C>>)
    auto operator()(const C& c, const K& key) const {
        using CtrT = detail::CtrT<C>;
        using FrameT = CtrFrameT<CtrT>;
        using V = typename decltype(detail::point_value<CtrT>())::type;
        const auto kv = detail::key_view<CtrT>(key);
        auto chunk = detail::ctr_of(c).find(kv);

        // In the leaf: the chunk's index; a map's value from the chunk
        // (current_value(), where it is the cursor's type) or from a frame of
        // the value column alone, a multimap's run over a frame of its leaf.
        if (detail::in_leaf(chunk)) {
            if (!chunk->is_found(kv)) {
                return Optional<V>();
            }
            const size_t idx = static_cast<size_t>(chunk->entry_offset_in_chunk());
            if constexpr (Grouped<CtrT>) {
                auto frame = detail::load_frame<CtrT>(chunk, FrameT::request_all().without_prefixes());
                return Optional<V>(RunRange<CtrT>(std::move(chunk), std::move(frame), idx));
            }
            else if constexpr (requires { { chunk->current_value() } -> std::same_as<V>; }) {
                // The chunk's own: what the cursor's would be, no export.
                return Optional<V>(chunk->current_value());
            }
            else {
                const auto frame = FrameT::make(
                    FrameRequest{uint64_t{1} << 1, 0, false, false},
                    [&](FrameRequest r, FrameABI& abi) { chunk->export_frame(r, abi); });
                return Optional<V>(frame.template column_at<1>()[idx]);
            }
        }

        auto cur = Cursor<CtrT>(std::move(chunk));
        if (cur && cur.key() == kv) {
            if constexpr (Grouped<CtrT>) {
                return Optional<V>(cur.run());
            }
            else {
                return Optional<V>(cur.value());
            }
        }
        return Optional<V>();
    }
};
inline constexpr get_fn get{};

// The entries whose keys are in [from, to).
struct key_range_fn {
    template <typename C, typename K1, typename K2>
        requires Searchable<detail::CtrT<C>> && KeyFor<K1, detail::CtrT<C>> && KeyFor<K2, detail::CtrT<C>>
    auto operator()(const C& c, const K1& from, const K2& to) const {
        auto f = lower_bound(c, from).position();
        auto t = lower_bound(c, to).position();
        return entries(c, f, std::max(f, t));
    }
};
inline constexpr key_range_fn key_range{};

// Removes the entries [from, to), clamped.
struct erase_fn {
    template <typename C>
        requires Removable<detail::CtrT<C>> && detail::Writable<C>
    void operator()(C& c, detail::SizeOf<detail::CtrT<C>> from, detail::SizeOf<detail::CtrT<C>> to) const {
        auto& ctr = detail::ctr_of(c);
        const auto size = ctr.size();
        const auto [f, t] = detail::clamp_range(from, to, size);
        if (f == t) {
            return;
        }
        // A tail or a head: cut at one side of the tree, where the
        // container can (remove_from, remove_up_to).
        if constexpr (requires { ctr.remove_from(f); ctr.remove_up_to(t); }) {
            if (t == size && f > 0) {
                ctr.remove_from(f);
                return;
            }
            if (f == 0 && t < size) {
                ctr.remove_up_to(t);
                return;
            }
        }
        ctr.remove(f, t);
    }
};
inline constexpr erase_fn erase{};

struct clear_fn {
    template <typename C>
        requires Removable<detail::CtrT<C>> && detail::Writable<C>
    void operator()(C& c) const {
        erase(c, 0, detail::ctr_of(c).size());
    }
};
inline constexpr clear_fn clear{};

}

// The iterators own what they read (a cursor holds its chunk and frame),
// not the range: they outlive it.
template <typename C>
inline constexpr bool std::ranges::enable_borrowed_range<memoria::ctr::EntryRange<C>> = true;

template <typename C>
inline constexpr bool std::ranges::enable_borrowed_range<memoria::ctr::ChunkRange<C>> = true;

template <typename C>
inline constexpr bool std::ranges::enable_borrowed_range<memoria::ctr::RunRange<C>> = true;

// Of a run and its owned values, the owned values (the run converts to
// them): what a multimap's entries' value type takes.
template <typename C, typename V, template <typename> class TQ, template <typename> class UQ>
    requires std::same_as<V, std::vector<memoria::DTValue<memoria::ctr::CtrRunValueT<C>>>>
struct std::basic_common_reference<memoria::ctr::RunRange<C>, V, TQ, UQ> {
    using type = V;
};

template <typename C, typename V, template <typename> class TQ, template <typename> class UQ>
    requires std::same_as<V, std::vector<memoria::DTValue<memoria::ctr::CtrRunValueT<C>>>>
struct std::basic_common_reference<V, memoria::ctr::RunRange<C>, TQ, UQ> {
    using type = V;
};
