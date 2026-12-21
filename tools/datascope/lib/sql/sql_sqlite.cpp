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

// datascope's SQL over SQLite (a build without the SQL engine).

#include <memoria/datascope/sql.hpp>
#include <memoria/introspect/sqlite.hpp>

#include <sqlite3.h>

#include <atomic>
#include <chrono>

namespace memoria::datascope {

namespace {

// SQLite's progress handler polls it (docs/sql-interrupt.md): a request, or the
// run's deadline, interrupts the statement (SQLITE_INTERRUPT). The budget
// bounds a whole run() or stream() here, not each statement.
struct SqliteInterrupt final: SqlDatabase::Interrupt {
    std::atomic<bool> requested{false};
    std::atomic<int64_t> budget_ms{0};
    std::chrono::steady_clock::time_point deadline{std::chrono::steady_clock::time_point::max()};
    bool timed_out{};

    void request() noexcept override { requested.store(true, std::memory_order_relaxed); }
    void reset() noexcept override { requested.store(false, std::memory_order_relaxed); }

    static int progress(void* self) noexcept {
        auto& i = *static_cast<SqliteInterrupt*>(self);
        if (i.requested.load(std::memory_order_relaxed)) return 1;
        if (i.deadline != std::chrono::steady_clock::time_point::max() && std::chrono::steady_clock::now() >= i.deadline) {
            i.timed_out = true;
            return 1;
        }
        return 0;
    }
};

}

struct SqlDatabase::Impl {
    introspect::sqlite::Database db;
    std::shared_ptr<SqliteInterrupt> interrupt = std::make_shared<SqliteInterrupt>();

    Impl() { sqlite3_progress_handler(db.handle(), 1000, &SqliteInterrupt::progress, interrupt.get()); }
};

std::string_view sql_engine_name() noexcept { return "sqlite"; }

SqlDatabase::SqlDatabase(): impl_(std::make_unique<Impl>()) {}
SqlDatabase::~SqlDatabase() = default;

std::shared_ptr<SqlDatabase::Interrupt> SqlDatabase::interrupt() const
{
    return impl_->interrupt;
}

void SqlDatabase::set_budget(std::chrono::milliseconds budget)
{
    impl_->interrupt->budget_ms.store(budget.count() > 0 ? budget.count() : 0, std::memory_order_relaxed);
}

void SqlDatabase::add(const introspect::Catalog& catalog)
{
    impl_->db.add(catalog);
    catalog_.add_all(catalog);
}

void SqlDatabase::stream_impl(std::string_view sql, StatementSink& sink)
{
    auto& intr = *impl_->interrupt;
    if (intr.requested.load(std::memory_order_relaxed)) {
        throw SqlError("canceling statement due to user request (SQLSTATE 57014)");
    }
    const auto budget = intr.budget_ms.load(std::memory_order_relaxed);
    intr.deadline = budget > 0 ? std::chrono::steady_clock::now() + std::chrono::milliseconds(budget)
                               : std::chrono::steady_clock::time_point::max();
    intr.timed_out = false;
    try {
        impl_->db.stream(sql, [&](std::vector<std::string> names) { sink.columns(std::move(names)); },
                         [&](std::vector<introspect::Value> row) { return sink.row(std::move(row)); });
    }
    catch (const introspect::sqlite::SqlError& e) {
        if (intr.timed_out) throw SqlError("canceling statement due to statement timeout (SQLSTATE 57014)");
        if (intr.requested.load(std::memory_order_relaxed)) {
            throw SqlError("canceling statement due to user request (SQLSTATE 57014)");
        }
        throw SqlError(e.what());
    }
}

}
