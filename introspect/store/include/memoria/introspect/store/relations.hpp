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

// The store-level relations of Datascope (docs/datascope-design.md, step 3), over
// the stores of a Registry:
//
//   stores, superblocks, branches, snapshots, containers, ctr_properties,
//   ctr_references, checks, edges, objects, and the block relations
//
// Every relation has a store_id column (the registry name); a read with store_id
// free iterates all open stores, so the relations are registered once and opening
// a store adds rows, not tables. Cursors are lazy: a read walks only the stores,
// snapshots and containers its bindings select, and a container's node counts are
// computed only when one of those columns is read.
//
// The generic hierarchy (edges, objects) is a registry of levels. An ObjectLevel
// names the objects of one kind; an EdgeLevel links the objects of a parent kind
// to their children of a child kind. The levels done so far:
//
//   objects: store (id: the store name), snapshot (id: the snapshot id),
//            container (id: "<snapshot_id>/<ctr_id>", a container in one snapshot)
//   edges:   store -> snapshot (the history roots), snapshot -> snapshot (a
//            child in the history), snapshot -> container
//
// default_levels() also has the node, packed_struct and field levels of nodes.hpp
// (add_node_levels()); the edges and objects schemas stay as they are.

#include <memoria/introspect/catalog.hpp>
#include <memoria/introspect/store/registry.hpp>

#include <generator>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace memoria::introspect::store {

struct ObjectRow {
    std::string store_id;
    std::string kind;
    Identifier id;
    std::optional<std::string> label;
};

struct EdgeRow {
    std::string store_id;
    std::string parent_kind;
    Identifier parent_id;
    std::string child_kind;
    Identifier child_id;
    std::int64_t ord;
};

class ObjectLevel {
public:
    virtual ~ObjectLevel() = default;
    virtual std::string_view kind() const = 0;
    // Every object of this kind in the store.
    virtual std::generator<ObjectRow> all(StorePtr st) const = 0;
    // The object with this id; nothing when there is none.
    virtual std::generator<ObjectRow> lookup(StorePtr st, std::string id) const = 0;
};

class EdgeLevel {
public:
    virtual ~EdgeLevel() = default;
    virtual std::string_view parent_kind() const = 0;
    virtual std::string_view child_kind() const = 0;
    virtual std::generator<EdgeRow> all(StorePtr st) const = 0;
    // The edges from the parent object of parent_kind() with this id.
    virtual std::generator<EdgeRow> children(StorePtr st, std::string parent_id) const = 0;
    // The edges to the child object of child_kind() with this id.
    virtual std::generator<EdgeRow> parents(StorePtr st, std::string child_id) const = 0;
};

class Levels {
public:
    Levels& add_object(std::shared_ptr<const ObjectLevel> l) { objects_.push_back(std::move(l)); return *this; }
    Levels& add_edge(std::shared_ptr<const EdgeLevel> l) { edges_.push_back(std::move(l)); return *this; }

    const std::vector<std::shared_ptr<const ObjectLevel>>& objects() const noexcept { return objects_; }
    const std::vector<std::shared_ptr<const EdgeLevel>>& edges() const noexcept { return edges_; }

private:
    std::vector<std::shared_ptr<const ObjectLevel>> objects_;
    std::vector<std::shared_ptr<const EdgeLevel>> edges_;
};

// The store, snapshot and container levels.
Levels default_levels();

// The id of a container object and its parts.
std::string container_object_id(std::string_view snapshot_id, std::string_view ctr_id);
std::optional<std::pair<std::string, std::string>> parse_container_object_id(std::string_view id);

// The store relations, then the block relations (add_block_relations).
Catalog make_store_catalog(RegistryPtr registry, Levels levels = default_levels());

// The block-level relations (docs/datascope-design.md, step 5): blocks (SWMR and
// memory stores), block_map (Cow), allocation_map, allocation_pool,
// block_counters (SWMR), raw_bytes (any store file; file_pos and length bound).
void add_block_relations(Catalog& c, RegistryPtr registry);

}
