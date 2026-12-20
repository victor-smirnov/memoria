// The port of PostgreSQL's pg_trgm and full text search
// (docs/sql-fts-extensions-design.md): its runtime, what the sources take from
// the server (palloc, ereport, the locale, text, arrays). PostgreSQL's names
// are defined here; the engine's side is pg_port.hpp.

// The engine's headers first: the port's macros (Max, Assert, ERROR) after them.
#include "pg_port.hpp"
#include "pg_regex_raw.hpp"
#include <memoria/sql/collation.hpp>

#include <csetjmp>
#include <cstdarg>
#include <exception>
#include <string>
#include <unistd.h>

#include "postgres.h"
#include "fmgr.h"
#include "mb/pg_wchar.h"
#include "utils/pg_locale.h"
#include "utils/memutils.h"
#include "utils/formatting.h"
#include "utils/guc.h"
#include "utils/lsyscache.h"
#include "utils/builtins.h"
#include "utils/array.h"
#include "catalog/pg_type.h"
#include "catalog/pg_collation_d.h"
#include "tsearch/ts_locale.h"
#include "lib/stringinfo.h"
#include "libpq/pqformat.h"
#include "nodes/miscnodes.h"
#include "nodes/pg_list.h"
#include "commands/defrem.h"
#include "utils/jsonfuncs.h"
#include "utils/hsearch.h"

#include <cstring>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace pp = memoria::sql::pg_port;

namespace {

// A memory context (utils/memutils.h's): its chunks, each after a header
// naming its context, are cut from regions of RegionSize bytes in turn (a
// pfree gives back only the last one cut, as a repalloc of it grows in
// place); a chunk above BigChunk is a malloc of its own, freed by pfree. Its
// children are deleted with it. A call's arena is one (made and deleted by
// pg_port::Call), so a call's pallocs cost no malloc each (FTS2: they were a
// third of to_tsvector's); a dictionary's lives longer (pg_ts_cache.cpp's).
// A thread keeps a few regions freed for its next contexts.
struct Chunk {
    MemoryContextData* owner;
    uint32_t size;   // as asked
    uint32_t big;    // 1: a Big's
};
static_assert(sizeof(Chunk) == 16);

struct Big {
    Big* prev;
    Big* next;
    Chunk head;
};
static_assert(sizeof(Big) == 32);

struct Region {
    Region* next;
    uint32_t cap;
    uint32_t used;
    alignas(16) unsigned char data[];
};
static_assert(sizeof(Region) == 16);

constexpr size_t RegionSize = 8192;
constexpr size_t RegionCap = RegionSize - sizeof(Region);
constexpr size_t BigChunk = 1024;
constexpr size_t KeptRegions = 16;

constexpr size_t align16(size_t n) noexcept { return (n + 15) & ~size_t(15); }

struct RegionCache {
    Region* free{};
    size_t count{};

    ~RegionCache()
    {
        while (free) {
            Region* n = free->next;
            std::free(free);
            free = n;
        }
    }
};
thread_local RegionCache tl_regions;

void region_release(Region* r) noexcept
{
    auto& c = tl_regions;
    if (c.count < KeptRegions) {
        r->next = c.free;
        c.free = r;
        c.count++;
    }
    else {
        std::free(r);
    }
}

}

struct MemoryContextData {
    Region* regions{};
    Big* bigs{};
    MemoryContextData* parent{};
    MemoryContextData* first_child{};
    MemoryContextData* next_sibling{};
    MemoryContextData* prev_sibling{};
    MemoryContextCallback* reset_cbs{};   // run (last registered first) before the blocks go

    void reset_blocks() noexcept
    {
        while (MemoryContextCallback* cb = reset_cbs) {
            reset_cbs = cb->next;
            cb->func(cb->arg);
        }
        for (Big* b = bigs; b;) {
            Big* n = b->next;
            std::free(b);
            b = n;
        }
        bigs = nullptr;
        for (Region* r = regions; r;) {
            Region* n = r->next;
            region_release(r);
            r = n;
        }
        regions = nullptr;
    }
};

namespace {

void context_unlink(MemoryContextData* c) noexcept
{
    if (!c->parent) return;
    if (c->prev_sibling) c->prev_sibling->next_sibling = c->next_sibling;
    else c->parent->first_child = c->next_sibling;
    if (c->next_sibling) c->next_sibling->prev_sibling = c->prev_sibling;
    c->parent = c->prev_sibling = c->next_sibling = nullptr;
}

void context_delete_children(MemoryContextData* c) noexcept;

void context_delete(MemoryContextData* c) noexcept
{
    context_delete_children(c);
    context_unlink(c);
    c->reset_blocks();
    delete c;
}

void context_delete_children(MemoryContextData* c) noexcept
{
    while (c->first_child) context_delete(c->first_child);
}

MemoryContextData* context_create(MemoryContextData* parent) noexcept
{
    auto* c = new MemoryContextData;
    if (parent) {
        c->parent = parent;
        c->next_sibling = parent->first_child;
        if (c->next_sibling) c->next_sibling->prev_sibling = c;
        parent->first_child = c;
    }
    return c;
}
thread_local const pp::Env* tl_env = nullptr;
thread_local std::jmp_buf* tl_jump = nullptr;
thread_local pp::Report* tl_error = nullptr;
// The report being made (errstart .. errfinish).
thread_local pp::Report tl_report;

Chunk* chunk_of(void* p) { return static_cast<Chunk*>(p) - 1; }

// The chunk is its context's last one cut (pfree and repalloc in place).
bool last_cut(const Chunk* ch) noexcept
{
    const Region* r = ch->owner->regions;
    return r && reinterpret_cast<const unsigned char*>(ch) + sizeof(Chunk) + align16(ch->size) == r->data + r->used;
}

void* context_alloc(MemoryContextData* c, size_t size, bool zero)
{
    if (!c) std::terminate();   // a source's function called outside a Call
    if (size > MaxAllocSize) {
        ereport(ERROR, (errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED), errmsg("invalid memory alloc request size %zu", size)));
    }
    if (size > BigChunk) {
        auto* b = static_cast<Big*>(zero ? std::calloc(1, sizeof(Big) + size) : std::malloc(sizeof(Big) + size));
        if (!b) ereport(ERROR, (errcode(ERRCODE_OUT_OF_MEMORY), errmsg("out of memory")));
        b->head = Chunk{c, uint32_t(size), 1};
        b->prev = nullptr;
        b->next = c->bigs;
        if (b->next) b->next->prev = b;
        c->bigs = b;
        return &b->head + 1;
    }
    const size_t need = sizeof(Chunk) + align16(size);
    Region* r = c->regions;
    if (!r || r->used + need > r->cap) {
        auto& cache = tl_regions;
        if (cache.free) {
            r = cache.free;
            cache.free = r->next;
            cache.count--;
        }
        else {
            r = static_cast<Region*>(std::malloc(RegionSize));
            if (!r) ereport(ERROR, (errcode(ERRCODE_OUT_OF_MEMORY), errmsg("out of memory")));
        }
        r->cap = uint32_t(RegionCap);
        r->used = 0;
        r->next = c->regions;
        c->regions = r;
    }
    auto* ch = reinterpret_cast<Chunk*>(r->data + r->used);
    r->used += uint32_t(need);
    *ch = Chunk{c, uint32_t(size), 0};
    if (zero) std::memset(ch + 1, 0, size);
    return ch + 1;
}

std::string vformat(const char* fmt, va_list ap)
{
    va_list aq;
    va_copy(aq, ap);
    const int n = std::vsnprintf(nullptr, 0, fmt, aq);
    va_end(aq);
    std::string s(n > 0 ? size_t(n) : 0, '\0');
    if (n > 0) std::vsnprintf(s.data(), size_t(n) + 1, fmt, ap);
    return s;
}

