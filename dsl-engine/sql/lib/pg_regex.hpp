// PostgreSQL's regular expressions, ported (docs/sql-regex-design.md): the
// engine's interface, regexp.c's RE_compile_and_cache and RE_wchar_execute.
#pragma once

#include "engine.hpp"
#include "pg_regex_raw.hpp"

#include <memory>
#include <span>
#include <string>
#include <string_view>

namespace memoria::sql::pgre {

namespace flag = pgre_raw;   // ADVANCED, ICASE, NOSUB, NEWLINE, ...
using Span = pgre_raw::Span;

struct Compiled;

// G15: the collation the thread's regex operations follow (their classes and
// case): an operator's or a function's input collation, set for the call.
extern thread_local uint16_t tl_collation;
class CollationScope {
public:
    explicit CollationScope(uint16_t coll) noexcept: saved_(tl_collation) { tl_collation = coll; }
    ~CollationScope() { tl_collation = saved_; }
    CollationScope(const CollationScope&) = delete;
    CollationScope& operator=(const CollationScope&) = delete;

private:
    uint16_t saved_;
};

// The pattern's (UTF-8) regex under `cflags`, from the thread's cache of the
// 32 most recently used (regexp.c's). Valid until the thread compiles another.
// Errors: 2201B "invalid regular expression: ...", 57014 (the statement's
// interrupt, `ctx` none: never).
// Shared: a match in progress keeps its regex while another statement of the
// thread (its yield, P6) evicts it from the cache (P-R1).
Expected<std::shared_ptr<const Compiled>> compile(std::string_view pattern, int cflags, Ctx* ctx = nullptr);

// pg_regexec on code points from `start`: a match, its `spans` filled (the
// whole match first, then the groups). 2201B "regular expression failed: ...".
Expected<bool> execute(const Compiled& re, std::u32string_view text, size_t start, std::span<Span> spans,
                       Ctx* ctx = nullptr);
size_t groups(const Compiled& re) noexcept;

// UTF-8's code points, appended.
void decode(std::string_view utf8, std::u32string& out);

// RE_compile_and_execute: the pattern found in the text (`~`, `~*`).
Expected<bool> matches(std::string_view text, std::string_view pattern, int cflags, Ctx* ctx = nullptr);

// regexp.c's functions (R2) of their arguments, none NULL: regexp_match,
// regexp_replace (its 4th argument flags or a start, by its type),
// regexp_split_to_array, regexp_like, regexp_count, regexp_instr, regexp_substr.
Expected<Value> call(Fn fn, std::span<const Value> args, Ctx& ctx);
// regexp_matches' rows: a text[] each.
Expected<std::vector<std::vector<Value>>> matches_rows(std::span<const Value> args, Ctx& ctx);

}
