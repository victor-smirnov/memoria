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

// datascope's SQL (docs/sql-engine-design.md 6.5, R4): Memoria's SQL engine with
// the introspection relations attached as external relations; in a build without
// it (BUILD_CORE_ONLY), SQLite with them as virtual tables.

#include <memoria/introspect/catalog.hpp>

#include <chrono>
#include <cstddef>
#include <limits>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace memoria::datascope {

struct SqlError: std::runtime_error {
    using std::runtime_error::runtime_error;
};

// Whether the text ends with a complete statement: a ';' outside quotes and comments.
bool is_complete(std::string_view sql);

struct ResultSet {
    std::vector<std::string> columns;
    std::vector<std::vector<introspect::Value>> rows;
    bool truncated = false;   // the statement had more rows than the limit
};

// The engine's name: "memoria" or "sqlite".
std::string_view sql_engine_name() noexcept;

class SqlDatabase {
public:
    SqlDatabase();
    ~SqlDatabase();

    SqlDatabase(const SqlDatabase&) = delete;
    SqlDatabase& operator=(const SqlDatabase&) = delete;

    // Attaches every relation of the catalog; std::invalid_argument when a name is
    // already here (nothing is attached then).
    void add(const introspect::Catalog& catalog);

    const introspect::Catalog& catalog() const noexcept { return catalog_; }

    // Stops the statements running (docs/sql-interrupt.md): request() from any
    // thread, also after the database is gone. The statement fails with
    // SqlError (57014), and so does each later statement of the same run() or
    // stream() until reset(), which a new request makes.
    class Interrupt {
    public:
        virtual ~Interrupt() = default;
        virtual void request() noexcept = 0;
        virtual void reset() noexcept = 0;
    };
    std::shared_ptr<Interrupt> interrupt() const;
    // Each following statement stops after `budget` from its start (0: none).
    void set_budget(std::chrono::milliseconds budget);

    // Runs every statement of `sql` in order and returns one ResultSet per statement
    // with result columns, at most `limit` rows each. Throws SqlError.
    std::vector<ResultSet> run(std::string_view sql, std::size_t limit = std::numeric_limits<std::size_t>::max());

    // Streams each statement's rows: on_columns(names) once per statement with
    // columns, then on_row(values) per row (false stops that statement). Throws SqlError.
    template <typename OnColumns, typename OnRow>
    void stream(std::string_view sql, OnColumns&& on_columns, OnRow&& on_row)
    {
        struct Sink final: StatementSink {
            OnColumns& c;
            OnRow& r;
            Sink(OnColumns& c, OnRow& r): c(c), r(r) {}
            void columns(std::vector<std::string> names) override { c(std::move(names)); }
            bool row(std::vector<introspect::Value> values) override { return r(std::move(values)); }
        } sink(on_columns, on_row);
        stream_impl(sql, sink);
    }

private:
    struct StatementSink {
        virtual ~StatementSink() = default;
        virtual void columns(std::vector<std::string> names) = 0;
        virtual bool row(std::vector<introspect::Value> values) = 0;
    };
    void stream_impl(std::string_view sql, StatementSink& sink);

    struct Impl;
    std::unique_ptr<Impl> impl_;
    introspect::Catalog catalog_;
};

}
