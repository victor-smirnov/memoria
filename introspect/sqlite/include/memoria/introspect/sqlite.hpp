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

// The SQLite engine adapter (docs/datascope-design.md, section 3): every Relation of a
// Catalog becomes an eponymous-only, read-only virtual table of the same name, so
// `SELECT * FROM tnodes` works without CREATE VIRTUAL TABLE.
//
// xBestIndex takes the usable `=`, `IS` and `IS NULL` constraints on columns (text
// columns only under BINARY collation), picks the cheapest access pattern whose bound
// columns are all among them, and reports that pattern's cost and row estimate; idxNum
// is the pattern index and idxStr lists the bound columns ("1:parent_id=",
// "1:parent_id IS", "1:parent_id ISNULL"), which EXPLAIN QUERY PLAN shows. A relation with no pattern inside the usable set refuses the plan
// (SQLITE_CONSTRAINT), so a table whose columns must be bound fails with "no query
// solution" instead of scanning. xFilter converts each bound value to the column type
// as column affinity would (text '5' to 5 for an integer column), passes the
// bindings to Relation::open() and omits SQLite's own check of those constraints.
// `col = NULL` selects nothing; `col IS NULL` binds a null value.
//
// An exception from a relation's open(), next() or column() fails the statement with
// its message. Data errors are not exceptions: they are rows (see relation.hpp).

#include <memoria/introspect/catalog.hpp>

#include <cstddef>
#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

struct sqlite3;

namespace memoria::introspect::sqlite {

struct SqlError: std::runtime_error {
    using std::runtime_error::runtime_error;
};

// Registers `r` as an eponymous virtual table on `db`. The module holds the relation
// (a RelationPtr), released when `db` closes. A module of the same name on `db` is
// replaced (SQLite's rule); Database below refuses duplicates instead.
void register_relation(sqlite3* db, RelationPtr r);
void register_catalog(sqlite3* db, const Catalog& catalog);

// The SQL type name for a column type: INTEGER, REAL, TEXT (text and identifier), BLOB.
std::string_view sql_type(ValueType t) noexcept;

// True when `sql` ends with a complete statement (sqlite3_complete): a shell reads
// lines until this holds.
bool is_complete(std::string_view sql);

struct ResultSet {
    std::vector<std::string> columns;
    std::vector<std::vector<Value>> rows;
    bool truncated = false;   // the statement had more rows than the limit
};

// An in-memory SQLite connection with catalogs registered on it. Not thread-safe:
// one Database per thread. Relations may be shared by many Databases.
//
// ATTACH and DETACH are refused (an authorizer), so a query cannot create or write
// files; tables in the in-memory database itself (CREATE TEMP TABLE) are allowed.
class Database {
public:
    Database();
    explicit Database(const Catalog& catalog);
    ~Database();

    Database(const Database&) = delete;
    Database& operator=(const Database&) = delete;

    // Registers every relation of `catalog`; std::invalid_argument when a name is
    // already registered on this connection (nothing is registered then).
    void add(const Catalog& catalog);

    // The relations registered here, in registration order.
    const Catalog& catalog() const noexcept { return catalog_; }

    sqlite3* handle() const noexcept { return db_; }

    // Runs every statement of `sql` in order and returns one ResultSet per statement
    // that has result columns. Keeps at most `limit` rows of each and stops reading a
    // statement there (lazy cursors: the rest is never produced). Throws SqlError.
    std::vector<ResultSet> run(std::string_view sql, std::size_t limit = std::numeric_limits<std::size_t>::max());

    // Streams the rows of each statement: `on_columns(names)` once per statement with
    // columns, then `on_row(values)` per row; on_row returns false to stop that
    // statement. Throws SqlError.
    template <typename OnColumns, typename OnRow>
    void stream(std::string_view sql, OnColumns&& on_columns, OnRow&& on_row);

private:
    struct StatementSink {
        virtual ~StatementSink() = default;
        virtual void columns(std::vector<std::string> names) = 0;
        virtual bool row(std::vector<Value> values) = 0;
    };
    void stream_impl(std::string_view sql, StatementSink& sink);

    sqlite3* db_{};
    Catalog catalog_;
};

template <typename OnColumns, typename OnRow>
void Database::stream(std::string_view sql, OnColumns&& on_columns, OnRow&& on_row) {
    struct Sink final: StatementSink {
        OnColumns& c;
        OnRow& r;
        Sink(OnColumns& c, OnRow& r): c(c), r(r) {}
        void columns(std::vector<std::string> names) override { c(std::move(names)); }
        bool row(std::vector<Value> values) override { return r(std::move(values)); }
    } sink(on_columns, on_row);
    stream_impl(sql, sink);
}

}