thread_local pg_locale_struct db_locale;
pg_locale_struct c_locale{true, true, true, 0};
// A database's ctype of the kinds Env's ctype_kind takes, made once.
pg_locale_struct db_locales[] = {{true, false, true, 0}, {true, false, true, 1}, {true, false, true, 2}, {true, false, true, 3}};

pg_locale_t locale_of(const pp::Env* env)
{
    const int kind = env ? env->ctype_kind : 0;
    if (kind == 0) return &c_locale;
    if (unsigned(kind) < std::size(db_locales)) [[likely]] return &db_locales[kind];
    db_locale = pg_locale_struct{true, false, true, kind};
    return &db_locale;
}

}

// ---- the engine's side

thread_local MemoryContext CurrentMemoryContext = nullptr;
thread_local pg_locale_t pg_port_db_locale = &c_locale;
thread_local ErrorContextCallback* error_context_stack = nullptr;

pp::Call::Call(const Env& env)
    : prev_env_(tl_env), prev_arena_(CurrentMemoryContext), arena_(context_create(nullptr))
{
    tl_env = &env;
    pg_port_db_locale = locale_of(&env);
    CurrentMemoryContext = static_cast<MemoryContext>(arena_);
}

pp::Call::~Call()
{
    context_delete(static_cast<MemoryContext>(arena_));
    CurrentMemoryContext = static_cast<MemoryContext>(prev_arena_);
    tl_env = prev_env_;
    pg_port_db_locale = locale_of(prev_env_);
}

bool pp::Call::run(void (*fn)(void*), void* arg)
{
    // The ported frames between here and an ereport are C's: no destructors
    // skipped by the jump. This frame's locals are written before setjmp.
    std::jmp_buf jump;
    std::jmp_buf* const prev_jump = tl_jump;
    Report* const prev_error = tl_error;
    ErrorContextCallback* const prev_context = error_context_stack;
    tl_jump = &jump;
    tl_error = &error_;
    if (setjmp(jump) == 0) {
        fn(arg);
        tl_jump = prev_jump;
        tl_error = prev_error;
        return true;
    }
    // A jump from inside a MemoryContextSwitchTo or an error context's
    // push: the call's own again.
    tl_jump = prev_jump;
    tl_error = prev_error;
    error_context_stack = prev_context;
    CurrentMemoryContext = static_cast<MemoryContext>(arena_);
    return false;
}

// ---- memory

void* palloc(Size size) { return context_alloc(CurrentMemoryContext, size, false); }
void* palloc0(Size size) { return context_alloc(CurrentMemoryContext, size, true); }
void* palloc_extended(Size size, int flags) { return context_alloc(CurrentMemoryContext, size, flags & MCXT_ALLOC_ZERO); }
void* MemoryContextAlloc(MemoryContext c, Size size) { return context_alloc(c, size, false); }
void* MemoryContextAllocZero(MemoryContext c, Size size) { return context_alloc(c, size, true); }
char* MemoryContextStrdup(MemoryContext c, const char* s)
{
    const size_t n = std::strlen(s);
    auto* r = static_cast<char*>(context_alloc(c, n + 1, false));
    std::memcpy(r, s, n + 1);
    return r;
}

MemoryContext pg_port_context_create(MemoryContext parent) { return context_create(parent); }
void MemoryContextRegisterResetCallback(MemoryContext c, MemoryContextCallback* cb)
{
    cb->next = c->reset_cbs;
    c->reset_cbs = cb;
}
void MemoryContextDelete(MemoryContext c) { if (c) context_delete(c); }
void MemoryContextReset(MemoryContext c)
{
    context_delete_children(c);
    c->reset_blocks();
}
void MemoryContextResetOnly(MemoryContext c) { c->reset_blocks(); }
void MemoryContextDeleteChildren(MemoryContext c) { context_delete_children(c); }
void MemoryContextSetParent(MemoryContext c, MemoryContext parent)
{
    context_unlink(c);
    if (parent) {
        c->parent = parent;
        c->next_sibling = parent->first_child;
        if (c->next_sibling) c->next_sibling->prev_sibling = c;
        parent->first_child = c;
    }
}
MemoryContext GetMemoryChunkContext(void* p) { return chunk_of(p)->owner; }

void pfree(void* p)
{
    if (!p) return;
    Chunk* ch = chunk_of(p);
    if (ch->big) {
        auto* b = reinterpret_cast<Big*>(reinterpret_cast<unsigned char*>(ch) - offsetof(Big, head));
        if (b->prev) b->prev->next = b->next;
        else ch->owner->bigs = b->next;
        if (b->next) b->next->prev = b->prev;
        std::free(b);
        return;
    }
    if (last_cut(ch)) ch->owner->regions->used -= uint32_t(sizeof(Chunk) + align16(ch->size));
}

void* repalloc(void* p, Size size)
{
    if (!p) return palloc(size);
    Chunk* ch = chunk_of(p);
    // The last chunk cut grows (shrinks) in place while its region has room.
    if (!ch->big && size <= BigChunk && last_cut(ch)) {
        Region* r = ch->owner->regions;
        const size_t base = size_t(reinterpret_cast<unsigned char*>(ch) - r->data);
        if (base + sizeof(Chunk) + align16(size) <= r->cap) {
            r->used = uint32_t(base + sizeof(Chunk) + align16(size));
            ch->size = uint32_t(size);
            return p;
        }
    }
    // Else in the chunk's own context (PostgreSQL's repalloc).
    const size_t old = ch->size;
    void* n = context_alloc(ch->owner, size, false);
    std::memcpy(n, p, old < size ? old : size);
    pfree(p);
    return n;
}

void* repalloc0(void* p, Size oldsize, Size size)
{
    auto* n = static_cast<char*>(repalloc(p, size));
    if (size > oldsize) std::memset(n + oldsize, 0, size - oldsize);
    return n;
}

char* pstrdup(const char* s) { return pnstrdup(s, std::strlen(s)); }

char* pnstrdup(const char* s, Size len)
{
    Size n = 0;
    while (n < len && s[n]) n++;
    auto* r = static_cast<char*>(palloc(n + 1));
    std::memcpy(r, s, n);
    r[n] = '\0';
    return r;
}

struct varlena* pg_port_copy_varlena(const struct varlena* v)
{
    const uint32 n = VARSIZE(v);
    auto* r = static_cast<struct varlena*>(palloc(n));
    std::memcpy(r, v, n);
    return r;
}

// ---- errors

void pg_port_assert_failed(const char* condition, const char* file, int line) noexcept
{
    std::fprintf(stderr, "memoria: pg_port: assertion \"%s\" failed at %s:%d\n", condition, file, line);
    std::abort();
}

bool pg_port_errstart(int elevel) noexcept
{
    if (elevel < NOTICE) return false;   // DEBUG, LOG, INFO: not shown
    tl_report = pp::Report{};
    tl_report.elevel = elevel >= ERROR ? ERROR : elevel;
    tl_report.sqlstate = elevel >= ERROR ? "XX000" : elevel == WARNING ? "01000" : "00000";
    return true;
}

void pg_port_errfinish(int elevel)
{
    // errcontext()s of the callbacks on the stack (elog.c's errfinish).
    for (ErrorContextCallback* e = error_context_stack; e; e = e->previous) {
        if (e->callback) e->callback(e->arg);
    }
    if (elevel >= ERROR) {
        if (!tl_jump || !tl_error) std::terminate();   // an error outside a Call
        *tl_error = std::move(tl_report);
        std::longjmp(*tl_jump, 1);
    }
    if (tl_env && tl_env->notices) tl_env->notices->push_back(std::move(tl_report));
}

