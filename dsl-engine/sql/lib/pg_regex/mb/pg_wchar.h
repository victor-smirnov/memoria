// The port's stand-in for PostgreSQL's mb/pg_wchar.h: a character is a code point.
#pragma once

#include <cstddef>

using pg_wchar = unsigned int;

enum pg_enc { PG_SQL_ASCII = 0, PG_UTF8 = 6 };
inline int GetDatabaseEncoding() { return PG_UTF8; }

// src/backend/utils/mb/wstrncmp.c's (PostgreSQL License).
inline int pg_char_and_wchar_strncmp(const char* s1, const pg_wchar* s2, size_t n)
{
    if (n == 0) return 0;
    do {
        if ((pg_wchar) ((unsigned char) *s1) != *s2++) return ((pg_wchar) ((unsigned char) *s1) - *(s2 - 1));
        if (*s1++ == 0) break;
    } while (--n != 0);
    return 0;
}
