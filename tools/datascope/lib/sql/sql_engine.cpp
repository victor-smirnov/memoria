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

// datascope's SQL on Memoria's SQL engine (docs/sql-engine-design.md 6.5, R4).

#include <memoria/datascope/sql.hpp>

#include <memoria/sql/database.hpp>
#include <memoria/sql/parser.hpp>
#include <memoria/sql/value.hpp>
#include <memoria/tables/introspect_relation.hpp>

#include <atomic>
#include <unordered_set>

namespace memoria::datascope {

namespace {

// A value of the engine as datascope's: booleans are integers (SQLite's), numeric
// an integer when integral, else a real.
introspect::Value value_of(const sql::Value& v)
{
    using sql::TypeId;
    if (v.null) return {};
    switch (v.type) {
        case TypeId::boolean: return introspect::Value(std::int64_t(v.b ? 1 : 0));
        case TypeId::int2:
        case TypeId::int4:
        case TypeId::int8:
        case TypeId::ubigint: return introspect::Value(std::int64_t(v.i));
        case TypeId::float4:
        case TypeId::float8: return introspect::Value(v.f);
        case TypeId::numeric: {
            // An integral numeric (sum of integers) is an integer, as SQLite's.
            const auto n = v.n.normalized();
            if (n.scale <= 0) {
                if (auto i = v.n.to_int64()) return introspect::Value(std::int64_t(*i));
            }
            return introspect::Value(v.n.to_double());
        }
        default: {
            auto t = sql::format(v);
            return t ? introspect::Value(std::move(*t)) : introspect::Value();
        }
    }
}

[[noreturn]] void fail(const Error& e)
{
    // The message and its SQLSTATE (an error's position, S1 of
    // docs/sql-session-messages-design.md, is the engine's, not shown here).
    const auto state = sql::sqlstate(e);
    throw SqlError(state == "XX000" ? to_string(e) : sql::sql_message(e) + " (SQLSTATE " + state + ")");
}

// The engine's interrupt plus a sticky flag: the engine's fails one
// statement, this one each later statement of the run (docs/sql-interrupt.md).
struct EngineInterrupt final: SqlDatabase::Interrupt {
    std::shared_ptr<sql::Interrupt> engine;
    std::atomic<bool> requested{false};

    explicit EngineInterrupt(std::shared_ptr<sql::Interrupt> e): engine(std::move(e)) {}
    void request() noexcept override {
        requested.store(true, std::memory_order_relaxed);
        engine->request();
    }
    void reset() noexcept override {
        requested.store(false, std::memory_order_relaxed);
        engine->clear();
    }
};

[[noreturn]] void canceled()
{
    throw SqlError("canceling statement due to user request (SQLSTATE 57014)");
}

}

struct SqlDatabase::Impl {
    sql::Database db;
    std::shared_ptr<EngineInterrupt> interrupt = std::make_shared<EngineInterrupt>(db.interrupt());
};

std::string_view sql_engine_name() noexcept { return "memoria"; }

SqlDatabase::SqlDatabase()
{
    auto db = sql::Database::open();
    if (!db) fail(db.error());
    impl_ = std::make_unique<Impl>(std::move(*db));
}

SqlDatabase::~SqlDatabase() = default;

std::shared_ptr<SqlDatabase::Interrupt> SqlDatabase::interrupt() const
{
    return impl_->interrupt;
}

void SqlDatabase::set_budget(std::chrono::milliseconds budget)
{
    impl_->interrupt->engine->set_budget(budget);
}

void SqlDatabase::add(const introspect::Catalog& catalog)
{
    std::unordered_set<std::string> names;
    for (const auto& r: catalog.relations()) {
        if (catalog_.find(r->name()) || !names.insert(r->name()).second) {
            throw std::invalid_argument("datascope: a relation named " + r->name() + " is already registered");
        }
    }
    for (const auto& r: catalog.relations()) {
        auto a = impl_->db.attach(r->name(), tables::introspect_relation(r));
        if (!a) fail(a.error());
    }
    catalog_.add_all(catalog);
}

void SqlDatabase::stream_impl(std::string_view text, StatementSink& sink)
{
    auto stmts = sql::parse_sql(text);
    if (!stmts) fail(stmts.error());
    for (const auto& s: *stmts) {
        if (impl_->interrupt->requested.load(std::memory_order_relaxed)) canceled();
        auto st = impl_->db.prepare(s->text);
        if (!st) fail(st.error());
        const std::size_t n = st->column_count();
        if (n == 0) {
            auto r = st->step();
            if (!r) fail(r.error());
            continue;
        }
        std::vector<std::string> names;
        for (std::size_t i = 0; i < n; i++) names.push_back(st->column_name(i));
        sink.columns(std::move(names));
        for (;;) {
            auto more = st->step();
            if (!more) fail(more.error());
            if (!*more) break;
            std::vector<introspect::Value> row;
            row.reserve(n);
            for (std::size_t i = 0; i < n; i++) row.push_back(value_of(st->column(i)));
            if (!sink.row(std::move(row))) break;
        }
    }
}

}
