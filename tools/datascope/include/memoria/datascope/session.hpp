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

// A datascope session: the catalog of relations, the SQLite connection over it and
// the stores opened for inspection. The shell and the MCP server share this.
//
// The store relations (stores, snapshots, containers, checks, edges, ...) are
// registered once, at construction, and read the session's store registry through
// their store_id column: opening a store adds rows, not tables. A build without the
// stores (BUILD_CORE_ONLY) has only the synthetic relations.

#include <memoria/introspect/sqlite.hpp>
#include <memoria/introspect/synthetic.hpp>

namespace memoria::introspect::store {
class Registry;
}

#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace memoria::datascope {

// A feature the design has and this build or session does not have.
struct NotAvailable: std::runtime_error {
    using std::runtime_error::runtime_error;
};

struct SessionOptions {
    // The synthetic relations (tnodes, edges, trange) for trying the tool and for
    // tests. Beside the store relations the synthetic edges are named tedges.
    bool demo = false;
    introspect::synthetic::Params demo_params{};

    // The store relations and the store registry (when the build has them).
    bool stores = true;
    // Open snapshots kept per store, so joins do not reopen them per row.
    std::size_t snapshot_cache = 32;
};

struct StoreInfo {
    std::string name;
    std::string path;
    std::string kind;
    std::string profile;
    bool shared_lock = false;
};

// One node's text dump (the node_dump relation).
struct BlockDump {
    std::string store;
    std::string snapshot_id;
    std::string ctr_id;
    std::string block_id;
    std::string text;
    std::string block_uid;
};

class Session {
public:
    explicit Session(const SessionOptions& opts = {});

    introspect::sqlite::Database& db() noexcept { return *db_; }
    const introspect::Catalog& catalog() const noexcept { return db_->catalog(); }
    const introspect::synthetic::SyntheticSet* demo() const noexcept { return demo_ ? &*demo_ : nullptr; }

    // True when this session has the store relations.
    bool has_stores() const noexcept;

    // Stores opened for inspection, in the order they were opened.
    std::vector<StoreInfo> stores() const;

    // Opens the store at `path` for inspection under `name` (`open <name>=<path>` and
    // `.open <name> <path>` in the CLI, open_store in MCP): detects its kind, opens it
    // so that nothing writes to it, and adds it to the registry the store relations
    // read. shared_lock takes flock(LOCK_SH) on an SWMR store, which fails while a
    // writer has it open. Throws NotAvailable without store relations,
    // std::invalid_argument for a bad name or file, and the store's error when it
    // cannot be opened.
    StoreInfo open_store(std::string_view name, std::string_view path, bool shared_lock = false);
    void close_store(std::string_view name);

    // The text dump of a node of an open store, read in `snapshot_id`, or, when it
    // is not given, in the first snapshot of the history (preorder) that has the
    // block. `block_id` is a block id or a block UID (nodes.block_uid), which is
    // the id to quote across processes for a memory store. Throws std::invalid_argument when the store is not open, the block is
    // in no snapshot, or the node cannot be read.
    BlockDump dump_block(std::string_view store, std::string_view block_id,
                         std::optional<std::string_view> snapshot_id = std::nullopt) const;

    // The store registry (introspect/store/registry.hpp); null without store relations.
    const std::shared_ptr<introspect::store::Registry>& registry() const noexcept { return registry_; }

private:
    std::optional<introspect::synthetic::SyntheticSet> demo_;
    std::unique_ptr<introspect::sqlite::Database> db_;
    std::size_t snapshot_cache_;
    std::shared_ptr<introspect::store::Registry> registry_;
};

// The message open_store and the store tools give in a session without stores.
std::string_view stores_not_available() noexcept;

}
