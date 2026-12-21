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

// GIN's operator classes (docs/sql-gin-design.md, G2–G3): a value's entries
// (extractValue) and a query's (extractQuery), as PostgreSQL's jsonb_ops,
// jsonb_path_ops and array_ops make them. An entry is bytes; the index keys
// an (entry, RID) pair.

#include <memoria/sql/value.hpp>

#include <cstdint>
#include <memory>
#include <span>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace memoria::sql {

// trgm_ops: pg_trgm's gin_trgm_ops (and gist_trgm_ops, built as it; R2 of
// docs/sql-fts-extensions-design.md): a trigram an entry (pg_trgm.cpp).
// tsvector_ops (gin's and gist's, FTS4): a lexeme an entry; tsquery_ops
// (gist's): a query's lexemes (pg_tsearch.cpp).
enum class GinOpclass: uint8_t { jsonb_ops, jsonb_path_ops, array_ops, trgm_ops, tsvector_ops, tsquery_ops };

// An operator class by its name; its column type's default for an empty name.
std::optional<GinOpclass> gin_opclass(std::string_view name, TypeId column);
std::string_view gin_opclass_name(GinOpclass c) noexcept;

// The operators an index reads for (G3).
enum class GinStrategy: uint8_t {
    contains,     // jsonb @>, array @>
    exists,       // jsonb ?
    exists_any,   // jsonb ?|
    exists_all,   // jsonb ?&
    overlap,      // array &&
    equal,        // array =
    path_exists,  // jsonb @? (J5.3)
    path_match,   // jsonb @@
    // R2, gin_trgm_ops's (text): col % x, col %> x (x <% col), col %>> x (x <<% col),
    // col LIKE x, col ILIKE x; `equal` its = too. R2b: col ~ x, col ~* x.
    similarity, word_similarity, strict_word_similarity, like, ilike, regex, iregex,
    // FTS4: tsvector @@ tsquery (tsvector_ops); tsquery's col <@ x (tsquery_ops;
    // its @> is `contains`).
    ts_match, contained,
};
bool gin_supports(GinOpclass c, GinStrategy s) noexcept;
std::string_view gin_strategy_op(GinStrategy s) noexcept;

// The value's entries: sorted, distinct (NULL: none).
Expected<std::vector<std::string>> gin_entries(GinOpclass c, const Value& v);

// R2b: pg_trgm's packed graph of a regular expression (trgm_regexp.c's
// TrgmPackedGraph): a row may match when a path leads from state 0 to state 1
// over arcs whose color trigram has one of its trigrams in the row. The
// query's entries are the color trigrams' trigrams, group by group.
struct GinGraph {
    struct Arc {
        int target{}, color{};
    };
    std::vector<int> groups;                // a color trigram's number of entries
    std::vector<std::vector<Arc>> states;   // each state's out-arcs
    // trigramsMatchGraph's work space (its graph's), reused across rows.
    struct Scratch {
        std::vector<uint8_t> active, seen;
        std::vector<int> queue;
    };
    // trigramsMatchGraph (PostgreSQL's, ported): `has[i]` the row has entry i.
    bool matches(std::span<const uint8_t> has, Scratch& w) const;
};

// A query's entries and how they find rows: all of them, any of them, every
// row (no entry restricts: the table's scan), no row.
struct GinQuery {
    // tree: `nodes`' last is the root; an entry node's rows are its entry's, an and's
    // the intersection of its arguments', an or's their union (a jsonpath's, J5.3).
    // at_least: the rows of `min_count` entries or more (pg_trgm's similarity bound, R2).
    // graph: the rows of an entry at least that `graph` matches (R2b).
    enum class Mode: uint8_t { all, any, scan, none, tree, at_least, graph };
    struct Node {
        enum class Kind: uint8_t { entry, and_, or_ };
        Kind kind{Kind::entry};
        uint32_t entry{};                 // entry: an index into `entries`
        std::vector<uint32_t> args;       // and_, or_: indexes into `nodes`
    };
    Mode mode{Mode::all};
    uint32_t min_count{};                 // at_least's
    std::vector<std::string> entries;
    // FTS4: an entry's rows are those of every entry it begins (a tsquery's
    // prefix `:*`), by entry; none: no prefix.
    std::vector<bool> prefix;
    std::vector<Node> nodes;
    std::shared_ptr<const GinGraph> graph;   // graph's
};
Expected<GinQuery> gin_query(GinOpclass c, GinStrategy s, const Value& q);

}
