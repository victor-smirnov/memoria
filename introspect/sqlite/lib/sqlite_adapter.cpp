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

#include <memoria/introspect/sqlite.hpp>

#include <sqlite3.h>

#include <charconv>
#include <cstring>
#include <memory>
#include <string>

namespace memoria::introspect::sqlite {

namespace {

// The module's aux data: keeps the relation alive while the connection has the module.
struct ModuleAux {
    RelationPtr relation;
};

struct VTab: sqlite3_vtab {
    RelationPtr relation;
};

struct VCursor: sqlite3_vtab_cursor {
    std::unique_ptr<Cursor> cursor;
    bool eof = true;
    sqlite3_int64 rowid = 0;
};

VTab* vtab_of(sqlite3_vtab* v) { return static_cast<VTab*>(v); }
VCursor* cursor_of(sqlite3_vtab_cursor* c) { return static_cast<VCursor*>(c); }

void set_error(sqlite3_vtab* v, std::string_view msg) {
    sqlite3_free(v->zErrMsg);
    v->zErrMsg = sqlite3_mprintf("%.*s", static_cast<int>(msg.size()), msg.data());
}

std::string quote_ident(std::string_view s) {
    std::string out = "\"";
    for (char c: s) {
        if (c == '"') out += '"';
        out += c;
    }
    out += '"';
    return out;
}

Value from_sqlite(sqlite3_value* v) {
    switch (sqlite3_value_type(v)) {
        case SQLITE_INTEGER: return Value(static_cast<std::int64_t>(sqlite3_value_int64(v)));
        case SQLITE_FLOAT: return Value(sqlite3_value_double(v));
        case SQLITE_TEXT: {
            auto* p = reinterpret_cast<const char*>(sqlite3_value_text(v));
            return Value(std::string(p, static_cast<std::size_t>(sqlite3_value_bytes(v))));
        }
        case SQLITE_BLOB: {
            auto* p = static_cast<const std::uint8_t*>(sqlite3_value_blob(v));
            auto n = static_cast<std::size_t>(sqlite3_value_bytes(v));
            return Value(Bytes(p, p + n));
        }
        default: return Value();
    }
}

Value from_column(sqlite3_stmt* st, int i) {
    switch (sqlite3_column_type(st, i)) {
        case SQLITE_INTEGER: return Value(static_cast<std::int64_t>(sqlite3_column_int64(st, i)));
        case SQLITE_FLOAT: return Value(sqlite3_column_double(st, i));
        case SQLITE_TEXT: {
            auto* p = reinterpret_cast<const char*>(sqlite3_column_text(st, i));
            return Value(std::string(p, static_cast<std::size_t>(sqlite3_column_bytes(st, i))));
        }
        case SQLITE_BLOB: {
            auto* p = static_cast<const std::uint8_t*>(sqlite3_column_blob(st, i));
            auto n = static_cast<std::size_t>(sqlite3_column_bytes(st, i));
            return p ? Value(Bytes(p, p + n)) : Value(Bytes{});
        }
        default: return Value();
    }
}

void to_result(sqlite3_context* ctx, const Value& v) {
    switch (v.type()) {
        case ValueType::null: sqlite3_result_null(ctx); break;
        case ValueType::integer: sqlite3_result_int64(ctx, *v.if_integer()); break;
        case ValueType::real: sqlite3_result_double(ctx, *v.if_real()); break;
        case ValueType::text:
        case ValueType::identifier: {
            auto s = *v.as_text();
            sqlite3_result_text64(ctx, s.data(), s.size(), SQLITE_TRANSIENT, SQLITE_UTF8);
            break;
        }
        case ValueType::bytes: {
            auto& b = *v.if_bytes();
            sqlite3_result_blob64(ctx, b.data(), b.size(), SQLITE_TRANSIENT);
            break;
        }
    }
}

int x_connect(sqlite3* db, void* aux, int, const char* const*, sqlite3_vtab** out, char** err) {
    auto& rel = static_cast<ModuleAux*>(aux)->relation;
    std::string ddl = "CREATE TABLE x(";
    bool first = true;
    for (auto& c: rel->columns()) {
        if (!first) ddl += ", ";
        first = false;
        ddl += quote_ident(c.name);
        ddl += ' ';
        ddl += sql_type(c.type);
    }
    ddl += ")";
    int rc = sqlite3_declare_vtab(db, ddl.c_str());
    if (rc != SQLITE_OK) {
        *err = sqlite3_mprintf("datascope: cannot declare %s: %s", rel->name().c_str(), sqlite3_errmsg(db));
        return rc;
    }
    sqlite3_vtab_config(db, SQLITE_VTAB_INNOCUOUS);
    auto* v = new (std::nothrow) VTab{};
    if (!v) return SQLITE_NOMEM;
    v->relation = rel;
    *out = v;
    return SQLITE_OK;
}

int x_disconnect(sqlite3_vtab* v) {
    delete vtab_of(v);
    return SQLITE_OK;
}

bool text_like(ValueType t) { return t == ValueType::text || t == ValueType::identifier; }

int x_best_index(sqlite3_vtab* tab, sqlite3_index_info* info) {
    auto& rel = *vtab_of(tab)->relation;
    auto columns = rel.columns();

    // The first usable EQ or IS constraint on each column.
    ColumnSet available;
    std::vector<int> by_column(columns.size(), -1);
    for (int i = 0; i < info->nConstraint; i++) {
        auto& c = info->aConstraint[i];
        if (!c.usable || c.iColumn < 0) continue;
        if (c.op != SQLITE_INDEX_CONSTRAINT_EQ && c.op != SQLITE_INDEX_CONSTRAINT_IS &&
            c.op != SQLITE_INDEX_CONSTRAINT_ISNULL) continue;
        auto col = static_cast<std::size_t>(c.iColumn);
        if (col >= columns.size() || by_column[col] >= 0) continue;
        if (text_like(columns[col].type)) {
            const char* coll = sqlite3_vtab_collation(info, i);
            if (coll && sqlite3_stricmp(coll, "BINARY") != 0) continue;
        }
        by_column[col] = i;
        available.insert(col);
    }

    auto best = rel.best_pattern(available);
    if (!best) return SQLITE_CONSTRAINT;
    auto& p = rel.access_patterns()[*best];

    std::string idx;
    int argv = 0;
    for (auto col: p.bound.indices()) {
        int i = by_column[col];
        auto op = info->aConstraint[i].op;
        // ISNULL has no right-hand value, so no argv slot.
        if (op != SQLITE_INDEX_CONSTRAINT_ISNULL) info->aConstraintUsage[i].argvIndex = ++argv;
        info->aConstraintUsage[i].omit = 1;
        if (!idx.empty()) idx += ',';
        idx += std::to_string(col);
        idx += ':';
        idx += columns[col].name;
        idx += op == SQLITE_INDEX_CONSTRAINT_IS ? " IS" : op == SQLITE_INDEX_CONSTRAINT_ISNULL ? " ISNULL" : "=";
    }
    info->idxNum = static_cast<int>(*best);
    info->idxStr = sqlite3_mprintf("%s", idx.c_str());
    info->needToFreeIdxStr = 1;
    info->estimatedCost = p.cost;
    info->estimatedRows = static_cast<sqlite3_int64>(p.rows);
    if (!p.bound.empty() && p.rows <= 1) info->idxFlags |= SQLITE_INDEX_SCAN_UNIQUE;
    return SQLITE_OK;
}

int x_open(sqlite3_vtab*, sqlite3_vtab_cursor** out) {
    auto* c = new (std::nothrow) VCursor{};
    if (!c) return SQLITE_NOMEM;
    *out = c;
    return SQLITE_OK;
}

int x_close(sqlite3_vtab_cursor* c) {
    delete cursor_of(c);
    return SQLITE_OK;
}

int fail(sqlite3_vtab_cursor* c, std::string_view what, const std::exception& e) {
    auto& rel = *vtab_of(c->pVtab)->relation;
    set_error(c->pVtab, "datascope: " + rel.name() + ": " + std::string(what) + ": " + e.what());
    return SQLITE_ERROR;
}

int x_filter(sqlite3_vtab_cursor* vc, int idx_num, const char* idx_str, int argc, sqlite3_value** argv) {
    auto* c = cursor_of(vc);
    auto& rel = *vtab_of(vc->pVtab)->relation;
    c->cursor.reset();
    c->eof = true;
    c->rowid = 0;
    try {
        // idx_str: "col:name=", "col:name IS" or "col:name ISNULL" per bound column,
        // comma separated; each but ISNULL takes the next argv value.
        Bindings b;
        bool selects_nothing = false;
        std::string_view s = idx_str ? idx_str : "";
        int k = 0;
        while (!s.empty()) {
            auto end = s.find(',');
            auto item = s.substr(0, end);
            s = end == std::string_view::npos ? std::string_view{} : s.substr(end + 1);
            std::size_t col{};
            std::from_chars(item.data(), item.data() + item.size(), col);
            if (col >= rel.columns().size()) throw std::logic_error("bad column index in the plan");
            if (item.ends_with(" ISNULL")) {
                b.bind(col, Value());
                continue;
            }
            bool is_op = item.ends_with(" IS");
            if (k >= argc) throw std::logic_error("fewer values than bound columns in the plan");
            auto v = from_sqlite(argv[k++]);
            if (v.is_null() && !is_op) { selects_nothing = true; continue; }
            auto cv = coerce(v, rel.columns()[col].type);
            if (!cv) { selects_nothing = true; continue; }
            b.bind(col, std::move(*cv));
        }
        if (selects_nothing) return SQLITE_OK;
        if (static_cast<std::size_t>(idx_num) >= rel.access_patterns().size())
            throw std::logic_error("bad pattern index");
        c->cursor = rel.open(b);
        c->eof = !c->cursor->next();
    }
    catch (const std::exception& e) {
        c->cursor.reset();
        return fail(vc, "open", e);
    }
    return SQLITE_OK;
}

int x_next(sqlite3_vtab_cursor* vc) {
    auto* c = cursor_of(vc);
    if (!c->cursor) { c->eof = true; return SQLITE_OK; }
    try {
        c->eof = !c->cursor->next();
        c->rowid++;
    }
    catch (const std::exception& e) {
        c->eof = true;
        return fail(vc, "next", e);
    }
    return SQLITE_OK;
}

int x_eof(sqlite3_vtab_cursor* vc) { return cursor_of(vc)->eof ? 1 : 0; }

int x_column(sqlite3_vtab_cursor* vc, sqlite3_context* ctx, int i) {
    auto* c = cursor_of(vc);
    try {
        to_result(ctx, c->cursor->column(static_cast<std::size_t>(i)));
    }
    catch (const std::exception& e) {
        auto& rel = *vtab_of(vc->pVtab)->relation;
        std::string msg = "datascope: " + rel.name() + ": column: " + e.what();
        sqlite3_result_error(ctx, msg.c_str(), static_cast<int>(msg.size()));
    }
    return SQLITE_OK;
}

int x_rowid(sqlite3_vtab_cursor* vc, sqlite3_int64* out) {
    *out = cursor_of(vc)->rowid;
    return SQLITE_OK;
}

const sqlite3_module& module() {
    static const sqlite3_module m = [] {
        sqlite3_module x{};
        x.iVersion = 0;
        x.xCreate = nullptr;   // eponymous-only
        x.xConnect = x_connect;
        x.xBestIndex = x_best_index;
        x.xDisconnect = x_disconnect;
        x.xDestroy = x_disconnect;
        x.xOpen = x_open;
        x.xClose = x_close;
        x.xFilter = x_filter;
        x.xNext = x_next;
        x.xEof = x_eof;
        x.xColumn = x_column;
        x.xRowid = x_rowid;
        return x;
    }();
    return m;
}

int deny_attach(void*, int action, const char*, const char*, const char*, const char*) {
    return action == SQLITE_ATTACH || action == SQLITE_DETACH ? SQLITE_DENY : SQLITE_OK;
}

}

std::string_view sql_type(ValueType t) noexcept {
    switch (t) {
        case ValueType::integer: return "INTEGER";
        case ValueType::real: return "REAL";
        case ValueType::text:
        case ValueType::identifier: return "TEXT";
        case ValueType::bytes: return "BLOB";
        case ValueType::null: return "";
    }
    return "";
}

bool is_complete(std::string_view sql) {
    std::string s(sql);
    return sqlite3_complete(s.c_str()) != 0;
}

void register_relation(sqlite3* db, RelationPtr r) {
    auto* aux = new ModuleAux{std::move(r)};
    auto name = aux->relation->name();
    int rc = sqlite3_create_module_v2(db, name.c_str(), &module(), aux,
                                      [](void* p) { delete static_cast<ModuleAux*>(p); });
    // On failure SQLite has already called the destructor on aux.
    if (rc != SQLITE_OK) throw SqlError("datascope: cannot register " + name + ": " + sqlite3_errstr(rc));
}

void register_catalog(sqlite3* db, const Catalog& catalog) {
    for (auto& r: catalog.relations()) register_relation(db, r);
}

Database::Database() {
    int rc = sqlite3_open_v2(":memory:", &db_, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_NOMUTEX, nullptr);
    if (rc != SQLITE_OK) {
        std::string msg = db_ ? sqlite3_errmsg(db_) : sqlite3_errstr(rc);
        sqlite3_close(db_);
        db_ = nullptr;
        throw SqlError("datascope: cannot open an in-memory database: " + msg);
    }
    sqlite3_extended_result_codes(db_, 1);
    sqlite3_db_config(db_, SQLITE_DBCONFIG_DEFENSIVE, 1, nullptr);
    sqlite3_db_config(db_, SQLITE_DBCONFIG_TRUSTED_SCHEMA, 0, nullptr);
    sqlite3_set_authorizer(db_, deny_attach, nullptr);
}

Database::Database(const Catalog& catalog): Database() { add(catalog); }

Database::~Database() { sqlite3_close_v2(db_); }

void Database::add(const Catalog& catalog) {
    for (auto& r: catalog.relations())
        if (catalog_.find(r->name()))
            throw std::invalid_argument("datascope: relation " + r->name() + " is already registered on this connection");
    Catalog merged = catalog_;
    merged.add_all(catalog);   // also refuses duplicates inside `catalog`
    register_catalog(db_, catalog);
    catalog_ = std::move(merged);
}

void Database::stream_impl(std::string_view sql, StatementSink& sink) {
    const char* p = sql.data();
    const char* end = sql.data() + sql.size();
    while (p < end) {
        sqlite3_stmt* st = nullptr;
        const char* tail = nullptr;
        int rc = sqlite3_prepare_v2(db_, p, static_cast<int>(end - p), &st, &tail);
        if (rc != SQLITE_OK) throw SqlError(sqlite3_errmsg(db_));
        p = tail;
        if (!st) continue;   // whitespace or a comment
        std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> guard(st, sqlite3_finalize);

        int n = sqlite3_column_count(st);
        if (n > 0) {
            std::vector<std::string> names;
            for (int i = 0; i < n; i++) names.emplace_back(sqlite3_column_name(st, i));
            sink.columns(std::move(names));
        }
        while (true) {
            rc = sqlite3_step(st);
            if (rc == SQLITE_DONE) break;
            if (rc != SQLITE_ROW) throw SqlError(sqlite3_errmsg(db_));
            std::vector<Value> row;
            row.reserve(static_cast<std::size_t>(n));
            for (int i = 0; i < n; i++) row.push_back(from_column(st, i));
            if (!sink.row(std::move(row))) break;
        }
    }
}

std::vector<ResultSet> Database::run(std::string_view sql, std::size_t limit) {
    std::vector<ResultSet> out;
    stream(sql,
        [&](std::vector<std::string> names) { out.push_back(ResultSet{std::move(names), {}, false}); },
        [&](std::vector<Value> row) {
            auto& rs = out.back();
            if (rs.rows.size() >= limit) {
                rs.truncated = true;
                return false;
            }
            rs.rows.push_back(std::move(row));
            return true;
        });
    return out;
}

}