// Soft errors: a context of the engine's records the report (its last one
// for pg_port::soft_error()), a hard error otherwise.
namespace {
thread_local pp::Report tl_soft;
bool soft_context(Node* context)
{
    return context && IsA(context, ErrorSaveContext);
}
}

const pp::Report& pp::soft_error() { return tl_soft; }

const pp::Env* pp::current_env() { return tl_env; }

bool pg_port_errsave_start(Node* context)
{
    return pg_port_errstart(ERROR);
}

void pg_port_errsave_finish(Node* context)
{
    if (!soft_context(context)) pg_port_errfinish(ERROR);
    reinterpret_cast<ErrorSaveContext*>(context)->error_occurred = true;
    tl_soft = std::move(tl_report);
}

bool equal(const void* a, const void* b)
{
    if (a == b) return true;
    elog(ERROR, "the port compares no nodes");
}

void* copyObjectImpl(const void*)
{
    elog(ERROR, "the port copies no nodes");
}

int errcode(const char* sqlstate)
{
    tl_report.sqlstate = sqlstate;
    return 0;
}

#define PG_PORT_FORMAT(field) do { va_list ap; va_start(ap, fmt); tl_report.field = vformat(fmt, ap); va_end(ap); } while (0)
int errmsg(const char* fmt, ...) { PG_PORT_FORMAT(message); return 0; }
int errmsg_internal(const char* fmt, ...) { PG_PORT_FORMAT(message); return 0; }
int errdetail(const char* fmt, ...) { PG_PORT_FORMAT(detail); return 0; }
int errdetail_internal(const char* fmt, ...) { PG_PORT_FORMAT(detail); return 0; }
int errhint(const char* fmt, ...) { PG_PORT_FORMAT(hint); return 0; }
int errcontext_msg(const char* fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    std::string line = vformat(fmt, ap);
    va_end(ap);
    if (!tl_report.context.empty()) tl_report.context += "\n";
    tl_report.context += line;
    return 0;
}
int errposition(int) { return 0; }
#undef PG_PORT_FORMAT

int errmsg_plural(const char* fmt_singular, const char* fmt_plural, unsigned long n, ...)
{
    va_list ap;
    va_start(ap, n);
    tl_report.message = vformat(n == 1 ? fmt_singular : fmt_plural, ap);
    va_end(ap);
    return 0;
}

int errdetail_plural(const char* fmt_singular, const char* fmt_plural, unsigned long n, ...)
{
    va_list ap;
    va_start(ap, n);
    tl_report.detail = vformat(n == 1 ? fmt_singular : fmt_plural, ap);
    va_end(ap);
    return 0;
}

void pg_port_check_interrupts()
{
    if (memoria::sql::pgre_raw::interrupted()) {
        ereport(ERROR, (errcode(ERRCODE_QUERY_CANCELED), errmsg("canceling statement due to user request")));
    }
}

void check_stack_depth(void)
{
    if (memoria::sql::pgre_raw::stack_too_deep()) {
        ereport(ERROR, (errcode(ERRCODE_STATEMENT_TOO_COMPLEX), errmsg("stack depth limit exceeded"),
                        errhint("Increase the configuration parameter \"max_stack_depth\" (currently 2048kB), after ensuring the platform's stack depth limit is adequate.")));
    }
}

Datum pg_port_direct_call(PGFunction func, Oid collation, int nargs, const Datum* args)
{
    FunctionCallInfoBaseData fc{};
    fc.fncollation = collation;
    fc.nargs = short(nargs);
    for (int i = 0; i < nargs; i++) fc.args[i].value = args[i];
    const Datum r = func(&fc);
    if (fc.isnull) elog(ERROR, "function returned NULL");
    return r;
}

Datum pg_port_fmgr_call(FmgrInfo* flinfo, Oid collation, int nargs, const Datum* args)
{
    FunctionCallInfoBaseData fc{};
    fc.flinfo = flinfo;
    fc.fncollation = collation;
    fc.nargs = short(nargs);
    for (int i = 0; i < nargs; i++) fc.args[i].value = args[i];
    const Datum r = flinfo->fn_addr(&fc);
    if (fc.isnull) elog(ERROR, "function %u returned NULL", flinfo->fn_oid);
    return r;
}

// ---- encoding (UTF8)

void report_invalid_encoding_db(const char* mbstr, int mblen, int len)
{
    char buf[8 * 5 + 1];
    char* p = buf;
    const int jlimit = mblen < len ? mblen : len;
    for (int j = 0; j < jlimit && j < 8; j++) {
        p += std::snprintf(p, 6, "0x%02x", static_cast<unsigned char>(mbstr[j]));
        if (j < jlimit - 1) p += std::snprintf(p, 2, " ");
    }
    ereport(ERROR, (errcode(ERRCODE_CHARACTER_NOT_IN_REPERTOIRE), errmsg("invalid byte sequence for encoding \"UTF8\": %s", buf)));
}

int pg_mb2wchar_with_len(const char* from, pg_wchar* to, int len)
{
    // pg_utf2wchar_with_len: a truncated sequence ends the string.
    const auto* s = reinterpret_cast<const unsigned char*>(from);
    int cnt = 0;
    while (len > 0 && *s) {
        uint32 c;
        if ((*s & 0x80) == 0) { c = s[0]; s++; len--; }
        else if ((*s & 0xe0) == 0xc0) {
            if (len < 2) break;
            c = ((s[0] & 0x1f) << 6) | (s[1] & 0x3f); s += 2; len -= 2;
        }
        else if ((*s & 0xf0) == 0xe0) {
            if (len < 3) break;
            c = ((s[0] & 0x0f) << 12) | ((s[1] & 0x3f) << 6) | (s[2] & 0x3f); s += 3; len -= 3;
        }
        else if ((*s & 0xf8) == 0xf0) {
            if (len < 4) break;
            c = ((s[0] & 0x07) << 18) | ((s[1] & 0x3f) << 12) | ((s[2] & 0x3f) << 6) | (s[3] & 0x3f); s += 4; len -= 4;
        }
        else { c = s[0]; s++; len--; }
        *to++ = c;
        cnt++;
    }
    *to = 0;
    return cnt;
}

int pg_wchar2mb_with_len(const pg_wchar* from, char* to, int len)
{
    int cnt = 0;
    auto* d = reinterpret_cast<unsigned char*>(to);
    while (len > 0 && *from) {
        const uint32 c = *from++;
        int n;
        if (c <= 0x7f) { d[0] = uint8(c); n = 1; }
        else if (c <= 0x7ff) { d[0] = uint8(0xc0 | (c >> 6)); d[1] = uint8(0x80 | (c & 0x3f)); n = 2; }
        else if (c <= 0xffff) { d[0] = uint8(0xe0 | (c >> 12)); d[1] = uint8(0x80 | ((c >> 6) & 0x3f)); d[2] = uint8(0x80 | (c & 0x3f)); n = 3; }
        else { d[0] = uint8(0xf0 | (c >> 18)); d[1] = uint8(0x80 | ((c >> 12) & 0x3f)); d[2] = uint8(0x80 | ((c >> 6) & 0x3f)); d[3] = uint8(0x80 | (c & 0x3f)); n = 4; }
        d += n;
        cnt += n;
        len--;
    }
    *d = 0;
    return cnt;
}

int pg_mbstrlen_with_len(const char* mbstr, int limit)
{
    int len = 0;
    while (limit > 0 && *mbstr) {
        const int l = pg_mblen_with_len(mbstr, limit);
        limit -= l;
        mbstr += l;
        len++;
    }
    return len;
}

