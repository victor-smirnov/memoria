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

// Datascope's relations (introspect/core) as relations of the table model
// (docs/sql-engine-design.md, 3.5): the same columns and eq patterns, no order.
// ValueType maps to datatypes: integer → BigInt, real → Double, text and
// identifier → Varchar, bytes → any (a Writ u8 array).

#include <memoria/tables/relation.hpp>

#include <memoria/introspect/catalog.hpp>
#include <memoria/introspect/relation.hpp>

#include <vector>

namespace memoria::tables {

RelationPtr introspect_relation(introspect::RelationPtr r);

// Every relation of the catalog.
std::vector<RelationPtr> introspect_relations(const introspect::Catalog& catalog);

// A cell as datascope's value of the type, and back.
introspect::Value to_introspect(lw::AnyVal v, introspect::ValueType type);
lw::AnyVal from_introspect(const introspect::Value& v, lw::Arena& arena);

}
