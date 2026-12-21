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

// The Datalog parser's builder (docs/sql-engine-design.md, 6.7): the reader of
// the parse's tree (grammars/datalog.peg) makes the IR through it, with names.

#include <memoria/ee/ir.hpp>

#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace memoria::sql {

// A body in disjunctive normal form: each element a conjunction, a rule of its own.
using Dnf = std::vector<std::vector<ee::Literal>>;

struct IoTarget {
    std::string name;
    ee::Loc loc;
    std::vector<std::pair<std::string, std::string>> params;
};

enum class ConstForm { integer, unsigned_, float_, string };

std::string unquote(std::string_view s);

// Deep copies: analysis writes into expressions, and a rule split from a
// disjunction must not share them with its siblings.
ee::ExprPtr clone(const ee::ExprPtr& e);
ee::Literal clone(const ee::Literal& l);
ee::Atom clone(const ee::Atom& a);

Dnf dnf_and(const Dnf& a, const Dnf& b);

inline ee::Literal positive(ee::Atom a) { ee::Literal l; l.kind = ee::LitKind::atom; l.atom = std::move(a); return l; }
inline ee::Literal negation(ee::Atom a) { ee::Literal l; l.kind = ee::LitKind::negation; l.atom = std::move(a); return l; }
inline ee::Literal constraint(ee::ExprPtr c) { ee::Literal l; l.kind = ee::LitKind::constraint; l.cond = std::move(c); return l; }

class DatalogState {
public:
    explicit DatalogState(std::string_view source, std::string file);

    // The line and column of a byte offset of the source.
    ee::Loc loc(size_t offset) const noexcept;

    struct Qualifier {
        std::string_view name;
        ee::Loc loc;
        std::vector<std::vector<std::string>> keys;   // choice-domain's
    };
    bool add_decl(std::string_view name, ee::Loc loc, std::vector<ee::Attr> attrs, const std::vector<Qualifier>& qualifiers);
    bool add_type(std::string_view name, ee::Loc loc, const std::vector<std::string>& parts);
    // `.type R = [a: T, ...]` (V7.2).
    bool add_record_type(std::string_view name, ee::Loc loc, std::vector<ee::Attr> fields);
    // `.type A = B {a: T, ...} | ...` (V7.3).
    bool add_adt(std::string_view name, ee::Loc loc, std::vector<std::pair<std::string, std::vector<ee::Attr>>> branches);
    bool add_io(std::string_view directive, std::vector<IoTarget>& targets);
    bool add_clause(std::vector<ee::Atom> heads, Dnf body);

    // `loc`: the name's or the operator's place (none: the first argument's).
    ee::ExprPtr functor(std::string_view name, ee::Loc loc, std::vector<ee::ExprPtr> args);
    ee::ExprPtr variable(std::string_view name, ee::Loc loc);
    ee::ExprPtr constant(std::string_view text, ConstForm form, ee::Loc loc);
    ee::ExprPtr negate(ee::Loc minus, ee::ExprPtr e);
    ee::ExprPtr aggregate(std::string_view fn, ee::Loc loc, ee::ExprPtr target, std::vector<ee::Literal> body);
    // `[e, ...]`; nil.
    ee::ExprPtr record(ee::Loc loc, std::vector<ee::ExprPtr> fields);
    ee::ExprPtr nil(ee::Loc loc);
    // `$B(e, ...)`, `$B`.
    ee::ExprPtr constructor(std::string_view branch, ee::Loc loc, std::vector<ee::ExprPtr> args);

    // Resolves the declarations' types and the directives' relations; the
    // program, or the first error.
    std::optional<std::string> finish();

    // An error the reader finds (finish() reports the first).
    void add_error(ee::Loc loc, const std::string& what) { errors_.push_back(error_at(loc, what)); }

    ee::Program program;

private:
    std::string error_at(ee::Loc loc, const std::string& what) const;

    std::string_view source_;
    std::vector<size_t> line_starts_;
    // A type's parts: base names or other types.
    std::map<std::string, std::pair<std::vector<std::string>, ee::Loc>, std::less<>> types_;
    std::map<std::string, std::pair<std::vector<ee::Attr>, ee::Loc>, std::less<>> records_;
    std::vector<std::pair<std::string, ee::Loc>> eqrels_;
    std::map<std::string, std::pair<std::vector<std::pair<std::string, std::vector<ee::Attr>>>, ee::Loc>, std::less<>> adts_;
    // The records of the rules as pack and unpack functors (V7.2).
    void lower_records();
    struct Io {
        std::string directive;
        std::string name;
        std::vector<std::pair<std::string, std::string>> params;
        ee::Loc loc;
    };
    std::vector<Io> ios_;
    std::vector<std::string> errors_;
};

}
