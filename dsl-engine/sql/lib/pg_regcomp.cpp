// PostgreSQL's src/backend/regex/regcomp.c, compiled as C++ (pg_regex_c.cpp; docs/sql-regex-design.md).
// The regex's locale (regc_pg_locale.c's pg_regex_locale, the one static a
// compile or a match sets and reads) is the thread's: msqld's threads compile
// and match at once (G15). The source stays PostgreSQL's.
#define pg_regex_locale (*pg_regex_locale_slot())
#include "pg_regex/regcomp.c"
#undef pg_regex_locale

static pg_locale_t* pg_regex_locale_slot()
{
    static thread_local pg_locale_t locale = nullptr;
    return &locale;
}
