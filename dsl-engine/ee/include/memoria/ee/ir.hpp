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

// The core IR (docs/sql-engine-design.md, 5 and 5.2): relations, facts and rules.
// A front end (Datalog, SQL) produces it with names; analyse() resolves the
// names, types the expressions and orders the strata.

#include <memoria/ee/values.hpp>

#include <map>
#include <memory>
#include <string>
#include <vector>

namespace memoria::ee {

struct Loc {
    uint32_t line{};
    uint32_t column{};
};

struct Attr {
    std::string name;
    Kind kind{Kind::number};
    std::string type_name;   // as declared ("number", a .type's name)
    std::string record;      // the record type it is (its name), or empty (V7.2)
};

struct RelDecl {
    std::string name;
    std::vector<Attr> attrs;
    bool input{};
    bool output{};
    bool printsize{};
    std::map<std::string, std::string> input_params;
    std::map<std::string, std::string> output_params;
    Loc loc;
    // choice-domain's keys (V7.5): a tuple whose values of a key's attributes
    // another tuple has already is not added (the first one stays).
    std::vector<std::vector<int>> choice;
};

struct Literal;
struct Expr;
using ExprPtr = std::shared_ptr<Expr>;

enum class ExprOp: uint8_t {
    var,        // name; var: its index after analysis
    unnamed,    // _
    constant,   // text: its literal text; kind: number, unsigned, float or symbol
    functor,    // name ("+", "cat", "<", "match", ...); args
    aggregate,  // name ("count", "sum", "min", "max", "mean"); args: [target]; body
    record,     // [args...], or nil (name "nil"): the reader's; lowered to pack/unpack
                // functors before analysis (docs/sql-engine-design.md, 5.2.1, V7.2)
};

struct Expr {
    ExprOp op{};
    Loc loc;
    std::string name;
    std::string text;
    std::vector<ExprPtr> args;
    std::vector<Literal> body;      // an aggregate's
    bool literal_float{};           // a constant written as a float
    bool literal_unsigned{};        // a constant written with a `u`
    bool literal_string{};

    // After analysis.
    Kind kind{Kind::number};
    int var{-1};
    Word value{};                   // a constant's
    std::vector<int> locals;        // an aggregate's own variables
    std::vector<int> witnesses;     // of min, max: locals the head reads
};

struct Atom {
    std::string rel;
    std::vector<ExprPtr> args;
    Loc loc;
    int rel_id{-1};
};

enum class LitKind: uint8_t {
    atom,
    negation,
    constraint,   // cond: an expression of kind boolean
};

struct Literal {
    LitKind kind{};
    Atom atom;
    ExprPtr cond;
};

struct Rule {
    Atom head;
    std::vector<Literal> body;
    Loc loc;
    // After analysis.
    int vars{};
    std::vector<std::string> var_names;
};

struct Program {
    std::string file;
    std::vector<RelDecl> rels;
    std::vector<Rule> rules;   // a fact is a rule without a body
    // The record types (V7.2): their fields, each a number (a record's reference,
    // 0 nil) when it is a record itself.
    std::map<std::string, std::vector<Attr>, std::less<>> records;
    // The ADTs (V7.3): their branches' names, a branch's tag its index (in the
    // names' order, as Soufflé's). A branch `B` is the record type `$B`: its tag,
    // then its fields; an ADT of branches without fields (an enumeration) is its
    // tag itself.
    std::map<std::string, std::vector<std::string>, std::less<>> adts;
    bool is_enum(std::string_view adt) const noexcept {
        auto it = adts.find(adt);
        if (it == adts.end()) return false;
        for (const auto& b: it->second) {
            auto r = records.find("$" + b);
            if (r != records.end() && r->second.size() > 1) return false;
        }
        return true;
    }

    int find_rel(std::string_view name) const noexcept {
        for (size_t i = 0; i < rels.size(); i++) {
            if (rels[i].name == name) {
                return int(i);
            }
        }
        return -1;
    }
};

}
