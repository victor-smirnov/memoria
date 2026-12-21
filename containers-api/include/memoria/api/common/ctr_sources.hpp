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

// L4 of the containers' API (docs/ctr-api-design.md, section 7): sources of
// entries, and the operations that put them into a container in batches.
//
// A source is any std::ranges::input_range of entries the container takes
// (SourceFor): of a map, tuple-likes (key, value); of a multimap,
// tuple-likes (key, a range of values); of a set or a vector, values; each
// element as the API profile takes it (ValueFor). So what the
// standard library makes is a source as it is:
//
//   a variable                  std::views::single(v)
//   an STL container            the container (by reference; moved in, owned)
//   a repetition, a sequence    std::views::repeat(v, n), std::views::iota(a, b)
//   a composition               std::views::concat, transform, take, filter, ...
//   a coroutine                 std::generator<T>
//
// and only what it does not make is here:
//
//   from_fn(fn)                 fn() -> Optional<T>, until it is empty
//   source(c, from, to)         a container's entries [from, to), copied by
//                               frames, as column slices (BatchSource)
//
// A BatchSource fills the container's input buffer itself: fill(buffer, n),
// about n entries, true when it has no more.
//
// Operations (a container or its pointer):
//
//   append(c, src), prepend(c, src)  at the end, at the start
//   insert(c, pos, src)              at a position (vectors)
//   upsert(c, src)                   entry by entry, in any order (keyed)
//   upsert_sorted(c, src)            a source sorted by key, in runs between
//                                    the container's keys (keyed; C7)
//   build(snapshot, Name(), id, src) a new container of the entries
//
// in batches of the API profile's batch_entries. A keyed container keeps
// its keys ordered and unique (L0, api/common/ordered_batch.hpp): a source
// whose keys are not strictly increasing beyond the container's is refused
// with INVALID_ARGUMENT. Whatever the source throws (its own error, or the
// refusal) leaves the container as it was: L0 removes the part of the batch
// it inserted.

#include <memoria/api/common/ctr_batch_input.hpp>
#include <memoria/api/common/ctr_ranges.hpp>
#include <memoria/api/common/dt_input.hpp>
#include <memoria/api/common/input_frame.hpp>
#include <memoria/core/error_adapters.hpp>
#include <memoria/core/tools/optional.hpp>

#include <cstddef>
#include <functional>
#include <memory>
#include <optional>
#include <generator>
#include <iterator>
#include <ranges>
#include <tuple>
#include <type_traits>
#include <utility>

