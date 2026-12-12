// The port of PostgreSQL's regular expressions (docs/sql-regex-design.md):
// what its sources take from the server's postgres.h, and no more. Not
// PostgreSQL's file; the names are its, for the sources to compile unchanged.
#pragma once

#include <cstddef>
#include <cstdio>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <climits>

using Oid = unsigned int;
#define InvalidOid ((Oid) 0)
#define OidIsValid(objectId) ((bool) ((objectId) != InvalidOid))

#define likely(x) __builtin_expect((x) != 0, 1)
#define unlikely(x) __builtin_expect((x) != 0, 0)
#define lengthof(array) (sizeof (array) / sizeof ((array)[0]))

// Assert: the build's assertions (regcustom.h makes the sources' assert() it).
[[noreturn]] void pg_regex_assert_failed(const char* condition, const char* file, int line) noexcept;
#ifdef NDEBUG
#define Assert(condition) ((void) true)
#else
#define Assert(condition) ((condition) ? (void) 0 : pg_regex_assert_failed(#condition, __FILE__, __LINE__))
#endif

#define pg_fallthrough [[fallthrough]]

inline unsigned char pg_ascii_toupper(unsigned char ch) { return ch >= 'a' && ch <= 'z' ? ch - ('a' - 'A') : ch; }
inline unsigned char pg_ascii_tolower(unsigned char ch) { return ch >= 'A' && ch <= 'Z' ? ch + ('a' - 'A') : ch; }

// Memory: the engine's own (PostgreSQL's contexts are not here); a failure
// is reported as REG_ESPACE by the engine, as with MCXT_ALLOC_NO_OOM.
#define MCXT_ALLOC_NO_OOM 0x02
inline void* palloc_extended(size_t size, int) { return std::malloc(size ? size : 1); }
inline void* palloc(size_t size) { return palloc_extended(size, 0); }
inline void pfree(void* p) { std::free(p); }
inline void* repalloc_extended(void* p, size_t size, int) { return std::realloc(p, size ? size : 1); }
#define palloc_array_extended(type, count, flags) ((type *) palloc_extended(sizeof(type) * (count), flags))
#define repalloc_array_extended(pointer, type, count, flags) ((type *) repalloc_extended(pointer, sizeof(type) * (count), flags))

// ereport(ERROR, ...): the port's callers never reach one (the collation is
// always the C one); reaching it is a programming error.
[[noreturn]] void pg_regex_unreachable(const char* what) noexcept;
#define ERROR 21
#define ereport(elevel, ...) pg_regex_unreachable("ereport")
#define errcode(sqlerrcode) 0
#define errmsg(...) 0
#define errhint(...) 0

// The server's text, only named in regex.h's prototypes of regexp.c.
struct varlena;
using text = varlena;

// A flexible array member (GNU C++ takes `T m[]` at a struct's end).
#define FLEXIBLE_ARRAY_MEMBER
