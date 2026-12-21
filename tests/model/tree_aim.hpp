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

// What the tests aim at, read from the real tree: the shape (where every
// node of every level begins in each stream, rides/shape.hpp), positions
// and distances at those boundaries, and the local check of the nodes an
// update touched (each node of a path against its parent's entry, the leaf
// against the model, the iterator's prefixes against an uptree ride).

#include "chunk_checks.hpp"
#include "model_driver.hpp"

#include <memoria/containers/allocation_map/allocation_map_factory.hpp>
#include <memoria/containers/allocation_map/allocation_map_api_impl.hpp>
#include <memoria/containers/map/map_factory.hpp>
#include <memoria/containers/map/map_impl.hpp>
#include <memoria/containers/multimap/multimap_factory.hpp>
#include <memoria/containers/multimap/multimap_impl.hpp>
#include <memoria/containers/sequence/sequence_factory.hpp>
#include <memoria/containers/sequence/sequence_api_impl.hpp>
#include <memoria/containers/set/set_factory.hpp>
#include <memoria/containers/set/set_api_impl.hpp>
#include <memoria/containers/vector/vctr_factory.hpp>
#include <memoria/containers/vector/vector_api_impl.hpp>
#include <memoria/profiles/impl/cow_lite_profile.hpp>
#include <memoria/profiles/impl/cow_profile.hpp>
#include <memoria/profiles/impl/no_cow_profile.hpp>

#include <memoria/prototypes/bt/rides/shape.hpp>

#include <algorithm>
#include <string>
#include <vector>

namespace memoria::tests::model {

namespace rd = memoria::bt::rides;

// The container's implementation behind its API: CowProfile in the memory
// store and the Cow SWMR store, CowLiteProfile in the CowLite SWMR store,
// NoCowProfile in the LMDB store.
template <typename Name, typename Fn>
void with_impl(const Trace& trace, StoreKind kind, const CtrPtr<Name>& ctr, Fn&& fn)
{
    if (kind == StoreKind::memory || kind == StoreKind::cow) {
        auto* p = dynamic_cast<const bt::ReadCtr<bt::Ctx<CowProfile, Name>>*>(ctr.get());
        trace.expect(p != nullptr, std::string("the ") + store_name(kind) + " store's container is not a CowProfile one");
        fn(*p);
    }
    else if (kind == StoreKind::lmdb) {
        auto* p = dynamic_cast<const bt::ReadCtr<bt::Ctx<NoCowProfile, Name>>*>(ctr.get());
        trace.expect(p != nullptr, "the LMDB store's container is not a NoCowProfile one");
        fn(*p);
    }
    else {
        auto* p = dynamic_cast<const bt::ReadCtr<bt::Ctx<CowLiteProfile, Name>>*>(ctr.get());
        trace.expect(p != nullptr, "the SWMR store's container is not a CowLiteProfile one");
        fn(*p);
    }
}

template <typename Name>
rd::ModelTree shape_of(const Trace& trace, StoreKind kind, const CtrPtr<Name>& ctr)
{
    rd::ModelTree out;
    with_impl<Name>(trace, kind, ctr, [&](const auto& impl) {
        auto shape = rd::tree_shape(impl);
        trace.expect(static_cast<bool>(shape), "tree_shape() failed");
        out = std::move(*shape);
    });
    return out;
}

// Where the nodes of each level begin in one stream, from the shape.
struct Boundaries {
    size_t size{};
    // starts[l]: the first position of every node of level l, ascending
    // (equal ones for nodes without elements of the stream); level 0 is the
    // leaves, the last level the root.
    std::vector<std::vector<size_t>> starts;
    size_t empty_leaves{};

    size_t height() const { return starts.size(); }
    size_t leaves() const { return starts.empty() ? 0 : starts[0].size(); }

