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

#include <unordered_set>
#include <memoria/introspect/row_relation.hpp>
#include <memoria/introspect/store/nodes.hpp>

#include <memoria/profiles/common/block_operations.hpp>
#include <memoria/core/tools/bitmap.hpp>

#include <cstdio>
#include <algorithm>
#include <limits>
#include <list>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <unordered_map>

namespace memoria::introspect::store {

namespace {

// A node read as the file has it (docs/store-spec.md ST5): a block that failed
// its load validation is given here, to show it, and to no other read.
template <typename F>
auto raw_read(F&& f) {
    InspectRawReads raw;
    return f();
}

// A node's children as a walk takes them: of a damaged node (one that fails
// its validation) too, no more than its block can hold IDs (a damaged count),
// and a child is one level down (else the tree is damaged: a child that is an
// ancestor made the walks endless, Q-R20).
template <typename NodeP>
std::size_t children_to_walk(const NodeP& node) {
    std::size_t n = node->children_count();
    return std::min<std::size_t>(n, node->size_bytes() / 8);
}

template <typename NodeP>
std::optional<std::string> wrong_level(const NodeP& parent, const NodeP& child) {
    if (static_cast<int64_t>(child->level()) == static_cast<int64_t>(parent->level()) - 1) return std::nullopt;
    return "the child is at level " + std::to_string(child->level()) + ", its parent at " +
           std::to_string(parent->level()) + ": a damaged tree";
}

using NodePtr = CtrBlockPtr<Profile>;

std::string error_text(std::exception_ptr ep) {
    try {
        std::rethrow_exception(ep);
    }
    catch (const std::exception& e) {
        return e.what();
    }
    catch (...) {
        return "unknown exception";
    }
}

struct Bound {
    bool bound = false;
    std::optional<std::string> text;
    std::optional<std::int64_t> integer;
};

Bound bound(const Bindings& b, std::size_t col) {
    Bound r;
    if (auto* v = b.eq(col)) {
        r.bound = true;
        if (auto t = v->as_text()) r.text = std::string(*t);
        r.integer = v->as_integer();
    }
    return r;
}

std::vector<StorePtr> select_stores(const Registry& reg, const Bindings& b) {
    auto s = bound(b, 0);
    if (!s.bound) return reg.list();
    if (!s.text) return {};
    if (auto st = reg.find(*s.text)) return {st};
    return {};
}

std::vector<const SnapshotRecord*> select_snapshots(const InspectedStore& st, const Bound& snapshot_id) {
    std::vector<const SnapshotRecord*> out;
    if (snapshot_id.bound) {
        if (snapshot_id.text)
            if (auto* r = st.snapshot(*snapshot_id.text)) out.push_back(r);
        return out;
    }
    for (auto& r: st.snapshots()) out.push_back(&r);
    return out;
}

SnapshotPtr open_or_null(InspectedStore& st, const std::string& id) {
    try {
        return st.open_snapshot(id);
    }
    catch (...) {
        return nullptr;   // the containers relation reports it
    }
}


// ---------------------------------------------------------------- the node index

// Where a block sits in one snapshot.
struct NodeLoc {
    std::size_t ctr;                       // index into Snapshot::containers()
    AnyID id;
    std::optional<std::string> parent;     // none for a root
    std::optional<std::int64_t> child_idx;
};

struct NodeIndex {
    std::unordered_map<std::string, NodeLoc> loc;

    const NodeLoc* find(const std::string& block_id) const {
        auto it = loc.find(block_id);
        return it == loc.end() ? nullptr : &it->second;
    }
};

// Reads the branch nodes of every container once: the leaves are named by their
// parents and not read.
std::shared_ptr<const NodeIndex> node_index(Snapshot& snp) {
    auto p = snp.cached("introspect.nodes.index", [&]() -> std::shared_ptr<void> {
        auto idx = std::make_shared<NodeIndex>();
        auto& ctrs = snp.containers();
        for (std::size_t c = 0; c < ctrs.size(); c++) {
            NodePtr root;
            try {
                auto ctr = snp.find(ctrs[c].ctr_id);
                if (!ctr) continue;
                root = raw_read([&]{ return ctr->root_block(); });
            }
            catch (...) {
                continue;
            }
            auto root_id = to_text(root->block_id());
            idx->loc.emplace(root_id, NodeLoc{c, root->block_id(), std::nullopt, std::nullopt});
            std::vector<NodePtr> stack{root};
            while (!stack.empty()) {
                auto node = std::move(stack.back());
                stack.pop_back();
                try {
                    if (node->is_leaf()) continue;
                    auto id = to_text(node->block_id());
                    bool leaves = node->level() <= 1;
                    std::vector<std::size_t> branch_children;
                    node->for_each_child_id([&](std::size_t i, AnyID child) {
                        auto child_id = to_text(child);
                        // A node reached again (a cycle of a damaged tree) is not walked again.
                        const bool fresh = idx->loc.emplace(child_id, NodeLoc{c, std::move(child), id, static_cast<std::int64_t>(i)}).second;
                        if (!leaves && fresh) branch_children.push_back(i);
                    });
                    for (auto i: branch_children) {
                        try {
                            auto child = raw_read([&]{ return node->child(i); });
                            if (!wrong_level(node, child)) stack.push_back(std::move(child));
                        }
                        catch (...) {
                        }
                    }
                }
                catch (...) {
                }
            }
        }
        return idx;
    });
    return std::static_pointer_cast<const NodeIndex>(p);
}


// ---------------------------------------------------------------- node visits

// One node a read selects: the block, or the error that kept it from being read.
struct Visit {
    StorePtr st;
    SnapshotPtr snp;
    std::string snapshot_id;
    std::optional<std::string> ctr_id;
    std::optional<std::string> block_id;
    std::optional<std::string> parent;
    std::optional<std::int64_t> child_idx;
    NodePtr node;
    std::optional<std::string> error;
};

// Containers of one cursor, found once.
class CtrCache {
public:
    explicit CtrCache(SnapshotPtr snp): snp_(std::move(snp)) {}

