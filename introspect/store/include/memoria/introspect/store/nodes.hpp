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

// The node-level relations of Datascope (docs/datascope-design.md, step 4), over
// the stores of a Registry, for every store kind:
//
//   nodes           the B-tree nodes of every container
//   packed_structs  the packed structures in a node's allocator, by slot
//   block_fields    a node's data event stream (IBlockDataEventHandler), one row
//                   per event, nested through parent_seq
//   node_dump       the text dump of a node (TextBlockDumper)
//
// A node is read in one snapshot. Walking a container's tree needs nothing but the
// container; a lookup by block id goes through the snapshot's node index (block id
// -> container, parent, child index), built on the first such lookup by reading the
// snapshot's branch nodes once, and kept while the snapshot stays open.
//
// The levels these relations add to edges and objects (object ids):
//
//   node           "<snapshot_id>/<block_id>"
//   packed_struct  "<snapshot_id>/<block_id>/<slot>"
//   field          "<snapshot_id>/<block_id>/<seq>"   (block_fields.seq)
//
//   container -> node (its root), node -> node (child_idx order), node ->
//   packed_struct (slot order), node -> field (fields outside any slot: the node
//   header), packed_struct -> field (the top-level fields of the slot), field ->
//   field (block_fields.parent_seq).

#include <memoria/introspect/catalog.hpp>
#include <memoria/introspect/store/registry.hpp>
#include <memoria/introspect/store/relations.hpp>

#include <memory>
#include <optional>
#include <string>
#include <string_view>

namespace memoria::introspect::store {

// Adds nodes, packed_structs, block_fields and node_dump.
void add_node_relations(Catalog& c, std::shared_ptr<const Registry> reg);

// Adds the node, packed_struct and field levels.
void add_node_levels(Levels& l);

std::string node_object_id(std::string_view snapshot_id, std::string_view block_id);
std::string packed_struct_object_id(std::string_view snapshot_id, std::string_view block_id, std::size_t slot);
std::string field_object_id(std::string_view snapshot_id, std::string_view block_id, std::int64_t seq);

// "<snapshot_id>/<block_id>" -> both parts.
std::optional<std::pair<std::string, std::string>> parse_node_object_id(std::string_view id);

// "<snapshot_id>/<block_id>/<n>" -> the node's parts and n.
struct NodeItemId {
    std::string snapshot_id;
    std::string block_id;
    std::int64_t n;
};
std::optional<NodeItemId> parse_node_item_object_id(std::string_view id);

}