int pg_mbcharcliplen(const char* mbstr, int len, int limit)
{
    int clen = 0, nch = 0;
    while (len > 0 && *mbstr) {
        const int l = pg_mblen_with_len(mbstr, len);
        nch++;
        if (nch > limit) break;
        clen += l;
        len -= l;
        mbstr += l;
    }
    return clen;
}

int pg_mbcliplen(const char* mbstr, int len, int limit)
{
    int clen = 0;
    while (len > 0 && *mbstr) {
        const int l = pg_mblen_with_len(mbstr, len);
        if (clen + l > limit) break;
        clen += l;
        if (clen == limit) break;
        len -= l;
        mbstr += l;
    }
    return clen;
}

bool pg_verifymbstr(const char* mbstr, int len, bool noError)
{
    const auto* s = reinterpret_cast<const unsigned char*>(mbstr);
    int i = 0;
    while (i < len) {
        const int l = pg_utf_mblen(s + i);
        bool ok = s[i] != 0 && i + l <= len;
        for (int k = 1; ok && k < l; k++) ok = (s[i + k] & 0xc0) == 0x80;
        if (!ok) {
            if (noError) return false;
            report_invalid_encoding_db(mbstr + i, l, len - i);
        }
        i += l;
    }
    return true;
}

// wchar.c's display width: 0 a non-spacing (combining) character, 2 a wide
// one, -1 a control (PostgreSQL's tables, common/unicode_*_table.h).
namespace {
struct mbinterval {
    unsigned int first;
    unsigned int last;
};
int mbbisearch(pg_wchar ucs, const mbinterval* table, int max)
{
    int min = 0;
    if (ucs < table[0].first || ucs > table[max].last) return 0;
    while (max >= min) {
        const int mid = (min + max) / 2;
        if (ucs > table[mid].last) min = mid + 1;
        else if (ucs < table[mid].first) max = mid - 1;
        else return 1;
    }
    return 0;
}
int ucs_wcwidth(pg_wchar ucs)
{
#include "common/unicode_nonspacing_table.h"
#include "common/unicode_east_asian_fw_table.h"
    if (ucs == 0) return 0;
    if (ucs < 0x20 || (ucs >= 0x7f && ucs < 0xa0) || ucs > 0x0010ffff) return -1;
    if (mbbisearch(ucs, nonspacing, sizeof(nonspacing) / sizeof(mbinterval) - 1)) return 0;
    if (mbbisearch(ucs, east_asian_fw, sizeof(east_asian_fw) / sizeof(mbinterval) - 1)) return 2;
    return 1;
}
}

int pg_utf_dsplen(const unsigned char* s)
{
    pg_wchar c[2] = {0, 0};   // the character and the terminator pg_mb2wchar_with_len writes
    (void) pg_mb2wchar_with_len(reinterpret_cast<const char*>(s), c, pg_utf_mblen(s));
    return ucs_wcwidth(c[0]);
}

// ---- the database's locale


pg_locale_t pg_newlocale_from_collation(Oid collid)
{
    if (collid == C_COLLATION_OID || collid == POSIX_COLLATION_OID) return &c_locale;
    return pg_database_locale();
}

bool lc_ctype_is_c(Oid collation) { return pg_newlocale_from_collation(collation)->ctype_is_c; }
bool database_ctype_is_c(void) { return pg_database_locale()->ctype_is_c; }

namespace {
namespace r = memoria::sql::pgre_raw;
// pg_locale.c's pg_isw*: the C locale's ASCII table, else the kind's.
bool ascii_class(int cls, pg_wchar c)
{
    if (c > 127) return false;
    switch (cls) {
        case r::IsDigit: return std::isdigit(int(c));
        case r::IsAlpha: return std::isalpha(int(c));
        case r::IsAlnum: return std::isalnum(int(c));
        case r::IsUpper: return std::isupper(int(c));
        case r::IsLower: return std::islower(int(c));
        case r::IsGraph: return std::isgraph(int(c));
        case r::IsPrint: return std::isprint(int(c));
        case r::IsPunct: return std::ispunct(int(c));
        case r::IsSpace: return std::isspace(int(c));
        default: return false;
    }
}
bool isw(int cls, pg_wchar c, pg_locale_t l)
{
    return l->ctype_is_c ? ascii_class(cls, c) : r::ctype_is(l->kind, cls, char32_t(c));
}
}

bool pg_iswdigit(pg_wchar wc, pg_locale_t l) { return isw(r::IsDigit, wc, l); }
bool pg_iswalpha(pg_wchar wc, pg_locale_t l) { return isw(r::IsAlpha, wc, l); }
bool pg_iswalnum(pg_wchar wc, pg_locale_t l) { return isw(r::IsAlnum, wc, l); }
bool pg_iswupper(pg_wchar wc, pg_locale_t l) { return isw(r::IsUpper, wc, l); }
bool pg_iswlower(pg_wchar wc, pg_locale_t l) { return isw(r::IsLower, wc, l); }
bool pg_iswgraph(pg_wchar wc, pg_locale_t l) { return isw(r::IsGraph, wc, l); }
bool pg_iswprint(pg_wchar wc, pg_locale_t l) { return isw(r::IsPrint, wc, l); }
bool pg_iswpunct(pg_wchar wc, pg_locale_t l) { return isw(r::IsPunct, wc, l); }
bool pg_iswspace(pg_wchar wc, pg_locale_t l) { return isw(r::IsSpace, wc, l); }
bool pg_iswxdigit(pg_wchar wc, pg_locale_t) { return wc < 128 && std::isxdigit(int(wc)); }
pg_wchar pg_towupper(pg_wchar wc, pg_locale_t l)
{
    if (l->ctype_is_c) return wc < 128 ? pg_wchar(std::toupper(int(wc))) : wc;
    return pg_wchar(r::ctype_case(l->kind, true, char32_t(wc)));
}
pg_wchar pg_towlower(pg_wchar wc, pg_locale_t l)
{
    if (l->ctype_is_c) return wc < 128 ? pg_wchar(std::tolower(int(wc))) : wc;
    return pg_wchar(r::ctype_case(l->kind, false, char32_t(wc)));
}

// ts_locale.c's class tests.
#define PG_PORT_T_ISCLASS(character_class) \
int t_is##character_class##_with_len(const char* ptr, int mblen) \
{ \
    pg_wchar wstr[2]; \
    pg_mb2wchar_with_len(ptr, wstr, mblen); \
    return pg_isw##character_class(wstr[0], pg_database_locale()); \
} \
int t_is##character_class##_cstr(const char* ptr) { return t_is##character_class##_with_len(ptr, pg_mblen_cstr(ptr)); } \
int t_is##character_class##_unbounded(const char* ptr) { return t_is##character_class##_with_len(ptr, pg_mblen_unbounded(ptr)); } \
int t_is##character_class(const char* ptr) { return t_is##character_class##_unbounded(ptr); }
PG_PORT_T_ISCLASS(alnum)
PG_PORT_T_ISCLASS(alpha)
#undef PG_PORT_T_ISCLASS

namespace {
char* case_map(const char* buff, size_t nbytes, Oid collid, char op)
{
    if (!buff) return nullptr;
    const pg_locale_t l = pg_newlocale_from_collation(collid);
    if (l->ctype_is_c) {
        // asc_tolower / asc_toupper.
        auto* r = static_cast<char*>(palloc(nbytes + 1));
        for (size_t i = 0; i < nbytes; i++) {
            const char c = buff[i];
            r[i] = op == 'u' ? char(c >= 'a' && c <= 'z' ? c - 32 : c) : char(c >= 'A' && c <= 'Z' ? c + 32 : c);
        }
        r[nbytes] = '\0';
        return r;
    }
    const std::string s = memoria::sql::collate_case(tl_env->collation, std::string_view(buff, nbytes), op);
    auto* r = static_cast<char*>(palloc(s.size() + 1));
    std::memcpy(r, s.data(), s.size());
    r[s.size()] = '\0';
    return r;
}
}

