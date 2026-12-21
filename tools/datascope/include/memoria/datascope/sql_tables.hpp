// Copyright 2026 Victor Smirnov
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

// The relations over the SQL databases in the open stores: sql_relations,
// sql_columns, sql_rows (docs/sql-tables-design.md, T-i). A build with the
// SQL engine and the stores.

#include <memoria/introspect/catalog.hpp>
#include <memoria/introspect/store/registry.hpp>

namespace memoria::datascope {

void add_sql_table_relations(introspect::Catalog& c, introspect::store::RegistryPtr reg);

}