    CtrRef get(std::size_t c) {
        auto it = ctrs_.find(c);
        if (it != ctrs_.end()) return it->second;
        auto ctr = snp_->find(snp_->containers().at(c).ctr_id);
        ctrs_.emplace(c, ctr);
        return ctr;
    }

private:
    SnapshotPtr snp_;
    std::unordered_map<std::size_t, CtrRef> ctrs_;
};

Visit base_visit(const StorePtr& st, const SnapshotPtr& snp, const ContainerEntry* e) {
    Visit v;
    v.st = st;
    v.snp = snp;
    v.snapshot_id = snp->id();
    if (e) v.ctr_id = e->ctr_id_text;
    return v;
}

// The tree of one container in preorder, children in child index order.
std::generator<Visit> walk_tree(StorePtr st, SnapshotPtr snp, const ContainerEntry* e) {
    NodePtr root;
    std::optional<std::string> err;
    try {
        auto ctr = snp->find(e->ctr_id);
        if (!ctr) err = "the container is listed but not found";
        else root = raw_read([&]{ return ctr->root_block(); });
    }
    catch (...) {
        err = "cannot read the root: " + error_text(std::current_exception());
    }
    if (!root) {
        auto v = base_visit(st, snp, e);
        v.error = err;
        co_yield v;
        co_return;
    }

    struct Item {
        NodePtr parent;                   // null for the root
        std::optional<std::string> parent_id;
        std::size_t idx;
        NodePtr node;                     // the root, or read when popped
    };
    std::vector<Item> stack{Item{nullptr, std::nullopt, 0, root}};
    // A damaged tree may reach a node twice (a child that is an ancestor:
    // Q-R20, a walk that never ended): a node is walked once, and a node that
    // fails its validation is not walked into.
    std::unordered_set<std::string> seen;
    while (!stack.empty()) {
        auto it = std::move(stack.back());
        stack.pop_back();
        auto v = base_visit(st, snp, e);
        v.parent = it.parent_id;
        if (it.parent) v.child_idx = static_cast<std::int64_t>(it.idx);
        NodePtr node = it.node;
        if (!node) {
            try {
                node = raw_read([&]{ return it.parent->child(it.idx); });
            }
            catch (...) {
                v.error = "cannot read the child: " + error_text(std::current_exception());
                try {
                    it.parent->for_each_child_id([&](std::size_t i, AnyID id) {
                        if (i == it.idx) v.block_id = to_text(id);
                    });
                }
                catch (...) {
                }
            }
            if (!node) {
                co_yield v;
                continue;
            }
        }
        v.block_id = to_text(node->block_id());
        v.node = node;
        std::size_t children = 0;
        if (!seen.insert(*v.block_id).second) {
            v.error = "the node is reached again: the tree has a cycle";
            v.node = nullptr;
            co_yield v;
            continue;
        }
        try {
            if (it.parent) {
                if (auto wrong = wrong_level(it.parent, node)) {
                    v.error = *wrong;
                    v.node = nullptr;
                    co_yield v;
                    continue;
                }
            }
            children = children_to_walk(node);
        }
        catch (...) {
            v.error = "cannot read the child ids: " + error_text(std::current_exception());
        }
        auto id = v.block_id;
        co_yield v;
        for (std::size_t c = children; c-- > 0;) stack.push_back(Item{node, id, c, nullptr});
    }
}

// The node with this id in a snapshot, through the node index.
std::optional<Visit> lookup(const StorePtr& st, const SnapshotPtr& snp, const std::string& block_id, CtrCache& ctrs) {
    auto idx = node_index(*snp);
    auto* loc = idx->find(block_id);
    if (!loc) return std::nullopt;
    auto& e = snp->containers().at(loc->ctr);
    auto v = base_visit(st, snp, &e);
    v.block_id = block_id;
    v.parent = loc->parent;
    v.child_idx = loc->child_idx;
    try {
        auto ctr = ctrs.get(loc->ctr);
        if (!ctr) v.error = "the container is listed but not found";
        else v.node = raw_read([&]{ return ctr->find_block(loc->id); });
    }
    catch (...) {
        v.error = "cannot read the block: " + error_text(std::current_exception());
    }
    return v;
}

// Block UIDs of a snapshot: built on the first lookup by a UID (or, on the memory
// store, by the first object id that needs one) by reading every node once.
struct UidIndex {
    std::unordered_multimap<std::string, std::string> blocks;   // uid -> block id
    std::unordered_map<std::string, std::string> uids;          // block id -> uid
    // Memory store: block id -> the id the store's file writes for the block (its UID).
    std::unordered_map<std::string, CowBlockID<UID256>> persisted;
};

std::shared_ptr<const UidIndex> uid_index(const StorePtr& st, const SnapshotPtr& snp) {
    auto p = snp->cached("introspect.nodes.uids", [&]() -> std::shared_ptr<void> {
        auto idx = std::make_shared<UidIndex>();
        for (auto& e: snp->containers())
            for (auto&& v: walk_tree(st, snp, &e)) {
                if (!v.node || !v.block_id) continue;
                try {
                    auto uid = to_text(v.node->block_uid());
                    idx->blocks.emplace(uid, *v.block_id);
                    idx->uids.emplace(*v.block_id, uid);
                    auto any = v.node->block_uid();
                    if (is_a<CowBlockID<UID256>>(any)) idx->persisted.emplace(*v.block_id, cast_to<CowBlockID<UID256>>(any));
                }
                catch (...) {
                }
            }
        return idx;
    });
    return std::static_pointer_cast<const UidIndex>(p);
}

std::optional<std::string> uid_of(const NodePtr& node) {
    if (!node) return std::nullopt;
    try {
        return to_text(node->block_uid());
    }
    catch (...) {
        return std::nullopt;
    }
}

// Node-level object ids name a node by its block id, except on the memory store,
// whose block ids are memory addresses that change from one load to the next:
// there the block UID (unique per block version, kept in the file) names it.
bool keys_by_uid(const InspectedStore& st) { return st.kind() == StoreKind::memory; }

std::string key_of(const Visit& v) {
    if (keys_by_uid(*v.st))
        if (auto u = uid_of(v.node)) return *u;
    return v.block_id ? *v.block_id : std::string();
}

std::string key_of_block(const StorePtr& st, const SnapshotPtr& snp, const std::string& block_id) {
    if (!keys_by_uid(*st)) return block_id;
    auto idx = uid_index(st, snp);
    auto it = idx->uids.find(block_id);
    return it == idx->uids.end() ? block_id : it->second;
}

std::string key_of_node(const InspectedStore& st, const NodePtr& node) {
    if (keys_by_uid(st))
        if (auto u = uid_of(node)) return *u;
    return to_text(node->block_id());
}

// The block ids a key names in a snapshot.
std::vector<std::string> blocks_of_key(const StorePtr& st, const SnapshotPtr& snp, const std::string& key) {
    if (!keys_by_uid(*st)) return {key};
    std::vector<std::string> out;
    auto idx = uid_index(st, snp);
    auto [b, e] = idx->blocks.equal_range(key);
    for (auto it = b; it != e; ++it) out.push_back(it->second);
    return out;
}

// The nodes a read selects, with columns: 0 store_id, 1 snapshot_id, 2 ctr_id,
// 3 block_id, and `uid_col` block_uid. Bound block_id or block_uid: a lookup (in
// every snapshot when snapshot_id is free); bound ctr_id: that container's tree;
// otherwise every tree.
std::generator<Visit> select_nodes(std::shared_ptr<const Registry> reg, const Bindings& b, std::size_t uid_col) {
    auto snp_id = bound(b, 1);
    auto ctr_id = bound(b, 2);
    auto block_id = bound(b, 3);
    auto block_uid = bound(b, uid_col);
    for (auto& st: select_stores(*reg, b)) {
        for (auto* r: select_snapshots(*st, snp_id)) {
            auto snp = open_or_null(*st, r->snapshot_id);
            if (!snp) continue;
            if (block_id.bound) {
                if (!block_id.text) continue;
                CtrCache ctrs(snp);
                if (auto v = lookup(st, snp, *block_id.text, ctrs)) co_yield *v;
                continue;
            }
            if (block_uid.bound) {
                if (!block_uid.text) continue;
                auto idx = uid_index(st, snp);
                std::vector<std::string> ids;
                auto [ub, ue] = idx->blocks.equal_range(*block_uid.text);
                for (auto it = ub; it != ue; ++it) ids.push_back(it->second);
                CtrCache ctrs(snp);
                for (auto& id: ids)
                    if (auto v = lookup(st, snp, id, ctrs)) co_yield *v;
                continue;
            }
            if (ctr_id.bound) {
                if (!ctr_id.text) continue;
                if (auto* e = snp->container(*ctr_id.text))
                    for (auto&& v: walk_tree(st, snp, e)) co_yield v;
                continue;
            }
            for (auto& e: snp->containers())
                for (auto&& v: walk_tree(st, snp, &e)) co_yield v;
        }
    }
}


// ---------------------------------------------------------------- nodes

// Whether a block of a snapshot is also in its parent snapshot. The parent's node
// index is built on the first read of the column, once per snapshot and cursor.
struct ParentIndex {
    StorePtr st;
    std::optional<std::string> parent_id;
    bool done = false;
    std::shared_ptr<const NodeIndex> index;
    bool failed = false;