char* str_tolower(const char* buff, size_t nbytes, Oid collid) { return case_map(buff, nbytes, collid, 'l'); }
char* str_toupper(const char* buff, size_t nbytes, Oid collid) { return case_map(buff, nbytes, collid, 'u'); }
char* str_initcap(const char* buff, size_t nbytes, Oid collid) { return case_map(buff, nbytes, collid, 't'); }
char* str_casefold(const char* buff, size_t nbytes, Oid collid) { return case_map(buff, nbytes, collid, 'f'); }

// ---- settings, output functions

void SetConfigOption(const char* name, const char* value, GucContext, GucSource)
{
    if (tl_env && tl_env->set_setting) tl_env->set_setting(name, value ? value : "");
}

char* GetConfigOptionByName(const char* name, const char** varname, bool missing_ok)
{
    if (varname) *varname = name;
    if (tl_env && tl_env->setting) {
        if (auto v = tl_env->setting(name)) return pstrdup(v->c_str());
    }
    if (missing_ok) return nullptr;
    ereport(ERROR, (errcode(ERRCODE_UNDEFINED_OBJECT), errmsg("unrecognized configuration parameter \"%s\"", name)));
}

void getTypeOutputInfo(Oid type, Oid* typOutput, bool* typIsVarlena)
{
    *typOutput = type;
    *typIsVarlena = false;
}

char* OidOutputFunctionCall(Oid functionId, Datum val)
{
    if (functionId == FLOAT4OID && tl_env && tl_env->float4_out) return pstrdup(tl_env->float4_out(DatumGetFloat4(val)).c_str());
    elog(ERROR, "no output function of type %u in the port", functionId);
}

// ---- text

text* cstring_to_text(const char* s) { return cstring_to_text_with_len(s, int(std::strlen(s))); }

text* cstring_to_text_with_len(const char* s, int len)
{
    auto* t = static_cast<text*>(palloc(size_t(len) + VARHDRSZ));
    SET_VARSIZE(t, len + VARHDRSZ);
    std::memcpy(VARDATA(t), s, size_t(len));
    return t;
}

char* text_to_cstring(const text* t)
{
    const int len = VARSIZE_ANY_EXHDR(t);
    auto* r = static_cast<char*>(palloc(size_t(len) + 1));
    std::memcpy(r, VARDATA_ANY(t), size_t(len));
    r[len] = '\0';
    return r;
}

void text_to_cstring_buffer(const text* src, char* dst, size_t dst_len)
{
    size_t len = size_t(VARSIZE_ANY_EXHDR(src));
    if (dst_len > 0) {
        dst_len--;
        if (dst_len >= len) dst_len = len;
        else dst_len = size_t(pg_mbcliplen(VARDATA_ANY(src), int(len), int(dst_len)));
        std::memcpy(dst, VARDATA_ANY(src), dst_len);
        dst[dst_len] = '\0';
    }
}

// ---- arrays (one dimension, the elements as Datums)

ArrayType* construct_array_builtin(Datum* elems, int nelems, Oid elmtype)
{
    return construct_md_array(elems, nullptr, 1, &nelems, nullptr, elmtype, 0, false, 'i');
}

ArrayType* construct_md_array(Datum* elems, bool* nulls, int ndims, int* dims, int*, Oid elmtype, int, bool, char)
{
    auto* a = static_cast<ArrayType*>(palloc0(sizeof(ArrayType)));
    a->ndim = ndims;
    a->elemtype = elmtype;
    a->nelems = ndims > 0 ? dims[0] : 0;
    a->elems = static_cast<Datum*>(palloc(sizeof(Datum) * size_t(a->nelems > 0 ? a->nelems : 1)));
    std::memcpy(a->elems, elems, sizeof(Datum) * size_t(a->nelems));
    if (nulls) {
        a->nulls = static_cast<bool*>(palloc(sizeof(bool) * size_t(a->nelems > 0 ? a->nelems : 1)));
        std::memcpy(a->nulls, nulls, sizeof(bool) * size_t(a->nelems));
    }
    return a;
}

ArrayType* construct_empty_array(Oid elmtype)
{
    auto* a = static_cast<ArrayType*>(palloc0(sizeof(ArrayType)));
    a->elemtype = elmtype;
    return a;
}

void deconstruct_array_builtin(ArrayType* array, Oid, Datum** elemsp, bool** nullsp, int* nelemsp)
{
    *elemsp = array->elems;
    if (nullsp) {
        if (!array->nulls) {
            array->nulls = static_cast<bool*>(palloc0(sizeof(bool) * size_t(array->nelems > 0 ? array->nelems : 1)));
        }
        *nullsp = array->nulls;
    }
    *nelemsp = array->nelems;
}

int ArrayGetNItems(int ndim, const int* dims) { return ndim > 0 ? dims[0] : 0; }

char* pg_port_array_data(ArrayType* a)
{
    // float4 (tsrank's weights) and int2, int4; a null's slot zero.
    const size_t w = a->elemtype == INT2OID ? 2 : 4;
    auto* d = static_cast<char*>(palloc0(w * size_t(a->nelems > 0 ? a->nelems : 1)));
    for (int i = 0; i < a->nelems; i++) {
        if (a->nulls && a->nulls[i]) continue;
        if (a->elemtype == FLOAT4OID) {
            const float4 f = DatumGetFloat4(a->elems[i]);
            std::memcpy(d + 4 * size_t(i), &f, 4);
        }
        else if (a->elemtype == INT2OID) {
            const int16 x = DatumGetInt16(a->elems[i]);
            std::memcpy(d + 2 * size_t(i), &x, 2);
        }
        else {
            const int32 x = DatumGetInt32(a->elems[i]);
            std::memcpy(d + 4 * size_t(i), &x, 4);
        }
    }
    return d;
}

bool array_contains_nulls(const ArrayType* array)
{
    if (!array->nulls) return false;
    for (int i = 0; i < array->nelems; i++) {
        if (array->nulls[i]) return true;
    }
    return false;
}

// ---- port.h's

#define ST_SORT qsort_arg
#define ST_ELEMENT_TYPE_VOID
#define ST_COMPARATOR_TYPE_NAME qsort_arg_comparator
#define ST_COMPARE_RUNTIME_POINTER
#define ST_COMPARE_ARG_TYPE void
#define ST_SCOPE
#define ST_DEFINE
#include "lib/sort_template.h"

unsigned char pg_tolower(unsigned char ch)
{
    return ch >= 'A' && ch <= 'Z' ? ch + ('a' - 'A') : ch;   // ASCII's (PostgreSQL's in UTF8)
}

unsigned char pg_toupper(unsigned char ch)
{
    return ch >= 'a' && ch <= 'z' ? ch - ('a' - 'A') : ch;
}

int pg_strncasecmp(const char* s1, const char* s2, size_t n)
{
    for (; n; n--, s1++, s2++) {
        const unsigned char a = pg_tolower((unsigned char) *s1), b = pg_tolower((unsigned char) *s2);
        if (a != b) return int(a) - int(b);
        if (a == 0) break;
    }
    return 0;
}

int pg_strcasecmp(const char* s1, const char* s2) { return pg_strncasecmp(s1, s2, SIZE_MAX); }

size_t strlcpy(char* dst, const char* src, size_t siz)
{
    const size_t n = std::strlen(src);
    if (siz) {
        const size_t m = n < siz - 1 ? n : siz - 1;
        std::memcpy(dst, src, m);
        dst[m] = 0;
    }
    return n;
}

// ---- lib/stringinfo.h's

