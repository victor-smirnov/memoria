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

namespace memoria::datascope {

struct SqlDatabase::Impl {
    introspect::sqlite::Database db;
};

std::string_view sql_engine_name() noexcept { return "sqlite"; }

SqlDatabase::SqlDatabase(): impl_(std::make_unique<Impl>()) {}
SqlDatabase::~SqlDatabase() = default;

void SqlDatabase::add(const introspect::Catalog& catalog)
{
    impl_->db.add(catalog);
    catalog_.add_all(catalog);
}

void SqlDatabase::stream_impl(std::string_view sql, StatementSink& sink)
{
    try {
        impl_->db.stream(sql, [&](std::vector<std::string> names) { sink.columns(std::move(names)); },
                         [&](std::vector<introspect::Value> row) { return sink.row(std::move(row)); });
    }
    catch (const introspect::sqlite::SqlError& e) {
        throw SqlError(e.what());
    }
}

}
