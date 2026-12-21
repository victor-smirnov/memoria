// Full text search (docs/sql-fts-extensions-design.md, FTS1): tsvector and
// tsquery, PostgreSQL 19.0's sources ported (pg_tsearch_port.cpp), on the
// engine's values. A value's bytes (Value::s) are PostgreSQL's image of it
// without the varlena header (TSVectorData, TSQueryData from `size` on).
#pragma once

#include "engine.hpp"
#include "tsearch_types.hpp"
#include "gin.hpp"

#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace memoria::sql::tsearch {

// A function of PostgreSQL's over tsvector and tsquery (Fn::ts_fn, args[0]
// the signature's index): `args` its arguments after the index.
struct Signature {
    std::string_view name;
    // The arguments' kinds: v tsvector, q tsquery, t text, c "char", T text[],
    // C "char"[], f float4[], i int4, s cstring (text), g regconfig, d
    // regdictionary, j json, J jsonb; the result's the same and b boolean,
    // r float4.
    std::string_view args;
    char result;
};
std::span<const Signature> signatures();
SqlType kind_type(char kind);
// The signatures of `name` (none: not one of them).
std::vector<int> signatures_of(std::string_view name);
// Fn::ts_fn: the signature's function of its arguments, none NULL.
Expected<Value> call(int sig, std::span<const Value> args, Ctx& ctx);

// FTS4: pg_proc's provolatile 'i' (an index expression's, a generated
// column's): not the forms that read default_text_search_config (no
// regconfig first), get_current_ts_config, ts_rewrite by a query.
bool immutable(int sig) noexcept;

// The operators: a binary operator's signature of these argument types
// (-1: none), !! the unary's.
// FTS2: ts_match_tt (text @@ text) or ts_match_tq (text @@ tsquery).
int match_text_signature(bool text_text);
int operator_signature(std::string_view op, TypeId a, TypeId b);

// unnest(tsvector): its rows (lexeme text, positions int2[], weights text[]).
std::vector<RecordField> unnest_columns();
Expected<std::vector<std::vector<Value>>> unnest_rows(const Value& v, Ctx& ctx);

// FTS2: the set-returning functions of text search (unnest(tsvector) is
// FTS1's): ts_parse, ts_token_type, ts_debug, ts_stat.
enum class Srf: uint8_t { unnest, parse, token_type, debug, stat };
std::optional<Srf> srf_of(std::string_view name) noexcept;
// The arguments' types (to coerce to) of the given ones; nullopt: none fits.
std::optional<std::vector<SqlType>> srf_args(Srf f, std::span<const SqlType> given);
std::vector<RecordField> srf_columns(Srf f);
// Its rows (an argument NULL: none).
Expected<std::vector<std::vector<Value>>> srf_rows(Srf f, std::span<const Value> args, Ctx& ctx);

// FTS2: tsvector_update_trigger's: the configuration named by a qualified
// name (22023 unqualified, 42704 none), the tsvector of the texts parsed
// one after another (parsetext into one ParsedText, make_tsvector).
Expected<uint32_t> trigger_config(std::string_view name, const Objects* objs);

// FTS3: a dictionary's option as written: its value's kind (ast::Stmt's
// option_kinds: 's', 'n', 'q', 'i', 'f', 'k'; a DefElem's String, Integer,
// Float node).
struct DefOption {
    std::string name;
    std::string value;
    char kind{};
};
// A DefOption kept in a dictionary's definition: an integer literal outside
// int4 a Float, as PostgreSQL's NumericOnly makes it.
DictOption dict_option(const DefOption& o);
// verify_dictoptions: the template's init run on the options (its errors
// the options'); a template without init takes none.
Expected<void> verify_dict_options(uint32_t tmpl, std::span<const DefOption> opts, Ctx& ctx);
Expected<Value> tsvector_of_texts(uint32_t cfg, std::span<const std::string_view> texts, Ctx& ctx);

// FTS4: GIN's tsvector_ops and tsquery_ops (gin.hpp). A lexeme an entry, a
// long one its first MaxLexemeEntry bytes (the rows rechecked: a prefix's
// range finds it still); a tsvector's lexemes, a tsquery's operands' (sorted,
// distinct); `@@`'s query: its tree of the lexemes a match requires
// (tsquery_requires_match's: a NOT requires none, an OR all of its sides),
// a prefix `:*` its entries' range; none required: the scan; no item: none.
inline constexpr size_t MaxLexemeEntry = 1717;
std::vector<std::string> gin_vector_entries(std::string_view image);
std::vector<std::string> gin_query_lexemes(std::string_view image);
GinQuery gin_match_query(std::string_view image);

// ts_rewrite(query, select): the rows' (target, substitute) pairs applied as
// tsquery_rewrite_query's loop (the query run by the caller).
Expected<Value> rewrite_pairs(const Value& query, std::span<const std::pair<Value, Value>> pairs, Ctx& ctx);

}