StringInfo makeStringInfo(void)
{
    auto* r = static_cast<StringInfo>(palloc(sizeof(StringInfoData)));
    initStringInfo(r);
    return r;
}

void initStringInfo(StringInfo str)
{
    str->maxlen = 1024;
    str->data = static_cast<char*>(palloc(size_t(str->maxlen)));
    resetStringInfo(str);
}

void resetStringInfo(StringInfo str)
{
    str->data[0] = 0;
    str->len = 0;
    str->cursor = 0;
}

void enlargeStringInfo(StringInfo str, int needed)
{
    if (needed < 0 || size_t(needed) >= MaxAllocSize - size_t(str->len)) {
        ereport(ERROR, (errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED), errmsg("string buffer exceeds maximum allowed length (%zu bytes)", MaxAllocSize),
                        errdetail("Cannot enlarge string buffer containing %d bytes by %d more bytes.", str->len, needed)));
    }
    needed += str->len + 1;
    if (needed <= str->maxlen) return;
    int m = 2 * str->maxlen;
    while (needed > m) m = 2 * m;
    if (size_t(m) > MaxAllocSize) m = int(MaxAllocSize);
    str->data = static_cast<char*>(repalloc(str->data, size_t(m)));
    str->maxlen = m;
}

void appendBinaryStringInfo(StringInfo str, const void* data, int datalen)
{
    enlargeStringInfo(str, datalen);
    std::memcpy(str->data + str->len, data, size_t(datalen));
    str->len += datalen;
    str->data[str->len] = 0;
}

void appendBinaryStringInfoNT(StringInfo str, const void* data, int datalen)
{
    enlargeStringInfo(str, datalen);
    std::memcpy(str->data + str->len, data, size_t(datalen));
    str->len += datalen;
}

void appendStringInfoString(StringInfo str, const char* s) { appendBinaryStringInfo(str, s, int(std::strlen(s))); }

void appendStringInfoChar(StringInfo str, char ch)
{
    enlargeStringInfo(str, 1);
    str->data[str->len++] = ch;
    str->data[str->len] = 0;
}

void appendStringInfoSpaces(StringInfo str, int count)
{
    for (int i = 0; i < count; i++) appendStringInfoChar(str, ' ');
}

void appendStringInfo(StringInfo str, const char* fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    const std::string t = vformat(fmt, ap);
    va_end(ap);
    appendBinaryStringInfo(str, t.data(), int(t.size()));
}

void destroyStringInfo(StringInfo str)
{
    pfree(str->data);
    pfree(str);
}

// ---- libpq/pqformat.h's: network order

void pq_begintypsend(StringInfo buf)
{
    initStringInfo(buf);
    appendStringInfoSpaces(buf, 4);   // the varlena's length
}

bytea* pq_endtypsend(StringInfo buf)
{
    auto* r = reinterpret_cast<bytea*>(buf->data);
    SET_VARSIZE(r, buf->len);
    return r;
}

void pq_sendbytes(StringInfo buf, const void* data, int datalen) { appendBinaryStringInfoNT(buf, data, datalen); }
void pq_sendbyte(StringInfo buf, uint8 byt) { pq_sendbytes(buf, &byt, 1); }
void pq_sendint8(StringInfo buf, uint8 i) { pq_sendbytes(buf, &i, 1); }
void pq_sendint16(StringInfo buf, uint16 i)
{
    const uint16 n = __builtin_bswap16(i);
    pq_sendbytes(buf, &n, 2);
}
void pq_sendint32(StringInfo buf, uint32 i)
{
    const uint32 n = __builtin_bswap32(i);
    pq_sendbytes(buf, &n, 4);
}
void pq_sendint64(StringInfo buf, uint64 i)
{
    const uint64 n = __builtin_bswap64(i);
    pq_sendbytes(buf, &n, 8);
}
void pq_sendfloat4(StringInfo buf, float4 f)
{
    uint32 u;
    std::memcpy(&u, &f, 4);
    pq_sendint32(buf, u);
}
void pq_sendfloat8(StringInfo buf, float8 f)
{
    uint64 u;
    std::memcpy(&u, &f, 8);
    pq_sendint64(buf, u);
}
// The database's encoding is the client's (UTF8): no conversion.
void pq_sendtext(StringInfo buf, const char* str, int slen) { pq_sendbytes(buf, str, slen); }
void pq_sendstring(StringInfo buf, const char* str) { pq_sendbytes(buf, str, int(std::strlen(str)) + 1); }

namespace {
[[noreturn]] void no_data()
{
    ereport(ERROR, (errcode(ERRCODE_PROTOCOL_VIOLATION), errmsg("insufficient data left in message")));
}
}

int pq_getmsgbyte(StringInfo msg)
{
    if (msg->cursor >= msg->len) no_data();
    return (unsigned char) msg->data[msg->cursor++];
}

const char* pq_getmsgbytes(StringInfo msg, int datalen)
{
    if (datalen < 0 || datalen > msg->len - msg->cursor) no_data();
    const char* r = msg->data + msg->cursor;
    msg->cursor += datalen;
    return r;
}

void pq_copymsgbytes(StringInfo msg, void* buf, int datalen) { std::memcpy(buf, pq_getmsgbytes(msg, datalen), size_t(datalen)); }

unsigned int pq_getmsgint(StringInfo msg, int b)
{
    unsigned char c[4];
    if (b != 1 && b != 2 && b != 4) elog(ERROR, "unsupported integer size %d", b);
    pq_copymsgbytes(msg, c, b);
    unsigned int r = 0;
    for (int i = 0; i < b; i++) r = (r << 8) | c[i];
    return r;
}

int64 pq_getmsgint64(StringInfo msg)
{
    const uint64 hi = pq_getmsgint(msg, 4), lo = pq_getmsgint(msg, 4);
    return int64((hi << 32) | lo);
}

float4 pq_getmsgfloat4(StringInfo msg)
{
    const uint32 u = pq_getmsgint(msg, 4);
    float4 f;
    std::memcpy(&f, &u, 4);
    return f;
}

float8 pq_getmsgfloat8(StringInfo msg)
{
    const uint64 u = uint64(pq_getmsgint64(msg));
    float8 f;
    std::memcpy(&f, &u, 8);
    return f;
}

char* pq_getmsgtext(StringInfo msg, int rawbytes, int* nbytes)
{
    const char* s = pq_getmsgbytes(msg, rawbytes);
    *nbytes = rawbytes;
    return pnstrdup(s, size_t(rawbytes));
}

const char* pq_getmsgstring(StringInfo msg)
{
    const char* s = msg->data + msg->cursor;
    const size_t n = strnlen(s, size_t(msg->len - msg->cursor));
    if (msg->cursor + int(n) >= msg->len) {
        ereport(ERROR, (errcode(ERRCODE_PROTOCOL_VIOLATION), errmsg("invalid string in message")));
    }
    msg->cursor += int(n) + 1;
    return s;
}

void pq_getmsgend(StringInfo msg)
{
    if (msg->cursor != msg->len) {
        ereport(ERROR, (errcode(ERRCODE_PROTOCOL_VIOLATION), errmsg("invalid message format")));
    }
}

// ---- FTS2: options, files, text

String* makeString(char* str)
{
    String* v = makeNode(String);
    v->sval = str;
    return v;
}

DefElem* makeDefElem(char* name, Node* arg, int location)
{
    DefElem* d = makeNode(DefElem);
    d->defname = name;
    d->arg = arg;
    d->defaction = DEFELEM_UNSPEC;
    d->location = location;
    return d;
}

Integer* makeInteger(int i)
{
    Integer* v = makeNode(Integer);
    v->ival = i;
    return v;
}

