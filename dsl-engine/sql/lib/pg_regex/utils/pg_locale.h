// The port's stand-in for PostgreSQL's utils/pg_locale.h: a locale of each
// ctype kind (pgre_raw::Ctype; docs/sql-regex-design.md, 2), its "collation"
// the kind + 1.
#pragma once

#include "postgres.h"
#include "mb/pg_wchar.h"

struct pg_locale_struct;
using pg_locale_t = pg_locale_struct*;

struct ctype_methods {
    bool (*wc_isdigit)(pg_wchar, pg_locale_t);
    bool (*wc_isalpha)(pg_wchar, pg_locale_t);
    bool (*wc_isalnum)(pg_wchar, pg_locale_t);
    bool (*wc_isupper)(pg_wchar, pg_locale_t);
    bool (*wc_islower)(pg_wchar, pg_locale_t);
    bool (*wc_isgraph)(pg_wchar, pg_locale_t);
    bool (*wc_isprint)(pg_wchar, pg_locale_t);
    bool (*wc_ispunct)(pg_wchar, pg_locale_t);
    bool (*wc_isspace)(pg_wchar, pg_locale_t);
    pg_wchar (*wc_toupper)(pg_wchar, pg_locale_t);
    pg_wchar (*wc_tolower)(pg_wchar, pg_locale_t);
};

struct pg_locale_struct {
    bool deterministic;
    bool ctype_is_c;
    const ctype_methods* ctype;
};

// The kind's locale (collation: pgre_raw::Ctype + 1).
pg_locale_t pg_newlocale_from_collation(Oid collation) noexcept;
