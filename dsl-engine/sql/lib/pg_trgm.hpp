// pg_trgm (docs/sql-fts-extensions-design.md, R1): contrib/pg_trgm's
// trgm_op.c, ported (pg_trgm.cpp), its functions and operators on the
// engine's values.
#pragma once

#include "engine.hpp"
#include "gin.hpp"

namespace memoria::sql::trgm {

// similarity, word_similarity, strict_word_similarity, show_trgm,
// show_limit, set_limit and the operators' functions (Fn::trgm_*), of their
// arguments, none NULL; the thresholds the session's pg_trgm.* settings.
Expected<Value> call(Fn fn, std::span<const Value> args, Ctx& ctx);

// R2: gin_trgm_ops. A text's entries (gin_extract_value_trgm: its trigrams, 3
// bytes each, sorted, distinct), in the database's ctype.
Expected<std::vector<std::string>> gin_entries(std::string_view text);
// A query's (gin_extract_query_trgm and gin_trgm_consistent's bound): %, %>, %>>
// the rows of at least the threshold's share of its trigrams (none: no row);
// LIKE, ILIKE (generate_wildcard_trgm) and = all of them (none: every row).
Expected<GinQuery> gin_query(GinStrategy s, const Value& q, Ctx& ctx);

}