namespace memoria::ctr {

// ---------------------------------------------------------------------------
// What a container takes.

template <typename C>
using CtrBufferT = typename C::CtrInputBuffer;

// A map's buffer: columns of keys and of values.
template <typename C>
concept KeyValueInput = !Grouped<C> && requires(CtrBufferT<C>& b) {
    b.keys();
    b.values();
};

// A multimap's buffer: keys, values and the structure stream (a key, then
// its run).
template <typename C>
concept GroupInput = Grouped<C> && requires(CtrBufferT<C>& b) {
    b.symbols();
    b.keys();
    b.values();
};

// Keys kept ordered and unique: a map, a set.
template <typename C>
concept Keyed = Searchable<C>;

namespace detail {

template <typename E>
concept Pair = requires { typename std::tuple_size<std::remove_cvref_t<E>>::type; } &&
               std::tuple_size_v<std::remove_cvref_t<E>> == 2;

template <typename C>
using ValueDT = CtrValueT<C>;

// The datatype of a multimap's values.
template <typename C>
using RunDT = CtrRunValueT<C>;

template <typename T>
struct IsRunRange: std::false_type {};

template <typename C>
struct IsRunRange<RunRange<C>>: std::true_type {};

// A range of values a multimap takes.
template <typename R, typename C>
concept RunFor = std::ranges::input_range<std::remove_cvref_t<R>> &&
    ValueFor<std::ranges::range_reference_t<std::remove_cvref_t<R>>, RunDT<C>, CtrProfileT<C>>;

}

// An entry the container takes: (key, value) of a map, a value of a set or
// a vector, as its API profile takes them.
template <typename E, typename C>
concept EntryFor = Chunked<C> && (
    (GroupInput<C> && detail::Pair<E> &&
        ValueFor<decltype(std::get<0>(std::declval<E>())), CtrKeyT<C>, CtrProfileT<C>> &&
        detail::RunFor<decltype(std::get<1>(std::declval<E>())), C>) ||
    (KeyValueInput<C> && detail::Pair<E> &&
        ValueFor<decltype(std::get<0>(std::declval<E>())), CtrKeyT<C>, CtrProfileT<C>> &&
        ValueFor<decltype(std::get<1>(std::declval<E>())), detail::ValueDT<C>, CtrProfileT<C>>) ||
    (!KeyValueInput<C> && !GroupInput<C> && ValueFor<E, CtrKeyT<C>, CtrProfileT<C>>)
);

template <typename R, typename C>
concept SourceFor = std::ranges::input_range<R> && EntryFor<std::ranges::range_reference_t<R>, C>;

template <typename S, typename Buffer>
concept BatchSource = requires(S& s, Buffer& b, size_t n) {
    { s.fill(b, n) } -> std::same_as<bool>;
};

// ---------------------------------------------------------------------------
// Sources.

namespace detail {

template <typename C, typename Buffer, typename E>
void put(Buffer& b, E&& e)
{
    using K = CtrKeyT<C>;
    using P = CtrProfileT<C>;
    if constexpr (GroupInput<C>) {
        // A key, then its run: the structure stream says which is which.
        b.symbols().append_run(0, 1);
        b.keys().append(dt_input<K, P>(std::get<0>(e)));
        const auto& run = std::get<1>(e);
        size_t n = 0;
        if constexpr (IsRunRange<std::remove_cvref_t<decltype(run)>>::value) {
            for (auto span: run.spans()) {
                b.values().append(span);
                n += span.size();
            }
        }
        else {
            for (auto&& v: run) {
                b.values().append(dt_input<RunDT<C>, P>(v));
                n++;
            }
        }
        if (n > 0) {
            b.symbols().append_run(1, n);
        }
    }
    else if constexpr (KeyValueInput<C>) {
        const auto& k = std::get<0>(e);
        const auto& v = std::get<1>(e);
        b.keys().append(dt_input<K, P>(k));
        b.values().append(dt_input<ValueDT<C>, P>(v));
    }
    else {
        b.append(dt_input<K, P>(e));
    }
}

}

// A range of entries as a batch source of the container C.
template <typename C, typename R>
    requires SourceFor<R, C>
class RangeSource {
    R& range_;
    // Not default-constructible, some (std::generator's): begun on the
    // first batch.
    std::optional<std::ranges::iterator_t<R>> it_;

public:
    explicit RangeSource(R& range): range_(range) {}