    std::optional<bool> contains(const std::string& block_id) {
        if (!parent_id) return false;
        if (!done) {
            done = true;
            try {
                index = node_index(*st->open_snapshot(*parent_id));
            }
            catch (...) {
                failed = true;
            }
        }
        if (failed) return std::nullopt;
        return index->find(block_id) != nullptr;
    }
};

struct NodeRow {
    std::string store_id;
    Identifier snapshot_id;
    std::optional<Identifier> ctr_id;
    std::optional<Identifier> block_id;
    std::optional<Identifier> parent_block_id;
    std::optional<std::int64_t> child_idx;
    std::optional<std::int64_t> level;
    std::optional<bool> is_leaf;
    std::optional<bool> is_root;
    std::optional<std::int64_t> block_size;
    std::optional<Identifier> next_leaf_id;
    std::optional<std::int64_t> refcount;
    std::shared_ptr<ParentIndex> parents;
    std::optional<std::string> error;
    std::optional<Identifier> block_uid;
    std::optional<std::string> validation;
};

std::optional<Identifier> opt_ident(const std::optional<std::string>& s) {
    if (!s) return std::nullopt;
    return Identifier{*s};
}

NodeRow node_row(const Visit& v, std::shared_ptr<ParentIndex> parents) {
    NodeRow r{v.st->name(), Identifier{v.snapshot_id}, opt_ident(v.ctr_id), opt_ident(v.block_id), opt_ident(v.parent),
              v.child_idx, {}, {}, {}, {}, {}, {}, std::move(parents), v.error, opt_ident(uid_of(v.node))};
    if (v.node) {
        try {
            r.level = static_cast<std::int64_t>(v.node->level());
            r.is_leaf = v.node->is_leaf();
            r.is_root = v.node->is_root();
            r.block_size = static_cast<std::int64_t>(v.node->size_bytes());
            auto next = v.node->next_leaf_id();
            if (!next.is_holder_empty()) r.next_leaf_id = Identifier{to_text(next)};
            if (auto n = v.st->block_refcount(v.node->block_id())) r.refcount = static_cast<std::int64_t>(*n);
            if (auto valid = v.node->validate(); !valid) r.validation = memoria::to_string(valid.error());
        }
        catch (...) {
            if (!r.error) r.error = "cannot read the node: " + error_text(std::current_exception());
        }
    }
    return r;
}

// One ParentIndex per snapshot within a cursor.
class ParentIndexes {
public:
    std::shared_ptr<ParentIndex> get(const StorePtr& st, const std::string& snapshot_id) {
        auto key = st->name() + "\n" + snapshot_id;
        auto it = map_.find(key);
        if (it != map_.end()) return it->second;
        auto p = std::make_shared<ParentIndex>();
        p->st = st;
        if (auto* r = st->snapshot(snapshot_id)) p->parent_id = r->parent_id;
        map_.emplace(key, p);
        return p;
    }

private:
    std::unordered_map<std::string, std::shared_ptr<ParentIndex>> map_;
};

// nodes columns: 0 store_id, 1 snapshot_id, 2 ctr_id, 3 block_id, 4 parent_block_id.
std::generator<NodeRow> node_rows(std::shared_ptr<const Registry> reg, const Bindings& b) {
    ParentIndexes parents;
    auto parent = bound(b, 4);
    if (!parent.bound) {
        for (auto&& v: select_nodes(reg, b, 14)) co_yield node_row(v, parents.get(v.st, v.snapshot_id));
        co_return;
    }
    // The children of one node (or, with parent_block_id NULL, the roots).
    auto snp_id = bound(b, 1);
    for (auto& st: select_stores(*reg, b)) {
        for (auto* r: select_snapshots(*st, snp_id)) {
            auto snp = open_or_null(*st, r->snapshot_id);
            if (!snp) continue;
            auto pi = parents.get(st, snp->id());
            if (!parent.text) {
                for (auto& e: snp->containers()) {
                    auto v = base_visit(st, snp, &e);
                    try {
                        auto ctr = snp->find(e.ctr_id);
                        if (!ctr) v.error = "the container is listed but not found";
                        else {
                            v.node = raw_read([&]{ return ctr->root_block(); });
                            v.block_id = to_text(v.node->block_id());
                        }
                    }
                    catch (...) {
                        v.error = "cannot read the root: " + error_text(std::current_exception());
                    }
                    co_yield node_row(v, pi);
                }
                continue;
            }
            CtrCache ctrs(snp);
            auto pv = lookup(st, snp, *parent.text, ctrs);
            if (!pv || !pv->node) continue;   // no such node, or the node's own row has the error
            std::size_t n = 0;
            try {
                n = children_to_walk(pv->node);
            }
            catch (...) {
                continue;
            }
            for (std::size_t c = 0; c < n; c++) {
                Visit v = base_visit(st, snp, nullptr);
                v.ctr_id = pv->ctr_id;
                v.parent = parent.text;
                v.child_idx = static_cast<std::int64_t>(c);
                try {
                    v.node = raw_read([&]{ return pv->node->child(c); });
                    v.block_id = to_text(v.node->block_id());
                    // A child one level down, or the tree is damaged: a child
                    // that is an ancestor made a WITH RECURSIVE walk endless
                    // (Q-R20). Its id in the error, not as a node to walk.
                    if (auto wrong = wrong_level(pv->node, v.node)) {
                        v.error = "the child " + *v.block_id + ": " + *wrong;
                        v.node = nullptr;
                        v.block_id.reset();
                    }
                }
                catch (...) {
                    v.error = "cannot read the child: " + error_text(std::current_exception());
                    try {
                        pv->node->for_each_child_id([&](std::size_t i, AnyID id) {
                            if (i == c) v.block_id = to_text(id);
                        });
                    }
                    catch (...) {
                    }
                }
                co_yield node_row(v, pi);
            }
        }
    }
}


// ---------------------------------------------------------------- packed_structs

struct StructRow {
    std::string store_id;
    Identifier snapshot_id;
    std::optional<Identifier> ctr_id;
    std::optional<Identifier> block_id;
    std::optional<std::int64_t> slot;
    std::optional<std::string> struct_type;
    std::optional<std::int64_t> offset;
    std::optional<std::int64_t> size;
    std::optional<std::int64_t> elements;
    std::optional<std::string> error;
    std::optional<Identifier> block_uid;
    std::optional<std::string> validation;
};

std::vector<StructRow> struct_rows(const Visit& v) {
    std::vector<StructRow> out;
    StructRow base{v.st->name(), Identifier{v.snapshot_id}, opt_ident(v.ctr_id), opt_ident(v.block_id), {}, {}, {}, {}, {}, {},
                   opt_ident(uid_of(v.node))};
    if (!v.node) {
        if (v.block_id) {
            base.error = v.error;
            out.push_back(base);
        }
        return out;
    }
    try {
        for (auto& s: v.node->packed_structs()) {
            auto r = base;
            r.slot = static_cast<std::int64_t>(s.slot);
            r.struct_type = s.type;
            r.offset = static_cast<std::int64_t>(s.offset);
            r.size = static_cast<std::int64_t>(s.size);
            if (s.elements) r.elements = static_cast<std::int64_t>(*s.elements);
            if (!s.validation.empty()) r.validation = s.validation;
            out.push_back(std::move(r));
        }
        // No slots are listed when the node's allocator itself is corrupt.
        if (out.empty()) {
            if (auto valid = v.node->validate(); !valid) {
                base.validation = memoria::to_string(valid.error());
                out.push_back(base);
            }
        }
    }
    catch (...) {
        base.error = "cannot read the packed structures: " + error_text(std::current_exception());
        out.push_back(base);
    }
    return out;
}


// ---------------------------------------------------------------- block_fields

struct Field {
    std::int64_t seq;
    std::optional<std::int64_t> parent_seq;
    std::string path;
    std::int64_t depth;
    std::string kind;
    std::optional<std::string> name;
    std::optional<std::string> type;
    std::optional<std::int64_t> idx;
    Value value;
    std::optional<std::int64_t> slot;
};

template <typename T> constexpr const char* type_name_of() { return "?"; }
template <> constexpr const char* type_name_of<int8_t>() { return "int8"; }
template <> constexpr const char* type_name_of<uint8_t>() { return "uint8"; }
template <> constexpr const char* type_name_of<int16_t>() { return "int16"; }
template <> constexpr const char* type_name_of<uint16_t>() { return "uint16"; }
template <> constexpr const char* type_name_of<int32_t>() { return "int32"; }
template <> constexpr const char* type_name_of<uint32_t>() { return "uint32"; }
template <> constexpr const char* type_name_of<int64_t>() { return "int64"; }
template <> constexpr const char* type_name_of<uint64_t>() { return "uint64"; }
#ifdef MMA_HAS_INT128
template <> constexpr const char* type_name_of<Int128T>() { return "int128"; }
template <> constexpr const char* type_name_of<UInt128T>() { return "uint128"; }
#endif
template <> constexpr const char* type_name_of<float>() { return "float"; }
template <> constexpr const char* type_name_of<double>() { return "double"; }
template <> constexpr const char* type_name_of<UUID>() { return "UUID"; }
template <> constexpr const char* type_name_of<UID64>() { return "UID64"; }
template <> constexpr const char* type_name_of<UID256>() { return "UID256"; }
template <> constexpr const char* type_name_of<UAcc64T>() { return "UAcc64"; }
template <> constexpr const char* type_name_of<UAcc128T>() { return "UAcc128"; }
template <> constexpr const char* type_name_of<UAcc192T>() { return "UAcc192"; }
template <> constexpr const char* type_name_of<UAcc256T>() { return "UAcc256"; }
template <> constexpr const char* type_name_of<CowBlockID<UID64>>() { return "CowBlockID<UID64>"; }
template <> constexpr const char* type_name_of<CowBlockID<UID256>>() { return "CowBlockID<UID256>"; }
template <> constexpr const char* type_name_of<CowBlockID<UUID>>() { return "CowBlockID<UUID>"; }

// The value as the text dump prints it.
template <typename T>
std::string dump_text(const T& v) {
    std::ostringstream ss;
    ::memoria::detail::OutputHelepr<T>::out(ss, v);
    return ss.str();
}

// Integers that fit i64 as integers, floating point as reals, the rest as the
// text the dump prints.
template <typename T>
Value field_value(const T& v) {
    if constexpr (std::is_same_v<T, uint64_t>) {
        if (v <= static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) return Value(static_cast<int64_t>(v));
        return Value(dump_text(v));
    }
    else if constexpr (std::is_integral_v<T> && sizeof(T) <= 8) {
        return Value(static_cast<int64_t>(v));
    }
    else if constexpr (std::is_floating_point_v<T>) {
        return Value(static_cast<double>(v));
    }
    else {
        return Value(dump_text(v));
    }
}

// The handler that turns the event stream into field rows. Groups, lines,
// structs, blocks and slots open a nesting level; values are leaves. A value
// event with count > 1 gives one row per element (idx is the element index); a
// BYTE_ARRAY value, a symbols event and as_uint8_array are one row with the
// elements as text (bytes as hex, other types space-separated).
class FieldRecorder final: public IBlockDataEventHandler {
    struct Frame {
        std::int64_t seq;
        std::string path;
        std::optional<std::int64_t> slot;
        std::int64_t lines = 0;
    };

