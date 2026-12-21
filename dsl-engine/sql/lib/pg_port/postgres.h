// The port of PostgreSQL's pg_trgm and full text search
// (docs/sql-fts-extensions-design.md): what their sources take from the
// server's postgres.h, and no more. Not PostgreSQL's file; the names are its,
// for the sources to compile unchanged (as C++, lib/pg_port_*.cpp).
//
// - Memory: palloc allocates from the running call's arena (pg_port::Call),
//   freed when the call ends; nothing survives a call but what the engine's
//   side copied out.
// - Errors: ereport(ERROR) records the error and longjmps to the call's
//   entry (pg_port::Call::run): the ported frames are C's, nothing in them
//   has a destructor. NOTICE and WARNING are collected for the statement.
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <climits>
#include <cctype>
#include <cmath>
#include <cfloat>

typedef int8_t int8;
typedef int16_t int16;
typedef int32_t int32;
typedef int64_t int64;
typedef uint8_t uint8;
typedef uint16_t uint16;
typedef uint32_t uint32;
typedef uint64_t uint64;
typedef uint8 bits8;
typedef uint16 bits16;
typedef uint32 bits32;
typedef size_t Size;
typedef unsigned int Index;
typedef float float4;
typedef double float8;
typedef unsigned int Oid;
typedef uintptr_t Datum;
typedef uint32 TransactionId;
typedef int16 AttrNumber;
typedef char* Pointer;

#define InvalidOid ((Oid) 0)
#define OidIsValid(objectId) ((bool) ((objectId) != InvalidOid))

#define PG_VERSION "19.0"
#define PG_VERSION_NUM 190000
#define PGDLLIMPORT
#define PGDLLEXPORT
#define FLEXIBLE_ARRAY_MEMBER
#define pg_noinline __attribute__((noinline))
#define pg_attribute_always_inline inline __attribute__((always_inline))
#define pg_attribute_unused() __attribute__((unused))
#define pg_attribute_noreturn() __attribute__((noreturn))
#define pg_attribute_printf(f, a)
#define pg_nodiscard [[nodiscard]]
#define pg_fallthrough [[fallthrough]]
#define pg_unreachable() __builtin_unreachable()
#define likely(x) __builtin_expect((x) != 0, 1)
#define unlikely(x) __builtin_expect((x) != 0, 0)
#define lengthof(array) (sizeof (array) / sizeof ((array)[0]))
#define Max(x, y) ((x) > (y) ? (x) : (y))
#define Min(x, y) ((x) < (y) ? (x) : (y))
#define Abs(x) ((x) >= 0 ? (x) : -(x))
#define i64abs(i) ((int64) labs(i))
#define IS_HIGHBIT_SET(ch) ((unsigned char)(ch) & 0x80)
#define HIGHBIT (0x80)
#define StaticAssertDecl(condition, errmessage) static_assert(condition, errmessage)
#define StaticAssertStmt(condition, errmessage) static_assert(condition, errmessage)
#define StaticAssertExpr(condition, errmessage) ((void) ({ static_assert(condition, errmessage); true; }))
#define CppAsString(identifier) #identifier
#define CppAsString2(x) CppAsString(x)
#define CppConcat(x, y) x##y
#define offsetof(type, field) __builtin_offsetof(type, field)
#define PG_INT32_MAX INT32_MAX
#define PG_INT32_MIN INT32_MIN
#define PG_INT16_MAX INT16_MAX
#define PG_INT16_MIN INT16_MIN
#define PG_INT64_MAX INT64_MAX
#define PG_INT64_MIN INT64_MIN
#define PG_UINT32_MAX UINT32_MAX
#define PG_UINT16_MAX UINT16_MAX
#define MAXIMUM_ALIGNOF 8
#define TYPEALIGN(ALIGNVAL, LEN) (((uintptr_t) (LEN) + ((ALIGNVAL) - 1)) & ~((uintptr_t) ((ALIGNVAL) - 1)))
#define SHORTALIGN(LEN) TYPEALIGN(2, (LEN))
#define INTALIGN(LEN) TYPEALIGN(4, (LEN))
#define LONGALIGN(LEN) TYPEALIGN(8, (LEN))
#define DOUBLEALIGN(LEN) TYPEALIGN(8, (LEN))
#define MAXALIGN(LEN) TYPEALIGN(MAXIMUM_ALIGNOF, (LEN))
#define NAMEDATALEN 64
#define BITS_PER_BYTE 8
#define BLCKSZ 8192
#define MaxAllocSize ((Size) 0x3fffffff)
#define AllocSizeIsValid(size) ((Size) (size) <= MaxAllocSize)

// Assert: the build's assertions.
[[noreturn]] void pg_port_assert_failed(const char* condition, const char* file, int line) noexcept;
#ifdef NDEBUG
#define Assert(condition) ((void) true)
#define AssertMacro(condition) ((void) true)
#else
#define Assert(condition) ((condition) ? (void) 0 : pg_port_assert_failed(#condition, __FILE__, __LINE__))
#define AssertMacro(condition) Assert(condition)
#endif
#define AssertArg(condition) Assert(condition)
#define AssertState(condition) Assert(condition)