    bool fill(CtrBufferT<C>& b, size_t n)
    {
        if (!it_) {
            it_.emplace(std::ranges::begin(range_));
        }
        auto& it = *it_;
        const auto end = std::ranges::end(range_);
        for (size_t c = 0; c < n && it != end; c++, ++it) {
            detail::put<C>(b, *it);
        }
        return it == end;
    }
};

// fn() -> Optional<T>: the values it gives, until it gives none.
struct from_fn_fn {
    template <typename Fn>
        requires std::invocable<Fn&> &&
                 requires(std::invoke_result_t<Fn&> r) { r.has_value(); *r; }
    auto operator()(Fn fn) const
    {
        using T = std::remove_cvref_t<decltype(*std::declval<std::invoke_result_t<Fn&>>())>;
        return [](Fn fn) -> std::generator<T> {
            while (auto v = fn()) {
                co_yield std::move(*v);
            }
        }(std::move(fn));
    }
};
inline constexpr from_fn_fn from_fn{};

namespace detail {

// The columns of a frame's stream, [from, from + n), into an input frame.
template <size_t Stream, typename FrameT, typename In>
void copy_stream_columns(In& in, const FrameT& f, size_t from, size_t n)
{
    if (n == 0) {
        return;
    }
    template for (constexpr size_t c: std::define_static_array(std::views::iota(size_t{0}, FrameT::Columns))) {
        if constexpr (FrameT::Spec.substreams[FrameT::Spec.columns[c].substream].stream == static_cast<int>(Stream)) {
            in.template column_at<c>().append(f.template column_at<c>().subspan(from, n));
        }
    }
}

// The frame's root entries [idx, idx + n), with their runs (of a frame of
// two streams) as far as the frame has them: the columns as slices, the
// structure as a slice of the frame's.
template <typename FrameT, typename In>
void copy_frame_entries(In& in, const FrameT& f, size_t idx, size_t n)
{
    copy_stream_columns<0>(in, f, idx, n);
    if constexpr (FrameT::Streams == 2) {
        // The runs: from the first entry's to the end of the last's; the
        // structure between their first symbols.
        const auto [v0, v1] = f.template runs_span_at<1>(idx, idx + n);
        copy_stream_columns<1>(in, f, v0, v1 - v0);
        in.append_structure(f.structure().subspan(idx + v0, n + (v1 - v0)));
    }
}

// A frame's head (the run of an entry of a frame before), into an input
// frame.
template <typename FrameT, typename In>
void copy_frame_head(In& in, const FrameT& f)
{
    if constexpr (FrameT::Streams == 2) {
        const uint32_t head = f.template head_at<1>();
        if (head > 0) {
            copy_stream_columns<1>(in, f, 0, head);
            in.append_structure(f.structure().subspan(0, head));
        }
    }
}

}

// The entries [from, to) of a container, copied by its frames (F5.4): each
// column as slices of the frames' columns; with a stream in runs of the
// root (a multimap), the structure as slices of the frames' structure
// columns, as they are, and the run of a frame's last entry that goes on in
// the heads of the frames after it in the batch of its entry. The batch's
// input frame is the source frame's shape (InputFrame, F5.3).
template <typename SrcC>
class FrameSource {
    using FrameT = CtrFrameT<SrcC>;
    using SizeT = detail::SizeOf<SrcC>;
    static_assert(detail::known_shape<CtrNameT<SrcC>>(),
                  "a frame source of a schema of more than two streams, or of two not a root and its child");

    Cursor<SrcC> first_;
    SizeT rest_{};
    CtrChunkPtrT<SrcC> chunk_{};
    detail::FramePtr<SrcC> frame_{};
    size_t idx_{};
    bool started_{};
    const void* origin_{};

    // Past a frame's last entry: to the next frame with entries. Past an
    // entry taken, the heads of the frames between are the rest of its run
    // (`heads`); before the first entry taken, they are of an entry before.
    template <typename In>
    void settle(In& in, bool heads = true)
    {
        while (frame_ && idx_ == frame_->stream(0).size) {
            chunk_ = chunk_->next_chunk();
            if (!chunk_) {
                frame_.reset();
                return;
            }
            frame_ = detail::load_frame<SrcC>(chunk_, FrameT::request_all());
            idx_ = 0;
            if (heads) {
                detail::copy_frame_head(in, *frame_);
            }
        }
    }

public:
    using SourceCtr = SrcC;

    FrameSource(Cursor<SrcC> first, SizeT count, const void* origin):
        first_(std::move(first)), rest_(first_ ? count : 0), origin_(origin) {}

    // Whether the entries are of the container `target` (they would borrow
    // the leaves a batch into it changes).
    bool borrows(const void* target) const noexcept { return target == origin_; }