    std::vector<Frame> stack_;
    std::vector<Field> out_;

    Field& add(std::string kind, std::optional<std::string> name, std::optional<std::string> type,
               std::optional<std::int64_t> idx, Value value, std::optional<std::int64_t> slot = std::nullopt) {
        Field f;
        f.seq = static_cast<std::int64_t>(out_.size());
        f.depth = static_cast<std::int64_t>(stack_.size());
        if (!stack_.empty()) {
            f.parent_seq = stack_.back().seq;
            f.slot = stack_.back().slot;
        }
        if (slot) f.slot = slot;
        std::string seg = name ? *name : kind;
        if (idx) seg += "[" + std::to_string(*idx) + "]";
        f.path = stack_.empty() ? seg : stack_.back().path + "/" + seg;
        f.kind = std::move(kind);
        f.name = std::move(name);
        f.type = std::move(type);
        f.idx = idx;
        f.value = std::move(value);
        out_.push_back(std::move(f));
        return out_.back();
    }

    void open(std::string kind, std::optional<std::string> name, std::optional<std::int64_t> idx = std::nullopt,
              Value value = {}, std::optional<std::int64_t> slot = std::nullopt) {
        auto& f = add(std::move(kind), std::move(name), std::nullopt, idx, std::move(value), slot);
        stack_.push_back(Frame{f.seq, f.path, f.slot});
    }

    void close() {
        if (!stack_.empty()) stack_.pop_back();
    }

    static std::optional<std::string> nm(const char* name) {
        if (!name) return std::nullopt;
        return std::string(name);
    }

    template <typename T>
    void values(const char* name, const T* v, size_t count, size_t kind) {
        if (kind == BYTE_ARRAY) {
            std::string text;
            if constexpr (sizeof(T) == 1 && std::is_integral_v<T>) {
                char buf[3];
                for (size_t c = 0; c < count; c++) {
                    std::snprintf(buf, sizeof(buf), "%02x", static_cast<unsigned>(static_cast<uint8_t>(v[c])));
                    text += buf;
                }
            }
            else {
                for (size_t c = 0; c < count; c++) {
                    if (c) text += ' ';
                    text += dump_text(v[c]);
                }
            }
            add("array", nm(name), std::string(type_name_of<T>()) + "[" + std::to_string(count) + "]", std::nullopt, Value(std::move(text)));
            return;
        }
        if (count == 1) {
            add("value", nm(name), type_name_of<T>(), std::nullopt, field_value(*v));
            return;
        }
        for (size_t c = 0; c < count; c++)
            add("value", nm(name), type_name_of<T>(), static_cast<std::int64_t>(c), field_value(v[c]));
    }

    template <typename T>
    void symbols_of(const char* name, const T* v, size_t count, size_t bits) {
        std::string text;
        char buf[24];
        for (size_t c = 0; c < count; c++) {
            auto s = static_cast<unsigned long long>(GetBits(v, c * bits, static_cast<int32_t>(bits)));
            if (bits > 4 && c) text += ' ';
            std::snprintf(buf, sizeof(buf), "%llx", s);
            text += buf;
        }
        add("array", nm(name), "symbols" + std::to_string(bits) + "[" + std::to_string(count) + "]", std::nullopt, Value(std::move(text)));
    }

public:
    std::vector<Field> take() { return std::move(out_); }

    // An event stream that ended with an exception: a last row with the error.
    void error(const std::string& message) {
        add("error", std::nullopt, std::nullopt, std::nullopt, Value(message));
    }

    void startBlock(const char* name, const void*) override { open("block", nm(name)); }
    void endBlock() override { close(); }

    void startLine(const char* name) override {
        std::int64_t i = 0;
        if (!stack_.empty()) i = stack_.back().lines++;
        open("line", nm(name), i);
    }
    void endLine() override { close(); }

    void startGroupWithAddr(const char* name, const void*) override { open("group", nm(name)); }
    void startGroup(const char* name, size_t elements) override {
        open("group", nm(name), std::nullopt, elements < SizeTMax ? Value(static_cast<std::int64_t>(elements)) : Value());
    }
    void endGroup() override { close(); }

    void startStruct() override { open("struct", std::nullopt); }
    void endStruct() override { close(); }

    void startSlot(size_t slot) override {
        open("slot", std::string("slot"), static_cast<std::int64_t>(slot), Value(), static_cast<std::int64_t>(slot));
    }
    void endSlot() override { close(); }

    void value(const char* name, const int8_t* v, size_t count, size_t kind) override { values(name, v, count, kind); }
    void value(const char* name, const uint8_t* v, size_t count, size_t kind) override { values(name, v, count, kind); }
    void value(const char* name, const int16_t* v, size_t count, size_t kind) override { values(name, v, count, kind); }
    void value(const char* name, const uint16_t* v, size_t count, size_t kind) override { values(name, v, count, kind); }
    void value(const char* name, const int32_t* v, size_t count, size_t kind) override { values(name, v, count, kind); }
    void value(const char* name, const uint32_t* v, size_t count, size_t kind) override { values(name, v, count, kind); }
    void value(const char* name, const int64_t* v, size_t count, size_t kind) override { values(name, v, count, kind); }
    void value(const char* name, const uint64_t* v, size_t count, size_t kind) override { values(name, v, count, kind); }
#ifdef MMA_HAS_INT128
    void value(const char* name, const Int128T* v, size_t count, size_t kind) override { values(name, v, count, kind); }
    void value(const char* name, const UInt128T* v, size_t count, size_t kind) override { values(name, v, count, kind); }
#endif
    void value(const char* name, const float* v, size_t count, size_t kind) override { values(name, v, count, kind); }
    void value(const char* name, const double* v, size_t count, size_t kind) override { values(name, v, count, kind); }
    void value(const char* name, const UUID* v, size_t count, size_t kind) override { values(name, v, count, kind); }
    void value(const char* name, const UID64* v, size_t count, size_t kind) override { values(name, v, count, kind); }
    void value(const char* name, const UID256* v, size_t count, size_t kind) override { values(name, v, count, kind); }
    void value(const char* name, const UAcc64T* v, size_t count, size_t kind) override { values(name, v, count, kind); }
    void value(const char* name, const UAcc128T* v, size_t count, size_t kind) override { values(name, v, count, kind); }
    void value(const char* name, const UAcc192T* v, size_t count, size_t kind) override { values(name, v, count, kind); }
    void value(const char* name, const UAcc256T* v, size_t count, size_t kind) override { values(name, v, count, kind); }
    void value(const char* name, const CowBlockID<UID64>* v, size_t count, size_t kind) override { values(name, v, count, kind); }
    void value(const char* name, const CowBlockID<UID256>* v, size_t count, size_t kind) override { values(name, v, count, kind); }
    void value(const char* name, const CowBlockID<UUID>* v, size_t count, size_t kind) override { values(name, v, count, kind); }

    void value(const char* name, const IDValue* v, size_t count, size_t) override {
        for (size_t c = 0; c < count; c++) {
            std::ostringstream ss;
            ss << v[c];
            add("value", nm(name), "id", count == 1 ? std::nullopt : std::optional<std::int64_t>(c), Value(ss.str()));
        }
    }

    void symbols(const char* name, const uint64_t* v, size_t count, size_t bits) override { symbols_of(name, v, count, bits); }
    void symbols(const char* name, const uint8_t* v, size_t count, size_t bits) override { symbols_of(name, v, count, bits); }

    void value(const char* name, const BlockDataValueProvider& p) override {
        auto n = p.size();
        bool each = p.isArray() || n != 1;
        for (size_t c = 0; c < n; c++)
            add("value", nm(name), "text", each ? std::optional<std::int64_t>(c) : std::nullopt, Value(p.value(c).to_std_string()));
    }

