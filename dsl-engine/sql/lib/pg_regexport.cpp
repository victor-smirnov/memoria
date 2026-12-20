// PostgreSQL's src/backend/regex/regexport.c, compiled as C++ (pg_regex_c.cpp;
// docs/sql-regex-design.md): a compiled regex's NFA and colors, read by
// pg_trgm's trgm_regexp.c (R2b, docs/sql-fts-extensions-design.md).
// Its check_stack_depth backstops a compiler failure (a loop of lookaround
// arcs left): the port's stack check, an abort rather than an overflow.
bool stack_is_too_deep() noexcept;
[[noreturn]] void pg_regex_unreachable(const char* what) noexcept;
#define check_stack_depth() \
    do { if (stack_is_too_deep()) pg_regex_unreachable("regexport.c's recursion too deep"); } while (0)
#include "pg_regex/regexport.c"
