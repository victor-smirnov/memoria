// The port (docs/sql-fts-extensions-design.md): the database's locale, its
// ctype (C's ASCII or a Unicode kind of collation.cpp). Not PostgreSQL's file.
#pragma once
#include "postgres.h"
#include "mb/pg_wchar.h"

typedef struct pg_locale_struct* pg_locale_t;
struct pg_locale_struct {
    bool deterministic;
    bool ctype_is_c;
    bool collate_is_c;
    int kind;   // pgre_raw::Ctype
};
// (Named apart from the regex port's, which has its own locale struct.)
#define pg_newlocale_from_collation pg_port_newlocale_from_collation
// The database's (its ctype, Env's ctype_kind): set by pp::Call for the call
// (a load, not a call: the parser asks it a character).
extern thread_local pg_locale_t pg_port_db_locale;
inline pg_locale_t pg_database_locale(void) { return pg_port_db_locale; }
pg_locale_t pg_newlocale_from_collation(Oid collid);
bool pg_iswdigit(pg_wchar wc, pg_locale_t locale);
bool pg_iswalpha(pg_wchar wc, pg_locale_t locale);
bool pg_iswalnum(pg_wchar wc, pg_locale_t locale);
bool pg_iswupper(pg_wchar wc, pg_locale_t locale);
bool pg_iswlower(pg_wchar wc, pg_locale_t locale);
bool pg_iswgraph(pg_wchar wc, pg_locale_t locale);
bool pg_iswprint(pg_wchar wc, pg_locale_t locale);
bool pg_iswpunct(pg_wchar wc, pg_locale_t locale);
bool pg_iswspace(pg_wchar wc, pg_locale_t locale);
bool pg_iswxdigit(pg_wchar wc, pg_locale_t locale);
pg_wchar pg_towupper(pg_wchar wc, pg_locale_t locale);
pg_wchar pg_towlower(pg_wchar wc, pg_locale_t locale);
bool lc_ctype_is_c(Oid collation);
bool database_ctype_is_c(void);
