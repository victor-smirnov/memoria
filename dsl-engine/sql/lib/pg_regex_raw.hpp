// PostgreSQL's regular expression engine, ported (docs/sql-regex-design.md):
// its interface without its headers' macros. pg_regex_c.cpp holds the
// port's side (PostgreSQL's names and macros), pg_regex.cpp the engine's.
#pragma once

#include <cstddef>
#include <string>

namespace memoria::sql::pgre_raw {

// regex.h's flags and codes, checked against it in pg_regex_c.cpp.
inline constexpr int ADVANCED = 0003, QUOTE = 0004, ICASE = 0010, NOSUB = 0020, EXPANDED = 0040,
                     NLSTOP = 0100, NLANCH = 0200, NEWLINE = 0300, EXTENDED = 0001, BASIC = 0;
inline constexpr int ADVF = 0002, EXPECT = 01000, BOSONLY = 02000, DUMP = 04000, FAKE = 010000, PROGRESS = 020000;
// pg_regexec's eflags.
inline constexpr int NOTBOL = 0001, NOTEOL = 0002, FTRACE = 0010, MTRACE = 0020, SMALL = 0040;
inline constexpr int OKAY = 0, NOMATCH = 1, ETOOBIG = 19;
// re_info's bits.
inline constexpr long UBACKREF = 01, ULOOKAROUND = 02, UBOUNDS = 04, UBRACES = 010, UBSALNUM = 020, UPBOTCH = 040,
                      UBBS = 0100, UNONPOSIX = 0200, UUNSPEC = 0400, UUNPORT = 01000, ULOCALE = 02000,
                      UEMPTYMATCH = 04000, UIMPOSSIBLE = 010000, USHORTEST = 020000;

struct Regex;   // pg_regex_t

struct Span {
    long so, eo;   // in characters; -1: the group took no part
};

// G15: a collation's classes and case (regc_pg_locale.c's ctype methods), by
// kind: CtypeC the C locale's (ASCII), CtypePosix the builtin provider's
// POSIX-compatible ones (pg_c_utf8), CtypeUnicode its full Unicode ones
// (pg_unicode_fast), CtypeIcu ICU's (u_isalpha, ...).
enum Ctype : int { CtypeC = 0, CtypePosix = 1, CtypeUnicode = 2, CtypeIcu = 3, CtypeKinds = 4 };
// The classes ctype_is answers.
enum CtypeClass : int { IsDigit, IsAlpha, IsAlnum, IsUpper, IsLower, IsGraph, IsPrint, IsPunct, IsSpace };
// collation.cpp's: c in the class under the kind (not CtypeC's), its simple case mapping.
bool ctype_is(int kind, int cls, char32_t c) noexcept;
char32_t ctype_case(int kind, bool upper, char32_t c) noexcept;

// pg_regcomp under a ctype kind: OKAY and the regex (freed by release), or the error's code.
int compile(const char32_t* pattern, size_t len, int cflags, int ctype, Regex*& out) noexcept;
// pg_regexec from `start`; `nmatch` spans (the whole match first).
int exec(Regex& re, const char32_t* text, size_t len, size_t start, size_t nmatch, Span* spans) noexcept;
// With pg_regexec's eflags and its details (REG_EXPECT's rm_extend).
int exec(Regex& re, const char32_t* text, size_t len, size_t start, size_t nmatch, Span* spans, int eflags,
         Span* extend) noexcept;
size_t groups(const Regex& re) noexcept;   // re_nsub
long info(const Regex& re) noexcept;       // re_info
void release(Regex* re) noexcept;
// regexport.c's (R2b, docs/sql-fts-extensions-design.md): the compiled
// regex's NFA (states, the initial and final ones, each state's out-arcs) and
// its colors (pseudocolors of the begin and the end, each color's characters;
// -1: too many to list).
struct NfaArc {
    int co, to;
};
inline constexpr int ColorWhite = 0, ColorRainbow = -2;
int nfa_states(const Regex& re) noexcept;
int nfa_initial(const Regex& re) noexcept;
int nfa_final(const Regex& re) noexcept;
int nfa_out_count(const Regex& re, int st) noexcept;
void nfa_out(const Regex& re, int st, NfaArc* arcs, int n) noexcept;
int colors(const Regex& re) noexcept;
bool color_is_begin(const Regex& re, int co) noexcept;
bool color_is_end(const Regex& re, int co) noexcept;
int color_char_count(const Regex& re, int co) noexcept;
void color_chars(const Regex& re, int co, char32_t* chars, int n) noexcept;
// pg_regerror's text of a code.
std::string error_text(int code, const Regex* re);

// The engine's side: the running statement's interrupt (pg_regex.cpp).
void check_interrupts() noexcept;
bool interrupted() noexcept;
bool stack_too_deep() noexcept;

}
