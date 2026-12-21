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

// The laws of the table model (docs/sql-engine-design.md, 3.3 and 3.8), on any
// relation and any header; the result is a list of violations, so a test framework
// prints them as it likes.
//
//   L0  the scan gives the model (when a model is given)
//   L1  every cell holds its column's type; a non-nullable column has no null
//   L2  each pattern, for bindings drawn from the rows and between them, gives
//       exactly the bag of the rows that match
//   L3  in the pattern's declared order
//   L4  a declared key is unique
//   L5  a header round-trips through its document

#include <memoria/tables/header.hpp>
#include <memoria/tables/relation.hpp>

#include <string>
#include <vector>

namespace memoria::tables {

struct LawReport {
    std::vector<std::string> violations;

    bool ok() const noexcept { return violations.empty(); }
    // One violation a line.
    std::string text() const;
};

struct LawOptions {
    // Rows a pattern's bindings are drawn from.
    size_t probes{16};
    // Violations reported per law and pattern, at most.
    size_t max_reports{5};
};

// The relation's laws over its scan (a relation without a scan pattern is a
// violation here: give it a model).
LawReport check_relation(const Relation& r, const LawOptions& opt = {});

// The relation's laws over a model of its rows (L0 when it has a scan).
LawReport check_relation(const Relation& r, const RowSet& model, const LawOptions& opt = {});

// L5: encode, decode, compare.
LawReport check_header(const TableHeader& h);

}
