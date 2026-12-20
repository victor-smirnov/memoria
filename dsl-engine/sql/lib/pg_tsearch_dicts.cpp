// Full text search's dictionary templates (docs/sql-fts-extensions-design.md,
// FTS3b): PostgreSQL 19.0's src/backend/tsearch dict_synonym.c,
// dict_thesaurus.c, dict_ispell.c, spell.c and regis.c compiled as C++ in this
// translation unit against the port's stand-ins (lib/pg_port, pg_port_rt.cpp),
// a unit of their own (spell.c is the largest). The sources are PostgreSQL's
// but for what is marked MEMORIA in them. Their license: lib/pg_port/COPYRIGHT.
// spell.c's affixes are regular expressions: regex/regex.h's pg_regcomp and
// pg_regexec are below, over R1's engine (pg_regex_raw.hpp).

#define MEMORIA_PORT 1

#include "pg_regex_raw.hpp"

#include "postgres.h"
#include <ctype.h>
#include "catalog/namespace.h"
#include "catalog/pg_collation.h"
#include "catalog/pg_collation_d.h"
#include "commands/defrem.h"
#include "mb/pg_wchar.h"
#include "miscadmin.h"
#include "regex/regex.h"
#include "tsearch/dicts/regis.h"
#include "tsearch/dicts/spell.h"
#include "tsearch/ts_cache.h"
#include "tsearch/ts_locale.h"
#include "tsearch/ts_public.h"
#include "utils/fmgrprotos.h"
#include "utils/formatting.h"
#include "utils/memutils.h"
#include "utils/pg_locale.h"
#include "utils/regproc.h"

#include <cstring>

namespace {

namespace r = memoria::sql::pgre_raw;

}

// R2b: a compiled regex, owned by its memory context's chunk.
struct pg_port_regex_holder {
    MemoryContextCallback cb;
    r::Regex* re;
};

namespace {

void holder_release(void* arg)
{
    auto* h = static_cast<pg_port_regex_holder*>(arg);
    if (h->re) {
        r::release(h->re);
        h->re = nullptr;
    }
}

}

// The collation's ctype: the database's (spell.c's DEFAULT_COLLATION_OID).
int pg_regcomp(regex_t* re, const pg_wchar* string, size_t len, int flags, Oid collation)
{
    (void) collation;
    const pg_locale_t l = pg_database_locale();
    const int kind = l->ctype_is_c ? r::CtypeC : l->kind;
    re->re_magic = 0;
    re->re_nsub = 0;
    re->re = nullptr;
    re->holder = nullptr;
    // Freed with the context it was made in (PostgreSQL's regex is palloc'd
    // there), by its holder there (the regex_t may be a stack variable).
    auto* h = static_cast<pg_port_regex_holder*>(palloc(sizeof(pg_port_regex_holder)));
    h->re = nullptr;
    const int rc = r::compile(reinterpret_cast<const char32_t*>(string), len, flags, kind, h->re);
    if (rc != r::OKAY) return rc;
    h->cb.func = holder_release;
    h->cb.arg = h;
    MemoryContextRegisterResetCallback(CurrentMemoryContext, &h->cb);
    re->re = h->re;
    re->holder = h;
    re->re_nsub = r::groups(*re->re);
    return REG_OKAY;
}

int pg_regexec(regex_t* re, const pg_wchar* string, size_t len, size_t search_start, rm_detail_t* details, size_t nmatch,
               regmatch_t pmatch[], int flags)
{
    (void) details;
    if (!re->re) return REG_NOMATCH;
    r::Span spans[10];
    const size_t n = nmatch < 10 ? nmatch : 10;
    const int rc = r::exec(*re->re, reinterpret_cast<const char32_t*>(string), len, search_start, n, spans, flags, nullptr);
    for (size_t i = 0; i < n; i++) pmatch[i] = regmatch_t{spans[i].so, spans[i].eo};
    return rc;
}

size_t pg_regerror(int errcode, const regex_t* preg, char* errbuf, size_t errbuf_size)
{
    const std::string text = r::error_text(errcode, preg ? preg->re : nullptr);
    if (errbuf_size > 0) {
        const size_t n = text.size() < errbuf_size - 1 ? text.size() : errbuf_size - 1;
        std::memcpy(errbuf, text.data(), n);
        errbuf[n] = '\0';
    }
    return text.size() + 1;
}

void pg_regfree(regex_t* re)
{
    if (re->holder) holder_release(re->holder);
    re->re = nullptr;
}

// C's identifiers that are C++'s keywords (spell.c's `new`).
#define operator pg_port_operator
#define new pg_port_new
// NIStartBuild's context, gone on an error: the current one (a dictionary's
// being made, under the call's; NIFinishBuild deletes it on success).
#define CurTransactionContext CurrentMemoryContext

#include "tsearch/regis.c"
#include "tsearch/spell.c"
#include "tsearch/dict_ispell.c"
#include "tsearch/dict_synonym.c"
#include "tsearch/dict_thesaurus.c"

#undef CurTransactionContext
#undef new
#undef operator
