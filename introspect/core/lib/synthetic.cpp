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

#include <memoria/introspect/row_relation.hpp>
#include <memoria/introspect/synthetic.hpp>

#include <charconv>
#include <generator>
#include <stdexcept>

namespace memoria::introspect::synthetic {

namespace {

std::uint64_t splitmix64(std::uint64_t x) noexcept {
    x += 0x9e3779b97f4a7c15ull;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ull;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebull;
    return x ^ (x >> 31);
}

const std::vector<std::string> words = {
    "amber", "basalt", "cedar", "delta", "ember", "fjord", "garnet", "harbor",
    "indigo", "juniper", "kelp", "lumen", "marble", "nickel", "onyx", "pollen",
};

struct Edge {
    std::string parent_kind;
    Identifier parent_id;
    std::string child_kind;
    Identifier child_id;
    std::int64_t ord;
};

Identifier node_ident(std::int64_t id) { return Identifier{"n" + std::to_string(id)}; }

// "n42" -> 42; anything else -> nullopt.
std::optional<std::int64_t> parse_node_ident(std::string_view s) {
    if (s.size() < 2 || s[0] != 'n') return std::nullopt;
    std::int64_t v{};
    auto r = std::from_chars(s.data() + 1, s.data() + s.size(), v);
    if (r.ec != std::errc{} || r.ptr != s.data() + s.size()) return std::nullopt;
    return v;
}

}

Forest::Forest(const Params& p) {
    if (p.roots == 0 && p.nodes > 0) throw std::invalid_argument("synthetic forest: nodes without roots");
    nodes_.reserve(p.nodes);
    children_.resize(p.nodes);
    for (std::size_t i = 0; i < p.nodes; i++) {
        auto id = static_cast<std::int64_t>(i);
        auto h = splitmix64(p.seed * 0x100000001b3ull + i);
        TNode n{id, std::nullopt, 0, 0, std::nullopt, std::nullopt};
        if (i < p.roots) {
            n.child_idx = id;
            roots_.push_back(id);
        }
        else {
            auto parent = static_cast<std::int64_t>(h % i);
            n.parent_id = parent;
            n.depth = nodes_[parent].depth + 1;
            n.child_idx = static_cast<std::int64_t>(children_[parent].size());
            children_[parent].push_back(id);
        }
        if (p.damage_every && i % p.damage_every == p.damage_every - 1)
            n.error = "synthetic damage: node " + std::to_string(i) + " is unreadable";
        else
            n.label = words[(h >> 32) % words.size()] + "-" + std::to_string(i);
        nodes_.push_back(std::move(n));
    }
}

const TNode* Forest::node(std::int64_t id) const noexcept {
    if (id < 0 || static_cast<std::size_t>(id) >= nodes_.size()) return nullptr;
    return &nodes_[id];
}

const std::vector<std::int64_t>& Forest::children(std::int64_t id) const noexcept {
    if (!node(id)) return none_;
    return children_[id];
}

std::vector<std::int64_t> Forest::subtree(std::int64_t id) const {
    std::vector<std::int64_t> out;
    if (!node(id)) return out;
    std::vector<std::int64_t> stack{id};
    while (!stack.empty()) {
        auto n = stack.back();
        stack.pop_back();
        out.push_back(n);
        auto& ch = children_[n];
        for (auto it = ch.rbegin(); it != ch.rend(); ++it) stack.push_back(*it);
    }
    return out;
}

std::vector<std::int64_t> Forest::path_to_root(std::int64_t id) const {
    std::vector<std::int64_t> out;
    for (auto* n = node(id); n; n = n->parent_id ? node(*n->parent_id) : nullptr) out.push_back(n->id);
    return out;
}

SyntheticSet make_synthetic(const Params& p) {
    auto forest = std::make_shared<const Forest>(p);
    auto stats = std::make_shared<Stats>();
    auto n = static_cast<double>(p.nodes);
    // A random recursive tree has one child per node on average, few nodes have many.
    double fanout = 2;
    std::uint64_t fanout_rows = 2;

    SyntheticSet set{forest, stats, {}};

    set.catalog.add(
        RowRelation<TNode>("tnodes", "Synthetic forest: one row per node.")
            .column("id", &TNode::id, "Node id, 0-based.")
            .column("parent_id", &TNode::parent_id, "Parent node id; NULL for a root.")
            .column("depth", &TNode::depth, "Distance from the root; 0 for a root.")
            .column("child_idx", &TNode::child_idx, "Position among the parent's children (among the roots for a root).")
            .column("label", &TNode::label, "Display label; NULL when the node is damaged.")
            .column("error", &TNode::error, "Why the node could not be read; NULL when it is fine.")
            .pattern({"id"}, 1, 1)
            .pattern({"parent_id"}, fanout + 2, fanout_rows)
            .pattern({}, n + 10, p.nodes)
            .build([forest, stats](const Bindings& b) -> std::generator<const TNode&> {
                stats->tnodes.opens++;
                if (auto* id = b.eq(0)) {
                    stats->tnodes_by_pattern[0]++;
                    if (auto* i = id->if_integer())
                        if (auto* node = forest->node(*i)) {
                            stats->tnodes.rows++;
                            co_yield *node;
                        }
                }
                else if (auto* parent = b.eq(1)) {
                    stats->tnodes_by_pattern[1]++;
                    if (parent->is_null()) {
                        for (auto r: forest->roots()) { stats->tnodes.rows++; co_yield *forest->node(r); }
                    }
                    else if (auto* i = parent->if_integer()) {
                        for (auto c: forest->children(*i)) { stats->tnodes.rows++; co_yield *forest->node(c); }
                    }
                }
                else {
                    stats->tnodes_by_pattern[2]++;
                    for (auto& node: forest->nodes()) { stats->tnodes.rows++; co_yield node; }
                }
            }));

    auto edge_rows = static_cast<std::uint64_t>(p.nodes);
    set.catalog.add(
        RowRelation<Edge>(p.edges_name,"Synthetic generic edges: the forest object to each root, each node to its children.")
            .column("parent_kind", &Edge::parent_kind, "Kind of the parent object: forest or node.")
            .column("parent_id", &Edge::parent_id, "Parent object id: forest, or n<id> for a node.")
            .column("child_kind", &Edge::child_kind, "Kind of the child object: node.")
            .column("child_id", &Edge::child_id, "Child object id: n<id>.")
            .column("ord", &Edge::ord, "Position among the parent's children.")
            .pattern({"child_id"}, 1, 1)
            .pattern({"parent_id"}, fanout + 2, fanout_rows)
            .pattern({}, n + 10, edge_rows)
            .build([forest, stats](const Bindings& b) -> std::generator<Edge> {
                stats->edges.opens++;
                auto edge_to = [&](const TNode& c) {
                    stats->edges.rows++;
                    if (c.parent_id) return Edge{"node", node_ident(*c.parent_id), "node", node_ident(c.id), c.child_idx};
                    return Edge{"forest", Identifier{"forest"}, "node", node_ident(c.id), c.child_idx};
                };
                if (auto* child = b.eq(3)) {
                    if (auto t = child->as_text())
                        if (auto id = parse_node_ident(*t))
                            if (auto* node = forest->node(*id)) co_yield edge_to(*node);
                }
                else if (auto* parent = b.eq(1)) {
                    auto t = parent->as_text();
                    if (t && *t == "forest") {
                        for (auto r: forest->roots()) co_yield edge_to(*forest->node(r));
                    }
                    else if (t) {
                        if (auto id = parse_node_ident(*t))
                            for (auto c: forest->children(*id)) co_yield edge_to(*forest->node(c));
                    }
                }
                else {
                    for (auto& node: forest->nodes()) co_yield edge_to(node);
                }
            }));

    struct RangeRow { std::int64_t start, count, value; };
    set.catalog.add(
        RowRelation<RangeRow>("trange", "Synthetic integer range: count rows from start; start and count must be bound.")
            .column("start", &RangeRow::start, "First value (bound).")
            .column("count", &RangeRow::count, "Number of rows, at most 1000000 (bound).")
            .column("value", &RangeRow::value, "start, start + 1, ...")
            .pattern({"start", "count"}, 10, 10)
            .build([stats](const Bindings& b) -> std::generator<RangeRow> {
                stats->trange.opens++;
                auto start = b.eq(0)->as_integer();
                auto count = b.eq(1)->as_integer();
                if (!start || !count) co_return;
                auto c = std::min<std::int64_t>(*count, 1'000'000);
                for (std::int64_t k = 0; k < c; k++) {
                    stats->trange.rows++;
                    co_yield RangeRow{*start, *count, *start + k};
                }
            }));

    return set;
}

}