Float* makeFloat(char* numericStr)
{
    Float* v = makeNode(Float);
    v->fval = numericStr;
    return v;
}

Boolean* makeBoolean(bool val)
{
    Boolean* v = makeNode(Boolean);
    v->boolval = val;
    return v;
}

// define.c's, for the nodes the port makes (Integer, Float, Boolean, String).
char* defGetString(DefElem* def)
{
    if (def->arg == NULL) {
        ereport(ERROR, (errcode(ERRCODE_SYNTAX_ERROR), errmsg("%s requires a parameter", def->defname)));
    }
    switch (nodeTag(def->arg)) {
        case T_Integer: return psprintf("%d", intVal(def->arg));
        case T_Float: return ((Float*) def->arg)->fval;
        case T_Boolean: return const_cast<char*>(boolVal(def->arg) ? "true" : "false");
        case T_String: return strVal(def->arg);
        default: elog(ERROR, "unrecognized node type: %d", (int) nodeTag(def->arg));
    }
    return nullptr;
}

bool defGetBoolean(DefElem* def)
{
    if (def->arg == NULL) return true;
    if (nodeTag(def->arg) == T_Integer) {
        if (intVal(def->arg) == 0) return false;
        if (intVal(def->arg) == 1) return true;
    }
    else {
        const char* sval = defGetString(def);
        if (pg_strcasecmp(sval, "true") == 0) return true;
        if (pg_strcasecmp(sval, "false") == 0) return false;
        if (pg_strcasecmp(sval, "on") == 0) return true;
        if (pg_strcasecmp(sval, "off") == 0) return false;
    }
    ereport(ERROR, (errcode(ERRCODE_SYNTAX_ERROR), errmsg("%s requires a Boolean value", def->defname)));
}

int32 defGetInt32(DefElem* def)
{
    if (def->arg == NULL) {
        ereport(ERROR, (errcode(ERRCODE_SYNTAX_ERROR), errmsg("%s requires an integer value", def->defname)));
    }
    if (nodeTag(def->arg) == T_Integer) return int32(intVal(def->arg));
    ereport(ERROR, (errcode(ERRCODE_SYNTAX_ERROR), errmsg("%s requires an integer value", def->defname)));
}

double defGetNumeric(DefElem* def)
{
    if (def->arg == NULL) {
        ereport(ERROR, (errcode(ERRCODE_SYNTAX_ERROR), errmsg("%s requires a numeric value", def->defname)));
    }
    if (nodeTag(def->arg) == T_Integer) return double(intVal(def->arg));
    if (nodeTag(def->arg) == T_Float) return floatVal(def->arg);
    ereport(ERROR, (errcode(ERRCODE_SYNTAX_ERROR), errmsg("%s requires a numeric value", def->defname)));
}

// common/string.c's strtoint: strtol in an int's range (ERANGE outside).
int strtoint(const char* str, char** endptr, int base)
{
    const long val = std::strtol(str, endptr, base);
    if (val != (int) val) errno = ERANGE;
    return int(val);
}

char my_exec_path[MAXPGPATH] = "";

// The share directory's name in messages: the files of tsearch_data the
// engine has are built in (pg_tsearch_data.cpp).
void get_share_path(const char*, char* ret_path)
{
    strlcpy(ret_path, "share", MAXPGPATH);
}

int pg_qsort_strcmp(const void* a, const void* b)
{
    return std::strcmp(*static_cast<char* const*>(a), *static_cast<char* const*>(b));
}

int pg_dsplen(const char* mbstr)
{
    return pg_utf_dsplen(reinterpret_cast<const unsigned char*>(mbstr));
}

char* pg_any_to_server(const char* s, int len, int)
{
    (void) pg_verifymbstr(s, len, false);
    return const_cast<char*>(s);
}

char* pg_server_to_any(const char* s, int, int)
{
    return const_cast<char*>(s);
}

namespace {

void tsearch_readline_callback(void* arg)
{
    auto* stp = static_cast<tsearch_readline_state*>(arg);
    if (stp->curline) errcontext("line %d of configuration file \"%s\": \"%s\"", stp->lineno, stp->filename, stp->curline);
    else errcontext("line %d of configuration file \"%s\"", stp->lineno, stp->filename);
}

}

bool tsearch_readline_begin(tsearch_readline_state* stp, const char* filename)
{
    std::string_view path(filename);
    const std::string_view prefix = "share/tsearch_data/";
    stp->owned = nullptr;
    std::string file;
    if (path.starts_with(prefix)) {
        // FTS3b: --tsearch-data's directory first (the name is a-z, 0-9, _
        // and its extension: get_tsearch_config_filename's check), then the
        // built-in files.
        const std::string_view name = path.substr(prefix.size());
        if (const auto& dir = pp::tsearch_data_dir(); !dir.empty()) {
            file = dir + "/" + std::string(name);
            if (::access(file.c_str(), F_OK) != 0) file.clear();
        }
        if (file.empty()) {
            auto data = pp::builtin_tsearch_file(name);
            if (!data) {
                errno = ENOENT;
                return false;
            }
            stp->data = data->data();
            stp->len = data->size();
        }
    }
    else {
        file = filename;
    }
    if (!file.empty()) {
        FILE* f = std::fopen(file.c_str(), "rb");
        if (!f) return false;
        std::string bytes;
        char buf[65536];
        size_t n;
        while ((n = std::fread(buf, 1, sizeof buf, f)) > 0) bytes.append(buf, n);
        std::fclose(f);
        stp->owned = static_cast<char*>(palloc(bytes.size() + 1));
        std::memcpy(stp->owned, bytes.data(), bytes.size());
        stp->owned[bytes.size()] = '\0';
        stp->data = stp->owned;
        stp->len = bytes.size();
    }
    stp->pos = 0;
    stp->filename = filename;
    stp->lineno = 0;
    stp->curline = nullptr;
    stp->cb.callback = tsearch_readline_callback;
    stp->cb.arg = stp;
    stp->cb.previous = error_context_stack;
    error_context_stack = &stp->cb;
    return true;
}

char* tsearch_readline(tsearch_readline_state* stp)
{
    stp->lineno++;
    if (stp->curline) {
        pfree(stp->curline);
        stp->curline = nullptr;
    }
    if (stp->pos >= stp->len) return nullptr;
    size_t end = stp->pos;
    while (end < stp->len && stp->data[end] != '\n') end++;
    if (end < stp->len) end++;   // the newline kept (pg_get_line_buf's)
    const int n = int(end - stp->pos);
    char* line = pnstrdup(stp->data + stp->pos, size_t(n));
    stp->pos = end;
    stp->curline = line;
    (void) pg_any_to_server(line, n, PG_UTF8);
    return pstrdup(line);
}

void tsearch_readline_end(tsearch_readline_state* stp)
{
    if (stp->curline) {
        pfree(stp->curline);
        stp->curline = nullptr;
    }
    if (stp->owned) pfree(stp->owned);
    error_context_stack = stp->cb.previous;
}

char* psprintf(const char* fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    const std::string s = vformat(fmt, ap);
    va_end(ap);
    return pnstrdup(s.data(), s.size());
}