    void as_uint8_array(const char* name, size_t count, std::function<uint8_t(size_t)> fn) override {
        std::string text;
        char buf[3];
        for (size_t c = 0; c < count; c++) {
            std::snprintf(buf, sizeof(buf), "%02x", static_cast<unsigned>(fn(c)));
            text += buf;
        }
        add("array", nm(name), "uint8[" + std::to_string(count) + "]", std::nullopt, Value(std::move(text)));
    }
};

struct FieldRow {
    std::string store_id;
    Identifier snapshot_id;
    std::optional<Identifier> ctr_id;
    std::optional<Identifier> block_id;
    std::optional<std::int64_t> seq;
    std::optional<std::int64_t> parent_seq;
    std::optional<std::string> path;
    std::optional<std::int64_t> depth;
    std::optional<std::string> kind;
    std::optional<std::string> name;
    std::optional<std::string> type;
    std::optional<std::int64_t> idx;
    Value value;
    std::optional<std::int64_t> slot;
    std::optional<std::string> error;
    std::optional<Identifier> block_uid;
};

// The memory store as its file has it. A block's id there is the block's address
// in memory, assigned when the file is loaded, and its header field REFERENCES is
// its reference count plus the handles open on it in this process (reading the node
// opens one). This handler passes the node's events on with every block id written
// as the store's file writes it (the block's UID) and without REFERENCES, so the dump
// and the fields of a memory store node are the same in every read and every load
// of the file. blocks.refcount has the count.
class MemoryStoreView final: public IBlockDataEventHandler {
    IBlockDataEventHandler& t_;
    const UidIndex& ids_;
    std::size_t depth_ = 0;

public:
    MemoryStoreView(IBlockDataEventHandler& t, const UidIndex& ids): t_(t), ids_(ids) {}

    void startBlock(const char* n, const void* p) override { depth_++; t_.startBlock(n, p); }
    void endBlock() override { depth_--; t_.endBlock(); }
    void startLine(const char* n) override { depth_++; t_.startLine(n); }
    void endLine() override { depth_--; t_.endLine(); }
    void startGroupWithAddr(const char* n, const void* p) override { depth_++; t_.startGroupWithAddr(n, p); }
    void startGroup(const char* n, size_t e) override { depth_++; t_.startGroup(n, e); }
    void endGroup() override { depth_--; t_.endGroup(); }
    void startStruct() override { depth_++; t_.startStruct(); }
    void endStruct() override { depth_--; t_.endStruct(); }
    void startSlot(size_t slot) override { depth_++; t_.startSlot(slot); }
    void endSlot() override { depth_--; t_.endSlot(); }

    void value(const char* n, const int64_t* v, size_t c, size_t k) override {
        if (depth_ == 0 && n && std::string_view(n) == "REFERENCES") return;
        t_.value(n, v, c, k);
    }
    void value(const char* n, const int8_t* v, size_t c, size_t k) override { t_.value(n, v, c, k); }
    void value(const char* n, const uint8_t* v, size_t c, size_t k) override { t_.value(n, v, c, k); }
    void value(const char* n, const int16_t* v, size_t c, size_t k) override { t_.value(n, v, c, k); }
    void value(const char* n, const uint16_t* v, size_t c, size_t k) override { t_.value(n, v, c, k); }
    void value(const char* n, const int32_t* v, size_t c, size_t k) override { t_.value(n, v, c, k); }
    void value(const char* n, const uint32_t* v, size_t c, size_t k) override { t_.value(n, v, c, k); }
    void value(const char* n, const uint64_t* v, size_t c, size_t k) override { t_.value(n, v, c, k); }
#ifdef MMA_HAS_INT128
    void value(const char* n, const Int128T* v, size_t c, size_t k) override { t_.value(n, v, c, k); }
    void value(const char* n, const UInt128T* v, size_t c, size_t k) override { t_.value(n, v, c, k); }
#endif
    void value(const char* n, const IDValue* v, size_t c, size_t k) override { t_.value(n, v, c, k); }
    void value(const char* n, const float* v, size_t c, size_t k) override { t_.value(n, v, c, k); }
    void value(const char* n, const double* v, size_t c, size_t k) override { t_.value(n, v, c, k); }
    void value(const char* n, const UUID* v, size_t c, size_t k) override { t_.value(n, v, c, k); }
    void value(const char* n, const UID64* v, size_t c, size_t k) override { t_.value(n, v, c, k); }
    void value(const char* n, const UID256* v, size_t c, size_t k) override { t_.value(n, v, c, k); }
    void value(const char* n, const UAcc64T* v, size_t c, size_t k) override { t_.value(n, v, c, k); }
    void value(const char* n, const UAcc128T* v, size_t c, size_t k) override { t_.value(n, v, c, k); }
    void value(const char* n, const UAcc192T* v, size_t c, size_t k) override { t_.value(n, v, c, k); }
    void value(const char* n, const UAcc256T* v, size_t c, size_t k) override { t_.value(n, v, c, k); }
    void value(const char* n, const CowBlockID<UID64>* v, size_t c, size_t k) override { t_.value(n, v, c, k); }
    void value(const char* n, const CowBlockID<UID256>* v, size_t c, size_t k) override {
        std::vector<CowBlockID<UID256>> out(v, v + c);
        for (auto& id: out)
            if (auto it = ids_.persisted.find(id.as_any_id().to_u8().to_std_string()); it != ids_.persisted.end()) id = it->second;
        t_.value(n, out.data(), c, k);
    }
    void value(const char* n, const CowBlockID<UUID>* v, size_t c, size_t k) override { t_.value(n, v, c, k); }
    void symbols(const char* n, const uint64_t* v, size_t c, size_t b) override { t_.symbols(n, v, c, b); }
    void symbols(const char* n, const uint8_t* v, size_t c, size_t b) override { t_.symbols(n, v, c, b); }
    void value(const char* n, const BlockDataValueProvider& p) override { t_.value(n, p); }
    void as_uint8_array(const char* n, size_t c, std::function<uint8_t(size_t)> fn) override { t_.as_uint8_array(n, c, std::move(fn)); }
};

bool counts_handles(const InspectedStore& st) { return st.kind() == StoreKind::memory; }

// The node's event stream to `h`; on the memory store as its file has it.
// A node that fails its validation is not read: its structures' offsets are
// not to be trusted (Q-R20: a crash of block_fields, edges, dump_block on a
// node nodes.validation and checks reported).
void node_events(const Visit& v, IBlockDataEventHandler& h) {
    if (auto valid = v.node->validate(); !valid) {
        throw std::runtime_error("the node is damaged: " + memoria::to_string(valid.error()));
    }
    if (counts_handles(*v.st)) {
        auto ids = uid_index(v.st, v.snp);
        MemoryStoreView f(h, *ids);
        v.node->generate_data_events(f);
    }
    else {
        v.node->generate_data_events(h);
    }
}

std::vector<Field> node_fields(const Visit& v, std::optional<std::string>& error) {
    FieldRecorder rec;
    try {
        node_events(v, rec);
    }
    catch (...) {
        error = error_text(std::current_exception());
        rec.error(*error);
    }
    return rec.take();
}

std::vector<FieldRow> field_rows(const Visit& v) {
    std::vector<FieldRow> out;
    FieldRow base{v.st->name(), Identifier{v.snapshot_id}, opt_ident(v.ctr_id), opt_ident(v.block_id),
                  {}, {}, {}, {}, {}, {}, {}, {}, Value(), {}, {}, opt_ident(uid_of(v.node))};
    if (!v.node) {
        if (v.block_id) {
            base.error = v.error;
            out.push_back(base);
        }
        return out;
    }
    std::optional<std::string> err;
    auto fields = node_fields(v, err);
    out.reserve(fields.size());
    for (auto& f: fields) {
        auto r = base;
        r.seq = f.seq;
        r.parent_seq = f.parent_seq;
        r.path = std::move(f.path);
        r.depth = f.depth;
        r.kind = std::move(f.kind);
        r.name = std::move(f.name);
        r.type = std::move(f.type);
        r.idx = f.idx;
        r.value = std::move(f.value);
        r.slot = f.slot;
        if (r.kind == "error") r.error = err;
        out.push_back(std::move(r));
    }
    return out;
}


// ---------------------------------------------------------------- node_dump

struct DumpRow {
    std::string store_id;
    Identifier snapshot_id;
    std::optional<Identifier> ctr_id;
    std::optional<Identifier> block_id;
    std::optional<std::string> text;
    std::optional<std::string> error;
    std::optional<Identifier> block_uid;
};

DumpRow dump_row(const Visit& v) {
    DumpRow r{v.st->name(), Identifier{v.snapshot_id}, opt_ident(v.ctr_id), opt_ident(v.block_id), {}, v.error,
              opt_ident(uid_of(v.node))};
    if (v.node) {
        std::ostringstream ss;
        try {
            // TextBlockDumper as CtrBlock::describe() runs it, over node_events().
            TextBlockDumper dumper(ss);
            node_events(v, dumper);
            ss << "\n\n";
            r.text = ss.str();
        }
        catch (...) {
            r.text = ss.str();
            r.error = "the dump failed: " + error_text(std::current_exception());
        }
    }
    return r;
}


// ---------------------------------------------------------------- levels

std::string block_label(const Visit& v) {
    if (!v.node) return v.error ? "error: " + *v.error : std::string("unreadable");
    try {
        std::string s = v.node->is_leaf() ? "leaf" : "branch";
        s += " level " + std::to_string(v.node->level());
        if (v.node->is_root()) s += " root";
        return s;
    }
    catch (...) {
        return "unreadable";
    }
}

// The node an object id's key names in a snapshot (keys: see key_of()).
std::optional<Visit> find_node(const StorePtr& st, const std::string& snapshot_id, const std::string& key) {
    if (!st->snapshot(snapshot_id)) return std::nullopt;
    auto snp = open_or_null(*st, snapshot_id);
    if (!snp) return std::nullopt;
    CtrCache ctrs(snp);
    for (auto& id: blocks_of_key(st, snp, key))
        if (auto v = lookup(st, snp, id, ctrs)) return v;
    return std::nullopt;
}

std::generator<Visit> all_nodes(StorePtr st) {
    for (auto& r: st->snapshots()) {
        auto snp = open_or_null(*st, r.snapshot_id);
        if (!snp) continue;
        for (auto& e: snp->containers())
            for (auto&& v: walk_tree(st, snp, &e))
                if (v.block_id) co_yield v;
    }
}

class NodeObjects final: public ObjectLevel {
public:
    std::string_view kind() const override { return "node"; }
    std::generator<ObjectRow> all(StorePtr st) const override {
        for (auto&& v: all_nodes(st))
            co_yield ObjectRow{st->name(), "node", Identifier{node_object_id(v.snapshot_id, key_of(v))}, block_label(v)};
    }
    std::generator<ObjectRow> lookup(StorePtr st, std::string id) const override {
        auto p = parse_node_object_id(id);
        if (!p) co_return;
        if (auto v = find_node(st, p->first, p->second)) co_yield ObjectRow{st->name(), "node", Identifier{id}, block_label(*v)};
    }
};

class StructObjects final: public ObjectLevel {
    static std::generator<ObjectRow> of(StorePtr st, Visit v) {
        for (auto& r: struct_rows(v))
            if (r.slot)
                co_yield ObjectRow{st->name(), "packed_struct",
                                   Identifier{packed_struct_object_id(v.snapshot_id, key_of(v), static_cast<std::size_t>(*r.slot))},
                                   r.struct_type};
    }

public:
    std::string_view kind() const override { return "packed_struct"; }
    std::generator<ObjectRow> all(StorePtr st) const override {
        for (auto&& v: all_nodes(st))
            for (auto&& o: of(st, v)) co_yield o;
    }
    std::generator<ObjectRow> lookup(StorePtr st, std::string id) const override {
        auto p = parse_node_item_object_id(id);
        if (!p) co_return;
        auto v = find_node(st, p->snapshot_id, p->block_id);
        if (!v) co_return;
        for (auto&& o: of(st, *v))
            if (o.id.text == id) co_yield o;
    }
};

std::string field_label(const Field& f) {
    std::string s = f.path;
    if (!f.value.is_null()) s += " = " + f.value.to_display();
    return s;
}

// A node's fields with their edges: node -> field (the top level outside slots),
// packed_struct -> field (the top level inside a slot; the slot row is the packed
// struct itself and has no field edge), field -> field.
struct NodeFields {
    std::vector<Field> fields;
    std::vector<EdgeRow> edges;
    std::unordered_multimap<std::string, std::size_t> by_parent;   // parent object id -> edge
    std::unordered_map<std::string, std::size_t> by_child;         // child object id -> edge
};

std::shared_ptr<const NodeFields> make_node_fields(const Visit& v) {
    auto nf = std::make_shared<NodeFields>();
    if (!v.node || !v.block_id) return nf;
    std::optional<std::string> err;
    nf->fields = node_fields(v, err);
    auto& fields = nf->fields;
    auto& snp = v.snapshot_id;
    auto blk = key_of(v);
    auto& store = v.st->name();
    std::unordered_map<std::int64_t, std::int64_t> ords;   // parent seq -> next ord; -1 the node, -2 - slot a struct
    for (auto& f: fields) {
        if (f.kind == "slot") continue;
        auto fid = Identifier{field_object_id(snp, blk, f.seq)};
        auto parent = f.parent_seq;
        if (parent && fields[static_cast<std::size_t>(*parent)].kind == "slot") {
            auto slot = *fields[static_cast<std::size_t>(*parent)].idx;
            nf->edges.push_back(EdgeRow{store, "packed_struct", Identifier{packed_struct_object_id(snp, blk, static_cast<std::size_t>(slot))},
                                        "field", fid, ords[-2 - slot]++});
        }
        else if (parent) {
            nf->edges.push_back(EdgeRow{store, "field", Identifier{field_object_id(snp, blk, *parent)}, "field", fid, ords[*parent]++});
        }
        else {
            nf->edges.push_back(EdgeRow{store, "node", Identifier{node_object_id(snp, blk)}, "field", fid, ords[-1]++});
        }
    }
    for (std::size_t i = 0; i < nf->edges.size(); i++) {
        nf->by_parent.emplace(nf->edges[i].parent_id.text, i);
        nf->by_child.emplace(nf->edges[i].child_id.text, i);
    }
    return nf;
}

// The fields of the nodes looked up last in a snapshot, so that a recursive walk
// over field edges reads a node's event stream once per step, not once per field.
class FieldCache {
public:
    static constexpr std::size_t capacity = 256;

