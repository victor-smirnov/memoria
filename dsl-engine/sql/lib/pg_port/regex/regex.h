// The port (docs/sql-fts-extensions-design.md, FTS3b): regex/regex.h's names
// spell.c uses, over R1's engine (pg_regex_raw.hpp). A regex is freed with
// the memory context it was compiled in (a reset callback), as PostgreSQL's
// palloc'd regexes are.
#pragma once

#include "postgres.h"
#include "mb/pg_wchar.h"

namespace memoria::sql::pgre_raw {
struct Regex;
}

typedef struct {
    int re_magic;
    size_t re_nsub;
    memoria::sql::pgre_raw::Regex* re;
    // R2b: the regex's owner in its memory context (the reset callback's
    // argument: the regex_t itself may be a stack variable gone by then).
    struct pg_port_regex_holder* holder;
} regex_t;

typedef struct {
    long rm_so;
    long rm_eo;
} regmatch_t;

typedef struct {
    regmatch_t rm_extend;
} rm_detail_t;

#define REG_OKAY 0
#define REG_NOMATCH 1
#define REG_BASIC 000000
#define REG_EXTENDED 000001
#define REG_ADVF 000002
#define REG_ADVANCED 000003
#define REG_QUOTE 000004
#define REG_ICASE 000010
#define REG_NOSUB 000020

int pg_regcomp(regex_t* re, const pg_wchar* string, size_t len, int flags, Oid collation);
int pg_regexec(regex_t* re, const pg_wchar* string, size_t len, size_t search_start, rm_detail_t* details, size_t nmatch,
               regmatch_t pmatch[], int flags);
size_t pg_regerror(int errcode, const regex_t* preg, char* errbuf, size_t errbuf_size);
void pg_regfree(regex_t* re);
