// The port of PostgreSQL's regular expressions (docs/sql-regex-design.md):
// its sources in pg_regex/ (src/backend/regex of PostgreSQL 19.0, unchanged;
// their licenses in their headers and pg_regex/COPYRIGHT), compiled as C++
// with stand-ins for the server's headers. This file is the port's side:
// PostgreSQL's names and macros stay in it.

#include "pg_regex/postgres.h"
#include "pg_regex/regex/regex.h"
#include "pg_regex/regex/regexport.h"
#include "pg_regex/utils/pg_locale.h"

#include "pg_regex_raw.hpp"

#include <cstdio>
#include <iterator>
#include <mutex>
#include <new>

static_assert(memoria::sql::pgre_raw::ADVANCED == REG_ADVANCED && memoria::sql::pgre_raw::QUOTE == REG_QUOTE);
static_assert(memoria::sql::pgre_raw::ICASE == REG_ICASE && memoria::sql::pgre_raw::NOSUB == REG_NOSUB);
static_assert(memoria::sql::pgre_raw::EXPANDED == REG_EXPANDED && memoria::sql::pgre_raw::NEWLINE == REG_NEWLINE);
static_assert(memoria::sql::pgre_raw::NLSTOP == REG_NLSTOP && memoria::sql::pgre_raw::NLANCH == REG_NLANCH);
static_assert(memoria::sql::pgre_raw::EXTENDED == REG_EXTENDED && memoria::sql::pgre_raw::BASIC == REG_BASIC);
static_assert(memoria::sql::pgre_raw::OKAY == REG_OKAY && memoria::sql::pgre_raw::NOMATCH == REG_NOMATCH);
static_assert(memoria::sql::pgre_raw::ETOOBIG == REG_ETOOBIG);
namespace {
namespace r = memoria::sql::pgre_raw;
static_assert(r::ADVF == REG_ADVF && r::EXPECT == REG_EXPECT && r::BOSONLY == REG_BOSONLY && r::DUMP == REG_DUMP);
static_assert(r::FAKE == REG_FAKE && r::PROGRESS == REG_PROGRESS);
static_assert(r::NOTBOL == REG_NOTBOL && r::NOTEOL == REG_NOTEOL && r::FTRACE == REG_FTRACE && r::MTRACE == REG_MTRACE
              && r::SMALL == REG_SMALL);
static_assert(r::UBACKREF == REG_UBACKREF && r::ULOOKAROUND == REG_ULOOKAROUND && r::UBOUNDS == REG_UBOUNDS
              && r::UBRACES == REG_UBRACES && r::UBSALNUM == REG_UBSALNUM && r::UPBOTCH == REG_UPBOTCH);
static_assert(r::UBBS == REG_UBBS && r::UNONPOSIX == REG_UNONPOSIX && r::UUNSPEC == REG_UUNSPEC && r::UUNPORT == REG_UUNPORT
              && r::ULOCALE == REG_ULOCALE && r::UEMPTYMATCH == REG_UEMPTYMATCH && r::UIMPOSSIBLE == REG_UIMPOSSIBLE
              && r::USHORTEST == REG_USHORTEST);
}
static_assert(sizeof(pg_wchar) == sizeof(char32_t));

namespace {

// G15: the ctype methods of a kind, collation.cpp's ctype_is and ctype_case.
template <int Kind>
struct KindMethods {
    template <int Cls>
    static bool is(pg_wchar c, pg_locale_t) { return memoria::sql::pgre_raw::ctype_is(Kind, Cls, char32_t(c)); }
    static pg_wchar upper(pg_wchar c, pg_locale_t) { return pg_wchar(memoria::sql::pgre_raw::ctype_case(Kind, true, char32_t(c))); }
    static pg_wchar lower(pg_wchar c, pg_locale_t) { return pg_wchar(memoria::sql::pgre_raw::ctype_case(Kind, false, char32_t(c))); }
    static constexpr ctype_methods methods{
        is<r::IsDigit>, is<r::IsAlpha>, is<r::IsAlnum>, is<r::IsUpper>, is<r::IsLower>,
        is<r::IsGraph>, is<r::IsPrint>, is<r::IsPunct>, is<r::IsSpace>, upper, lower,
    };
};

// Immutable, one of each kind: regc_pg_locale.c's class caches are keyed by
// them, filled for all of them once (prewarm) and then only read by every thread.
pg_locale_struct locales[r::CtypeKinds] = {
    {true, true, nullptr},
    {true, false, &KindMethods<r::CtypePosix>::methods},
    {true, false, &KindMethods<r::CtypeUnicode>::methods},
    {true, false, &KindMethods<r::CtypeIcu>::methods},
};

}

pg_locale_t pg_newlocale_from_collation(Oid collation) noexcept
{
    return collation >= 1 && collation <= Oid(r::CtypeKinds) ? &locales[collation - 1] : &locales[0];
}

[[noreturn]] void pg_regex_unreachable(const char* what) noexcept
{
    std::fprintf(stderr, "memoria sql: the regex port reached %s\n", what);
    std::abort();
}