    template <typename Buffer>
    bool fill(Buffer& b, size_t n)
    {
        InputFrame<SrcC> in(b);
        if (!started_) {
            started_ = true;
            chunk_ = first_.chunk();
            frame_ = first_.frame();
            idx_ = first_.index_in_chunk();
            first_ = Cursor<SrcC>();
            settle(in, false);
        }

        size_t added = 0;
        while (rest_ > 0 && added < n && frame_)
        {
            const size_t size = frame_->stream(0).size;
            const size_t take = std::min({size - idx_, static_cast<size_t>(rest_), n - added});
            detail::copy_frame_entries(in, *frame_, idx_, take);

            idx_ += take;
            rest_ -= static_cast<SizeT>(take);
            added += take;
            // A frame of one stream: nothing to carry, the next frame when
            // there are entries to take; of two, the last entry's run goes
            // on in the heads after it.
            if (rest_ > 0 || FrameT::Streams == 2) {
                settle(in);
            }
        }
        return rest_ == 0 || !frame_;
    }
};

// A container's entries [from, to) as a source.
struct source_fn {
    template <typename C>
        requires Chunked<detail::CtrT<C>>
    auto operator()(const C& c, detail::SizeOf<detail::CtrT<C>> from, detail::SizeOf<detail::CtrT<C>> to) const {
        using CtrT = detail::CtrT<C>;
        const auto [f, t] = detail::clamp_range(from, to, detail::ctr_of(c).size());
        return FrameSource<CtrT>(cursor(c, f), t - f, &detail::ctr_of(c));
    }