// numutils.c's pg_strtoint32: blanks around, a sign, decimal digits.
int32 pg_strtoint32(const char* s)
{
    const char* p = s;
    while (*p && std::isspace(static_cast<unsigned char>(*p))) p++;
    bool neg = false;
    if (*p == '-' || *p == '+') neg = *p++ == '-';
    int64_t v = 0;
    const char* digits = p;
    while (*p >= '0' && *p <= '9') {
        v = v * 10 + (*p++ - '0');
        if (v > int64_t(INT32_MAX) + 1) {
            ereport(ERROR, (errcode(ERRCODE_NUMERIC_VALUE_OUT_OF_RANGE), errmsg("value \"%s\" is out of range for type %s", s, "integer")));
        }
    }
    const bool none = p == digits;
    while (*p && std::isspace(static_cast<unsigned char>(*p))) p++;
    if (none || *p) {
        ereport(ERROR, (errcode(ERRCODE_INVALID_TEXT_REPRESENTATION), errmsg("invalid input syntax for type %s: \"%s\"", "integer", s)));
    }
    if (neg) v = -v;
    if (v > INT32_MAX || v < INT32_MIN) {
        ereport(ERROR, (errcode(ERRCODE_NUMERIC_VALUE_OUT_OF_RANGE), errmsg("value \"%s\" is out of range for type %s", s, "integer")));
    }
    return int32(v);
}

// FTS2: the json forms of to_tsvector and ts_headline walk the engine's json
// (the Env's hooks): its values gathered first, the sources' actions called
// on them after (no jump crosses the engine's frames).
namespace {
std::string_view varlena_image(const void* v)
{
    const auto* p = static_cast<const varlena*>(v);
    return std::string_view(VARDATA_ANY(p), size_t(VARSIZE_ANY_EXHDR(p)));
}

std::vector<std::string> json_values_of(const void* v, bool jsonb, uint32 flags)
{
    std::optional<std::vector<std::string>> r;
    if (tl_env && tl_env->json_values) r = tl_env->json_values(varlena_image(v), jsonb, flags);
    if (!r) ereport(ERROR, (errcode(ERRCODE_INVALID_TEXT_REPRESENTATION), errmsg("invalid input syntax for type %s", jsonb ? "jsonb" : "json")));
    return std::move(*r);
}

varlena* image_varlena(std::string_view s)
{
    auto* p = static_cast<varlena*>(palloc(s.size() + VARHDRSZ));
    SET_VARSIZE(p, s.size() + VARHDRSZ);
    std::memcpy(VARDATA(p), s.data(), s.size());
    return p;
}

void* transform_values(const void* v, bool jsonb, void* state, JsonTransformStringValuesAction action)
{
    const auto strings = json_values_of(v, jsonb, jtiString);
    std::vector<std::string> out;
    out.reserve(strings.size());
    for (const auto& s: strings) {
        char* copy = pnstrdup(s.data(), s.size());
        text* t = action(state, copy, int(s.size()));
        out.emplace_back(VARDATA_ANY(t), size_t(VARSIZE_ANY_EXHDR(t)));
    }
    std::optional<std::string> r;
    if (tl_env && tl_env->json_replace) r = tl_env->json_replace(varlena_image(v), jsonb, out);
    if (!r) ereport(ERROR, (errcode(ERRCODE_INVALID_TEXT_REPRESENTATION), errmsg("invalid input syntax for type %s", jsonb ? "jsonb" : "json")));
    return image_varlena(*r);
}
}

uint32 parse_jsonb_index_flags(Jsonb* jb)
{
    // jsonfuncs.c's: an array of names (a scalar as an array of one).
    std::optional<std::vector<std::optional<std::string>>> items;
    if (tl_env && tl_env->jsonb_flag_items) items = tl_env->jsonb_flag_items(varlena_image(jb));
    if (!items) ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE), errmsg("wrong flag type, only arrays and scalars are allowed")));
    uint32 flags = 0;
    for (const auto& v: *items) {
        if (!v) {
            ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE), errmsg("flag array element is not a string"),
                            errhint("Possible values are: \"string\", \"numeric\", \"boolean\", \"key\", and \"all\".")));
        }
        const std::string& s = *v;
        if (s.size() == 3 && pg_strncasecmp(s.c_str(), "all", 3) == 0) flags |= jtiAll;
        else if (s.size() == 3 && pg_strncasecmp(s.c_str(), "key", 3) == 0) flags |= jtiKey;
        else if (s.size() == 6 && pg_strncasecmp(s.c_str(), "string", 6) == 0) flags |= jtiString;
        else if (s.size() == 7 && pg_strncasecmp(s.c_str(), "numeric", 7) == 0) flags |= jtiNumeric;
        else if (s.size() == 7 && pg_strncasecmp(s.c_str(), "boolean", 7) == 0) flags |= jtiBool;
        else {
            ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE), errmsg("wrong flag in flag array: \"%s\"", s.c_str()),
                            errhint("Possible values are: \"string\", \"numeric\", \"boolean\", \"key\", and \"all\".")));
        }
    }
    return flags;
}

void iterate_jsonb_values(Jsonb* jb, uint32 flags, void* state, JsonIterateStringValuesAction action)
{
    for (const auto& s: json_values_of(jb, true, flags)) action(state, pnstrdup(s.data(), s.size()), int(s.size()));
}

void iterate_json_values(text* json, uint32 flags, void* state, JsonIterateStringValuesAction action)
{
    for (const auto& s: json_values_of(json, false, flags)) action(state, pnstrdup(s.data(), s.size()), int(s.size()));
}

Jsonb* transform_jsonb_string_values(Jsonb* jsonb, void* state, JsonTransformStringValuesAction action)
{
    return static_cast<Jsonb*>(transform_values(jsonb, true, state, action));
}

text* transform_json_string_values(text* json, void* state, JsonTransformStringValuesAction action)
{
    return static_cast<text*>(transform_values(json, false, state, action));
}

// R2b: dynahash's calls (utils/hsearch.h). The table's entries are its
// context's chunks (stable, as dynahash's); the map and the order of entries
// for the sequential scans are the table's, freed by the context's reset.
struct HTAB {
    Size keysize{};
    Size entrysize{};
    MemoryContext cxt{};
    std::unordered_map<std::string_view, void*> map;   // keys: the entries' own bytes
    std::vector<void*> order;                           // insertion order; null: removed
    long live{};
    MemoryContextCallback cb{};
};

HTAB* hash_create(const char*, long, const HASHCTL* info, int flags)
{
    auto* t = new HTAB();
    t->keysize = info->keysize;
    t->entrysize = info->entrysize;
    t->cxt = (flags & HASH_CONTEXT) && info->hcxt ? info->hcxt : CurrentMemoryContext;
    t->cb.func = [](void* arg) { delete static_cast<HTAB*>(arg); };
    t->cb.arg = t;
    MemoryContextRegisterResetCallback(t->cxt, &t->cb);
    return t;
}

void* hash_search(HTAB* t, const void* key, HASHACTION action, bool* found)
{
    const std::string_view k(static_cast<const char*>(key), t->keysize);
    auto it = t->map.find(k);
    if (found) *found = it != t->map.end();
    if (it != t->map.end()) {
        if (action == HASH_REMOVE) {
            void* e = it->second;
            t->map.erase(it);
            for (auto& o: t->order) {
                if (o == e) o = nullptr;
            }
            t->live--;
            return e;
        }
        return it->second;
    }
    if (action == HASH_FIND || action == HASH_REMOVE) return nullptr;
    void* e = MemoryContextAlloc(t->cxt, t->entrysize);
    std::memcpy(e, key, t->keysize);
    t->map.emplace(std::string_view(static_cast<const char*>(e), t->keysize), e);
    t->order.push_back(e);
    t->live++;
    return e;
}

void hash_seq_init(HASH_SEQ_STATUS* status, HTAB* t)
{
    status->hashp = t;
    status->pos = 0;
}

void* hash_seq_search(HASH_SEQ_STATUS* status)
{
    auto& order = status->hashp->order;
    while (status->pos < order.size()) {
        if (void* e = order[status->pos++]) return e;
    }
    return nullptr;
}

void hash_seq_term(HASH_SEQ_STATUS*) {}
long hash_get_num_entries(HTAB* t) { return t->live; }
void hash_destroy(HTAB*) {}   // with its context