// ---- memory: the call's arena (pg_port_rt.cpp)
typedef struct MemoryContextData* MemoryContext;
extern thread_local MemoryContext CurrentMemoryContext;
void* palloc(Size size);
void* palloc0(Size size);
void* palloc_extended(Size size, int flags);
void* repalloc(void* p, Size size);
void pfree(void* p);
char* pstrdup(const char* s);
char* pnstrdup(const char* s, Size len);
void* MemoryContextAlloc(MemoryContext c, Size size);
void* MemoryContextAllocZero(MemoryContext c, Size size);
char* MemoryContextStrdup(MemoryContext c, const char* s);
#define MCXT_ALLOC_HUGE 0x01
#define MCXT_ALLOC_NO_OOM 0x02
#define MCXT_ALLOC_ZERO 0x04
#define palloc_object(type) ((type *) palloc(sizeof(type)))
#define palloc0_object(type) ((type *) palloc0(sizeof(type)))
#define palloc_array(type, count) ((type *) palloc(sizeof(type) * (count)))
#define palloc0_array(type, count) ((type *) palloc0(sizeof(type) * (count)))
#define repalloc_array(pointer, type, count) ((type *) repalloc(pointer, sizeof(type) * (count)))
void* repalloc0(void* p, Size oldsize, Size size);
#define repalloc0_array(pointer, type, oldcount, count) ((type *) repalloc0(pointer, sizeof(type) * (oldcount), sizeof(type) * (count)))
#define MemSet(start, val, len) memset(start, val, len)
#define MemSetAligned(start, val, len) memset(start, val, len)