    template <typename C>
        requires Chunked<detail::CtrT<C>>
    auto operator()(const C& c) const {
        return (*this)(c, 0, detail::ctr_of(c).size());
    }
};
inline constexpr source_fn source{};

namespace detail {

template <typename T>
struct IsChunkSource: std::false_type {};

template <typename C>
struct IsChunkSource<FrameSource<C>>: std::true_type {};

// A chunk source into a container of the same datatypes.
template <typename Src, typename C>
concept SameEntries = Chunked<Src> && Chunked<C> && std::same_as<CtrKeyT<Src>, CtrKeyT<C>> && (
    (Paired<Src> && Paired<C> && std::same_as<CtrValueT<Src>, CtrValueT<C>>) ||
    (Grouped<Src> && Grouped<C> && std::same_as<CtrRunValueT<Src>, CtrRunValueT<C>>) ||
    (!Paired<Src> && !Paired<C> && !Grouped<Src> && !Grouped<C>)
);

template <typename S, typename C>
concept ChunkSourceFor = IsChunkSource<std::remove_cvref_t<S>>::value &&
    SameEntries<typename std::remove_cvref_t<S>::SourceCtr, C>;

template <typename S, typename C>
concept AnySourceFor = SourceFor<S, C> || ChunkSourceFor<S, C>;

// Runs `insert(producer)` with a producer that fills batches from `src`.
template <typename CtrT, typename S, typename Insert>
void put_batches(const CtrT& target, S& src, Insert&& insert)
{
    using Buffer = CtrBufferT<CtrT>;
    const size_t n = profiles::api_batch_entries<CtrProfileT<CtrT>>;

    if constexpr (ChunkSourceFor<S, CtrT>) {
        // Its chunks borrow the leaves the batch would change.
        if (src.borrows(static_cast<const void*>(&target))) {
            throw_error(make_error(ErrorCode::INVALID_ARGUMENT,
                "a container's entries into the container itself: copy them first (ctr::clone)"));
        }
        CtrBatchInputFn<Buffer> producer = [&](Buffer& b) { return src.fill(b, n); };
        insert(std::move(producer));
    }
    else {
        RangeSource<CtrT, S> range_source(src);
        CtrBatchInputFn<Buffer> producer = [&](Buffer& b) { return range_source.fill(b, n); };
        insert(std::move(producer));
    }
}

}

// ---------------------------------------------------------------------------
// Operations.

struct append_fn {
    template <typename C, typename S>
        requires detail::AnySourceFor<std::remove_reference_t<S>, detail::CtrT<C>> && detail::Writable<C>
    void operator()(C& c, S&& src) const {
        using CtrT = detail::CtrT<C>;
        auto& ctr = detail::ctr_of(c);
        detail::put_batches<CtrT>(ctr, src, [&](auto producer) { ctr.append(std::move(producer)); });
    }
};
inline constexpr append_fn append{};

struct prepend_fn {
    template <typename C, typename S>
        requires detail::AnySourceFor<std::remove_reference_t<S>, detail::CtrT<C>> && detail::Writable<C>
    void operator()(C& c, S&& src) const {
        using CtrT = detail::CtrT<C>;
        auto& ctr = detail::ctr_of(c);
        detail::put_batches<CtrT>(ctr, src, [&](auto producer) { ctr.prepend(std::move(producer)); });
    }
};
inline constexpr prepend_fn prepend{};

// At a position: of a container without keys (a vector).
struct insert_fn {
    template <typename C, typename S>
        requires detail::AnySourceFor<std::remove_reference_t<S>, detail::CtrT<C>> && (!Keyed<detail::CtrT<C>>) &&
                 detail::Writable<C>
    void operator()(C& c, detail::SizeOf<detail::CtrT<C>> pos, S&& src) const {
        using CtrT = detail::CtrT<C>;
        auto& ctr = detail::ctr_of(c);
        const auto at = std::min(pos, ctr.size());
        detail::put_batches<CtrT>(ctr, src, [&](auto producer) { ctr.insert(at, std::move(producer)); });
    }
};
inline constexpr insert_fn insert{};

// Entry by entry, in any order, replacing the values of keys the container
// has: of a keyed container.
struct upsert_fn {
    template <typename C, typename S>
        requires SourceFor<std::remove_reference_t<S>, detail::CtrT<C>> && Keyed<detail::CtrT<C>> &&
                 detail::Writable<C>
    void operator()(C& c, S&& src) const {
        auto& ctr = detail::ctr_of(c);
        for (auto&& e: src) {
            if constexpr (GroupInput<detail::CtrT<C>>) {
                // The key's run replaced by the entry's.
                ctr.upsert(dt_input<CtrKeyT<detail::CtrT<C>>, CtrProfileT<detail::CtrT<C>>>(std::get<0>(e)),
                           [&](auto& b) { detail::put<detail::CtrT<C>>(b, e); return true; });
            }
            else if constexpr (KeyValueInput<detail::CtrT<C>>) {
                ctr.upsert_key(std::get<0>(e), std::get<1>(e));
            }
            else {
                ctr.upsert(e);
            }
        }
    }
};
inline constexpr upsert_fn upsert{};

// A source sorted by key (strictly increasing), merged in one pass (C7,
// docs/ctr-api-design.md, 7.4): the source is cut into runs at the
// container's keys, and a run of keys the container has not, between two of
// its keys, is one batch insert (insert(before, ...) or append); a run of
// one key is an upsert. A key the container has: of a set kept, of a map its
// value replaced. Returns the number of keys inserted. Costs: a run, a find
// and the batch's own descents (about 5); a key alone, 2 (find, upsert) where
// upsert alone is 1: for a few keys scattered over a large container,
// upsert(c, src) is cheaper. A source out of order is refused as append's
// (INVALID_ARGUMENT); the runs before the refused one stay.
struct upsert_sorted_fn {
    template <typename C, typename S>
        requires SourceFor<std::remove_reference_t<S>, detail::CtrT<C>> && std::ranges::forward_range<S> &&
                 Keyed<detail::CtrT<C>> && (!GroupInput<detail::CtrT<C>>) && detail::Writable<C>
    auto operator()(C& c, S&& src) const
    {
        using CtrT = detail::CtrT<C>;
        using K = CtrKeyT<CtrT>;
        using P = CtrProfileT<CtrT>;
        using View = DTViewT<K>;
        using Buffer = CtrBufferT<CtrT>;
        using Size = detail::SizeOf<CtrT>;
        auto& ctr = detail::ctr_of(c);
        const size_t n = profiles::api_batch_entries<P>;

        auto key_of = [](const auto& e) -> View {
            if constexpr (KeyValueInput<CtrT>) {
                return View(dt_input<K, P>(std::get<0>(e)));
            }
            else {
                return View(dt_input<K, P>(e));
            }
        };

        // The source's key before (owned): the source is strictly
        // increasing across found keys, single ones and runs (Q-R2: a
        // found key was passed unchecked). A run's keys are checked by the
        // run's batch, its last one kept here.
        Optional<DTValue<K>> prev;
        auto check_after_prev = [&](const View& key) {
            if (prev && !(dt_view<K>(*prev) < key)) {
                throw_error(make_error(ErrorCode::INVALID_ARGUMENT,
                    "upsert_sorted(): a source out of order: {} after {}", key, dt_view<K>(*prev)));
            }
        };

        Size inserted{};
        auto it = std::ranges::begin(src);
        const auto end = std::ranges::end(src);
        while (it != end) {
            // Owned (Q-R2): a source of values (a transform's) gives a
            // temporary, and a view of it dangled.
            const DTValue<K> key_owned(key_of(*it));
            const View key = dt_view<K>(key_owned);
            check_after_prev(key);
            auto at = ctr.find(key);
            if (at->is_found(key)) {
                if constexpr (KeyValueInput<CtrT>) {
                    ctr.upsert_key(key, dt_input<CtrValueT<CtrT>, P>(std::get<1>(*it)));
                }
                prev = key_owned;
                ++it;
                continue;
            }
            // The container's key after the run (owned: the insertion changes the leaf).
            Optional<DTValue<K>> upper;
            if (!at->is_after_end()) {
                upper = DTValue<K>(dt_view<K>(at->current_key()));
            }
            at.reset();
            auto in_run = [&](const auto& e) { return !upper || key_of(e) < dt_view<K>(*upper); };

            auto next = std::ranges::next(it);
            if (next == end || !in_run(*next)) {
                if constexpr (KeyValueInput<CtrT>) {
                    ctr.upsert_key(key, dt_input<CtrValueT<CtrT>, P>(std::get<1>(*it)));
                }
                else {
                    ctr.upsert(key);
                }
                prev = key_owned;
                inserted++;
                it = next;
                continue;
            }

            // The key the run starts with, owned: `it` moves on as the batch is filled.
            const DTValue<K>& first = key_owned;
            CtrBatchInputFn<Buffer> producer = [&](Buffer& b) {
                auto last = it;
                size_t k = 0;
                for (; k < n && it != end && in_run(*it); k++, ++it) {
                    detail::put<CtrT>(b, *it);
                    last = it;
                    inserted++;
                }
                if (k > 0) {
                    prev = DTValue<K>(key_of(*last));
                }
                return it == end || !in_run(*it);
            };
            if (upper) {
                ctr.insert(dt_view<K>(first), std::move(producer));
            }
            else {
                ctr.append(std::move(producer));
            }
        }
        return inserted;
    }
};
inline constexpr upsert_sorted_fn upsert_sorted{};

// A new container of the source's entries: create(snapshot, name, id) and
// append.
struct build_fn {
    template <typename Snapshot, typename CtrName, typename ID, typename S>
    auto operator()(Snapshot& snapshot, const CtrName& name, const ID& id, S&& src) const {
        auto ctr = create(snapshot, name, id);
        append(ctr, std::forward<S>(src));
        return ctr;
    }
};
inline constexpr build_fn build{};

}