[[noreturn]] void pg_regex_assert_failed(const char* condition, const char* file, int line) noexcept
{
    std::fprintf(stderr, "memoria sql: the regex port's assertion %s failed at %s:%d\n", condition, file, line);
    std::abort();
}

void pg_regex_check_interrupts() noexcept
{
    memoria::sql::pgre_raw::check_interrupts();
}

bool stack_is_too_deep() noexcept
{
    // A statement's interrupt ends the operation the same way (REG_ETOOBIG),
    // the caller reporting 57014 (docs/sql-regex-design.md, 2).
    return memoria::sql::pgre_raw::interrupted() || memoria::sql::pgre_raw::stack_too_deep();
}

namespace memoria::sql::pgre_raw {

struct Regex {
    pg_regex_t re;
};

namespace {

// regc_pg_locale.c's class caches (a process's list, PostgreSQL's single
// thread's) filled for every kind before any regex compiles: afterwards the
// threads only read them (G15).
void prewarm() noexcept
{
    static constexpr char32_t classes[] = U"[[:print:][:alnum:][:alpha:][:word:][:digit:][:punct:][:space:][:lower:][:upper:][:graph:]]";
    for (int k = 0; k < CtypeKinds; k++) {
        pg_regex_t re{};
        if (pg_regcomp(&re, reinterpret_cast<const pg_wchar*>(classes), std::size(classes) - 1, REG_ADVANCED, Oid(k + 1)) == REG_OKAY) {
            pg_regfree(&re);
        }
    }
}

}

int compile(const char32_t* pattern, size_t len, int cflags, int ctype, Regex*& out) noexcept
{
    static std::once_flag warm;
    std::call_once(warm, prewarm);
    auto* r = new (std::nothrow) Regex{};
    if (!r) return REG_ESPACE;
    const int rc = pg_regcomp(&r->re, reinterpret_cast<const pg_wchar*>(pattern), len, cflags,
                              Oid((ctype >= 0 && ctype < CtypeKinds ? ctype : 0) + 1));
    if (rc != REG_OKAY) {
        delete r;   // pg_regcomp freed what it made
        return rc;
    }
    out = r;
    return REG_OKAY;
}

int exec(Regex& re, const char32_t* text, size_t len, size_t start, size_t nmatch, Span* spans) noexcept
{
    static_assert(sizeof(Span) == sizeof(regmatch_t));
    return pg_regexec(&re.re, reinterpret_cast<const pg_wchar*>(text), len, start, nullptr, nmatch,
                      reinterpret_cast<regmatch_t*>(spans), 0);
}

int exec(Regex& re, const char32_t* text, size_t len, size_t start, size_t nmatch, Span* spans, int eflags,
         Span* extend) noexcept
{
    rm_detail_t details{};
    details.rm_extend.rm_so = details.rm_extend.rm_eo = -1;
    const int rc = pg_regexec(&re.re, reinterpret_cast<const pg_wchar*>(text), len, start, &details, nmatch,
                              reinterpret_cast<regmatch_t*>(spans), eflags);
    if (extend) *extend = Span{details.rm_extend.rm_so, details.rm_extend.rm_eo};
    return rc;
}

size_t groups(const Regex& re) noexcept { return re.re.re_nsub; }
long info(const Regex& re) noexcept { return re.re.re_info; }

void release(Regex* re) noexcept
{
    if (!re) return;
    pg_regfree(&re->re);
    delete re;
}

static_assert(sizeof(NfaArc) == sizeof(regex_arc_t) && ColorWhite == COLOR_WHITE && ColorRainbow == COLOR_RAINBOW);
int nfa_states(const Regex& re) noexcept { return pg_reg_getnumstates(&re.re); }
int nfa_initial(const Regex& re) noexcept { return pg_reg_getinitialstate(&re.re); }
int nfa_final(const Regex& re) noexcept { return pg_reg_getfinalstate(&re.re); }
int nfa_out_count(const Regex& re, int st) noexcept { return pg_reg_getnumoutarcs(&re.re, st); }
void nfa_out(const Regex& re, int st, NfaArc* arcs, int n) noexcept
{
    pg_reg_getoutarcs(&re.re, st, reinterpret_cast<regex_arc_t*>(arcs), n);
}
int colors(const Regex& re) noexcept { return pg_reg_getnumcolors(&re.re); }
bool color_is_begin(const Regex& re, int co) noexcept { return pg_reg_colorisbegin(&re.re, co); }
bool color_is_end(const Regex& re, int co) noexcept { return pg_reg_colorisend(&re.re, co); }
int color_char_count(const Regex& re, int co) noexcept { return pg_reg_getnumcharacters(&re.re, co); }
void color_chars(const Regex& re, int co, char32_t* chars, int n) noexcept
{
    pg_reg_getcharacters(&re.re, co, reinterpret_cast<pg_wchar*>(chars), n);
}

std::string error_text(int code, const Regex* re)
{
    char buf[100];
    pg_regerror(code, re ? &re->re : nullptr, buf, sizeof(buf));
    return buf;
}

}