    // The node of level l that holds position pos: [begin, end).
    std::pair<size_t, size_t> node_at(size_t level, size_t pos) const
    {
        const auto& s = starts[level];
        auto ii = std::upper_bound(s.begin(), s.end(), pos);
        size_t idx = ii == s.begin() ? 0 : static_cast<size_t>(ii - s.begin()) - 1;
        size_t begin = s[idx];
        size_t end = size;
        for (size_t c = idx + 1; c < s.size(); c++) {
            if (s[c] > begin) {
                end = s[c];
                break;
            }
        }
        return {begin, end};
    }
};

inline Boundaries boundaries_of(const rd::ModelTree& shape, int stream)
{
    Boundaries b;
    if (shape.root < 0) {
        return b;
    }
    const auto& root = shape.nodes[static_cast<size_t>(shape.root)];
    b.size = root.end[static_cast<size_t>(stream)];
    b.starts.resize(static_cast<size_t>(root.level) + 1);
    for (const auto& n: shape.nodes) {
        size_t begin = n.begin[static_cast<size_t>(stream)];
        b.starts[static_cast<size_t>(n.level)].push_back(begin);
        if (n.level == 0 && n.end[static_cast<size_t>(stream)] == begin) {
            b.empty_leaves++;
        }
    }
    return b;
}

// A position in [0, size] (or [0, size) without `allow_end`) aimed at a
// node boundary of a random level: the first or last element of a node,
// the element before its first or after its last. One in five is uniform.
inline size_t aimed_pos(Rng& rng, const Boundaries& b, bool allow_end = true)
{
    size_t size = b.size;
    size_t limit = allow_end ? size : (size ? size - 1 : 0);
    if (size == 0) {
        return 0;
    }
    uint64_t r = rng(20);
    size_t pos;
    if (r < 4 || b.height() == 0) {
        pos = rng(limit + 1);
    }
    else if (r < 6) {
        // The ends of the container.
        size_t ends[] = {0, 1, size - 1, size, size + 1};
        pos = ends[rng(5)];
    }
    else {
        // Leaves most, branches too; the root's only boundary is 0.
        size_t levels = b.height() > 1 ? b.height() - 1 : 1;
        size_t level = rng.coin(0.5) ? 0 : rng(levels);
        const auto& s = b.starts[level];
        size_t begin = s[rng(s.size())];
        auto [nb, ne] = b.node_at(level, begin);
        switch (rng(6)) {
            case 0:  pos = nb ? nb - 1 : 0; break;
            case 1:  pos = nb; break;
            case 2:  pos = nb + 1; break;
            case 3:  pos = ne ? ne - 1 : 0; break;
            case 4:  pos = ne; break;
            default: pos = nb + rng(ne - nb + 1); break;
        }
    }
    return std::min(pos, limit);
}

// A distance for a skip forward from `pos`: to the last element of a node
// of some level around pos, to the first of the next node, one past it, to
// the end of the container and past it; small and uniform ones too.
inline size_t aimed_fw_distance(Rng& rng, const Boundaries& b, size_t pos)
{
    size_t size = b.size;
    if (size == 0 || pos >= size) {
        return rng(4);
    }
    uint64_t r = rng(10);
    if (r == 0) return rng.in(0, 3);
    if (r == 1) return rng(size + 10);
    if (r == 2) {
        size_t tail = size - pos;
        size_t d[] = {tail - 1, tail, tail + 1};
        return d[rng(3)];
    }
    size_t levels = b.height() > 1 ? b.height() - 1 : 1;
    size_t level = rng.coin(0.5) ? 0 : rng(levels);
    auto [nb, ne] = b.node_at(level, pos);
    (void)nb;
    size_t to_end = ne - pos;     // >= 1
    // The end of a node one or two further on, sometimes.
    if (rng.coin(0.25) && ne < size) {
        auto [nb2, ne2] = b.node_at(level, ne);
        (void)nb2;
        to_end = ne2 - pos;
    }
    size_t d[] = {to_end - 1, to_end, to_end + 1};
    return d[rng(3)];
}

// A distance for a skip backward from `pos`: to the first element of a node
// around pos, to the last of the node before, to position 0 and past it.
inline size_t aimed_bw_distance(Rng& rng, const Boundaries& b, size_t pos)
{
    size_t size = b.size;
    if (size == 0) {
        return rng(4);
    }
    uint64_t r = rng(10);
    if (r == 0) return rng.in(0, 3);
    if (r == 1) return rng(size + 10);
    if (r == 2) {
        size_t d[] = {pos, pos + 1, pos + 2};
        return d[rng(3)];
    }
    size_t levels = b.height() > 1 ? b.height() - 1 : 1;
    size_t level = rng.coin(0.5) ? 0 : rng(levels);
    auto [nb, ne] = b.node_at(level, std::min(pos, size - 1));
    (void)ne;
    size_t to_begin = pos - nb;
    if (rng.coin(0.25) && nb > 0) {
        auto [nb2, ne2] = b.node_at(level, nb - 1);
        (void)ne2;
        to_begin = pos - nb2;
    }
    size_t d[] = {to_begin ? to_begin - 1 : 0, to_begin, to_begin + 1};
    return d[rng(3)];
}

// A length for a read or a range from `pos`: to a boundary, or short.
inline size_t aimed_len(Rng& rng, const Boundaries& b, size_t pos, size_t max_random)
{
    if (rng.coin(0.3)) {
        return rng(max_random + 1);
    }
    return aimed_fw_distance(rng, b, pos) + 1;
}

// The nodes of `path` against their parents: each node's own check, its
// level, its index in the parent, and the parent's entry for it equal to
// the node's aggregates (the container check's test for one path).
template <typename Ctx>
void check_path(const Trace& trace, const bt::ReadCtr<Ctx>& impl, const typename Ctx::nodes::TreePathT& path,
                const std::string& what)
{
    using Impl = bt::ReadCtr<Ctx>;
    std::string errors;
    auto fn = [&](CheckSeverity sev, const U8String& msg) {
        if (sev == CheckSeverity::ERROR) {
            errors += msg.to_std_string();
            errors += "; ";
        }
    };

    trace.expect(path.size() > 0, what + ": an empty path");
    trace.expect(path[path.size() - 1]->is_root(), what + ": the path's top node is not the root");
    for (size_t l = 0; l < path.size(); l++)
    {
        const auto& node = path[l];
        trace.expect(node->level() == static_cast<int>(l), what + ": the node of level " + std::to_string(l) +
                     " has level " + std::to_string(node->level()));
        impl.ctr_check_content(node, fn);
        if (l + 1 < path.size()) {
            const auto& parent = path[l + 1];
            size_t idx = impl.ctr_get_child_idx(parent, node->id());
            trace.expect(impl.ctr_get_child_id(parent, idx) == node->id(),
                         what + ": the node of level " + std::to_string(l) + " is not its parent's child " + std::to_string(idx));
            impl.tree_dispatcher().dispatchTree(parent, node, typename Impl::CheckTypedNodeContentFn{impl}, idx, fn);
        }
    }
    trace.expect(errors.empty(), what + ": the path check failed: " + errors);
}

// The iterator state behind a chunk: its path against the parents, its
// stored prefixes against an uptree ride (in every build; with asserts on
// a read checks them too).
template <typename Ctx, typename ChunkPtrT>
void check_chunk_state(const Trace& trace, const bt::ReadCtr<Ctx>& impl, const ChunkPtrT& chunk, const std::string& what)
{
    auto* st = dynamic_cast<const bt::BlockIterState<Ctx>*>(chunk.get());
    trace.expect(st != nullptr, what + ": the chunk is not a BlockIterState");
    check_path(trace, impl, st->path(), what);
    if (st->iter_prefix_valid()) {
        auto fresh = st->iter_uptree_prefix();
        auto stored = st->iter_leaf_prefix();
        for (size_t s = 0; s < bt::BlockIterState<Ctx>::Streams; s++) {
            trace.expect_eq(static_cast<size_t>(stored[s]), static_cast<size_t>(fresh[s]),
                            what + ": the stored prefix of stream " + std::to_string(s) + " (an uptree ride)");
        }
    }
}

// The local check after an update: at each of `positions` (clamped into
// the stream), the leaf there and its two neighbours against the model,
// the path of each against the parents, and the chunk's position.
// `seek(pos)` makes a chunk at pos, `content(chunk, offset)` compares a
// leaf, `at(chunk, pos)` the element.
template <typename Ctx, typename Seek, typename Content, typename At>
void check_local(const Trace& trace, const bt::ReadCtr<Ctx>& impl, size_t size, const std::vector<size_t>& positions,
                 Seek&& seek, Content&& content, At&& at, bool empty_leaves = false)
{
    if (size == 0) {
        return;
    }
    for (size_t p0: positions)
    {
        size_t p = std::min(p0, size - 1);
        std::string w = "local check at " + std::to_string(p);
        auto chunk = seek(p);
        check_at(trace, chunk, p, at, w);
        check_chunk_state(trace, impl, chunk, w);

        size_t offset = static_cast<size_t>(chunk->chunk_offset());
        std::string err = content(chunk, offset);
        trace.expect(err.empty(), w + ", the leaf: " + err);

        auto next = chunk->next_chunk();
        if (next && (empty_leaves || is_valid_chunk(next))) {
            trace.expect_eq(static_cast<size_t>(next->chunk_offset()), offset + chunk->chunk_size(), w + ", the next leaf: chunk_offset");
            err = content(next, offset + chunk->chunk_size());
            trace.expect(err.empty(), w + ", the next leaf: " + err);
            check_chunk_state(trace, impl, next, w + ", the next leaf");
        }
        auto prev = chunk->prev_chunk();
        if (prev && !prev->is_before_start()) {
            size_t prev_offset = static_cast<size_t>(prev->chunk_offset());
            trace.expect_eq(prev_offset + prev->chunk_size(), offset, w + ", the previous leaf: its end");
            err = content(prev, prev_offset);
            trace.expect(err.empty(), w + ", the previous leaf: " + err);
            check_chunk_state(trace, impl, prev, w + ", the previous leaf");
        }
    }
}

// What the harnesses of one container share: the store, the container, the
// shape of its tree in the stream the test aims at.
template <typename Name>
class CtrHarness: public Harness {
protected:
    Trace& trace;
    StoreKind kind;
    Env env;
    CtrID id;
    CtrPtr<Name> ctr;
    Boundaries b;
    int stream;

public:
    // `name`: the container's type with its parameters (the key type of
    // Writ keys).
    CtrHarness(Trace& t, StoreKind k, const std::string& test, uint64_t id_n, int32_t block, int s = 0,
               const Name& name = Name()):
        trace(t), kind(k), env(k, test), id(ctr_id(id_n)), stream(s)
    {
        ctr = env.template create<Name>(id, block, name);
    }