// ---- errors (utils/elog.h's, pg_port_rt.cpp)
#define DEBUG5 10
#define DEBUG4 11
#define DEBUG3 12
#define DEBUG2 13
#define DEBUG1 14
#define LOG 15
#define LOG_SERVER_ONLY 16
#define COMMERROR LOG_SERVER_ONLY
#define INFO 17
#define NOTICE 18
#define WARNING 19
#define WARNING_CLIENT_ONLY 20
#define ERROR 21
#define FATAL 22
#define PANIC 23
#include "utils/errcodes.h"
bool pg_port_errstart(int elevel) noexcept;
void pg_port_errfinish(int elevel);
int errcode(const char* sqlstate);
int errmsg(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
int errmsg_internal(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
int errmsg_plural(const char* fmt_singular, const char* fmt_plural, unsigned long n, ...);
int errdetail(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
int errdetail_internal(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
int errdetail_plural(const char* fmt_singular, const char* fmt_plural, unsigned long n, ...);
int errhint(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
int errcontext_msg(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
int errposition(int cursorpos);
#define errcontext errcontext_msg
// elog.h's error context stack: its callbacks' errcontext() lines go with a
// report (pg_port_rt.cpp's errfinish); a call's jump restores it.
typedef struct ErrorContextCallback {
    struct ErrorContextCallback* previous;
    void (*callback) (void* arg);
    void* arg;
} ErrorContextCallback;
extern thread_local ErrorContextCallback* error_context_stack;
#define ereport(elevel, ...) \
    do { if (pg_port_errstart(elevel)) { (void) (__VA_ARGS__); pg_port_errfinish(elevel); } \
         if (__builtin_constant_p(elevel) && (elevel) >= ERROR) __builtin_unreachable(); } while (0)
#define elog(elevel, ...) \
    do { if (pg_port_errstart(elevel)) { errcode(ERRCODE_INTERNAL_ERROR); errmsg_internal(__VA_ARGS__); pg_port_errfinish(elevel); } \
         if (__builtin_constant_p(elevel) && (elevel) >= ERROR) __builtin_unreachable(); } while (0)
#define _(x) (x)
#define gettext_noop(x) (x)
#define N_(x) (x)

// Soft errors (utils/elog.h's errsave, ereturn): a context the engine passed
// (nodes/miscnodes.h's ErrorSaveContext) records the error, else it is the
// call's error.
struct Node;
bool pg_port_errsave_start(struct Node* context);
void pg_port_errsave_finish(struct Node* context);
#define errsave(context, ...) \
    do { struct Node* pg_port_ctx_ = (struct Node*) (context); \
         if (pg_port_errsave_start(pg_port_ctx_)) { (void) (__VA_ARGS__); pg_port_errsave_finish(pg_port_ctx_); } } while (0)
#define ereturn(context, dummy_value, ...) \
    do { errsave(context, __VA_ARGS__); return dummy_value; } while (0)

// common/string.h's
int strtoint(const char* str, char** endptr, int base);
// common/psprintf.h's
char* psprintf(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
// port.h's
#define MAXPGPATH 1024
extern char my_exec_path[MAXPGPATH];
void get_share_path(const char* my_exec_path, char* ret_path);
int pg_qsort_strcmp(const void* a, const void* b);
typedef int (*qsort_arg_comparator) (const void* a, const void* b, void* arg);
void qsort_arg(void* base, size_t nel, size_t elsize, qsort_arg_comparator cmp, void* arg);
#define pg_qsort(a, b, c, d) qsort(a, b, c, d)
int pg_strcasecmp(const char* s1, const char* s2);
int pg_strncasecmp(const char* s1, const char* s2, size_t n);
unsigned char pg_tolower(unsigned char ch);
unsigned char pg_toupper(unsigned char ch);
size_t strlcpy(char* dst, const char* src, size_t siz);

// The running statement's interrupt (the engine's).
void pg_port_check_interrupts();
#define CHECK_FOR_INTERRUPTS() pg_port_check_interrupts()
void check_stack_depth(void);

// ---- varlena: a 4-byte length header, never toasted or short
struct varlena {
    char vl_len_[4];
    char vl_dat[FLEXIBLE_ARRAY_MEMBER];
};
typedef struct varlena text;
typedef struct varlena bytea;
typedef struct varlena BpChar;
typedef struct varlena VarChar;
#define VARHDRSZ ((int32) sizeof(int32))
inline uint32 pg_port_varsize(const void* p) { uint32 n; memcpy(&n, p, 4); return n; }
#define VARSIZE(PTR) pg_port_varsize(PTR)
#define VARSIZE_ANY(PTR) pg_port_varsize(PTR)
#define VARSIZE_ANY_EXHDR(PTR) ((int) (pg_port_varsize(PTR) - VARHDRSZ))
#define VARDATA(PTR) (((char*) (PTR)) + VARHDRSZ)
#define VARDATA_ANY(PTR) (((char*) (PTR)) + VARHDRSZ)
#define SET_VARSIZE(PTR, len) do { uint32 pg_port_n_ = (uint32) (len); memcpy((PTR), &pg_port_n_, 4); } while (0)
#define VARATT_IS_EXTENDED(PTR) false
#define VARATT_IS_COMPRESSED(PTR) false
#define VARATT_IS_EXTERNAL(PTR) false
#define VARATT_IS_SHORT(PTR) false
#define VARSIZE_SHORT(PTR) 0
#define VARDATA_SHORT(PTR) VARDATA(PTR)
#define VARHDRSZ_SHORT 1
#define PG_DETOAST_DATUM(d) ((struct varlena*) (d))
#define PG_DETOAST_DATUM_COPY(d) pg_port_copy_varlena((struct varlena*) (d))
#define PG_DETOAST_DATUM_SLICE(d, f, c) ((struct varlena*) (d))
#define PG_DETOAST_DATUM_PACKED(d) ((struct varlena*) (d))
struct varlena* pg_port_copy_varlena(const struct varlena* v);
#define pg_detoast_datum(v) (v)
#define pg_detoast_datum_packed(v) (v)

// ---- Datum
#define PointerGetDatum(X) ((Datum) (X))
#define DatumGetPointer(X) ((Pointer) (X))
#define CStringGetDatum(X) PointerGetDatum(X)
#define DatumGetCString(X) ((char*) DatumGetPointer(X))
#define BoolGetDatum(X) ((Datum) ((X) ? 1 : 0))
#define DatumGetBool(X) ((bool) ((X) != 0))
#define CharGetDatum(X) ((Datum) (X))
#define DatumGetChar(X) ((char) (X))
#define Int8GetDatum(X) ((Datum) (X))
#define Int16GetDatum(X) ((Datum) (X))
#define DatumGetInt16(X) ((int16) (X))
#define UInt16GetDatum(X) ((Datum) (X))
#define DatumGetUInt16(X) ((uint16) (X))
#define Int32GetDatum(X) ((Datum) (X))
#define DatumGetInt32(X) ((int32) (X))
#define UInt32GetDatum(X) ((Datum) (X))
#define DatumGetUInt32(X) ((uint32) (X))
#define ObjectIdGetDatum(X) ((Datum) (X))
#define DatumGetObjectId(X) ((Oid) (X))
#define Int64GetDatum(X) ((Datum) (X))
#define DatumGetInt64(X) ((int64) (X))
#define UInt64GetDatum(X) ((Datum) (X))
#define DatumGetUInt64(X) ((uint64) (X))
inline Datum Float4GetDatum(float4 x) { uint32 u; memcpy(&u, &x, 4); return (Datum) u; }
inline float4 DatumGetFloat4(Datum d) { uint32 u = (uint32) d; float4 x; memcpy(&x, &u, 4); return x; }
inline Datum Float8GetDatum(float8 x) { uint64 u; memcpy(&u, &x, 8); return (Datum) u; }
inline float8 DatumGetFloat8(Datum d) { uint64 u = (uint64) d; float8 x; memcpy(&x, &u, 8); return x; }
#define DatumGetTextP(X) ((text*) DatumGetPointer(X))
#define DatumGetTextPP(X) ((text*) DatumGetPointer(X))
#define DatumGetByteaPP(X) ((bytea*) DatumGetPointer(X))

// fmgr.h's calling convention, as the server's headers bring it.
#include "fmgr.h"
