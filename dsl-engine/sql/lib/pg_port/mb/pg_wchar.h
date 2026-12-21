// The port (docs/sql-fts-extensions-design.md): mb/pg_wchar.h's names, the
// database's encoding always UTF8 (the engine's). Not PostgreSQL's file.
#pragma once
#include "postgres.h"

typedef unsigned int pg_wchar;
// pg_enc's numbers (the ones the sources name; the database's is PG_UTF8).
typedef enum pg_enc {
    PG_SQL_ASCII = 0,
    PG_UTF8 = 6,
    PG_LATIN1 = 8,
    PG_LATIN2 = 9,
    PG_KOI8R = 22,
} pg_enc;
#define MAX_MULTIBYTE_CHAR_LEN 4
#define pg_char_to_encoding(name) PG_UTF8

// pg_utf_mblen: the length a lead byte says.
inline int pg_utf_mblen(const unsigned char* s)
{
    if ((*s & 0x80) == 0) return 1;
    if ((*s & 0xe0) == 0xc0) return 2;
    if ((*s & 0xf0) == 0xe0) return 3;
    if ((*s & 0xf8) == 0xf0) return 4;
    return 1;
}
[[noreturn]] void report_invalid_encoding_db(const char* mbstr, int mblen, int len);
inline int pg_mblen_unbounded(const char* mbstr) { return pg_utf_mblen((const unsigned char*) mbstr); }
inline int pg_mblen(const char* mbstr) { return pg_mblen_unbounded(mbstr); }
inline int pg_mblen_range(const char* mbstr, const char* end)
{
    const int length = pg_utf_mblen((const unsigned char*) mbstr);
    if (unlikely(mbstr + length > end)) report_invalid_encoding_db(mbstr, length, int(end - mbstr));
    return length;
}
inline int pg_mblen_with_len(const char* mbstr, int limit)
{
    const int length = pg_utf_mblen((const unsigned char*) mbstr);
    if (unlikely(length > limit)) report_invalid_encoding_db(mbstr, length, limit);
    return length;
}
inline int pg_mblen_cstr(const char* mbstr)
{
    const int length = pg_utf_mblen((const unsigned char*) mbstr);
    for (int i = 1; i < length; ++i) {
        if (unlikely(mbstr[i] == 0)) report_invalid_encoding_db(mbstr, length, i);
    }
    return length;
}
inline int pg_database_encoding_max_length(void) { return 4; }
inline int pg_encoding_max_length(int) { return 4; }
inline int GetDatabaseEncoding(void) { return PG_UTF8; }
inline const char* GetDatabaseEncodingName(void) { return "UTF8"; }
// UTF-8 to code points (pg_utf2wchar_with_len): the number made.
int pg_mb2wchar_with_len(const char* from, pg_wchar* to, int len);
int pg_wchar2mb_with_len(const pg_wchar* from, char* to, int len);
int pg_mbstrlen_with_len(const char* mbstr, int limit);
int pg_mbcharcliplen(const char* mbstr, int len, int limit);
int pg_mbcliplen(const char* mbstr, int len, int limit);
bool pg_verifymbstr(const char* mbstr, int len, bool noError);
int pg_dsplen(const char* mbstr);
// Text of `encoding` (UTF-8 only) in the database's: validated, the same bytes.
char* pg_any_to_server(const char* s, int len, int encoding);
char* pg_server_to_any(const char* s, int len, int encoding);
int pg_utf_dsplen(const unsigned char* s);
