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

#include <memoria/datascope/session.hpp>

#ifdef MEMORIA_DATASCOPE_STORES
#include <memoria/introspect/store/relations.hpp>
#ifdef MEMORIA_DATASCOPE_ENGINE
#include <memoria/datascope/sql_tables.hpp>
#endif
#endif

namespace memoria::datascope {

std::string_view stores_not_available() noexcept {
#ifdef MEMORIA_DATASCOPE_STORES
    return "store inspection is not available in this session (it was started without the store relations)";
#else
    return "store inspection is not available yet: this build has no stores (BUILD_CORE_ONLY); "
           "it has only the synthetic relations (--demo)";
#endif
}

Session::Session(const SessionOptions& opts): snapshot_cache_(opts.snapshot_cache) {
    db_ = std::make_unique<SqlDatabase>();
#ifdef MEMORIA_DATASCOPE_STORES
    if (opts.stores) {
        registry_ = std::make_shared<introspect::store::Registry>();
        auto c = introspect::store::make_store_catalog(registry_);
#ifdef MEMORIA_DATASCOPE_ENGINE
        add_sql_table_relations(c, registry_);
#endif
        db_->add(c);
    }
#endif
    if (opts.demo) {
        auto params = opts.demo_params;
        if (has_stores()) params.edges_name = "tedges";
        demo_ = introspect::synthetic::make_synthetic(params);
        db_->add(demo_->catalog);
    }
}

bool Session::has_stores() const noexcept {
#ifdef MEMORIA_DATASCOPE_STORES
    return registry_ != nullptr;
#else
    return false;
#endif
}

std::vector<StoreInfo> Session::stores() const {
    std::vector<StoreInfo> out;
#ifdef MEMORIA_DATASCOPE_STORES
    if (registry_)
        for (auto& s: registry_->list())
            out.push_back(StoreInfo{s->name(), s->path(), std::string(introspect::store::to_string(s->kind())), s->profile(), s->shared_lock()});
#endif
    return out;
}

StoreInfo Session::open_store(std::string_view name, std::string_view path, bool shared_lock) {
    if (name.empty()) throw std::invalid_argument("open: a store needs a name (open <name>=<path>)");
    if (path.empty()) throw std::invalid_argument("open: a store needs a path (open <name>=<path>)");
#ifdef MEMORIA_DATASCOPE_STORES
    if (registry_) {
        introspect::store::OpenOptions o;
        o.shared_lock = shared_lock;
        o.snapshot_cache = snapshot_cache_;
        auto s = registry_->open(name, path, o);
        return StoreInfo{s->name(), s->path(), std::string(introspect::store::to_string(s->kind())), s->profile(), s->shared_lock()};
    }
#endif
    (void)shared_lock;
    throw NotAvailable(std::string(stores_not_available()));
}

BlockDump Session::dump_block(std::string_view store, std::string_view block_id, std::optional<std::string_view> snapshot_id) const {
    bool open = false;
    for (auto& st: stores())
        if (st.name == store) open = true;
    if (!open) throw std::invalid_argument("dump_block: no store named " + std::string(store) + " is open");
    auto rel = catalog().get("node_dump");
    if (!rel) throw NotAvailable(std::string(stores_not_available()));

    // node_dump: store_id, snapshot_id, ctr_id, block_id, text, error, block_uid.
    // The id is a block id or a block UID (stable across loads of a memory store).
    // A dump prints a Cow block id without its COW<...> wrapper; that form works too.
    auto open_by = [&](std::size_t col, std::string id) {
        introspect::Bindings b;
        b.bind(0, introspect::Value(std::string(store)));
        if (snapshot_id) b.bind(1, introspect::Value::identifier(*snapshot_id));
        b.bind(col, introspect::Value::identifier(id));
        return rel->open(b);
    };
    std::vector<std::string> forms{std::string(block_id)};
    if (block_id.starts_with("{")) forms.push_back("COW<" + std::string(block_id) + ">");
    std::unique_ptr<introspect::Cursor> cur;
    bool found = false;
    for (auto& id: forms)
        for (std::size_t col: {std::size_t{3}, std::size_t{6}}) {
            if (found) break;
            cur = open_by(col, id);
            found = cur->next();
        }
    if (!found) {
        throw std::invalid_argument("dump_block: store " + std::string(store) + " has no node " + std::string(block_id) +
                                    (snapshot_id ? " in snapshot " + std::string(*snapshot_id) : std::string(" in any snapshot")));
    }
    auto text_of = [&](std::size_t i) {
        auto v = cur->column(i);
        auto t = v.as_text();
        return t ? std::string(*t) : std::string();
    };
    auto err = cur->column(5);
    if (!err.is_null()) throw std::invalid_argument("dump_block: " + std::string(*err.as_text()));
    return BlockDump{std::string(store), text_of(1), text_of(2), text_of(3), text_of(4), text_of(6)};
}

void Session::close_store(std::string_view name) {
#ifdef MEMORIA_DATASCOPE_STORES
    if (registry_) {
        registry_->close(name);
        return;
    }
#endif
    throw std::invalid_argument("close: no store named " + std::string(name));
}

}
