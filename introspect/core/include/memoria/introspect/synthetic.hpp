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

// Synthetic relations for tests and for `datascope --demo`: a deterministic forest
// shaped like the store hierarchy, with the same access patterns real relations have.
//
//   tnodes(id, parent_id, depth, child_idx, label, error)
//       patterns {id}, {parent_id}, {}; parent_id IS NULL selects the roots
//   edges(parent_kind, parent_id, child_kind, child_id, ord)
//       the generic edges shape: "forest" -> each root, "node" -> its children;
//       ids are identifiers ("forest", "n42"); patterns {parent_id}, {child_id}, {}
//   trange(start, count, value)
//       count rows from start; both columns must be bound (like raw_bytes)
//
// Every damage_every-th node is "damaged": its label is NULL and its error column says
// why, as a corrupt block would in `nodes`. Its children are still readable.

#include <memoria/introspect/catalog.hpp>

#include <atomic>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace memoria::introspect::synthetic {

struct Params {
    std::size_t nodes = 1000;
    std::size_t roots = 1;
    std::uint64_t seed = 1;
    std::size_t damage_every = 0;   // 0: no damaged nodes
    // The name of the edges relation; datascope uses "tedges" beside the store
    // relations, which have an edges relation of their own.
    std::string edges_name = "edges";
};

struct TNode {
    std::int64_t id;
    std::optional<std::int64_t> parent_id;
    std::int64_t depth;
    std::int64_t child_idx;
    std::optional<std::string> label;
    std::optional<std::string> error;
};

// The data behind the relations, for direct walks in tests.
class Forest {
public:
    explicit Forest(const Params& p);

    const std::vector<TNode>& nodes() const noexcept { return nodes_; }
    const TNode* node(std::int64_t id) const noexcept;
    const std::vector<std::int64_t>& children(std::int64_t id) const noexcept;
    const std::vector<std::int64_t>& roots() const noexcept { return roots_; }

    std::vector<std::int64_t> subtree(std::int64_t id) const;        // preorder, id first
    std::vector<std::int64_t> path_to_root(std::int64_t id) const;   // id first, root last

private:
    std::vector<TNode> nodes_;
    std::vector<std::vector<std::int64_t>> children_;
    std::vector<std::int64_t> roots_;
    std::vector<std::int64_t> none_;
};

// Rows each relation's sources produced and how often each was opened.
struct Counter {
    std::atomic<std::uint64_t> opens{0};
    std::atomic<std::uint64_t> rows{0};
    void reset() noexcept { opens = 0; rows = 0; }
};

struct Stats {
    Counter tnodes, edges, trange;
    // tnodes opens per pattern: {id}, {parent_id}, {}
    std::atomic<std::uint64_t> tnodes_by_pattern[3]{};
    void reset() noexcept {
        tnodes.reset(); edges.reset(); trange.reset();
        for (auto& c: tnodes_by_pattern) c = 0;
    }
};

struct SyntheticSet {
    std::shared_ptr<const Forest> forest;
    std::shared_ptr<Stats> stats;
    Catalog catalog;
};

SyntheticSet make_synthetic(const Params& p = {});

}
