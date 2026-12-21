// The port (docs/sql-fts-extensions-design.md): tsearch/ts_locale.h's class
// tests (ts_locale.c's, by the database's locale). Not PostgreSQL's file;
// FTS2 brings ts_locale.c's file reading.
#pragma once
#include <ctype.h>
#include <limits.h>
#include <wctype.h>
#include "postgres.h"
#include "mb/pg_wchar.h"
#include "utils/pg_locale.h"

#define TOUCHAR(x) (*((const unsigned char *) (x)))
#define t_iseq(x,c) (TOUCHAR(x) == (unsigned char) (c))
static inline int ts_copychar_with_len(void* dest, const void* src, int length)
{
    memcpy(dest, src, length);
    return length;
}
static inline int ts_copychar_cstr(void* dest, const void* src)
{
    return ts_copychar_with_len(dest, src, pg_mblen_cstr((const char*) src));
}
#define COPYCHAR ts_copychar_cstr

#define GENERATE_T_ISCLASS_DECL(character_class) \
extern int t_is##character_class##_with_len(const char* ptr, int mblen); \
extern int t_is##character_class##_cstr(const char* ptr); \
extern int t_is##character_class##_unbounded(const char* ptr); \
extern int t_is##character_class(const char* ptr);
GENERATE_T_ISCLASS_DECL(alnum)
GENERATE_T_ISCLASS_DECL(alpha)

// ts_locale.h's file reading (pg_port_rt.cpp): a file of share/tsearch_data
// built into the engine (pg_port::builtin_tsearch_file), else read from disk;
// its lines as tsearch_readline gives them (their newline kept), the
// errcontext of a line on the error stack.
typedef struct {
    const char* data;
    size_t len;
    size_t pos;
    char* owned;          // a file's bytes read from disk
    const char* filename;
    int lineno;
    char* curline;
    ErrorContextCallback cb;
} tsearch_readline_state;
bool tsearch_readline_begin(tsearch_readline_state* stp, const char* filename);
char* tsearch_readline(tsearch_readline_state* stp);
void tsearch_readline_end(tsearch_readline_state* stp);
