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

// The analysis of a program (docs/sql-engine-design.md, 5.2): names resolved,
// expressions typed, variables checked to be grounded, the strata ordered.
// Errors are "file:line:column: what", in the program's terms.

#include <memoria/ee/ir.hpp>

#include <memoria/core/error.hpp>

#include <vector>

namespace memoria::ee {

struct Stratum {
    std::vector<int> rels;    // relation ids
    std::vector<int> rules;   // rules whose head is one of them
    bool recursive{};         // a rule reads a relation of the stratum
};

struct Analysed {
    Program program;
    std::vector<Stratum> strata;   // in the order of evaluation
    std::vector<int> stratum_of;   // per relation
};

Expected<Analysed> analyse(Program program);

// The functors the analysis knows, by name.
bool is_functor(std::string_view name) noexcept;

}