    std::shared_ptr<const NodeFields> get(const Visit& v) {
        {
            std::lock_guard lock(mutex_);
            for (auto it = lru_.begin(); it != lru_.end(); ++it)
                if (it->first == *v.block_id) {
                    lru_.splice(lru_.begin(), lru_, it);
                    return lru_.front().second;
                }
        }
        auto nf = make_node_fields(v);
        std::lock_guard lock(mutex_);
        lru_.emplace_front(*v.block_id, nf);
        while (lru_.size() > capacity) lru_.pop_back();
        return nf;
    }

private:
    std::mutex mutex_;
    std::list<std::pair<std::string, std::shared_ptr<const NodeFields>>> lru_;
};

std::shared_ptr<const NodeFields> cached_fields(const Visit& v) {
    if (!v.node || !v.block_id) return std::make_shared<NodeFields>();
    auto cache = std::static_pointer_cast<FieldCache>(
        v.snp->cached("introspect.nodes.fields", [] { return std::static_pointer_cast<void>(std::make_shared<FieldCache>()); }));
    return cache->get(v);
}

class FieldObjects final: public ObjectLevel {
public:
    std::string_view kind() const override { return "field"; }
    std::generator<ObjectRow> all(StorePtr st) const override {
        for (auto&& v: all_nodes(st)) {
            if (!v.node) continue;
            std::optional<std::string> err;
            for (auto& f: node_fields(v, err))
                co_yield ObjectRow{st->name(), "field", Identifier{field_object_id(v.snapshot_id, key_of(v), f.seq)}, field_label(f)};
        }
    }
    std::generator<ObjectRow> lookup(StorePtr st, std::string id) const override {
        auto p = parse_node_item_object_id(id);
        if (!p) co_return;
        auto v = find_node(st, p->snapshot_id, p->block_id);
        if (!v || !v->node) co_return;
        auto nf = cached_fields(*v);
        if (p->n >= 0 && p->n < static_cast<std::int64_t>(nf->fields.size()))
            co_yield ObjectRow{st->name(), "field", Identifier{id}, field_label(nf->fields[static_cast<std::size_t>(p->n)])};
    }
};

// container -> its root node
class ContainerToNode final: public EdgeLevel {
    static std::generator<EdgeRow> roots(StorePtr st, SnapshotPtr snp, const ContainerEntry* only) {
        for (auto& e: snp->containers()) {
            if (only && &e != only) continue;
            try {
                auto ctr = snp->find(e.ctr_id);
                if (!ctr) continue;
                auto root = key_of_node(*st, raw_read([&]{ return ctr->root_block(); }));
                co_yield EdgeRow{st->name(), "container", Identifier{container_object_id(snp->id(), e.ctr_id_text)},
                                 "node", Identifier{node_object_id(snp->id(), root)}, 0};
            }
            catch (...) {
            }
        }
    }

public:
    std::string_view parent_kind() const override { return "container"; }
    std::string_view child_kind() const override { return "node"; }
    std::generator<EdgeRow> all(StorePtr st) const override {
        for (auto& r: st->snapshots())
            if (auto snp = open_or_null(*st, r.snapshot_id))
                for (auto&& e: roots(st, snp, nullptr)) co_yield e;
    }
    std::generator<EdgeRow> children(StorePtr st, std::string parent_id) const override {
        auto p = parse_container_object_id(parent_id);
        if (!p || !st->snapshot(p->first)) co_return;
        auto snp = open_or_null(*st, p->first);
        if (!snp) co_return;
        if (auto* e = snp->container(p->second))
            for (auto&& r: roots(st, snp, e)) co_yield r;
    }
    std::generator<EdgeRow> parents(StorePtr st, std::string child_id) const override {
        auto p = parse_node_object_id(child_id);
        if (!p) co_return;
        auto v = find_node(st, p->first, p->second);
        if (!v || v->parent || !v->ctr_id) co_return;
        co_yield EdgeRow{st->name(), "container", Identifier{container_object_id(p->first, *v->ctr_id)}, "node", Identifier{child_id}, 0};
    }
};

// node -> child node
class NodeToNode final: public EdgeLevel {
    static EdgeRow edge(const StorePtr& st, const Visit& v) {
        return EdgeRow{st->name(), "node", Identifier{node_object_id(v.snapshot_id, key_of_block(st, v.snp, *v.parent))},
                       "node", Identifier{node_object_id(v.snapshot_id, key_of(v))}, *v.child_idx};
    }

public:
    std::string_view parent_kind() const override { return "node"; }
    std::string_view child_kind() const override { return "node"; }
    std::generator<EdgeRow> all(StorePtr st) const override {
        for (auto&& v: all_nodes(st))
            if (v.parent) co_yield edge(st, v);
    }
    std::generator<EdgeRow> children(StorePtr st, std::string parent_id) const override {
        auto p = parse_node_object_id(parent_id);
        if (!p) co_return;
        auto v = find_node(st, p->first, p->second);
        if (!v || !v->node) co_return;
        std::vector<EdgeRow> out;
        try {
            v->node->for_each_child_id([&](std::size_t i, AnyID id) {
                out.push_back(EdgeRow{st->name(), "node", Identifier{parent_id}, "node",
                                      Identifier{node_object_id(p->first, key_of_block(st, v->snp, to_text(id)))}, static_cast<std::int64_t>(i)});
            });
        }
        catch (...) {
        }
        for (auto& e: out) co_yield e;
    }
    std::generator<EdgeRow> parents(StorePtr st, std::string child_id) const override {
        auto p = parse_node_object_id(child_id);
        if (!p) co_return;
        auto v = find_node(st, p->first, p->second);
        if (v && v->parent) co_yield edge(st, *v);
    }
};

// node -> packed_struct
class NodeToStruct final: public EdgeLevel {
    static std::generator<EdgeRow> of(StorePtr st, Visit v) {
        std::int64_t ord = 0;
        auto parent = node_object_id(v.snapshot_id, key_of(v));
        for (auto& r: struct_rows(v))
            if (r.slot)
                co_yield EdgeRow{st->name(), "node", Identifier{parent}, "packed_struct",
                                 Identifier{packed_struct_object_id(v.snapshot_id, key_of(v), static_cast<std::size_t>(*r.slot))}, ord++};
    }

public:
    std::string_view parent_kind() const override { return "node"; }
    std::string_view child_kind() const override { return "packed_struct"; }
    std::generator<EdgeRow> all(StorePtr st) const override {
        for (auto&& v: all_nodes(st))
            for (auto&& e: of(st, v)) co_yield e;
    }
    std::generator<EdgeRow> children(StorePtr st, std::string parent_id) const override {
        auto p = parse_node_object_id(parent_id);
        if (!p) co_return;
        if (auto v = find_node(st, p->first, p->second))
            for (auto&& e: of(st, *v)) co_yield e;
    }
    std::generator<EdgeRow> parents(StorePtr st, std::string child_id) const override {
        auto p = parse_node_item_object_id(child_id);
        if (!p) co_return;
        if (auto v = find_node(st, p->snapshot_id, p->block_id))
            for (auto&& e: of(st, *v))
                if (e.child_id.text == child_id) co_yield e;
    }
};

class FieldEdges final: public EdgeLevel {
    std::string parent_kind_;

