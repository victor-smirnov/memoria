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

// Row documents in memory as a relation (docs/sql-engine-design.md, 3.7: the small
// tier of intermediates). The columns are the header's live columns, in id order.
// A cell borrows from its row document (an absent column, from the default's).

#include <memoria/tables/relation.hpp>
#include <memoria/tables/row.hpp>

#include <memory>
#include <vector>

namespace memoria::tables {

// A relation over row documents of `header`'s table row type. `sorted_by` are the
// orders the rows are in (the laws check them); the header's primary and unique
// keys become the relation's keys. A document that is not a row of the type is a
// programming error (check() it first).
RelationPtr row_table(std::shared_ptr<const TableHeader> header, std::vector<lw::WritCtr> rows,
                      std::vector<Order> sorted_by = {});

// The schema of the header's table row type: its live columns, keys and orders.
Schema schema_of(const std::shared_ptr<const TableHeader>& header);

}
