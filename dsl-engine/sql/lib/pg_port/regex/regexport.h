// The port (docs/sql-fts-extensions-design.md, R2b): regex/regexport.h's names
// trgm_regexp.c uses, over the regex port's regexport.c (pg_regex_raw.hpp).
// Not PostgreSQL's file.
#pragma once

#include "regex/regex.h"
#include "../../pg_regex_raw.hpp"

#define COLOR_WHITE 0
#define COLOR_RAINBOW (-2)

typedef struct {
    int co;
    int to;
} regex_arc_t;

static inline int pg_reg_getnumstates(const regex_t* regex) { return memoria::sql::pgre_raw::nfa_states(*regex->re); }
static inline int pg_reg_getinitialstate(const regex_t* regex) { return memoria::sql::pgre_raw::nfa_initial(*regex->re); }
static inline int pg_reg_getfinalstate(const regex_t* regex) { return memoria::sql::pgre_raw::nfa_final(*regex->re); }
static inline int pg_reg_getnumoutarcs(const regex_t* regex, int st) { return memoria::sql::pgre_raw::nfa_out_count(*regex->re, st); }
static inline void pg_reg_getoutarcs(const regex_t* regex, int st, regex_arc_t* arcs, int arcs_len)
{
    static_assert(sizeof(regex_arc_t) == sizeof(memoria::sql::pgre_raw::NfaArc));
    memoria::sql::pgre_raw::nfa_out(*regex->re, st, reinterpret_cast<memoria::sql::pgre_raw::NfaArc*>(arcs), arcs_len);
}
static inline int pg_reg_getnumcolors(const regex_t* regex) { return memoria::sql::pgre_raw::colors(*regex->re); }
static inline int pg_reg_colorisbegin(const regex_t* regex, int co) { return memoria::sql::pgre_raw::color_is_begin(*regex->re, co); }
static inline int pg_reg_colorisend(const regex_t* regex, int co) { return memoria::sql::pgre_raw::color_is_end(*regex->re, co); }
static inline int pg_reg_getnumcharacters(const regex_t* regex, int co) { return memoria::sql::pgre_raw::color_char_count(*regex->re, co); }
static inline void pg_reg_getcharacters(const regex_t* regex, int co, pg_wchar* chars, int chars_len)
{
    static_assert(sizeof(pg_wchar) == sizeof(char32_t));
    memoria::sql::pgre_raw::color_chars(*regex->re, co, reinterpret_cast<char32_t*>(chars), chars_len);
}