    // Which node an object id of the parent kind belongs to.
    std::optional<std::pair<std::string, std::string>> node_of(const std::string& id) const {
        if (parent_kind_ == "node") return parse_node_object_id(id);
        auto p = parse_node_item_object_id(id);
        if (!p) return std::nullopt;
        return std::pair{p->snapshot_id, p->block_id};
    }

public:
    explicit FieldEdges(std::string parent_kind): parent_kind_(std::move(parent_kind)) {}

    std::string_view parent_kind() const override { return parent_kind_; }
    std::string_view child_kind() const override { return "field"; }
    std::generator<EdgeRow> all(StorePtr st) const override {
        for (auto&& v: all_nodes(st)) {
            auto nf = make_node_fields(v);
            for (auto& e: nf->edges)
                if (e.parent_kind == parent_kind_) co_yield e;
        }
    }
    std::generator<EdgeRow> children(StorePtr st, std::string parent_id) const override {
        auto n = node_of(parent_id);
        if (!n) co_return;
        auto v = find_node(st, n->first, n->second);
        if (!v) co_return;
        auto nf = cached_fields(*v);
        std::vector<std::size_t> idx;
        auto [b, e] = nf->by_parent.equal_range(parent_id);
        for (auto it = b; it != e; ++it)
            if (nf->edges[it->second].parent_kind == parent_kind_) idx.push_back(it->second);
        std::sort(idx.begin(), idx.end());
        for (auto i: idx) co_yield nf->edges[i];
    }
    std::generator<EdgeRow> parents(StorePtr st, std::string child_id) const override {
        auto p = parse_node_item_object_id(child_id);
        if (!p) co_return;
        auto v = find_node(st, p->snapshot_id, p->block_id);
        if (!v) co_return;
        auto nf = cached_fields(*v);
        if (auto it = nf->by_child.find(child_id); it != nf->by_child.end() && nf->edges[it->second].parent_kind == parent_kind_)
            co_yield nf->edges[it->second];
    }
};

}

std::string node_object_id(std::string_view snapshot_id, std::string_view block_id) {
    std::string s(snapshot_id);
    s += '/';
    s += block_id;
    return s;
}

std::string packed_struct_object_id(std::string_view snapshot_id, std::string_view block_id, std::size_t slot) {
    return node_object_id(snapshot_id, block_id) + "/" + std::to_string(slot);
}

std::string field_object_id(std::string_view snapshot_id, std::string_view block_id, std::int64_t seq) {
    return node_object_id(snapshot_id, block_id) + "/" + std::to_string(seq);
}

std::optional<std::pair<std::string, std::string>> parse_node_object_id(std::string_view id) {
    auto slash = id.find('/');
    if (slash == std::string_view::npos || slash == 0 || slash + 1 == id.size()) return std::nullopt;
    auto block = id.substr(slash + 1);
    if (block.find('/') != std::string_view::npos) return std::nullopt;
    return std::pair{std::string(id.substr(0, slash)), std::string(block)};
}

std::optional<NodeItemId> parse_node_item_object_id(std::string_view id) {
    auto last = id.rfind('/');
    if (last == std::string_view::npos || last + 1 == id.size()) return std::nullopt;
    auto node = parse_node_object_id(id.substr(0, last));
    if (!node) return std::nullopt;
    std::int64_t n = 0;
    for (char ch: id.substr(last + 1)) {
        if (ch < '0' || ch > '9') return std::nullopt;
        n = n * 10 + (ch - '0');
    }
    return NodeItemId{node->first, node->second, n};
}

void add_node_levels(Levels& l) {
    l.add_object(std::make_shared<NodeObjects>());
    l.add_object(std::make_shared<StructObjects>());
    l.add_object(std::make_shared<FieldObjects>());
    l.add_edge(std::make_shared<ContainerToNode>());
    l.add_edge(std::make_shared<NodeToNode>());
    l.add_edge(std::make_shared<NodeToStruct>());
    l.add_edge(std::make_shared<FieldEdges>("node"));
    l.add_edge(std::make_shared<FieldEdges>("packed_struct"));
    l.add_edge(std::make_shared<FieldEdges>("field"));
}

void add_node_relations(Catalog& c, std::shared_ptr<const Registry> reg) {
    c.add(RowRelation<NodeRow>("nodes",
            "The B-tree nodes of every container, in preorder (children in child_idx order). Bind block_id for one "
            "node, parent_block_id for its children (the WITH RECURSIVE step; IS NULL gives the roots), ctr_id for "
            "one container's tree. A node that cannot be read is a row with the error.")
        .column("store_id", &NodeRow::store_id, "Store name.")
        .column("snapshot_id", &NodeRow::snapshot_id, "Snapshot the node is read in.")
        .column("ctr_id", &NodeRow::ctr_id, "Container whose tree the node is in.")
        .column("block_id", &NodeRow::block_id, "The node's block id; NULL when the container's root cannot be read.")
        .column("parent_block_id", &NodeRow::parent_block_id, "The parent node; NULL for a root.")
        .column("child_idx", &NodeRow::child_idx, "Position among the parent's children; NULL for a root.")
        .column("level", &NodeRow::level, "Tree level, 0 for a leaf.")
        .column("is_leaf", &NodeRow::is_leaf, "1 for a leaf.")
        .column("is_root", &NodeRow::is_root, "1 when the node's header marks it as a root.")
        .column("block_size", &NodeRow::block_size, "The block's memory block size in bytes.")
        .column("next_leaf_id", &NodeRow::next_leaf_id, "The next leaf, where the node records one; NULL otherwise.")
        .column("refcount", &NodeRow::refcount, "The block's reference count from the SWMR block counters; NULL when the "
                                                "store has none (other kinds, an unclean SWMR store).")
        .column("shared", ValueType::integer,
                [](const NodeRow& r) -> std::optional<std::int64_t> {
                    if (!r.block_id || !r.parents) return std::nullopt;
                    auto s = r.parents->contains(r.block_id->text);
                    if (!s) return std::nullopt;
                    return *s ? 1 : 0;
                },
                "1 when the parent snapshot has the same block (copy-on-write sharing), 0 when the block is new "
                "in this snapshot or the snapshot is a root; reads the parent snapshot's nodes once when read.")
        .column("error", &NodeRow::error, "Why the node could not be read; NULL when it could.")
        .column("block_uid", &NodeRow::block_uid, "The UID in the block's header: on the memory store unique per block "
                                                  "version and the same in every load of a dump (its block ids are memory "
                                                  "addresses); on SWMR shared by a block's copy-on-write versions; LMDB: the block id.")
        .column("validation", &NodeRow::validation, "Why the node fails load-time validation (its packed allocator, "
                                                    "metadata and stream structures, ErrorCode::CORRUPT_DATA); NULL when it passes.")
        .pattern({"store_id", "snapshot_id", "block_id"}, 3, 1)
        .pattern({"store_id", "snapshot_id", "parent_block_id"}, 10, 8)
        .pattern({"store_id", "snapshot_id", "ctr_id"}, 200, 100)
        .pattern({"store_id", "block_id"}, 2000, 3)
        .pattern({"store_id", "snapshot_id", "block_uid"}, 4, 1)
        .pattern({"store_id", "block_uid"}, 2100, 3)
        .pattern({"store_id", "snapshot_id"}, 2000, 1000)
        .pattern({"store_id"}, 50000, 30000)
        .pattern({}, 150000, 90000)
        .build([reg](const Bindings& b) -> std::generator<NodeRow> {
            for (auto&& r: node_rows(reg, b)) co_yield r;
        }));

    c.add(RowRelation<StructRow>("packed_structs",
            "The packed structures in a node's allocator: one row per non-empty slot (slots 0 to 4 are the root "
            "metadata, the streams follow). A node that cannot be read is a row with slot NULL and the error.")
        .column("store_id", &StructRow::store_id, "Store name.")
        .column("snapshot_id", &StructRow::snapshot_id, "Snapshot the node is read in.")
        .column("ctr_id", &StructRow::ctr_id, "Container of the node.")
        .column("block_id", &StructRow::block_id, "The node (nodes.block_id).")
        .column("slot", &StructRow::slot, "Allocator slot (block_fields.slot).")
        .column("struct_type", &StructRow::struct_type, "The structure's C++ type, without memoria::.")
        .column("offset", &StructRow::offset, "Bytes from the start of the block.")
        .column("size", &StructRow::size, "Bytes the allocator gives the slot.")
        .column("elements", &StructRow::elements, "The structure's size(), where it has one.")
        .column("error", &StructRow::error, "Why the node or its allocator could not be read; NULL when it could.")
        .column("block_uid", &StructRow::block_uid, "The node's block UID (nodes.block_uid).")
        .column("validation", &StructRow::validation, "Why the slot's structure fails load-time validation "
                                                      "(ErrorCode::CORRUPT_DATA); NULL when it passes. With slot NULL: "
                                                      "the node's allocator fails, and its slots are not listed.")
        .pattern({"store_id", "snapshot_id", "block_id"}, 10, 6)
        .pattern({"store_id", "snapshot_id", "block_uid"}, 11, 6)
        .pattern({"store_id", "block_uid"}, 2100, 18)
        .pattern({"store_id", "snapshot_id", "ctr_id"}, 1000, 600)
        .pattern({"store_id", "snapshot_id"}, 10000, 6000)
        .pattern({"store_id"}, 250000, 180000)
        .pattern({}, 750000, 540000)
        .build([reg](const Bindings& b) -> std::generator<StructRow> {
            for (auto&& v: select_nodes(reg, b, 10))
                for (auto& r: struct_rows(v)) co_yield r;
        }));

    c.add(RowRelation<FieldRow>("block_fields",
            "A node's data as its event stream (IBlockDataEventHandler), one row per event in stream order: kind "
            "block, group, line, struct and slot rows open a level (parent_seq of the rows inside), value and array "
            "rows are leaves. A value event of n elements gives n rows (idx 0 to n-1); byte arrays and symbol "
            "sequences are one array row with the elements as text. Needs block_id or ctr_id bound.")
        .column("store_id", &FieldRow::store_id, "Store name.")
        .column("snapshot_id", &FieldRow::snapshot_id, "Snapshot the node is read in.")
        .column("ctr_id", &FieldRow::ctr_id, "Container of the node.")
        .column("block_id", &FieldRow::block_id, "The node (nodes.block_id).")
        .column("seq", &FieldRow::seq, "Position in the node's event stream, from 0.")
        .column("parent_seq", &FieldRow::parent_seq, "seq of the enclosing block, group, line, struct or slot; NULL at the top.")
        .column("path", &FieldRow::path, "Names from the top, e.g. slot[5]/struct/DATA_TYPE_BUFFER/DATA/VALUES[17].")
        .column("depth", &FieldRow::depth, "Nesting depth, 0 at the top.")
        .column("kind", &FieldRow::kind, "block, group, line, struct, slot, value, array, error.")
        .column("name", &FieldRow::name, "The event's name; NULL for struct and error rows.")
        .column("type", &FieldRow::type, "Value type: int8 to uint64, float, double, UUID, UID64, UID256, UAccN, "
                                         "CowBlockID<..>, id, text; type[n] for an array row.")
        .column("idx", &FieldRow::idx, "Element index of a multi-element value, line number in its group, slot of a slot row.")
        .column("value", ValueType::integer, [](const FieldRow& r) { return r.value.as_integer(); },
                "The value when it is an integer that fits i64 (a group: its element count); NULL otherwise.")
        .column("text", ValueType::text,
                [](const FieldRow& r) -> std::optional<std::string> {
                    if (r.value.is_null()) return std::nullopt;
                    if (auto t = r.value.as_text()) return std::string(*t);
                    return r.value.to_display();
                },
                "The value as text: the text the dump prints for ids, UIDs, accumulators, large integers and "
                "provider values; decimal for integers and reals; the elements of an array row. NULL for levels.")
        .column("slot", &FieldRow::slot, "The allocator slot the row is in (packed_structs.slot); NULL outside slots.")
        .column("error", &FieldRow::error, "Why the stream ended early or the node could not be read; NULL otherwise.")
        .column("block_uid", &FieldRow::block_uid, "The node's block UID (nodes.block_uid).")
        .pattern({"store_id", "snapshot_id", "block_id"}, 500, 500)
        .pattern({"store_id", "snapshot_id", "block_uid"}, 501, 500)
        .pattern({"store_id", "block_uid"}, 2500, 1500)
        .pattern({"store_id", "snapshot_id", "ctr_id"}, 50000, 50000)
        .build([reg](const Bindings& b) -> std::generator<FieldRow> {
            for (auto&& v: select_nodes(reg, b, 16))
                for (auto& r: field_rows(v)) co_yield r;
        }));

    c.add(RowRelation<DumpRow>("node_dump",
            "The text dump of a node (TextBlockDumper), one row per node. With snapshot_id free, one row for each "
            "snapshot that has the block.")
        .column("store_id", &DumpRow::store_id, "Store name.")
        .column("snapshot_id", &DumpRow::snapshot_id, "Snapshot the node is read in.")
        .column("ctr_id", &DumpRow::ctr_id, "Container of the node.")
        .column("block_id", &DumpRow::block_id, "The node (nodes.block_id).")
        .column("text", &DumpRow::text, "The dump; NULL when the node cannot be read.")
        .column("error", &DumpRow::error, "Why the node could not be read or dumped; NULL when it could.")
        .column("block_uid", &DumpRow::block_uid, "The node's block UID (nodes.block_uid).")
        .pattern({"store_id", "snapshot_id", "block_id"}, 50, 1)
        .pattern({"store_id", "block_id"}, 3000, 3)
        .pattern({"store_id", "snapshot_id", "block_uid"}, 51, 1)
        .pattern({"store_id", "block_uid"}, 3100, 3)
        .pattern({"store_id", "snapshot_id", "ctr_id"}, 5000, 100)
        .build([reg](const Bindings& b) -> std::generator<DumpRow> {
            for (auto&& v: select_nodes(reg, b, 6)) co_yield dump_row(v);
        }));
}

}