    size_t height() override { return ctr->tree_height(); }
    size_t leaves() override { return b.leaves(); }

    template <typename Fn>
    void impl(Fn&& fn) { with_impl<Name>(trace, kind, ctr, std::forward<Fn>(fn)); }

    // The shape after an update; `size` is the model's size of the stream.
    void refresh(size_t size)
    {
        auto shape = shape_of(trace, kind, ctr);
        if (env_u64("MEMORIA_MODEL_SHAPE", 0)) {
            std::string s;
            for (auto& n: shape.nodes) {
                if (n.level > 0) s += "L" + std::to_string(n.level) + ":" + std::to_string(n.children.size()) + " ";
                else s += "[" + std::to_string(n.end[0] - n.begin[0]) + "] ";
            }
            std::cout << "shape: " << s << std::endl;
        }
        b = boundaries_of(shape, stream);
        trace.expect_eq(b.size, size, "the size of stream " + std::to_string(stream) + " in the tree's shape");
    }

    void cycle()
    {
        env.cycle();
        ctr = env.template find<Name>(id);
    }

    // A range [from, to) that ends at node boundaries: a whole node of some
    // level, two of them, or from an aimed position to a boundary.
    std::pair<size_t, size_t> aimed_range(Rng& rng, size_t max_random)
    {
        size_t size = b.size;
        if (size == 0 || b.height() == 0) {
            return {0, 0};
        }
        if (rng.coin(0.5)) {
            size_t level = b.height() > 1 && rng.coin(0.3) ? rng(b.height() - 1) : 0;
            auto [nb, ne] = b.node_at(level, rng(size));
            size_t to = ne;
            if (rng.coin(0.3) && ne < size) {
                to = b.node_at(level, ne).second;
            }
            size_t from = nb + (rng.coin(0.2) ? 1 : 0);
            to = std::min(size, to + (rng.coin(0.2) ? 1 : 0));
            return {std::min(from, to), to};
        }
        size_t from = aimed_pos(rng, b);
        size_t to = std::min(size, from + aimed_len(rng, b, from, max_random));
        return {std::min(from, size), to};
    }

    // Elements per leaf on average, so that batch sizes follow the node size
    // (512 bytes in the memory store, the SWMR store's own).
    size_t leaf_avg() const {
        return b.leaves() && b.size ? std::max<size_t>(4, b.size / b.leaves()) : 16;
    }

    // A batch for the grow phase: up to a dozen leaves.
    size_t grow_batch(Rng& rng) const {
        return rng.in(1, leaf_avg() * (rng.coin(0.7) ? 2 : 12));
    }

    // A batch that changes the grown tree: a few elements, or up to two
    // leaves (a split or two).
    size_t small_batch(Rng& rng) const {
        return rng.in(1, rng.coin(0.6) ? 8 : leaf_avg() * 2);
    }

    // A range for the drain phase: as above, a quarter of the rest longer
    // now and then.
    std::pair<size_t, size_t> drain_range(Rng& rng)
    {
        auto [from, to] = aimed_range(rng, 200);
        if (rng.coin(0.3)) {
            to = std::min(b.size, to + b.size / 4);
        }
        return {from, to};
    }
};

}
