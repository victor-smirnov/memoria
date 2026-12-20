// Copyright 2026 Ralph Montague
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

// The default table model over a Memoria store (docs/sql-engine-design.md, 6.1):
// a table is a heap, Map<BigInt, WritDoc>, a row id to a Row document of Q1's
// TableHeader; the catalog is three containers (docs/sql-tables-design.md, T7,
// T-c1): the objects, a Multimap<RowId, UTinyInt> of Writ documents whose RIDs
// are the objects' OIDs; the names, a Map<WritKey, WritDoc>; the reverse
// references, a Set<Varchar> of [referenced, referencing] as ordered bytes. A statement outside a
// transaction is a branch committed at its end; a rollback drops the branch and
// reloads the catalog from the master.

#include "engine.hpp"
#include <memoria/sql/collation.hpp>
#include "gin.hpp"
#include <sys/stat.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/file.h>
#include <memoria/sql/dense_key.hpp>
#include <memoria/sql/enum.hpp>
#include <memoria/sql/range.hpp>
#include <memoria/sql/inspect.hpp>
#include <memoria/sql/dense_row.hpp>
#include <memoria/store/internal/writer.hpp>
#include "temporal_cells.hpp"
#include "settings.hpp"

#include <memoria/sql/parser.hpp>

#include <array>
#include <charconv>
#include <cstring>
#include <functional>
#include <mutex>
#include <condition_variable>
#include <thread>
#include <tuple>

#include <memoria/tables/row.hpp>

#include <memoria/api/map/map_api.hpp>
#include <memoria/api/common/ctr_sources.hpp>
#include <memoria/api/map/map_writ.hpp>
#include <memoria/api/multimap/multimap_api.hpp>
#include <memoria/api/set/set_api.hpp>
#include <memoria/api/vector/vector_api.hpp>
#include <memoria/api/common/frame.hpp>
#include "spill.hpp"
#include <memoria/api/store/memory_store_api.hpp>
#include <memoria/api/store/swmr_store_api.hpp>
#include <memoria/fibers/condition_variable.hpp>
#include <memoria/fibers/fiber.hpp>
#include <memoria/fibers/mutex.hpp>
#include <memoria/store/swmr/common/oltp_reader_hub.hpp>
#include <memoria/core/error_adapters.hpp>
#include <memoria/core/tools/writ_documents.hpp>
#include <memoria/core/tools/writ_keys.hpp>
#include <memoria/memoria.hpp>
#include <memoria/profiles/impl/cow_profile.hpp>

#include <logos/writ/arena_string.hpp>
#include <logos/writ/compound_types.hpp>
#include <logos/writ/semantics.hpp>
#include <logos/writ/object_array.hpp>
#include <logos/writ/object_map.hpp>
#include <logos/writ/view.hpp>

#include <cstdio>
#include <cmath>
#include <filesystem>
#include <signal.h>
#include <cctype>
#include <cstring>
#include <format>
#include <generator>
#include <numeric>
#include <mutex>
#include <tuple>

namespace memoria::sql {

namespace lw = logos::writ;
using P = CoreApiProfile;
using CtrID = ApiProfileCtrID<P>;
using Heap = Multimap<RowId, UTinyInt>;   // DenseSQLRows by RID (T1, T2, T5)
using Clustered = Multimap<BigInt, UTinyInt>;   // DenseSQLRows by their integer key (T1, T-f)
using IndexCtr = Set<Varchar>;   // keys: the columns' values and the RID as ordered bytes (T3, T-e)
using Objects = Multimap<RowId, UTinyInt>;
using Names = Map<WritKey, WritDoc>;
using Depends = Set<Varchar>;   // [referenced, referencing] as ordered bytes (T3)

namespace {

CtrID ctr_id(uint64_t n)
{
    UID256 id(n, 0x5157, 0x5157, n);
    id.set_type(UID256::Type::TYPE1);
    return id;
}

// The catalog's containers (T7, T-c1), and the first of the objects'.
constexpr uint64_t ObjectsCtr = 1;
constexpr uint64_t NamesCtr = 2;
constexpr uint64_t DependsCtr = 3;
constexpr uint64_t FirstCtr = 4;

// The system objects, made with the store (the bootstrap).
constexpr uint64_t DatabaseOid = 1;
constexpr uint64_t DefaultTablespaceOid = 2;

// An object of the catalog as its document says (T-c1).
struct ObjDoc {
    std::string kind;
    std::string name;
    uint64_t schema{};
    uint64_t tablespace{};
    std::vector<uint64_t> refs;
    std::vector<uint64_t> containers;
    std::string sql;
    uint32_t pg_oid{};   // PostgreSQL's OID (docs/sql-pg-compat-design.md, P4); 0: given when made
    // A sequence's OWNED BY (table RID, attnum) and its defaults' columns
    // (pairs, flat): Sequence::owner, defaults (SQ2).
    std::vector<uint64_t> owner;
    std::vector<uint64_t> defaults;
    // FK1: a foreign key's definition (fk_ints()): its options, then the
    // child's and the parent's attnums, then ON DELETE SET's.
    std::vector<uint64_t> fk;
    // F5: a trigger's (trigger_ints()): timing, events, row, enabled, n, n attnums
    // (UPDATE OF); its WHEN and arguments are its SQL's (read at the load).
    std::vector<uint64_t> trig;
    // A relation's keys' PostgreSQL OIDs (its row type, constraints,
    // defaults: Catalog::key_oids): (kind, OID) pairs, flat, and their names,
    // each "<length>:<name>".
    std::vector<uint64_t> keys;
    std::string key_names;
    // The database object's: the next PostgreSQL OID (Catalog::next_pg; S-R9).
    uint64_t next_oid{};
    // The database object's: its OID among a server's databases
    // (docs/msqld-databases-design.md, D2); 0: PostgreSQL's postgres's, 5.
    uint32_t datoid{};
    // CL3: the database object's last two-phase decision (a cluster's mark: hi, lo).
    std::vector<uint64_t> twophase;
    std::string superuser;   // CL4: a cluster's database object: its bootstrap superuser's name
    std::string locale;      // L1: the database object's locale ("C.UTF-8"; empty: C)
    // G7: the object's owner (a role's RID; 0 the bootstrap superuser); a
    // role's attributes (role_ints), password, settings ('\n' between), members
    // (member, grantor, options, OID; flat).
    uint64_t rolowner{};
    std::vector<uint64_t> role;
    std::string password;
    std::string config;
    std::vector<uint64_t> members;
    // G7b: the object's ACL (aclset: it has one; none: its defaults), flat
    // (grantee, grantor, privileges | grant options << 32); its columns'
    // (attnum, then as acl's); the database object's default privileges
    // (role, schema, kind, OID, grantee, grantor, bits; flat).
    bool aclset{};
    std::vector<uint64_t> acl;
    std::vector<uint64_t> colacl;
    std::vector<uint64_t> defacl;
    // G10: COMMENT ON's (ObjectComments: kind, key, text; "\x1f" between, "\x1e" after each).
    std::string comments;
    // G11: a materialized view's query (Table::mv_sql), not populated.
    std::string mvquery;
    bool mvnodata{};
    // E4: a partition of its own column order: Table::col_order (attnums).
    std::vector<uint64_t> colorder;
    // P1c2a: an index's parent index (Index::parent) and !Index::valid.
    uint64_t ixparent{};
    bool ixinvalid{};
    // P1c2b: a table's keys' links (UniqueKey::parent, made_inh, invalid):
    // name, parent, flags ("\x1f" between, "\x1e" after each) of each key
    // that has any; a partition whose keys are its SQL's (P1c2b's; before:
    // its parent's copied at the load).
    std::string keytree;
    bool pkeys{};
    std::string tgparent;   // P1c3: a trigger's parent's name (a partition's clone)
    // P1c4: a foreign key's parent's name (ForeignKey::parent_fk) and its
    // referenced partitions' constraints (ref_parts: RID "\x1f" name "\x1e" each).
    std::string fkparent;
    std::string fkparts;
};

std::string fkparts_text(const ForeignKey& fk)
{
    std::string r;
    for (const auto& [rid, n]: fk.ref_parts) r += std::format("{}\x1f{}\x1e", rid, n);
    return r;
}

void apply_fkparts(ForeignKey& fk, std::string_view s)
{
    fk.ref_parts.clear();
    while (!s.empty()) {
        const size_t e = s.find('\x1e');
        const std::string_view item = s.substr(0, e);
        const size_t u = item.find('\x1f');
        if (u != std::string_view::npos) {
            uint64_t rid = 0;
            std::from_chars(item.data(), item.data() + u, rid);
            fk.ref_parts.emplace_back(rid, std::string(item.substr(u + 1)));
        }
        if (e == std::string_view::npos) break;
        s.remove_prefix(e + 1);
    }
}

ObjectComments comments_of_text(std::string_view s)
{
    ObjectComments r;
    while (!s.empty()) {
        const auto end = s.find('\x1e');
        std::string_view rec = s.substr(0, end);
        s.remove_prefix(end == std::string_view::npos ? s.size() : end + 1);
        const auto a = rec.find('\x1f');
        const auto b = a == std::string_view::npos ? a : rec.find('\x1f', a + 1);
        if (a != 1 || b == std::string_view::npos) continue;
        r[{rec[0], std::string(rec.substr(a + 1, b - a - 1))}] = std::string(rec.substr(b + 1));
    }
    return r;
}

// P1c2b: a table's keys' links as its catalog object keeps them (ObjDoc::keytree).
std::string keytree_text(const Table& t)
{
    std::string r;
    for (const auto& u: t.uniques) {
        if (u.index || (u.parent.empty() && !u.made_inh && !u.invalid)) continue;
        r += std::format("{}\x1f{}\x1f{}\x1e", u.name, u.parent, (u.made_inh ? 1 : 0) | (u.invalid ? 2 : 0));
    }
    for (const auto& c: t.cols) {
        if (c.nn_merged && c.not_null) r += std::format("{}\x1f\x1f4\x1e", c.nn_name);
    }
    return r;
}

void apply_keytree(Table& t, std::string_view s)
{
    while (!s.empty()) {
        const auto end = s.find('\x1e');
        std::string_view rec = s.substr(0, end);
        s.remove_prefix(end == std::string_view::npos ? s.size() : end + 1);
        const auto a = rec.find('\x1f');
        const auto b = a == std::string_view::npos ? a : rec.find('\x1f', a + 1);
        if (b == std::string_view::npos) continue;
        const std::string_view name = rec.substr(0, a);
        const int flags = b + 1 < rec.size() ? rec[b + 1] - '0' : 0;
        if (flags & 4) {   // a merged NOT NULL
            for (auto& c: t.cols) {
                if (c.not_null && c.nn_name == name) c.nn_merged = true;
            }
            continue;
        }
        for (auto& u: t.uniques) {
            if (u.index || u.name != name) continue;
            u.parent = std::string(rec.substr(a + 1, b - a - 1));
            u.made_inh = flags & 1;
            u.invalid = flags & 2;
        }
    }
}

// P1c2b: a table made again from its SQL keeps its keys' links (by name):
// those a caller set on `nt` stay.
void keep_keytree(Table& nt, const Table& old)
{
    if (nt.partition()) {
        for (auto& c: nt.cols) {
            if (c.nn_merged || !c.not_null) continue;
            const int o = old.find(c.name);
            if (o >= 0 && old.cols[size_t(o)].nn_merged && old.cols[size_t(o)].nn_name == c.nn_name) c.nn_merged = true;
        }
    }
    for (auto& u: nt.uniques) {
        if (u.index || !u.parent.empty() || u.made_inh || u.invalid) continue;
        for (const auto& x: old.uniques) {
            if (x.index || x.name != u.name) continue;
            if (nt.partition()) u.parent = x.parent;   // (DETACH: none)
            u.made_inh = x.made_inh;
            if (nt.part_spec) u.invalid = x.invalid;
        }
    }
}

std::string text_of_comments(const ObjectComments& c)
{
    std::string r;
    for (const auto& [k, v]: c) r += std::format("{}\x1f{}\x1f{}\x1e", k.first, k.second, v);
    return r;
}

// PostgreSQL's FirstNormalObjectId: the OIDs below are the system's.
constexpr uint32_t FirstNormalOid = 16384;

// The system objects' OIDs: PostgreSQL's (its postgres database, pg_default,
// pg_catalog, public, information_schema).
uint32_t system_pg_oid(uint64_t rid)
{
    switch (rid) {
        case 1: return 5;
        case 2: return 1663;
        case 3: return 11;
        case 4: return 2200;
        case 5: return 13354;
        default: return 0;
    }
}

std::string name_key(uint64_t schema, char cls, std::string_view name) {
    return std::format("{}/{}/{}", schema, cls, name);
}

// The unique keys a table may have.
constexpr uint64_t MaxUniqueKeys = 63;

}

bool indexable(const Table& t, const std::vector<int>& cols)
{
    (void)t;
    return !cols.empty();
}

namespace {

// The column a table is clustered by (T1, T-f): its primary key's when that
// is one column of an integer type; else -1 (a heap table). Keys of other
// types and of several columns keep a heap and an index: their RIDs would
// not be integers.
int cluster_column(const Table& t)
{
    // P1e: a partition's RIDs are tagged by its leaf (part_rid): never a key's.
    if (t.part_spec || t.partition()) return -1;
    if (t.uniques.empty() || !t.uniques[0].primary || t.uniques[0].cols.size() != 1) return -1;
    const int c = t.uniques[0].cols[0];
    return is_integer(t.cols[size_t(c)].type.id) ? c : -1;
}

}

int Table::find(std::string_view col) const noexcept
{
    for (size_t i = 0; i < cols.size(); i++) {
        if (cols[i].name == col) {
            return int(i);
        }
    }
    return -1;
}

namespace {
thread_local const char* stack_top = nullptr;
thread_local const char* stack_low = nullptr;   // the stack's end plus StackReserve; null: unknown
// What stack_too_deep() compares with, one thread-local read on the hot path
// (X-R10: a second one, stack_low, cost 28 instructions a row of a probe in
// libmsql's dynamic TLS): the higher of stack_top - MaxStackDepth and
// stack_low; null outside a statement.
thread_local const char* stack_floor = nullptr;

void set_stack_bounds(const char* top, const char* low) noexcept
{
    stack_top = top;
    stack_low = low;
    if (!top) {
        stack_floor = nullptr;
        return;
    }
    const char* floor = uintptr_t(top) > MaxStackDepth ? top - MaxStackDepth : nullptr;
    stack_floor = low && low > floor ? low : floor;
}
// The thread's statement lock (P4) and the fiber holding it: a fiber that
// does not hold it waits at its outermost anchor (another fiber's statement
// may be suspended inside the store, its anchor still set).
thread_local fibers::mutex* statement_lock = nullptr;
thread_local fibers::fiber::id statement_owner{};
thread_local bool statement_held = false;   // a thread's main context has the default id

bool holds_statement_lock() noexcept
{
    return statement_held && statement_owner == fibers::this_fiber::get_id();
}


// The thread's lock, freed when the thread ends (X-R8: it was left, 32 bytes
// a thread, so a program of short-lived threads calling the C API leaked
// without bound). Made at the thread's first statement, after its fiber
// scheduler: destroyed before it.
struct StatementLockOwner {
    ~StatementLockOwner()
    {
        delete statement_lock;
        statement_lock = nullptr;
    }
};

fibers::mutex& the_statement_lock()
{
    if (!statement_lock) {
        thread_local StatementLockOwner owner;
        statement_lock = new fibers::mutex();
    }
    return *statement_lock;
}
}

StackAnchor::StackAnchor() noexcept
{
    if (!holds_statement_lock()) {
        the_statement_lock().lock();
        statement_owner = fibers::this_fiber::get_id();
        statement_held = true;
        locked_ = true;
    }
    prev_ = stack_top;
    prev_low_ = stack_low;
    if (!stack_top) {
        const auto* top = static_cast<const char*>(__builtin_frame_address(0));
        const auto* end = static_cast<const char*>(fibers::this_fiber::stack_limit());
        set_stack_bounds(top, !end ? nullptr : size_t(top - end) > StackReserve ? end + StackReserve : top);
    }
}

StackAnchor::~StackAnchor() noexcept
{
    set_stack_bounds(prev_, prev_low_);
    if (locked_) {
        statement_held = false;
        the_statement_lock().unlock();
    }
}

StackSuspend::StackSuspend() noexcept: saved_(stack_top), saved_low_(stack_low), locked_(holds_statement_lock())
{
    if (!locked_) {
        // H-R13: a fiber with no statement of its own (no anchor: a cluster's
        // operation run on its home thread by run_at): the thread's state is
        // another fiber's statement's, or none, not this fiber's to set aside. It
        // was cleared here and put back at the end, after that statement had
        // ended: the thread kept its stale stack bounds, and every later
        // statement there failed with 54001.
        foreign_ = true;
        return;
    }
    std::tie(session_, storage_) = session_scope_state();
    float_digits_ = extra_float_digits();
    ctype_utf8_ = default_ctype_collation() == CollCUtf8;
    public_visible_ = public_on_search_path();
    regex_ = pgre_raw::suspend_regex_state();
    set_stack_bounds(nullptr, nullptr);
    if (locked_) {
        statement_held = false;
        the_statement_lock().unlock();
    }
}

StackSuspend::~StackSuspend() noexcept
{
    if (foreign_) return;
    if (locked_) {
        the_statement_lock().lock();
        statement_owner = fibers::this_fiber::get_id();
        statement_held = true;
    }
    set_stack_bounds(saved_, saved_low_);   // another fiber's statement set its own meanwhile
    set_session_scope_state(session_, storage_);
    set_extra_float_digits(float_digits_);
    set_default_ctype_utf8(ctype_utf8_);
    set_public_on_search_path(public_visible_);
    pgre_raw::resume_regex_state(std::move(regex_));
}

bool stack_too_deep() noexcept
{
    const char* here = static_cast<const char*>(__builtin_frame_address(0));
    // Below the floor; a frame on another fiber's stack above this one's is
    // not checked, as before (here > stack_top).
    return uintptr_t(here) < uintptr_t(stack_floor);
}

// Bytes of stack left above the reserve; SIZE_MAX outside a statement or
// where the stack's end is not known.
static size_t stack_left() noexcept
{
    const char* here = static_cast<const char*>(__builtin_frame_address(0));
    if (!stack_top || !stack_low || here > stack_top) return SIZE_MAX;
    return here > stack_low ? size_t(here - stack_low) : 0;
}

Unexpected stack_depth_error()
{
    // PostgreSQL's check_stack_depth's message (K-R7).
    return sql_error_detail_hint("54001", "stack depth limit exceeded", "",
                                 std::format("Increase the configuration parameter \"max_stack_depth\" (currently {}kB), after ensuring "
                                             "the platform's stack depth limit is adequate.", MaxStackDepth / 1024));
}

// A statement's stack while it is parsed (X-R10, measured with ulimit -s on
// msql, the deepest constructs: a parenthesis 24 kB a level, CASE ... END 49
// kB a level of three, the rest about 60 kB; build/asan 111 kB, 224 kB and
// 190 kB; a subquery 129 kB), with a margin.
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
constexpr size_t ParseBaseStack = size_t(256) << 10;
constexpr size_t ParseLevelStack = size_t(160) << 10;
#else
constexpr size_t ParseBaseStack = size_t(96) << 10;
constexpr size_t ParseLevelStack = size_t(32) << 10;
#endif

Expected<void> check_nesting(std::string_view src)
{
    // The parser's recursion: a level a parenthesis, a bracket, a prefix
    // operator (NOT, unary + - ~) not followed yet by its operand.
    constexpr int MaxNesting = 200;
    // X-R10: CASE ... END nests without a parenthesis (3000 of them killed
    // the server), a level of two: the parser's frames for one are twice a
    // parenthesis' (measured, docs/system-review.md X-R10).
    int depth = 0, prefix = 0, worst = 0, cases = 0;
    bool operand_next = true;   // an operator now is a prefix one
    const size_t n = src.size();
    for (size_t i = 0; i < n;) {
        const char c = src[i];
        if (c == '-' && i + 1 < n && src[i + 1] == '-') {
            while (i < n && src[i] != '\n') i++;
            continue;
        }
        if (c == '/' && i + 1 < n && src[i + 1] == '*') {
            int level = 0;
            while (i < n) {
                if (src[i] == '/' && i + 1 < n && src[i + 1] == '*') { level++; i += 2; }
                else if (src[i] == '*' && i + 1 < n && src[i + 1] == '/') { level--; i += 2; if (level == 0) break; }
                else i++;
            }
            continue;
        }
        if (c == '\'' || c == '"') {
            const bool escapes = c == '\'' && i > 0 && (src[i - 1] == 'E' || src[i - 1] == 'e');
            i++;
            while (i < n) {
                if (escapes && src[i] == '\\') { i += 2; continue; }
                if (src[i] == c) {
                    if (i + 1 < n && src[i + 1] == c) { i += 2; continue; }
                    break;
                }
                i++;
            }
            i++;
            operand_next = false;
            prefix = 0;
            continue;
        }
        if (c == '$') {
            // A dollar quote: $tag$ ... $tag$ (a parameter $1 is an operand).
            size_t j = i + 1;
            while (j < n && (std::isalnum(uint8_t(src[j])) || src[j] == '_')) j++;
            if (j < n && src[j] == '$' && !(j > i + 1 && std::isdigit(uint8_t(src[i + 1])))) {
                const std::string_view tag = src.substr(i, j - i + 1);
                const size_t end = src.find(tag, j + 1);
                i = end == std::string_view::npos ? n : end + tag.size();
                operand_next = false;
                prefix = 0;
                continue;
            }
            i = j;
            operand_next = false;
            prefix = 0;
            continue;
        }
        if (c == '(' || c == '[') {
            depth++;
            operand_next = true;
            worst = std::max(worst, depth + prefix);
            i++;
            continue;
        }
        if (c == ')' || c == ']') {
            if (depth > 0) depth--;
            operand_next = false;
            prefix = 0;
            i++;
            continue;
        }
        if (std::isalpha(uint8_t(c)) || c == '_' || uint8_t(c) >= 0x80) {
            size_t j = i;
            while (j < n && (std::isalnum(uint8_t(src[j])) || src[j] == '_' || src[j] == '$' || uint8_t(src[j]) >= 0x80)) j++;
            std::string w(src.substr(i, j - i));
            for (auto& ch: w) ch = char(std::tolower(uint8_t(ch)));
            i = j;
            if (w == "case") {
                depth += 2;
                cases++;
                worst = std::max(worst, depth + prefix);
                operand_next = true;
                continue;
            }
            if (w == "end" && cases > 0) {
                depth = std::max(0, depth - 2);
                cases--;
                operand_next = false;
                prefix = 0;
                continue;
            }
            if (w == "not" && operand_next) {
                prefix++;
                worst = std::max(worst, depth + prefix);
            }
            else if (w == "not" || w == "and" || w == "or" || w == "select" || w == "where" || w == "array" ||
                     w == "case" || w == "when" || w == "then" || w == "else" || w == "exists" || w == "in" ||
                     w == "is" || w == "like" || w == "between" || w == "from" || w == "on" || w == "having" ||
                     w == "by" || w == "values" || w == "set" || w == "return" || w == "as") {
                operand_next = true;
            }
            else {
                operand_next = false;
                prefix = 0;
            }
            continue;
        }
        if (std::isdigit(uint8_t(c)) || (c == '.' && i + 1 < n && std::isdigit(uint8_t(src[i + 1])))) {
            while (i < n && (std::isalnum(uint8_t(src[i])) || src[i] == '.' || src[i] == '_')) i++;
            operand_next = false;
            prefix = 0;
            continue;
        }
        if ((c == '-' || c == '+' || c == '~' || c == '@') && operand_next) {
            prefix++;
            worst = std::max(worst, depth + prefix);
            i++;
            continue;
        }
        if (!std::isspace(uint8_t(c))) operand_next = true;
        if (c == ';') { depth = 0; prefix = 0; cases = 0; }
        i++;
        if (worst > MaxNesting) break;
    }
    if (worst > MaxNesting) {
        return sql_error_detail("54001", "stack depth limit exceeded",
                                std::format("The statement nests deeper than {} levels.", MaxNesting));
    }
    // The parser's recursion checks no stack (a generated parser): a level's
    // frames, measured on the deepest construct (CASE, per level of two), and
    // the stack left decide before it starts. A fiber's 8 MiB take about 200
    // levels; a thread's of 1 MiB about 30, and fail with this, not a crash.
    const size_t need = ParseBaseStack + size_t(worst) * ParseLevelStack;
    if (const size_t left = stack_left(); need > left) {
        return sql_error_detail("54001", "stack depth limit exceeded",
                                std::format("The statement nests {} levels: its parse needs about {} kB of stack, {} kB are left.",
                                            worst, need / 1024, left / 1024));
    }
    return {};
}

Unexpected sql_error(std::string_view state, std::string message)
{
    return make_error(ErrorCode::INVALID_ARGUMENT, "{} (SQLSTATE {})", message, state);
}

// The fields after the message, each after its mark, in this order: the
// DETAIL, the HINT, the CONTEXT (F59), then the tail.
constexpr std::string_view DetailMark = "\nDETAIL:  ";
constexpr std::string_view HintMark = "\nHINT:  ";
constexpr std::string_view ContextMark = "\nCONTEXT:  ";
// "N:text": the internal query and its position (before the CONTEXT).
constexpr std::string_view QueryMark = "\nQUERY:  ";
// F14: the object's fields, last: each a letter ('s', 't', 'c', 'n', 'd') and
// its value, separated by \x1f.
constexpr std::string_view ObjectMark = "\nOBJECT:  ";

Unexpected sql_error_detail(std::string_view state, std::string message, std::string_view detail)
{
    return make_error(ErrorCode::INVALID_ARGUMENT, "{}{}{} (SQLSTATE {})", message, DetailMark, detail, state);
}

Unexpected sql_error_fields(std::string_view state, std::string message, std::string_view detail, std::string_view hint,
                            std::string_view context)
{
    return make_error(ErrorCode::INVALID_ARGUMENT, "{}{}{}{}{}{}{} (SQLSTATE {})", message, detail.empty() ? "" : DetailMark, detail,
                      hint.empty() ? "" : HintMark, hint, context.empty() ? "" : ContextMark, context, state);
}

Unexpected sql_error_context(std::string_view state, std::string message, std::string_view detail, std::string_view context)
{
    return sql_error_fields(state, std::move(message), detail, {}, context);
}

Unexpected sql_error_detail_hint(std::string_view state, std::string message, std::string_view detail, std::string_view hint)
{
    return sql_error_fields(state, std::move(message), detail, hint, {});
}

Unexpected sql_error_at(std::string_view state, std::string message, uint32_t pos)
{
    return make_error(ErrorCode::INVALID_ARGUMENT, "{} (SQLSTATE {} at {})", message, state, pos);
}

namespace {

// A role this transaction read, dropped on the cluster's head by another
// session's committed DROP ROLE (CL3's check and its writes).
Unexpected role_dropped(uint64_t rid)
{
    return sql_error_detail("40001", "could not serialize access due to concurrent update",
                            std::format("A role this transaction refers to (RID {}) was dropped by another session.", rid));
}

}   // namespace

namespace {

// An SQL error's tail: " (SQLSTATE XXXXX)" or " (SQLSTATE XXXXX at N)" at the
// end of its text.
struct SqlTail {
    size_t at = std::string::npos;   // where the tail starts
    std::string state;
    int position = 0;                // N + 1; 0: none
    bool unplaced = false;           // "at none": no position, and none to be added
};

SqlTail sql_tail(std::string_view text)
{
    SqlTail t;
    const auto at = text.rfind(" (SQLSTATE ");
    if (at == std::string_view::npos || at + 17 > text.size() || text.back() != ')') return t;
    const std::string_view rest = text.substr(at + 11, text.size() - at - 12);   // "XXXXX" or "XXXXX at N"
    if (rest.size() == 5) {
        t = SqlTail{at, std::string(rest), 0};
    }
    else if (rest.size() == 13 && rest.substr(5) == " at none") {
        t = SqlTail{at, std::string(rest.substr(0, 5)), 0, true};
    }
    else if (rest.size() > 9 && rest.substr(5, 4) == " at " &&
             rest.substr(9).find_first_not_of("0123456789") == std::string_view::npos) {
        t = SqlTail{at, std::string(rest.substr(0, 5)), int(std::stoul(std::string(rest.substr(9)))) + 1};
    }
    return t;
}

}

namespace {

// The field after `mark` up to the next field or the tail; empty: none.
std::string sql_field(const Error& e, std::string_view mark)
{
    const std::string text = to_string(e);
    const auto t = sql_tail(text);
    if (t.at == std::string::npos) return {};
    const auto f = text.find(mark);
    if (f == std::string::npos || f > t.at) return {};
    size_t end = t.at;
    for (auto m: {DetailMark, HintMark, QueryMark, ContextMark, ObjectMark}) {
        if (const auto n = text.find(m, f + mark.size()); n != std::string::npos && n < end) end = n;
    }
    return text.substr(f + mark.size(), end - f - mark.size());
}

}

std::string sql_message(const Error& e)
{
    std::string text = to_string(e);
    const auto t = sql_tail(text);
    if (t.at != std::string::npos) {
        text.resize(t.at);
        for (auto m: {DetailMark, HintMark, QueryMark, ContextMark, ObjectMark}) {
            if (const auto d = text.find(m); d != std::string::npos) text.resize(d);
        }
    }
    return text;
}

std::string sql_detail(const Error& e) { return sql_field(e, DetailMark); }

std::string sql_error_object(const Error& e, char field)
{
    const std::string f = sql_field(e, ObjectMark);
    for (size_t i = 0; i < f.size();) {
        size_t end = f.find('\x1f', i);
        if (end == std::string::npos) end = f.size();
        if (f[i] == field) return f.substr(i + 1, end - i - 1);
        i = end + 1;
    }
    return {};
}
std::string sql_hint(const Error& e) { return sql_field(e, HintMark); }
std::string sql_context(const Error& e)
{
    // G5: an inlined SQL function's provisional lines (\x03...) are not shown.
    std::string c = sql_field(e, ContextMark);
    if (c.find('\x03') == std::string::npos) return c;
    std::string r;
    for (size_t i = 0; i <= c.size();) {
        size_t end = c.find('\n', i);
        if (end == std::string::npos) end = c.size();
        if (end > i && c[i] != '\x03') r += (r.empty() ? "" : "\n") + c.substr(i, end - i);
        i = end + 1;
    }
    return r;
}

std::string sql_context_raw(const Error& e) { return sql_field(e, ContextMark); }


std::string sql_internal_query(const Error& e)
{
    const std::string f = sql_field(e, QueryMark);
    const auto c = f.find(':');
    return c == std::string::npos ? std::string() : f.substr(c + 1);
}

int sql_internal_position(const Error& e)
{
    const std::string f = sql_field(e, QueryMark);
    return f.empty() ? 0 : std::atoi(f.c_str());
}

bool has_sqlstate(const Error& e)
{
    return sql_tail(to_string(e)).at != std::string::npos;
}

std::string sqlstate(const Error& e)
{
    const auto t = sql_tail(to_string(e));
    if (t.at != std::string::npos) return t.state;
    // A store's error (X-R7: a full disk at a commit was XX000): its code's
    // PostgreSQL class, as errcode_for_file_access and the checksums' have it.
    switch (error_code(e)) {
        case ErrorCode::OUT_OF_SPACE: return "53100";   // disk_full
        case ErrorCode::IO: return "58030";             // io_error
        case ErrorCode::CORRUPT_DATA: return "XX001";   // data_corrupted
        default: return "XX000";
    }
}

int sql_position(const Error& e)
{
    return sql_tail(to_string(e)).position;
}

int pg_error_position(const Error& e, std::string_view text, size_t offset)
{
    const int p = sql_position(e);
    if (p <= 0) return 0;
    const size_t end = std::min(text.size(), offset + size_t(p - 1));
    int chars = 1;
    for (size_t i = 0; i < end; i++) chars += (uint8_t(text[i]) & 0xC0) != 0x80;
    return chars;
}

namespace {

Error error_of_fields(const Error& e, std::string_view query_field, std::string_view context, std::string_view tail,
                      std::optional<std::string> object = std::nullopt)
{
    const std::string detail = sql_detail(e), hint = sql_hint(e);
    if (!object) object = sql_field(e, ObjectMark);
    return make_error(ErrorCode::INVALID_ARGUMENT, "{}{}{}{}{}{}{}{}{}{}{}{}", sql_message(e), detail.empty() ? "" : DetailMark, detail,
                      hint.empty() ? "" : HintMark, hint, query_field.empty() ? "" : QueryMark, query_field,
                      context.empty() ? "" : ContextMark, context, object->empty() ? "" : ObjectMark, *object, tail);
}

}

Unexpected about(Unexpected&& e, const ErrorObject& o)
{
    return Unexpected(with_object(std::move(e.error()), o));
}

ErrorObject domain_object(std::string_view shown, std::string_view constraint)
{
    ErrorObject o;
    const auto dot = shown.find('.');
    o.schema = dot == std::string_view::npos ? "public" : std::string(shown.substr(0, dot));
    o.datatype = std::string(dot == std::string_view::npos ? shown : shown.substr(dot + 1));
    o.constraint = std::string(constraint);
    return o;
}

Error with_object(Error&& e, const ErrorObject& o)
{
    const std::string text = to_string(e);
    const auto t = sql_tail(text);
    if (t.at == std::string::npos) return std::move(e);
    std::string f;
    auto add = [&](char k, const std::string& v) {
        if (v.empty()) return;
        if (!f.empty()) f += '\x1f';
        f += k;
        f += v;
    };
    add('s', o.schema);
    add('t', o.table);
    add('c', o.column);
    add('n', o.constraint);
    add('d', o.datatype);
    return error_of_fields(e, sql_field(e, QueryMark), sql_context(e), text.substr(t.at), std::move(f));
}

namespace {

}

Error with_context_replaced(Error&& e, std::string_view context)
{
    return error_of_fields(e, sql_field(e, QueryMark), context, std::format(" (SQLSTATE {})", sqlstate(e)));
}

Error with_context(Error&& e, std::string_view context)
{
    const std::string own = sql_context(e);
    const std::string all = own.empty() ? std::string(context) : own + "\n" + std::string(context);
    return error_of_fields(e, sql_field(e, QueryMark), all, std::format(" (SQLSTATE {})", sqlstate(e)));
}

Error with_query(Error&& e, std::string_view query, int shift)
{
    const int p = sql_position(e);
    if (p <= 0 || !sql_field(e, QueryMark).empty()) return std::move(e);
    const size_t end = std::min(query.size(), size_t(std::max(0, p - 1 - shift)));
    int chars = 1;
    for (size_t i = 0; i < end; i++) chars += (uint8_t(query[i]) & 0xC0) != 0x80;
    return error_of_fields(e, std::format("{}:{}", chars, query), sql_context(e), std::format(" (SQLSTATE {} at none)", sqlstate(e)));
}

Error with_position(Error&& e, uint32_t pos)
{
    const std::string text = to_string(e);
    const auto t = sql_tail(text);
    if (t.at == std::string::npos || t.position || t.unplaced) return std::move(e);
    return make_error(error_code(e), "{} (SQLSTATE {} at {})", text.substr(0, t.at), t.state, pos);
}

Error repositioned(Error&& e, uint32_t pos)
{
    const std::string text = to_string(e);
    const auto t = sql_tail(text);
    if (t.at == std::string::npos) return std::move(e);
    return make_error(error_code(e), "{} (SQLSTATE {} at {})", text.substr(0, t.at), t.state, pos);
}

Error placeless(Error&& e)
{
    const std::string text = to_string(e);
    const auto t = sql_tail(text);
    if (t.at == std::string::npos || t.unplaced) return std::move(e);
    return make_error(error_code(e), "{} (SQLSTATE {} at none)", text.substr(0, t.at), t.state);
}

Error unplaced(Error&& e)
{
    const std::string text = to_string(e);
    const auto t = sql_tail(text);
    if (t.at == std::string::npos || t.position || t.unplaced) return std::move(e);
    return make_error(error_code(e), "{} (SQLSTATE {} at none)", text.substr(0, t.at), t.state);
}

// The part of a storage its sessions share (P1 step 2c,
// docs/msqld-parallelism-design.md): the store and its file, the committed
// catalog, the relations attached, the numbers given across sessions. A
// session (Impl) has its transaction's snapshot, its working catalog, its
// search path, temporary schema and savepoints.
// A version of the catalog (docs/msqld-parallelism-design.md, P2): what a
// statement binds against. Published, it is not changed (its tables' row
// estimates aside: Table::size_hint).
// CL7: the predefined roles as a catalog has them before its own (pg_monitor
// a member of pg_read_all_settings, pg_read_all_stats, pg_stat_scan_tables;
// pg_auth_members' OIDs PostgreSQL's).
const std::map<std::string, RoleP, std::less<>>& predefined_roles_map()
{
    static const auto m = [] {
        std::map<std::string, RoleP, std::less<>> r;
        for (const auto& p: PredefinedRoles) {
            auto x = std::make_shared<Role>();
            x->name = p.name;
            x->oid = predef_rid(p.oid);
            const uint32_t member_oid = p.oid == 3374 ? 6311 : p.oid == 3375 ? 6312 : p.oid == 3377 ? 6313 : 0;
            if (member_oid) x->members.push_back(Role::Member{.member = PgMonitor, .grantor = 0, .pg_oid = member_oid});
            r.emplace(std::string(p.name), RoleP(std::move(x)));
        }
        return r;
    }();
    return m;
}

// FTS3: a text search object's document. Its kind's name; a reference to
// another (a dictionary's template, a configuration's parser and dictionaries)
// a built-in's OID or a user's RID with the top bit; the user's RIDs its refs
// (after the schema). A parser's functions and a template's in its SQL (names,
// one space between, "-" none); a dictionary's options options_text's.
constexpr uint64_t TsUserRef = uint64_t(1) << 63;

std::string_view ts_kind_name(char kind)
{
    switch (kind) {
        case 'p': return "tsparser";
        case 't': return "tstemplate";
        case 'd': return "tsdict";
        default: return "tsconfig";
    }
}

char ts_kind_of(std::string_view name)
{
    if (name == "tsparser") return 'p';
    if (name == "tstemplate") return 't';
    if (name == "tsdict") return 'd';
    if (name == "tsconfig") return 'c';
    return 0;
}

struct Catalog {
    std::map<std::string, std::shared_ptr<Table>, std::less<>> tables;
    std::map<std::string, Index, std::less<>> indexes;
    std::map<std::string, View, std::less<>> views;
    std::map<std::string, uint64_t, std::less<>> schemas;   // name: OID
    std::map<std::string, std::shared_ptr<const Sequence>, std::less<>> sequences;
    std::map<uint64_t, std::shared_ptr<const Function>> functions;   // by RID (docs/sql-functions-design.md)
    std::map<std::string, std::shared_ptr<const UserType>, std::less<>> types;   // G3: by rel_key
    std::map<std::string, std::shared_ptr<const UserCollation>, std::less<>> collations;   // G15: by rel_key
    std::map<uint64_t, std::shared_ptr<const tsearch::Object>> ts_objects;   // FTS3: text search's, by RID
    std::map<std::string, std::shared_ptr<const Extension>, std::less<>> extensions;   // E1: by name
    std::map<std::string, RoleP, std::less<>> roles{predefined_roles_map()};   // G7: by name (CL7: the predefined first)
    std::map<std::string, uint64_t, std::less<>> predef_objs;   // CL7: a predefined role's stored members' object
    std::map<uint32_t, DbAttrsP> dbattrs;               // CL5: by the database's OID
    std::unordered_map<uint64_t, uint64_t> owners;      // G7: an object's RID: its owner's (none: 0)
    std::unordered_map<uint64_t, std::shared_ptr<const Acl>> acls;   // G7b: an object's RID: its ACL (none: defaults)
    std::vector<DefaultAcl> default_acls;                // G7b: the database object's
    std::unordered_map<uint64_t, std::shared_ptr<const ObjectComments>> comments;   // G10: an object's RID: its comments
    uint64_t next_ctr{FirstCtr};
    // PostgreSQL's OIDs: the objects' (their documents'); their keys' (row
    // types, constraints, defaults: given at the commit that made them,
    // kept in their relation's document; series 6 R1).
    std::unordered_map<uint64_t, uint32_t> pg_of;   // RID: OID
    std::unordered_map<uint32_t, uint64_t> rid_of;
    std::map<std::tuple<uint64_t, char, std::string>, uint32_t> key_oids;   // (relation's RID, kind, name)
    std::unordered_set<uint32_t> key_oid_set;
    uint32_t next_pg{FirstNormalOid};
    uint32_t written_next_pg{};   // the database object's: next_pg as the snapshot has it
    uint32_t database_oid{};      // the database object's datoid (D2); 0: 5
    UUID twophase;                // CL3: the database object's last two-phase decision recorded
    std::string superuser;        // CL4: a cluster's bootstrap superuser's name (its database object's)
    bool ctype_utf8{};            // L1: the database object's locale C.UTF-8 (Unicode's classes and case)
    // The version's number (Shared::generation when it was published): a
    // session takes the two together (P3.2: a session made on another thread
    // while a version was published took the new version with the old
    // number, and its next write failed with 40001).
    uint64_t generation{};
};

// ---- a session's store (docs/session-store-design.md, SS-1, SS-2)

// The numbers of a session's temporary relations: their objects' RIDs and
// their containers' are from here on (a database's never reach it), so a
// number says which store has it.
constexpr uint64_t TempBase = uint64_t(1) << 48;
constexpr bool temp_id(uint64_t n) noexcept { return n >= TempBase; }

namespace {

std::mutex temp_dir_mutex;
std::string temp_dir_set;

std::string session_dir()
{
    std::lock_guard lk(temp_dir_mutex);
    if (!temp_dir_set.empty()) return temp_dir_set;
    const char* d = std::getenv("TMPDIR");
    return d && *d ? d : "/tmp";
}

constexpr std::string_view SessionFilePrefix = "msql-session-";

// A session store's file of a process: its pid, else none.
std::optional<pid_t> session_file_pid(std::string_view name)
{
    if (!name.starts_with(SessionFilePrefix) || !name.ends_with(".mma")) return std::nullopt;
    name.remove_prefix(SessionFilePrefix.size());
    const auto dash = name.find('-');
    if (dash == 0 || dash == std::string_view::npos) return std::nullopt;
    pid_t pid = 0;
    for (char c: name.substr(0, dash)) {
        if (c < '0' || c > '9' || pid > 100000000) return std::nullopt;
        pid = pid * 10 + (c - '0');
    }
    return pid;
}

}

// A session's own OLTP store (SS-1): made at its first temporary relation,
// in the sessions' directory, never durable (no consistency point: its
// blocks reach the file only when its cache evicts them), its file removed
// when the session ends. Only its session uses it.
struct SessionStore {
    SharedPtr<IOLTPStore<P>> store;
    std::string path;
    // The transaction's writer, from its first temporary write; the last
    // commit read, from its first temporary read.
    SharedPtr<ISWMRStoreWritableSnapshot<P>> writer;
    SharedPtr<ISWMRStoreReadOnlySnapshot<P>> view;
    // The catalog's containers of the snapshot read (the writer's, else the view's).
    CtrSharedPtr<ICtrApi<Objects, P>> objects;
    CtrSharedPtr<ICtrApi<Names, P>> names;
    CtrSharedPtr<ICtrApi<Depends, P>> depends;
    bool found_on_writer{};
    // The next container's number; the session's PostgreSQL OIDs (a range
    // of 2^20 above 2^31, the database's counter far below it). Not rolled
    // back: a number is not given twice.
    uint64_t next_ctr{TempBase + 4};
    uint32_t pg_first{}, pg_end{}, next_pg{};
    // The temporary writes made (statements' calls): a savepoint's ROLLBACK
    // TO past one is refused (SS-2).
    uint64_t writes{};
    // The committed temporary part of the catalog: the session's relations,
    // their schema, their OIDs (none: no relation).
    std::shared_ptr<const Catalog> committed;

    ~SessionStore()
    {
        objects.reset();
        names.reset();
        depends.reset();
        auto r = catch_as_error([&]{
            if (writer && writer->is_active()) store::internal::rollback(writer);
            writer.reset();
            view.reset();
            if (store) store->close();
            store.reset();
        });
        (void)r;
        if (!path.empty()) ::unlink(path.c_str());
    }
};

void Storage::set_temp_dir(std::string dir)
{
    std::lock_guard lk(temp_dir_mutex);
    temp_dir_set = std::move(dir);
}

namespace {

using SpillWords = Vector<UBigInt>;

// SS6d (docs/session-store-design.md 7.3.4): a session's store of the rows
// that outlive their statement (a cursor's, a drained query's), one a
// thread; its writer begun once, never committed. SS7 (8.3): the spills of
// the statements run on its thread too (a store is used on the thread that
// made it only; a session runs on several, P3.2).
struct ResultsStore {
    SharedPtr<IOLTPStore<P>> store;
    std::string path;
    SharedPtr<ISWMRStoreWritableSnapshot<P>> writer;
    std::thread::id thread;
    uint64_t next_ctr{16};
    uint64_t alive{};
    // The spills alive (SS-L6: none at a statement's end) and made.
    uint64_t spills{};
    uint64_t spills_made{};

    ~ResultsStore()
    {
        auto r = catch_as_error([&]{
            if (writer && writer->is_active()) store::internal::rollback(writer);
            writer.reset();
            if (store) store->close();
            store.reset();
        });
        (void)r;
        if (!path.empty()) ::unlink(path.c_str());
    }
};

// T-R3 (docs/session-store-review.md): a write to a results store that
// failed (a full disk; its writer then can only be rolled back, and the
// store is retired, Impl::results_store()): the user's terms, the store's
// error as the detail.
Unexpected results_write_error(const ResultsStore& s, const Error& e)
{
    return sql_error_detail_hint(sqlstate(e),
        std::format("could not write to the session's store \"{}\"", s.path),
        to_string(e),
        "The spills of operators past work_mem and the rows cursors keep are written there: free space in its "
        "directory (msqld's --temp-dir, else TMPDIR), or raise work_mem.");
}

class HeapTable final: public RowTable {
public:
    HeapTable(ResultsStore& s, uint64_t n, CtrSharedPtr<ICtrApi<Multimap<RowId, UTinyInt>, P>> ctr):
        s_(&s), n_(n), ctr_(std::move(ctr))
    {
        s_->alive++;
    }

    ~HeapTable() override
    {
        ctr_.reset();
        auto r = catch_as_error([&]{
            if (s_->writer && s_->writer->is_active()) {
                memoria_static_pointer_cast<IROStoreWritableSnapshotCtrOps<P>>(s_->writer)->drop_ctr(ctr_id(n_));
            }
        });
        (void)r;
        s_->alive--;
    }

    Expected<void> append(size_t n, const std::function<std::span<const uint8_t> (size_t)>& row_at) override
    {
        if (n == 0) return {};
        size_t i = 0;
        auto r = catch_as_error([&]{
            return ctr_->append_rows([&](auto& buff) {
                for (size_t k = 0; k < 256 && i < n; k++, i++) {
                    const auto b = row_at(i);
                    buff.add_row(Span<const uint8_t>(b.data(), b.size()));
                }
                return i == n;
            });
        });
        if (!r) return results_write_error(*s_, r.error());
        const uint64_t rid = *r;
        if (size_ == 0) first_ = rid;
        size_ += n;
        return {};
    }

    Expected<void> read(uint64_t i, std::string& out) override
    {
        out.clear();
        return catch_as_error([&]{
            ctr_->read(first_ + i, [&](Span<const uint8_t> b) { out.append(reinterpret_cast<const char*>(b.data()), b.size()); });
        });
    }

    Expected<void> scan(uint64_t from, uint64_t n, const std::function<void (std::span<const uint8_t>)>& fn) override
    {
        if (n == 0) return {};
        uint64_t left = n;
        return catch_as_error([&]{
            ctr_->scan(first_ + from, [&](auto, Span<const uint8_t> b) {
                fn(std::span<const uint8_t>(b.data(), b.size()));
                return --left > 0;
            });
        });
    }

    uint64_t size() const noexcept override { return size_; }

private:
    ResultsStore* s_;
    uint64_t n_;
    CtrSharedPtr<ICtrApi<Multimap<RowId, UTinyInt>, P>> ctr_;
    uint64_t first_{}, size_{};
};

// SS6 (docs/session-store-design.md): a spill's Vector<UBigInt>; SS7 (8.3):
// in the writer of the results store of the thread the statement runs on
// (never committed), dropped with the spill (SS-L6).
class SpillVector final: public SpillCtr {
public:
    SpillVector(ResultsStore& s, uint64_t n, CtrSharedPtr<ICtrApi<SpillWords, P>> ctr):
        s_(&s), n_(n), ctr_(std::move(ctr))
    {
        s_->spills++;
        s_->spills_made++;
    }

    ~SpillVector() override
    {
        ctr_.reset();
        auto r = catch_as_error([&]{
            if (s_->writer && s_->writer->is_active()) {
                memoria_static_pointer_cast<IROStoreWritableSnapshotCtrOps<P>>(s_->writer)->drop_ctr(ctr_id(n_));
            }
        });
        (void)r;
        s_->spills--;
    }

    Expected<void> append(std::span<const uint64_t> words) override
    {
        auto r = catch_as_error([&]{
            ctr_->append(Span<const uint64_t>(words.data(), words.size()));
        });
        if (!r) return results_write_error(*s_, r.error());
        return {};
    }

    class Reader final: public Cursor {
    public:
        Reader(CtrSharedPtr<ICtrApi<SpillWords, P>> ctr, uint64_t at): ctr_(std::move(ctr)), at_(at) {}

        Expected<bool> next(std::span<const uint64_t>& piece) override
        {
            return catch_as_error([&]() -> bool {
                size_t skip = 0;
                if (!started_) {
                    started_ = true;
                    if (at_ >= uint64_t(ctr_->size())) return false;
                    chunk_ = ctr_->seek_entry(int64_t(at_));
                    if (!chunk_) return false;
                    skip = chunk_->entry_offset_in_chunk();
                }
                else {
                    if (!chunk_) return false;
                    chunk_ = chunk_->next_chunk();
                    if (!chunk_) return false;
                }
                frame_ = Frame<SpillWords>::make(Frame<SpillWords>::request_all(), [&](FrameRequest r, FrameABI& abi) {
                    chunk_->export_frame(r, abi);
                });
                const auto values = frame_.template column<"value">();
                const size_t len = size_t(values.end() - values.begin());
                const uint64_t* p = len ? &*values.begin() : nullptr;
                piece = std::span<const uint64_t>(p + skip, len - skip);
                return true;
            });
        }

    private:
        CtrSharedPtr<ICtrApi<SpillWords, P>> ctr_;
        uint64_t at_;
        bool started_{};
        IterSharedPtr<CollectionChunk<UBigInt, P>> chunk_;
        Frame<SpillWords> frame_;
    };

    Expected<std::unique_ptr<Cursor>> read_from(uint64_t word) override
    {
        return std::unique_ptr<Cursor>(std::make_unique<Reader>(ctr_, word));
    }

private:
    ResultsStore* s_;
    uint64_t n_;
    CtrSharedPtr<ICtrApi<SpillWords, P>> ctr_;
};

}

std::string Storage::temp_dir()
{
    return session_dir();
}

// A session's files are its stores', each flock()ed by its store while open.
// T-R8 (docs/session-store-review.md): a file is removed when its lock is
// free (no process has its store open) and either its pid is not alive here
// or it is older than DeadFileAge. Its pid alone was trusted: a process of
// another pid namespace sharing the directory looked dead (its live file was
// removed), and a dead process's pid taken by another kept its files.
// The age keeps a store's file between its creation and its lock.
size_t Storage::remove_dead_session_files(const std::string& dir)
{
    constexpr int64_t DeadFileAge = 10;   // seconds
    size_t n = 0;
    std::error_code ec;
    for (const auto& e: std::filesystem::directory_iterator(dir, ec)) {
        const auto name = e.path().filename().string();
        const auto pid = session_file_pid(name);
        if (!pid || *pid == ::getpid()) continue;
        const int fd = ::open(e.path().c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
        if (fd < 0) continue;
        if (::flock(fd, LOCK_EX | LOCK_NB) != 0) {   // open by a live store
            ::close(fd);
            continue;
        }
        struct stat st{};
        const bool old = ::fstat(fd, &st) == 0 && int64_t(::time(nullptr)) - int64_t(st.st_mtime) > DeadFileAge;
        const bool alive = ::kill(*pid, 0) == 0 || errno == EPERM;
        if ((old || !alive) && ::unlink(e.path().c_str()) == 0) n++;
        ::close(fd);
    }
    return n;
}

// What the branches of one store share (docs/sql-branches-design.md, BR2):
// the store, its one writer, its group commit and durability, its read
// contexts' hub. Each branch is a Storage::Shared of its own (its catalog,
// its sessions' state) over it; a store with no branches has one.
struct Storage::StoreHost {
    // The OLTP store (P0, docs/msqld-parallelism-design.md): one linear
    // branch, its history ephemeral, its file the database.
    SharedPtr<IOLTPStore<P>> oltp;
    // A store of branches and history (docs/sql-branches-design.md): SWMR's
    // block counters.
    SharedPtr<ISWMRStore<P>> swmr;
    bool oltp_temp{};     // a file of its own (MEMORIA_SQL_STORE=oltp or swmr): removed at the end
    std::string path;
    // The commits made, by all branches: a snapshot read's mark (a writer of
    // a transaction that read finds the head moved by them).
    uint64_t commits{};

    // One writer (P0: SWMR's model; the memory store's branches each have
    // theirs): a session that writes holds it from its first write to its
    // transaction's end, another that would write waits, whatever branch.
    struct BranchWriter {
        const void* owner{};
        const void* tag{};   // CC2: the holder's session (Storage::WaitHooks::tag)
        std::thread::id thread;
        fibers::fiber::id fiber;
    };
    std::mutex writer_mutex;
    std::condition_variable writer_freed;
    std::map<std::string, BranchWriter, std::less<>> writers;
    // CC2: the writer's holder (its session's tag), read by pg_locks on any
    // thread (the fiber mutex is the store thread's).
    std::atomic<const void*> writer_tag{};
    // The OLTP store is one thread's: its sessions are that thread's fibers
    // (msqld's), and they wait for the writer and for durability as fibers,
    // not blocking the thread (P4). The memory store's sessions may be of
    // threads: they wait as threads.
    bool fiber_waits{};
    fibers::mutex fiber_mutex;
    fibers::condition_variable fiber_cv;   // the writer freed, durability advanced
    uint32_t writer_waiters{};
    std::atomic<uint32_t> sessions{};   // the sessions open (a group commit waits only with others)

    // P3.2 (docs/msqld-parallelism-design.md): the thread that owns the
    // store (it writes, commits, makes durable), and its read contexts'
    // hub: a session on another thread reads the published heads there.
    std::thread::id home = std::this_thread::get_id();
    std::shared_ptr<OLTPReaderHub> hub;

    // Group commit (P4): a commit that changed rows only is made without a
    // consistency point; its session waits until one covers it, made by one
    // of the sessions waiting (the flusher) for all of them, of any branch.
    uint64_t durable{};    // the commits a consistency point covers
    bool flushing{};
    // How long the flusher lets writers that hold or wait for the writer
    // commit into its consistency point.
    std::chrono::microseconds commit_delay{2000};

    // The branches open (each one's durable view follows the points).
    std::mutex branches_mutex;
    std::vector<std::weak_ptr<Storage::Shared>> branches;
    // Branches being deleted (the home thread's): not opened meanwhile.
    std::set<std::string, std::less<>> deleting;
    // History (docs/sql-branches-design.md, BR3): each commit is a point
    // kept this long (0: no history, commits transient); the points older
    // removed by a writer at most once a second.
    std::chrono::seconds retention{7 * 24 * 3600};
    std::chrono::steady_clock::time_point last_prune{};

    ~StoreHost()
    {
        if (oltp) {
            auto r = catch_as_error([&]{ oltp->close(); });
            (void)r;
            oltp.reset();
            if (oltp_temp) ::unlink(path.c_str());
        }
        if (swmr) {
            auto r = catch_as_error([&]{ swmr->close(); });
            (void)r;
            swmr.reset();
            if (oltp_temp) ::unlink(path.c_str());
        }
    }
};

struct Storage::Shared {
    explicit Shared(std::shared_ptr<StoreHost> h): host(std::move(h)) {}

    // CL4: a cluster's operations on its store, run on its thread (a
    // server's); none: on the caller's.
    std::function<void (const std::function<void ()>&)> runner;
    // H-R12: a cluster's databases joined to it (set_cluster), for DROP
    // ROLE's references in the others when no server answers for them.
    std::mutex joined_mutex;
    std::vector<std::weak_ptr<Shared>> joined;

    // A branch's Shared over `h` (a new store's: none), registered there.
    static std::shared_ptr<Shared> make(std::shared_ptr<StoreHost> h = {}, std::string branch_name = "main")
    {
        auto sh = std::make_shared<Shared>(h ? std::move(h) : std::make_shared<StoreHost>());
        sh->branch = std::move(branch_name);
        std::lock_guard lk(sh->host->branches_mutex);
        std::erase_if(sh->host->branches, [](const auto& w) { return w.expired(); });
        sh->host->branches.push_back(sh);
        return sh;
    }

    // The branches of the host open now.
    std::vector<std::shared_ptr<Shared>> open_branches()
    {
        std::vector<std::shared_ptr<Shared>> r;
        std::lock_guard lk(host->branches_mutex);
        for (const auto& w: host->branches) {
            if (auto b = w.lock()) r.push_back(std::move(b));
        }
        return r;
    }

    std::shared_ptr<StoreHost> host;
    IMemoryStorePtr<P> store;
    SharedPtr<IOLTPStore<P>>& oltp{host->oltp};
    SharedPtr<ISWMRStore<P>>& swmr{host->swmr};
    // The branch this is (a store of branches; "main" otherwise), and its
    // sessions open (a branch in use is not deleted, BR-L6).
    std::string branch{"main"};
    std::atomic<uint32_t> branch_sessions{};
    // Deleted (memoria_branch_delete): no head followed, not joined.
    std::atomic<bool> removed{false};
    // A point's database (BR3, Storage::open_point): its view the point,
    // read only; `point` its ID's text.
    bool pinned{};
    std::string point;
    bool& oltp_temp{host->oltp_temp};

    // The SWMR family's (oltp, swmr) operations the engine asks for.
    SharedPtr<ISWMRStoreReadOnlySnapshot<P>> open_head()
    {
        if (pinned) return durable_view;
        if (oltp) return oltp->open();
        return swmr->open(U8StringView(branch));
    }
    // The head made durable. OLTP (CC1, docs/msqld-concurrency-design.md):
    // without the writer's lock, an open writer staying open; SWMR: a
    // consistency point of its own, after an open writer's end.
    void flush_store()
    {
        if (oltp) oltp->flush_head();
        else swmr->flush();
    }
    SharedPtr<ISWMRStoreWritableSnapshot<P>> begin_writer()
    {
        if (oltp) return store::internal::begin(*oltp);
        auto w = store::internal::begin(*swmr, U8StringView(branch));
        keep_point(*w);
        return w;
    }
    // BR3: the writer's commit a point (kept), and the points past the
    // retention removed by it (at most once a second, 256 at a time).
    void keep_point(ISWMRStoreWritableSnapshot<P>& w)
    {
        if (host->retention.count() <= 0) return;
        w.set_transient(false);
        const auto now = std::chrono::steady_clock::now();
        if (now - host->last_prune < std::chrono::seconds(1)) return;
        host->last_prune = now;
        const auto wall = std::chrono::system_clock::now().time_since_epoch();
        const int64_t before = std::chrono::duration_cast<std::chrono::microseconds>(wall - host->retention).count();
        if (before <= 0) return;
        for (const auto& id: swmr->expired_snapshots(uint64_t(before), 256)) {
            auto r = catch_as_error([&]{ w.remove_snapshot(id); });
            (void)r;   // a point a writer may not remove now: the next prune's
        }
    }
    void set_cache_bounds(const OLTPCacheBounds& b)
    {
        if (oltp) oltp->set_cache_bounds(b);
        else swmr->set_cache_bounds(b);
    }
    uint64_t device_reads() { return oltp ? oltp->device_reads() : swmr->device_reads(); }
    uint64_t cache_resident_bytes() { return oltp ? oltp->cache_resident_bytes() : swmr->cache_resident_bytes(); }
    // The branch a thread's read context opens (none: an OLTP store's head).
    std::string_view read_branch() const noexcept { return swmr ? std::string_view(branch) : std::string_view(); }
    uint64_t& commits{host->commits};
    std::string& path{host->path};
    std::string name;      // current_database()'s, as its opener gave it (a server's); empty: the file's
    bool dirty{};
    uint64_t next_tmp{};   // a save's own file's number

    std::map<std::string, std::shared_ptr<const External>, std::less<>> externals;

    // The keys' OIDs of relations that are not the snapshot's (a temporary
    // table's), given on the first ask; the others' are Catalog::key_oids.
    std::mutex key_mutex;
    std::map<std::tuple<uint64_t, char, std::string>, uint32_t> key_oids;   // (relation's RID, kind, name)
    std::unordered_map<uint32_t, uint8_t> key_of;
    uint32_t fallback_next{UINT32_MAX};

    // The sessions' open branches by the master they branched from, and the
    // old masters a commit replaced while another session's branch was on
    // them: dropped when its last branch ends (P1 step 3: dropped at once,
    // the store freed their blocks twice).
    // The branches on the master last branched from are counted apart (a
    // statement's branch and its end: no map's lookup).
    // X-R10: under branches_mutex. A memory database's sessions may be of
    // threads (the others wait as threads, P0): TSan found two threads'
    // statements ending at once.
    std::mutex branches_mutex;
    ApiProfileSnapshotID<P> head{};
    uint32_t head_branches{};
    std::map<ApiProfileSnapshotID<P>, uint32_t> branches_on;   // the older masters'
    std::map<ApiProfileSnapshotID<P>, SnpSharedPtr<IMemorySnapshot<P>>> to_drop;

    void add_branch(const ApiProfileSnapshotID<P>& id)
    {
        std::lock_guard lk(branches_mutex);
        if (id == head) {
            head_branches++;
            return;
        }
        if (head_branches) branches_on[head] += head_branches;
        head = id;
        head_branches = 1;
        if (auto it = branches_on.find(id); it != branches_on.end()) {
            head_branches += it->second;
            branches_on.erase(it);
        }
    }

    // X2: one more reader of a master some session reads now (an exported
    // snapshot, its importer), older than the head perhaps; end_branch() ends it.
    void hold_branch(const ApiProfileSnapshotID<P>& id)
    {
        std::lock_guard lk(branches_mutex);
        if (id == head) head_branches++;
        else branches_on[id]++;
    }

    uint32_t branches(const ApiProfileSnapshotID<P>& id) const
    {
        if (id == head) return head_branches;
        auto it = branches_on.find(id);
        return it == branches_on.end() ? 0 : it->second;
    }

    // `old`, the master a commit replaced, branched from as `id`: dropped
    // now, or when another session's branch on it ends.
    void drop_replaced(const ApiProfileSnapshotID<P>& id, SnpSharedPtr<IMemorySnapshot<P>> old)
    {
        {
            std::lock_guard lk(branches_mutex);
            if (branches(id) > 1) {
                to_drop[id] = std::move(old);
                return;
            }
        }
        old->drop();
    }

    // A branch on `id` ended: the old master dropped when it was the last.
    void end_branch(const ApiProfileSnapshotID<P>& id)
    {
        SnpSharedPtr<IMemorySnapshot<P>> old;
        {
            std::lock_guard lk(branches_mutex);
            if (id == head) {
                if (head_branches) head_branches--;
                if (head_branches || to_drop.empty()) return;
            }
            else if (auto it = branches_on.find(id); it != branches_on.end()) {
                if (--it->second) return;
                branches_on.erase(it);
            }
            if (auto d = to_drop.find(id); d != to_drop.end()) {
                old = std::move(d->second);
                to_drop.erase(d);
            }
        }
        if (old) {
            auto r = catch_as_error([&]{ old->drop(); });
            (void)r;
        }
    }

    // The store's (StoreHost's): its writer, its group commit, its hub.
    using BranchWriter = StoreHost::BranchWriter;
    std::mutex& writer_mutex{host->writer_mutex};
    std::condition_variable& writer_freed{host->writer_freed};
    std::map<std::string, BranchWriter, std::less<>>& writers{host->writers};
    std::atomic<const void*>& writer_tag{host->writer_tag};
    bool& fiber_waits{host->fiber_waits};
    fibers::mutex& fiber_mutex{host->fiber_mutex};
    fibers::condition_variable& fiber_cv{host->fiber_cv};
    uint32_t& writer_waiters{host->writer_waiters};
    std::atomic<uint32_t>& sessions{host->sessions};
    std::thread::id& home{host->home};
    std::shared_ptr<OLTPReaderHub>& hub{host->hub};
    // Set while a commit that changed the catalog is published: its head
    // goes to the hub before its catalog version is published, and a
    // reader of another thread must not pair the old version with it.
    std::atomic<bool> catalog_changing{false};

    // Group commit (P4, the OLTP store): a commit that changed rows only is
    // made without a consistency point; its session waits until one covers
    // it, made by one of the sessions waiting (the flusher) for all of them.
    // Readers read the last durable snapshot: a commit is seen by the others
    // once it is durable. A commit that changed the catalog is a consistency
    // point at once (the catalog published is never ahead of the snapshot
    // read).
    uint64_t& durable{host->durable};
    bool& flushing{host->flushing};
    // The branch's head at the last point (each branch's is set at every
    // point, whichever branch's session made it: set_durable()).
    SharedPtr<ISWMRStoreReadOnlySnapshot<P>> durable_view;
    std::chrono::microseconds& commit_delay{host->commit_delay};

    // The store's point made, covering the commits through `seq`: each open
    // branch's view is its head now (`heads`: taken before the point, else
    // now).
    void set_durable(uint64_t seq, std::vector<std::pair<std::shared_ptr<Shared>, SharedPtr<ISWMRStoreReadOnlySnapshot<P>>>> heads = {})
    {
        if (heads.empty()) heads = open_heads();
        durable = seq;
        for (auto& [b, h]: heads) b->durable_view = std::move(h);
    }
    std::vector<std::pair<std::shared_ptr<Shared>, SharedPtr<ISWMRStoreReadOnlySnapshot<P>>>> open_heads()
    {
        std::vector<std::pair<std::shared_ptr<Shared>, SharedPtr<ISWMRStoreReadOnlySnapshot<P>>>> r;
        for (auto& b: open_branches()) {
            if (b->removed || b->pinned) continue;
            auto h = b->open_head();
            r.emplace_back(std::move(b), std::move(h));
        }
        return r;
    }

    uint32_t next_temp{1};    // pg_temp_<n>: one per session


    ~Shared()
    {
        durable_view.reset();
    }
    std::atomic<uint32_t> since_pack{};    // statements since the store's history was packed (sessions of threads)

    // The published catalog (docs/msqld-parallelism-design.md, P2): an
    // immutable version, shared; a commit that changed the catalog publishes
    // the next. A session reads the version it took; a rollback goes back to
    // the published one (not to the store: P1 step 2b); a session whose
    // version is older takes the published one at its next statement outside
    // a transaction. `generation`: its number (Catalog::generation), set
    // after it is published (a session that sees it finds the version).
    std::atomic<std::shared_ptr<const Catalog>> catalog;
    std::atomic<uint64_t> generation{};
};

namespace {

// P3.2 (docs/msqld-parallelism-design.md): a thread's read contexts, one per
// OLTP store it reads (by the store's hub), and the head each opened last:
// the thread's sessions share it (a head is opened once, not per statement).
// The contexts are the thread's: made and closed on it (close_thread_reads(),
// or at the thread's end).
struct ThreadReader {
    std::weak_ptr<OLTPReaderHub> hub;
    const OLTPReaderHub* key{};
    SharedPtr<IOLTPReadContext<P>> ctx;
    // The head opened last of each branch the thread's sessions read (BR2:
    // a store of branches'; an OLTP store's: ""), the hub's published
    // sequence before its open, the thread's domain at the open (P3.4).
    struct Head {
        SharedPtr<ISWMRStoreReadOnlySnapshot<P>> snp;
        uint64_t sequence{};
        int domain{-1};
        OLTPPoint point{};   // the point snp reads (X2)
    };
    std::map<std::string, Head, std::less<>> heads;
};
// Each its own allocation, held by its user (A-R1: a head's open suspends
// the fiber; another session of the thread opening another store's reader
// grew the vector, and the first one's reference dangled: a null context).
thread_local std::vector<std::shared_ptr<ThreadReader>> thread_readers;

std::shared_ptr<ThreadReader> thread_reader(const std::shared_ptr<OLTPReaderHub>& hub)
{
    std::erase_if(thread_readers, [](const auto& r) { return r->hub.expired(); });
    for (auto& r: thread_readers) {
        if (r->key == hub.get()) return r;
    }
    // The thread's own cache and its domain's (P3.3): MEMORIA_SQL_READER_CACHE
    // and MEMORIA_SQL_DOMAIN_CACHE (bytes) override the defaults; a server's
    // budget sets them per store (the hub's, applied by the context).
    static const SWMRParams params = [] {
        uint64_t writer{}, domain{}, reader{};
        Storage::default_cache_bounds(writer, domain, reader);
        SWMRParams p;
        p.cache_size(reader);
        p.domain_cache_size(domain);
        return p;
    }();
    auto ctx = open_oltp_read_context(hub, params);
    thread_readers.push_back(std::make_shared<ThreadReader>(ThreadReader{hub, hub.get(), std::move(ctx), {}}));
    return thread_readers.back();
}

// The thread's snapshot of the published head (opened again when the store
// published a later one).
std::pair<SharedPtr<ISWMRStoreReadOnlySnapshot<P>>, OLTPPoint> thread_head(ThreadReader& r, const OLTPReaderHub& hub, std::string_view branch)
{
    // Reopened at a new commit, or when the thread was moved to another
    // domain (P3.4): the open takes that domain's cache.
    auto it = r.heads.find(branch);
    if (it == r.heads.end()) it = r.heads.emplace(std::string(branch), ThreadReader::Head{}).first;
    auto& h = it->second;
    const uint64_t published = hub.published_sequence();
    if (!h.snp || published != h.sequence || store::current_domain() != h.domain) {
        h.snp.reset();
        h.domain = store::current_domain();
        // A publish during the open: the next call opens again.
        auto snp = branch.empty() ? r.ctx->open() : r.ctx->open(U8StringView(branch.data(), branch.size()));
        // The open suspends: `h` is looked up again (another fiber of the
        // thread may have added a branch's).
        auto& h2 = r.heads[std::string(branch)];
        h2.snp = std::move(snp);
        h2.sequence = published;
        h2.domain = store::current_domain();
        h2.point = r.ctx->opened();
        return {h2.snp, h2.point};
    }
    return {h.snp, h.point};
}

// X2 (docs/sql-fts-extensions-design.md 8): a transaction's snapshot
// exported (pg_export_snapshot), alive while the transaction is; the
// process's, by its ID.
struct SnapshotExport {
    std::string id;
    const void* db{};                          // the branch's Shared: a database's identity
    std::shared_ptr<const Catalog> catalog;    // published with the view
    uint64_t commits{};                        // Shared::commits when the view was read
    std::string isolation;
    bool read_only{};
    // A memory store's: the master read, held (Shared::hold_branch) until
    // the export is gone.
    SnpSharedPtr<IMemorySnapshot<P>> view;
    ApiProfileSnapshotID<P> base{};
    std::function<void ()> end_hold;
    // The SWMR family's: the head on the exporter's thread (let go there,
    // at the export's end), its published point pinned for the others.
    SharedPtr<ISWMRStoreReadOnlySnapshot<P>> oview;
    std::thread::id thread;
    std::optional<OLTPPoint> point;
    std::shared_ptr<OLTPReaderHub::Slot> pin;

    ~SnapshotExport()
    {
        view = {};
        if (end_hold) end_hold();
    }
};

std::mutex exports_mutex;
std::map<std::string, std::shared_ptr<SnapshotExport>, std::less<>> exports_by_id;
std::atomic<uint32_t> exports_made{0};

}

void Storage::close_thread_reads() noexcept
{
    auto r = catch_as_error([&]{ thread_readers.clear(); });
    (void)r;
}

void Storage::release_thread_reads() noexcept
{
    auto r = catch_as_error([&]{
        const auto readers = thread_readers;   // a release may suspend; the list may change meanwhile
        for (auto& t: readers) {
            auto hub = t->hub.lock();
            // A server's bounds for the store applied, the reads reported
            // (docs/msqld-cache-budget-design.md): a thread that opens no new
            // head (no commits) does it here, its idle call.
            if (hub) t->ctx->apply_cache_bounds();
            bool dropped = false;
            for (auto it = t->heads.begin(); it != t->heads.end();) {
                if (!hub || hub->published_sequence() != it->second.sequence) {
                    it = t->heads.erase(it);
                    dropped = true;
                }
                else {
                    ++it;
                }
            }
            if (dropped) t->ctx->release();
        }
    });
    (void)r;
}

struct Storage::Impl {
    Storage* self{};   // its storage (G10: a derived index's keys are computed over it)
    // CL3 (docs/msqld-cluster-design.md): the session of the cluster's system
    // database (none: roles in this catalog); its writes in the transaction
    // and their count at each savepoint (by name: a ROLLBACK TO past one is
    // refused); the commit's two-phase decision to record (a consistency
    // point then).
    std::unique_ptr<Storage> cl;
    uint64_t cl_writes{};
    std::vector<std::pair<std::string, uint64_t>> cl_sps;
    UUID cl_mark;
    uint64_t db_writes{};   // the transaction's writes of this database's store (write_on's)
    bool tp_prepared{};   // CL3: the cluster's writer prepared in two phases (its keys given before)
    // G7: the role the objects made are owned by (the current user's; 0 the
    // bootstrap superuser).
    uint64_t creator{};
    static bool owned_kind(std::string_view k) noexcept
    {
        return k == "table" || k == "view" || k == "sequence" || k == "function" || k == "type" || k == "schema" || k == "collation"
            || k == "tsdict" || k == "tsconfig";   // FTS3 (parsers and templates have no owner)
    }
    explicit Impl(std::shared_ptr<Shared> s): sh(std::move(s)) { sh->sessions++; sh->branch_sessions++; }
    ~Impl()
    {
        drop_exports();
        check_head_thread();
        sh->sessions--;
        sh->branch_sessions--;
        // A transaction left open: its writer rolled back, its snapshots released.
        if (open()) drop_branch();
        release_writer();
        // The session store's handles before the store (its TempSchema may go first).
        heaps.clear();
        clustereds.clear();
        index_ctrs.clear();
        read_before.ctrs.clear();
        read_before.tviews.clear();
        tdrop(true);
    }
    // The session's interrupt (Database::interrupt()): a wait for the writer
    // ends with 57014 at its request.
    Interrupt* interrupt{};

    // The branch this session writes (the main one), held or not.
    static constexpr std::string_view the_branch = "main";
    bool holds_writer{};
    // lock_timeout: how long a write waits for the branch (0: no limit);
    // statement_timeout bounds it too (its own error, 57014).
    std::chrono::milliseconds lock_timeout{0};
    std::chrono::milliseconds stmt_timeout{0};
    // The session waits for the writer, and stops (pg_stat_activity's
    // wait_event Lock; CC2: the waits-for graph).
    Storage::WaitHooks hooks;

    // The wait's end: its deadline and the error at it.
    std::chrono::milliseconds wait_bound() const
    {
        if (stmt_timeout.count() > 0 && (lock_timeout.count() == 0 || stmt_timeout <= lock_timeout)) return stmt_timeout;
        return lock_timeout;
    }
    Unexpected wait_timed_out() const
    {
        if (stmt_timeout.count() > 0 && (lock_timeout.count() == 0 || stmt_timeout <= lock_timeout)) {
            return sql_error("57014", "canceling statement due to statement timeout");
        }
        return lock_timed_out();
    }
    // CC2 (docs/msqld-concurrency-design.md): a wait for the branch's writer
    // as the session's registry sees it: an edge to the holder, kept as
    // the holder changes; the cycle through it looked for once
    // deadlock_timeout has passed, again after a change of holder. The
    // hooks run with the writer's lock released.
    struct WriterWait {
        Impl& m;
        const void* holder{};
        bool on{};
        bool checked{};
        std::chrono::steady_clock::time_point since{};
        explicit WriterWait(Impl& i): m(i) {}
        ~WriterWait()
        {
            if (on && m.hooks.waiting) m.hooks.waiting(false, nullptr);
        }
        template <typename Lock>
        void note(Lock& lk, const void* h)
        {
            if (on && h == holder) return;
            on = true;
            holder = h;
            checked = false;
            since = std::chrono::steady_clock::now();
            if (m.hooks.waiting) {
                lk.unlock();
                m.hooks.waiting(true, h);
                lk.lock();
            }
        }
        // 40P01's DETAIL when the wait closes a cycle; empty: none (yet).
        template <typename Lock>
        std::string cycle(Lock& lk)
        {
            if (checked || !m.hooks.deadlock) return {};
            const auto after = m.hooks.deadlock_after ? m.hooks.deadlock_after() : std::chrono::milliseconds(1000);
            if (std::chrono::steady_clock::now() - since < after) return {};
            checked = true;
            lk.unlock();
            auto c = m.hooks.deadlock();
            lk.lock();
            return c;
        }
    };
    static Unexpected deadlock_detected(const std::string& cycle)
    {
        return sql_error_detail_hint("40P01", "deadlock detected", cycle, "See server log for query details.");
    }

    // The branch's writer taken: at once when free; else waited for, as
    // PostgreSQL's lock waits (lock_timeout: 55P03). A writer that is a
    // session of this thread can not end while this one waits: 40P01 at once
    // (sessions of one thread, interleaved by their program).
    Expected<void> acquire_writer()
    {
        if (holds_writer) return {};
        // CC1: the SWMR store's consistency point takes the store's writer:
        // a writer does not begin while commits wait for one (they would
        // wait for its transaction's end, a COMMIT for another session's).
        // Checked again once the writer is this session's: a commit made
        // while it waited is not durable yet.
        if (sh->swmr) {
            for (;;) {
                if (sh->durable < sh->commits) {
                    LOGOS_TRY_VOID(wait_durable(sh->commits));
                }
                LOGOS_TRY_VOID(acquire_writer_once());
                if (sh->durable >= sh->commits) return {};
                release_writer();
            }
        }
        return acquire_writer_once();
    }

    Expected<void> acquire_writer_once()
    {
        if (MMA_UNLIKELY(!on_home())) return remote_write_error();
        // A statement cancelled before it writes does not start writing: a
        // cancel (a server's stop among them) asked while it was on its way
        // here, the writer free, ended nothing (msqld: the waiting INSERT
        // written after the stop rolled back the transaction it waited for).
        if (interrupt && interrupt->requested()) [[unlikely]] {
            interrupt->clear();   // consumed: the next statement runs
            return sql_error("57014", "canceling statement due to user request");
        }
        if (sh->fiber_waits) return acquire_writer_fiber();
        const void* tag = hooks.tag ? hooks.tag() : nullptr;
        std::unique_lock lk(sh->writer_mutex);
        auto free = [&] {
            auto it = sh->writers.find(the_branch);
            return it == sh->writers.end() || !it->second.owner;
        };
        if (!free()) {
            if (sh->writers.find(the_branch)->second.thread == std::this_thread::get_id()) {
                return sql_error_detail("40P01", "deadlock detected",
                    "Another session of this thread holds the branch's writer (one writer at a time); "
                    "this session would wait for it forever.");
            }
            const auto bound = wait_bound();
            const auto deadline = std::chrono::steady_clock::now() + bound;
            WriterWait waiting(*this);
            while (!free()) {
                waiting.note(lk, sh->writers.find(the_branch)->second.tag);
                if (free()) break;
                if (interrupt && interrupt->requested()) {
                    interrupt->clear();   // consumed: the next statement runs
                    return sql_error("57014", "canceling statement due to user request");
                }
                if (auto c = waiting.cycle(lk); !c.empty()) return deadlock_detected(c);
                if (free()) break;
                auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(10);
                if (bound.count() > 0 && deadline < until) until = deadline;
                sh->writer_freed.wait_until(lk, until);
                if (!free() && bound.count() > 0 && std::chrono::steady_clock::now() >= deadline) {
                    return wait_timed_out();
                }
            }
        }
        auto& w = sh->writers[std::string(the_branch)];
        w.owner = this;
        w.tag = tag;
        sh->writer_tag.store(tag, std::memory_order_relaxed);
        w.thread = std::this_thread::get_id();
        holds_writer = true;
        return {};
    }

    static Unexpected lock_timed_out()
    {
        return sql_error_detail("55P03", "canceling statement due to lock timeout",
                                "Another session's transaction writes the branch (one writer at a time).");
    }

    Expected<void> acquire_writer_fiber()
    {
        // The wait lets the thread's other statements run (the writer's
        // among them); declared first, ended after the lock below.
        std::optional<StackSuspend> suspend;
        const void* tag = hooks.tag ? hooks.tag() : nullptr;
        std::unique_lock lk(sh->fiber_mutex);
        auto& w = sh->writers[std::string(the_branch)];
        if (w.owner) {
            if (w.fiber == fibers::this_fiber::get_id()) {
                return sql_error_detail("40P01", "deadlock detected",
                    "Another session of this fiber holds the branch's writer (one writer at a time); "
                    "this session would wait for it forever.");
            }
            lk.unlock();
            suspend.emplace();
            lk.lock();
            const auto bound = wait_bound();
            const auto deadline = std::chrono::steady_clock::now() + bound;
            WriterWait waiting(*this);
            sh->writer_waiters++;
            struct Leave {
                uint32_t& n;
                ~Leave() { n--; }
            } leave{sh->writer_waiters};
            while (w.owner) {
                waiting.note(lk, w.tag);
                if (!w.owner) break;
                if (interrupt && interrupt->requested()) {
                    interrupt->clear();   // consumed: the next statement runs
                    return sql_error("57014", "canceling statement due to user request");
                }
                if (auto c = waiting.cycle(lk); !c.empty()) return deadlock_detected(c);
                if (!w.owner) break;
                auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(10);
                if (bound.count() > 0 && deadline < until) until = deadline;
                sh->fiber_cv.wait_until(lk, until);
                if (w.owner && bound.count() > 0 && std::chrono::steady_clock::now() >= deadline) {
                    return wait_timed_out();
                }
            }
        }
        w.owner = this;
        w.tag = tag;
        sh->writer_tag.store(tag, std::memory_order_relaxed);
        w.fiber = fibers::this_fiber::get_id();
        holds_writer = true;
        return {};
    }

    // CC8: a memory store's image holds no branch being written (store()
    // refuses an active snapshot): its save waits, as a fiber, until no
    // session holds or waits for a writer, as long as a writer is waited for.
    Expected<void> wait_no_writers()
    {
        auto busy = [&] {
            if (sh->writer_waiters > 0) return true;
            for (const auto& [branch, w]: sh->writers) {
                if (w.owner && w.owner != this) return true;
            }
            return false;
        };
        std::unique_lock lk(sh->fiber_mutex);
        if (!busy()) return {};
        lk.unlock();
        StackSuspend suspend;   // the writers' statements run meanwhile
        lk.lock();
        const auto bound = wait_bound();
        const auto deadline = std::chrono::steady_clock::now() + bound;
        while (busy()) {
            if (interrupt && interrupt->requested()) {
                interrupt->clear();
                return sql_error("57014", "canceling statement due to user request");
            }
            auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(10);
            if (bound.count() > 0 && deadline < until) until = deadline;
            sh->fiber_cv.wait_until(lk, until);
            if (busy() && bound.count() > 0 && std::chrono::steady_clock::now() >= deadline) return wait_timed_out();
        }
        return {};
    }

    bool branch_busy()
    {
        auto it = sh->writers.find(the_branch);
        return (it != sh->writers.end() && it->second.owner) || sh->writer_waiters > 0;
    }

    // The OLTP store's head made durable: a consistency point (flush), the
    // commits it covers counted, the head read as the readers' snapshot.
    Expected<void> make_durable()
    {
        const uint64_t target = sh->commits;
        std::vector<std::pair<std::shared_ptr<Shared>, SharedPtr<ISWMRStoreReadOnlySnapshot<P>>>> heads;
        auto r = catch_as_error([&]{
            heads = sh->open_heads();
            sh->flush_store();
        });
        if (r) {
            if (target > sh->durable) {
                sh->set_durable(target, std::move(heads));
            }
        }
        std::lock_guard lk(sh->fiber_mutex);
        sh->fiber_cv.notify_all();
        return r;
    }

    // Group commit: the session's commit `seq` waited for until durable.
    Expected<void> wait_durable(uint64_t seq)
    {
        if (sh->durable >= seq) return {};
        StackSuspend suspend;   // the others' statements run, their commits join
        while (sh->durable < seq) {
            if (!sh->flushing) {
                sh->flushing = true;
                // The other sessions' commits join this consistency point:
                // the flusher sleeps (the reactor takes their statements)
                // while commits keep coming, at most commit_delay, until
                // none came for a tenth of it. Alone, it flushes at once.
                if (sh->sessions > 1) {
                    using clock = std::chrono::steady_clock;
                    const auto start = clock::now();
                    auto last = start;
                    uint64_t seen = sh->commits;
                    while (clock::now() - start < sh->commit_delay) {
                        fibers::this_fiber::sleep_for(std::chrono::microseconds(50));
                        if (sh->commits != seen || branch_busy()) {
                            seen = sh->commits;
                            last = clock::now();
                        }
                        else if (clock::now() - last > sh->commit_delay / 10) break;
                    }
                }
                auto r = make_durable();
                sh->flushing = false;
                if (!r) {
                    std::lock_guard lk(sh->fiber_mutex);
                    sh->fiber_cv.notify_all();
                    return sql_error("58030", std::format("could not make the commit durable: {}", to_string(r.error())));
                }
                continue;
            }
            std::unique_lock lk(sh->fiber_mutex);
            if (sh->durable < seq && sh->flushing) sh->fiber_cv.wait_for(lk, std::chrono::milliseconds(10));
        }
        return {};
    }

    void release_writer() noexcept
    {
        if (!holds_writer) return;
        sh->writer_tag.store(nullptr, std::memory_order_relaxed);
        if (sh->fiber_waits) {
            {
                std::lock_guard lk(sh->fiber_mutex);
                if (auto it = sh->writers.find(the_branch); it != sh->writers.end() && it->second.owner == this) {
                    it->second = {};
                }
            }
            holds_writer = false;
            sh->fiber_cv.notify_all();
            return;
        }
        {
            std::lock_guard lk(sh->writer_mutex);
            if (auto it = sh->writers.find(the_branch); it != sh->writers.end() && it->second.owner == this) {
                it->second = {};
            }
        }
        holds_writer = false;
        sh->writer_freed.notify_all();
    }

    std::shared_ptr<Shared> sh;
    IMemoryStorePtr<P>& store{sh->store};

    // P3.2: a session of another thread than the store's reads the
    // published heads through the thread's read context; it does not write.
    bool on_home() const noexcept {
        return !sh->hub || std::this_thread::get_id() == sh->home;
    }
    [[gnu::cold]] static Expected<void> remote_write_error()
    {
        return sql_error("0A000", "a statement that writes runs on the database's own thread "
                                  "(a session of another thread reads only: docs/msqld-parallelism-design.md, P3.2)");
    }

    // The head refresh() took with the catalog version it goes with.
    SharedPtr<ISWMRStoreReadOnlySnapshot<P>> pending_head;
    // X2: the published points pending_head and oview read (none: a home
    // view that is not one, a memory store).
    std::optional<OLTPPoint> pending_point, oview_point;
    // The point a home thread's snapshot reads: the published one, if it is.
    std::optional<OLTPPoint> home_point(const SharedPtr<ISWMRStoreReadOnlySnapshot<P>>& v) const
    {
        if (!sh->hub || !v) return std::nullopt;
        OLTPReaderHub::Head h;
        if (const auto b = sh->read_branch(); b.empty()) h = sh->hub->head();
        else if (auto x = sh->hub->head(b)) h = x->first;
        else return std::nullopt;
        if (h.sequence == v->sequence_id()) return OLTPPoint{h.sequence, h.superblock_pos, h.file_size};
        // A store of branches keeps every commit (its history), each with its
        // superblock: one durable (at or before the published point; its
        // flush is a point of its own after the commit) is opened there.
        if (swmr_durable(v, h)) return OLTPPoint{v->sequence_id(), v->superblock_position(), h.file_size};
        return std::nullopt;
    }
    bool swmr_durable(const SharedPtr<ISWMRStoreReadOnlySnapshot<P>>& v, const OLTPReaderHub::Head& h) const
    {
        return sh->swmr && v->superblock_position() && v->sequence_id() <= h.sequence;
    }
    // The thread the session's heads (pending_head, oview) were taken on: a
    // thread's read context's, they are let go on it (its fiber primitives,
    // P-R2); one let go on another thread is a server's error.
    std::thread::id head_thread{};
    void check_head_thread() const noexcept
    {
        if (sh->hub && (pending_head || oview) && head_thread != std::this_thread::get_id()) {
            std::fprintf(stderr, "memoria::sql: a session's snapshot let go on another thread than the one that read it "
                                 "(Database::release_view before its statements move)\n");
            std::abort();
        }
    }

    // A version of the catalog and a head that go together: the head is
    // read between two reads of the published version, none of them while
    // a commit that changed the catalog is being published.
    // A thread's reads not opened (X-R7: a file not opened at the process's
    // limit of descriptors threw from a session's fiber and the server
    // terminated): the statement's error, PostgreSQL's 53000 for EMFILE.
    static Error reads_not_opened(const Error& e)
    {
        const std::string why = to_string(e);
        const bool limit = why.find("Too many open files") != std::string::npos;
        return std::move(sql_error_fields(limit ? "53000" : "58030", "could not open the database's file for this thread's reads",
                                          why, limit ? "Raise the server's limit of open files (ulimit -n)." : "", "").error());
    }

    Expected<std::shared_ptr<const Catalog>> remote_pair()
    {
        for (;;) {
            // A catalog's commit in progress (its flush among it): the thread's
            // other sessions run meanwhile (P-R1: the wait spun the thread,
            // every session of it stalled for the writer's fdatasync).
            while (sh->catalog_changing.load(std::memory_order_seq_cst)) {
                StackSuspend suspend;
                fibers::this_fiber::yield();
                std::this_thread::yield();
            }
            // Taken after the wait: another statement of the thread may have
            // changed the thread's readers meanwhile.
            auto rr = catch_as_error([&]{ return thread_reader(sh->hub); });
            if (!rr) return std::unexpected(reads_not_opened(rr.error()));
            auto r = std::move(*rr);
            auto c = sh->catalog.load();
            auto hh = catch_as_error([&]{ return thread_head(*r, *sh->hub, sh->read_branch()); });
            if (!hh) return std::unexpected(reads_not_opened(hh.error()));
            auto h = std::move(hh->first);
            if (!sh->catalog_changing.load(std::memory_order_seq_cst) && sh->catalog.load() == c) {
                check_head_thread();
                pending_point = hh->second;
                pending_head = std::move(h);
                head_thread = std::this_thread::get_id();
                return c;
            }
        }
    }
    // The open transaction's writer: an interactive transaction spans
    // statements, so the internal writer handle, not write()
    // (docs/write-transactions.md).
    SnpSharedPtr<IMemoryWritableSnapshot<P>> snp;
    // A statement's or a transaction's committed snapshot while it has not
    // written (P0.1, docs/msqld-parallelism-design.md): its containers are
    // found there; the writer (snp) is begun from it at the first write.
    SnpSharedPtr<IMemorySnapshot<P>> view;
    // The OLTP store's: its writer and the head's snapshot read.
    SharedPtr<ISWMRStoreWritableSnapshot<P>> owriter;
    SharedPtr<ISWMRStoreReadOnlySnapshot<P>> oview;
    uint64_t view_commits{};   // Shared::commits when the view was read
    // The commits the OLTP writer began on (Shared::commits then): the head,
    // its last commits maybe not durable yet (a commit of rows lets the
    // writer go before its group's flush).
    uint64_t writer_seen{};
    // A transaction ended without its commit sees what its writer saw
    // published before its end returns: a 23505 met on another session's
    // commit, its rollback, then a read missed the row (the read's head is
    // the durable one). PostgreSQL's: the waiter goes on after the commit.
    Expected<void> see_durable()
    {
        const uint64_t seen = std::exchange(writer_seen, 0);
        if (!sh->oltp || seen <= sh->durable) return {};
        return wait_durable(seen);
    }
    // The SWMR family's store (oltp or swmr): a writer and a head's view.
    bool is_oltp() const noexcept { return sh->oltp || sh->swmr; }
    // What the containers are found on: the writer, else the view.
    SnpSharedPtr<IROStoreSnapshotCtrOps<P>> reader() const
    {
        if (snp) return memoria_static_pointer_cast<IROStoreSnapshotCtrOps<P>>(snp);
        if (owriter) return memoria_static_pointer_cast<IROStoreSnapshotCtrOps<P>>(owriter);
        if (oview) return memoria_static_pointer_cast<IROStoreSnapshotCtrOps<P>>(oview);
        return memoria_static_pointer_cast<IROStoreSnapshotCtrOps<P>>(view);
    }
    // What the containers are made and dropped on: the writer.
    SnpSharedPtr<IROStoreWritableSnapshotCtrOps<P>> wsnp() const
    {
        if (snp) return memoria_static_pointer_cast<IROStoreWritableSnapshotCtrOps<P>>(snp);
        return memoria_static_pointer_cast<IROStoreWritableSnapshotCtrOps<P>>(owriter);
    }
    bool writing() const noexcept { return snp || owriter; }
    bool open() const noexcept { return snp || view || owriter || oview; }
    // A container's blocks: the snapshot read's (the OLTP store's writer is
    // not inspected: its committed head is).
    InspectCursorPtr<InspectBlockInfo<P>> inspect_blocks(const CtrID& c, bool tmp = false)
    {
        if (tmp) {
            // The session store's last commit.
            auto* s = ts();
            auto ro = s->view ? s->view : s->store->open();
            return ro->inspect_blocks(Optional<CtrID>{c});
        }
        if (is_oltp()) {
            auto ro = oview ? oview : sh->open_head();
            return ro->inspect_blocks(Optional<CtrID>{c});
        }
        IMemorySnapshot<P>* sn = snp ? static_cast<IMemorySnapshot<P>*>(snp.get()) : view.get();
        return sn->inspect_blocks(Optional<CtrID>{c});
    }
    // A heap's handle on the transaction's snapshot and its next RID there
    // (0: not asked yet): the RIDs are the store's, not the catalog's (P1).
    struct HeapRef {
        CtrSharedPtr<ICtrApi<Heap, P>> ctr;
        int64_t next{};
    };
    std::unordered_map<uint64_t, HeapRef> heaps;
    std::unordered_map<uint64_t, CtrSharedPtr<ICtrApi<Clustered, P>>> clustereds;
    CtrSharedPtr<ICtrApi<Objects, P>> objects;
    CtrSharedPtr<ICtrApi<Names, P>> names;
    CtrSharedPtr<ICtrApi<Depends, P>> depends;

    // The catalog the session reads: a published version (P2), or the
    // transaction's draft once it changed the catalog: the version's maps
    // copied, its tables shared until one is changed (wtable).
    std::shared_ptr<const Catalog> cat_ = std::make_shared<const Catalog>();
    std::shared_ptr<Catalog> draft_;
    // The published version taken (SS-2): cat_ is it with the session's
    // temporary part, or it.
    std::shared_ptr<const Catalog> pub_ = cat_;
    const Catalog& cat() const noexcept { return draft_ ? *draft_ : *cat_; }
    Catalog& wcat()
    {
        if (!draft_) draft_ = std::make_shared<Catalog>(*cat_);
        catalog_touched = true;
        catalog_writes++;
        return *draft_;
    }
    uint64_t catalog_writes{};   // DDL's changes of the draft (F4: an OLTP savepoint's check)
    // P1e: what a partition's table made again keeps of the one before: its
    // object, containers, indexes' keys, triggers, foreign keys, policies.
    static void keep_partition_state(Table& nt, const Table& old)
    {
        keep_col_order(nt, old);   // E4
        nt.name = old.name;
        nt.schema = old.schema;
        nt.oid = old.oid;
        nt.sql = old.sql;
        nt.ctr = old.ctr;
        nt.large = old.large;
        nt.cluster = -1;
        nt.size_hint = old.size_hint;
        // Its constraint keys (P1c2b: its SQL's, named): one of the old's name
        // keeps its container (and its links: keep_keytree), else one of its
        // columns; its unique indexes' keys the old's.
        for (auto& u: nt.uniques) {
            if (u.index) continue;
            const UniqueKey* same = nullptr;
            for (const auto& x: old.uniques) {
                if (!x.index && x.name == u.name) same = &x;
            }
            for (const auto& x: old.uniques) {
                if (!same && !x.index && x.cols == u.cols && x.primary == u.primary) same = &x;
            }
            if (same && same->cols == u.cols) u.ctr = same->ctr;
        }
        for (const auto& x: old.uniques) {
            if (x.index) nt.uniques.push_back(x);
        }
        nt.fkeys = old.fkeys;
        nt.triggers = old.triggers;
        nt.policies = old.policies;
        nt.rls = old.rls;
        nt.rls_force = old.rls_force;
    }
    // The draft's table under `key`, its own (copied when the version's).
    std::shared_ptr<Table> wtable(std::string_view key)
    {
        auto& c = wcat();
        auto it = c.tables.find(key);
        if (it == c.tables.end()) return {};
        if (std::ranges::any_of(cat_->tables, [&](const auto& kv) { return kv.second == it->second; })) {
            it->second = std::make_shared<Table>(*it->second);
        }
        return it->second;
    }
    // The table's large-value table as the session's catalog has it: a
    // plan's Table may be the version's, made before the statement's first
    // large value.
    uint64_t large_of(const Table& t) const
    {
        // Without a draft the plan's table is the version's (a plan is bound
        // again on a version's change): no lookup on the read path.
        if (t.large || !draft_) return t.large;
        if (auto it = draft_->tables.find(rel_key(t.schema, t.name)); it != draft_->tables.end() && it->second->oid == t.oid) {
            return it->second->large;
        }
        return 0;
    }
    std::map<std::string, std::shared_ptr<const External>, std::less<>>& externals{sh->externals};
    std::mutex& key_mutex{sh->key_mutex};
    std::map<std::tuple<uint64_t, char, std::string>, uint32_t>& key_oids{sh->key_oids};
    std::unordered_map<uint32_t, uint8_t>& key_of{sh->key_of};

    // The session's version when its catalog was the published one, and
    // the published one's number.
    uint64_t committed_version{};
    uint64_t seen_generation{};
    // The transaction block wrote (a statement that may change the store).
    bool txn_wrote{};
    // P1c2a: Storage::reparent's redefine or rebuild: an index's columns by name.
    bool cols_by_name{};
    // The transaction read or wrote a temporary object (PostgreSQL's
    // XACT_FLAGS_ACCESSEDTEMPNAMESPACE: PREPARE TRANSACTION refuses it).
    bool temp_touched{};
    // The master the transaction branched from (another session's commit
    // may have replaced it, and dropped it).
    ApiProfileSnapshotID<P> base{};
    // A change of the catalog that does not bump the version (a table's
    // large-value table made at its first large value).
    bool catalog_touched{};

    // lock_timeout and statement_timeout now (a statement that reads has
    // not been given them: nextval's wait for the writer).
    void timeouts_from_settings()
    {
        if (!settings) return;
        auto get = [&](const char* k) {
            auto it = settings->find(k);
            return it == settings->end() ? std::chrono::milliseconds(0) : timeout_of(it->second);
        };
        lock_timeout = get("lock_timeout");
        stmt_timeout = get("statement_timeout");
    }

    // ---- sequences (docs/sql-sequences-design.md, section 2)

    // Some view of the catalog calls nextval or setval (by its text): its
    // reads write. Cached per catalog.
    const Catalog* views_seq_cat{};
    std::shared_ptr<const Catalog> views_seq_keep;   // views_seq_cat alive (its address not reused)
    bool views_seq{};

    // The session's memory of what its nextval gave (currval, lastval; S3).
    std::unordered_map<uint64_t, int64_t> currvals;
    std::optional<std::pair<uint64_t, int64_t>> last_seq;

    // A state's row in its heap (the snapshot's): last_value (8 bytes, the
    // machine's order), is_called.
    static constexpr uint64_t SeqRid = 1;
    static std::array<uint8_t, 9> seq_row(int64_t last, bool called) noexcept
    {
        std::array<uint8_t, 9> b{};
        std::memcpy(b.data(), &last, 8);
        b[8] = called ? 1 : 0;
        return b;
    }
    // The transaction's cache of states (by sequence RID): read from their
    // rows once, written back before the commit and a SAVEPOINT's mark,
    // dropped at the transaction's end and a rollback to a savepoint.
    struct SeqCached {
        uint64_t ctr{};
        int64_t last{};
        bool called{};
        bool changed{};
    };
    std::unordered_map<uint64_t, SeqCached> seq_cache;
    // The catalog version whose keys assign_keys gave OIDs (S-R10).
    uint64_t keys_version{UINT64_MAX};
    bool seq_changed{};   // a state changed in the transaction: it commits

    Expected<SeqCached*> seq_cached(const Sequence& q)
    {
        if (auto it = seq_cache.find(q.oid); it != seq_cache.end()) return &it->second;
        LOGOS_TRY(auto row, seq_read(q));
        return &seq_cache.emplace(q.oid, SeqCached{q.ctr, row.first, row.second, false}).first->second;
    }
    // The state's row in the snapshot the statement reads (the writer's
    // branch when it writes).
    Expected<std::pair<int64_t, bool>> seq_read(const Sequence& q)
    {
        LOGOS_TRY(auto* h, heap(q.ctr));
        int64_t last = q.start;
        bool called = false;
        LOGOS_TRY(bool found, catch_as_error([&]{
            return h->read(SeqRid, [&](auto row) {
                if (row.size() < 9) return;
                std::memcpy(&last, row.data(), 8);
                called = row[8] != 0;
            });
        }));
        if (!found) return make_error(ErrorCode::CORRUPT_DATA, "sequence {}: no state row", q.name);
        return std::pair{last, called};
    }
    // The changed states to their rows (the writer's branch).
    Expected<void> seq_flush()
    {
        for (auto& [rid, c]: seq_cache) {
            if (!c.changed) continue;
            const auto row = seq_row(c.last, c.called);
            if (temp_id(c.ctr)) {
                LOGOS_TRY_VOID(twriter());   // a temporary sequence's (SS-2)
            }
            LOGOS_TRY(auto* h, heap(c.ctr));
            LOGOS_TRY(bool there, catch_as_error([&]{
                return h->update(SeqRid, Span<const uint8_t>(row.data(), row.size()));
            }));
            if (!there) return make_error(ErrorCode::CORRUPT_DATA, "sequence {}: no state row", rid);
            c.changed = false;
        }
        return {};
    }
    void seq_drop_cache() noexcept
    {
        seq_cache.clear();
        seq_changed = false;
    }

    // A sequence's object's `owner`: [table, attnum], [table, attnum, 1] for
    // an identity's (SQ3), none.
    static std::vector<uint64_t> owner_of(const Sequence& q)
    {
        if (!q.owner) return {};
        if (q.identity) return {q.owner, uint64_t(q.owner_col), 1};
        return {q.owner, uint64_t(q.owner_col)};
    }

    // A sequence's column default (its table's in the draft catalog).
    void seq_default_set(const Sequence& q, uint64_t toid, int16_t attnum)
    {
        for (auto& [tk, t]: wcat().tables) {
            if (t->oid != toid) continue;
            for (size_t i = 0; i < t->cols.size(); i++) {
                if (attnum_of(*t, i) != attnum) continue;
                auto nt = std::make_shared<Table>(*t);   // a published version is not changed
                std::string schema;
                for (const auto& [n, o]: wcat().schemas) {
                    if (o == q.schema) schema = n;
                }
                // Qualified but in public or the session's temporary schema
                // (PostgreSQL's regclass output, the default search path).
                const bool bare = schema.empty() || schema == "public" || Storage::is_temp_schema(schema);
                nt->cols[i].default_ = nextval_default(bare ? sql_ident(q.name) : sql_ident(schema) + "." + sql_ident(q.name));
                t = std::move(nt);
                return;
            }
        }
    }
    // The session's catalog published: the next version.
    void keep_committed(uint64_t version)
    {
        if (!draft_) draft_ = std::make_shared<Catalog>(*cat_);
        // The database's thread publishes the versions: none between.
        draft_->generation = sh->generation.load() + 1;
        seen_generation = draft_->generation;
        // The session's temporary part kept by the session, not published (SS-2).
        std::shared_ptr<const Catalog> pub = draft_;
        if (auto* s = ts()) {
            s->committed = temp_part(*draft_);
            if (s->committed) {
                auto c = std::make_shared<Catalog>(*draft_);
                strip_temp(*c);
                pub = std::move(c);
            }
        }
        cat_ = std::move(draft_);
        pub_ = pub;
        sh->catalog.store(std::move(pub));
        sh->generation.store(seen_generation);
        committed_version = version;
        catalog_touched = false;
    }

    bool catalog_changed(uint64_t version) const { return catalog_touched || version != committed_version; }
    // CL3: the version bumped for the cluster's roles (plans bound again),
    // this catalog's state of change as it was.
    void bump(uint64_t& version) noexcept
    {
        const bool same = !catalog_changed(version);
        version++;
        if (same) committed_version = version;
    }

    // A commit that changed the session's temporary relations only (SS-2):
    // its catalog kept by the session, the published version as it was.
    void keep_temp(uint64_t version)
    {
        if (!draft_) return;
        if (auto* s = ts()) s->committed = temp_part(*draft_);
        cat_ = std::move(draft_);
        committed_version = version;
        catalog_touched = false;
    }

    // The published version taken (a rollback, a refresh).
    void restore_committed()
    {
        draft_.reset();
        pub_ = sh->catalog.load();
        cat_ = with_temp(pub_);
        seen_generation = pub_ ? pub_->generation : 0;
        catalog_touched = false;
    }

    // The session's search path (SET search_path): PostgreSQL's default; as
    // it was when the transaction began and at its savepoints.
    std::vector<std::string> path{"$user", "public"};
    std::shared_ptr<TempSchema> temp;   // the session's temporary schema
    // SS6d: the session's results stores, by thread (a server runs its
    // statements on two); before the temporary schema goes, as its tables.
    std::map<std::thread::id, std::unique_ptr<ResultsStore>> results;
    // T-R3: the failed ones, by thread, until nothing of them is alive
    // (closed on their thread, as the others).
    std::multimap<std::thread::id, std::unique_ptr<ResultsStore>> retired;

    void prune_retired() noexcept
    {
        auto [b, e] = retired.equal_range(std::this_thread::get_id());
        for (auto it = b; it != e;) {
            if (it->second->alive || it->second->spills) ++it;
            else it = retired.erase(it);
        }
    }

    // ---- the session's store (docs/session-store-design.md, SS-1, SS-2)

    SessionStore* ts() const noexcept { return temp ? temp->store.get() : nullptr; }

    // temp_buffers (PostgreSQL's, in 8kB blocks): the session's stores' cache
    // (8MB by default, at least 1MB).
    uint64_t temp_cache() const
    {
        uint64_t cache = uint64_t(8) << 20;
        if (settings) {
            if (auto it = settings->find("temp_buffers"); it != settings->end()) {
                if (auto b = setting_integer("temp_buffers", it->second); b && *b > 0) cache = uint64_t(*b) * 8192;
            }
        }
        return std::max<uint64_t>(cache, uint64_t(1) << 20);
    }

    // The results store of this thread (SS6d, SS7), made when it has none.
    // One whose writer failed (T-R3: a full disk) is retired: what of it is
    // alive keeps it until it ends, and a new one is made.
    // The files a crashed process left in `dir`: removed once a process, at
    // its first session store or results store there (T-R8: a process that
    // only spilled did not remove them).
    static void sweep_once(const std::string& dir)
    {
        static std::mutex m;
        static std::set<std::string> cleaned;
        std::lock_guard lk(m);
        if (cleaned.insert(dir).second) (void)Storage::remove_dead_session_files(dir);
    }

    Expected<ResultsStore*> results_store()
    {
        prune_retired();
        if (auto it = results.find(std::this_thread::get_id()); it != results.end()) {
            if (!it->second->writer || !it->second->writer->is_failed()) return it->second.get();
            retired.emplace(it->first, std::move(it->second));
            results.erase(it);
            prune_retired();
        }
        auto s = std::make_unique<ResultsStore>();
        const std::string dir = session_dir();
        sweep_once(dir);
        static std::atomic<uint64_t> files{0};
        s->path = std::format("{}/{}{}-{}.results.mma", dir, SessionFilePrefix, ::getpid(), files++);
        s->thread = std::this_thread::get_id();
        if (::access(dir.c_str(), W_OK | X_OK) != 0) {
            // X-R1, SS6: where, and what decides it.
            const int err = errno;
            return sql_error_detail_hint(err == ENOSPC || err == EDQUOT ? "53100" : "58030",
                                         std::format("could not create the session's store in \"{}\": {}", dir, std::strerror(err)),
                                         "The spills of operators past work_mem, the rows a cursor keeps for going back or past its transaction, and a query's rows read later are kept there.",
                                         "msqld's --temp-dir names its directory, else TMPDIR (/tmp when unset).");
        }
        const uint64_t cache = temp_cache();
        LOGOS_TRY_VOID(catch_as_error([&]{
            SWMRParams params(4);
            params.cache_size(cache);
            params.no_sync();   // nothing of it is durable (SS-L5)
            s->store = create_oltp_store(U8String(s->path), params);
            s->store->set_async(false);
            s->writer = store::internal::begin(*s->store);
        }));
        auto* made = s.get();
        results.emplace(std::this_thread::get_id(), std::move(s));   // none on an error (the sums read every entry)
        return made;
    }

    // The session's store, made when it has none (its first temporary relation).
    Expected<SessionStore*> session_store()
    {
        if (!temp) temp = std::make_shared<TempSchema>();
        if (temp->store) return temp->store.get();
        auto s = std::make_shared<SessionStore>();
        const std::string dir = session_dir();
        sweep_once(dir);
        static std::atomic<uint64_t> files{0};
        static std::atomic<uint32_t> ranges{0};
        s->path = std::format("{}/{}{}-{}.mma", dir, SessionFilePrefix, ::getpid(), files++);
        const uint64_t cache = temp_cache();
        if (::access(dir.c_str(), W_OK | X_OK) != 0) {
            // X-R1, SS6: where, and what decides it.
            const int err = errno;
            return sql_error_detail_hint(err == ENOSPC || err == EDQUOT ? "53100" : "58030",
                                         std::format("could not create the session's store in \"{}\": {}", dir, std::strerror(err)),
                                         "The session's temporary relations are kept there.",
                                         "msqld's --temp-dir names its directory, else TMPDIR (/tmp when unset).");
        }
        s->pg_first = 0x80000000u + ((ranges++ % 2047) << 20);
        s->pg_end = s->pg_first + (1u << 20);
        s->next_pg = s->pg_first;
        LOGOS_TRY_VOID(catch_as_error([&]{
            SWMRParams params(4);
            params.cache_size(cache);
            params.no_sync();   // SS-L5: no fdatasync, no FUA
            s->store = create_oltp_store(U8String(s->path), params);
            s->store->set_async(false);
            auto w = store::internal::begin(*s->store);
            auto ws = memoria_static_pointer_cast<IROStoreWritableSnapshotCtrOps<P>>(w);
            memoria::create(ws, Objects(), ctr_id(ObjectsCtr));
            memoria::create(ws, Names(WritKey::of<Varchar>(), WritDoc()), ctr_id(NamesCtr));
            memoria::create(ws, Depends(), ctr_id(DependsCtr));
            store::internal::commit(w, ConsistencyPoint::NO);
        }));
        temp->store = std::move(s);
        return temp->store.get();
    }

    // The session store's catalog containers found on its snapshot read.
    void find_tcatalog(SessionStore& s)
    {
        SnpSharedPtr<IROStoreSnapshotCtrOps<P>> r;
        if (s.writer) r = memoria_static_pointer_cast<IROStoreSnapshotCtrOps<P>>(s.writer);
        else r = memoria_static_pointer_cast<IROStoreSnapshotCtrOps<P>>(s.view);
        s.objects = find<Objects>(r, ctr_id(ObjectsCtr));
        s.names = find<Names>(r, ctr_id(NamesCtr));
        s.depends = find<Depends>(r, ctr_id(DependsCtr));
        s.found_on_writer = bool(s.writer);
    }

    // What the temporary containers are found on: the session store's
    // writer, else its last commit (opened at the first read).
    SnpSharedPtr<IROStoreSnapshotCtrOps<P>> treader()
    {
        auto* s = ts();
        if (!s) throw_error(std::move(make_error(ErrorCode::CORRUPT_DATA, "a temporary container of no session store").error()));
        if (s->writer) return memoria_static_pointer_cast<IROStoreSnapshotCtrOps<P>>(s->writer);
        if (!s->view) {
            s->view = s->store->open();
            find_tcatalog(*s);
        }
        return memoria_static_pointer_cast<IROStoreSnapshotCtrOps<P>>(s->view);
    }

    // A container's snapshot by its number (errors thrown).
    SnpSharedPtr<IROStoreSnapshotCtrOps<P>> reader_of(uint64_t n)
    {
        if (MMA_UNLIKELY(temp_id(n))) {
            temp_touched = true;
            return treader();
        }
        return reader();
    }
    SnpSharedPtr<IROStoreWritableSnapshotCtrOps<P>> wsnp_of(uint64_t n)
    {
        if (temp_id(n)) return memoria_static_pointer_cast<IROStoreWritableSnapshotCtrOps<P>>(ts()->writer);
        return wsnp();
    }
    uint64_t new_ctr(bool tmp)
    {
        if (tmp) return ts()->next_ctr++;
        return wcat().next_ctr++;
    }

    // The session store's writer begun (from the transaction's first
    // temporary write to its end): what was read keeps reading the view,
    // as writer()'s.
    Expected<void> twriter()
    {
        LOGOS_TRY(auto* s, session_store());
        s->writes++;
        temp_touched = true;
        return tbegin(*s);
    }

    // The writer begun, no write counted (a spill's, SS6).
    Expected<void> tbegin(SessionStore& st)
    {
        SessionStore* s = &st;
        if (s->writer) return {};
        return catch_as_error([&]{
            s->writer = store::internal::begin(*s->store);
            for (auto it = heaps.begin(); it != heaps.end();) {
                if (!temp_id(it->first)) { ++it; continue; }
                read_before.ctrs.push_back(it->second.ctr);
                it = heaps.erase(it);
            }
            for (auto it = clustereds.begin(); it != clustereds.end();) {
                if (!temp_id(it->first)) { ++it; continue; }
                read_before.ctrs.push_back(it->second);
                it = clustereds.erase(it);
            }
            for (auto it = index_ctrs.begin(); it != index_ctrs.end();) {
                if (!temp_id(it->first)) { ++it; continue; }
                read_before.ctrs.push_back(it->second);
                it = index_ctrs.erase(it);
            }
            if (s->view) read_before.tviews.push_back(std::move(s->view));
            find_tcatalog(*s);
        });
    }

    // A write's writer: the session store's for a temporary relation's
    // (`tmp`), else the database's.
    Expected<void> write_on(bool tmp)
    {
        if (tmp) return twriter();
        db_writes++;   // CL3: the database written (a cluster's two-phase commit needs it)
        return writer();
    }

    bool twriting() const noexcept { return ts() && ts()->writer; }

    // The session store's transaction committed (no consistency point: no IO).
    Expected<void> tcommit()
    {
        auto* s = ts();
        if (!s || !s->writer) return {};
        return catch_as_error([&]{
            s->objects.reset();
            s->names.reset();
            s->depends.reset();
            store::internal::commit(s->writer, ConsistencyPoint::NO);
            s->writer.reset();
            s->view.reset();
        });
    }

    // The session store's snapshots let go: its writer rolled back at the
    // transaction's end (`txn_end`), its view always.
    void tdrop(bool txn_end)
    {
        auto* s = ts();
        if (!s) return;
        if (txn_end && s->writer) {
            s->objects.reset();
            s->names.reset();
            s->depends.reset();
            auto r = catch_as_error([&]{
                if (s->writer->is_active()) store::internal::rollback(s->writer);
            });
            (void)r;
            s->writer.reset();
        }
        if (!s->writer) {
            s->objects.reset();
            s->names.reset();
            s->depends.reset();
            s->view.reset();
        }
    }

    // A catalog object's containers and its RID there, by its RID: the
    // session store's for a temporary one (its RIDs there from 1).
    struct ObjCtrs {
        ICtrApi<Objects, P>* objects;
        ICtrApi<Names, P>* names;
        ICtrApi<Depends, P>* depends;
        uint64_t rid;
    };
    Expected<ObjCtrs> objs(uint64_t rid)
    {
        if (!temp_id(rid)) return ObjCtrs{objects.get(), names.get(), depends.get(), rid};
        auto* s = ts();
        if (!s) return make_error(ErrorCode::CORRUPT_DATA, "a temporary object {} of no session store", rid);
        LOGOS_TRY_VOID(catch_as_error([&]{
            (void)treader();
            if (!s->objects || s->found_on_writer != bool(s->writer)) find_tcatalog(*s);
        }));
        return ObjCtrs{s->objects.get(), s->names.get(), s->depends.get(), rid - TempBase};
    }
    Expected<void> obj_update(uint64_t rid, Span<const uint8_t> bytes)
    {
        LOGOS_TRY(auto c, objs(rid));
        return catch_as_error([&]{ c.objects->update(c.rid, bytes); });
    }

    // ---- the catalog's temporary part (SS-2): the session's relations, in
    // its catalog only, never published.
    static bool temp_entries(const Catalog& c)
    {
        return std::ranges::any_of(c.schemas, [](const auto& kv) { return temp_id(kv.second); });
    }
    static std::shared_ptr<const Catalog> temp_part(const Catalog& c)
    {
        if (!temp_entries(c)) return nullptr;
        auto r = std::make_shared<Catalog>();
        for (const auto& [k, o]: c.schemas) if (temp_id(o)) r->schemas.emplace(k, o);
        for (const auto& [k, t]: c.tables) if (temp_id(t->oid)) r->tables.emplace(k, t);
        for (const auto& [k, x]: c.indexes) if (temp_id(x.oid)) r->indexes.emplace(k, x);
        for (const auto& [k, v]: c.views) if (temp_id(v.oid)) r->views.emplace(k, v);
        for (const auto& [k, q]: c.sequences) if (temp_id(q->oid)) r->sequences.emplace(k, q);
        for (const auto& [k, f]: c.functions) if (temp_id(k)) r->functions.emplace(k, f);   // X1
        for (const auto& [rid, pg]: c.pg_of) {
            if (!temp_id(rid)) continue;
            r->pg_of.emplace(rid, pg);
            r->rid_of.emplace(pg, rid);
        }
        for (const auto& [k, pg]: c.key_oids) {
            if (!temp_id(std::get<0>(k))) continue;
            r->key_oids.emplace(k, pg);
            r->key_oid_set.insert(pg);
        }
        return r;
    }
    static void strip_temp(Catalog& c)
    {
        std::erase_if(c.schemas, [](const auto& kv) { return temp_id(kv.second); });
        std::erase_if(c.tables, [](const auto& kv) { return temp_id(kv.second->oid); });
        std::erase_if(c.indexes, [](const auto& kv) { return temp_id(kv.second.oid); });
        std::erase_if(c.views, [](const auto& kv) { return temp_id(kv.second.oid); });
        std::erase_if(c.sequences, [](const auto& kv) { return temp_id(kv.second->oid); });
        std::erase_if(c.functions, [](const auto& kv) { return temp_id(kv.first); });   // X1: never published
        for (auto it = c.pg_of.begin(); it != c.pg_of.end();) {
            if (!temp_id(it->first)) { ++it; continue; }
            c.rid_of.erase(it->second);
            it = c.pg_of.erase(it);
        }
        for (auto it = c.key_oids.begin(); it != c.key_oids.end();) {
            if (!temp_id(std::get<0>(it->first))) { ++it; continue; }
            c.key_oid_set.erase(it->second);
            it = c.key_oids.erase(it);
        }
    }
    static void add_part(Catalog& c, const Catalog& part)
    {
        for (const auto& [k, o]: part.schemas) c.schemas.insert_or_assign(k, o);
        for (const auto& [k, t]: part.tables) c.tables.insert_or_assign(k, t);
        for (const auto& [k, x]: part.indexes) c.indexes.insert_or_assign(k, x);
        for (const auto& [k, v]: part.views) c.views.insert_or_assign(k, v);
        for (const auto& [k, q]: part.sequences) c.sequences.insert_or_assign(k, q);
        for (const auto& [k, f]: part.functions) c.functions.insert_or_assign(k, f);
        for (const auto& [rid, pg]: part.pg_of) {
            c.pg_of[rid] = pg;
            c.rid_of[pg] = rid;
        }
        for (const auto& [k, pg]: part.key_oids) {
            c.key_oids[k] = pg;
            c.key_oid_set.insert(pg);
        }
    }
    // A published version with the session's committed temporary part.
    std::shared_ptr<const Catalog> with_temp(std::shared_ptr<const Catalog> pub) const
    {
        auto* s = ts();
        if (!s || !s->committed || !pub) return pub;
        auto c = std::make_shared<Catalog>(*pub);
        add_part(*c, *s->committed);
        return c;
    }
    uint32_t& next_temp{sh->next_temp};
    std::vector<std::string> txn_path;
    const std::map<std::string, std::string>* settings{};
    // "$user": the session's user (PostgreSQL's: a schema of the user's name, when there is one).
    std::string user() const
    {
        if (settings) {
            // G7: the current user's, SET ROLE's when set.
            if (auto it = settings->find("role"); it != settings->end() && it->second != "none") return it->second;
            if (auto it = settings->find("session_authorization"); it != settings->end()) return it->second;
        }
        return "memoria";
    }
    std::vector<std::vector<std::string>> sp_paths;
    std::vector<uint64_t> sp_twrites;   // the session store's writes at each savepoint (SS-2)

    // The schemas searched: pg_catalog first unless the path names it, then
    // the path's that exist ("$user": the schema of the user's name).
    // The session's temporary schema is searched first (PostgreSQL's, for
    // relations) unless the path names pg_temp.
    std::vector<uint64_t> path_oids() const
    {
        std::vector<uint64_t> r;
        std::optional<uint64_t> tmp;
        if (temp && !temp->name.empty()) {
            if (auto it = cat().schemas.find(temp->name); it != cat().schemas.end()) tmp = it->second;
        }
        if (tmp && std::find(path.begin(), path.end(), "pg_temp") == path.end()) r.push_back(*tmp);
        if (std::find(path.begin(), path.end(), "pg_catalog") == path.end()) r.push_back(PgCatalogOid);
        for (const auto& p: path) {
            if (p == "pg_temp") {
                if (tmp) r.push_back(*tmp);
                continue;
            }
            if (auto it = cat().schemas.find(p == "$user" ? user() : p); it != cat().schemas.end()) r.push_back(it->second);
        }
        return r;
    }

    bool relation_exists(std::string_view key) const
    {
        return cat().tables.contains(key) || cat().views.contains(key) || cat().indexes.contains(key) ||
               cat().sequences.contains(key) || externals.contains(key);
    }

    void find_catalog()
    {
        auto r = reader();
        objects = find<Objects>(r, ctr_id(ObjectsCtr));
        names = find<Names>(r, ctr_id(NamesCtr));
        depends = find<Depends>(r, ctr_id(DependsCtr));
    }

    void reset_catalog()
    {
        objects.reset();
        names.reset();
        depends.reset();
    }

    // A row being written, its bytes.
    std::vector<uint8_t> row_bytes;

    // The committed snapshot read (a statement's, a transaction's).
    Expected<void> open_view()
    {
        if (MMA_UNLIKELY(sh->pinned && !on_home())) {
            return sql_error("0A000", "a session of a point reads on its database's thread (docs/sql-branches-design.md, BR3)");
        }
        if (is_oltp() && !on_home()) {
            if (!pending_head) {
                // No refresh before (a transaction's view dropped): a head of
                // the session's catalog version, or none.
                LOGOS_TRY(auto c, remote_pair());
                if (c != pub_ || draft_) {
                    pending_head.reset();
                    return sql_error("40001", "could not serialize access due to a concurrent change of the catalog");
                }
            }
            return catch_as_error([&]{
                check_head_thread();
                oview = std::move(pending_head);
                oview_point = pending_point;
                head_thread = std::this_thread::get_id();
                heaps.clear();
                clustereds.clear();
                index_ctrs.clear();
                find_catalog();
            });
        }
        view_commits = sh->commits;
        if (is_oltp()) {
            view_commits = sh->durable;
            return catch_as_error([&]{
                check_head_thread();
                oview = sh->durable_view ? sh->durable_view : sh->open_head();
                oview_point.reset();   // found at an export (home_point)
                head_thread = std::this_thread::get_id();
                heaps.clear();
                clustereds.clear();
                index_ctrs.clear();
                find_catalog();
            });
        }
        return catch_as_error([&]{
            view = store->master();
            base = view->uuid();
            sh->add_branch(base);
            heaps.clear();
            clustereds.clear();
            index_ctrs.clear();
            find_catalog();
        });
    }

    // The writer, begun from the view: what the transaction read is what
    // it writes on (a commit since is found at its COMMIT: 40001).
    [[gnu::cold]] Unexpected point_read_only() const
    {
        return sql_error_detail("25006", "cannot write: the session reads a point of the history (read only)",
                                std::format("The point {} of branch \"{}\"; a branch made there is written: memoria_branch(name, '{}').",
                                            sh->point, sh->branch, sh->point));
    }

    // `version`: the caller binds its statement again when the catalog
    // version changes (CC7: a statement's start); null: a running one.
    Expected<void> writer(uint64_t* version = nullptr)
    {
        if (writing()) return {};
        if (MMA_UNLIKELY(sh->pinned)) return point_read_only();
        if (MMA_UNLIKELY(!on_home())) return remote_write_error();
        LOGOS_TRY_VOID(acquire_writer());
        if (!view && !oview) {
            LOGOS_TRY_VOID(open_view());
        }
        // The writer begins on the branch's head: what other writers
        // committed since the view is written on, not lost. Their rows are
        // found in the head's containers; a catalog changed since this
        // session's (their DDL) is taken with the head at a statement's
        // start, the statement bound again (CC7: a dynamic transaction's
        // READ COMMITTED-like step, docs/msqld-concurrency-design.md); a
        // running statement's plan, a transaction's own catalog changes (its
        // temporary relations') can not be: 40001.
        // X2: what an export of this transaction reads (the view before its write).
        read_before.pub = pub_;
        read_before.commits = view_commits;
        if (view_commits != sh->commits && seen_generation != sh->generation) {
            if (!version || draft_ || catalog_touched) {
                release_writer();
                return sql_error("40001", "could not serialize access due to concurrent update");
            }
            restore_committed();
            ++*version;
            committed_version = *version;
        }
        auto keep_read = [&] {
            for (auto& [n, h]: heaps) read_before.ctrs.push_back(h.ctr);
            for (auto& [n, c]: clustereds) read_before.ctrs.push_back(c);
            for (auto& [n, c]: index_ctrs) read_before.ctrs.push_back(c);
            heaps.clear();
            clustereds.clear();
            index_ctrs.clear();
        };
        if (is_oltp()) {
            auto r = catch_as_error([&]{
                owriter = sh->begin_writer();
                writer_seen = sh->commits;
                read_before.point = oview_point;
                read_before.oview = std::move(oview);
                keep_read();
                find_catalog();
            });
            if (!r) release_writer();
            return r;
        }
        return catch_as_error([&]{
            auto head = store->master();
            snp = store::internal::branch(*head);
            // What was read keeps reading the view (a cursor declared before
            // the first write): kept to the transaction's end, its base
            // counted until then.
            read_before.view = std::move(view);
            read_before.base = base;
            base = head->uuid();
            sh->add_branch(base);
            for (auto& [n, h]: heaps) read_before.ctrs.push_back(h.ctr);
            for (auto& [n, c]: clustereds) read_before.ctrs.push_back(c);
            for (auto& [n, c]: index_ctrs) read_before.ctrs.push_back(c);
            heaps.clear();
            clustereds.clear();
            index_ctrs.clear();
            find_catalog();
        });
    }
    struct ReadBefore {
        SnpSharedPtr<IMemorySnapshot<P>> view;
        SharedPtr<ISWMRStoreReadOnlySnapshot<P>> oview;
        std::vector<SharedPtr<ISWMRStoreReadOnlySnapshot<P>>> tviews;   // the session store's
        ApiProfileSnapshotID<P> base{};
        std::vector<CtrSharedPtr<CtrReferenceable<P>>> ctrs;
        std::shared_ptr<const Catalog> pub;   // X2: the catalog read with the view
        uint64_t commits{};
        std::optional<OLTPPoint> point;
    } read_before;

    // `txn_end`: the transaction's end, its writer released (ROLLBACK TO
    // replaces the branch and keeps both).
    // X2: this session's exported snapshots, gone at its transaction's end
    // (a statement's outside a block), on its thread.
    std::vector<std::shared_ptr<SnapshotExport>> exports;
    void drop_exports() noexcept
    {
        if (exports.empty()) return;
        auto r = catch_as_error([&]{
            {
                std::lock_guard lk(exports_mutex);
                for (auto& e: exports) {
                    exports_by_id.erase(e->id);
                    e->oview = {};   // the exporter's thread's
                }
            }
            exports.clear();
        });
        (void)r;
    }

    void drop_branch(bool txn_end = true)
    {
        heaps.clear();
        clustereds.clear();
        index_ctrs.clear();
        reset_catalog();
        tdrop(txn_end);
        if (is_oltp()) {
            if (owriter) {
                // Not committed: rolled back (an ended writer's handle only dropped).
                auto r = catch_as_error([&]{
                    if (owriter->is_active()) store::internal::rollback(owriter);
                });
                (void)r;
                owriter.reset();
            }
            check_head_thread();
            oview.reset();
            oview_point.reset();
            if (txn_end) {
                read_before = {};
                release_writer();
            }
            return;
        }
        if (snp || view) {
            snp.reset();
            view.reset();
            sh->end_branch(base);
        }
        if (txn_end) {
            if (read_before.view) {
                auto b = read_before.base;
                read_before = {};
                sh->end_branch(b);
            }
            release_writer();
        }
        // The dropped snapshots' history nodes stay in the store's history
        // until it is packed (store() packs it): every 64 statements here
        // (Q-R16: an in-memory database slowed by every statement, read-only
        // ones too, 0.07 ms to 6 ms a `select 1` after 500000).
        if (since_pack.fetch_add(1, std::memory_order_relaxed) + 1 == 64) {
            since_pack.store(0, std::memory_order_relaxed);
            auto r = catch_as_error([&]{ store->pack(); });
            (void)r;
        }
    }
    std::atomic<uint32_t>& since_pack{sh->since_pack};

    // The transaction's savepoints, and every snapshot it committed on its way
    // (marks): dropped when it ends, none of them a master.
    std::vector<std::pair<std::string, decltype(snp)>> savepoints;
    std::vector<decltype(snp)> marks;

    // OLTP's savepoints (F4): the undo log's length and the catalog's version
    // at each; the log of the rows written while one is open.
    struct OltpSavepoint {
        std::string name;
        size_t mark{};
        uint64_t version{};    // catalog_writes
        uint64_t twrites{};
        // The sequences' states (S2: a rollback to the savepoint gives the
        // values back); not flushed on OLTP, so a state read later is as here.
        std::unordered_map<uint64_t, SeqCached> seqs;
        bool seq_changed{};
    };
    // Logged before the write, `done` after it: a write that failed half way
    // (an index key refused after others were added) is repaired key by key.
    struct Undo {
        char op{};             // 'i' inserted (rid, nrow), 'u' updated (rid the new RID, rid2 the old; row the old, nrow the new), 'd' deleted (rid, row)
        bool done{};
        std::string key;       // the table's
        int64_t rid{};
        int64_t rid2{};
        Row row, nrow;
    };
    std::vector<OltpSavepoint> osp;
    std::vector<Undo> undo;
    std::unique_ptr<TextPool> undo_pool;
    bool undoing{};

    bool logging(const Table& t) const noexcept { return !osp.empty() && !undoing && !temp_id(t.oid); }

    // The entry's index (to mark it done).
    size_t log(char op, const Table& t, int64_t rid, int64_t rid2, const Row* row, const Row* nrow)
    {
        if (!undo_pool) undo_pool = std::make_unique<TextPool>();
        Undo u{op, false, rel_key(t.schema, t.name), rid, rid2, {}, {}};
        auto copy = [&](const Row* from, Row& to) {
            if (!from) return;
            to.reserve(from->size());
            for (const auto& v: *from) to.push_back(own(v, *undo_pool));
        };
        copy(row, u.row);
        copy(nrow, u.nrow);
        undo.push_back(std::move(u));
        return undo.size() - 1;
    }

    void drop_undo()
    {
        osp.clear();
        undo.clear();
        undo_pool.reset();
    }

    // A logged write that failed before its row was written: the keys it may
    // have added removed, the ones it may have removed added back.
    Expected<void> repair(const Table& t, const Undo& u)
    {
        Row vals;
        TextPool pool;
        for (const auto& e: index_cols(t)) {
            if (u.op == 'i' || u.op == 'u') {
                LOGOS_TRY(bool in, key_vals(t, e, u.nrow, vals, pool));
                if (in) { LOGOS_TRY_VOID(index_remove(e.first, vals, u.rid)); }
            }
            if (u.op == 'u' || u.op == 'd') {
                LOGOS_TRY(bool in, key_vals(t, e, u.row, vals, pool));
                if (in) { LOGOS_TRY_VOID(index_add(e.first, vals, u.op == 'u' ? u.rid2 : u.rid)); }
            }
        }
        for (const auto& g: gin_cols(t)) {
            if (u.op == 'i' || u.op == 'u') {
                LOGOS_TRY(auto v, gin_value(t, g, u.nrow, pool));
                LOGOS_TRY_VOID(gin_remove(g, v, u.rid));
            }
            if (u.op == 'u' || u.op == 'd') {
                LOGOS_TRY(auto v, gin_value(t, g, u.row, pool));
                LOGOS_TRY_VOID(gin_add(g, v, u.op == 'u' ? u.rid2 : u.rid));
            }
        }
        return {};
    }

    // The current branch's containers found again.
    Expected<void> reopen()
    {
        heaps.clear();
        clustereds.clear();
        index_ctrs.clear();
        return catch_as_error([&]{ find_catalog(); });
    }

    void drop_marks()
    {
        for (auto& s: marks) {
            auto r = catch_as_error([&]{ s->drop(); });
            (void)r;
        }
        marks.clear();
        savepoints.clear();
    }

    Expected<ICtrApi<Clustered, P>*> clustered(uint64_t n)
    {
        auto it = clustereds.find(n);
        if (it != clustereds.end()) {
            return it->second.get();
        }
        LOGOS_TRY(auto h, catch_as_error([&]{ return find<Clustered>(reader_of(n), ctr_id(n)); }));
        auto* r = h.get();
        clustereds.emplace(n, std::move(h));
        return r;
    }

    // The table clustered by its container `ctr`, or none.
    const Table* clustered_by(uint64_t ctr) const
    {
        for (const auto& [k, t]: cat().tables) {
            if (t->ctr == ctr && t->cluster >= 0) return t.get();
        }
        return nullptr;
    }

    // An entry's bytes: in place when in one leaf, else gathered into `buf`.
    template <typename KeysChunk>
    static std::span<const uint8_t> entry_bytes(const KeysChunk& ii, std::vector<uint8_t>& buf)
    {
        auto vv = ii->values_chunk();
        const size_t size = size_t(vv->size());
        auto bytes_of = [](const auto& chunk) {
            auto st = chunk->values().storage();
            return std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(st.data()), st.size());
        };
        auto first = bytes_of(vv);
        if (first.size() >= size) return first.subspan(0, size);
        buf.clear();
        while (buf.size() < size && !vv->is_after_end()) {
            auto b = bytes_of(vv);
            buf.insert(buf.end(), b.begin(), b.begin() + ptrdiff_t(std::min(b.size(), size - buf.size())));
            vv = vv->next_chunk();
        }
        return buf;
    }

    // The run of the entry at a cursor as bytes: the leaf's in place, or
    // gathered into `buf` when it goes on past the leaf.
    template <typename Cur>
    static std::span<const uint8_t> run_bytes(const Cur& cur, std::vector<uint8_t>& buf)
    {
        const auto& f = *cur.frame();
        const size_t i = cur.index_in_chunk();
        if (i + 1 < f.stream(0).size) {
            const auto [a, b] = f.template run_at<1>(i);
            const auto st = f.template column_at<1>().storage();
            return {reinterpret_cast<const uint8_t*>(st.data()) + a, size_t(b - a)};
        }
        buf.clear();
        for (const auto& col: cur.run().spans()) {
            const auto st = col.storage();
            buf.insert(buf.end(), reinterpret_cast<const uint8_t*>(st.data()), reinterpret_cast<const uint8_t*>(st.data()) + st.size());
        }
        return buf;
    }

    // A row under its key, replacing one there; in parts of 64 KB.
    static void clustered_put(ICtrApi<Clustered, P>& c, int64_t key, std::span<const uint8_t> bytes)
    {
        constexpr size_t Part = 64 * 1024;
        size_t done = 0;
        c.upsert(key, [&](auto& buff) {
            if (done == 0) {
                buff.symbols().append_run(0, 1);
                buff.keys().append(key);
            }
            const size_t n = std::min(Part, bytes.size() - done);
            buff.symbols().append_run(1, n);
            buff.values().append(Span<const uint8_t>(bytes.data() + done, n));
            done += n;
            return done >= bytes.size();
        });
    }

    // A clustered table's row as bytes: without its key, the entry's (T1);
    // its large values moved out (T6).
    void encode_clustered(Table& t, const Row& row)
    {
        std::vector<SqlType> types;
        for (const auto& c: t.cols) types.push_back(c.type);
        scratch_row.assign(row.begin(), row.end());
        scratch_row[size_t(t.cluster)] = Value::null_of(t.cols[size_t(t.cluster)].type.id);
        row_bytes.clear();
        const auto put = put_large(t);
        dense::encode(types, scratch_row, row_bytes, &put);
    }
    Row scratch_row;

    // ---- large values (T6, T-g)

    // The table's large-value table: made at its first large value, its
    // container recorded as the table's object's last.
    Expected<ICtrApi<Heap, P>*> large_heap(Table& t)
    {
        if (const uint64_t l = large_of(t)) return heap(l);
        const uint64_t c = new_ctr(temp_id(t.schema));
        LOGOS_TRY_VOID(catch_as_error([&]{ memoria::create(wsnp_of(c), Heap(), ctr_id(c)); }));
        LOGOS_TRY(auto o, object(t.oid));
        o.containers.push_back(c);
        LOGOS_TRY(auto bytes, encode(o));
        LOGOS_TRY_VOID(obj_update(t.oid, bytes));
        // The catalog's table changed in the draft (a version's is not);
        // one not in it (a temporary table) is the session's own.
        const auto k = rel_key(t.schema, t.name);
        // A plan bound before (a prepared statement's) has the table without
        // it: the version bumped binds it again, or after the commit, with no
        // draft, large_of read its 0 (a moved value "no table to read it
        // from", its delete leaving the value).
        if (auto it = cat().tables.find(k); it != cat().tables.end() && it->second->oid == t.oid) {
            wtable(k)->large = c;
            bump(self->version_);
        }
        else t.large = c;
        return heap(c);
    }

    // Where the table's moved values go (errors thrown: in a container's call).
    dense::PutLarge put_large(Table& t)
    {
        return [this, &t](std::span<const uint8_t> bytes) -> uint64_t {
            auto* h = value_or_throw(large_heap(t));
            return h->append(Span<const uint8_t>(bytes.data(), bytes.size()));
        };
    }

    // Where they come from, read whole into `pool` (cleared a row at a time).
    dense::GetLarge get_large(const Table& t, std::deque<std::string>& pool)
    {
        return [this, &t, &pool](uint64_t rid, size_t size) -> Expected<std::string_view> {
            LOGOS_TRY(auto* h, heap(large_of(t)));
            // Not reserved by `size`, the row's word (M-R18: a damaged one
            // reserved up to 2^63 bytes, the exception outside the capture).
            std::string& v = pool.emplace_back();
            LOGOS_TRY(bool found, catch_as_error([&]{
                return h->read(rid, [&](Span<const uint8_t> b) { v.assign(reinterpret_cast<const char*>(b.data()), b.size()); });
            }));
            if (!found || v.size() != size) {
                return make_error(ErrorCode::CORRUPT_DATA, "table {}: no large value {} of {} bytes", t.name, rid, size);
            }
            return std::string_view(v);
        };
    }

    // The RIDs of the moved values of the row `rid` as stored.
    Expected<std::vector<uint64_t>> moved_of(const Table& t, int64_t rid)
    {
        std::vector<uint64_t> r;
        const uint64_t large = large_of(t);
        if (!large) return r;
        std::vector<SqlType> types;
        for (const auto& c: t.cols) types.push_back(c.type);
        std::vector<uint8_t> buf;
        Expected<void> st{};
        if (t.cluster >= 0) {
            LOGOS_TRY(auto* c, clustered(t.ctr));
            LOGOS_TRY_VOID(catch_as_error([&]{
                auto ii = c->find_key(rid);
                if (ii->is_found(rid)) st = dense::moved_values(types, entry_bytes(ii, buf), r);
            }));
        }
        else {
            LOGOS_TRY(auto* h, heap(t.ctr));
            LOGOS_TRY_VOID(catch_as_error([&]{
                h->read(uint64_t(rid), [&](Span<const uint8_t> b) { st = dense::moved_values(types, {b.data(), b.size()}, r); });
            }));
        }
        LOGOS_TRY_VOID(std::move(st));
        return r;
    }

    Expected<void> drop_moved(const Table& t, const std::vector<uint64_t>& rids)
    {
        if (rids.empty()) return {};
        LOGOS_TRY(auto* h, heap(large_of(t)));
        return catch_as_error([&]{
            for (uint64_t r: rids) (void)h->remove(r);
        });
    }

    Expected<ICtrApi<Heap, P>*> heap(uint64_t n)
    {
        auto it = heaps.find(n);
        if (it != heaps.end()) {
            return it->second.ctr.get();
        }
        LOGOS_TRY(auto h, catch_as_error([&]{ return find<Heap>(reader_of(n), ctr_id(n)); }));
        auto* r = h.get();
        heaps.emplace(n, HeapRef{std::move(h), 0});
        return r;
    }

    // The RID the heap gives its next row: asked once per transaction's
    // handle, then counted here.
    Expected<int64_t> next_rid(uint64_t n)
    {
        LOGOS_TRY(auto* h, heap(n));
        auto& ref = heaps.find(n)->second;
        if (ref.next == 0) {
            LOGOS_TRY(auto next, catch_as_error([&]{ return h->next_rid(); }));
            ref.next = int64_t(next);
        }
        return ref.next;
    }

    void rids_given(uint64_t n, int64_t next)
    {
        if (auto it = heaps.find(n); it != heaps.end()) it->second.next = next;
    }

    std::unordered_map<uint64_t, CtrSharedPtr<ICtrApi<IndexCtr, P>>> index_ctrs;

    Expected<ICtrApi<IndexCtr, P>*> index_ctr(uint64_t n)
    {
        auto it = index_ctrs.find(n);
        if (it != index_ctrs.end()) {
            return it->second.get();
        }
        LOGOS_TRY(auto h, catch_as_error([&]{ return find<IndexCtr>(reader_of(n), ctr_id(n)); }));
        auto* r = h.get();
        index_ctrs.emplace(n, std::move(h));
        return r;
    }

    // An index's key: the values' ordered bytes, then the RID's when given
    // (T3, dense_key.hpp); valid until the next key.
    std::string key_buf;

    Expected<U8StringView> tuple_key(std::span<const Value> vals, std::optional<int64_t> rowid)
    {
        key_buf.clear();
        for (const auto& v: vals) dense::key_append(v, key_buf);
        if (rowid) dense::key_append_int(*rowid, key_buf);
        return U8StringView(key_buf.data(), key_buf.size());
    }

    static std::string_view bytes_of(const U8StringView& k) noexcept {
        return std::string_view(k.data(), k.size());
    }

    // The row ids of the values (the index's leading columns' values): the
    // keys from the values' bytes on while they begin with them (C14: a key's
    // values are the keys after it), in key order.
    // `nulls_equal`: a NULL a value like another (NULLS NOT DISTINCT, H-R7).
    Expected<std::vector<int64_t>> ids(ICtrApi<IndexCtr, P>& ix, std::span<const Value> vals, bool nulls_equal = false)
    {
        std::vector<int64_t> r;
        for (const auto& v: vals) {
            if (v.null && !nulls_equal) return r;
        }
        LOGOS_TRY(auto pk, tuple_key(vals, std::nullopt));
        const std::string prefix(bytes_of(pk));
        bool corrupt = false;
        LOGOS_TRY_VOID(catch_as_error([&]{
            for (auto cur = ctr::lower_bound(ix, U8StringView(prefix.data(), prefix.size())); cur; cur.advance()) {
                const auto k = bytes_of(cur.key());
                if (!k.starts_with(prefix)) return;
                const auto rid = dense::key_rid(k, prefix.size());
                if (!rid) {
                    corrupt = true;
                    return;
                }
                r.push_back(*rid);
            }
        }));
        if (corrupt) return make_error(ErrorCode::CORRUPT_DATA, "an index key without a row id");
        return r;
    }

    // The row ids of the keys whose leading columns are `eq` and whose next
    // column is within the bounds (a bound NULL: none), in key order. A
    // column's bytes order as its values (T3).
    Expected<std::vector<int64_t>> range_ids(ICtrApi<IndexCtr, P>& ix, std::span<const Value> eq,
                                             const Value* lo, bool lo_strict, const Value* hi, bool hi_strict)
    {
        std::vector<int64_t> r;
        for (const auto& v: eq) {
            if (v.null) return r;
        }
        if ((lo && lo->null) || (hi && hi->null)) return r;
        LOGOS_TRY(auto ek, tuple_key(eq, std::nullopt));
        const std::string prefix(bytes_of(ek));
        std::string lo_b, hi_b;
        if (lo) dense::key_append(*lo, lo_b);
        if (hi) dense::key_append(*hi, hi_b);
        const std::string start = prefix + lo_b;
        bool corrupt = false;
        LOGOS_TRY_VOID(catch_as_error([&]{
            for (auto cur = ctr::lower_bound(ix, U8StringView(start.data(), start.size())); cur; cur.advance()) {
                const auto k = bytes_of(cur.key());
                if (!k.starts_with(prefix)) return;
                const size_t sz = dense::key_column_size(k, prefix.size());
                if (!sz) {
                    corrupt = true;
                    return;
                }
                const auto col = k.substr(prefix.size(), sz);
                // NULLs last: no bounded range has them.
                if ((lo || hi) && uint8_t(col[0]) == dense::NullCode) return;
                if (lo && lo_strict && col == lo_b) continue;
                if (hi) {
                    const int o = col.compare(hi_b);
                    if (o > 0 || (hi_strict && o == 0)) return;
                }
                const auto rid = dense::key_rid(k, prefix.size());
                if (!rid) {
                    corrupt = true;
                    return;
                }
                r.push_back(*rid);
            }
        }));
        if (corrupt) return make_error(ErrorCode::CORRUPT_DATA, "an index key without a row id");
        return r;
    }

    // A clustered table's keys within the bounds (eq: none, one column), in
    // order: the RIDs. Bounds of other numeric types compare as SQL's.
    Expected<std::vector<int64_t>> clustered_range(const Table& t, std::span<const Value> eq, const Value* lo,
                                                   bool lo_strict, const Value* hi, bool hi_strict)
    {
        std::vector<int64_t> r;
        if (eq.size() == 1) {
            // The key's one column equal: no range after it.
            if (lo || hi) return r;
            lo = hi = &eq[0];
            lo_strict = hi_strict = false;
        }
        else if (!eq.empty()) {
            return r;
        }
        if ((lo && lo->null) || (hi && hi->null)) return r;
        LOGOS_TRY(auto* c, clustered(t.ctr));
        const TypeId kt = t.cols[size_t(t.cluster)].type.id;
        // Where to start: the bound's integer at or below it.
        std::optional<int64_t> from;
        if (lo) {
            if (is_integer(lo->type)) from = lo->i;
            else if (is_float(lo->type) || lo->type == TypeId::numeric) {
                const double d = std::floor(lo->type == TypeId::numeric ? lo->n.to_double() : lo->f);
                if (d >= 9.2e18) return r;
                if (d > -9.2e18) from = int64_t(d) - 1;
            }
        }
        LOGOS_TRY_VOID(catch_as_error([&]{
            auto cur = from ? ctr::lower_bound(*c, *from) : ctr::cursor(*c);
            for (; cur; cur.advance()) {
                const int64_t k = int64_t(cur.key());
                const Value kv = Value::of_int(kt, k);
                if (lo) {
                    const int o = compare(kv, *lo);
                    if (o < 0 || (lo_strict && o == 0)) continue;
                }
                if (hi) {
                    const int o = compare(kv, *hi);
                    if (o > 0 || (hi_strict && o == 0)) return;
                }
                r.push_back(k);
            }
        }));
        return r;
    }

    // An index key longer than its container takes (Q-R4: four keys fill a
    // branch; longer ones crashed or hung the tree): PostgreSQL's 54000. The
    // container refuses it before anything changes.
    static Expected<void> index_key_error(Expected<void> r)
    {
        if (!r && error_code(r.error()) == ErrorCode::INVALID_ARGUMENT) {
            const std::string what = to_string(r.error());
            if (what.find("longer than the container's largest") != std::string::npos) {
                return sql_error("54000", std::format("index row size exceeds the maximum: {}", what));
            }
        }
        return r;
    }

    Expected<void> index_add(uint64_t ctr, std::span<const Value> vals, int64_t rowid)
    {
        LOGOS_TRY(auto* ix, index_ctr(ctr));
        LOGOS_TRY(auto k, tuple_key(vals, rowid));
        return index_key_error(catch_as_error([&]{ ix->upsert(k); }));
    }

    // Keys of many rows: their images one after another.
    struct KeyRun {
        std::string bytes;
        std::vector<size_t> offsets{0};
        U8StringView key(size_t i) const { return U8StringView(bytes.data() + offsets[i], offsets[i + 1] - offsets[i]); }
        size_t size() const { return offsets.size() - 1; }
    };

    Expected<void> key_run_add(KeyRun& run, std::span<const Value> vals, int64_t rowid)
    {
        LOGOS_TRY(auto k, tuple_key(vals, rowid));
        run.bytes.append(k.data(), k.size());
        run.offsets.push_back(run.bytes.size());
        return {};
    }

    // The keys sorted, merged into the index in runs between its keys (C7,
    // ctr::upsert_sorted).
    Expected<void> index_add_sorted(uint64_t ctr, const KeyRun& run)
    {
        std::vector<uint32_t> order(run.size());
        std::iota(order.begin(), order.end(), 0u);
        std::ranges::sort(order, [&](uint32_t a, uint32_t b) { return run.key(a) < run.key(b); });
        LOGOS_TRY(auto* ix, index_ctr(ctr));
        return index_key_error(catch_as_error([&]{
            ctr::upsert_sorted(*ix, order | std::views::transform([&](uint32_t i) { return run.key(i); }));
        }));
    }

    Expected<void> index_remove(uint64_t ctr, std::span<const Value> vals, int64_t rowid)
    {
        LOGOS_TRY(auto* ix, index_ctr(ctr));
        LOGOS_TRY(auto k, tuple_key(vals, rowid));
        return catch_as_error([&]{ ix->remove(k); });
    }

    // The table's index containers: (container, columns; a derived index's
    // (G10) its Index, its keys computed).
    struct IxCols {
        uint64_t first{};
        std::vector<int> second;
        const Index* ix{};
    };
    std::vector<IxCols> index_cols(const Table& t)
    {
        std::vector<IxCols> r;
        for (const auto& u: t.uniques) {
            if (u.ctr && u.ctr != t.ctr) r.push_back(IxCols{u.ctr, u.cols, nullptr});
        }
        for (const auto& [n, ix]: cat().indexes) {
            if (ix.table != rel_key(t.schema, t.name) || !ix.ctr || ix.gin) continue;
            const bool derived = ix.derived();
            if (ix.unique && !derived) continue;   // among the table's keys
            r.push_back(IxCols{ix.ctr, ix.cols, derived ? &ix : nullptr});
        }
        // H-R7: the derived UNIQUE ones checked in their creation's order, as
        // PostgreSQL inserts into the indexes by OID (was the names' order).
        // An insertion sort (stable, no buffer): a plain table's path is the
        // loop's tests alone.
        auto key = [](const IxCols& e) { return e.ix ? e.ix->oid : uint64_t(0); };
        for (size_t i = 1; i < r.size(); i++) {
            for (size_t j = i; j > 0 && key(r[j - 1]) > key(r[j]); j--) std::swap(r[j - 1], r[j]);
        }
        return r;
    }

    // A row's key in an index: its columns' values, a derived index's
    // computed; false: no entry (a partial index's predicate not true).
    Expected<bool> key_vals(const Table& t, const IxCols& e, const Row& row, Row& vals, TextPool& pool)
    {
        if (e.ix) [[unlikely]] return index_keys(*self, t, *e.ix, row, vals, pool);
        vals.resize(e.second.size());
        for (size_t c = 0; c < e.second.size(); c++) vals[c] = row[size_t(e.second[c])];
        return true;
    }

    // G10: a derived UNIQUE index's check where an entry is added, as
    // PostgreSQL's btree's at the insertion: another RID under the values.
    Expected<void> unique_check(const Table& t, const IxCols& e, std::span<const Value> vals, int64_t rid)
    {
        if (!e.ix || !e.ix->unique) return {};
        for (const auto& v: vals) {
            if (v.null && !e.ix->nulls_not_distinct) return {};
        }
        LOGOS_TRY(auto* c, index_ctr(e.first));
        LOGOS_TRY(auto ids_, ids(*c, vals, e.ix->nulls_not_distinct));
        for (int64_t id: ids_) {
            if (id == rid) continue;
            std::string shown;
            for (size_t i = 0; i < vals.size(); i++) shown += (i ? ", " : "") + format(vals[i]).value_or("null");
            return about(sql_error_detail("23505", std::format("duplicate key value violates unique constraint \"{}\"", e.ix->name),
                                          std::format("Key ({})=({}) already exists.", index_key_names(*e.ix, t), shown)),
                         ErrorObject{self->schema_name(t.schema), t.name, {}, e.ix->name, {}});
        }
        return {};
    }

    // The table's GIN indexes (G2; FTS4: on an expression).
    std::vector<GinIndex> gin_cols(const Table& t)
    {
        std::vector<GinIndex> r;
        for (const auto& [n, ix]: cat().indexes) {
            if (ix.table != rel_key(t.schema, t.name) || !ix.ctr || !ix.gin) continue;
            if (ix.derived()) {
                // Its operator class written (CREATE stores it: index_sql).
                const auto oc = gin_opclass(ix.opclass, TypeId::unknown);
                auto k = index_key_expr(*self, t, ix);
                r.push_back(GinIndex{ix.ctr, -1, uint8_t(oc ? *oc : GinOpclass::tsvector_ops), ix.name, &ix, k ? k->first : std::string()});
                continue;
            }
            const auto oc = gin_opclass(ix.opclass, t.cols[size_t(ix.cols[0])].type.id);
            r.push_back(GinIndex{ix.ctr, ix.cols[0], uint8_t(oc ? *oc : GinOpclass::jsonb_ops), ix.name});
        }
        return r;
    }

    // A row's value a GIN index keys: its column's, an expression's computed
    // (into `pool`).
    Expected<Value> gin_value(const Table& t, const GinIndex& g, const Row& row, TextPool& pool)
    {
        if (!g.ix) [[likely]] return row[size_t(g.col)];
        Row vals;
        LOGOS_TRY(bool in, index_keys(*self, t, *g.ix, row, vals, pool));
        if (!in || vals.empty()) return Value::null_of(TypeId::unknown);
        return vals[0];
    }

    // A value's GIN keys: an entry's (as a T3 string), then the RID's.
    Expected<std::vector<std::string>> gin_keys(const GinIndex& g, const Value& v, int64_t rowid)
    {
        LOGOS_TRY(auto es, gin_entries(GinOpclass(g.opclass), v));
        std::vector<std::string> r;
        r.reserve(es.size());
        for (const auto& e: es) {
            std::string k;
            dense::key_append(Value::of_text(TypeId::bytea, e), k);
            dense::key_append_int(rowid, k);
            r.push_back(std::move(k));
        }
        return r;
    }

    Expected<void> gin_add(const GinIndex& g, const Value& v, int64_t rowid)
    {
        LOGOS_TRY(auto keys, gin_keys(g, v, rowid));
        if (keys.empty()) return {};
        LOGOS_TRY(auto* ix, index_ctr(g.ctr));
        for (const auto& k: keys) {
            LOGOS_TRY_VOID(index_key_error(catch_as_error([&]{ ix->upsert(U8StringView(k.data(), k.size())); })));
        }
        return {};
    }

    Expected<void> gin_remove(const GinIndex& g, const Value& v, int64_t rowid)
    {
        LOGOS_TRY(auto keys, gin_keys(g, v, rowid));
        if (keys.empty()) return {};
        LOGOS_TRY(auto* ix, index_ctr(g.ctr));
        for (const auto& k: keys) {
            LOGOS_TRY_VOID(catch_as_error([&]{ ix->remove(U8StringView(k.data(), k.size())); }));
        }
        return {};
    }

    Expected<void> gin_run_add(KeyRun& run, const GinIndex& g, const Value& v, int64_t rowid)
    {
        LOGOS_TRY(auto keys, gin_keys(g, v, rowid));
        for (const auto& k: keys) {
            run.bytes.append(k);
            run.offsets.push_back(run.bytes.size());
        }
        return {};
    }

    // An index's container filled from the table's rows (CREATE INDEX, a table rewritten).
    Expected<void> index_fill(const Index& ix, const Table& t, const std::pair<Rows, std::vector<int64_t>>& rows)
    {
        KeyRun run;
        if (ix.gin && ix.derived()) {
            // FTS4: an expression's values computed.
            const auto oc = gin_opclass(ix.opclass, TypeId::unknown);
            const GinIndex g{ix.ctr, -1, uint8_t(oc ? *oc : GinOpclass::tsvector_ops), ix.name, &ix, {}};
            Row row(t.cols.size());
            TextPool pool;
            for (size_t i = 0; i < rows.first.size(); i++) {
                for (size_t c = 0; c < row.size(); c++) row[c] = rows.first.cell(i, c);
                LOGOS_TRY(auto v, gin_value(t, g, row, pool));
                LOGOS_TRY_VOID(gin_run_add(run, g, v, rows.second[i]));
                pool.clear();
            }
        }
        else if (ix.gin) {
            const auto oc = gin_opclass(ix.opclass, t.cols[size_t(ix.cols[0])].type.id);
            const GinIndex g{ix.ctr, ix.cols[0], uint8_t(oc ? *oc : GinOpclass::jsonb_ops), ix.name};
            for (size_t i = 0; i < rows.first.size(); i++) {
                LOGOS_TRY_VOID(gin_run_add(run, g, rows.first.cell(i, size_t(g.col)), rows.second[i]));
            }
        }
        else if (ix.derived()) {
            // G10: the keys computed; a UNIQUE one's values distinct.
            Row row(t.cols.size()), vals;
            TextPool pool;
            const IxCols e{ix.ctr, ix.cols, &ix};
            std::set<std::string> keys_seen;
            for (size_t i = 0; i < rows.first.size(); i++) {
                for (size_t c = 0; c < row.size(); c++) row[c] = rows.first.cell(i, c);
                LOGOS_TRY(bool in, key_vals(t, e, row, vals, pool));
                if (!in) continue;
                if (ix.unique && (ix.nulls_not_distinct || std::ranges::none_of(vals, [](const Value& v) { return v.null; }))) {
                    LOGOS_TRY(auto k, tuple_key(vals, std::nullopt));
                    if (!keys_seen.insert(std::string(reinterpret_cast<const char*>(k.data()), k.size())).second) {
                        std::string shown;
                        for (size_t j = 0; j < vals.size(); j++) shown += (j ? ", " : "") + format(vals[j]).value_or("null");
                        return about(sql_error_detail("23505", std::format("could not create unique index \"{}\"", ix.name),
                                                      std::format("Key ({})=({}) is duplicated.", index_key_names(ix, t), shown)),
                                     ErrorObject{self->schema_name(t.schema), t.name, {}, ix.name, {}});
                    }
                }
                LOGOS_TRY_VOID(key_run_add(run, vals, rows.second[i]));
                if (pool.size() > 4096) pool.clear();
            }
        }
        else {
            Row vals(ix.cols.size());
            for (size_t i = 0; i < rows.first.size(); i++) {
                for (size_t c = 0; c < ix.cols.size(); c++) vals[c] = rows.first.cell(i, size_t(ix.cols[c]));
                LOGOS_TRY_VOID(key_run_add(run, vals, rows.second[i]));
            }
        }
        return index_add_sorted(ix.ctr, run);
    }

    static Expected<WritKeyImage> key(std::string_view k)
    {
        LOGOS_TRY(auto doc, lw::WritCtr::make(64 + k.size()));
        LOGOS_TRY(auto v, detail::dt_make_str(doc.arena(), k));
        return writ_key_image(datatype_of<Varchar>(), v);
    }

    // ---- the catalog's objects (T7, T-c1)

    static Expected<lw::AnyVal> int_array(lw::Arena& arena, const std::vector<uint64_t>& xs)
    {
        LOGOS_TRY(auto* arr, lw::ObjectArray::create(arena, xs.size() + 1));
        for (uint64_t x: xs) {
            LOGOS_TRY(auto v, detail::dt_make_int(arena, int64_t(x)));
            LOGOS_TRY_VOID(arr->push_back(v, arena));
        }
        lw::AnyVal a;
        a.set_ref(arr);
        return a;
    }

    static Expected<lw::AnyVal> str_val(lw::Arena& arena, std::string_view x)
    {
        LOGOS_TRY(auto* str, lw::ArenaString::create(arena, x));
        lw::AnyVal v;
        v.set_ref(str);
        return v;
    }

    // An object's document as its image's bytes.
    static Expected<std::vector<uint8_t>> encode(const ObjDoc& o)
    {
        LOGOS_TRY(auto doc, lw::WritCtr::make(512 + o.sql.size() + o.name.size()));
        auto& arena = doc.arena();
        LOGOS_TRY(auto* map, lw::ObjectMap::create(arena, 32));
        LOGOS_TRY(auto kind, str_val(arena, o.kind));
        LOGOS_TRY_VOID(map->put("kind", kind, arena));
        LOGOS_TRY(auto name, str_val(arena, o.name));
        LOGOS_TRY_VOID(map->put("name", name, arena));
        LOGOS_TRY(auto schema, detail::dt_make_int(arena, int64_t(o.schema)));
        LOGOS_TRY_VOID(map->put("schema", schema, arena));
        LOGOS_TRY(auto ts, detail::dt_make_int(arena, int64_t(o.tablespace)));
        LOGOS_TRY_VOID(map->put("tablespace", ts, arena));
        LOGOS_TRY(auto refs, int_array(arena, o.refs));
        LOGOS_TRY_VOID(map->put("refs", refs, arena));
        LOGOS_TRY(auto ctrs, int_array(arena, o.containers));
        LOGOS_TRY_VOID(map->put("containers", ctrs, arena));
        LOGOS_TRY(auto sql, str_val(arena, o.sql));
        LOGOS_TRY_VOID(map->put("sql", sql, arena));
        if (o.pg_oid) {
            LOGOS_TRY(auto po, detail::dt_make_int(arena, int64_t(o.pg_oid)));
            LOGOS_TRY_VOID(map->put("pgoid", po, arena));
        }
        if (!o.owner.empty()) {
            LOGOS_TRY(auto a, int_array(arena, o.owner));
            LOGOS_TRY_VOID(map->put("owner", a, arena));
        }
        if (!o.defaults.empty()) {
            LOGOS_TRY(auto a, int_array(arena, o.defaults));
            LOGOS_TRY_VOID(map->put("defaults", a, arena));
        }
        if (!o.fk.empty()) {
            LOGOS_TRY(auto a, int_array(arena, o.fk));
            LOGOS_TRY_VOID(map->put("fk", a, arena));
        }
        if (!o.colorder.empty()) {
            LOGOS_TRY(auto a, int_array(arena, o.colorder));
            LOGOS_TRY_VOID(map->put("colorder", a, arena));
        }
        if (o.ixparent) {
            LOGOS_TRY(auto a, detail::dt_make_int(arena, int64_t(o.ixparent)));
            LOGOS_TRY_VOID(map->put("ixparent", a, arena));
        }
        if (o.ixinvalid) {
            LOGOS_TRY(auto a, detail::dt_make_int(arena, int64_t(1)));
            LOGOS_TRY_VOID(map->put("ixinvalid", a, arena));
        }
        if (!o.fkparent.empty()) {
            LOGOS_TRY(auto a, str_val(arena, o.fkparent));
            LOGOS_TRY_VOID(map->put("fkparent", a, arena));
        }
        if (!o.fkparts.empty()) {
            LOGOS_TRY(auto a, str_val(arena, o.fkparts));
            LOGOS_TRY_VOID(map->put("fkparts", a, arena));
        }
        if (!o.tgparent.empty()) {
            LOGOS_TRY(auto a, str_val(arena, o.tgparent));
            LOGOS_TRY_VOID(map->put("tgparent", a, arena));
        }
        if (!o.keytree.empty()) {
            LOGOS_TRY(auto a, str_val(arena, o.keytree));
            LOGOS_TRY_VOID(map->put("keytree", a, arena));
        }
        if (o.pkeys) {
            LOGOS_TRY(auto a, detail::dt_make_int(arena, int64_t(1)));
            LOGOS_TRY_VOID(map->put("pkeys", a, arena));
        }
        if (!o.trig.empty()) {
            LOGOS_TRY(auto a, int_array(arena, o.trig));
            LOGOS_TRY_VOID(map->put("trig", a, arena));
        }
        if (o.next_oid) {
            LOGOS_TRY(auto no, detail::dt_make_int(arena, int64_t(o.next_oid)));
            LOGOS_TRY_VOID(map->put("nextoid", no, arena));
        }
        if (o.datoid) {
            LOGOS_TRY(auto no, detail::dt_make_int(arena, int64_t(o.datoid)));
            LOGOS_TRY_VOID(map->put("datoid", no, arena));
        }
        if (!o.twophase.empty()) {
            LOGOS_TRY(auto a, int_array(arena, o.twophase));
            LOGOS_TRY_VOID(map->put("twophase", a, arena));
        }
        if (!o.locale.empty()) {
            LOGOS_TRY(auto lc, str_val(arena, o.locale));
            LOGOS_TRY_VOID(map->put("locale", lc, arena));
        }
        if (!o.superuser.empty()) {
            LOGOS_TRY(auto su, str_val(arena, o.superuser));
            LOGOS_TRY_VOID(map->put("superuser", su, arena));
        }
        if (o.rolowner) {
            LOGOS_TRY(auto ro, detail::dt_make_int(arena, int64_t(o.rolowner)));
            LOGOS_TRY_VOID(map->put("rolowner", ro, arena));
        }
        if (!o.role.empty()) {
            LOGOS_TRY(auto a, int_array(arena, o.role));
            LOGOS_TRY_VOID(map->put("role", a, arena));
        }
        if (!o.password.empty()) {
            LOGOS_TRY(auto pw, str_val(arena, o.password));
            LOGOS_TRY_VOID(map->put("password", pw, arena));
        }
        if (!o.config.empty()) {
            LOGOS_TRY(auto cf, str_val(arena, o.config));
            LOGOS_TRY_VOID(map->put("config", cf, arena));
        }
        if (!o.members.empty()) {
            LOGOS_TRY(auto a, int_array(arena, o.members));
            LOGOS_TRY_VOID(map->put("members", a, arena));
        }
        if (o.aclset) {
            LOGOS_TRY(auto one, detail::dt_make_int(arena, 1));
            LOGOS_TRY_VOID(map->put("aclset", one, arena));
        }
        if (!o.acl.empty()) {
            LOGOS_TRY(auto a, int_array(arena, o.acl));
            LOGOS_TRY_VOID(map->put("acl", a, arena));
        }
        if (!o.colacl.empty()) {
            LOGOS_TRY(auto a, int_array(arena, o.colacl));
            LOGOS_TRY_VOID(map->put("colacl", a, arena));
        }
        if (!o.defacl.empty()) {
            LOGOS_TRY(auto a, int_array(arena, o.defacl));
            LOGOS_TRY_VOID(map->put("defacl", a, arena));
        }
        if (!o.comments.empty()) {
            LOGOS_TRY(auto cm, str_val(arena, o.comments));
            LOGOS_TRY_VOID(map->put("comments", cm, arena));
        }
        if (!o.mvquery.empty()) {
            LOGOS_TRY(auto q, str_val(arena, o.mvquery));
            LOGOS_TRY_VOID(map->put("mvquery", q, arena));
        }
        if (o.mvnodata) {
            LOGOS_TRY(auto one, detail::dt_make_int(arena, 1));
            LOGOS_TRY_VOID(map->put("mvnodata", one, arena));
        }
        if (!o.keys.empty()) {
            LOGOS_TRY(auto a, int_array(arena, o.keys));
            LOGOS_TRY_VOID(map->put("keys", a, arena));
            LOGOS_TRY(auto n, str_val(arena, o.key_names));
            LOGOS_TRY_VOID(map->put("keynames", n, arena));
        }
        lw::AnyVal root;
        root.set_ref(map);
        doc.set_root(root);
        LOGOS_TRY(auto image, writ_image(doc));
        auto bytes = writ_image_bytes(image);
        return std::vector<uint8_t>(bytes.begin(), bytes.end());
    }

    static Expected<ObjDoc> decode(std::span<const uint8_t> bytes)
    {
        // Aligned for the image's words.
        std::vector<uint64_t> words((bytes.size() + 7) / 8);
        std::memcpy(words.data(), bytes.data(), bytes.size());
        LOGOS_TRY(auto doc, writ_load_image({reinterpret_cast<const uint8_t*>(words.data()), bytes.size()}));
        lw::Object root = doc.root_object();
        if (!root.is_map()) {
            return make_error(ErrorCode::CORRUPT_DATA, "a catalog object is not a map");
        }
        const auto& map = root.as_map();
        auto str = [&](std::string_view k) -> std::string {
            lw::Object o(map.get(k), nullptr);
            auto v = o.as_str();
            return v ? std::string(*v) : std::string();
        };
        auto num = [&](std::string_view k) -> uint64_t {
            lw::Object o(map.get(k), nullptr);
            auto v = o.as_i64();
            return v ? uint64_t(*v) : 0;
        };
        auto nums = [&](std::string_view k) {
            std::vector<uint64_t> r;
            lw::Object o(map.get(k), nullptr);
            if (o.is_array()) {
                const auto& a = o.as_array();
                for (uint64_t i = 0; i < a.size(); i++) {
                    lw::Object e(a.get(i), nullptr);
                    r.push_back(uint64_t(e.as_i64().value_or(0)));
                }
            }
            return r;
        };
        ObjDoc o;
        o.kind = str("kind");
        o.name = str("name");
        o.schema = num("schema");
        o.tablespace = num("tablespace");
        o.refs = nums("refs");
        o.containers = nums("containers");
        o.sql = str("sql");
        o.pg_oid = uint32_t(num("pgoid"));   // none in a store made before P-d
        o.owner = nums("owner");
        o.defaults = nums("defaults");
        o.fk = nums("fk");
        o.colorder = nums("colorder");
        o.ixparent = num("ixparent");
        o.ixinvalid = num("ixinvalid") != 0;
        o.keytree = str("keytree");
        o.tgparent = str("tgparent");
        o.fkparent = str("fkparent");
        o.fkparts = str("fkparts");
        o.pkeys = num("pkeys") != 0;
        o.trig = nums("trig");
        o.keys = nums("keys");
        o.key_names = str("keynames");
        o.next_oid = num("nextoid");
        o.datoid = uint32_t(num("datoid"));
        o.twophase = nums("twophase");
        o.superuser = str("superuser");
        o.locale = str("locale");
        o.rolowner = num("rolowner");
        o.role = nums("role");
        o.password = str("password");
        o.config = str("config");
        o.members = nums("members");
        o.aclset = num("aclset") != 0;
        o.acl = nums("acl");
        o.colacl = nums("colacl");
        o.defacl = nums("defacl");
        o.comments = str("comments");
        o.mvquery = str("mvquery");
        o.mvnodata = num("mvnodata") != 0;
        return o;
    }

    Expected<lw::WritCtr> name_doc(uint64_t oid, std::string_view kind)
    {
        LOGOS_TRY(auto doc, lw::WritCtr::make(256));
        auto& arena = doc.arena();
        LOGOS_TRY(auto* map, lw::ObjectMap::create(arena, 4));
        LOGOS_TRY(auto o, detail::dt_make_int(arena, int64_t(oid)));
        LOGOS_TRY_VOID(map->put("oid", o, arena));
        LOGOS_TRY(auto k, str_val(arena, kind));
        LOGOS_TRY_VOID(map->put("kind", k, arena));
        lw::AnyVal root;
        root.set_ref(map);
        doc.set_root(root);
        return doc;
    }

    // The class of an object's name: relations share one (pg_class's).
    static char name_class(std::string_view kind)
    {
        if (kind == "schema") return 'n';
        if (kind == "tablespace") return 't';
        if (kind == "database") return 'd';
        if (kind == "fkey") return 'c';   // FK1: named "<table's RID>:<name>" (a table's constraints)
        if (kind == "trigger") return 'g';   // F5: named "<table's RID>:<name>" (a table's triggers)
        if (kind == "policy") return 'y';    // G16: named "<table's RID>:<name>" (a table's policies)
        if (kind == "function") return 'p';   // named by its identity (function_identity)
        if (kind == "role") return 'a';       // G7: pg_authid's (schema 0)
        if (kind == "collation") return 'l';  // G15: pg_collation's names apart from the relations'
        if (kind == "extension") return 'x';  // E1: pg_extension's (schema 0: one name a database)
        if (kind == "tsparser") return 'S';   // FTS3: pg_ts_parser's, pg_ts_template's, pg_ts_dict's, pg_ts_config's
        if (kind == "tstemplate") return 'T';
        if (kind == "tsdict") return 'D';
        if (kind == "tsconfig") return 'C';
        if (kind == "dbattr") return 'b';     // CL5: named by the database's OID
        if (kind == "predefrole") return 'P'; // CL7: a predefined role's members, by its name
        return 'r';
    }

    Expected<U8StringView> dep_key(uint64_t referenced, uint64_t referencing)
    {
        const Value v = Value::of_int(TypeId::int8, int64_t(referenced));
        return tuple_key(std::span<const Value>(&v, 1), int64_t(referencing));
    }

    // G7b: an object's ACL from its document, its document's fields from an ACL.
    static std::shared_ptr<const Acl> acl_of_doc(const ObjDoc& o)
    {
        if (!o.aclset && o.colacl.empty()) return nullptr;
        auto a = std::make_shared<Acl>();
        auto item = [](const uint64_t* x) {
            return AclItem{x[0], x[1], uint32_t(x[2]), uint32_t(x[2] >> 32)};
        };
        if (o.aclset) {
            a->obj.emplace();
            for (size_t i = 0; i + 3 <= o.acl.size(); i += 3) a->obj->push_back(item(&o.acl[i]));
        }
        for (size_t i = 0; i + 4 <= o.colacl.size(); i += 4) a->cols[int16_t(o.colacl[i])].push_back(item(&o.colacl[i + 1]));
        return a;
    }
    static void doc_of_acl(ObjDoc& o, const Acl& a)
    {
        auto put = [](std::vector<uint64_t>& v, const AclItem& x) {
            v.insert(v.end(), {x.grantee, x.grantor, uint64_t(x.privs) | uint64_t(x.grants) << 32});
        };
        o.aclset = bool(a.obj);
        o.acl.clear();
        o.colacl.clear();
        if (a.obj) {
            for (const auto& x: *a.obj) put(o.acl, x);
        }
        for (const auto& [n, items]: a.cols) {
            for (const auto& x: items) {
                o.colacl.push_back(uint64_t(n));
                put(o.colacl, x);
            }
        }
    }
    static std::vector<DefaultAcl> default_acls_of_doc(const ObjDoc& o)
    {
        std::vector<DefaultAcl> r;
        for (size_t i = 0; i + 7 <= o.defacl.size(); i += 7) {
            const uint64_t* x = &o.defacl[i];
            if (r.empty() || r.back().role != x[0] || r.back().schema != x[1] || r.back().kind != char(x[2])) {
                r.push_back(DefaultAcl{x[0], x[1], char(x[2]), uint32_t(x[3]), {}});
            }
            r.back().items.push_back(AclItem{x[4], x[5], uint32_t(x[6]), uint32_t(x[6] >> 32)});
        }
        return r;
    }
    // get_user_default_acl: the owner's default privileges for the kind
    // (its global entry, else acldefault), the schema's entry's added; the
    // defaults themselves: none.
    void made_acl(ObjDoc& o) const
    {
        const char k = o.kind == "table" || o.kind == "view" ? 'r' : o.kind == "sequence" ? 's' : o.kind == "function" ? 'f'
                     : o.kind == "type" ? 'T' : 'n';
        const char dk = k == 's' ? 'S' : k;
        const DefaultAcl *glob = nullptr, *sch = nullptr;
        for (const auto& d: cat().default_acls) {
            if (d.role != o.rolowner || d.kind != dk) continue;
            if (!d.schema) glob = &d;
            else if (d.schema == o.schema && k != 'n') sch = &d;
        }
        if (!glob && !sch) return;
        const auto def = acl_default(k, o.rolowner);
        std::vector<AclItem> r = glob ? glob->items : def;
        if (sch) {
            for (const auto& x: sch->items) {
                acl_add(r, x.grantee, x.grantor, x.privs, false);
                for (auto& y: r) {
                    if (y.grantee == x.grantee && y.grantor == x.grantor) y.grants |= x.grants;
                }
            }
        }
        auto sorted = [](std::vector<AclItem> v) {
            std::ranges::sort(v, {}, [](const AclItem& a) { return std::tuple(a.grantee, a.grantor, a.privs, a.grants); });
            return v;
        };
        if (sorted(r) == sorted(def)) return;
        Acl a;
        a.obj = std::move(r);
        doc_of_acl(o, a);
    }

    // An object made: its document (its OID the RID given), its name, the
    // reverse entries of its references.
    // A temporary relation's (its schema the session's) and the session's
    // temporary schema are the session store's (SS-2), their RIDs past TempBase.
    Expected<uint64_t> add_object(const ObjDoc& made, bool tmp = false)
    {
        ObjDoc o = made;
        if (!o.rolowner && owned_kind(o.kind)) o.rolowner = creator;
        if (!o.aclset && owned_kind(o.kind) && !cat().default_acls.empty()) made_acl(o);   // G7b
        tmp = tmp || temp_id(o.schema);
        if (!o.pg_oid) {
            LOGOS_TRY(o.pg_oid, alloc_pg_oid(tmp));
        }
        LOGOS_TRY(auto bytes, encode(o));
        LOGOS_TRY(auto c, objs(tmp ? TempBase : 0));
        LOGOS_TRY(uint64_t oid, catch_as_error([&]{ return c.objects->append(bytes); }));
        if (tmp) oid += TempBase;
        name_pg_oid(oid, o.pg_oid);
        // CL5: a database's attributes are its owner's and ACL (no object's).
        if (o.rolowner && o.kind != "dbattr") wcat().owners[oid] = o.rolowner;
        if (auto a = o.kind == "dbattr" ? nullptr : acl_of_doc(o)) wcat().acls[oid] = std::move(a);
        if (!o.comments.empty()) wcat().comments[oid] = std::make_shared<const ObjectComments>(comments_of_text(o.comments));
        LOGOS_TRY(auto nd, name_doc(oid, o.kind));
        LOGOS_TRY(auto img, key(name_key(o.schema, name_class(o.kind), o.name)));
        LOGOS_TRY(auto r, writ_upsert(*c.names, img.view(), nd));
        (void)r;
        for (uint64_t ref: o.refs) {
            LOGOS_TRY(auto k, dep_key(ref, oid));
            LOGOS_TRY_VOID(catch_as_error([&]{ c.depends->upsert(k); }));
        }
        return oid;
    }

    // FK1: a foreign key's document fields: (match, on_delete, on_update,
    // deferrable, deferred, validated (bit 0; bit 1: NOT ENFORCED), n, the child's n attnums, the parent's
    // n, m, ON DELETE SET's m attnums).
    static std::vector<uint64_t> fk_ints(const ForeignKey& fk)
    {
        std::vector<uint64_t> r{uint64_t(fk.match), uint64_t(fk.on_delete), uint64_t(fk.on_update),
                                fk.deferrable, fk.deferred, uint64_t(fk.validated) | (fk.enforced ? 0u : 2u), fk.cols.size()};
        for (int16_t c: fk.cols) r.push_back(uint64_t(c));
        for (int16_t c: fk.parent_cols) r.push_back(uint64_t(c));
        r.push_back(fk.delete_set_cols.size());
        for (int16_t c: fk.delete_set_cols) r.push_back(uint64_t(c));
        return r;
    }

    static std::vector<uint64_t> trigger_ints(const Trigger& tr)
    {
        std::vector<uint64_t> r{uint64_t(tr.timing), tr.events, tr.row, uint64_t(tr.enabled), tr.update_cols.size()};
        for (int16_t c: tr.update_cols) r.push_back(uint64_t(c));
        return r;
    }

    ObjDoc trigger_doc(uint64_t schema, uint64_t rel, const Trigger& tr, std::string sql)
    {
        ObjDoc o{.kind = "trigger", .name = std::format("{}:{}", rel, tr.name), .schema = schema,
                 .tablespace = DefaultTablespaceOid, .refs = {schema, rel, tr.fn}, .sql = std::move(sql)};
        if (tr.builtin) o.refs.pop_back();   // FTS2: a built-in function's: no object
        o.trig = trigger_ints(tr);
        o.tgparent = tr.parent;   // P1c3
        return o;
    }

    // G16: a policy's document: its command, permissive, its roles (n, RIDs)
    // in `trig`; its expressions its SQL's (CREATE POLICY's).
    ObjDoc policy_doc(uint64_t schema, uint64_t rel, const Policy& pol, std::string sql)
    {
        ObjDoc o{.kind = "policy", .name = std::format("{}:{}", rel, pol.name), .schema = schema,
                 .tablespace = DefaultTablespaceOid, .refs = {schema, rel}, .sql = std::move(sql)};
        o.refs.insert(o.refs.end(), pol.refs.begin(), pol.refs.end());
        o.trig = {uint64_t(pol.cmd), pol.permissive, pol.roles.size()};
        o.trig.insert(o.trig.end(), pol.roles.begin(), pol.roles.end());
        return o;
    }

    Expected<void> attach_policy(uint64_t oid, const ObjDoc& o)
    {
        auto bad = [&] { return make_error(ErrorCode::CORRUPT_DATA, "policy {}: its document", o.name); };
        if (o.refs.size() < 2 || o.trig.size() < 3 || o.trig.size() != 3 + o.trig[2]) return bad();
        auto t = wtable_of_rid(o.refs[1]);
        if (!t) return make_error(ErrorCode::CORRUPT_DATA, "policy {}: its table", o.name);
        Policy pol;
        pol.oid = oid;
        const auto colon = o.name.find(':');
        pol.name = colon == std::string::npos ? o.name : o.name.substr(colon + 1);
        pol.cmd = char(o.trig[0]);
        pol.permissive = o.trig[1];
        pol.roles.assign(o.trig.begin() + 3, o.trig.end());
        pol.refs.assign(o.refs.begin() + 2, o.refs.end());
        LOGOS_TRY(auto stmts, parse_sql(o.sql));
        if (stmts.size() != 1 || stmts[0]->kind != ast::SK::policy || !stmts[0]->policy) return bad();
        const auto& d = *stmts[0]->policy;
        pol.using_ = d.using_text;
        pol.check = d.check_text;
        pol.using_expr = d.using_;
        pol.check_expr = d.check;
        auto at = std::ranges::lower_bound(t->policies, pol.name, {}, &Policy::name);
        t->policies.insert(at, std::move(pol));
        return {};
    }

    // The triggers of the table or view `key`, to be written; its schema and OID.
    std::vector<Trigger>* wtriggers(std::string_view key, uint64_t& schema, uint64_t& rel)
    {
        if (cat().tables.contains(key)) {
            auto t = wtable(key);
            schema = t->schema;
            rel = t->oid;
            return &t->triggers;
        }
        auto v = wcat().views.find(key);
        if (v == wcat().views.end()) return nullptr;
        schema = v->second.schema;
        rel = v->second.oid;
        return &v->second.triggers;
    }

    // A trigger's document onto its table (a load): its WHEN and arguments
    // from its CREATE TRIGGER.
    Expected<void> attach_trigger(uint64_t oid, const ObjDoc& o)
    {
        auto bad = [&] { return make_error(ErrorCode::CORRUPT_DATA, "trigger {}: its document", o.name); };
        if (o.refs.size() < 2 || o.trig.size() < 5 || o.trig.size() != 5 + o.trig[4]) return bad();
        auto t = wtable_of_rid(o.refs[1]);
        View* view = nullptr;
        if (!t) {
            for (auto& [k, v]: wcat().views) {
                if (v.oid == o.refs[1]) view = &v;
            }
        }
        if (!t && !view) return make_error(ErrorCode::CORRUPT_DATA, "trigger {}: its relation", o.name);
        Trigger tr;
        tr.oid = oid;
        const auto colon = o.name.find(':');
        tr.name = colon == std::string::npos ? o.name : o.name.substr(colon + 1);
        tr.fn = o.refs.size() > 2 ? o.refs[2] : 0;
        tr.timing = char(o.trig[0]);
        tr.events = uint8_t(o.trig[1]);
        tr.row = o.trig[2];
        tr.enabled = char(o.trig[3]);
        tr.parent = o.tgparent;   // P1c3
        for (size_t i = 0; i < o.trig[4]; i++) {
            tr.update_cols.push_back(int16_t(o.trig[5 + i]));
            if (t && column_at(*t, tr.update_cols.back()) < 0) return bad();
        }
        LOGOS_TRY(auto stmts, parse_sql(o.sql));
        if (stmts.size() != 1 || stmts[0]->kind != ast::SK::create_trigger || !stmts[0]->trig) return bad();
        tr.when = stmts[0]->trig->when_text;
        tr.args = stmts[0]->trig->args;
        if (o.refs.size() == 2) {
            // FTS2: a built-in trigger function's, by its name.
            tr.builtin = builtin_trigger_function(stmts[0]->trig->fn_schema, stmts[0]->trig->fn_name);
            if (!tr.builtin) return bad();
        }
        auto& trs = t ? t->triggers : view->triggers;
        auto at = std::ranges::lower_bound(trs, tr.name, {}, &Trigger::name);
        trs.insert(at, std::move(tr));
        return {};
    }

    std::shared_ptr<Table> wtable_of_rid(uint64_t rid)
    {
        for (auto& [k, t]: wcat().tables) {
            if (t->oid == rid) return wtable(k);
        }
        return nullptr;
    }

    // A foreign key's document onto its table (a load).
    Expected<void> attach_fkey(uint64_t oid, const ObjDoc& o)
    {
        auto bad = [&] { return make_error(ErrorCode::CORRUPT_DATA, "foreign key {}: its document", o.name); };
        if (o.refs.size() < 3 || o.fk.size() < 8) return bad();
        auto t = wtable_of_rid(o.refs[1]);
        std::shared_ptr<const Table> parent;
        for (const auto& [k, x]: wcat().tables) {
            if (x->oid == o.refs[2]) parent = x;
        }
        if (!t || !parent) return make_error(ErrorCode::CORRUPT_DATA, "foreign key {}: its tables", o.name);
        if (parent->oid == t->oid) parent = t;
        ForeignKey fk;
        fk.oid = oid;
        const auto colon = o.name.find(':');
        fk.name = colon == std::string::npos ? o.name : o.name.substr(colon + 1);
        fk.parent = o.refs[2];
        fk.match = char(o.fk[0]);
        fk.on_delete = char(o.fk[1]);
        fk.on_update = char(o.fk[2]);
        fk.deferrable = o.fk[3];
        fk.deferred = o.fk[4];
        fk.validated = o.fk[5] & 1;
        fk.enforced = !(o.fk[5] & 2);
        const size_t n = o.fk[6];
        if (o.fk.size() < 8 + 2 * n) return bad();
        for (size_t i = 0; i < n; i++) {
            fk.cols.push_back(int16_t(o.fk[7 + i]));
            fk.parent_cols.push_back(int16_t(o.fk[7 + n + i]));
            if (column_at(*t, fk.cols.back()) < 0 || column_at(*parent, fk.parent_cols.back()) < 0) return bad();
        }
        const size_t m = o.fk[7 + 2 * n];
        if (o.fk.size() != 8 + 2 * n + m) return bad();
        for (size_t i = 0; i < m; i++) fk.delete_set_cols.push_back(int16_t(o.fk[8 + 2 * n + i]));
        fk.sql = o.sql;
        fk.parent_fk = o.fkparent;   // P1c4
        apply_fkparts(fk, o.fkparts);
        t->fkeys.push_back(std::move(fk));
        return {};
    }

    Expected<ObjDoc> object(uint64_t oid)
    {
        std::vector<uint8_t> bytes;
        LOGOS_TRY(auto c, objs(oid));
        LOGOS_TRY(bool found, catch_as_error([&]{
            return c.objects->read(c.rid, [&](std::span<const uint8_t> row) { bytes.assign(row.begin(), row.end()); });
        }));
        if (!found) {
            return make_error(ErrorCode::CORRUPT_DATA, "no catalog object of OID {}", oid);
        }
        return decode(bytes);
    }

    // G7: a role's document fields: role_ints' (flags: super, inherit,
    // createrole, createdb, login, replication, bypassrls, a password, a valid
    // until; the connection limit + 1; the valid until), members (member,
    // grantor, admin | inherit << 1 | set << 2, OID).
    static std::vector<uint64_t> role_ints(const Role& r)
    {
        const uint64_t flags = uint64_t(r.super) | uint64_t(r.inherit) << 1 | uint64_t(r.createrole) << 2 | uint64_t(r.createdb) << 3
                             | uint64_t(r.login) << 4 | uint64_t(r.replication) << 5 | uint64_t(r.bypassrls) << 6
                             | uint64_t(r.password.has_value()) << 7 | uint64_t(r.valid_until.has_value()) << 8;
        return {flags, uint64_t(int64_t(r.connlimit) + 1), uint64_t(r.valid_until.value_or(0))};
    }

    static ObjDoc role_doc(const Role& r)
    {
        ObjDoc o{.kind = "role", .name = r.name};
        o.role = role_ints(r);
        o.password = r.password.value_or("");
        for (const auto& c: r.config) o.config += (o.config.empty() ? "" : "\n") + c;
        for (const auto& m: r.members) {
            o.members.insert(o.members.end(), {m.member, m.grantor, uint64_t(m.admin) | uint64_t(m.inherit) << 1 | uint64_t(m.set) << 2, m.pg_oid});
        }
        return o;
    }

    // CL5: a database's attributes as their document: the owner, the ACL in
    // the object's fields; flags (allow connections 1, template 2) and the
    // connection limit as `role`'s; the settings '\n' between, a role's
    // "<RID>\t" before.
    static ObjDoc dbattr_doc(const DbAttrs& a)
    {
        ObjDoc o{.kind = "dbattr", .name = std::to_string(a.datoid)};
        o.datoid = a.datoid;
        o.rolowner = a.owner;
        if (a.acl) doc_of_acl(o, *a.acl);
        o.role = {uint64_t(a.allowconn) | uint64_t(a.istemplate) << 1, uint64_t(int64_t(a.connlimit))};
        auto line = [&](std::string s) { o.config += (o.config.empty() ? "" : "\n") + s; };
        for (const auto& c: a.config) line(c);
        for (const auto& [r, cs]: a.role_config) {
            for (const auto& c: cs) line(std::format("{}\t{}", r, c));
        }
        return o;
    }

    static Expected<DbAttrsP> dbattr_of_doc(uint64_t rid, const ObjDoc& o)
    {
        if (o.role.size() != 2) return make_error(ErrorCode::CORRUPT_DATA, "database attributes {}: their fields", o.name);
        auto a = std::make_shared<DbAttrs>();
        a->rid = rid;
        a->datoid = o.datoid;
        a->owner = o.rolowner;
        a->acl = acl_of_doc(o);
        a->allowconn = o.role[0] & 1;
        a->istemplate = o.role[0] & 2;
        a->connlimit = int32_t(int64_t(o.role[1]));
        std::string_view s = o.config;
        while (!s.empty()) {
            const auto nl = s.find('\n');
            std::string_view l = s.substr(0, nl);
            s = nl == s.npos ? std::string_view{} : s.substr(nl + 1);
            if (const auto tab = l.find('\t'); tab != l.npos) {
                uint64_t r = 0;
                std::from_chars(l.data(), l.data() + tab, r);
                a->role_config[r].emplace_back(l.substr(tab + 1));
            }
            else {
                a->config.emplace_back(l);
            }
        }
        return DbAttrsP(std::move(a));
    }

    static Expected<RoleP> role_of_doc(uint64_t rid, const ObjDoc& o)
    {
        if (o.role.size() < 3 || o.members.size() % 4) return make_error(ErrorCode::CORRUPT_DATA, "role {}: its attributes", o.name);
        auto r = std::make_shared<Role>();
        r->name = o.name;
        r->oid = rid;
        const uint64_t f = o.role[0];
        r->super = f & 1;
        r->inherit = f & 2;
        r->createrole = f & 4;
        r->createdb = f & 8;
        r->login = f & 16;
        r->replication = f & 32;
        r->bypassrls = f & 64;
        if (f & 128) r->password = o.password;
        r->connlimit = int32_t(int64_t(o.role[1]) - 1);
        if (f & 256) r->valid_until = int64_t(o.role[2]);
        for (size_t at = 0; at < o.config.size();) {
            const auto nl = o.config.find('\n', at);
            r->config.push_back(o.config.substr(at, nl == std::string::npos ? std::string::npos : nl - at));
            at = nl == std::string::npos ? o.config.size() : nl + 1;
        }
        for (size_t i = 0; i < o.members.size(); i += 4) {
            Role::Member m;
            m.member = o.members[i];
            m.grantor = o.members[i + 1];
            m.admin = o.members[i + 2] & 1;
            m.inherit = o.members[i + 2] & 2;
            m.set = o.members[i + 2] & 4;
            m.pg_oid = uint32_t(o.members[i + 3]);
            r->members.push_back(m);
        }
        return RoleP(r);
    }

    // An object dropped: its document, its name, its references' reverse entries.
    Expected<void> remove_object(uint64_t oid)
    {
        LOGOS_TRY(auto o, object(oid));
        LOGOS_TRY(auto c, objs(oid));
        for (uint64_t ref: o.refs) {
            LOGOS_TRY(auto k, dep_key(ref, oid));
            LOGOS_TRY_VOID(catch_as_error([&]{ c.depends->remove(k); }));
        }
        LOGOS_TRY(auto img, key(name_key(o.schema, name_class(o.kind), o.name)));
        LOGOS_TRY_VOID(catch_as_error([&]{ c.names->remove_key(img.view()); }));
        LOGOS_TRY_VOID(catch_as_error([&]{ c.objects->remove(c.rid); }));
        wcat().owners.erase(oid);
        wcat().acls.erase(oid);
        wcat().comments.erase(oid);
        if (auto it = wcat().pg_of.find(oid); it != wcat().pg_of.end()) {
            wcat().rid_of.erase(it->second);
            wcat().pg_of.erase(it);
        }
        return {};
    }

    // PostgreSQL's OIDs (docs/sql-pg-compat-design.md, P4): 32 bits, apart
    // from the RIDs; the next after the last given, wrapping around past 2^32
    // to FirstNormalOid, the OIDs in use skipped (PostgreSQL's GetNewOid).
    // A document's keys: (kind, name, OID).
    static Expected<std::vector<std::tuple<char, std::string, uint32_t>>> keys_of(const ObjDoc& o)
    {
        std::vector<std::tuple<char, std::string, uint32_t>> r;
        size_t at = 0;
        for (size_t i = 0; i + 1 < o.keys.size(); i += 2) {
            const size_t colon = o.key_names.find(':', at);
            if (colon == std::string::npos) return make_error(ErrorCode::CORRUPT_DATA, "object {}: its keys' names", o.name);
            size_t len = 0;
            for (size_t j = at; j < colon; j++) len = len * 10 + size_t(o.key_names[j] - '0');
            if (colon + 1 + len > o.key_names.size()) return make_error(ErrorCode::CORRUPT_DATA, "object {}: its keys' names", o.name);
            r.emplace_back(char(o.keys[i]), o.key_names.substr(colon + 1, len), uint32_t(o.keys[i + 1]));
            at = colon + 1 + len;
        }
        return r;
    }

    // The keys a relation has (catalog_relations.cpp names them so): its row
    // type and array type; a table's unique keys' constraints (and index, when
    // no index object is), CHECKs, NOT NULLs, defaults.
    std::vector<std::pair<char, std::string>> wanted_keys(const Table* t, const UserType* u = nullptr)
    {
        // Sorted (assign_keys compares them with the catalog's, in its order;
        // S-R3: a view's were not, its row type renumbered at each DDL).
        std::vector<std::pair<char, std::string>> r{{'a', ""}, {'t', ""}};
        if (u && u->kind == 'r') {
            // G14: a range's multirange type and its array's ('M' < 'a' < 'm' < 't').
            r = {{'M', ""}, {'a', ""}, {'m', ""}, {'t', ""}};
        }
        if (!t) return r;
        for (const auto& u: t->uniques) {
            r.emplace_back('c', u.name);
            if (!wcat().indexes.contains(rel_key(t->schema, u.name))) r.emplace_back('i', u.name);
        }
        for (const auto& k: t->checks) r.emplace_back('c', k.name);
        std::vector<bool> nn(t->cols.size());
        for (size_t i = 0; i < t->cols.size(); i++) nn[i] = t->cols[i].not_null;
        for (const auto& u: t->uniques) {
            if (!u.primary) continue;
            for (int col: u.cols) nn[size_t(col)] = true;
        }
        for (size_t i = 0; i < t->cols.size(); i++) {
            if (nn[i]) r.emplace_back('n', t->cols[i].nn_name.empty() ? std::format("{}_{}_not_null", t->name, t->cols[i].name) : t->cols[i].nn_name);
            // An identity's: none (SQ3); a generated column's expression's (G4).
            if ((t->cols[i].default_ && !t->cols[i].identity) || t->cols[i].generated) r.emplace_back('d', t->cols[i].name);
        }
        std::ranges::sort(r);
        r.erase(std::unique(r.begin(), r.end()), r.end());
        return r;
    }

    // Before a commit that changed the catalog: every relation's keys given
    // OIDs (kept for the keys it had), written to its document; a dropped
    // one's forgotten.
    Expected<void> assign_keys()
    {
        auto& c = wcat();
        std::set<uint64_t> live;
        auto one = [&](uint64_t rid, const Table* t, const UserType* u = nullptr) -> Expected<void> {
            live.insert(rid);
            const auto want = wanted_keys(t, u);
            auto lo = c.key_oids.lower_bound({rid, '\0', std::string()});
            std::vector<std::pair<char, std::string>> have;
            for (auto it = lo; it != c.key_oids.end() && std::get<0>(it->first) == rid; ++it) {
                have.emplace_back(std::get<1>(it->first), std::get<2>(it->first));
            }
            if (have == want) return {};
            std::map<std::pair<char, std::string>, uint32_t> next;
            for (auto it = lo; it != c.key_oids.end() && std::get<0>(it->first) == rid;) {
                std::pair<char, std::string> k{std::get<1>(it->first), std::get<2>(it->first)};
                if (std::ranges::binary_search(want, k)) next.emplace(std::move(k), it->second);
                else c.key_oid_set.erase(it->second);
                it = c.key_oids.erase(it);
            }
            for (const auto& k: want) {
                if (next.contains(k)) continue;
                LOGOS_TRY(uint32_t pg, alloc_pg_oid(temp_id(rid)));
                c.key_oid_set.insert(pg);
                next.emplace(k, pg);
            }
            LOGOS_TRY(auto o, object(rid));
            o.keys.clear();
            o.key_names.clear();
            for (const auto& [k, pg]: next) {
                c.key_oids[{rid, k.first, k.second}] = pg;
                o.keys.push_back(uint64_t(uint8_t(k.first)));
                o.keys.push_back(pg);
                o.key_names += std::format("{}:{}", k.second.size(), k.second);
            }
            LOGOS_TRY(auto bytes, encode(o));
            return obj_update(rid, bytes);
        };
        for (const auto& [k, t]: c.tables) {
            LOGOS_TRY_VOID(one(t->oid, t.get()));
        }
        for (const auto& [k, v]: c.views) {
            LOGOS_TRY_VOID(one(v.oid, nullptr));
        }
        for (const auto& [k, u]: c.types) {   // G3: its array type's
            LOGOS_TRY_VOID(one(u->oid, nullptr, u.get()));
        }
        for (auto it = c.key_oids.begin(); it != c.key_oids.end();) {
            if (live.contains(std::get<0>(it->first))) { ++it; continue; }
            c.key_oid_set.erase(it->second);
            it = c.key_oids.erase(it);
        }
        // The OID counter (S-R9): the database object's (RID 1), when the
        // database is written (T-R1: a statement of temporary relations only
        // has no writer of it; their OIDs are the session's range, not the
        // counter, and a catalog read again after a ROLLBACK has a counter
        // the object of a new database does not keep yet).
        if (c.next_pg != c.written_next_pg && writing()) {
            LOGOS_TRY(auto o, object(1));
            o.next_oid = c.next_pg;
            LOGOS_TRY(auto bytes, encode(o));
            LOGOS_TRY_VOID(catch_as_error([&]{ objects->update(1, bytes); }));
            c.written_next_pg = c.next_pg;
        }
        return {};
    }

    Expected<uint32_t> alloc_pg_oid(bool tmp = false)
    {
        std::lock_guard lock(key_mutex);
        if (tmp) {
            // The session's range (SS-2): the database's counter is far below it.
            auto* s = ts();
            for (uint32_t tries = 0; s && tries < s->pg_end - s->pg_first; tries++) {
                const uint32_t o = s->next_pg;
                s->next_pg = s->next_pg + 1 == s->pg_end ? s->pg_first : s->next_pg + 1;
                if (!wcat().rid_of.contains(o) && !key_of.contains(o) && !wcat().key_oid_set.contains(o)) return o;
            }
            return sql_error("54000", "no OID is free for the session's temporary objects");
        }
        for (uint64_t tries = 0; tries < (uint64_t(1) << 32); tries++) {
            const uint32_t o = wcat().next_pg;
            wcat().next_pg = wcat().next_pg == UINT32_MAX ? FirstNormalOid : wcat().next_pg + 1;
            if (o >= FirstNormalOid && !wcat().rid_of.contains(o) && !key_of.contains(o) && !wcat().key_oid_set.contains(o)) return o;
        }
        return sql_error("54000", std::format("no OID is free: {} objects", (uint64_t(1) << 32) - FirstNormalOid));
    }

    void name_pg_oid(uint64_t rid, uint32_t pg)
    {
        wcat().pg_of[rid] = pg;
        wcat().rid_of[pg] = rid;
    }

    // The containers an object's document records: the next number after them.
    void saw_containers(const ObjDoc& o)
    {
        for (uint64_t c: o.containers) {
            wcat().next_ctr = std::max(wcat().next_ctr, c + 1);
        }
    }

    // The catalog from the snapshot's container.
    Expected<void> load();
};

namespace {
std::atomic<bool> no_sync_stores{false};
std::atomic<bool> no_sync_points{false};
// The stores' parameters with the process's no_sync.
SWMRParams store_params(SWMRParams p = {})
{
    if (no_sync_stores.load(std::memory_order_relaxed)) p.no_sync();
    return p;
}
}

void set_store_no_sync(bool on, bool points) noexcept
{
    no_sync_stores.store(on, std::memory_order_relaxed);
    no_sync_points.store(on && points, std::memory_order_relaxed);
}
bool store_no_sync_points() noexcept { return no_sync_points.load(std::memory_order_relaxed); }
bool store_no_sync() noexcept { return no_sync_stores.load(std::memory_order_relaxed); }

Expected<std::unique_ptr<Storage>> Storage::create(std::string oltp_path, bool oltp_temp, StoreKind kind)
{
    static std::once_flag init;
    std::call_once(init, []{ InitMemoriaExplicit(); });

    std::unique_ptr<Storage> s(new Storage());
    s->impl_ = std::make_unique<Impl>(Storage::Shared::make()); s->impl_->self = &*s;
    auto& m = *s->impl_;
    LOGOS_TRY_VOID(catch_as_error([&]{
        if (!oltp_path.empty()) {
            m.sh->path = oltp_path;
            m.sh->oltp_temp = oltp_temp;
            // 4 MiB, grown as the data needs (docs/swmr-file-growth-design.md;
            // A-R7: 64 MiB at once was a server's of many small databases'
            // space each, at the same costs: 300k rows, writers' tps).
            if (kind == StoreKind::swmr) {
                // Block counters (COUNTERS), branches (docs/sql-branches-design.md).
                m.sh->swmr = create_lite_swmr_store(U8String(oltp_path), store_params(SWMRParams(4)));
                m.sh->hub = m.sh->swmr->reader_hub();
            }
            else {
                m.sh->oltp = create_oltp_store(U8String(oltp_path), store_params(SWMRParams(4)));
                m.sh->oltp->set_async(false);
                m.sh->hub = m.sh->oltp->reader_hub();
            }
            m.sh->fiber_waits = true;
            m.owriter = m.sh->begin_writer();
        }
        else {
            m.store = create_memory_store();
            m.snp = store::internal::branch(*m.store->master());
        }
        memoria::create(m.wsnp_of(ObjectsCtr), Objects(), ctr_id(ObjectsCtr));
        memoria::create(m.wsnp(), Names(WritKey::of<Varchar>(), WritDoc()), ctr_id(NamesCtr));
        memoria::create(m.wsnp_of(DependsCtr), Depends(), ctr_id(DependsCtr));
        m.find_catalog();
    }));

    // The bootstrap: the system objects at their fixed OIDs (T7).
    const ObjDoc system[] = {
        {.kind = "database", .name = "memoria"},
        {.kind = "tablespace", .name = "pg_default", .refs = {DatabaseOid}},
        {.kind = "schema", .name = "pg_catalog", .refs = {DatabaseOid}},
        {.kind = "schema", .name = "public", .refs = {DatabaseOid}},
        {.kind = "schema", .name = "information_schema", .refs = {DatabaseOid}},
    };
    const uint64_t oids[] = {DatabaseOid, DefaultTablespaceOid, PgCatalogOid, PublicOid, InformationSchemaOid};
    for (size_t i = 0; i < std::size(system); i++) {
        ObjDoc o = system[i];
        o.pg_oid = system_pg_oid(oids[i]);
        // initdb's comment on public (pg_dump writes COMMENT ON SCHEMA public IS '' without it).
        if (oids[i] == PublicOid) o.comments = text_of_comments(ObjectComments{{{'o', std::string()}, "standard public schema"}});
        LOGOS_TRY(uint64_t oid, m.add_object(o));
        if (oid != oids[i]) {
            return make_error(ErrorCode::CORRUPT_DATA, "the system object {} has OID {}, not {}", system[i].name, oid, oids[i]);
        }
    }
    m.wcat().schemas.emplace("pg_catalog", PgCatalogOid);
    m.wcat().schemas.emplace("public", PublicOid);
    m.wcat().schemas.emplace("information_schema", InformationSchemaOid);
    LOGOS_TRY_VOID(catch_as_error([&]{
        if (m.is_oltp()) {
            store::internal::commit(m.owriter);
        }
        else {
            store::internal::commit(m.snp);
            m.snp->set_as_master();
        }
    }));
    m.sh->commits++;
    m.drop_branch();
    if (m.is_oltp()) {
        LOGOS_TRY_VOID(catch_as_error([&]{
            if (m.sh->swmr) m.sh->swmr->flush();
            m.sh->durable_view = m.sh->open_head();
        }));
        m.sh->durable = m.sh->commits;
    }
    m.keep_committed(s->version_);
    LOGOS_TRY_VOID(attach_catalog_relations(*s));
    return std::move(s);
}

namespace {
void finish_resets(Storage::Impl& m);
}

Expected<std::unique_ptr<Storage>> Storage::open(std::string path, StoreKind kind)
{
    std::error_code ec;
    // The path resolved now, symbolic links followed: a save writes the file
    // they point to, where the open was (review Q-R15: the link was replaced
    // by a file, a loop taken for a new database, a relative path resolved
    // against the working directory of the save).
    {
        namespace fs = std::filesystem;
        const bool there = fs::exists(fs::symlink_status(path, ec)) && !ec;
        ec.clear();
        const fs::path resolved = there ? fs::canonical(path, ec) : fs::weakly_canonical(fs::absolute(path, ec), ec);
        if (ec) {
            return make_error(ErrorCode::IO, "{}: the database's path cannot be resolved: {}", path, ec.message());
        }
        path = resolved.string();
    }
    // The files of saves a crash cut short (<path>.tmp.<pid>.<n> of a process
    // no longer running): removed (Q-R39: each kill -9 during a save left up
    // to a whole database beside it, for good). A live process's, another
    // host's process reusing the number, or a name of another form is kept.
    {
        namespace fs = std::filesystem;
        const fs::path p(path);
        const std::string prefix = p.filename().string() + ".tmp.";
        std::error_code dec;
        for (fs::directory_iterator it(p.parent_path().empty() ? fs::path(".") : p.parent_path(), dec), end; !dec && it != end;
             it.increment(dec)) {
            const std::string name = it->path().filename().string();
            if (!name.starts_with(prefix)) continue;
            const std::string_view rest = std::string_view(name).substr(prefix.size());
            const size_t dot = rest.find('.');
            if (dot == 0 || dot == std::string_view::npos || dot + 1 == rest.size()) continue;
            const auto digits = [](std::string_view x) { return std::ranges::all_of(x, [](char c) { return c >= '0' && c <= '9'; }); };
            if (!digits(rest.substr(0, dot)) || !digits(rest.substr(dot + 1)) || dot > 9) continue;
            const pid_t pid = pid_t(std::stol(std::string(rest.substr(0, dot))));
            if (pid <= 0 || pid == ::getpid()) continue;
            if (::kill(pid, 0) == 0 || errno != ESRCH) continue;
            std::error_code rec;
            fs::remove(it->path(), rec);
        }
    }
    // A new database's file is made at its first checkpoint, beside it: its
    // directory must take files now, not first then, when the data would be
    // lost (Q-R10). (An existing file in a read-only directory is read.)
    if (!std::filesystem::exists(path, ec)) {
        const auto dir = std::filesystem::path(path).parent_path();
        const std::string d = dir.empty() ? std::string(".") : dir.string();
        if (::access(d.c_str(), W_OK | X_OK) != 0) {
            return make_error(ErrorCode::IO, "{}: the database's directory {} cannot be written: {}", path, d, std::strerror(errno));
        }
    }
    if (!std::filesystem::exists(path, ec) && kind != StoreKind::memory) {
        return create(std::move(path), false, kind);
    }
    if (!std::filesystem::exists(path, ec)) {
        LOGOS_TRY(auto s, create());
        s->impl_->sh->path = std::move(path);
        s->impl_->sh->dirty = true;   // the file made when the database is closed, or at a checkpoint
        return std::move(s);
    }
    static std::once_flag init;
    std::call_once(init, []{ InitMemoriaExplicit(); });
    LOGOS_TRY(bool is_oltp, catch_as_error([&]{ return is_oltp_store(U8String(path)); }));
    LOGOS_TRY(bool is_swmr, catch_as_error([&]{ return !is_oltp && is_lite_swmr_store(U8String(path)); }));
    // A raw partition with no store yet (docs/raw-device-design.md): the
    // store is made on it, as on a file not there.
    if (!is_oltp && !is_swmr && kind != StoreKind::memory && std::filesystem::is_block_file(path, ec)) {
        return create(std::move(path), false, kind);
    }
    if (is_oltp || is_swmr) {
        std::unique_ptr<Storage> s(new Storage());
        s->impl_ = std::make_unique<Impl>(Storage::Shared::make()); s->impl_->self = &*s;
        auto& m = *s->impl_;
        m.sh->path = std::move(path);
        LOGOS_TRY_VOID(catch_as_error([&]{
            if (is_swmr) {
                m.sh->swmr = open_lite_swmr_store(U8String(m.sh->path), store_params());
                m.sh->hub = m.sh->swmr->reader_hub();
                finish_resets(m);
            }
            else {
                m.sh->oltp = open_oltp_store(U8String(m.sh->path), store_params());
                m.sh->oltp->set_async(false);
                m.sh->hub = m.sh->oltp->reader_hub();
            }
            m.sh->fiber_waits = true;
            m.sh->durable_view = m.sh->open_head();
        }));
        LOGOS_TRY_VOID(m.open_view());
        if (!m.objects || !m.names || !m.depends) {
            m.drop_branch();
            return make_error(ErrorCode::INVALID_ARGUMENT, "{} is a Memoria store with no SQL catalog", m.sh->path);
        }
        auto l = m.load();
        m.drop_branch();
        LOGOS_TRY_VOID(std::move(l));
        m.keep_committed(s->version_);
        LOGOS_TRY_VOID(attach_catalog_relations(*s));
        return std::move(s);
    }
    LOGOS_TRY(bool mem, catch_as_error([&]{ return is_memory_store(U8String(path)); }));
    if (!mem) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "{} is not a Memoria database (a memory store's image)", path);
    }
    std::unique_ptr<Storage> s(new Storage());
    s->impl_ = std::make_unique<Impl>(Storage::Shared::make()); s->impl_->self = &*s;
    s->impl_->sh->path = std::move(path);
    auto& m = *s->impl_;
    LOGOS_TRY_VOID(catch_as_error([&]{ m.store = load_memory_store(U8String(s->impl_->sh->path)); }));
    LOGOS_TRY_VOID(m.open_view());
    if (!m.objects || !m.names || !m.depends) {
        m.drop_branch();
        return make_error(ErrorCode::INVALID_ARGUMENT, "{} is a Memoria store with no SQL catalog", s->impl_->sh->path);
    }
    auto l = m.load();
    m.drop_branch();
    LOGOS_TRY_VOID(std::move(l));
    m.keep_committed(s->version_);
    LOGOS_TRY_VOID(attach_catalog_relations(*s));
    return std::move(s);
}

void Storage::close_thread_reads_of() const noexcept
{
    const OLTPReaderHub* key = impl_->sh->hub.get();
    if (!key) return;
    auto r = catch_as_error([&]{ std::erase_if(thread_readers, [&](const auto& t) { return t->key == key; }); });
    (void)r;
}

Expected<void> Storage::copy_to(const std::string& path)
{
    if (MMA_UNLIKELY(!impl_->on_home())) {
        return sql_error("0A000", "a database is copied on its own thread (docs/msqld-parallelism-design.md, P3.2)");
    }
    if (explicit_) return make_error(ErrorCode::INVALID_ARGUMENT, "a database is copied outside a transaction");
    auto& m = *impl_;
    if (m.sh->swmr) {
        // The file at a consistency point, copied with no other fiber of the
        // thread running (the store is the thread's): what a writer of an
        // open transaction wrote since is in blocks the point does not reach.
        // The copy has the branches and the history.
        return catch_as_error([&]{
            m.sh->flush_store();
            namespace fs = std::filesystem;
            fs::copy_file(m.sh->path, path, fs::copy_options::none);
            const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
            if (fd < 0 || ::fsync(fd) != 0) {
                const int e = errno;
                if (fd >= 0) ::close(fd);
                throw_error(make_error(ErrorCode::IO, "{}: the copy is not written: {}", path, std::strerror(e)));
            }
            ::close(fd);
        });
    }
    if (m.is_oltp()) {
        StackSuspend suspend;
        return catch_as_error([&]{ m.sh->oltp->copy_to(U8String(path)); });
    }
    return catch_as_error([&]{ m.store->store(U8String(path)); });
}

void Storage::default_cache_bounds(uint64_t& writer, uint64_t& domain, uint64_t& reader) noexcept
{
    auto env = [](const char* name, uint64_t dflt) {
        const char* v = std::getenv(name);
        return v && *v ? uint64_t(std::strtoull(v, nullptr, 10)) : dflt;
    };
    writer = env("MEMORIA_SWMR_CACHE_BOUND", SWMRParams().cache_size());
    // A small first level, a large shared second (3M rows, 8 threads: 189k
    // point reads a second in 1.1 GiB, against 112k in 2.3 GiB with 256 MiB
    // a thread and no domain cache).
    reader = env("MEMORIA_SQL_READER_CACHE", 32ull << 20);
    domain = env("MEMORIA_SQL_DOMAIN_CACHE", 512ull << 20);
}

Expected<bool> Storage::set_cache_bounds(uint64_t writer, uint64_t domain, uint64_t reader)
{
    auto& m = *impl_;
    if (!m.is_oltp()) return false;
    if (MMA_UNLIKELY(!m.on_home())) {
        return sql_error("0A000", "a database's caches are bounded on its own thread (docs/msqld-cache-budget-design.md)");
    }
    // Its cache's dirty blocks may be written back: the fiber may suspend.
    StackSuspend suspend;
    LOGOS_TRY_VOID(catch_as_error([&]{ m.sh->set_cache_bounds(OLTPCacheBounds{writer, domain, reader}); }));
    return true;
}

std::optional<uint64_t> Storage::device_reads()
{
    auto& m = *impl_;
    if (!m.is_oltp() || !m.on_home()) return std::nullopt;
    return m.sh->device_reads();
}

std::optional<uint64_t> Storage::cache_resident_bytes()
{
    auto& m = *impl_;
    if (!m.is_oltp() || !m.on_home()) return std::nullopt;
    return m.sh->cache_resident_bytes();
}

Expected<void> Storage::save()
{
    if (impl_->sh->path.empty()) return {};
    if (MMA_UNLIKELY(!impl_->on_home())) {
        return sql_error("0A000", "CHECKPOINT runs on the database's own thread (docs/msqld-parallelism-design.md, P3.2)");
    }
    if (explicit_) {
        return sql_error("25001", "CHECKPOINT cannot run inside a transaction block");
    }
    auto& m = *impl_;
    if (!m.is_oltp() && m.sh->fiber_waits) {
        LOGOS_TRY_VOID(m.wait_no_writers());
    }
    if (m.is_oltp()) {
        // The file is the store: a consistency point if the head is not one.
        impl_->sh->dirty = false;
        StackSuspend suspend;   // the thread's other statements run during the flush's I/O
        return m.make_durable();
    }
    // A database file we may not write is not replaced (review Q-R15: a
    // 0444 file was).
    struct stat old{};
    const bool existed = ::stat(impl_->sh->path.c_str(), &old) == 0;
    if (existed && ::access(impl_->sh->path.c_str(), W_OK) != 0) {
        return make_error(ErrorCode::IO, "{} not written: {}", impl_->sh->path, std::strerror(errno));
    }
    // A file of this save's own beside the database (review Q-R15: a fixed
    // name, two processes' saves wrote one file, the live one after the first
    // rename), of the database's mode and owner (it was 0666 less the umask),
    // removed when the save fails.
    std::string tmp;
    int tfd = -1;
    for (int k = 0; k < 100 && tfd < 0; k++) {
        tmp = std::format("{}.tmp.{}.{}", impl_->sh->path, ::getpid(), impl_->sh->next_tmp++);
        tfd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0666);   // less the umask, a new file's
        if (tfd < 0 && errno != EEXIST) break;
    }
    if (tfd < 0) {
        return make_error(ErrorCode::IO, "{} not written: {}", impl_->sh->path, std::strerror(errno));
    }
    ::close(tfd);
    struct RemoveTmp {
        const std::string& path;
        bool keep{};
        ~RemoveTmp() { if (!keep) ::unlink(path.c_str()); }
    } remove_tmp{tmp};
    LOGOS_TRY_VOID(catch_as_error([&]{ m.store->store(U8String(tmp)); }));
    if (existed) {
        (void)::chown(tmp.c_str(), old.st_uid, old.st_gid);   // where we may
        (void)::chmod(tmp.c_str(), old.st_mode & 07777);
    }
    // The file on the disk before it replaces the old one, and the rename
    // too (Q-R5: a power loss after the rename could leave neither).
    auto sync = [&](const std::string& path, int flags) -> Expected<void> {
        const int fd = ::open(path.c_str(), flags | O_CLOEXEC);
        if (fd < 0 || ::fsync(fd) != 0) {
            const int err = errno;
            if (fd >= 0) ::close(fd);
            return make_error(ErrorCode::IO, "{} not written: {}", impl_->sh->path, std::strerror(err));
        }
        ::close(fd);
        return {};
    };
    LOGOS_TRY_VOID(sync(tmp, O_RDONLY));
    std::error_code ec;
    std::filesystem::rename(tmp, impl_->sh->path, ec);
    if (ec) {
        return make_error(ErrorCode::IO, "{} not written: {}", impl_->sh->path, ec.message());
    }
    remove_tmp.keep = true;
    const auto dir = std::filesystem::path(impl_->sh->path).parent_path();
    LOGOS_TRY_VOID(sync(dir.empty() ? std::string(".") : dir.string(), O_RDONLY | O_DIRECTORY));
    impl_->sh->dirty = false;
    return {};
}

Storage::~Storage() = default;

namespace {

// The type's description (enum.hpp's) under the catalog's OIDs.
int32_t describe_type(const UserType& u, uint32_t oid, uint32_t array_oid, std::string_view schema_name,
                      uint32_t mr_oid = 0, uint32_t mr_array_oid = 0, std::string_view mr_schema_name = {})
{
    // The name as format_type shows it: each part quoted where it must be
    // ("StatusCategory"), the schema outside public's.
    auto shown = [](std::string_view sn, std::string_view n) {
        return sn == "public" || sn.empty() ? sql_ident(n) : std::format("{}.{}", sql_ident(sn), sql_ident(n));
    };
    if (u.kind == 'r') {
        // G14: the range's description, its multirange's names and OIDs.
        RangeDesc d;
        d.oid = oid;
        d.array_oid = array_oid;
        d.mr_oid = mr_oid;
        d.mr_array_oid = mr_array_oid;
        d.name = shown(schema_name, u.name);
        d.mr_name = shown(mr_schema_name, u.mr_name);
        d.in_public = schema_name == "public";
        d.mr_in_public = mr_schema_name == "public";
        d.subtype = u.base;
        return range_type(std::move(d));
    }
    if (u.kind == 'c') {
        // G3c: the record shape naming it.
        RecordName n{oid, array_oid, shown(schema_name, u.name), schema_name == "public"};
        return record_shape(u.attrs, n);
    }
    EnumDesc d;
    d.oid = oid;
    d.array_oid = array_oid;
    d.name = shown(schema_name, u.name);
    d.in_public = schema_name == "public";
    for (const auto& [k, l]: u.labels) d.labels.push_back(EnumLabel{k, l, {}, u.pending.contains(l)});
    return enum_type(std::move(d));
}

// A type with its description: the old's id replaced by the new's in t.
bool retype(SqlType& t, TypeId kind, int32_t from, int32_t to) noexcept
{
    if ((t.id == kind || (t.id == TypeId::array && t.elem == kind)) && t.mod == from) {
        t.mod = to;
        return true;
    }
    return false;
}

}

Expected<void> Storage::Impl::load()
{
    wcat().tables.clear();
    wcat().indexes.clear();
    wcat().views.clear();
    wcat().schemas.clear();
    wcat().types.clear();
    wcat().next_ctr = FirstCtr;
    wcat().pg_of.clear();
    wcat().rid_of.clear();

    // The objects in OID order, the order they were made in: what an object
    // refers to is before it.
    std::vector<std::pair<uint64_t, ObjDoc>> objs;
    Expected<void> bad = {};
    LOGOS_TRY_VOID(catch_as_error([&]{
        objects->scan(1, [&](uint64_t oid, std::span<const uint8_t> row) {
            auto o = decode(row);
            if (!o) {
                bad = std::unexpected(std::move(o.error()));
                return false;
            }
            objs.emplace_back(oid, std::move(*o));
            return true;
        });
    }));
    LOGOS_TRY_VOID(std::move(bad));

    // The OIDs first: the ones the documents keep; a document of a store made
    // before them gets the system's, or 16384 + its RID while that is free.
    for (auto& [oid, o]: objs) {
        if (!o.pg_oid) continue;
        name_pg_oid(oid, o.pg_oid);
        if (o.pg_oid >= FirstNormalOid && o.pg_oid >= wcat().next_pg) wcat().next_pg = o.pg_oid == UINT32_MAX ? FirstNormalOid : o.pg_oid + 1;
    }
    // The counter as the database object keeps it (S-R9): past the OIDs of
    // objects dropped since, not given again.
    for (auto& [oid, o]: objs) {
        if (o.kind != "database") continue;
        wcat().database_oid = o.datoid;
        wcat().ctype_utf8 = o.locale == "C.UTF-8";
        if (o.twophase.size() == 2) wcat().twophase = UUID(o.twophase[0], o.twophase[1]);
        wcat().superuser = o.superuser;
        if (!o.next_oid) continue;
        wcat().written_next_pg = uint32_t(o.next_oid);
        if (o.next_oid > wcat().next_pg) wcat().next_pg = uint32_t(o.next_oid);
    }
    // The relations' keys' OIDs (series 6 R1).
    for (auto& [oid, o]: objs) {
        LOGOS_TRY(auto ks, keys_of(o));
        for (auto& [kind, name, pg]: ks) {
            wcat().key_oids[{oid, kind, std::move(name)}] = pg;
            wcat().key_oid_set.insert(pg);
        }
    }
    for (auto& [oid, o]: objs) {
        if (o.pg_oid) continue;
        uint32_t pg = system_pg_oid(oid);
        if (!pg && oid + FirstNormalOid <= UINT32_MAX && !wcat().rid_of.contains(uint32_t(oid + FirstNormalOid))) {
            pg = uint32_t(oid + FirstNormalOid);
        }
        if (!pg) {
            LOGOS_TRY(pg, alloc_pg_oid());
        }
        name_pg_oid(oid, pg);
    }

    // A table's (a domain's) types by their names in its SQL: a qualified one's
    // schema; an unqualified one in the object's schema, then public's, then any
    // schema's (the search path it was made under is not kept).
    struct LoadScope final: TypeScope {
        const Catalog* c{};
        uint64_t schema{};
        std::shared_ptr<const UserType> user_type_def(std::string_view s, std::string_view name) const override
        {
            auto in = [&](uint64_t so) -> std::shared_ptr<const UserType> {
                auto it = c->types.find(rel_key(so, name));
                if (it != c->types.end()) return it->second;
                for (const auto& [k, u]: c->types) {   // G14: a range's multirange
                    if (u->kind == 'r' && u->mr_name == name && u->mr_schema == so) return u;
                }
                return nullptr;
            };
            if (!s.empty()) {
                auto it = c->schemas.find(s);
                return it == c->schemas.end() ? nullptr : in(it->second);
            }
            if (auto t = in(schema)) return t;
            if (auto it = c->schemas.find("public"); it != c->schemas.end()) {
                if (auto t = in(it->second)) return t;
            }
            for (const auto& [k, u]: c->types) {
                if (u->name == name) return u;
            }
            return nullptr;
        }
        std::optional<SqlType> user_type(std::string_view s, std::string_view name) const override
        {
            auto u = user_type_def(s, name);
            return u ? std::optional<SqlType>(u->type_named(name)) : std::nullopt;
        }
        std::shared_ptr<const UserType> user_type_by_rid(uint64_t rid) const override
        {
            for (const auto& [k, u]: c->types) {
                if (u->oid == rid) return u;
            }
            return nullptr;
        }
        std::optional<uint16_t> user_collation(std::string_view s, std::string_view name) const override
        {
            // G15: as user_type_def's (the object's schema, public's, any schema's).
            auto in = [&](uint64_t so) -> std::optional<uint16_t> {
                auto it = c->collations.find(rel_key(so, name));
                return it == c->collations.end() ? std::nullopt : std::optional<uint16_t>(it->second->id);
            };
            if (!s.empty()) {
                auto it = c->schemas.find(s);
                return it == c->schemas.end() ? std::nullopt : in(it->second);
            }
            if (auto r = in(schema)) return r;
            if (auto it = c->schemas.find("public"); it != c->schemas.end()) {
                if (auto r = in(it->second)) return r;
            }
            for (const auto& [k, u]: c->collations) {
                if (u->name == name) return u->id;
            }
            return std::nullopt;
        }
    } scope;
    scope.c = &wcat();

    // G3: the user types before the tables (an ALTER TABLE in a table's SQL may
    // use one made after the table), in the order they were made.
    for (auto& [oid, o]: objs) {
        if (o.kind == "schema") wcat().schemas.emplace(o.name, oid);
        if (o.kind == "dbattr") {   // CL5
            LOGOS_TRY(auto a, dbattr_of_doc(oid, o));
            const uint32_t d = a->datoid;
            wcat().dbattrs[d] = std::move(a);
            continue;
        }
        if (o.rolowner) wcat().owners[oid] = o.rolowner;   // G7
        if (auto a = acl_of_doc(o)) wcat().acls[oid] = std::move(a);   // G7b
        if (!o.comments.empty()) wcat().comments[oid] = std::make_shared<const ObjectComments>(comments_of_text(o.comments));   // G10
        if (oid == DatabaseOid) wcat().default_acls = default_acls_of_doc(o);
        if (o.kind == "role") {
            LOGOS_TRY(auto r, role_of_doc(oid, o));
            wcat().roles.emplace(r->name, std::move(r));
        }
        if (o.kind == "predefrole") {   // CL7
            const auto* pd = predefined_role(o.name);
            if (!pd) return make_error(ErrorCode::CORRUPT_DATA, "the members of {}: no such predefined role", o.name);
            LOGOS_TRY(auto r, role_of_doc(oid, o));
            auto x = std::make_shared<Role>(*r);
            x->oid = predef_rid(pd->oid);
            wcat().predef_objs[o.name] = oid;
            // Its comment the role's (H-R15), keyed as the role's RID.
            if (auto it = wcat().comments.find(oid); it != wcat().comments.end()) {
                auto cm = std::move(it->second);
                wcat().comments.erase(it);
                wcat().comments[x->oid] = std::move(cm);
            }
            wcat().roles[o.name] = RoleP(std::move(x));
        }
    }
    // G15: the user collations before the types and the tables (their COLLATE).
    for (auto& [oid, o]: objs) {
        if (o.kind != "collation") continue;
        LOGOS_TRY(auto stmts, parse_sql(o.sql));
        if (stmts.size() != 1 || stmts[0]->kind != ast::SK::collation) {
            return make_error(ErrorCode::CORRUPT_DATA, "a collation's catalog object is not a CREATE COLLATION: {}", o.sql);
        }
        auto uc = std::make_shared<UserCollation>();
        uc->name = o.name;
        uc->schema = o.schema;
        uc->oid = oid;
        uc->sql = o.sql;
        CollationDesc d = collation_of_stmt(*stmts[0]);
        d.oid = wcat().pg_of[oid];
        d.name = o.name;
        d.schema = o.schema;
        d.nsp_oid = wcat().pg_of[o.schema];
        LOGOS_TRY(uc->id, register_collation(std::move(d)));
        wcat().collations.emplace(rel_key(uc->schema, uc->name), std::move(uc));
    }
    // FTS3: text search's objects (their references by OID: the RIDs' made now).
    for (auto& [oid, o]: objs) {
        const char kind = ts_kind_of(o.kind);
        if (!kind) continue;
        auto bad = [&] { return make_error(ErrorCode::CORRUPT_DATA, "a text search object's catalog document: {} {}", o.kind, o.name); };
        auto ref = [&](uint64_t v) -> uint32_t { return v & TsUserRef ? wcat().pg_of[v & ~TsUserRef] : uint32_t(v); };
        auto words = [&] {
            std::vector<std::string> w;
            std::string cur;
            for (char ch: o.sql + " ") {
                if (ch == ' ') {
                    w.push_back(cur == "-" ? std::string() : cur);
                    cur.clear();
                }
                else cur += ch;
            }
            return w;
        };
        std::shared_ptr<tsearch::Object> x;
        if (kind == 'p') {
            auto w = words();
            if (w.size() != 5) return bad();
            auto p = std::make_shared<tsearch::Parser>();
            p->start = w[0], p->token = w[1], p->end = w[2], p->headline = w[3], p->lextype = w[4];
            x = std::move(p);
        }
        else if (kind == 't') {
            auto w = words();
            if (w.size() != 2) return bad();
            auto t = std::make_shared<tsearch::Template>();
            t->init = w[0], t->lexize = w[1];
            x = std::move(t);
        }
        else if (kind == 'd') {
            if (o.trig.size() != 1) return bad();
            auto d = std::make_shared<tsearch::Dict>();
            d->tmpl = ref(o.trig[0]);
            auto opts = tsearch::parse_options_text(o.sql);
            if (!opts) return bad();
            d->options = std::move(*opts);
            x = std::move(d);
        }
        else {
            if (o.trig.size() < 2) return bad();
            auto c = std::make_shared<tsearch::Config>();
            c->parser = ref(o.trig[0]);
            size_t i = 2;
            for (uint64_t e = 0; e < o.trig[1]; e++) {
                if (i + 2 > o.trig.size() || i + 2 + o.trig[i + 1] > o.trig.size()) return bad();
                tsearch::MapEntry m{int(o.trig[i]), {}};
                for (uint64_t k = 0; k < o.trig[i + 1]; k++) m.dicts.push_back(ref(o.trig[i + 2 + k]));
                i += 2 + o.trig[i + 1];
                c->map.push_back(std::move(m));
            }
            x = std::move(c);
        }
        x->kind = kind;
        x->oid = wcat().pg_of[oid];
        x->name = o.name;
        x->rid = oid;
        x->schema = o.schema;
        wcat().ts_objects[oid] = std::move(x);
    }
    // E1: the extensions turned on (the schema given is the object's ref).
    for (auto& [oid, o]: objs) {
        if (o.kind != "extension") continue;
        auto x = std::make_shared<Extension>();
        x->name = o.name;
        x->schema = o.refs.empty() ? 0 : o.refs[0];
        x->version = o.sql;
        x->oid = oid;
        wcat().extensions.emplace(x->name, std::move(x));
    }
    // H-R3: a type whose ALTER TYPE names a type made after it (ADD ATTRIBUTE's)
    // read after the others: the types that fail read again while a round reads one.
    std::vector<std::pair<uint64_t, const ObjDoc*>> type_docs;
    for (auto& [oid, o]: objs) {
        if (o.kind == "type") type_docs.emplace_back(oid, &o);
    }
    auto load_type = [&](uint64_t oid, const ObjDoc& o) -> Expected<void> {
        LOGOS_TRY(auto stmts, parse_sql(o.sql));
        if (stmts.empty() || stmts[0]->kind != ast::SK::create_type) {
            return make_error(ErrorCode::CORRUPT_DATA, "a type's catalog object is not a CREATE TYPE: {}", o.sql);
        }
        scope.schema = o.schema;
        LOGOS_TRY(auto u, user_type_of(*stmts[0], &scope));
        for (size_t i = 1; i < stmts.size(); i++) {
            if (stmts[i]->kind != ast::SK::alter_type) {
                return make_error(ErrorCode::CORRUPT_DATA, "type {}: not an ALTER TYPE in its SQL: {}", o.name, stmts[i]->text);
            }
            LOGOS_TRY_VOID(apply_alter_type(*u, *stmts[i], &scope));
        }
        u->name = o.name;
        u->schema = o.schema;
        u->oid = oid;
        u->sql = o.sql;
        std::string sname;
        for (const auto& [n, s]: wcat().schemas) {
            if (s == o.schema) sname = n;
        }
        if (u->kind == 'r') {
            // G14: its multirange's schema by the name its SQL gives (else the range's).
            u->mr_schema = o.schema;
            if (!u->mr_schema_name.empty()) {
                if (auto it = wcat().schemas.find(u->mr_schema_name); it != wcat().schemas.end()) u->mr_schema = it->second;
            }
            if (u->mr_name.empty()) {
                const auto at = u->name.find("range");
                u->mr_name = at == std::string::npos ? u->name + "_multirange" : u->name.substr(0, at) + "multi" + u->name.substr(at);
            }
            std::string mname;
            for (const auto& [n, sc]: wcat().schemas) {
                if (sc == u->mr_schema) mname = n;
            }
            u->mod = describe_type(*u, wcat().pg_of[oid], wcat().key_oids[{oid, 'a', std::string()}], sname,
                                   wcat().key_oids[{oid, 'm', std::string()}], wcat().key_oids[{oid, 'M', std::string()}], mname);
        }
        else if (u->kind != 'd') u->mod = describe_type(*u, wcat().pg_of[oid], wcat().key_oids[{oid, 'a', std::string()}], sname);
        u->shown = sname == "public" || sname.empty() ? u->name : std::format("{}.{}", sname, u->name);
        wcat().types.emplace(rel_key(u->schema, u->name), std::move(u));
        return {};
    };
    while (!type_docs.empty()) {
        std::vector<std::pair<uint64_t, const ObjDoc*>> failed;
        Expected<void> first = {};
        for (const auto& [oid, o]: type_docs) {
            auto r = load_type(oid, *o);
            if (r) continue;
            if (first) first = std::move(r);
            failed.emplace_back(oid, o);
        }
        if (failed.size() == type_docs.size()) return first;
        type_docs = std::move(failed);
    }


    std::vector<std::pair<uint64_t, const ObjDoc*>> fkey_docs, function_docs, trigger_docs, policy_docs;
    std::vector<std::pair<uint64_t, const ObjDoc*>> later;   // P1e
    // A table, index or view loaded; false: its parent partition or its table not yet.
    auto load_rel = [&](uint64_t oid, const ObjDoc& o) -> Expected<bool> {
        LOGOS_TRY(auto stmts, parse_sql(o.sql));
        // A table's: its CREATE TABLE and the ALTER TABLEs since (T-h).
        if (stmts.empty() || (stmts.size() != 1 && o.kind != "table")) {
            return make_error(ErrorCode::CORRUPT_DATA, "a catalog object's SQL is not one statement: {}", o.sql);
        }
        const auto& s = *stmts[0];
        if (o.kind == "table") {
            scope.schema = o.schema;
            std::shared_ptr<Table> t;
            if (s.part_bound) {
                // P1e: a partition: its parent's columns, CHECKs (its parent first).
                if (o.refs.size() < 3) return make_error(ErrorCode::CORRUPT_DATA, "partition {}: no parent", o.name);
                std::shared_ptr<Table> parent;
                for (const auto& [k, x]: wcat().tables) {
                    if (x->oid == o.refs[2]) parent = x;
                }
                if (!parent) return false;
                LOGOS_TRY(t, partition_table_of(*parent, stmts[0], &scope));
                if (!o.pkeys) { LOGOS_TRY_VOID(partition_legacy_keys(*parent, *t)); }   // P1c2b: one made before
                for (uint64_t a: o.colorder) t->col_order.push_back(int16_t(a));   // E4
                apply_col_order(*t);
            }
            else {
                LOGOS_TRY(t, table_of(s, &scope));
            }
            for (size_t i = 1; i < stmts.size(); i++) {
                if (stmts[i]->kind != ast::SK::alter_table) {
                    return make_error(ErrorCode::CORRUPT_DATA, "table {}: not an ALTER TABLE in its SQL: {}", o.name, stmts[i]->text);
                }
                LOGOS_TRY_VOID(apply_alter(*t, *stmts[i], &scope));
            }
            unqualify_checks(*t);   // written with the names the table had
            t->name = o.name;   // the document's: a rename does not rewrite the SQL
            t->schema = o.schema;
            t->oid = oid;
            if (o.pkeys || !s.part_bound) t->sql = o.sql;   // (P1c2b: a partition made before, its SQL naming its keys)
            apply_keytree(*t, o.keytree);   // P1c2b
            if (t->part_spec) {
                // P1e: a partitioned table: no containers.
                for (auto& u: t->uniques) u.ctr = 0;
                t->cluster = -1;
                wcat().tables.emplace(rel_key(t->schema, t->name), t);
                return true;
            }
            if (o.containers.size() == t->uniques.size() + 2) {
                t->large = o.containers.back();   // the large-value table (T6)
            }
            else if (o.containers.size() != t->uniques.size() + 1) {
                return make_error(ErrorCode::CORRUPT_DATA, "table {}: {} containers for {} unique keys", o.name,
                                  o.containers.size(), t->uniques.size());
            }
            t->ctr = o.containers[0];
            for (size_t k = 0; k < t->uniques.size(); k++) {
                t->uniques[k].ctr = o.containers[k + 1];
            }
            if (!o.mvquery.empty()) {   // G11
                LOGOS_TRY(auto mq, parse_sql(o.mvquery));
                if (mq.size() != 1 || !mq[0]->query) {
                    return make_error(ErrorCode::CORRUPT_DATA, "materialized view {}: its query is not one query: {}", o.name, o.mvquery);
                }
                t->mv_sql = o.mvquery;
                t->mv_query = mq[0]->query;
                t->populated = !o.mvnodata;
            }
            t->cluster = cluster_column(*t);
            if (t->cluster >= 0) {
                LOGOS_TRY(auto c, clustered(t->ctr));
                LOGOS_TRY(auto n, catch_as_error([&]{ return c->size(); }));
                t->size_hint = int64_t(n) + 1;
            }
            else {
                LOGOS_TRY(auto h, heap(t->ctr));
                LOGOS_TRY(auto next, catch_as_error([&]{ return h->next_rid(); }));
                t->size_hint = int64_t(next);
            }
            wcat().tables.emplace(rel_key(t->schema, t->name), t);
        }
        else if (o.kind == "index") {
            Index ix;
            ix.oid = oid;
            ix.name = o.name;
            ix.schema = o.schema;
            ix.unique = s.unique;
            ix.sql = o.sql;
            // Its table by OID: the last of its references.
            auto t = wcat().tables.end();
            for (auto i = wcat().tables.begin(); i != wcat().tables.end(); ++i) {
                if (!o.refs.empty() && i->second->oid == o.refs.back()) t = i;
            }
            if (t == wcat().tables.end()) return false;   // P1e: a partition's, loaded later
            ix.table = t->first;
            for (size_t i = 0; i < s.cols.size(); i++) {
                const bool expr = i < s.index_exprs.size() && s.index_exprs[i];
                ix.cols.push_back(expr ? -1 : t->second->find(s.cols[i]));
                ix.exprs.push_back(expr ? s.index_exprs[i] : nullptr);
            }
            ix.nulls_not_distinct = s.nulls_not_distinct && ix.unique;   // H-R7
            for (const auto& n: s.index_include) {   // PB4
                const int c = t->second->find(n);
                if (c < 0) return make_error(ErrorCode::CORRUPT_DATA, "index {}: its INCLUDE column {} is not its table's", o.name, n);
                ix.include.push_back(c);
            }
            if (!ix.derived()) ix.exprs.clear();
            ix.options = s.index_options;
            if (std::ranges::all_of(ix.options, [](int16_t o) { return o == 0; })) ix.options.clear();
            ix.where = s.where;
            ix.reloptions = s.reloptions;
            ix.ctr = o.containers.empty() ? 0 : o.containers[0];
            ix.parent = o.ixparent;   // P1c2a
            ix.valid = !o.ixinvalid;
            // R2, FTS4: a gist index is built as GIN (CREATE INDEX refuses another).
            ix.gin = s.object_kind == "gin" || s.object_kind == "gist";
            ix.gist = s.object_kind == "gist";
            if (ix.gin && !s.opclasses.empty()) ix.opclass = s.opclasses[0];
            if (ix.gin && !s.opclass_params.empty()) ix.opclass_params = s.opclass_params[0];
            if (!ix.gin && std::ranges::any_of(s.opclasses, [](const std::string& c) { return !c.empty(); })) {
                ix.opclasses = s.opclasses;   // H-R7
            }
            if (ix.unique && !ix.derived()) {
                t->second->uniques.push_back(UniqueKey{ix.name, ix.cols, ix.ctr, false, true, {}, false, false, ix.include});
            }
            wcat().indexes.emplace(rel_key(ix.schema, ix.name), std::move(ix));
        }
        else {
            View v;
            v.oid = oid;
            v.name = o.name;
            v.schema = o.schema;
            v.cols = s.cols;
            v.query = s.query;
            v.sql = o.sql;
            v.options = s.reloptions;   // H-R5
            for (auto& [n, val]: v.options) if (val.empty()) val = "true";
            wcat().views.emplace(rel_key(v.schema, v.name), std::move(v));
        }
        return true;
    };
    for (auto& [oid, o]: objs) {
        saw_containers(o);
        if (o.kind == "fkey") {
            fkey_docs.emplace_back(oid, &o);
            continue;
        }
        if (o.kind == "function") {
            function_docs.emplace_back(oid, &o);
            continue;
        }
        if (o.kind == "trigger") {
            trigger_docs.emplace_back(oid, &o);
            continue;
        }
        if (o.kind == "policy") {
            policy_docs.emplace_back(oid, &o);
            continue;
        }
        if (o.kind == "schema") {
            wcat().schemas.emplace(o.name, oid);
        }
        if (o.kind == "sequence") {
            // Its CREATE SEQUENCE, every option written (sequence_sql).
            LOGOS_TRY(auto stmts, parse_sql(o.sql));
            if (stmts.size() != 1 || stmts[0]->kind != ast::SK::create_sequence || o.containers.size() != 1) {
                return make_error(ErrorCode::CORRUPT_DATA, "a sequence's catalog object is not one CREATE SEQUENCE: {}", o.sql);
            }
            LOGOS_TRY(auto def, sequence_of(stmts[0]->seq, nullptr, std::nullopt, nullptr));
            auto q = std::make_shared<Sequence>(std::move(def));
            q->name = o.name;   // the document's: a rename does not rewrite the SQL
            q->schema = o.schema;
            q->oid = oid;
            q->ctr = o.containers[0];
            q->sql = o.sql;
            if (o.owner.size() >= 2) {
                q->owner = o.owner[0];
                q->owner_col = int16_t(o.owner[1]);
                q->identity = o.owner.size() == 3 && o.owner[2] == 1;
            }
            for (size_t i = 0; i + 1 < o.defaults.size(); i += 2) q->defaults.emplace_back(o.defaults[i], int16_t(o.defaults[i + 1]));
            wcat().sequences.emplace(rel_key(q->schema, q->name), std::move(q));
            continue;
        }
        if (o.kind != "table" && o.kind != "index" && o.kind != "view") {
            continue;
        }
        LOGOS_TRY(bool done, load_rel(oid, o));
        if (!done) later.emplace_back(oid, &o);
    }
    // P1e: a partition whose parent comes later (ATTACH: an older table), an
    // index of such a partition: once what they need is there.
    for (bool progress = true; progress && !later.empty();) {
        progress = false;
        for (size_t k = 0; k < later.size();) {
            LOGOS_TRY(bool done, load_rel(later[k].first, *later[k].second));
            if (done) {
                later.erase(later.begin() + ptrdiff_t(k));
                progress = true;
            }
            else k++;
        }
    }
    if (!later.empty()) {
        return make_error(ErrorCode::CORRUPT_DATA, "{} {}: its parent or table is not in the catalog", later[0].second->kind, later[0].second->name);
    }
    // FK1: the foreign keys, on their tables (by RID: renames keep them).
    for (const auto& [oid, o]: fkey_docs) {
        LOGOS_TRY_VOID(attach_fkey(oid, *o));
    }
    for (const auto& [oid, o]: trigger_docs) {
        LOGOS_TRY_VOID(attach_trigger(oid, *o));
    }
    for (const auto& [oid, o]: policy_docs) {
        LOGOS_TRY_VOID(attach_policy(oid, *o));
    }
    // Functions: their SQL's row types are their tables' (qualified).
    for (const auto& [oid, o]: function_docs) {
        scope.schema = o->schema;   // its user types (G3) as the tables' are found
        LOGOS_TRY(auto f, function_of_sql(o->sql, [&](std::string_view schema, std::string_view name) -> std::optional<RowTypeRef> {
            auto sit = wcat().schemas.find(schema);
            if (sit == wcat().schemas.end()) return std::nullopt;
            auto t = wcat().tables.find(rel_key(sit->second, name));
            if (t == wcat().tables.end()) return std::nullopt;
            return RowTypeRef{t->second, std::string(schema)};
        }, &scope));
        f->schema = o->schema;
        f->oid = oid;
        f->sql = o->sql;
        // Its body's objects: the document's references past its schema and row types.
        const auto rts = f->rowtypes();
        for (uint64_t r: o->refs) {
            if (r != o->schema && std::ranges::find(rts, r) == rts.end()) f->refs.push_back(r);
        }
        wcat().functions[oid] = std::move(f);
    }
    // The defaults nextval of a sequence, with its name now (SQ2: the
    // table's SQL has `serial`, or the name the sequence had then).
    for (const auto& [k, q]: wcat().sequences) {
        for (const auto& [toid, attnum]: q->defaults) seq_default_set(*q, toid, attnum);
        if (q->identity) seq_default_set(*q, q->owner, q->owner_col);   // SQ3: its internal default
    }
    return {};
}

// ---- statements and transactions

Expected<void> Storage::begin_statement(bool write)
{
    auto& m = *impl_;
    if (!m.open()) {
        // A write takes the branch before it reads the catalog: what it
        // waited for is in what it reads.
        if (write) {
            if (MMA_UNLIKELY(m.sh->pinned)) return m.point_read_only();
            LOGOS_TRY_VOID(m.acquire_writer());
        }
        auto rf = refresh();
        auto r = rf ? m.open_view() : Expected<void>(std::unexpected(std::move(rf.error())));
        if (!r) {
            m.release_writer();
            return r;
        }
    }
    set_default_ctype_utf8(m.cat().ctype_utf8);   // L1: the statement's database's ctype
    set_public_on_search_path(std::ranges::contains(m.path, std::string("public")));
    if (write) {
        auto r = m.writer(&version_);
        set_default_ctype_utf8(m.cat().ctype_utf8);
        return r;
    }
    return {};
}

void Storage::set_lock_timeout(std::chrono::milliseconds lock, std::chrono::milliseconds statement) noexcept
{
    impl_->lock_timeout = lock;
    impl_->stmt_timeout = statement;
    if (impl_->cl) impl_->cl->set_lock_timeout(lock, statement);
}

void Storage::set_wait_hooks(WaitHooks hooks)
{
    impl_->hooks = std::move(hooks);
}

const void* Storage::writer_holder() const
{
    auto& m = *impl_;
    return m.sh ? m.sh->writer_tag.load(std::memory_order_relaxed) : nullptr;
}

void Storage::set_interrupt(Interrupt* i) noexcept
{
    impl_->interrupt = i;
}

Expected<void> Storage::writing()
{
    return impl_->writer();
}

void Storage::release_view() noexcept
{
    auto& m = *impl_;
    if (!m.is_oltp() || m.owriter || m.draft_) return;
    // A head taken for a statement that did not open it (its error before).
    m.pending_head.reset();
    if (!m.oview) return;
    auto r = catch_as_error([&]{ m.drop_branch(false); });
    (void)r;
}

std::optional<store::DomainCacheStats> Storage::domain_cache_stats(int key) const
{
    if (!impl_->sh->hub || key < 0) return std::nullopt;
    return impl_->sh->hub->domain_stats(key);
}

Expected<bool> Storage::refresh()
{
    auto& m = *impl_;
    // CL3: the cluster's roles as its last commit has them (another
    // session's role statements: plans bound again).
    bool cl_changed = false;
    if (m.cl && !explicit_ && !m.open()) [[unlikely]] {
        Storage& c = *m.cl;
        if (!c.explicit_ && !c.impl_->open() && c.impl_->sh->catalog.load() != c.impl_->pub_) {
            c.impl_->restore_committed();
            c.version_++;
            c.impl_->committed_version = c.version_;
            m.bump(version_);
            cl_changed = true;
        }
    }
    if (!m.on_home()) {
        // P3.2: the catalog version and the head together.
        if (m.open() || explicit_) return cl_changed;
        LOGOS_TRY(auto c, m.remote_pair());
        if (c == m.pub_ && !m.draft_) return cl_changed;
        m.draft_.reset();
        m.pub_ = std::move(c);
        m.cat_ = m.with_temp(m.pub_);
        m.catalog_touched = false;
        m.seen_generation = m.pub_->generation;
        version_++;
        m.committed_version = version_;
        return true;
    }
    if (m.open() || explicit_ || m.seen_generation == m.sh->generation) return cl_changed;
    m.restore_committed();
    version_++;
    m.committed_version = version_;
    return true;
}

bool Storage::oltp() const noexcept { return impl_->is_oltp(); }

// X2 (docs/sql-fts-extensions-design.md 8).
Expected<std::string> Storage::export_snapshot(std::string_view isolation, bool read_only)
{
    auto& m = *impl_;
    if (!m.open()) {
        LOGOS_TRY_VOID(begin_statement());
    }
    auto e = std::make_shared<SnapshotExport>();
    e->db = m.sh.get();
    e->isolation = std::string(isolation);
    e->read_only = read_only;
    // The view the transaction reads; one that wrote, the view before it.
    const bool wrote = m.writing();
    e->catalog = wrote ? m.read_before.pub : m.pub_;
    e->commits = wrote ? m.read_before.commits : m.view_commits;
    if (in_subtransaction()) return sql_error("0A000", "cannot export a snapshot from a subtransaction");
    if (m.is_oltp()) {
        e->oview = wrote ? m.read_before.oview : m.oview;
        e->point = wrote ? m.read_before.point : m.oview_point;
        if (e->oview && !e->point && m.on_home()) e->point = m.home_point(e->oview);
        if (e->point && e->point->sequence != e->oview->sequence_id()) e->point.reset();
        e->thread = std::this_thread::get_id();
        if (e->point) e->pin = m.sh->hub->pin(e->point->sequence);
    }
    else {
        e->view = wrote ? m.read_before.view : m.view;
        e->base = wrote ? m.read_before.base : m.base;
        if (e->view) {
            auto sh = m.sh;
            const auto base = e->base;
            sh->hold_branch(base);
            e->end_hold = [sh, base] { sh->end_branch(base); };
        }
    }
    if ((!e->oview && !e->view) || !e->catalog) {
        return sql_error("0A000", "cannot export the snapshot of this transaction: it has none of its own (it writes the head from its start)");
    }
    e->id = std::format("{:08X}-{:08X}-1", uint32_t(::getpid()), exports_made.fetch_add(1, std::memory_order_relaxed) + 1);
    {
        std::lock_guard lk(exports_mutex);
        exports_by_id.emplace(e->id, e);
    }
    m.exports.push_back(e);
    return e->id;
}

Expected<void> Storage::import_snapshot(std::string_view id, bool serializable, bool read_only)
{
    auto& m = *impl_;
    if (id.find_first_not_of("0123456789ABCDEF-") != std::string_view::npos) {
        return sql_error("22023", std::format("invalid snapshot identifier: \"{}\"", id));
    }
    std::shared_ptr<SnapshotExport> e;
    SharedPtr<ISWMRStoreReadOnlySnapshot<P>> same_thread;
    {
        std::lock_guard lk(exports_mutex);
        if (auto it = exports_by_id.find(id); it != exports_by_id.end()) {
            e = it->second;
            if (e->oview && e->thread == std::this_thread::get_id()) same_thread = e->oview;
        }
    }
    if (!e) return sql_error("22023", std::format("snapshot \"{}\" does not exist", id));
    if (serializable) {
        if (e->isolation != "serializable") {
            return sql_error("0A000", "a serializable transaction cannot import a snapshot from a non-serializable transaction");
        }
        if (e->read_only && !read_only) {
            return sql_error("0A000", "a non-read-only serializable transaction cannot import a snapshot from a read-only transaction");
        }
    }
    if (e->db != m.sh.get()) return sql_error("0A000", "cannot import a snapshot from a different database");
    if (m.writing()) {
        return sql_error_detail("0A000", "cannot import a snapshot into a transaction that writes the head from its start",
                                "BEGIN READ WRITE begins the database's writer: a snapshot is imported by a transaction that has not.");
    }
    if (m.is_oltp() && !same_thread && !e->point) {
        return sql_error_detail("0A000", std::format("snapshot \"{}\" is read on another thread of the server only", id),
                                "Its transaction reads a head that is not a published consistency point; a session of its thread imports it.");
    }
    if (!m.open()) {
        LOGOS_TRY_VOID(begin_statement());
    }
    LOGOS_TRY_VOID(catch_as_error([&]{
        if (m.is_oltp()) {
            SharedPtr<ISWMRStoreReadOnlySnapshot<P>> v = std::move(same_thread);
            // Another thread's: its published point, pinned by the export
            // until it is opened here.
            if (!v) v = thread_reader(m.sh->hub)->ctx->open_at(*e->point);
            m.check_head_thread();
            m.oview = std::move(v);
            m.oview_point = e->point;
            m.head_thread = std::this_thread::get_id();
        }
        else {
            m.sh->hold_branch(e->base);
            if (m.view) {
                m.view = {};
                m.sh->end_branch(m.base);
            }
            m.view = e->view;
            m.base = e->base;
        }
        m.heaps.clear();
        m.clustereds.clear();
        m.index_ctrs.clear();
        m.find_catalog();
    }));
    // The catalog read with it (the session's temporary relations its own).
    m.draft_.reset();
    m.pub_ = e->catalog;
    m.cat_ = m.with_temp(m.pub_);
    m.seen_generation = m.pub_->generation;
    m.view_commits = e->commits;
    m.catalog_touched = false;
    version_++;
    m.committed_version = version_;
    return {};
}
// Branches (docs/sql-branches-design.md, BR2).

namespace {

[[gnu::cold]] Unexpected no_branches()
{
    return sql_error_detail("0A000", "this database has no branches",
                            "Branches are a store of branches' (a database made with --store swmr, StoreKind::swmr).");
}

// A branch's name: a database name's part after '/' (docs/sql-branches-design.md 4.1).
Expected<void> check_branch_name(std::string_view name)
{
    if (name.empty() || name.size() > 63) {
        return sql_error("22023", std::format("invalid branch name \"{}\": 1 to 63 bytes", name));
    }
    for (char c: name) {
        if (c == '/' || c == '@' || static_cast<unsigned char>(c) < 0x20 || c == 0x7f) {   // G-R6: DEL too
            return sql_error_detail("22023", std::format("invalid branch name \"{}\"", name),
                                    "A branch's name has no '/', '@' or control characters (they name a branch and a point in a database's name).");
        }
    }
    return {};
}

bool has_branch(ISWMRStore<P>& store, std::string_view name)
{
    for (const auto& b: store.branches()) {
        if (std::string_view(b.data(), b.size()) == name) return true;
    }
    return false;
}

}

bool Storage::has_branches() const noexcept { return bool(impl_->sh->swmr); }

bool Storage::in_block() const noexcept
{
    // G-R1: a server's implicit transaction (an extended protocol's batch)
    // is no block until it writes.
    return explicit_ && !(implicit_ && !impl_->txn_wrote && !impl_->holds_writer);
}

const std::string& Storage::branch() const noexcept { return impl_->sh->branch; }

Expected<std::unique_ptr<Storage>> Storage::open_branch(std::string_view name) const
{
    auto& m0 = *impl_;
    if (!m0.sh->swmr) return no_branches();
    if (MMA_UNLIKELY(!m0.on_home())) {
        return sql_error("0A000", "a branch is opened on its database's own thread (docs/msqld-parallelism-design.md, P3.2)");
    }
    LOGOS_TRY_VOID(check_branch_name(name));
    // One Shared a branch: its catalog's versions are its sessions' all.
    if (m0.sh->host->deleting.contains(name)) {
        return sql_error("3D000", std::format("branch \"{}\" does not exist", name));
    }
    for (auto& b: m0.sh->open_branches()) {
        if (b->branch == name && !b->removed && !b->pinned) {
            std::unique_ptr<Storage> s(new Storage());
            s->impl_ = std::make_unique<Impl>(std::move(b)); s->impl_->self = &*s;
            s->impl_->restore_committed();
            s->impl_->committed_version = s->version_;
            return std::move(s);
        }
    }
    LOGOS_TRY(bool there, catch_as_error([&]{ return has_branch(*m0.sh->swmr, name); }));
    if (!there) {
        return sql_error("3D000", std::format("branch \"{}\" does not exist", name));
    }
    std::unique_ptr<Storage> s(new Storage());
    s->impl_ = std::make_unique<Impl>(Shared::make(m0.sh->host, std::string(name))); s->impl_->self = &*s;
    auto& m = *s->impl_;
    LOGOS_TRY_VOID(catch_as_error([&]{ m.sh->durable_view = m.sh->open_head(); }));
    LOGOS_TRY_VOID(m.open_view());
    if (!m.objects || !m.names || !m.depends) {
        m.drop_branch();
        return make_error(ErrorCode::INVALID_ARGUMENT, "branch {} of {} has no SQL catalog", name, m.sh->path);
    }
    auto l = m.load();
    m.drop_branch();
    LOGOS_TRY_VOID(std::move(l));
    m.keep_committed(s->version_);
    LOGOS_TRY_VOID(attach_catalog_relations(*s));
    return std::move(s);
}

namespace {

// The history as the SQL functions see it (BR3): every snapshot's info by
// its ID's text, the branches' heads. A point is a persistent snapshot or a
// branch's head (a transient one waits for its eviction).
struct HistoryView {
    std::vector<SWMRSnapshotInfo<P>> infos;
    std::unordered_map<std::string, size_t> by_id;      // by the snapshot's ID's text
    std::unordered_map<std::string, size_t> by_point;   // by its sequence's (a point's name)
    std::map<std::string, size_t> heads;   // by branch

    explicit HistoryView(ISWMRStore<P>& store)
    {
        infos = store.history_info();
        for (size_t i = 0; i < infos.size(); i++) {
            by_id[infos[i].snapshot_id.to_u8().to_std_string()] = i;
            by_point[std::to_string(infos[i].sequence_id)] = i;
        }
        // A branch's head: its latest snapshot not the store's own (a
        // flush's consistency point is a system snapshot over the head: the
        // same rows, not a commit).
        for (const auto& b: store.branches()) heads[b.to_std_string()] = SIZE_MAX;
        for (size_t i = 0; i < infos.size(); i++) {
            if (infos[i].system) continue;
            auto it = heads.find(infos[i].branch.to_std_string());
            if (it == heads.end()) continue;
            if (it->second == SIZE_MAX || infos[it->second].sequence_id < infos[i].sequence_id) it->second = i;
        }
        std::erase_if(heads, [](const auto& kv) { return kv.second == SIZE_MAX; });
    }
    bool is_head(size_t i) const
    {
        for (const auto& [b, h]: heads) {
            if (h == i) return true;
        }
        return false;
    }
    bool is_point(size_t i) const { return !infos[i].system && (!infos[i].transient || is_head(i)); }
    std::optional<size_t> parent(size_t i) const
    {
        if (!infos[i].parent_id) return std::nullopt;
        auto it = by_id.find(infos[i].parent_id->to_u8().to_std_string());
        if (it == by_id.end()) return std::nullopt;
        return it->second;
    }
    // A point by its name: its sequence number.
    std::optional<size_t> find(std::string_view point) const
    {
        auto it = by_point.find(std::string(point));
        if (it == by_point.end()) return std::nullopt;
        return it->second;
    }
    std::string name(size_t i) const { return std::to_string(infos[i].sequence_id); }
};

// microseconds since 1970 of a timestamptz's (since 2000).
constexpr int64_t UnixOf2000 = 946684800LL * 1000000LL;

// `at` (docs/sql-branches-design.md 4.2): a branch's name (its head), a
// point's ID, or a time (the newest point of `branch`'s ancestry committed
// at or before it). The point's index in `h`.
Expected<size_t> resolve_at(const HistoryView& h, std::string_view branch, std::string_view at)
{
    if (auto it = h.heads.find(std::string(at)); it != h.heads.end()) return it->second;
    if (auto i = h.find(at)) {
        if (h.is_point(*i)) return *i;
        return sql_error("22023", std::format("point \"{}\" is not kept (past the history's retention)", at));
    }
    auto ts = parse_timestamp(at, true);
    if (!ts) {
        return sql_error_detail("22023", std::format("\"{}\" names no branch, point or time", at),
                                "A branch's name, a point's ID (memoria_points.point) or a timestamp.");
    }
    const int64_t unix_us = *ts + UnixOf2000;
    auto head = h.heads.find(std::string(branch));
    if (head == h.heads.end()) return sql_error("22023", std::format("branch \"{}\" does not exist", branch));
    for (std::optional<size_t> i = head->second; i; i = h.parent(*i)) {
        if (h.is_point(*i) && h.infos[*i].timestamp && int64_t(h.infos[*i].timestamp) <= unix_us) return *i;
    }
    return sql_error("22023", std::format("branch \"{}\" has no point at or before {}", branch, at));
}

}

namespace {

// A commit of the store (a branch made, deleted, reset): the store's one
// writer, a point at once; every open branch's view after it.
template <typename Fn>
Expected<void> store_commit(Storage::Impl& m, Fn&& fn)
{
    // Inside a statement that writes (a function's INSERT, a writing
    // function's call): the store's writer is the transaction's (G-R1: the
    // store refused a second one, XX000).
    if (m.holds_writer || m.writing()) {
        return sql_error_detail("25001", "a branch's operation cannot run in a statement that writes",
                                "It is a commit of the store of its own: call it in a statement (or function) that only reads.");
    }
    // A wait for the writer as a write's: lock_timeout, statement_timeout (G-R1: it waited forever).
    m.timeouts_from_settings();
    LOGOS_TRY_VOID(m.acquire_writer());
    StackSuspend suspend;
    auto r = catch_as_error([&]{ fn(); });
    if (r) {
        const uint64_t seq = ++m.sh->commits;
        auto h = catch_as_error([&]{ return m.sh->open_heads(); });
        if (h) m.sh->set_durable(seq, std::move(*h));
        else r = std::unexpected(std::move(h.error()));
    }
    m.release_writer();
    {
        std::lock_guard lk(m.sh->fiber_mutex);
        m.sh->fiber_cv.notify_all();
    }
    return r;
}

template <typename W>
void commit_point(W& w)
{
    try {
        store::internal::commit(w, ConsistencyPoint::YES);
    }
    catch (...) {
        if (w->is_active()) store::internal::rollback(w);
        throw;
    }
}

}

namespace {

// A branch's operation is the store's: its thread's (G-R1: a function that
// called memoria_branch ran on another thread and used the store there).
[[gnu::cold]] Unexpected branch_off_home(const char* fn)
{
    return sql_error_detail("0A000", std::format("{} runs on its database's own thread", fn),
                            "A server runs a statement that names memoria_ or calls a function that does there "
                            "(docs/msqld-parallelism-design.md, P3.2).");
}

}

Expected<void> Storage::create_branch(std::string_view name, std::string_view at)
{
    auto& m = *impl_;
    if (!m.sh->swmr) return no_branches();
    if (MMA_UNLIKELY(!m.on_home())) return branch_off_home("memoria_branch");
    if (in_block()) {
        return sql_error("25001", "memoria_branch cannot run inside a transaction block");
    }
    LOGOS_TRY_VOID(check_branch_name(name));
    LOGOS_TRY(bool taken, catch_as_error([&]{ return has_branch(*m.sh->swmr, name); }));
    if (taken) {
        return sql_error("42710", std::format("branch \"{}\" already exists", name));
    }
    // Where: `at`, else what the session reads (its point, its branch's head).
    std::string where(at);
    if (where.empty()) where = m.sh->pinned ? m.sh->point : m.sh->branch;
    LOGOS_TRY(auto h, catch_as_error([&]{ return HistoryView(*m.sh->swmr); }));
    LOGOS_TRY(size_t i, resolve_at(h, m.sh->branch, where));
    const auto source = h.infos[i].snapshot_id;
    const bool by_name = h.heads.contains(where);
    return store_commit(m, [&] {
        auto w = by_name ? store::internal::branch_from(*m.sh->swmr, U8StringView(where), U8StringView(name))
                         : store::internal::branch_from(*m.sh->swmr, source, U8StringView(name));
        m.sh->keep_point(*w);
        commit_point(w);
    });
}

namespace {

// BR-L6: a branch with sessions (a server's, told by `in_use`; else the
// open Storage of it) is not deleted or reset.
Expected<void> check_branch_free(Storage::Impl& m, std::string_view name, std::optional<bool> in_use, const char* fn)
{
    if (name == "main") {
        return sql_error("0A000", std::format("{}: the branch main cannot be deleted or reset", fn));
    }
    if (name == m.sh->branch) {
        return sql_error("55006", std::format("{}: \"{}\" is the session's branch", fn, name));
    }
    LOGOS_TRY(bool there, catch_as_error([&]{ return has_branch(*m.sh->swmr, name); }));
    if (!there) {
        return sql_error("22023", std::format("branch \"{}\" does not exist", name));
    }
    bool open = in_use.value_or(false);
    if (!in_use) {
        for (auto& b: m.sh->open_branches()) {
            // A point's sessions read what stays (the points are held).
            if (b->branch == name && !b->removed && !b->pinned && b->branch_sessions > 0) open = true;
        }
    }
    if (open) {
        return sql_error_detail("55006", std::format("branch \"{}\" is being accessed by other users", name),
                                "Its sessions end first (a server's: pg_terminate_backend).");
    }
    return {};
}

// The removal is a commit of the writer on main (a writer cannot remove its
// own branch): an empty transient snapshot of main.
void remove_branch_now(Storage::Impl& m, std::string_view name)
{
    auto w = store::internal::begin(*m.sh->swmr, U8StringView("main"));
    try {
        w->remove_branch(U8StringView(name));
        // A commit of main, its head: a point as any (G-R9: transient, it
        // was listed and memoria_snapshot() named it, and `db@` it failed).
        m.sh->keep_point(*w);
    }
    catch (...) {
        if (w->is_active()) store::internal::rollback(w);
        throw;
    }
    commit_point(w);
    for (auto& b: m.sh->open_branches()) {
        if (b->branch == name && !b->pinned) b->removed = true;
    }
}

struct Deleting {
    Storage::StoreHost& h;
    std::string n;
    Deleting(Storage::StoreHost& host, std::string_view name): h(host), n(name) { h.deleting.insert(n); }
    ~Deleting() { h.deleting.erase(n); }
};

// G-R5: a reset a crash broke off is finished at the store's open: its
// holding branch (made first, removed last) left means the branch was
// removed or not; made again at the held point, the holding one removed.
void finish_resets(Storage::Impl& m)
{
    constexpr std::string_view prefix = "\x01reset ";
    std::vector<std::string> holds;
    for (const auto& b: m.sh->swmr->branches()) {
        std::string_view n(b.data(), b.size());
        if (n.starts_with(prefix)) holds.emplace_back(n);
    }
    for (const auto& hold: holds) {
        const std::string name = hold.substr(prefix.size());
        if (!has_branch(*m.sh->swmr, name)) {
            auto w = store::internal::branch_from(*m.sh->swmr, U8StringView(hold), U8StringView(name));
            m.sh->keep_point(*w);
            commit_point(w);
        }
        remove_branch_now(m, hold);
    }
}

}

Expected<void> Storage::delete_branch(std::string_view name, std::optional<bool> in_use)
{
    auto& m = *impl_;
    if (!m.sh->swmr) return no_branches();
    if (MMA_UNLIKELY(!m.on_home())) return branch_off_home("memoria_branch_delete");
    if (in_block()) {
        return sql_error("25001", "memoria_branch_delete cannot run inside a transaction block");
    }
    LOGOS_TRY_VOID(check_branch_free(m, name, in_use, "memoria_branch_delete"));
    Deleting deleting(*m.sh->host, name);
    return store_commit(m, [&] { remove_branch_now(m, name); });
}

Expected<void> Storage::reset_branch(std::string_view name, std::string_view at, std::optional<bool> in_use)
{
    auto& m = *impl_;
    if (!m.sh->swmr) return no_branches();
    if (MMA_UNLIKELY(!m.on_home())) return branch_off_home("memoria_branch_reset");
    if (in_block()) {
        return sql_error("25001", "memoria_branch_reset cannot run inside a transaction block");
    }
    LOGOS_TRY_VOID(check_branch_free(m, name, in_use, "memoria_branch_reset"));
    LOGOS_TRY(auto h, catch_as_error([&]{ return HistoryView(*m.sh->swmr); }));
    LOGOS_TRY(size_t i, resolve_at(h, name, at));
    const auto source = h.infos[i].snapshot_id;
    Deleting deleting(*m.sh->host, name);
    // A branch is made at a persistent point only, and the removal makes
    // the branch's points transient: a branch of the store's own (its name
    // has a control character: no user's) holds the point meanwhile. Four
    // commits; a crash between them is finished at the next open
    // (finish_resets, G-R5).
    const std::string hold = std::string("\x01reset ") + std::string(name);
    return store_commit(m, [&] {
        if (has_branch(*m.sh->swmr, hold)) remove_branch_now(m, hold);
        {
            auto w = store::internal::branch_from(*m.sh->swmr, source, U8StringView(hold));
            commit_point(w);
        }
        remove_branch_now(m, name);
        {
            auto w = store::internal::branch_from(*m.sh->swmr, U8StringView(hold), U8StringView(name));
            m.sh->keep_point(*w);
            commit_point(w);
        }
        remove_branch_now(m, hold);
    });
}

Expected<std::vector<Storage::BranchRow>> Storage::branches()
{
    auto& m = *impl_;
    if (!m.sh->swmr) return std::vector<BranchRow>{};
    if (MMA_UNLIKELY(!m.on_home())) {
        return sql_error("0A000", "a database's branches are listed on its own thread (docs/msqld-parallelism-design.md, P3.2)");
    }
    return catch_as_error([&]{
        HistoryView h(*m.sh->swmr);
        std::vector<BranchRow> rows;
        for (const auto& [name, hi]: h.heads) {
            if (name.starts_with('\x01')) continue;   // the store's own (reset_branch's)
            BranchRow r;
            r.name = name;
            const auto& head = h.infos[hi];
            r.head = h.name(hi);
            r.sequence = head.sequence_id;
            r.time = head.timestamp ? int64_t(head.timestamp) - UnixOf2000 : 0;
            // Where it was made: the first of its snapshots' parent (on
            // another branch).
            size_t first = hi;
            while (auto p = h.parent(first)) {
                if (h.infos[*p].branch != h.infos[first].branch && !h.infos[*p].branch.to_std_string().starts_with('\x01')) {
                    r.made_from = h.infos[*p].branch.to_std_string();
                    r.made_at = h.name(*p);
                    break;
                }
                first = *p;
            }
            rows.push_back(std::move(r));
        }
        return rows;
    });
}

Expected<std::vector<Storage::PointRow>> Storage::points(bool ancestry)
{
    auto& m = *impl_;
    if (!m.sh->swmr) return std::vector<PointRow>{};
    if (MMA_UNLIKELY(!m.on_home())) {
        return sql_error("0A000", "a database's history is listed on its own thread (docs/msqld-parallelism-design.md, P3.2)");
    }
    return catch_as_error([&]{
        HistoryView h(*m.sh->swmr);
        std::vector<PointRow> rows;
        auto row = [&](size_t i) {
            const auto& in = h.infos[i];
            PointRow r;
            r.point = h.name(i);
            // The parent point (the transient ones between skipped).
            for (auto p = h.parent(i); p; p = h.parent(*p)) {
                if (h.is_point(*p)) {
                    r.parent = h.name(*p);
                    break;
                }
            }
            r.branch = in.branch.to_std_string();
            r.sequence = in.sequence_id;
            r.time = in.timestamp ? int64_t(in.timestamp) - UnixOf2000 : 0;
            rows.push_back(std::move(r));
        };
        if (ancestry) {
            // From what the session reads: its point, or its branch's head.
            std::optional<size_t> i;
            if (m.sh->pinned) i = h.find(m.sh->point);
            else if (auto it = h.heads.find(m.sh->branch); it != h.heads.end()) i = it->second;
            for (; i; i = h.parent(*i)) {
                if (h.is_point(*i)) row(*i);
            }
        }
        else {
            for (size_t i = 0; i < h.infos.size(); i++) {
                if (i && h.is_point(i)) row(i);   // not the history's root (the store's creation)
            }
            std::sort(rows.begin(), rows.end(), [](const auto& a, const auto& b) { return a.sequence > b.sequence; });
        }
        return rows;
    });
}

std::optional<std::string> Storage::current_point() const
{
    auto& m = *impl_;
    if (!m.sh->swmr) return std::nullopt;
    if (m.sh->pinned) return m.sh->point;
    auto r = catch_as_error([&]{
        const auto& v = m.oview ? m.oview : m.sh->durable_view;
        if (!v) return std::optional<std::string>{};
        if (!v->is_system_snapshot()) return std::optional<std::string>(std::to_string(v->sequence_id()));
        // A flush's consistency point over the head: the same rows as the
        // commit under it, the point (G-R7: its own number named no point).
        HistoryView h(*m.sh->swmr);
        auto it = h.by_id.find(v->snapshot_id().to_u8().to_std_string());
        for (std::optional<size_t> i = it == h.by_id.end() ? std::nullopt : std::optional<size_t>(it->second); i; i = h.parent(*i)) {
            if (!h.infos[*i].system) return std::optional<std::string>(h.name(*i));
        }
        return std::optional<std::string>{};
    });
    return r ? *r : std::nullopt;
}

bool Storage::pinned() const noexcept { return impl_->sh->pinned; }

const std::string& Storage::point() const noexcept { return impl_->sh->point; }

void Storage::set_history_retention(std::chrono::seconds s) noexcept { impl_->sh->host->retention = s; }

Expected<std::unique_ptr<Storage>> Storage::open_point(std::string_view at) const
{
    auto& m0 = *impl_;
    if (!m0.sh->swmr) return no_branches();
    if (MMA_UNLIKELY(!m0.on_home())) {
        return sql_error("0A000", "a point is opened on its database's thread (docs/msqld-parallelism-design.md, P3.2)");
    }
    LOGOS_TRY(auto h, catch_as_error([&]{ return HistoryView(*m0.sh->swmr); }));
    LOGOS_TRY(size_t i, resolve_at(h, m0.sh->branch, at));
    const auto id = h.infos[i].snapshot_id;
    const std::string text = h.name(i);
    for (auto& b: m0.sh->open_branches()) {
        if (b->pinned && b->point == text) {
            std::unique_ptr<Storage> s(new Storage());
            s->impl_ = std::make_unique<Impl>(std::move(b)); s->impl_->self = &*s;
            s->impl_->restore_committed();
            s->impl_->committed_version = s->version_;
            return std::move(s);
        }
    }
    auto sh = Shared::make(m0.sh->host, h.infos[i].branch.to_std_string());
    sh->pinned = true;
    sh->point = text;
    std::unique_ptr<Storage> s(new Storage());
    s->impl_ = std::make_unique<Impl>(std::move(sh)); s->impl_->self = &*s;
    auto& m = *s->impl_;
    LOGOS_TRY_VOID(catch_as_error([&]{ m.sh->durable_view = m.sh->swmr->open(id, true); }));
    LOGOS_TRY_VOID(m.open_view());
    if (!m.objects || !m.names || !m.depends) {
        m.drop_branch();
        return make_error(ErrorCode::INVALID_ARGUMENT, "point {} of {} has no SQL catalog", text, m.sh->path);
    }
    auto l = m.load();
    m.drop_branch();
    LOGOS_TRY_VOID(std::move(l));
    m.keep_committed(s->version_);
    LOGOS_TRY_VOID(attach_catalog_relations(*s));
    return std::move(s);
}

StoreKind Storage::kind() const noexcept
{
    return impl_->sh->swmr ? StoreKind::swmr : impl_->sh->oltp ? StoreKind::oltp : StoreKind::memory;
}

bool Storage::temp_touched() const noexcept { return impl_->temp_touched; }

bool Storage::session_store_made() const noexcept { return impl_->temp && impl_->temp->store; }

uint32_t Storage::database_oid() const noexcept
{
    const uint32_t o = impl_->cat().database_oid;
    return o ? o : 5;
}

Expected<void> Storage::set_database_oid(uint32_t oid)
{
    if (in_transaction()) return make_error(ErrorCode::INVALID_ARGUMENT, "the database's OID is set outside a transaction");
    LOGOS_TRY_VOID(begin_statement(true));
    auto r = [&]() -> Expected<void> {
        LOGOS_TRY_VOID(writing());
        auto& m = *impl_;
        LOGOS_TRY(auto o, m.object(DatabaseOid));
        o.datoid = oid;
        LOGOS_TRY(auto bytes, Impl::encode(o));
        LOGOS_TRY_VOID(m.obj_update(DatabaseOid, bytes));
        m.wcat().database_oid = oid;
        version_++;
        return {};
    }();
    LOGOS_TRY_VOID(end_statement(bool(r)));
    return r;
}

bool Storage::ctype_utf8() const noexcept
{
    return impl_->cat().ctype_utf8;
}

Expected<void> Storage::set_locale(std::string_view locale)
{
    if (in_transaction()) return make_error(ErrorCode::INVALID_ARGUMENT, "the database's locale is set outside a transaction");
    const bool utf8 = locale == "C.UTF-8";
    if (!utf8 && locale != "C") return make_error(ErrorCode::INVALID_ARGUMENT, "a database's locale is C or C.UTF-8, not {}", locale);
    LOGOS_TRY_VOID(begin_statement(true));
    auto r = [&]() -> Expected<void> {
        LOGOS_TRY_VOID(writing());
        auto& m = *impl_;
        LOGOS_TRY(auto o, m.object(DatabaseOid));
        o.locale = utf8 ? "C.UTF-8" : "";
        LOGOS_TRY(auto bytes, Impl::encode(o));
        LOGOS_TRY_VOID(m.obj_update(DatabaseOid, bytes));
        m.wcat().ctype_utf8 = utf8;
        version_++;
        return {};
    }();
    LOGOS_TRY_VOID(end_statement(bool(r)));
    return r;
}

const std::string& Storage::name() const noexcept
{
    return impl_->sh->name;
}

void Storage::set_name(std::string name)
{
    impl_->sh->name = std::move(name);
}

const std::string& Storage::path() const noexcept
{
    // A test's OLTP store in a file of its own is an in-memory database's.
    static const std::string none;
    return impl_->sh->oltp_temp ? none : impl_->sh->path;
}
bool Storage::dirty() const noexcept { return impl_->sh->dirty; }

void Storage::set_fiber_sessions() noexcept { impl_->sh->fiber_waits = true; }

bool Storage::writers_busy() const
{
    auto& sh = *impl_->sh;
    auto busy = [&] {
        if (sh.writer_waiters > 0) return true;
        for (const auto& [branch, w]: sh.writers) {
            if (w.owner) return true;
        }
        return false;
    };
    if (sh.fiber_waits) {
        std::lock_guard lk(sh.fiber_mutex);
        return busy();
    }
    std::lock_guard lk(sh.writer_mutex);
    return busy();
}

std::unique_ptr<Storage> Storage::session() const
{
    std::unique_ptr<Storage> s(new Storage());
    s->impl_ = std::make_unique<Impl>(impl_->sh); s->impl_->self = &*s;
    s->impl_->restore_committed();
    s->impl_->committed_version = s->version_;
    if (impl_->cl) s->impl_->cl = impl_->cl->session();   // CL3: the cluster's session of its own
    return s;
}

// kb-anchor: sql.storage.end_statement
Expected<void> Storage::end_statement_local(bool ok, bool wrote)
{
    if (explicit_) {
        // A statement of a transaction block that changed the catalog: its
        // relations' keys' OIDs now, the ones its later reads and its commit
        // see (S-R10: given at the commit, a read before saw others).
        auto& m = *impl_;
        if (ok && (m.writing() || m.twriting()) && m.catalog_changed(version_) && m.keys_version != version_) {
            LOGOS_TRY_VOID(m.assign_keys());
            m.keys_version = version_;
        }
        return {};
    }
    auto& m = *impl_;
    m.drop_undo();
    if (!m.open()) {
        return {};
    }
    // A sequence's state changed: the transaction writes (S2).
    wrote = wrote || m.seq_changed;
    if (!wrote || !(m.writing() || m.twriting())) {
        m.seq_drop_cache();
        aborted_ = false;
        // The savepoints' snapshots too (P1 step 3: a block that only read
        // left them in the store's history, and in its file).
        m.drop_branch();
        m.drop_marks();
        return {};
    }
    aborted_ = false;
    // The transaction's cache of sequences' states to their rows, before the
    // commit (docs/sql-sequences-design.md, section 2); a failure is the
    // statement's, rolled back.
    std::optional<Error> seq_error;
    // The relations' keys' OIDs of a changed catalog (series 6 R1); a
    // cluster's prepared writer had them before its prepare (CL3).
    if (ok && m.catalog_changed(version_) && !m.tp_prepared) {
        if (auto w = m.assign_keys(); !w) {
            seq_error = std::move(w.error());
            ok = false;
        }
    }
    if (ok) {
        if (auto w = m.seq_flush(); !w) {
            seq_error = std::move(w.error());
            ok = false;
        }
    }
    m.seq_drop_cache();
    if (!m.writing()) {
        // The session's temporary relations only (SS-2): the session store's
        // commit; the database's catalog is not published again.
        auto r = ok ? m.tcommit() : Expected<void>{};
        m.drop_branch();
        m.drop_marks();
        if (ok && r) {
            if (m.catalog_changed(version_)) m.keep_temp(version_);
            return {};
        }
        if (m.catalog_changed(version_)) {
            version_++;
            m.restore_committed();
            m.committed_version = version_;
        }
        if (!r) return r;
        if (seq_error) return std::unexpected(std::move(*seq_error));
        return {};
    }
    if (ok && m.is_oltp()) {
        // The OLTP store's commit (P4): one that changed the catalog is a
        // consistency point at once; one of rows only is made without, and
        // waits for the group's (wait_durable).
        const bool catalog = m.catalog_changed(version_);
        // --no-sync: a commit of rows only is made without a consistency
        // point, its head published to this thread's readers in memory, no
        // group commit's wait (a flusher waited there for another session's
        // open writer); the server's checkpoint writes the heads. The readers
        // of other threads open the points only (OLTPReaderHub): a server
        // of threads makes each commit one (no device flush: cheap).
        const bool no_sync = store_no_sync();
        const bool point = catalog || (no_sync && store_no_sync_points());
        // P3.2: the readers of other threads wait while the head is
        // published before the catalog version that goes with it.
        struct Changing {
            std::atomic<bool>& flag;
            bool on;
            ~Changing() { if (on) flag.store(false, std::memory_order_seq_cst); }
        } changing{m.sh->catalog_changing, catalog};
        if (catalog) m.sh->catalog_changing.store(true, std::memory_order_seq_cst);
        auto r = catch_as_error([&]{
            store::internal::commit(m.owriter, point ? ConsistencyPoint::YES : ConsistencyPoint::NO);
        });
        // The session store's after the database's (SS-2).
        if (r) r = m.tcommit();
        uint64_t seq = 0;
        if (r) {
            seq = ++m.sh->commits;
            if (no_sync && !point) m.sh->dirty = true;
            if (point || no_sync) {
                auto h = catch_as_error([&]{ return m.sh->open_heads(); });
                if (h) {
                    m.sh->set_durable(seq, std::move(*h));
                }
                std::lock_guard lk(m.sh->fiber_mutex);
                m.sh->fiber_cv.notify_all();
            }
        }
        m.drop_branch();
        if (!r) {
            version_++;
            LOGOS_TRY_VOID(m.open_view());
            auto l = m.load();
            m.drop_branch();
            if (l) {
                if (auto* s = m.ts(); s && s->committed) Impl::add_part(m.wcat(), *s->committed);
                m.keep_committed(version_);
            }
            return r;
        }
        if (catalog) {
            m.keep_committed(version_);
            return {};
        }
        if (point || no_sync) return {};
        return m.wait_durable(seq);
    }
    if (ok) {
        impl_->sh->dirty = true;
        // A transaction branched from a master another session's commit
        // replaced: refused (the branch's writer is held to the
        // transaction's end, so it is not expected).
        LOGOS_TRY(bool moved, catch_as_error([&]{ return m.base != m.store->master()->uuid(); }));
        if (moved) {
            m.drop_branch();
            m.drop_marks();
            if (m.catalog_changed(version_)) {
                version_++;
                m.restore_committed();
                m.committed_version = version_;
            }
            return sql_error("40001", "could not serialize access due to concurrent update");
        }
        auto r = catch_as_error([&]{
            // The history is not kept: the master before is dropped (not the
            // store's root), its blocks freed when no snapshot holds them,
            // and the transaction's savepoints' snapshots.
            auto before = m.marks.empty() ? m.snp->parent() : m.marks.front()->parent();
            store::internal::commit(m.snp);
            m.snp->set_as_master();
            m.sh->commits++;
            m.drop_marks();
            if (before && before->has_parent()) {
                // Another session's branch on it: dropped when that ends.
                m.sh->drop_replaced(m.base, std::move(before));
            }
        });
        if (r) r = m.tcommit();
        m.drop_branch();
        if (!r) {
            // The store's state after a failed commit: read again.
            version_++;
            LOGOS_TRY_VOID(m.open_view());
            auto l = m.load();
            m.drop_branch();
            if (l) {
                if (auto* s = m.ts(); s && s->committed) Impl::add_part(m.wcat(), *s->committed);
                m.keep_committed(version_);
            }
            return r;
        }
        if (m.catalog_changed(version_)) m.keep_committed(version_);
        return {};
    }
    m.drop_branch();
    m.drop_marks();
    if (m.catalog_changed(version_)) {
        version_++;
        m.restore_committed();
        m.committed_version = version_;
    }
    if (seq_error) return std::unexpected(std::move(*seq_error));
    return {};
}

bool Storage::in_subtransaction() const noexcept
{
    // OLTP's undo marks, the memory store's savepoint snapshots: PL/pgSQL's
    // EXCEPTION blocks' too (dropped at the transaction's end).
    return !impl_->osp.empty() || !impl_->savepoints.empty();
}

// kb-anchor: sql.storage.savepoint
Expected<void> Storage::savepoint(std::string_view name, bool internal)
{
    if (!explicit_ && !internal) {
        return sql_error("25P01", "SAVEPOINT can only be used in transaction blocks");
    }
    auto& m = *impl_;
    if (m.cl) [[unlikely]] m.cl_sps.emplace_back(std::string(name), m.cl_writes);
    if (m.is_oltp()) {
        // One linear branch, no snapshot to go back to: an undo log of the
        // rows written from here (F4, docs/sql-functions-design.md 6).
        m.osp.push_back(Impl::OltpSavepoint{std::string(name), m.undo.size(), m.catalog_writes, m.ts() ? m.ts()->writes : 0,
                                            m.seq_cache, m.seq_changed});
        m.sp_paths.resize(m.osp.size() - 1);
        m.sp_paths.push_back(m.path);
        return {};
    }
    LOGOS_TRY_VOID(m.writer());
    // The states changed so far are the savepoint's (a rollback to it keeps them).
    LOGOS_TRY_VOID(m.seq_flush());
    LOGOS_TRY_VOID(catch_as_error([&]{
        store::internal::commit(m.snp);
        auto mark = m.snp;
        m.marks.push_back(mark);
        m.savepoints.emplace_back(std::string(name), mark);
        m.sp_paths.resize(m.savepoints.size() - 1);
        m.sp_paths.push_back(m.path);
        m.sp_twrites.resize(m.savepoints.size() - 1);
        m.sp_twrites.push_back(m.ts() ? m.ts()->writes : 0);
        m.snp = store::internal::branch(*mark);
    }));
    return m.reopen();
}

Expected<void> Storage::rollback_to(std::string_view name, bool internal)
{
    if (!explicit_ && !internal) {
        return sql_error("25P01", "ROLLBACK TO SAVEPOINT can only be used in transaction blocks");
    }
    auto& m = *impl_;
    if (m.cl) [[unlikely]] {
        // CL3: the cluster's catalog keeps no inverses (an OLTP store's DDL).
        auto it = std::find_if(m.cl_sps.rbegin(), m.cl_sps.rend(), [&](const auto& x) { return x.first == name; });
        if (it != m.cl_sps.rend()) {
            if (it->second != m.cl_writes) {
                return sql_error_detail("0A000", "rolling back role changes to a savepoint is not supported",
                                        "Roles are kept in the cluster's system database, whose catalog keeps no inverses of its "
                                        "changes; the role statements after the savepoint can only be rolled back with the "
                                        "transaction.");
            }
            m.cl_sps.erase(it.base(), m.cl_sps.end());
        }
    }
    if (m.is_oltp()) return oltp_rollback_to(name);
    auto it = std::find_if(m.savepoints.rbegin(), m.savepoints.rend(), [&](const auto& s) { return s.first == name; });
    if (it == m.savepoints.rend()) {
        return sql_error("3B001", std::format("savepoint \"{}\" does not exist", name));
    }
    // The session store has no savepoints (SS-2): a temporary relation
    // written since this one can not go back to it.
    const size_t at = size_t(std::distance(m.savepoints.begin(), it.base())) - 1;
    if (m.ts() && at < m.sp_twrites.size() && m.sp_twrites[at] != m.ts()->writes) {
        return sql_error_detail("0A000", "rolling back temporary relations to a savepoint is not supported",
            "A temporary relation was written after the savepoint; temporary relations are kept in the "
            "session's store, which has no savepoints.");
    }
    // The temporary part as it is (none of it is after the savepoint).
    auto tpart = m.ts() ? Impl::temp_part(m.cat()) : nullptr;
    // The savepoint stays; the later ones go (their snapshots are marks).
    m.savepoints.erase(it.base(), m.savepoints.end());
    m.sp_twrites.resize(m.savepoints.size());
    m.seq_drop_cache();   // the rows are as the savepoint's snapshot
    m.sp_paths.resize(m.savepoints.size());
    m.path = m.sp_paths.back();
    auto mark = m.savepoints.back().second;
    // The transaction's branch replaced, its base kept (its marks are on it).
    m.sh->add_branch(m.base);
    m.drop_branch(false);
    LOGOS_TRY_VOID(catch_as_error([&]{ m.snp = store::internal::branch(*mark); }));
    LOGOS_TRY_VOID(m.reopen());
    version_++;
    aborted_ = false;
    LOGOS_TRY_VOID(m.load());
    if (tpart) Impl::add_part(m.wcat(), *tpart);
    return {};
}

// OLTP's ROLLBACK TO (F4): the undo log applied backwards to the savepoint's
// mark; a heap row deleted comes back under a new RID, the entries before
// mapped to it.
Expected<void> Storage::oltp_rollback_to(std::string_view name)
{
    auto& m = *impl_;
    auto it = std::find_if(m.osp.rbegin(), m.osp.rend(), [&](const auto& s) { return s.name == name; });
    if (it == m.osp.rend()) {
        return sql_error("3B001", std::format("savepoint \"{}\" does not exist", name));
    }
    auto& sp = *it;
    if (sp.version != m.catalog_writes) {
        const char* kn = m.sh->swmr ? "SWMR" : "OLTP";
        return sql_error_detail("0A000", std::format("rolling back DDL to a savepoint is not supported by this database's store ({})", kn),
                                std::format("The catalog was changed after the savepoint; an {} store keeps the rows' inverses, not the catalog's.", kn));
    }
    if (m.ts() && sp.twrites != m.ts()->writes) {
        return sql_error_detail("0A000", "rolling back temporary relations to a savepoint is not supported",
            "A temporary relation was written after the savepoint; temporary relations are kept in the "
            "session's store, which has no savepoints.");
    }
    const size_t mark = sp.mark;
    m.undoing = true;
    struct Done { Impl& m; ~Done() { m.undoing = false; } } done{m};
    std::map<std::pair<std::string, int64_t>, int64_t> moved;
    auto at = [&](const std::string& key, int64_t rid) {
        auto f = moved.find({key, rid});
        return f == moved.end() ? rid : f->second;
    };
    while (m.undo.size() > mark) {
        Impl::Undo u = std::move(m.undo.back());
        m.undo.pop_back();
        auto t = table(u.key);
        if (!t) return make_error(ErrorCode::INVALID_ARGUMENT, "ROLLBACK TO: table {} is gone", u.key);
        const int64_t rid = at(u.key, u.rid);
        if (!u.done) {
            // A write that failed half way: its index keys put back one by one
            // (adding a key is idempotent, removing a missing one does nothing);
            // the row itself was not written.
            LOGOS_TRY_VOID(m.repair(*t, u));
            continue;
        }
        if (u.op == 'i') {
            LOGOS_TRY_VOID(remove(*t, rid, u.nrow));
        }
        else if (u.op == 'u') {
            LOGOS_TRY(const int64_t back, put(*t, rid, u.row, &u.nrow));
            if (back != u.rid2) moved[{u.key, u.rid2}] = back;
        }
        else {
            LOGOS_TRY(const int64_t back, put(*t, std::nullopt, u.row, nullptr));
            if (back != u.rid) moved[{u.key, u.rid}] = back;
        }
    }
    m.seq_cache = sp.seqs;
    m.seq_changed = sp.seq_changed;
    // The savepoint stays; the later ones go.
    m.osp.erase(it.base(), m.osp.end());
    m.sp_paths.resize(m.osp.size());
    if (m.path != m.sp_paths.back()) {
        m.path = m.sp_paths.back();
        rebind();
    }
    // The failed statement's writes undone with the rest: the block goes on.
    aborted_ = false;
    return {};
}

Expected<void> Storage::release(std::string_view name, bool internal)
{
    if (!explicit_ && !internal) {
        return sql_error("25P01", "RELEASE SAVEPOINT can only be used in transaction blocks");
    }
    auto& m = *impl_;
    if (m.cl) [[unlikely]] {
        auto it = std::find_if(m.cl_sps.rbegin(), m.cl_sps.rend(), [&](const auto& x) { return x.first == name; });
        if (it != m.cl_sps.rend()) m.cl_sps.erase(std::prev(it.base()), m.cl_sps.end());
    }
    if (m.is_oltp()) {
        auto it = std::find_if(m.osp.rbegin(), m.osp.rend(), [&](const auto& s) { return s.name == name; });
        if (it == m.osp.rend()) {
            return sql_error("3B001", std::format("savepoint \"{}\" does not exist", name));
        }
        m.osp.erase(std::prev(it.base()), m.osp.end());
        m.sp_paths.resize(m.osp.size());
        // No savepoint left: the rows' inverses are not needed.
        if (m.osp.empty()) m.drop_undo();
        return {};
    }
    auto it = std::find_if(m.savepoints.rbegin(), m.savepoints.rend(), [&](const auto& s) { return s.first == name; });
    if (it == m.savepoints.rend()) {
        return sql_error("3B001", std::format("savepoint \"{}\" does not exist", name));
    }
    m.savepoints.erase(std::prev(it.base()), m.savepoints.end());
    m.sp_paths.resize(m.savepoints.size());
    m.sp_twrites.resize(m.savepoints.size());
    return {};
}

Expected<void> Storage::begin()
{
    if (explicit_) {
        // PostgreSQL warns and goes on.
        return {};
    }
    LOGOS_TRY_VOID(begin_statement());
    explicit_ = true;
    implicit_ = false;
    impl_->txn_wrote = false;
    impl_->temp_touched = false;
    impl_->txn_path = impl_->path;
    impl_->sp_paths.clear();
    impl_->sp_twrites.clear();
    impl_->drop_undo();
    return {};
}

Expected<void> Storage::commit()
{
    if (!explicit_) {
        return {};
    }
    explicit_ = false;
    implicit_ = false;
    const bool wrote = impl_->txn_wrote;
    impl_->txn_wrote = false;
    return end_statement(true, wrote);
}

void Storage::mark_written() noexcept
{
    impl_->txn_wrote = true;
}

bool Storage::aborted_released() const noexcept
{
    return aborted_ && !impl_->holds_writer && impl_->sp_paths.empty() && !impl_->tp_prepared;
}

void Storage::abort() noexcept
{
    aborted_ = explicit_;
    if (!aborted_) return;
    auto& m = *impl_;
    if (!m.holds_writer || !m.sp_paths.empty() || m.tp_prepared) return;
    const bool implicit = implicit_;
    (void)rollback();
    // The block stays (only its end runs; no snapshot needed for it).
    if (!begin()) explicit_ = true;
    set_implicit(implicit);
    aborted_ = true;
}

Expected<void> Storage::rollback()
{
    if (!explicit_) {
        return {};
    }
    explicit_ = false;
    implicit_ = false;
    if (impl_->path != impl_->txn_path) {
        impl_->path = impl_->txn_path;
        version_++;
    }
    impl_->txn_wrote = false;
    return end_statement(false);
}

// ---- the catalog

bool Storage::key_named(uint64_t schema, std::string_view name) const
{
    for (const auto& [k, t]: impl_->cat().tables) {
        if (t->schema != schema) continue;
        for (const auto& u: t->uniques) {
            if (u.name == name) return true;
        }
    }
    return false;
}

std::shared_ptr<Table> Storage::table(std::string_view name) const
{
    auto it = impl_->cat().tables.find(name);
    return it == impl_->cat().tables.end() ? nullptr : it->second;
}

std::shared_ptr<const External> Storage::external(std::string_view name) const
{
    auto it = impl_->externals.find(name);
    return it == impl_->externals.end() ? nullptr : it->second;
}

Storage::Contents Storage::contents() const
{
    Contents c;
    for (const auto& [n, o]: impl_->cat().schemas) c.schemas.emplace_back(n, o);
    std::ranges::sort(c.schemas, {}, [](const auto& s) { return s.second; });
    for (const auto& [k, t]: impl_->cat().tables) c.tables.push_back(t);
    for (const auto& [k, v]: impl_->cat().views) c.views.push_back(&v);
    for (const auto& [k, ix]: impl_->cat().indexes) c.indexes.push_back(&ix);
    for (const auto& [k, e]: impl_->externals) c.externals.emplace_back(key_schema(k), e);
    for (const auto& [k, q]: impl_->cat().sequences) c.sequences.push_back(q);
    for (const auto& [k, f]: impl_->cat().functions) c.functions.push_back(f);
    for (const auto& [k, u]: impl_->cat().types) c.types.push_back(u);
    return c;
}

// ---- user types (docs/sql-pg-gaps-design.md, G3)

std::optional<SqlType> Storage::user_type(std::string_view schema, std::string_view name) const
{
    auto u = user_type_named(schema, name);
    if (!u) return std::nullopt;
    return u->type_named(name);
}

std::shared_ptr<const UserType> Storage::user_type_in(uint64_t schema, std::string_view name) const
{
    const auto& types = impl_->cat().types;
    auto it = types.find(rel_key(schema, name));
    if (it != types.end()) return it->second;
    for (const auto& [k, u]: types) {   // G14: a range's multirange
        if (u->kind == 'r' && u->mr_name == name && u->mr_schema == schema) return u;
    }
    return nullptr;
}

std::shared_ptr<const UserType> Storage::user_type_named(std::string_view schema, std::string_view name) const
{
    if (!schema.empty()) {
        auto s = schema_oid(schema);
        return s ? user_type_in(*s, name) : nullptr;
    }
    for (uint64_t s: search_schema_oids()) {
        if (auto u = user_type_in(s, name)) return u;
    }
    return nullptr;
}

std::shared_ptr<const UserType> Storage::user_type_by_rid(uint64_t rid) const
{
    for (const auto& [k, u]: impl_->cat().types) {
        if (u->oid == rid) return u;
    }
    return nullptr;
}

std::shared_ptr<const UserType> Storage::user_type_of_pg_oid(uint32_t oid) const
{
    auto rid = rid_of_pg_oid(oid);
    if (!rid) return nullptr;
    for (const auto& [k, u]: impl_->cat().types) {
        if (u->oid == *rid) return u;
    }
    return nullptr;
}

std::optional<SqlType> Storage::type_of_pg_oid(uint32_t oid) const
{
    if (auto t = type_of_oid(oid)) return t;
    for (const auto& [k, u]: impl_->cat().types) {
        if (pg_oid(u->oid) == oid) return u->type();
        if (key_pg_oid(u->oid, 'a') == oid) return SqlType::array_of(u->type());
        if (u->kind == 'r') {   // G14
            if (key_pg_oid(u->oid, 'm') == oid) return SqlType{TypeId::multirange, u->mod};
            if (key_pg_oid(u->oid, 'M') == oid) return SqlType{TypeId::array, u->mod, TypeId::multirange};
        }
    }
    return std::nullopt;
}

std::vector<std::shared_ptr<const UserType>> Storage::user_types() const
{
    std::vector<std::shared_ptr<const UserType>> r;
    for (const auto& [k, u]: impl_->cat().types) r.push_back(u);
    return r;
}

Expected<void> Storage::create_type(std::shared_ptr<UserType> u)
{
    auto& m = *impl_;
    const bool tmp = temp_id(u->schema);
    LOGOS_TRY_VOID(m.write_on(tmp));
    ObjDoc o{.kind = "type", .name = u->name, .schema = u->schema, .tablespace = 0, .refs = {u->schema}, .containers = {},
             .sql = u->sql};
    // Its array type's OID now: its description names it (assign_keys keeps it).
    LOGOS_TRY(uint32_t array_oid, m.alloc_pg_oid(tmp));
    o.keys = {uint64_t(uint8_t('a')), array_oid};
    o.key_names = "0:";
    // G14: a range's multirange type and its array type.
    uint32_t mr_oid = 0, mr_array_oid = 0;
    if (u->kind == 'r') {
        LOGOS_TRY(mr_oid, m.alloc_pg_oid(tmp));
        LOGOS_TRY(mr_array_oid, m.alloc_pg_oid(tmp));
        o.keys.insert(o.keys.end(), {uint64_t(uint8_t('m')), mr_oid, uint64_t(uint8_t('M')), mr_array_oid});
        o.key_names += "0:0:";
        if (u->mr_schema != u->schema) o.refs.push_back(u->mr_schema);
    }
    LOGOS_TRY(u->oid, m.add_object(o, tmp));
    auto& c = m.wcat();
    c.key_oids[{u->oid, 'a', std::string()}] = array_oid;
    c.key_oid_set.insert(array_oid);
    if (u->kind == 'r') {
        c.key_oids[{u->oid, 'm', std::string()}] = mr_oid;
        c.key_oids[{u->oid, 'M', std::string()}] = mr_array_oid;
        c.key_oid_set.insert(mr_oid);
        c.key_oid_set.insert(mr_array_oid);
        u->mod = describe_type(*u, pg_oid(u->oid), array_oid, schema_name(u->schema), mr_oid, mr_array_oid, schema_name(u->mr_schema));
    }
    else if (u->kind != 'd') u->mod = describe_type(*u, pg_oid(u->oid), array_oid, schema_name(u->schema));
    {
        const auto sname = schema_name(u->schema);
        u->shown = sname == "public" || sname.empty() ? u->name : std::format("{}.{}", sname, u->name);
    }
    c.types[rel_key(u->schema, u->name)] = std::move(u);
    version_++;
    return {};
}

Expected<void> Storage::redefine_type(std::shared_ptr<UserType> u)
{
    auto& m = *impl_;
    auto& c = m.wcat();
    auto it = c.types.find(rel_key(u->schema, u->name));
    if (it == c.types.end() || it->second->oid != u->oid) return make_error(ErrorCode::INVALID_ARGUMENT, "no type {}", u->name);
    LOGOS_TRY_VOID(m.write_on(temp_id(u->oid)));
    LOGOS_TRY(auto o, m.object(u->oid));
    o.sql = u->sql;
    LOGOS_TRY(auto bytes, Impl::encode(o));
    LOGOS_TRY_VOID(m.obj_update(u->oid, bytes));
    if (u->kind == 'd') {
        // G3b: the columns of it with its default (theirs not their own) take the new one.
        for (auto& [k, t]: c.tables) {
            if (std::ranges::none_of(t->cols, [&](const Column& col) { return col.domain == u->oid; })) continue;
            auto nt = std::make_shared<Table>(*t);
            for (auto& col: nt->cols) {
                if (col.domain != u->oid || (col.default_ && !col.domain_default)) continue;
                col.default_ = u->default_;
                col.domain_default = bool(u->default_);
            }
            t = std::move(nt);
        }
        it->second = std::move(u);
        version_++;
        return {};
    }
    const int32_t from = it->second->mod;
    // H-R3: an enum's and a composite's (their ids apart: the kind compared too).
    const TypeId kind = u->kind == 'e' ? TypeId::enum_ : u->kind == 'c' ? TypeId::record : u->kind == 'r' ? TypeId::range : TypeId::unknown;
    u->mod = describe_type(*u, pg_oid(u->oid), key_pg_oid(u->oid, 'a'), schema_name(u->schema), key_pg_oid(u->oid, 'm'),
                           key_pg_oid(u->oid, 'M'), schema_name(u->mr_schema));
    // The tables' columns of it: the new description (their SQL names the type).
    for (auto& [k, t]: c.tables) {
        bool changed = false;
        for (const auto& col: t->cols) {
            SqlType x = col.type;
            changed |= retype(x, kind, from, u->mod);
        }
        if (!changed) continue;
        auto nt = std::make_shared<Table>(*t);
        for (auto& col: nt->cols) retype(col.type, kind, from, u->mod);
        t = std::move(nt);
    }
    // H-R3: the composites with an attribute of it described again (their
    // columns retyped in turn), the domains over it given its description.
    const int32_t to = u->mod;
    const uint64_t self = u->oid;
    it->second = std::move(u);
    version_++;
    std::vector<std::shared_ptr<UserType>> over;
    for (auto& [k, d]: c.types) {
        if (d->oid == self || (d->kind != 'c' && d->kind != 'd')) continue;
        auto nd = std::make_shared<UserType>(*d);
        bool changed = false;
        if (d->kind == 'd') changed = retype(nd->base, kind, from, to);
        for (auto& a: nd->attrs) changed |= retype(a.type, kind, from, to);
        if (!changed) continue;
        if (d->kind == 'd') d = std::move(nd);
        else over.push_back(std::move(nd));
    }
    for (auto& d: over) {
        LOGOS_TRY_VOID(redefine_type(std::move(d)));
    }
    return {};
}

Expected<void> Storage::drop_type(uint64_t rid)
{
    auto& m = *impl_;
    auto& c = m.wcat();
    for (auto it = c.types.begin(); it != c.types.end(); ++it) {
        if (it->second->oid != rid) continue;
        LOGOS_TRY_VOID(m.write_on(temp_id(rid)));
        LOGOS_TRY_VOID(m.remove_object(rid));
        c.types.erase(it);
        version_++;
        return {};
    }
    return make_error(ErrorCode::INVALID_ARGUMENT, "no type {}", rid);
}

// ---- collations (G15)

std::optional<uint16_t> Storage::user_collation(std::string_view schema, std::string_view name) const
{
    auto c = user_collation_named(schema, name);
    return c ? std::optional<uint16_t>(c->id) : std::nullopt;
}

std::shared_ptr<const UserCollation> Storage::user_collation_named(std::string_view schema, std::string_view name) const
{
    const auto& cs = impl_->cat().collations;
    if (!schema.empty()) {
        auto so = schema_oid(schema);
        if (!so) return nullptr;
        auto it = cs.find(rel_key(*so, name));
        return it == cs.end() ? nullptr : it->second;
    }
    for (uint64_t so: search_schema_oids()) {
        if (auto it = cs.find(rel_key(so, name)); it != cs.end()) return it->second;
    }
    return nullptr;
}

std::shared_ptr<const UserCollation> Storage::user_collation_by_rid(uint64_t rid) const
{
    for (const auto& [k, c]: impl_->cat().collations) {
        if (c->oid == rid) return c;
    }
    return nullptr;
}

std::vector<std::shared_ptr<const UserCollation>> Storage::user_collations() const
{
    std::vector<std::shared_ptr<const UserCollation>> r;
    for (const auto& [k, c]: impl_->cat().collations) r.push_back(c);
    return r;
}

Expected<void> Storage::create_collation(std::shared_ptr<UserCollation> uc, CollationDesc d)
{
    auto& m = *impl_;
    const bool tmp = temp_id(uc->schema);
    LOGOS_TRY_VOID(m.write_on(tmp));
    ObjDoc o{.kind = "collation", .name = uc->name, .schema = uc->schema, .tablespace = 0, .refs = {uc->schema}, .containers = {},
             .sql = uc->sql};
    LOGOS_TRY(uc->oid, m.add_object(o, tmp));
    d.oid = pg_oid(uc->oid);
    d.name = uc->name;
    d.schema = uc->schema;
    d.nsp_oid = pg_oid(uc->schema);
    LOGOS_TRY(uc->id, register_collation(std::move(d)));
    m.wcat().collations[rel_key(uc->schema, uc->name)] = std::move(uc);
    version_++;
    return {};
}

Expected<void> Storage::move_collation(uint64_t rid, std::string_view name, uint64_t schema)
{
    auto& m = *impl_;
    auto& cs = m.wcat().collations;
    auto it = std::ranges::find_if(cs, [&](const auto& kv) { return kv.second->oid == rid; });
    if (it == cs.end()) return make_error(ErrorCode::INVALID_ARGUMENT, "no collation {}", rid);
    LOGOS_TRY_VOID(m.write_on(temp_id(rid)));
    LOGOS_TRY(auto o, m.object(rid));
    LOGOS_TRY(auto c, m.objs(rid));
    LOGOS_TRY(auto old_key, Impl::key(name_key(o.schema, Impl::name_class(o.kind), o.name)));
    LOGOS_TRY_VOID(catch_as_error([&]{ c.names->remove_key(old_key.view()); }));
    for (uint64_t ref: o.refs) {
        LOGOS_TRY(auto k, m.dep_key(ref, rid));
        LOGOS_TRY_VOID(catch_as_error([&]{ c.depends->remove(k); }));
    }
    o.name = std::string(name);
    o.schema = schema;
    o.refs = {schema};
    LOGOS_TRY(auto nd, m.name_doc(rid, o.kind));
    LOGOS_TRY(auto img, Impl::key(name_key(o.schema, Impl::name_class(o.kind), o.name)));
    LOGOS_TRY(auto r, writ_upsert(*c.names, img.view(), nd));
    (void)r;
    for (uint64_t ref: o.refs) {
        LOGOS_TRY(auto k, m.dep_key(ref, rid));
        LOGOS_TRY_VOID(catch_as_error([&]{ c.depends->upsert(k); }));
    }
    LOGOS_TRY(auto bytes, Impl::encode(o));
    LOGOS_TRY_VOID(m.obj_update(rid, bytes));
    auto uc = std::make_shared<UserCollation>(*it->second);
    CollationDesc d = collation_desc(uc->id);
    d.name = uc->name = std::string(name);
    d.schema = uc->schema = schema;
    d.nsp_oid = pg_oid(schema);
    LOGOS_TRY(uc->id, register_collation(std::move(d)));
    cs.erase(it);
    cs[rel_key(uc->schema, uc->name)] = std::move(uc);
    version_++;
    return {};
}

Expected<void> Storage::drop_collation(uint64_t rid)
{
    auto& m = *impl_;
    auto& cs = m.wcat().collations;
    auto it = std::ranges::find_if(cs, [&](const auto& kv) { return kv.second->oid == rid; });
    if (it == cs.end()) return make_error(ErrorCode::INVALID_ARGUMENT, "no collation {}", rid);
    LOGOS_TRY_VOID(m.write_on(temp_id(rid)));
    LOGOS_TRY_VOID(m.remove_object(rid));
    cs.erase(it);
    version_++;
    return {};
}

// ---- text search's objects (docs/sql-fts-extensions-design.md, FTS3)

std::shared_ptr<const tsearch::Object> Storage::ts_object(char kind, uint64_t schema, std::string_view name) const
{
    for (const auto& [rid, o]: impl_->cat().ts_objects) {
        if (o->kind == kind && o->schema == schema && o->name == name) return o;
    }
    return nullptr;
}

std::shared_ptr<const tsearch::Object> Storage::ts_object_by_rid(uint64_t rid) const
{
    const auto& m = impl_->cat().ts_objects;
    auto it = m.find(rid);
    return it == m.end() ? nullptr : it->second;
}

std::vector<std::shared_ptr<const tsearch::Object>> Storage::ts_objects(char kind) const
{
    std::vector<std::shared_ptr<const tsearch::Object>> r;
    for (const auto& [rid, o]: impl_->cat().ts_objects) {
        if (o->kind == kind) r.push_back(o);
    }
    return r;
}

Expected<void> Storage::put_ts_object(std::shared_ptr<tsearch::Object> x)
{
    auto& m = *impl_;
    // Its document (a reference: a built-in's OID, a user's RID tagged).
    ObjDoc d{.kind = std::string(ts_kind_name(x->kind)), .name = x->name, .schema = x->schema, .tablespace = 0, .refs = {x->schema},
             .containers = {}};
    auto ref = [&](uint32_t oid) -> Expected<uint64_t> {
        if (oid < FirstNormalOid) return uint64_t(oid);
        auto rid = rid_of_pg_oid(oid);
        if (!rid) return make_error(ErrorCode::INVALID_ARGUMENT, "no text search object of OID {}", oid);
        if (std::ranges::find(d.refs, *rid) == d.refs.end()) d.refs.push_back(*rid);
        return *rid | TsUserRef;
    };
    auto word = [](const std::string& w) { return w.empty() ? std::string("-") : w; };
    if (x->kind == 'p') {
        const auto& p = static_cast<const tsearch::Parser&>(*x);
        d.sql = word(p.start) + " " + word(p.token) + " " + word(p.end) + " " + word(p.headline) + " " + word(p.lextype);
    }
    else if (x->kind == 't') {
        const auto& t = static_cast<const tsearch::Template&>(*x);
        d.sql = word(t.init) + " " + word(t.lexize);
    }
    else if (x->kind == 'd') {
        const auto& dict = static_cast<const tsearch::Dict&>(*x);
        LOGOS_TRY(auto t, ref(dict.tmpl));
        d.trig = {t};
        d.sql = tsearch::options_text(dict.options);
    }
    else {
        const auto& c = static_cast<const tsearch::Config&>(*x);
        LOGOS_TRY(auto p, ref(c.parser));
        d.trig = {p, c.map.size()};
        for (const auto& e: c.map) {
            d.trig.push_back(uint64_t(e.token));
            d.trig.push_back(e.dicts.size());
            for (uint32_t di: e.dicts) {
                LOGOS_TRY(auto r, ref(di));
                d.trig.push_back(r);
            }
        }
    }
    if (!x->rid) {
        const bool tmp = temp_id(x->schema);
        LOGOS_TRY_VOID(m.write_on(tmp));
        LOGOS_TRY(x->rid, m.add_object(d, tmp));
        x->oid = pg_oid(x->rid);
    }
    else {
        // Written anew: its name's key and its references replaced.
        const uint64_t rid = x->rid;
        LOGOS_TRY_VOID(m.write_on(temp_id(rid)));
        LOGOS_TRY(auto o, m.object(rid));
        LOGOS_TRY(auto c, m.objs(rid));
        LOGOS_TRY(auto old_key, Impl::key(name_key(o.schema, Impl::name_class(o.kind), o.name)));
        LOGOS_TRY_VOID(catch_as_error([&]{ c.names->remove_key(old_key.view()); }));
        for (uint64_t r: o.refs) {
            LOGOS_TRY(auto k, m.dep_key(r, rid));
            LOGOS_TRY_VOID(catch_as_error([&]{ c.depends->remove(k); }));
        }
        o.name = d.name;
        o.schema = d.schema;
        o.refs = d.refs;
        o.trig = d.trig;
        o.sql = d.sql;
        LOGOS_TRY(auto nd, m.name_doc(rid, o.kind));
        LOGOS_TRY(auto img, Impl::key(name_key(o.schema, Impl::name_class(o.kind), o.name)));
        LOGOS_TRY(auto r, writ_upsert(*c.names, img.view(), nd));
        (void)r;
        for (uint64_t rf: o.refs) {
            LOGOS_TRY(auto k, m.dep_key(rf, rid));
            LOGOS_TRY_VOID(catch_as_error([&]{ c.depends->upsert(k); }));
        }
        LOGOS_TRY(auto bytes, Impl::encode(o));
        LOGOS_TRY_VOID(m.obj_update(rid, bytes));
        x->oid = pg_oid(rid);
    }
    m.wcat().ts_objects[x->rid] = std::move(x);
    version_++;
    return {};
}

Expected<void> Storage::drop_ts_object(uint64_t rid)
{
    auto& m = *impl_;
    if (!m.cat().ts_objects.contains(rid)) return make_error(ErrorCode::INVALID_ARGUMENT, "no text search object {}", rid);
    LOGOS_TRY_VOID(m.write_on(temp_id(rid)));
    LOGOS_TRY_VOID(m.remove_object(rid));
    m.wcat().ts_objects.erase(rid);
    version_++;
    return {};
}

// ---- extensions (docs/sql-fts-extensions-design.md, E1)

std::shared_ptr<const Extension> Storage::extension(std::string_view name) const
{
    const auto& xs = impl_->cat().extensions;
    auto it = xs.find(name);
    return it == xs.end() ? nullptr : it->second;
}

std::vector<std::shared_ptr<const Extension>> Storage::extensions() const
{
    std::vector<std::shared_ptr<const Extension>> r;
    for (const auto& [n, x]: impl_->cat().extensions) r.push_back(x);
    std::ranges::sort(r, {}, &Extension::oid);
    return r;
}

Expected<void> Storage::create_extension(std::shared_ptr<Extension> x)
{
    auto& m = *impl_;
    LOGOS_TRY_VOID(m.write_on(false));
    ObjDoc o{.kind = "extension", .name = x->name, .schema = 0, .tablespace = 0, .refs = {x->schema}, .containers = {},
             .sql = x->version};
    LOGOS_TRY(x->oid, m.add_object(o, false));
    m.wcat().extensions[x->name] = std::move(x);
    version_++;
    return {};
}

Expected<void> Storage::update_extension(uint64_t rid, std::string version, uint64_t schema)
{
    auto& m = *impl_;
    auto& xs = m.wcat().extensions;
    auto it = std::ranges::find_if(xs, [&](const auto& kv) { return kv.second->oid == rid; });
    if (it == xs.end()) return make_error(ErrorCode::INVALID_ARGUMENT, "no extension {}", rid);
    LOGOS_TRY_VOID(m.write_on(false));
    LOGOS_TRY(auto o, m.object(rid));
    LOGOS_TRY(auto c, m.objs(rid));
    for (uint64_t ref: o.refs) {
        LOGOS_TRY(auto k, m.dep_key(ref, rid));
        LOGOS_TRY_VOID(catch_as_error([&]{ c.depends->remove(k); }));
    }
    o.refs = {schema};
    o.sql = version;
    for (uint64_t ref: o.refs) {
        LOGOS_TRY(auto k, m.dep_key(ref, rid));
        LOGOS_TRY_VOID(catch_as_error([&]{ c.depends->upsert(k); }));
    }
    LOGOS_TRY(auto bytes, Impl::encode(o));
    LOGOS_TRY_VOID(m.obj_update(rid, bytes));
    auto x = std::make_shared<Extension>(*it->second);
    x->version = std::move(version);
    x->schema = schema;
    it->second = std::move(x);
    version_++;
    return {};
}

Expected<void> Storage::drop_extension(uint64_t rid)
{
    auto& m = *impl_;
    auto& xs = m.wcat().extensions;
    auto it = std::ranges::find_if(xs, [&](const auto& kv) { return kv.second->oid == rid; });
    if (it == xs.end()) return make_error(ErrorCode::INVALID_ARGUMENT, "no extension {}", rid);
    LOGOS_TRY_VOID(m.write_on(false));
    LOGOS_TRY_VOID(m.remove_object(rid));
    xs.erase(it);
    version_++;
    return {};
}

// ---- functions (docs/sql-functions-design.md, F1)

std::vector<FunctionP> Storage::functions(uint64_t schema, std::string_view name) const
{
    std::vector<FunctionP> r;
    for (const auto& [k, f]: impl_->cat().functions) {
        if ((name.empty() || f->name == name) && (!schema || f->schema == schema)) r.push_back(f);
    }
    return r;
}

FunctionP Storage::function(uint64_t rid) const
{
    auto it = impl_->cat().functions.find(rid);
    return it == impl_->cat().functions.end() ? nullptr : it->second;
}

FunctionP Storage::function_of_pg_oid(uint32_t oid) const
{
    auto rid = rid_of_pg_oid(oid);
    return rid ? function(*rid) : nullptr;
}

Expected<void> Storage::create_function(std::shared_ptr<Function> f)
{
    auto& m = *impl_;
    ObjDoc o{.kind = "function", .name = function_identity(*f), .schema = f->schema, .tablespace = 0,
             .refs = {f->schema}, .containers = {}, .sql = f->sql};
    // Its row types' tables, its body's objects: dropped with CASCADE only (pg_depend's).
    for (uint64_t t: f->rowtypes()) o.refs.push_back(t);
    for (uint64_t t: f->refs) {
        if (std::ranges::find(o.refs, t) == o.refs.end()) o.refs.push_back(t);
    }
    // One of a temporary object's: temporary itself, in the session's store
    // (PostgreSQL's "effectively temporary"), gone with the session.
    const bool tmp = std::ranges::any_of(o.refs, [](uint64_t r) { return temp_id(r); });
    LOGOS_TRY_VOID(m.write_on(tmp));
    LOGOS_TRY(f->oid, m.add_object(o, tmp));
    m.wcat().functions[f->oid] = std::move(f);
    version_++;
    return {};
}

Expected<void> Storage::replace_function(std::shared_ptr<Function> f)
{
    auto& m = *impl_;
    auto it = m.wcat().functions.find(f->oid);
    if (it == m.wcat().functions.end()) return make_error(ErrorCode::INVALID_ARGUMENT, "no function {}", f->oid);
    if (!temp_id(f->oid) && (std::ranges::any_of(f->refs, [](uint64_t r) { return temp_id(r); })
                             || std::ranges::any_of(f->rowtypes(), [](uint64_t r) { return temp_id(r); }))) {
        return sql_error("0A000", std::format("function \"{}\" cannot be replaced by one that depends on temporary objects", f->name));
    }
    LOGOS_TRY_VOID(m.write_on(temp_id(f->oid)));
    LOGOS_TRY(auto o, m.object(f->oid));
    const auto identity = function_identity(*f);
    std::vector<uint64_t> refs{f->schema};
    for (uint64_t t: f->rowtypes()) refs.push_back(t);
    for (uint64_t t: f->refs) {
        if (std::ranges::find(refs, t) == refs.end()) refs.push_back(t);
    }
    if (o.name != identity || o.schema != f->schema || o.refs != refs) {
        // A rename, a schema's change: its name's entry moved.
        LOGOS_TRY(auto c, m.objs(f->oid));
        LOGOS_TRY(auto old_key, Impl::key(name_key(o.schema, 'p', o.name)));
        LOGOS_TRY_VOID(catch_as_error([&]{ c.names->remove_key(old_key.view()); }));
        for (uint64_t ref: o.refs) {
            LOGOS_TRY(auto k, m.dep_key(ref, f->oid));
            LOGOS_TRY_VOID(catch_as_error([&]{ c.depends->remove(k); }));
        }
        o.name = identity;
        o.schema = f->schema;
        o.refs = {f->schema};
        for (uint64_t t: f->rowtypes()) o.refs.push_back(t);
        for (uint64_t t: f->refs) {
            if (std::ranges::find(o.refs, t) == o.refs.end()) o.refs.push_back(t);
        }
        LOGOS_TRY(auto nd, m.name_doc(f->oid, o.kind));
        LOGOS_TRY(auto img, Impl::key(name_key(o.schema, 'p', o.name)));
        LOGOS_TRY(auto r, writ_upsert(*c.names, img.view(), nd));
        (void)r;
        for (uint64_t ref: o.refs) {
            LOGOS_TRY(auto k, m.dep_key(ref, f->oid));
            LOGOS_TRY_VOID(catch_as_error([&]{ c.depends->upsert(k); }));
        }
    }
    o.sql = f->sql;
    LOGOS_TRY(auto bytes, Impl::encode(o));
    LOGOS_TRY_VOID(m.obj_update(f->oid, bytes));
    it->second = std::move(f);
    version_++;
    return {};
}

bool Storage::is_temp_id(uint64_t rid) noexcept
{
    return temp_id(rid);
}

Expected<void> Storage::drop_function(uint64_t rid)
{
    auto& m = *impl_;
    LOGOS_TRY_VOID(m.write_on(temp_id(rid)));
    LOGOS_TRY_VOID(m.remove_object(rid));
    m.wcat().functions.erase(rid);
    version_++;
    return {};
}

// ---- sequences (docs/sql-sequences-design.md, SQ1)

std::shared_ptr<const Sequence> Storage::sequence(std::string_view key) const
{
    auto it = impl_->cat().sequences.find(key);
    return it == impl_->cat().sequences.end() ? nullptr : it->second;
}

std::shared_ptr<const Sequence> Storage::sequence_of_pg_oid(uint32_t oid) const
{
    auto rid = rid_of_pg_oid(oid);
    if (!rid) return nullptr;
    for (const auto& [k, q]: impl_->cat().sequences) {
        if (q->oid == *rid) return q;
    }
    return nullptr;
}

Expected<void> Storage::create_sequence(std::shared_ptr<Sequence> q)
{
    auto& m = *impl_;
    const bool tmp = temp_id(q->schema);
    LOGOS_TRY_VOID(m.write_on(tmp));
    q->ctr = m.new_ctr(tmp);
    LOGOS_TRY_VOID(catch_as_error([&]{ memoria::create(m.wsnp_of(q->ctr), Heap(), ctr_id(q->ctr)); }));
    LOGOS_TRY(auto* h, m.heap(q->ctr));
    const auto row = Impl::seq_row(q->start, false);
    LOGOS_TRY(uint64_t rid, catch_as_error([&]{ return h->append(Span<const uint8_t>(row.data(), row.size())); }));
    if (rid != Impl::SeqRid) return make_error(ErrorCode::CORRUPT_DATA, "sequence {}: its state's RID is {}", q->name, rid);
    m.rids_given(q->ctr, int64_t(rid) + 1);
    ObjDoc o{.kind = "sequence", .name = q->name, .schema = q->schema, .tablespace = DefaultTablespaceOid,
             .refs = {q->schema, DefaultTablespaceOid}, .containers = {q->ctr}, .sql = q->sql};
    o.owner = Impl::owner_of(*q);
    for (const auto& [t, c]: q->defaults) o.defaults.insert(o.defaults.end(), {t, uint64_t(c)});
    LOGOS_TRY(q->oid, m.add_object(o));
    m.wcat().sequences[rel_key(q->schema, q->name)] = std::move(q);
    version_++;
    return {};
}

Expected<void> Storage::redefine_sequence(std::string_view key, std::shared_ptr<Sequence> q)
{
    auto& m = *impl_;
    auto it = m.wcat().sequences.find(key);
    if (it == m.wcat().sequences.end()) return make_error(ErrorCode::INVALID_ARGUMENT, "no sequence {}", key);
    LOGOS_TRY_VOID(m.write_on(temp_id(it->second->oid)));
    LOGOS_TRY(auto o, m.object(it->second->oid));
    o.sql = q->sql;
    LOGOS_TRY(auto bytes, Impl::encode(o));
    LOGOS_TRY_VOID(m.obj_update(q->oid, bytes));
    it->second = std::move(q);
    version_++;
    return {};
}

// ---- G7: roles, owners

RoleP Storage::role(std::string_view name) const
{
    if (impl_->cl) [[unlikely]] return impl_->cl->role(name);
    const auto& r = impl_->cat().roles;
    auto it = r.find(name);
    return it == r.end() ? nullptr : it->second;
}

RoleP Storage::role_by_rid(uint64_t rid) const
{
    if (impl_->cl) [[unlikely]] return impl_->cl->role_by_rid(rid);
    for (const auto& [n, r]: impl_->cat().roles) {
        if (r->oid == rid) return r;
    }
    return nullptr;
}

bool Storage::has_roles() const noexcept
{
    // CL7: a role besides the predefined ones (always there, their names reserved).
    return (impl_->cl ? impl_->cl->impl_->cat() : impl_->cat()).roles.size() > std::size(PredefinedRoles);
}

std::vector<RoleP> Storage::roles() const
{
    if (impl_->cl) [[unlikely]] return impl_->cl->roles();
    std::vector<RoleP> v;
    for (const auto& [n, r]: impl_->cat().roles) v.push_back(r);
    return v;
}

Expected<uint64_t> Storage::create_role(Role r)
{
    if (impl_->cl) [[unlikely]] {
        uint64_t rid{};
        LOGOS_TRY_VOID(on_cluster([&]() -> Expected<void> {
            LOGOS_TRY(Storage* c, cluster_writing());
            LOGOS_TRY(rid, c->create_role(std::move(r)));
            return {};
        }));
        impl_->bump(version_);
        return rid;
    }
    auto& m = *impl_;
    LOGOS_TRY_VOID(m.write_on(false));
    for (auto& x: r.members) {
        if (!x.pg_oid) { LOGOS_TRY(x.pg_oid, m.alloc_pg_oid()); }
    }
    LOGOS_TRY(uint64_t rid, m.add_object(Impl::role_doc(r)));
    r.oid = rid;
    std::string name = r.name;   // the key before r is moved
    m.wcat().roles.emplace(std::move(name), std::make_shared<const Role>(std::move(r)));
    version_++;
    return rid;
}

std::vector<RoleP> Storage::own_roles() const
{
    const auto& c = impl_->cat();
    std::vector<RoleP> v;
    for (const auto& [n, r]: c.roles) {
        if (!is_predef_rid(r->oid) || c.predef_objs.contains(n)) v.push_back(r);
    }
    return v;
}

std::vector<DbAttrsP> Storage::own_db_attrs() const
{
    std::vector<DbAttrsP> v;
    for (const auto& [o, a]: impl_->cat().dbattrs) v.push_back(a);
    return v;
}

std::vector<std::pair<uint64_t, uint64_t>> Storage::owners() const
{
    std::vector<std::pair<uint64_t, uint64_t>> v(impl_->cat().owners.begin(), impl_->cat().owners.end());
    std::sort(v.begin(), v.end());
    return v;
}

Expected<void> Storage::forget_own_roles()
{
    auto& m = *impl_;
    LOGOS_TRY_VOID(m.write_on(false));
    std::vector<uint64_t> gone;
    for (const auto& r: own_roles()) {
        if (!is_predef_rid(r->oid)) gone.push_back(r->oid);
    }
    for (const auto& [n, at]: m.cat().predef_objs) gone.push_back(at);
    for (const auto& [o, a]: m.cat().dbattrs) gone.push_back(a->rid);
    for (uint64_t rid: gone) {
        LOGOS_TRY_VOID(m.remove_object(rid));
    }
    auto& w = m.wcat();
    w.roles = predefined_roles_map();
    w.predef_objs.clear();
    w.dbattrs.clear();
    version_++;
    return {};
}

Expected<void> Storage::replace_role(Role r)
{
    if (impl_->cl) [[unlikely]] {
        LOGOS_TRY_VOID(on_cluster([&]() -> Expected<void> {
            LOGOS_TRY(Storage* c, cluster_writing());
            // Read in this database's snapshot, dropped since on the cluster's
            // head by another session (GRANT a TO b against DROP ROLE a).
            if (!c->role_by_rid(r.oid)) [[unlikely]] return role_dropped(r.oid);
            return c->replace_role(std::move(r));
        }));
        impl_->bump(version_);
        return {};
    }
    auto& m = *impl_;
    auto old = role_by_rid(r.oid);
    if (!old) return make_error(ErrorCode::INVALID_ARGUMENT, "no role of RID {}", r.oid);
    LOGOS_TRY_VOID(m.write_on(false));
    for (auto& x: r.members) {
        if (!x.pg_oid) { LOGOS_TRY(x.pg_oid, m.alloc_pg_oid()); }
    }
    if (is_predef_rid(r.oid)) [[unlikely]] {
        // CL7: only a predefined role's members change; they are its object's.
        if (r.name != old->name) return make_error(ErrorCode::INVALID_ARGUMENT, "a predefined role is not renamed");
        ObjDoc d = Impl::role_doc(r);
        d.kind = "predefrole";
        const auto& po = m.cat().predef_objs;
        if (auto it = po.find(r.name); it != po.end()) {
            const uint64_t at = it->second;
            LOGOS_TRY(auto o, m.object(at));
            d.pg_oid = o.pg_oid;
            LOGOS_TRY(auto bytes, Impl::encode(d));
            LOGOS_TRY_VOID(m.obj_update(at, bytes));
        }
        else {
            LOGOS_TRY(uint64_t at, m.add_object(d));
            m.wcat().predef_objs[r.name] = at;
        }
        std::string name = r.name;
        m.wcat().roles[name] = std::make_shared<const Role>(std::move(r));
        version_++;
        return {};
    }
    LOGOS_TRY(auto o, m.object(r.oid));
    LOGOS_TRY(auto oc, m.objs(r.oid));
    if (old->name != r.name) {
        LOGOS_TRY(auto old_key, Impl::key(name_key(0, 'a', old->name)));
        LOGOS_TRY_VOID(catch_as_error([&]{ oc.names->remove_key(old_key.view()); }));
        LOGOS_TRY(auto nd, m.name_doc(r.oid, "role"));
        LOGOS_TRY(auto new_key, Impl::key(name_key(0, 'a', r.name)));
        LOGOS_TRY(auto ur, writ_upsert(*oc.names, new_key.view(), nd));
        (void)ur;
    }
    ObjDoc d = Impl::role_doc(r);
    d.pg_oid = o.pg_oid;
    LOGOS_TRY(auto bytes, Impl::encode(d));
    LOGOS_TRY_VOID(m.obj_update(r.oid, bytes));
    m.wcat().roles.erase(old->name);
    std::string name = r.name;
    m.wcat().roles.emplace(std::move(name), std::make_shared<const Role>(std::move(r)));
    version_++;
    return {};
}

Expected<void> Storage::drop_role(uint64_t rid)
{
    if (impl_->cl) [[unlikely]] {
        LOGOS_TRY_VOID(on_cluster([&]() -> Expected<void> {
            LOGOS_TRY(Storage* c, cluster_writing());
            if (!c->role_by_rid(rid)) [[unlikely]] return role_dropped(rid);
            return c->drop_role(rid);
        }));
        impl_->bump(version_);
        return {};
    }
    auto& m = *impl_;
    auto old = role_by_rid(rid);
    if (!old) return make_error(ErrorCode::INVALID_ARGUMENT, "no role of RID {}", rid);
    if (is_predef_rid(rid)) return make_error(ErrorCode::INVALID_ARGUMENT, "a predefined role is not dropped");
    LOGOS_TRY_VOID(m.write_on(false));
    LOGOS_TRY_VOID(m.remove_object(rid));
    m.wcat().roles.erase(old->name);
    version_++;
    return {};
}

// ---- CL3: the cluster's system database (docs/msqld-cluster-design.md, C2, C3)

Expected<void> Storage::set_cluster(const Storage& cluster)
{
    if (explicit_ || cluster.explicit_ || impl_->open()) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "a cluster is set outside a transaction");
    }
    // The system database is prepared in two phases (an OLTP store's); a
    // database in a memory store commits after it (no durable decision).
    if (!cluster.impl_->sh->oltp) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "a cluster's system database is an OLTP store");
    }
    if (cluster.impl_->cl) return make_error(ErrorCode::INVALID_ARGUMENT, "a cluster's system database has no cluster of its own");
    {
        // H-R15: a database of another store with this one's OID (files made
        // alone have OID 5): the cluster keeps the databases' attributes by OID,
        // so the two had one owner, one ACL (CONNECT), one ALLOW_CONNECTIONS.
        // This one gets a new OID. A server numbers its databases itself (msqld's
        // L3, before they join).
        auto& csh = *cluster.impl_->sh;
        std::vector<std::shared_ptr<Shared>> others;
        if (!csh.runner) {
            std::lock_guard lk(csh.joined_mutex);
            for (const auto& w: csh.joined) {
                if (auto x = w.lock(); x && x->host != impl_->sh->host) others.push_back(std::move(x));
            }
        }
        auto oid_of = [](const Shared& x) -> uint32_t {
            auto c = x.catalog.load();
            return c && c->database_oid ? c->database_oid : 5;
        };
        const uint32_t mine = database_oid();
        if (std::ranges::any_of(others, [&](const auto& x) { return oid_of(*x) == mine; })) {
            uint32_t next = 16384;   // PostgreSQL's FirstNormalObjectId
            for (const auto& x: others) next = std::max(next, oid_of(*x) + 1);
            for (const auto& [d, a]: cluster.impl_->cat().dbattrs) next = std::max(next, d + 1);
            LOGOS_TRY_VOID(set_database_oid(next));
            std::fprintf(stderr, "memoria: database %s had the OID %u of another of its cluster, now %u\n",
                         std::filesystem::path(impl_->sh->path).stem().c_str(), mine, next);
        }
    }
    impl_->cl = cluster.session();
    impl_->cl->set_lock_timeout(impl_->lock_timeout, impl_->stmt_timeout);
    {
        auto& csh = *cluster.impl_->sh;
        std::lock_guard lk(csh.joined_mutex);
        std::erase_if(csh.joined, [&](const auto& w) { return w.expired() || w.lock() == impl_->sh; });
        csh.joined.push_back(impl_->sh);
    }
    impl_->bump(version_);
    return {};
}

bool Storage::has_cluster() const noexcept { return bool(impl_->cl); }

Expected<std::unique_ptr<Storage>> Storage::open_cluster(std::string path, std::function<bool (const UUID&)> decided)
{
    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) return create(std::move(path), false, StoreKind::oltp);
    static std::once_flag init;
    std::call_once(init, []{ InitMemoriaExplicit(); });
    LOGOS_TRY(bool is_oltp, catch_as_error([&]{ return is_oltp_store(U8String(path)); }));
    if (!is_oltp) return make_error(ErrorCode::INVALID_ARGUMENT, "{} is not an OLTP store (a cluster's system database)", path);
    std::unique_ptr<Storage> s(new Storage());
    s->impl_ = std::make_unique<Impl>(Storage::Shared::make()); s->impl_->self = &*s;
    auto& m = *s->impl_;
    m.sh->path = std::move(path);
    bool kept = false;   // a head in doubt kept: its mark cleared below
    LOGOS_TRY_VOID(catch_as_error([&]{
        SWMRParams params;
        if (decided) {
            params.resolve_in_doubt([&kept, fn = std::move(decided)](const UUID& mark) {
                kept = fn(mark);
                return kept;
            });
        }
        m.sh->oltp = open_oltp_store(U8String(m.sh->path), store_params(params));
        m.sh->oltp->set_async(false);
        m.sh->hub = m.sh->oltp->reader_hub();
        m.sh->fiber_waits = true;
        m.sh->durable_view = m.sh->open_head();
    }));
    LOGOS_TRY_VOID(m.open_view());
    if (!m.objects || !m.names || !m.depends) {
        m.drop_branch();
        return make_error(ErrorCode::INVALID_ARGUMENT, "{} is a Memoria store with no SQL catalog", m.sh->path);
    }
    auto l = m.load();
    m.drop_branch();
    LOGOS_TRY_VOID(std::move(l));
    m.keep_committed(s->version_);
    if (kept) {
        // C3's step 4 after a crash: an empty consistency point over the
        // kept head, the mark gone (the next open asks nothing).
        LOGOS_TRY_VOID(s->begin());
        auto w = [&]() -> Expected<void> {
            LOGOS_TRY_VOID(s->writing());
            return catch_as_error([&]{ store::internal::commit(m.owriter, ConsistencyPoint::YES); });
        }();
        (void)s->rollback();
        LOGOS_TRY_VOID(std::move(w));
    }
    return std::move(s);
}

namespace {
// Tests' crash points of a two-phase commit (Database::set_two_phase_hook).
std::function<void (int)> two_phase_hook;
}

void Storage::set_two_phase_hook(std::function<void (int step)> fn)
{
    two_phase_hook = std::move(fn);
}

bool Storage::decided(const UUID& mark) const
{
    return mark.is_set() && impl_->cat().twophase == mark;
}

// The cluster's session in the transaction, its writer taken (a role
// statement's write): it waits for another session's role statements as a
// database's writer does (lock_timeout).
Expected<void> Storage::on_cluster(const std::function<Expected<void> ()>& fn)
{
    Storage& c = *impl_->cl;
    auto& run = c.impl_->sh->runner;
    if (!run || c.impl_->on_home()) return fn();
    std::optional<Expected<void>> r;
    run([&] {
        c.adopt_writers();
        r = fn();
    });
    if (!r) return make_error(ErrorCode::INVALID_ARGUMENT, "the cluster's operation did not run");
    return std::move(*r);
}

Expected<void> Storage::lock_roles()
{
    if (!impl_->cl) return {};
    return on_cluster([&]() -> Expected<void> {
        LOGOS_TRY(Storage* c, cluster_writing());
        (void)c;
        impl_->cl_writes--;   // a hold, not a write (a savepoint's check)
        return {};
    });
}

void Storage::set_cluster_runner(std::function<void (const std::function<void ()>&)> run)
{
    impl_->sh->runner = std::move(run);
}

Expected<void> Storage::set_cluster_superuser(std::string name)
{
    if (in_transaction()) return make_error(ErrorCode::INVALID_ARGUMENT, "the cluster's superuser is set outside a transaction");
    LOGOS_TRY_VOID(begin_statement(true));
    auto r = [&]() -> Expected<void> {
        LOGOS_TRY_VOID(writing());
        auto& m = *impl_;
        LOGOS_TRY(auto o, m.object(DatabaseOid));
        o.superuser = name;
        LOGOS_TRY(auto bytes, Impl::encode(o));
        LOGOS_TRY_VOID(m.obj_update(DatabaseOid, bytes));
        m.wcat().superuser = std::move(name);
        version_++;
        return {};
    }();
    LOGOS_TRY_VOID(end_statement(bool(r)));
    return r;
}

std::string Storage::cluster_superuser() const
{
    const auto& n = impl_->cat().superuser;
    return n.empty() ? std::string("postgres") : n;
}

uint32_t Storage::role_oid(uint64_t rid) const
{
    if (!rid) return 10;
    if (is_predef_rid(rid)) return uint32_t(rid);   // CL7: PostgreSQL's
    return impl_->cl ? impl_->cl->pg_oid(rid) : pg_oid(rid);
}

RoleP Storage::role_of_oid(uint32_t oid) const
{
    if (oid == 10) return nullptr;
    if (const auto* pd = predefined_role_of_oid(oid)) return role(pd->name);   // CL7
    auto rid = impl_->cl ? impl_->cl->rid_of_pg_oid(oid) : rid_of_pg_oid(oid);
    return rid ? role_by_rid(*rid) : nullptr;
}

std::string Storage::bootstrap_name(std::string_view login) const
{
    if (impl_->cl) [[unlikely]] return impl_->cl->cluster_superuser();
    return role(login) ? std::string("postgres") : std::string(login);
}

namespace {
size_t catalog_role_references(const Storage::Shared& sh, uint64_t rid);
}

size_t Storage::role_references(uint64_t rid) const
{
    return catalog_role_references(*impl_->sh, rid);
}

std::vector<std::pair<std::string, size_t>> Storage::joined_role_references(uint64_t rid) const
{
    std::vector<std::pair<std::string, size_t>> r;
    if (!impl_->cl) return r;
    auto& csh = *impl_->cl->impl_->sh;
    std::vector<std::shared_ptr<Shared>> dbs;
    {
        std::lock_guard lk(csh.joined_mutex);
        std::erase_if(csh.joined, [](const auto& w) { return w.expired(); });
        for (const auto& w: csh.joined) {
            if (auto x = w.lock(); x && x != impl_->sh) dbs.push_back(std::move(x));
        }
    }
    for (const auto& x: dbs) {
        if (const size_t n = catalog_role_references(*x, rid)) {
            r.emplace_back(std::filesystem::path(x->path).stem().string(), n);
        }
    }
    std::ranges::sort(r);
    return r;
}

namespace {
size_t catalog_role_references(const Storage::Shared& sh, uint64_t rid)
{
    auto c = sh.catalog.load();
    if (!c) return 0;
    std::unordered_set<uint64_t> objs;
    for (const auto& [o, owner]: c->owners) {
        if (owner == rid) objs.insert(o);
    }
    auto names = [&](const std::vector<AclItem>& v) {
        return std::ranges::any_of(v, [&](const AclItem& a) { return a.grantee == rid || a.grantor == rid; });
    };
    for (const auto& [o, acl]: c->acls) {
        if (!acl) continue;
        bool hit = acl->obj && names(*acl->obj);
        for (const auto& [n, v]: acl->cols) hit = hit || names(v);
        if (hit) objs.insert(o);
    }
    size_t n = objs.size();
    for (const auto& d: c->default_acls) {
        if (d.role == rid || names(d.items)) n++;
    }
    for (const auto& [k, t]: c->tables) {
        for (const auto& p: t->policies) {
            if (std::ranges::find(p.roles, rid) != p.roles.end()) n++;
        }
    }
    return n;
}
} // namespace

namespace {
// CC2: the cluster's writer is held by sessions of other databases (other
// registries' entries): a wait for it shows in pg_stat_activity and makes
// no edge of this database's graph.
Storage::WaitHooks cluster_hooks(const Storage::WaitHooks& h)
{
    Storage::WaitHooks c;
    if (h.waiting) c.waiting = [f = h.waiting](bool on, const void*) { f(on, nullptr); };
    c.tag = h.tag;
    return c;
}
}

Expected<Storage*> Storage::cluster_writing()
{
    auto& m = *impl_;
    Storage& c = *m.cl;
    if (!c.explicit_) {
        // The cluster's transaction follows this one's: begun now, ended by
        // this one's end (end_with_cluster).
        c.impl_->interrupt = m.interrupt;
        c.impl_->hooks = cluster_hooks(m.hooks);
        LOGOS_TRY_VOID(c.begin());
    }
    if (!c.impl_->writing()) {
        LOGOS_TRY_VOID(c.writing());
    }
    m.cl_writes++;
    return &c;
}

namespace {

// The roles a catalog refers to (owners, ACL items, default privileges,
// policies): the bootstrap superuser (0) and PUBLIC not among them.
void role_refs(const Catalog& c, std::unordered_set<uint64_t>& out)
{
    auto add = [&](uint64_t r) { if (r && r != AclPublic) out.insert(r); };
    for (const auto& [rid, owner]: c.owners) add(owner);
    auto items = [&](const std::vector<AclItem>& v) { for (const auto& a: v) { add(a.grantee); add(a.grantor); } };
    for (const auto& [rid, acl]: c.acls) {
        if (!acl) continue;
        if (acl->obj) items(*acl->obj);
        for (const auto& [n, v]: acl->cols) items(v);
    }
    for (const auto& d: c.default_acls) {
        add(d.role);
        items(d.items);
    }
    for (const auto& [k, t]: c.tables) {
        for (const auto& p: t->policies) for (uint64_t r: p.roles) add(r);
    }
}

} // namespace

// C3: a commit that newly refers to a role checks that the role is in the
// cluster's last commit, holding the cluster's writer through its own commit
// (a DROP ROLE holds it through its checks and commit): no reference
// outlives its role.
Expected<void> Storage::check_new_role_refs()
{
    auto& m = *impl_;
    if (!m.draft_ || !m.pub_) return {};
    std::unordered_set<uint64_t> now, before;
    role_refs(*m.draft_, now);
    if (now.empty()) return {};
    role_refs(*m.pub_, before);
    bool fresh = false;
    for (uint64_t r: now) {
        if (!before.contains(r)) { fresh = true; break; }
    }
    if (!fresh) return {};
    Storage& c = *m.cl;
    if (!c.explicit_) {
        c.impl_->interrupt = m.interrupt;
        c.impl_->hooks = cluster_hooks(m.hooks);
        LOGOS_TRY_VOID(c.begin());
    }
    if (!c.impl_->writing()) {
        LOGOS_TRY_VOID(c.writing());
    }
    for (uint64_t r: now) {
        if (before.contains(r)) continue;
        if (!c.role_by_rid(r)) {
            return role_dropped(r);
        }
    }
    return {};
}

Expected<void> Storage::end_statement(bool ok, bool wrote)
{
    // X2: a transaction's exported snapshots end with it.
    if (!explicit_) impl_->drop_exports();
    auto r = MMA_UNLIKELY(bool(impl_->cl)) && !explicit_ ? end_with_cluster(ok, wrote) : end_statement_local(ok, wrote);
    // A transaction's end: what its writer saw is published (a commit's own
    // wait covers it; a rollback, an error's end wait here).
    if (!explicit_ && impl_->writer_seen) {
        auto w = impl_->see_durable();
        if (r && !w) return w;
    }
    return r;
}

// C3: the transaction's end with a cluster: this database's alone, the
// cluster's alone, or both in two phases (the cluster prepared, this
// database's commit recording the decision, the cluster's commit).
Expected<void> Storage::end_with_cluster(bool ok, bool wrote)
{
    auto& m = *impl_;
    Storage& c = *m.cl;
    auto& cm = *c.impl_;
    m.cl_sps.clear();
    m.cl_writes = 0;
    m.cl_mark = UUID();
    // A role statement takes this database's writer (a DDL statement's) and
    // may write nothing here: with the cluster written, the transaction's
    // own writes of this store (write_on's) decide.
    const bool db_writes = m.writing() && (m.db_writes > 0 || m.seq_changed);
    m.db_writes = 0;
    // The cluster's transaction ended (on its thread, CL4).
    auto cl_rollback = [&] {
        if (!c.explicit_) return;
        auto r = on_cluster([&]() -> Expected<void> {
            if (cm.owriter && !cm.owriter->is_active() && !cm.owriter->is_committed()) {
                // A prepared writer: rolled back (its header slot invalidated, CL2).
                auto rb = catch_as_error([&]{ store::internal::rollback(cm.owriter); });
                (void)rb;
            }
            cm.tp_prepared = false;
            return c.rollback();
        });
        (void)r;
    };
    // Another session's commit of roles: the next statement binds again.
    auto refresh_cluster = [&]{
        if (c.explicit_ || cm.open()) return;
        if (cm.sh->catalog.load() == cm.pub_) return;
        cm.restore_committed();
        c.version_++;
        cm.committed_version = c.version_;
        m.bump(version_);
    };
    auto check_refs = [&]() -> Expected<void> {
        if (!(ok && m.writing() && m.catalog_changed(version_))) return {};
        return on_cluster([&] { return check_new_role_refs(); });
    };
    if (!c.explicit_) {
        // No role statement: the commit's check of the roles it newly refers to.
        if (auto k = check_refs(); !k) {
            (void)end_statement_local(false, wrote);
            cl_rollback();
            return k;
        }
        auto r = end_statement_local(ok, wrote);
        cl_rollback();   // the check's writer let go (nothing written)
        refresh_cluster();
        return r;
    }
    const bool cwrote = cm.writing() && cm.catalog_changed(c.version_);
    if (cwrote && !db_writes && !m.twriting()) wrote = false;
    if (!ok || !cwrote) {
        auto r = end_statement_local(ok, wrote);
        cl_rollback();
        refresh_cluster();
        return r;
    }
    if (auto k = check_refs(); !k) {
        (void)end_statement_local(false, wrote);
        cl_rollback();
        refresh_cluster();
        return k;
    }
    auto cl_commit = [&] {
        return on_cluster([&] {
            c.mark_written();
            auto r = c.commit();
            cm.tp_prepared = false;
            return r;
        });
    };
    if (!db_writes || !m.is_oltp() || m.sh->branch != "main") {
        // The cluster's alone, then this database's (its temporary relations,
        // or a memory store's commit: no durable decision to record, so no
        // two phases; a crash loses a memory store's commits anyway; a
        // branch's: a resolver at the start reads the main branch's decision
        // only, so a branch other than main commits after the cluster).
        auto r = cl_commit();
        if (!r) {
            (void)end_statement_local(false, wrote);
            refresh_cluster();
            return r;
        }
        m.bump(version_);
        return end_statement_local(ok, wrote);
    }
    // Two phases. 1: the cluster prepared, its mark this database's OID and a
    // random half.
    const UUID mark(database_oid(), UUID::make_random().lo());
    auto p = on_cluster([&]() -> Expected<void> {
        if (cm.catalog_changed(c.version_)) {
            LOGOS_TRY_VOID(cm.assign_keys());
        }
        LOGOS_TRY_VOID(catch_as_error([&]{ store::internal::prepare_two_phase(cm.owriter, mark); }));
        cm.tp_prepared = true;
        return {};
    });
    if (!p) {
        (void)end_statement_local(false, wrote);
        cl_rollback();
        refresh_cluster();
        return p;
    }
    if (two_phase_hook) [[unlikely]] two_phase_hook(1);
    // 2: this database's commit, a consistency point recording the mark.
    auto rec = [&]() -> Expected<void> {
        LOGOS_TRY(auto o, m.object(DatabaseOid));
        o.twophase = {mark.hi(), mark.lo()};
        LOGOS_TRY(auto bytes, Impl::encode(o));
        LOGOS_TRY_VOID(m.obj_update(DatabaseOid, bytes));
        m.wcat().twophase = mark;
        return {};
    }();
    Expected<void> r = rec ? Expected<void>{} : Expected<void>(std::unexpected(std::move(rec.error())));
    if (r) {
        m.cl_mark = mark;
        r = end_statement_local(true, true);
        m.cl_mark = UUID();
    }
    else {
        (void)end_statement_local(false, wrote);
    }
    if (!r) {
        // Not decided: the cluster's prepared head rolled back.
        cl_rollback();
        refresh_cluster();
        return r;
    }
    if (two_phase_hook) [[unlikely]] two_phase_hook(2);
    // 3: the cluster's commit (its head published; no IO).
    auto k = cl_commit();
    m.bump(version_);
    if (!k) {
        // Decided (recorded here) but not published in this process: the
        // cluster's reopen keeps it. The server's state is behind its store's.
        return sql_error_detail("XX000", "the cluster's commit after its decision failed",
                                to_string(k.error()));
    }
    // 4: the mark cleared, an empty consistency point over it: a head in
    // doubt is a two-phase commit's window only (a clean close leaves none).
    // A failure leaves it to a reopen's resolution.
    auto clear = on_cluster([&]() -> Expected<void> {
        auto w = [&]() -> Expected<void> {
            LOGOS_TRY_VOID(c.begin());
            LOGOS_TRY_VOID(c.writing());
            return catch_as_error([&]{ store::internal::commit(cm.owriter, ConsistencyPoint::YES); });
        }();
        (void)c.rollback();
        return w;
    });
    (void)clear;
    return {};
}

// ---- CL5: databases' attributes

DbAttrsP Storage::db_attrs(uint32_t datoid) const
{
    if (impl_->cl) [[unlikely]] return impl_->cl->db_attrs(datoid);
    const auto& d = impl_->cat().dbattrs;
    auto it = d.find(datoid);
    return it == d.end() ? nullptr : it->second;
}

std::vector<DbAttrsP> Storage::all_db_attrs() const
{
    if (impl_->cl) [[unlikely]] return impl_->cl->all_db_attrs();
    std::vector<DbAttrsP> v;
    for (const auto& [o, a]: impl_->cat().dbattrs) v.push_back(a);
    return v;
}

Expected<void> Storage::set_db_attrs(DbAttrs a)
{
    if (impl_->cl) [[unlikely]] {
        LOGOS_TRY_VOID(on_cluster([&]() -> Expected<void> {
            LOGOS_TRY(Storage* c, cluster_writing());
            return c->set_db_attrs(std::move(a));
        }));
        impl_->bump(version_);
        return {};
    }
    auto& m = *impl_;
    auto old = db_attrs(a.datoid);
    if (!old && a.is_default()) return {};
    LOGOS_TRY_VOID(m.write_on(false));
    if (a.acl && a.acl->empty()) a.acl = nullptr;
    if (a.is_default()) {
        LOGOS_TRY_VOID(m.remove_object(old->rid));
        m.wcat().dbattrs.erase(a.datoid);
    }
    else if (old) {
        a.rid = old->rid;
        LOGOS_TRY(auto o, m.object(old->rid));
        ObjDoc d = Impl::dbattr_doc(a);
        d.pg_oid = o.pg_oid;
        LOGOS_TRY(auto bytes, Impl::encode(d));
        LOGOS_TRY_VOID(m.obj_update(old->rid, bytes));
        m.wcat().dbattrs[a.datoid] = std::make_shared<const DbAttrs>(std::move(a));
    }
    else {
        LOGOS_TRY(a.rid, m.add_object(Impl::dbattr_doc(a)));
        m.wcat().dbattrs[a.datoid] = std::make_shared<const DbAttrs>(std::move(a));
    }
    version_++;
    return {};
}

uint64_t Storage::owner_of(uint64_t rid) const
{
    if (is_db_rid(rid)) [[unlikely]] {
        auto a = db_attrs(uint32_t(rid));
        return a ? a->owner : 0;
    }
    const auto& o = impl_->cat().owners;
    auto it = o.find(rid);
    return it == o.end() ? 0 : it->second;
}

Expected<void> Storage::set_owner(uint64_t rid, uint64_t role)
{
    if (is_db_rid(rid)) [[unlikely]] {
        auto old = db_attrs(uint32_t(rid));
        DbAttrs a = old ? *old : DbAttrs{.datoid = uint32_t(rid)};
        a.owner = role;
        return set_db_attrs(std::move(a));
    }
    auto& m = *impl_;
    LOGOS_TRY_VOID(m.write_on(temp_id(rid)));
    LOGOS_TRY(auto o, m.object(rid));
    o.rolowner = role;
    LOGOS_TRY(auto bytes, Impl::encode(o));
    LOGOS_TRY_VOID(m.obj_update(rid, bytes));
    if (role) m.wcat().owners[rid] = role;
    else m.wcat().owners.erase(rid);
    version_++;
    return {};
}

std::vector<uint64_t> Storage::owned_by(uint64_t role) const
{
    std::vector<uint64_t> v;
    for (const auto& [rid, r]: impl_->cat().owners) {
        if (r == role) v.push_back(rid);
    }
    std::sort(v.begin(), v.end());
    return v;
}

std::shared_ptr<const Acl> Storage::acl_of(uint64_t rid) const
{
    if (is_db_rid(rid)) [[unlikely]] {
        auto a = db_attrs(uint32_t(rid));
        return a ? a->acl : nullptr;
    }
    const auto& a = impl_->cat().acls;
    auto it = a.find(rid);
    return it == a.end() ? nullptr : it->second;
}

Expected<void> Storage::set_comment(uint64_t rid, char kind, std::string key, std::optional<std::string> text)
{
    auto& m = *impl_;
    const bool role = is_predef_rid(rid) || role_by_rid(rid);
    if (m.cl && role) [[unlikely]] {
        // H-R15: a role's comment is the cluster's (PostgreSQL's
        // pg_shdescription); a joined database looked for the role's object
        // in its own catalog: "no catalog object of OID ...".
        LOGOS_TRY_VOID(on_cluster([&]() -> Expected<void> {
            LOGOS_TRY(Storage* c, cluster_writing());
            return c->set_comment(rid, kind, std::move(key), std::move(text));
        }));
        m.bump(version_);
        return {};
    }
    uint64_t at = rid;
    if (is_predef_rid(rid)) [[unlikely]] {
        // A predefined role's comment is its `predefrole` object's (made for
        // it, with the role's members, when it has none).
        auto r = role_by_rid(rid);
        if (!r) return make_error(ErrorCode::INVALID_ARGUMENT, "no role of RID {}", rid);
        if (!m.cat().predef_objs.contains(r->name)) {
            LOGOS_TRY_VOID(replace_role(*r));
        }
        at = m.cat().predef_objs.at(r->name);
    }
    LOGOS_TRY_VOID(m.write_on(temp_id(at)));
    LOGOS_TRY(auto o, m.object(at));
    auto c = comments_of_text(o.comments);
    if (text && !text->empty()) c[{kind, std::move(key)}] = std::move(*text);
    else c.erase({kind, key});
    o.comments = text_of_comments(c);
    LOGOS_TRY(auto bytes, Impl::encode(o));
    LOGOS_TRY_VOID(m.obj_update(at, bytes));
    if (c.empty()) m.wcat().comments.erase(rid);
    else m.wcat().comments[rid] = std::make_shared<const ObjectComments>(std::move(c));
    version_++;
    return {};
}

std::vector<std::pair<uint64_t, std::shared_ptr<const ObjectComments>>> Storage::comments() const
{
    std::vector<std::pair<uint64_t, std::shared_ptr<const ObjectComments>>> v(impl_->cat().comments.begin(), impl_->cat().comments.end());
    if (impl_->cl) [[unlikely]] {
        // H-R15: the roles' comments are the cluster's.
        for (const auto& [rid, cm]: impl_->cl->impl_->cat().comments) {
            if (is_predef_rid(rid) || impl_->cl->role_by_rid(rid)) v.emplace_back(rid, cm);
        }
    }
    std::sort(v.begin(), v.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    return v;
}

Expected<void> Storage::set_acl(uint64_t rid, Acl a)
{
    if (is_db_rid(rid)) [[unlikely]] {
        auto old = db_attrs(uint32_t(rid));
        DbAttrs d = old ? *old : DbAttrs{.datoid = uint32_t(rid)};
        d.acl = a.empty() ? nullptr : std::make_shared<const Acl>(std::move(a));
        return set_db_attrs(std::move(d));
    }
    auto& m = *impl_;
    LOGOS_TRY_VOID(m.write_on(temp_id(rid)));
    LOGOS_TRY(auto o, m.object(rid));
    Impl::doc_of_acl(o, a);
    LOGOS_TRY(auto bytes, Impl::encode(o));
    LOGOS_TRY_VOID(m.obj_update(rid, bytes));
    if (a.empty()) m.wcat().acls.erase(rid);
    else m.wcat().acls[rid] = std::make_shared<const Acl>(std::move(a));
    version_++;
    return {};
}

std::vector<uint64_t> Storage::acl_objects() const
{
    std::vector<uint64_t> v;
    for (const auto& [rid, a]: impl_->cat().acls) v.push_back(rid);
    for (const auto& d: all_db_attrs()) {   // CL5: the databases' (the cluster's)
        if (d->acl) v.push_back(db_rid(d->datoid));
    }
    std::sort(v.begin(), v.end());
    return v;
}

const std::vector<DefaultAcl>& Storage::default_acls() const { return impl_->cat().default_acls; }

Expected<void> Storage::set_default_acls(std::vector<DefaultAcl> d)
{
    auto& m = *impl_;
    LOGOS_TRY_VOID(m.write_on(false));
    for (auto& x: d) {
        if (!x.pg_oid) { LOGOS_TRY(x.pg_oid, m.alloc_pg_oid()); }
    }
    LOGOS_TRY(auto o, m.object(DatabaseOid));
    o.defacl.clear();
    for (const auto& x: d) {
        for (const auto& i: x.items) {
            o.defacl.insert(o.defacl.end(), {x.role, x.schema, uint64_t(uint8_t(x.kind)), x.pg_oid, i.grantee, i.grantor,
                                             uint64_t(i.privs) | uint64_t(i.grants) << 32});
        }
    }
    LOGOS_TRY(auto bytes, Impl::encode(o));
    LOGOS_TRY_VOID(m.obj_update(DatabaseOid, bytes));
    std::erase_if(d, [](const DefaultAcl& x) { return x.items.empty(); });
    m.wcat().default_acls = std::move(d);
    version_++;
    return {};
}

void Storage::set_creator(uint64_t role) noexcept { impl_->creator = role; }
uint64_t Storage::creator() const noexcept { return impl_->creator; }

std::optional<std::pair<std::string, std::string>> Storage::object_named(uint64_t rid)
{
    auto o = impl_->object(rid);
    if (!o) return std::nullopt;
    return std::pair{o->kind, o->name};
}

Expected<void> Storage::relink_sequence(std::string_view key, uint64_t owner, int16_t owner_col,
                                        std::vector<std::pair<uint64_t, int16_t>> defaults, bool identity)
{
    auto& m = *impl_;
    auto it = m.wcat().sequences.find(key);
    if (it == m.wcat().sequences.end()) return make_error(ErrorCode::INVALID_ARGUMENT, "no sequence {}", key);
    LOGOS_TRY_VOID(m.write_on(temp_id(it->second->oid)));
    auto q = std::make_shared<Sequence>(*it->second);
    q->owner = owner;
    q->owner_col = owner ? owner_col : int16_t(0);
    q->defaults = std::move(defaults);
    q->identity = owner && identity;
    LOGOS_TRY(auto o, m.object(q->oid));
    o.owner = Impl::owner_of(*q);
    o.defaults.clear();
    for (const auto& [t, c]: q->defaults) o.defaults.insert(o.defaults.end(), {t, uint64_t(c)});
    LOGOS_TRY(auto bytes, Impl::encode(o));
    LOGOS_TRY_VOID(m.obj_update(q->oid, bytes));
    it->second = std::move(q);
    version_++;
    return {};
}

std::shared_ptr<const Table> Storage::table_of_rid(uint64_t oid) const
{
    for (const auto& [k, t]: impl_->cat().tables) {
        if (t->oid == oid) return t;
    }
    return nullptr;
}

Expected<void> Storage::drop_sequence(std::string_view key)
{
    auto& m = *impl_;
    auto it = m.wcat().sequences.find(key);
    if (it == m.wcat().sequences.end()) return make_error(ErrorCode::INVALID_ARGUMENT, "no sequence {}", key);
    LOGOS_TRY_VOID(m.write_on(temp_id(it->second->oid)));
    const uint64_t c = it->second->ctr;
    // Its state in the transaction's cache goes with it (S-R2: the commit
    // wrote it to the dropped heap: XX000).
    m.seq_cache.erase(it->second->oid);
    m.heaps.erase(c);
    LOGOS_TRY_VOID(catch_as_error([&]{ m.wsnp_of(c)->drop_ctr(ctr_id(c)); }));
    LOGOS_TRY_VOID(m.remove_object(it->second->oid));
    m.wcat().sequences.erase(it);
    version_++;
    return {};
}

namespace {

// A nextval's step from a state (its value, or 2200H), PostgreSQL's.
template <typename State>
Expected<int64_t> advance(const Sequence& q, State& st)
{
    int64_t v;
    if (!st.called) {
        v = st.last;
    }
    else if (q.increment > 0) {
        if (__builtin_add_overflow(st.last, q.increment, &v) || v > q.max) {
            if (!q.cycle) {
                return sql_error("2200H", std::format("nextval: reached maximum value of sequence \"{}\" ({})", q.name, q.max));
            }
            v = q.min;
        }
    }
    else {
        if (__builtin_add_overflow(st.last, q.increment, &v) || v < q.min) {
            if (!q.cycle) {
                return sql_error("2200H", std::format("nextval: reached minimum value of sequence \"{}\" ({})", q.name, q.min));
            }
            v = q.max;
        }
    }
    st.last = v;
    st.called = true;
    return v;
}

}

// nextval and setval write the snapshot (S2, W): the writer taken (waited
// for: lock_timeout), the transaction's state changed; a statement outside a
// transaction commits it.
Expected<void> Storage::seq_writing()
{
    auto& m = *impl_;
    if (!m.writing()) {
        m.timeouts_from_settings();
        LOGOS_TRY_VOID(writing());
    }
    m.seq_changed = true;
    m.txn_wrote = true;
    return {};
}

bool Storage::views_write_sequences() const
{
    // The last catalog published (a session's own may be older: the
    // statement it decides for reads the newest).
    auto& m = *impl_;
    auto latest = m.sh->catalog.load();
    const Catalog* c = latest ? latest.get() : &m.cat();
    if (m.views_seq_cat == c) return m.views_seq;
    auto has = [](std::string_view text, std::string_view w) {
        for (size_t i = 0; i + w.size() <= text.size(); i++) {
            size_t j = 0;
            // ASCII letters case-blind ('_' | 0x20 is not '_').
            while (j < w.size() && (w[j] >= 'a' && w[j] <= 'z' ? (text[i + j] | 0x20) == w[j] : text[i + j] == w[j])) j++;
            if (j == w.size()) return true;
        }
        return false;
    };
    // A view of a store of branches' functions or views (memoria_...) is
    // read on the database's thread too (G-R1).
    m.views_seq = std::ranges::any_of(c->views, [&](const auto& kv) {
        return has(kv.second.sql, "nextval") || has(kv.second.sql, "setval") || has(kv.second.sql, "memoria_");
    });
    m.views_seq_cat = c;
    m.views_seq_keep = std::move(latest);
    return m.views_seq;
}

Expected<int64_t> Storage::nextval(const Sequence& q)
{
    auto& m = *impl_;
    LOGOS_TRY_VOID(seq_writing());
    LOGOS_TRY(auto* c, m.seq_cached(q));
    LOGOS_TRY(int64_t v, advance(q, *c));
    c->changed = true;
    m.currvals[q.oid] = v;
    m.last_seq = std::pair{q.oid, v};
    return v;
}

Expected<void> Storage::setval(const Sequence& q, int64_t v, bool called, bool remember)
{
    auto& m = *impl_;
    if (v < q.min || v > q.max) {
        return sql_error("22003", std::format("setval: value {} is out of bounds for sequence \"{}\" ({}..{})", v, q.name, q.min, q.max));
    }
    LOGOS_TRY_VOID(seq_writing());
    LOGOS_TRY(auto* c, m.seq_cached(q));
    c->last = v;
    c->called = called;
    c->changed = true;
    // PostgreSQL's setval with is_called: the session's currval and lastval.
    if (remember && called) {
        m.currvals[q.oid] = v;
        m.last_seq = std::pair{q.oid, v};
    }
    return {};
}

Expected<Storage::SeqValue> Storage::sequence_value(const Sequence& q)
{
    // The transaction's own state, else the row the statement's snapshot has.
    auto& m = *impl_;
    if (auto it = m.seq_cache.find(q.oid); it != m.seq_cache.end()) return SeqValue{it->second.last, it->second.called};
    LOGOS_TRY(auto row, m.seq_read(q));
    return SeqValue{row.first, row.second};
}

std::optional<int64_t> Storage::currval(uint64_t oid) const
{
    auto it = impl_->currvals.find(oid);
    if (it == impl_->currvals.end()) return std::nullopt;
    return it->second;
}

std::optional<std::pair<uint64_t, int64_t>> Storage::lastval() const
{
    return impl_->last_seq;
}

void Storage::forget_sequences() noexcept
{
    impl_->currvals.clear();
    impl_->last_seq.reset();
}

Expected<void> Storage::attach(std::shared_ptr<const External> e, uint64_t schema)
{
    auto key = rel_key(schema, e->name);
    if (impl_->relation_exists(key)) {
        return sql_error("42P07", std::format("relation \"{}\" already exists", e->name));
    }
    impl_->externals.emplace(std::move(key), std::move(e));
    version_++;
    return {};
}

const View* Storage::view(std::string_view name) const
{
    auto it = impl_->cat().views.find(name);
    return it == impl_->cat().views.end() ? nullptr : &it->second;
}

const Index* Storage::index(std::string_view name) const
{
    auto it = impl_->cat().indexes.find(name);
    return it == impl_->cat().indexes.end() ? nullptr : &it->second;
}

namespace {
template <typename Fn>
Expected<std::string> rewrite_view_refs(const std::string& sql, Fn&& fn);
std::string quote_ident(std::string_view name);
}

Expected<void> Storage::create_table(std::shared_ptr<Table> t)
{
    auto& m = *impl_;
    const bool tmp = temp_id(t->schema);
    LOGOS_TRY_VOID(m.write_on(tmp));   // a write's statement began the database's writer; else here
    if (t->uniques.size() > MaxUniqueKeys) {
        return sql_error("54011", std::format("tables can have at most {} unique keys", MaxUniqueKeys));
    }
    t->size_hint = 1;
    t->cluster = cluster_column(*t);
    if (t->part_spec) {
        // P1e: a partitioned table: no containers (its rows its leaves').
        t->ctr = 0;
        for (auto& u: t->uniques) u.ctr = 0;
        ObjDoc o{.kind = "table", .name = t->name, .schema = t->schema, .tablespace = DefaultTablespaceOid,
                 .refs = {t->schema, DefaultTablespaceOid}, .sql = t->sql};
        if (t->part_parent) o.refs.push_back(t->part_parent);
        o.keytree = keytree_text(*t);   // P1c2b
        o.pkeys = t->partition();
        LOGOS_TRY(t->oid, m.add_object(o));
        m.wcat().tables[rel_key(t->schema, t->name)] = std::move(t);
        version_++;
        return {};
    }
    t->ctr = m.new_ctr(tmp);
    if (t->cluster >= 0) {
        LOGOS_TRY_VOID(catch_as_error([&]{ memoria::create(m.wsnp_of(t->ctr), Clustered(), ctr_id(t->ctr)); }));
    }
    else {
        LOGOS_TRY_VOID(catch_as_error([&]{ memoria::create(m.wsnp_of(t->ctr), Heap(), ctr_id(t->ctr)); }));
    }
    ObjDoc o{.kind = "table", .name = t->name, .schema = t->schema, .tablespace = DefaultTablespaceOid,
             .refs = {t->schema, DefaultTablespaceOid}, .containers = {t->ctr}, .sql = t->sql};
    if (t->part_parent) o.refs.push_back(t->part_parent);   // P1e: a leaf
    o.keytree = keytree_text(*t);   // P1c2b
    o.pkeys = t->partition();
    if (t->matview()) {
        // G11: its query's references qualified and kept, as a view's (create_view).
        LOGOS_TRY(auto sql, rewrite_view_refs(t->mv_sql, [&](const ast::TableRef& r) -> std::optional<std::string> {
            const auto key = resolve(r.schema, r.name);
            if (key.empty()) return std::nullopt;
            uint64_t ref = 0;
            if (auto x = m.wcat().tables.find(key); x != m.wcat().tables.end()) ref = x->second->oid;
            else if (auto w = m.wcat().views.find(key); w != m.wcat().views.end()) ref = w->second.oid;
            if (ref && std::find(o.refs.begin(), o.refs.end(), ref) == o.refs.end()) o.refs.push_back(ref);
            return quote_ident(schema_name(key_schema(key))) + "." + quote_ident(r.name);
        }));
        LOGOS_TRY(auto stmts, parse_sql(sql));
        t->mv_sql = o.mvquery = sql;
        t->mv_query = stmts[0]->query;
        o.mvnodata = !t->populated;
    }
    for (size_t k = 0; k < t->uniques.size(); k++) {
        t->uniques[k].ctr = 0;
        if (k == 0 && t->cluster >= 0) {
            t->uniques[k].ctr = t->ctr;   // the table is its primary key's index
        }
        else if (indexable(*t, t->uniques[k].cols)) {
            t->uniques[k].ctr = m.new_ctr(tmp);
            LOGOS_TRY_VOID(catch_as_error([&]{ memoria::create(m.wsnp_of(t->uniques[k].ctr), IndexCtr(), ctr_id(t->uniques[k].ctr)); }));
        }
        o.containers.push_back(t->uniques[k].ctr);
    }
    LOGOS_TRY(t->oid, m.add_object(o));
    m.wcat().tables[rel_key(t->schema, t->name)] = std::move(t);
    version_++;
    return {};
}

Expected<void> Storage::set_populated(std::string_view key, bool populated)
{
    auto& m = *impl_;
    auto it = m.wcat().tables.find(key);
    if (it == m.wcat().tables.end() || !it->second->matview()) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "no materialized view {}", key);
    }
    if (it->second->populated == populated) return {};
    LOGOS_TRY_VOID(m.write_on(temp_id(it->second->oid)));
    LOGOS_TRY(auto o, m.object(it->second->oid));
    o.mvnodata = !populated;
    LOGOS_TRY(auto bytes, Impl::encode(o));
    LOGOS_TRY_VOID(m.obj_update(it->second->oid, bytes));
    auto t = std::make_shared<Table>(*it->second);   // the version's is not changed
    t->populated = populated;
    it->second = std::move(t);
    version_++;
    return {};
}

Expected<void> Storage::drop_table(std::string_view name)
{
    auto& m = *impl_;
    auto it = m.wcat().tables.find(name);
    LOGOS_TRY_VOID(m.write_on(temp_id(it->second->oid)));
    // Its indexes first: they refer to it.
    for (auto ix = m.wcat().indexes.begin(); ix != m.wcat().indexes.end();) {
        if (ix->second.table == name) {
            if (ix->second.ctr) {
                m.index_ctrs.erase(ix->second.ctr);
                const uint64_t ic = ix->second.ctr;
                LOGOS_TRY_VOID(catch_as_error([&]{ m.wsnp_of(ic)->drop_ctr(ctr_id(ic)); }));
            }
            LOGOS_TRY_VOID(m.remove_object(ix->second.oid));
            ix = m.wcat().indexes.erase(ix);
        }
        else {
            ++ix;
        }
    }
    // FK1: its foreign keys' objects (the engine dropped those referencing it).
    for (const auto& fk: it->second->fkeys) {
        LOGOS_TRY_VOID(m.remove_object(fk.oid));
    }
    // F5: its triggers'.
    for (const auto& tr: it->second->triggers) {
        LOGOS_TRY_VOID(m.remove_object(tr.oid));
    }
    for (const auto& pol: it->second->policies) {   // G16
        LOGOS_TRY_VOID(m.remove_object(pol.oid));
    }
    LOGOS_TRY(auto o, m.object(it->second->oid));
    std::vector<uint64_t> dropped;
    for (uint64_t c: o.containers) {
        if (!c || std::ranges::find(dropped, c) != dropped.end()) continue;
        dropped.push_back(c);
        m.heaps.erase(c);
        m.clustereds.erase(c);
        m.index_ctrs.erase(c);
        LOGOS_TRY_VOID(catch_as_error([&]{ m.wsnp_of(c)->drop_ctr(ctr_id(c)); }));
    }
    LOGOS_TRY_VOID(m.remove_object(it->second->oid));
    m.wcat().tables.erase(it);
    version_++;
    return {};
}

std::string expr_sql_text(const ast::Expr& e);   // catalog_relations.cpp
std::string expr_sql_pretty(const ast::Expr& e);   // catalog_relations.cpp

std::string index_key_names(const Index& ix, const Table& t)
{
    std::string r;
    for (size_t i = 0; i < ix.cols.size(); i++) {
        if (i) r += ", ";
        const ast::Expr* e = i < ix.exprs.size() ? ix.exprs[i].get() : nullptr;
        if (!e) {
            r += sql_ident(t.cols[size_t(ix.cols[i])].name);
            continue;
        }
        // PostgreSQL's pg_get_indexdef_columns(..., pretty): a call bare,
        // another expression in parentheses, its own dropped (H-R7).
        const auto x = expr_sql_pretty(*e);
        r += e->kind == ast::EK::func ? x : "(" + x + ")";
    }
    return r;
}

namespace {

// The columns an expression reads (unqualified, as an index's: its table's).
void columns_read(const ast::Expr& e, std::vector<std::string>& r)
{
    if (e.kind == ast::EK::column) r.push_back(e.text);
    for (const auto& a: e.args) {
        if (a) columns_read(*a, r);
    }
    if (e.else_) columns_read(*e.else_, r);
}

ast::ExprP renamed_copy(const ast::ExprP& e, const std::vector<std::pair<std::string, std::string>>& names)
{
    auto c = std::make_shared<ast::Expr>(*e);
    if (c->kind == ast::EK::column) {
        for (const auto& [from, to]: names) {
            if (c->text == from) {
                c->text = to;
                break;
            }
        }
    }
    for (auto& a: c->args) {
        if (a) a = renamed_copy(a, names);
    }
    if (c->else_) c->else_ = renamed_copy(c->else_, names);
    return c;
}

}

// G10: a derived index's expressions over `after`'s names (columns matched by
// attnum with `before`'s; copies: the AST is shared with older catalogs);
// false: a column it reads is gone.
bool rename_index_columns(Index& ix, const Table& before, const Table& after, bool by_name = false)
{
    std::vector<std::string> read;
    for (const auto& e: ix.exprs) {
        if (e) columns_read(*e, read);
    }
    if (ix.where) columns_read(*ix.where, read);
    std::vector<std::pair<std::string, std::string>> names;
    for (const auto& n: read) {
        const int i = before.find(n);
        if (i < 0) continue;   // not a column (a name the binder resolves otherwise)
        // P1c2a: a table attached or detached: its columns by name (their
        // attnums are another relation's then).
        const int j = by_name ? after.find(n) : column_at(after, attnum_of(before, size_t(i)));
        if (j < 0) return false;
        if (after.cols[size_t(j)].name != n) names.emplace_back(n, after.cols[size_t(j)].name);
    }
    if (names.empty()) return true;
    for (auto& e: ix.exprs) {
        if (e) e = renamed_copy(e, names);
    }
    if (ix.where) ix.where = renamed_copy(ix.where, names);
    return true;
}

std::string Index::gin_key_suffix() const
{
    if (!gin) return {};
    const bool is_default = opclass.empty() || opclass == "jsonb_ops" || opclass == "array_ops" || opclass == "tsvector_ops"
                            || opclass == "tsquery_ops";
    if (is_default && opclass_params.empty()) return {};
    std::string r = " " + (opclass.empty() ? std::string("tsvector_ops") : opclass);
    if (!opclass_params.empty()) {
        r += " (";
        for (size_t i = 0; i < opclass_params.size(); i++) {
            r += std::format("{}{}='{}'", i ? ", " : "", opclass_params[i].first, opclass_params[i].second);
        }
        r += ")";
    }
    return r;
}

std::string index_sql(const Index& ix, const Table& t, std::string_view schema)
{
    std::string sql = std::format("CREATE {}INDEX {} ON {}.{} {}(", ix.unique ? "UNIQUE " : "", sql_ident(ix.name),
                                  sql_ident(schema), sql_ident(t.name),
                                  !ix.gin ? "" : ix.gist ? "USING gist " : "USING gin ");
    for (size_t i = 0; i < ix.cols.size(); i++) {
        if (i) sql += ", ";
        const ast::Expr* e = i < ix.exprs.size() ? ix.exprs[i].get() : nullptr;
        if (!e) sql += sql_ident(t.cols[size_t(ix.cols[i])].name);
        else sql += "(" + expr_sql_text(*e) + ")";
        if (i < ix.opclasses.size() && !ix.opclasses[i].empty()) sql += " " + ix.opclasses[i];   // H-R7
        const int16_t o = i < ix.options.size() ? ix.options[i] : 0;
        if (o & 1) sql += " DESC";
        if (o & 1 && !(o & 2)) sql += " NULLS LAST";
        if (!(o & 1) && (o & 2)) sql += " NULLS FIRST";
    }
    if (ix.gin && !ix.opclass.empty()) sql += " " + ix.opclass;
    if (ix.gin && !ix.opclass_params.empty()) {
        sql += " (";
        for (size_t i = 0; i < ix.opclass_params.size(); i++) sql += std::format("{}{} = {}", i ? ", " : "", ix.opclass_params[i].first, ix.opclass_params[i].second);
        sql += ")";
    }
    sql += ")";
    sql += include_sql(t, ix.include);   // PB4
    if (ix.nulls_not_distinct) sql += " NULLS NOT DISTINCT";   // H-R7
    if (!ix.reloptions.empty()) {
        sql += " WITH (";
        for (size_t i = 0; i < ix.reloptions.size(); i++) {
            // name = 'value' (parsed back as written).
            std::string v;
            for (char c: ix.reloptions[i].second) {
                v += c;
                if (c == '\'') v += c;
            }
            sql += std::format("{}{} = '{}'", i ? ", " : "", ix.reloptions[i].first, v);
        }
        sql += ")";
    }
    if (ix.where) sql += " WHERE " + expr_sql_text(*ix.where);
    return sql;
}

namespace {

// P1e: a partition's references end with its parent's RID (E3: ATTACH and
// DETACH PARTITION change it).
void set_parent_ref(ObjDoc& o, uint64_t before, uint64_t parent)
{
    if (before == parent) return;
    if (before && !o.refs.empty() && o.refs.back() == before) o.refs.pop_back();
    if (parent) o.refs.push_back(parent);
}

}

Expected<void> Storage::reparent(std::string_view key, std::shared_ptr<Table> nt)
{
    const auto before = table(key);
    LOGOS_TRY_VOID(reparent_table(key, std::move(nt)));
    if (!before) return {};
    return remap_fkeys(key, *before);
}

Expected<void> Storage::remap_fkeys(std::string_view key, const Table& old)
{
    auto& m = *impl_;
    const auto now = table(key);
    if (!now) return {};
    auto map = [&](int16_t a) -> int16_t {
        const int i = column_at(old, a);
        if (i < 0) return a;
        const int j = now->find(old.cols[size_t(i)].name);
        return j < 0 ? a : attnum_of(*now, size_t(j));
    };
    std::vector<std::string> keys{std::string(key)};
    for (const auto& [k, t]: m.cat().tables) {
        if (k != key && std::ranges::any_of(t->fkeys, [&](const ForeignKey& f) { return f.parent == now->oid; })) keys.push_back(k);
    }
    for (const auto& k: keys) {
        auto t = m.wtable(k);
        for (auto& f: t->fkeys) {
            ForeignKey v = f;
            if (k == key) {
                for (auto& a: v.cols) a = map(a);
                for (auto& a: v.delete_set_cols) a = map(a);
            }
            if (v.parent == now->oid) {
                for (auto& a: v.parent_cols) a = map(a);
            }
            if (v.cols == f.cols && v.parent_cols == f.parent_cols && v.delete_set_cols == f.delete_set_cols) continue;
            LOGOS_TRY_VOID(m.write_on(temp_id(t->oid)));
            f = std::move(v);
            LOGOS_TRY(auto o, m.object(f.oid));
            o.fk = Impl::fk_ints(f);
            LOGOS_TRY(auto b, Impl::encode(o));
            LOGOS_TRY_VOID(m.obj_update(f.oid, b));
            version_++;
        }
    }
    return {};
}

Expected<void> Storage::reparent_table(std::string_view key, std::shared_ptr<Table> nt)
{
    auto& m = *impl_;
    auto it = m.wcat().tables.find(key);
    if (it == m.wcat().tables.end()) return sql_error("42P01", std::format("relation \"{}\" does not exist", key));
    const auto old = it->second;
    LOGOS_TRY_VOID(m.write_on(temp_id(old->oid)));
    const std::string sql = nt->sql;
    if (nt->partition()) {
        Impl::keep_partition_state(*nt, *old);
    }
    else {
        nt->name = old->name;
        nt->schema = old->schema;
        nt->oid = old->oid;
        nt->ctr = old->ctr;
        nt->large = old->large;
        nt->size_hint = old->size_hint;
        for (auto& u: nt->uniques) {   // (by name: two keys may be of one's columns; P1c2b)
            const UniqueKey* m = nullptr;
            for (const auto& x: old->uniques) {
                if (!x.index && x.name == u.name) m = &x;
            }
            for (const auto& x: old->uniques) {
                if (!m && !x.index && x.cols == u.cols && x.primary == u.primary) m = &x;
            }
            if (m) u.ctr = m->ctr, u.made_inh = m->made_inh;
        }
        for (const auto& x: old->uniques) {
            if (x.index) nt->uniques.push_back(x);
        }
        nt->fkeys = old->fkeys;
        nt->triggers = old->triggers;
        nt->policies = old->policies;
        nt->rls = old->rls;
        nt->rls_force = old->rls_force;
    }
    nt->sql = sql;
    // P1c2a: its indexes' expressions by column name (its attnums change).
    m.cols_by_name = true;
    struct Reset { bool& f; ~Reset() { f = false; } } reset{m.cols_by_name};
    bool same = old->cols.size() == nt->cols.size();
    for (size_t i = 0; same && i < nt->cols.size(); i++) same = old->cols[i].name == nt->cols[i].name;
    const int cl = cluster_column(*nt);
    if (old->part_spec || (same && cl == old->cluster)) {
        nt->cluster = cl;
        return redefine(key, std::move(nt), true);
    }
    // Its rows in the new layout (a heap's at their RIDs).
    LOGOS_TRY(auto rows, read(*old));
    std::vector<int> from(nt->cols.size(), -1);
    for (size_t i = 0; i < nt->cols.size(); i++) from[i] = old->find(nt->cols[i].name);
    Row r(old->cols.size());
    const size_t n = rows.first.size();
    return rebuild(key, std::move(nt), n, [&](size_t i, Row& out) {
        rows.first.decode(i, r);
        out.assign(from.size(), Value{});
        for (size_t j = 0; j < from.size(); j++) out[j] = from[j] >= 0 ? r[size_t(from[j])] : Value{};
    }, rows.second);
}

Expected<void> Storage::redefine(std::string_view key, std::shared_ptr<Table> nt, bool partitions)
{
    auto& m = *impl_;
    LOGOS_TRY_VOID(m.write_on(temp_id(nt->oid)));
    auto it = m.wcat().tables.find(key);
    LOGOS_TRY(auto o, m.object(nt->oid));
    o.sql = nt->sql;
    if (it != m.wcat().tables.end()) set_parent_ref(o, it->second->part_parent, nt->part_parent);
    o.colorder.assign(nt->col_order.begin(), nt->col_order.end());   // E4
    if (it != m.wcat().tables.end()) keep_keytree(*nt, *it->second);   // P1c2b
    o.keytree = keytree_text(*nt);
    o.pkeys = nt->partition();
    if (nt->partition() && !nt->part_spec && it != m.wcat().tables.end()) {
        // P1e: a leaf's constraint keys are its parents': a gone one's
        // container dropped, a new one's made and filled.
        const Table& old = *it->second;
        const bool tmp = temp_id(nt->oid);
        for (const auto& x: old.uniques) {
            if (x.index || !x.ctr || x.ctr == old.ctr) continue;
            if (std::ranges::any_of(nt->uniques, [&](const UniqueKey& u) { return u.ctr == x.ctr; })) continue;
            m.index_ctrs.erase(x.ctr);
            LOGOS_TRY_VOID(catch_as_error([&]{ m.wsnp_of(x.ctr)->drop_ctr(ctr_id(x.ctr)); }));
        }
        std::optional<std::pair<Rows, std::vector<int64_t>>> rows;
        for (auto& u: nt->uniques) {
            if (u.index || u.ctr || !indexable(*nt, u.cols)) continue;
            u.ctr = m.new_ctr(tmp);
            LOGOS_TRY_VOID(catch_as_error([&]{ memoria::create(m.wsnp_of(u.ctr), IndexCtr(), ctr_id(u.ctr)); }));
            if (!rows) { LOGOS_TRY(rows, read(old)); }
            Index ix;
            ix.cols = u.cols;
            ix.unique = true;
            ix.ctr = u.ctr;
            LOGOS_TRY_VOID(m.index_fill(ix, *nt, *rows));
        }
        o.containers = {nt->ctr};
        for (const auto& u: nt->uniques) {
            if (!u.index) o.containers.push_back(u.ctr);
        }
        if (nt->large) o.containers.push_back(nt->large);
    }
    LOGOS_TRY(auto bytes, Impl::encode(o));
    LOGOS_TRY_VOID(m.obj_update(nt->oid, bytes));
    // Its indexes' SQL names its columns: written again (a column renamed).
    const std::string schema = schema_name(nt->schema);
    const auto& before = *it->second;
    for (auto& [ik, ix]: m.wcat().indexes) {
        if (ix.table != key) continue;
        if (ix.derived()) (void)rename_index_columns(ix, before, *nt, m.cols_by_name);   // G10: a renamed column's references
        ix.sql = index_sql(ix, *nt, schema);
        LOGOS_TRY(auto io, m.object(ix.oid));
        io.sql = ix.sql;
        LOGOS_TRY(auto ib, Impl::encode(io));
        LOGOS_TRY_VOID(m.obj_update(ix.oid, ib));
    }
    const uint64_t oid = nt->oid;
    const bool parted = bool(nt->part_spec);
    it->second = std::move(nt);
    version_++;
    // P1e: its partitions' tables are made of its (columns, CHECKs).
    if (parted && partitions) { LOGOS_TRY_VOID(refresh_partitions(oid)); }
    return {};
}

Expected<void> Storage::set_index_options(std::string_view key, std::vector<std::pair<std::string, std::string>> opts)
{
    auto& m = *impl_;
    auto it = m.wcat().indexes.find(key);
    if (it == m.wcat().indexes.end()) return make_error(ErrorCode::NOT_FOUND, "no index {}", key);
    auto& ix = it->second;
    auto tt = m.wcat().tables.find(ix.table);
    if (tt == m.wcat().tables.end()) return make_error(ErrorCode::CORRUPT_DATA, "an index of no table: {}", key);
    LOGOS_TRY_VOID(m.write_on(temp_id(tt->second->oid)));
    ix.reloptions = std::move(opts);
    ix.sql = index_sql(ix, *tt->second, schema_name(tt->second->schema));
    LOGOS_TRY(auto io, m.object(ix.oid));
    io.sql = ix.sql;
    LOGOS_TRY(auto ib, Impl::encode(io));
    LOGOS_TRY_VOID(m.obj_update(ix.oid, ib));
    version_++;
    return {};
}

Expected<void> Storage::rebuild(std::string_view key, std::shared_ptr<Table> nt, size_t n,
                                const std::function<void (size_t, Row&)>& row_at,
                                std::span<const int64_t> rids)
{
    auto& m = *impl_;
    const bool tmp = temp_id(nt->oid);
    LOGOS_TRY_VOID(m.write_on(tmp));
    const std::string k(key);
    auto old = m.wcat().tables.find(k)->second;
    if (old->part_spec) [[unlikely]] {
        // P1e: a partitioned table: its definition (no containers), its
        // indexes' columns by name, then its partitions made of it top down,
        // each leaf's rows (by their RIDs' tags) rebuilt in its containers.
        if (rids.size() != n) return sql_error("XX000", "a partitioned table rebuilt without its rows' numbers");
        LOGOS_TRY(auto tree, partition_tree(*this, old->oid));
        std::unordered_map<uint32_t, std::vector<size_t>> at;
        for (size_t i = 0; i < n; i++) at[part_tag(rids[i])].push_back(i);
        // A partitioned table's indexes (no containers; P1c2a: an
        // intermediate level's too): their columns by name in its new
        // definition, one on a column gone dropped.
        auto remap = [&](const std::string& tk, const Table& before, Table& after) -> Expected<void> {
            std::vector<std::string> gone;
            for (auto& [ik, ix]: m.wcat().indexes) {
                if (ix.table != tk) continue;
                Index nx = ix;
                bool all = true;
                for (auto& c: nx.cols) {
                    if (c < 0) continue;
                    c = after.find(before.cols[size_t(c)].name);
                    all &= c >= 0;
                }
                for (auto& c: nx.include) {   // PB4: an included column gone drops it too
                    c = after.find(before.cols[size_t(c)].name);
                    all &= c >= 0;
                }
                if (all && nx.derived()) all = rename_index_columns(nx, before, after);
                if (all) ix = std::move(nx);
                else gone.push_back(ik);
            }
            for (const auto& ik: gone) {
                LOGOS_TRY_VOID(drop_index(ik));
            }
            std::erase_if(after.uniques, [&](const UniqueKey& u) { return u.index && std::ranges::none_of(m.wcat().indexes, [&](const auto& kv) {
                return kv.second.table == tk && kv.second.name == u.name;
            }); });
            for (auto& u: after.uniques) {
                if (!u.index) continue;
                for (const auto& [ik, ix]: m.wcat().indexes) {
                    if (ix.table == tk && ix.name == u.name) {
                        u.cols = ix.cols;
                        u.include = ix.include;
                    }
                }
            }
            return {};
        };
        LOGOS_TRY_VOID(remap(k, *old, *nt));
        nt->ctr = 0;
        nt->large = 0;
        nt->cluster = -1;
        for (auto& u: nt->uniques) u.ctr = 0;
        const uint64_t root = nt->oid;
        const auto root_now = nt;   // E4: its columns, a leaf's rows' order by attnum
        LOGOS_TRY_VOID(redefine(k, std::move(nt), false));
        std::vector<uint64_t> level{root};
        for (int d = 0; d < 1000 && !level.empty(); d++) {
            std::vector<std::string> kids;
            for (const auto& [xk, x]: m.wcat().tables) {
                if (x->partition() && std::ranges::contains(level, x->part_parent)) kids.push_back(xk);
            }
            level.clear();
            for (const auto& xk: kids) {
                auto x = m.wcat().tables.at(xk);
                auto parent = table_of_rid(x->part_parent);
                LOGOS_TRY(auto stmts, parse_sql(x->sql));
                if (stmts.size() != 1 || !stmts[0]->part_bound) return sql_error("XX000", std::format("partition \"{}\": its SQL does not parse", x->name));
                LOGOS_TRY(auto nx, partition_table_of(*parent, stmts[0], nullptr, x.get()));
                Impl::keep_partition_state(*nx, *x);
                if (nx->part_spec) {
                    level.push_back(nx->oid);
                    LOGOS_TRY_VOID(remap(xk, *x, *nx));   // P1c2a
                    LOGOS_TRY_VOID(redefine(xk, std::move(nx), false));
                    continue;
                }
                const auto tg = tree ? tree->tags.find(x->oid) : decltype(tree->tags)::const_iterator{};
                std::vector<size_t> none;
                const auto& idx = tree && tg != tree->tags.end() && at.contains(tg->second) ? at.at(tg->second) : none;
                std::vector<int64_t> locals;
                for (size_t i: idx) locals.push_back(part_local(rids[i]));
                std::vector<int> at(nx->cols.size());
                bool same = nx->cols.size() == root_now->cols.size();
                for (size_t i = 0; i < nx->cols.size(); i++) {
                    at[i] = column_at(*root_now, attnum_of(*nx, i));
                    same &= at[i] == int(i);
                }
                if (same) {
                    LOGOS_TRY_VOID(rebuild(xk, std::move(nx), idx.size(), [&](size_t j, Row& row) { row_at(idx[j], row); }, locals));
                }
                else {
                    const ColMap m{std::move(at)};
                    Row rr;
                    LOGOS_TRY_VOID(rebuild(xk, std::move(nx), idx.size(), [&](size_t j, Row& row) {
                        rr.resize(root_now->cols.size());
                        row_at(idx[j], rr);
                        m.apply(rr, row);
                    }, locals));
                }
            }
        }
        return {};
    }
    // A heap's next RID, kept over the rebuild (T2: RIDs are not given again).
    int64_t old_next = 1;
    if (old->cluster < 0) {
        LOGOS_TRY(old_next, m.next_rid(old->ctr));
    }

    // Its indexes: on a column gone, dropped; the others kept, their columns
    // found by name in the new definition, their containers made again.
    std::vector<std::string> gone_ix;
    std::vector<Index> kept;
    std::vector<std::string> ix_names;
    for (auto& [ik, ix]: m.wcat().indexes) {
        if (ix.table != k) continue;
        ix_names.push_back(ix.name);
        Index nx = ix;
        bool all = true;
        for (auto& c: nx.cols) {
            if (c < 0) continue;   // an expression (G10)
            c = nt->find(old->cols[size_t(c)].name);
            all &= c >= 0;
        }
        for (auto& c: nx.include) {   // PB4: an included column gone drops it too
            c = nt->find(old->cols[size_t(c)].name);
            all &= c >= 0;
        }
        // G10: its expressions' and predicate's columns, renamed by attnum;
        // one gone: the index dropped (PostgreSQL's dependency on the column).
        if (all && nx.derived()) all = rename_index_columns(nx, *old, *nt, m.cols_by_name);
        if (all) kept.push_back(std::move(nx));
        else gone_ix.push_back(ik);
    }
    for (const auto& ik: gone_ix) {
        LOGOS_TRY_VOID(drop_index(ik));
    }
    for (const auto& ix: kept) {
        auto i = m.wcat().indexes.find(rel_key(ix.schema, ix.name));
        if (i->second.ctr) {
            const uint64_t ic = i->second.ctr;
            m.index_ctrs.erase(ic);
            LOGOS_TRY_VOID(catch_as_error([&]{ m.wsnp_of(ic)->drop_ctr(ctr_id(ic)); }));
        }
        m.wcat().indexes.erase(i);
    }
    // The table's own containers.
    LOGOS_TRY(auto o, m.object(old->oid));
    set_parent_ref(o, old->part_parent, nt->part_parent);
    o.colorder.assign(nt->col_order.begin(), nt->col_order.end());   // E4
    keep_keytree(*nt, *old);   // P1c2b
    o.keytree = keytree_text(*nt);
    o.pkeys = nt->partition();
    std::vector<uint64_t> dropped;
    for (uint64_t c: o.containers) {
        if (!c || std::ranges::find(dropped, c) != dropped.end()) continue;
        dropped.push_back(c);
        m.heaps.erase(c);
        m.clustereds.erase(c);
        m.index_ctrs.erase(c);
        LOGOS_TRY_VOID(catch_as_error([&]{ m.wsnp_of(c)->drop_ctr(ctr_id(c)); }));
    }

    // The new definition's containers, as CREATE TABLE's (its own keys only).
    std::erase_if(nt->uniques, [&](const UniqueKey& u) { return std::ranges::find(ix_names, u.name) != ix_names.end(); });
    nt->ctr = m.new_ctr(tmp);
    nt->size_hint = 1;
    nt->large = 0;
    nt->cluster = cluster_column(*nt);
    if (nt->cluster >= 0) {
        LOGOS_TRY_VOID(catch_as_error([&]{ memoria::create(m.wsnp_of(nt->ctr), Clustered(), ctr_id(nt->ctr)); }));
    }
    else {
        LOGOS_TRY_VOID(catch_as_error([&]{ memoria::create(m.wsnp_of(nt->ctr), Heap(), ctr_id(nt->ctr)); }));
    }
    o.containers = {nt->ctr};
    for (size_t u = 0; u < nt->uniques.size(); u++) {
        nt->uniques[u].ctr = 0;
        if (u == 0 && nt->cluster >= 0) {
            nt->uniques[u].ctr = nt->ctr;
        }
        else if (indexable(*nt, nt->uniques[u].cols)) {
            nt->uniques[u].ctr = m.new_ctr(tmp);
            LOGOS_TRY_VOID(catch_as_error([&]{ memoria::create(m.wsnp_of(nt->uniques[u].ctr), IndexCtr(), ctr_id(nt->uniques[u].ctr)); }));
        }
        o.containers.push_back(nt->uniques[u].ctr);
    }
    o.sql = nt->sql;
    LOGOS_TRY(auto bytes, Impl::encode(o));
    LOGOS_TRY_VOID(m.obj_update(nt->oid, bytes));
    m.wcat().tables[k] = nt;
    m.clustereds.clear();
    version_++;

    // The rows, then the kept indexes over them. A heap's rows at their RIDs
    // (Q-R3: they were given RIDs from 1 again): runs of consecutive RIDs
    // appended, the gaps between them skipped, and the old next RID kept.
    // A table that was clustered by its integer key: the "RIDs" were its keys
    // (Q-R37: kept as a heap's, a key <= 0 or INT64_MAX broke the RIDs); a
    // new heap's rows are numbered from 1.
    if (nt->cluster >= 0 || old->cluster >= 0 || rids.size() != n) {
        LOGOS_TRY_VOID(append_rows(*nt, n, row_at));
    }
    else {
        LOGOS_TRY(auto* h, m.heap(nt->ctr));
        size_t i = 0;
        while (i < n) {
            size_t j = i + 1;
            while (j < n && rids[j] == rids[j - 1] + 1) j++;
            LOGOS_TRY_VOID(catch_as_error([&]{ h->advance_next_rid(uint64_t(rids[i])); }));
            m.rids_given(nt->ctr, rids[i]);
            LOGOS_TRY_VOID(append_rows(*nt, j - i, [&](size_t k, Row& row) { row_at(i + k, row); }));
            i = j;
        }
        LOGOS_TRY(const int64_t new_next, m.next_rid(nt->ctr));
        if (old_next > new_next) {
            LOGOS_TRY_VOID(catch_as_error([&]{ h->advance_next_rid(uint64_t(old_next)); }));
            m.rids_given(nt->ctr, old_next);
        }
        nt->size_hint = std::max(new_next, old_next);
    }
    const std::string schema = schema_name(nt->schema);
    for (auto& ix: kept) {
        ix.sql = index_sql(ix, *nt, schema);
        ix.ctr = 0;
        if (indexable(*nt, ix.cols)) {
            ix.ctr = m.new_ctr(tmp);
            LOGOS_TRY_VOID(catch_as_error([&]{ memoria::create(m.wsnp_of(ix.ctr), IndexCtr(), ctr_id(ix.ctr)); }));
            LOGOS_TRY(auto rows, read(*nt));
            LOGOS_TRY_VOID(m.index_fill(ix, *nt, rows));
        }
        LOGOS_TRY(auto io, m.object(ix.oid));
        io.sql = ix.sql;
        io.containers = {ix.ctr};
        LOGOS_TRY(auto ib, Impl::encode(io));
        LOGOS_TRY_VOID(m.obj_update(ix.oid, ib));
        if (ix.unique && !ix.derived()) nt->uniques.push_back(UniqueKey{ix.name, ix.cols, ix.ctr, false, true, {}, false, false, ix.include});
        m.wcat().indexes.emplace(rel_key(ix.schema, ix.name), std::move(ix));
    }
    version_++;
    return {};
}

Expected<void> Storage::truncate(Table& t)
{
    if (t.part_spec) {
        // P1e: its leaves'.
        LOGOS_TRY(auto tree, partition_tree(*this, t.oid));
        if (!tree) return {};
        auto sp = tree->spans.find(t.oid);
        if (sp == tree->spans.end()) return {};
        for (uint32_t i = sp->second.first; i < sp->second.second; i++) {
            auto r = tree->rels.find(tree->leaves[i]);
            if (r == tree->rels.end()) continue;
            if (auto leaf = table(r->second.key)) { LOGOS_TRY_VOID(truncate(*leaf)); }
        }
        return {};
    }
    auto& m = *impl_;
    LOGOS_TRY_VOID(m.write_on(temp_id(t.oid)));
    std::vector<uint64_t> ixs;
    for (const auto& u: t.uniques) {
        if (u.ctr && u.ctr != t.ctr) ixs.push_back(u.ctr);
    }
    for (const auto& [name, ix]: m.cat().indexes) {
        if (ix.table == rel_key(t.schema, t.name) && ix.ctr && std::find(ixs.begin(), ixs.end(), ix.ctr) == ixs.end()) {
            ixs.push_back(ix.ctr);
        }
    }
    if (const uint64_t large = m.large_of(t)) {
        LOGOS_TRY(auto* l, m.heap(large));
        LOGOS_TRY_VOID(catch_as_error([&]{ l->remove(1, l->next_rid()); }));
    }
    if (t.cluster >= 0) {
        LOGOS_TRY(auto* c, m.clustered(t.ctr));
        LOGOS_TRY_VOID(catch_as_error([&]{ c->remove_keys(0, c->size()); }));
        t.size_hint = 1;
    }
    else {
        // The rows removed, the heap kept: its RIDs are not given again (T2).
        LOGOS_TRY(auto* h, m.heap(t.ctr));
        LOGOS_TRY_VOID(catch_as_error([&]{ h->remove(1, h->next_rid()); }));
    }
    for (uint64_t c: ixs) {
        m.index_ctrs.erase(c);
        LOGOS_TRY_VOID(catch_as_error([&]{
            m.wsnp_of(c)->drop_ctr(ctr_id(c));
            memoria::create(m.wsnp_of(c), IndexCtr(), ctr_id(c));
        }));
    }
    version_++;
    return {};
}

Expected<void> Storage::create_index(Index ix)
{
    auto& m = *impl_;
    const bool tmp = [&] {
        auto it = m.cat().tables.find(ix.table);
        return it != m.cat().tables.end() && temp_id(it->second->oid);
    }();
    LOGOS_TRY_VOID(m.write_on(tmp));
    auto t = m.wtable(ix.table);   // its unique keys change: the draft's own
    if (!t->part_spec && indexable(*t, ix.cols)) {   // (P1e: a partitioned table's: its leaves')
        // The container, filled from the rows there.
        ix.ctr = m.new_ctr(tmp);
        LOGOS_TRY_VOID(catch_as_error([&]{ memoria::create(m.wsnp_of(ix.ctr), IndexCtr(), ctr_id(ix.ctr)); }));
        // The rows read first: the scan does not run under writes. Their keys
        // sorted, one batch (C7).
        LOGOS_TRY(auto rows, read(*t));
        LOGOS_TRY_VOID(m.index_fill(ix, *t, rows));
    }
    ix.schema = t->schema;
    ObjDoc o{.kind = "index", .name = ix.name, .schema = ix.schema, .tablespace = DefaultTablespaceOid,
             .refs = {ix.schema, DefaultTablespaceOid, t->oid}, .containers = {ix.ctr}, .sql = ix.sql};
    o.ixparent = ix.parent;   // P1c2a
    o.ixinvalid = !ix.valid;
    LOGOS_TRY(ix.oid, m.add_object(o));
    if (ix.unique && !ix.derived()) {
        t->uniques.push_back(UniqueKey{ix.name, ix.cols, ix.ctr, false, true, {}, false, false, ix.include});
    }
    m.wcat().indexes.emplace(rel_key(ix.schema, ix.name), std::move(ix));
    version_++;
    return {};
}

Expected<void> Storage::set_key_tree(std::string_view table, std::string_view name, std::string parent, bool made_inh, bool invalid)
{
    auto& m = *impl_;
    auto t = m.wtable(table);
    if (!t) return make_error(ErrorCode::NOT_FOUND, "no table {}", table);
    auto it = std::ranges::find_if(t->uniques, [&](const UniqueKey& u) { return !u.index && u.name == name; });
    if (it == t->uniques.end()) return make_error(ErrorCode::NOT_FOUND, "no key {} of {}", name, table);
    if (it->parent == parent && it->made_inh == made_inh && it->invalid == invalid) return {};
    LOGOS_TRY_VOID(m.write_on(temp_id(t->oid)));
    it->parent = std::move(parent);
    it->made_inh = made_inh;
    it->invalid = invalid;
    LOGOS_TRY(auto o, m.object(t->oid));
    o.keytree = keytree_text(*t);
    o.pkeys = t->partition();
    LOGOS_TRY(auto b, Impl::encode(o));
    LOGOS_TRY_VOID(m.obj_update(t->oid, b));
    version_++;
    return {};
}

Expected<void> Storage::set_index_tree(std::string_view key, uint64_t parent, bool valid)
{
    auto& m = *impl_;
    auto it = m.wcat().indexes.find(key);
    if (it == m.wcat().indexes.end()) return make_error(ErrorCode::NOT_FOUND, "no index {}", key);
    auto& ix = it->second;
    if (ix.parent == parent && ix.valid == valid) return {};
    LOGOS_TRY_VOID(m.write_on(temp_id(ix.oid)));
    LOGOS_TRY(auto io, m.object(ix.oid));
    io.ixparent = parent;
    io.ixinvalid = !valid;
    LOGOS_TRY(auto ib, Impl::encode(io));
    LOGOS_TRY_VOID(m.obj_update(ix.oid, ib));
    ix.parent = parent;
    ix.valid = valid;
    version_++;
    return {};
}

Expected<void> Storage::drop_index(std::string_view name)
{
    auto& m = *impl_;
    auto it = m.wcat().indexes.find(name);
    LOGOS_TRY_VOID(m.write_on(temp_id(it->second.oid)));
    if (it->second.unique) {
        auto& u = m.wtable(it->second.table)->uniques;
        std::erase_if(u, [&](const UniqueKey& k) { return k.name == it->second.name; });
    }
    if (it->second.ctr) {
        const uint64_t ic = it->second.ctr;
        m.index_ctrs.erase(ic);
        LOGOS_TRY_VOID(catch_as_error([&]{ m.wsnp_of(ic)->drop_ctr(ctr_id(ic)); }));
    }
    LOGOS_TRY_VOID(m.remove_object(it->second.oid));
    m.wcat().indexes.erase(it);
    version_++;
    return {};
}

Expected<void> Storage::create_fkey(std::string_view key, ForeignKey fk)
{
    auto& m = *impl_;
    auto it = m.cat().tables.find(key);
    if (it == m.cat().tables.end()) return make_error(ErrorCode::NOT_FOUND, "no table {}", key);
    const bool tmp = temp_id(it->second->oid);
    LOGOS_TRY_VOID(m.write_on(tmp));
    auto t = m.wtable(key);
    ObjDoc o{.kind = "fkey", .name = std::format("{}:{}", t->oid, fk.name), .schema = t->schema,
             .tablespace = DefaultTablespaceOid, .refs = {t->schema, t->oid, fk.parent}, .sql = fk.sql};
    o.fk = Impl::fk_ints(fk);
    o.fkparent = fk.parent_fk;   // P1c4
    o.fkparts = fkparts_text(fk);
    LOGOS_TRY(fk.oid, m.add_object(o));
    t->fkeys.push_back(std::move(fk));
    version_++;
    return {};
}

Expected<void> Storage::set_fkey_links(std::string_view key, std::string_view name, std::string parent_fk,
                                       std::vector<std::pair<uint64_t, std::string>> ref_parts)
{
    auto& m = *impl_;
    auto it = m.cat().tables.find(key);
    if (it == m.cat().tables.end()) return make_error(ErrorCode::NOT_FOUND, "no table {}", key);
    LOGOS_TRY_VOID(m.write_on(temp_id(it->second->oid)));
    auto t = m.wtable(key);
    auto f = std::ranges::find(t->fkeys, name, &ForeignKey::name);
    if (f == t->fkeys.end()) return make_error(ErrorCode::NOT_FOUND, "no foreign key {} of {}", name, key);
    if (f->parent_fk == parent_fk && f->ref_parts == ref_parts) return {};
    f->parent_fk = std::move(parent_fk);
    f->ref_parts = std::move(ref_parts);
    LOGOS_TRY(auto o, m.object(f->oid));
    o.fkparent = f->parent_fk;
    o.fkparts = fkparts_text(*f);
    LOGOS_TRY(auto b, Impl::encode(o));
    LOGOS_TRY_VOID(m.obj_update(f->oid, b));
    version_++;
    return {};
}

// The relation's OID before it is written (its write_on's).
static std::optional<uint64_t> relation_rid(const auto& cat, std::string_view key)
{
    if (auto it = cat.tables.find(key); it != cat.tables.end()) return it->second->oid;
    if (auto it = cat.views.find(key); it != cat.views.end()) return it->second.oid;
    return std::nullopt;
}

Expected<void> Storage::create_trigger(std::string_view key, Trigger tr, std::string sql)
{
    auto& m = *impl_;
    const auto rid = relation_rid(m.cat(), key);
    if (!rid) return make_error(ErrorCode::NOT_FOUND, "no relation {}", key);
    LOGOS_TRY_VOID(m.write_on(temp_id(*rid)));
    uint64_t schema = 0, rel = 0;
    auto* trs = m.wtriggers(key, schema, rel);
    LOGOS_TRY(tr.oid, m.add_object(m.trigger_doc(schema, rel, tr, std::move(sql))));
    auto at = std::ranges::lower_bound(*trs, tr.name, {}, &Trigger::name);
    trs->insert(at, std::move(tr));
    version_++;
    return {};
}

Expected<void> Storage::drop_trigger(std::string_view key, std::string_view name)
{
    auto& m = *impl_;
    const auto rid = relation_rid(m.cat(), key);
    if (!rid) return make_error(ErrorCode::NOT_FOUND, "no relation {}", key);
    LOGOS_TRY_VOID(m.write_on(temp_id(*rid)));
    uint64_t schema = 0, rel = 0;
    auto* trs = m.wtriggers(key, schema, rel);
    auto f = std::ranges::find(*trs, name, &Trigger::name);
    if (f == trs->end()) return make_error(ErrorCode::NOT_FOUND, "no trigger {} of {}", name, key);
    LOGOS_TRY_VOID(m.remove_object(f->oid));
    trs->erase(f);
    version_++;
    return {};
}

Expected<void> Storage::replace_trigger(std::string_view key, std::string_view name, Trigger tr, std::string sql)
{
    auto& m = *impl_;
    const auto rid = relation_rid(m.cat(), key);
    if (!rid) return make_error(ErrorCode::NOT_FOUND, "no relation {}", key);
    LOGOS_TRY_VOID(m.write_on(temp_id(*rid)));
    uint64_t schema = 0, rel = 0;
    auto* trs = m.wtriggers(key, schema, rel);
    auto f = std::ranges::find(*trs, name, &Trigger::name);
    if (f == trs->end()) return make_error(ErrorCode::NOT_FOUND, "no trigger {} of {}", name, key);
    ObjDoc o = m.trigger_doc(schema, rel, tr, std::move(sql));
    o.pg_oid = pg_oid(f->oid);
    LOGOS_TRY_VOID(m.remove_object(f->oid));
    trs->erase(f);
    LOGOS_TRY(tr.oid, m.add_object(o));
    auto at = std::ranges::lower_bound(*trs, tr.name, {}, &Trigger::name);
    trs->insert(at, std::move(tr));
    version_++;
    return {};
}

// G16: a table's policies.
Expected<void> Storage::create_policy(std::string_view key, Policy pol, std::string sql)
{
    auto& m = *impl_;
    auto it = m.cat().tables.find(key);
    if (it == m.cat().tables.end()) return make_error(ErrorCode::NOT_FOUND, "no table {}", key);
    LOGOS_TRY_VOID(m.write_on(temp_id(it->second->oid)));
    auto t = m.wtable(key);
    LOGOS_TRY(pol.oid, m.add_object(m.policy_doc(t->schema, t->oid, pol, std::move(sql))));
    auto at = std::ranges::lower_bound(t->policies, pol.name, {}, &Policy::name);
    t->policies.insert(at, std::move(pol));
    version_++;
    return {};
}

Expected<void> Storage::drop_policy(std::string_view key, std::string_view name)
{
    auto& m = *impl_;
    auto it = m.cat().tables.find(key);
    if (it == m.cat().tables.end()) return make_error(ErrorCode::NOT_FOUND, "no table {}", key);
    LOGOS_TRY_VOID(m.write_on(temp_id(it->second->oid)));
    auto t = m.wtable(key);
    auto f = std::ranges::find(t->policies, name, &Policy::name);
    if (f == t->policies.end()) return make_error(ErrorCode::NOT_FOUND, "no policy {} of {}", name, key);
    LOGOS_TRY_VOID(m.remove_object(f->oid));
    t->policies.erase(f);
    version_++;
    return {};
}

Expected<void> Storage::replace_policy(std::string_view key, std::string_view name, Policy pol, std::string sql)
{
    auto& m = *impl_;
    auto it = m.cat().tables.find(key);
    if (it == m.cat().tables.end()) return make_error(ErrorCode::NOT_FOUND, "no table {}", key);
    LOGOS_TRY_VOID(m.write_on(temp_id(it->second->oid)));
    auto t = m.wtable(key);
    auto f = std::ranges::find(t->policies, name, &Policy::name);
    if (f == t->policies.end()) return make_error(ErrorCode::NOT_FOUND, "no policy {} of {}", name, key);
    ObjDoc o = m.policy_doc(t->schema, t->oid, pol, std::move(sql));
    o.pg_oid = pg_oid(f->oid);
    LOGOS_TRY_VOID(m.remove_object(f->oid));
    t->policies.erase(f);
    LOGOS_TRY(pol.oid, m.add_object(o));
    auto at = std::ranges::lower_bound(t->policies, pol.name, {}, &Policy::name);
    t->policies.insert(at, std::move(pol));
    version_++;
    return {};
}

std::vector<std::pair<std::shared_ptr<const Table>, const ForeignKey*>> Storage::referencing(uint64_t parent) const
{
    std::vector<std::pair<std::shared_ptr<const Table>, const ForeignKey*>> r;
    for (const auto& [k, t]: impl_->cat().tables) {
        for (const auto& fk: t->fkeys) {
            // P1c4a: a partition's clone acts as its parent's (PostgreSQL's
            // action triggers are the top constraint's only).
            if (fk.parent == parent && fk.parent_fk.empty()) r.emplace_back(t, &fk);
        }
    }
    return r;
}

Expected<void> Storage::drop_fkey(std::string_view key, std::string_view name)
{
    auto& m = *impl_;
    auto it = m.cat().tables.find(key);
    if (it == m.cat().tables.end()) return make_error(ErrorCode::NOT_FOUND, "no table {}", key);
    LOGOS_TRY_VOID(m.write_on(temp_id(it->second->oid)));
    auto t = m.wtable(key);
    auto f = std::ranges::find(t->fkeys, name, &ForeignKey::name);
    if (f == t->fkeys.end()) return make_error(ErrorCode::NOT_FOUND, "no foreign key {} of {}", name, key);
    LOGOS_TRY_VOID(m.remove_object(f->oid));
    t->fkeys.erase(f);
    version_++;
    return {};
}

Expected<std::vector<std::pair<std::string, uint64_t>>> Storage::dependents(std::string_view name) const
{
    auto& m = *impl_;
    std::vector<std::pair<std::string, uint64_t>> r;
    uint64_t oid = 0;
    if (auto t = m.cat().tables.find(name); t != m.cat().tables.end()) oid = t->second->oid;
    else if (auto v = m.cat().views.find(name); v != m.cat().views.end()) oid = v->second.oid;
    if (!oid) {
        return r;
    }
    const Value key = Value::of_int(TypeId::int8, int64_t(oid));
    std::vector<int64_t> refs;
    if (!temp_id(oid)) {
        LOGOS_TRY(refs, m.ids(*m.depends, std::span<const Value>(&key, 1)));
    }
    // The session's temporary views may read it (SS-2: their entries are the session store's).
    if (m.ts()) {
        LOGOS_TRY(auto oc, m.objs(TempBase));
        LOGOS_TRY(auto more, m.ids(*oc.depends, std::span<const Value>(&key, 1)));
        refs.insert(refs.end(), more.begin(), more.end());
    }
    for (int64_t ref: refs) {
        for (const auto& [n, v]: m.cat().views) {
            if (v.oid == uint64_t(ref)) r.emplace_back(n, v.oid);
        }
        for (const auto& [n, t]: m.cat().tables) {   // G11: materialized views
            if (t->oid == uint64_t(ref) && t->matview()) r.emplace_back(n, t->oid);
        }
    }
    return r;
}

namespace {

// The table references of a query that name relations (not CTEs, not functions).
void table_refs_of(const ast::Query& q, std::vector<const ast::TableRef*>& out, std::vector<std::string>& ctes);

void table_refs_of_expr(const ast::Expr& e, std::vector<const ast::TableRef*>& out, std::vector<std::string>& ctes)
{
    if (e.query) table_refs_of(*e.query, out, ctes);
    for (const auto& a: e.args) {
        if (a) table_refs_of_expr(*a, out, ctes);
    }
    if (e.else_) table_refs_of_expr(*e.else_, out, ctes);
    // A window's, an aggregate's FILTER and ORDER BY (Q-R37: their subqueries
    // were no dependencies, a renamed table's view read another of its name).
    if (e.over) {
        for (const auto& x: e.over->partition) {
            if (x) table_refs_of_expr(*x, out, ctes);
        }
        for (const auto& o: e.over->order) {
            if (o.expr) table_refs_of_expr(*o.expr, out, ctes);
        }
        for (const auto* b: {&e.over->start, &e.over->end}) {
            if (b->n) table_refs_of_expr(*b->n, out, ctes);
        }
    }
    if (e.filter) table_refs_of_expr(*e.filter, out, ctes);
    for (const auto& o: e.agg_order) {
        if (o.expr) table_refs_of_expr(*o.expr, out, ctes);
    }
}

void table_refs_of_ref(const ast::TableRef& t, std::vector<const ast::TableRef*>& out, std::vector<std::string>& ctes)
{
    if (t.kind == ast::TableRef::K::table) out.push_back(&t);
    if (t.query) table_refs_of(*t.query, out, ctes);
    if (t.left) table_refs_of_ref(*t.left, out, ctes);
    if (t.right) table_refs_of_ref(*t.right, out, ctes);
    if (t.on) table_refs_of_expr(*t.on, out, ctes);
    for (const auto& a: t.args) {   // a function's arguments (Q-R37)
        if (a) table_refs_of_expr(*a, out, ctes);
    }
    if (t.jtable) {
        for (const auto* x: {t.jtable->context.get(), t.jtable->path.get()}) {
            if (x) table_refs_of_expr(*x, out, ctes);
        }
        for (const auto& x: t.jtable->passing) {
            if (x) table_refs_of_expr(*x, out, ctes);
        }
    }
}

void table_refs_of(const ast::Query& q, std::vector<const ast::TableRef*>& out, std::vector<std::string>& ctes)
{
    if (q.left) table_refs_of(*q.left, out, ctes);
    if (q.right) table_refs_of(*q.right, out, ctes);
    for (const auto& c: q.with) {
        ctes.push_back(c.name);
        table_refs_of(*c.query, out, ctes);
    }
    for (const auto& row: q.values) {
        for (const auto& e: row) table_refs_of_expr(*e, out, ctes);
    }
    for (const auto& it: q.items) {
        if (it.expr) table_refs_of_expr(*it.expr, out, ctes);
    }
    for (const auto& t: q.from) table_refs_of_ref(*t, out, ctes);
    for (const auto* e: {q.where.get(), q.having.get()}) {
        if (e) table_refs_of_expr(*e, out, ctes);
    }
    for (const auto& g: q.group) table_refs_of_expr(*g, out, ctes);
    // DISTINCT ON, ORDER BY, LIMIT, OFFSET (Q-R37: not dependencies).
    for (const auto& d: q.distinct_on) {
        if (d) table_refs_of_expr(*d, out, ctes);
    }
    for (const auto& o: q.order) {
        if (o.expr) table_refs_of_expr(*o.expr, out, ctes);
    }
    for (const auto* e: {q.limit.get(), q.offset.get()}) {
        if (e) table_refs_of_expr(*e, out, ctes);
    }
}

std::string quote_ident(std::string_view name)
{
    std::string r = "\"";
    for (char c: name) {
        if (c == '"') r += '"';
        r += c;
    }
    return r + "\"";
}

// A view's SQL with its relation references rewritten: `fn(ref)` gives the
// text of a reference (the whole of its qualified name), or nothing to keep it.
template <typename Fn>
Expected<std::string> rewrite_view_refs(const std::string& sql, Fn&& fn)
{
    LOGOS_TRY(auto stmts, parse_sql(sql));
    if (stmts.size() != 1 || !stmts[0]->query) {
        return make_error(ErrorCode::CORRUPT_DATA, "a view's SQL is not one CREATE VIEW: {}", sql);
    }
    const auto& st = *stmts[0];
    std::vector<const ast::TableRef*> refs;
    std::vector<std::string> ctes;
    table_refs_of(*st.query, refs, ctes);
    std::vector<std::tuple<size_t, size_t, std::string>> at;
    for (const auto* r: refs) {
        if (r->schema.empty() && std::find(ctes.begin(), ctes.end(), r->name) != ctes.end()) {
            continue;   // a CTE's name there
        }
        if (auto text = fn(*r)) {
            at.emplace_back(size_t(r->pos - st.pos), size_t(r->name_end - r->pos), std::move(*text));
        }
    }
    std::ranges::sort(at);
    std::string out = sql;
    for (size_t i = at.size(); i-- > 0;) {
        out.replace(std::get<0>(at[i]), std::get<1>(at[i]), std::get<2>(at[i]));
    }
    return out;
}

}

std::vector<std::pair<std::string, std::string>> query_relations(const ast::Query& q)
{
    std::vector<const ast::TableRef*> refs;
    std::vector<std::string> ctes;
    table_refs_of(q, refs, ctes);
    std::vector<std::pair<std::string, std::string>> r;
    for (const auto* t: refs) {
        if (t->schema.empty() && std::find(ctes.begin(), ctes.end(), t->name) != ctes.end()) continue;
        r.emplace_back(t->schema, t->name);
    }
    return r;
}

std::string rel_key(uint64_t schema, std::string_view name)
{
    return std::format("{}/{}", schema, name);
}

uint64_t key_schema(std::string_view key) noexcept
{
    uint64_t r = 0;
    for (char c: key) {
        if (c < '0' || c > '9') break;
        r = r * 10 + uint64_t(c - '0');
    }
    return r;
}

uint32_t Storage::pg_oid(uint64_t rid) const
{
    auto it = impl_->cat().pg_of.find(rid);
    return it == impl_->cat().pg_of.end() ? 0 : it->second;
}

std::optional<uint64_t> Storage::rid_of_pg_oid(uint32_t oid) const
{
    auto it = impl_->cat().rid_of.find(oid);
    if (it == impl_->cat().rid_of.end()) return std::nullopt;
    return it->second;
}

uint32_t Storage::key_pg_oid(uint64_t rel, char kind, std::string_view name) const
{
    auto& m = *impl_;
    const auto key = std::make_tuple(rel, kind, std::string(name));
    if (auto it = m.cat().key_oids.find(key); it != m.cat().key_oids.end()) return it->second;
    {
        std::lock_guard lock(m.key_mutex);
        auto it = m.key_oids.find(key);
        if (it != m.key_oids.end()) return it->second;
    }
    // A relation whose keys have no OIDs yet (a store made before S-R1, until
    // its first DDL commit): one of the process's, from the top of the space
    // down, the catalog not touched (S-R11: a read changed the session's
    // catalog, copied whole, and a later commit published it).
    std::lock_guard lock(m.key_mutex);
    if (auto it = m.key_oids.find(key); it != m.key_oids.end()) return it->second;
    const auto& c = m.cat();
    while (m.sh->fallback_next >= FirstNormalOid) {
        const uint32_t o = m.sh->fallback_next--;
        if (c.rid_of.contains(o) || c.key_oid_set.contains(o) || m.key_of.contains(o)) continue;
        m.key_oids.emplace(key, o);
        m.key_of.emplace(o, 0);
        return o;
    }
    return 0;   // every OID in use
}

std::optional<uint64_t> Storage::schema_oid(std::string_view name) const
{
    if (name == "pg_temp") {
        if (!impl_->temp || impl_->temp->name.empty()) return std::nullopt;
        name = impl_->temp->name;
    }
    auto it = impl_->cat().schemas.find(name);
    if (it == impl_->cat().schemas.end()) return std::nullopt;
    return it->second;
}

std::string Storage::schema_name(uint64_t oid) const
{
    for (const auto& [n, o]: impl_->cat().schemas) {
        if (o == oid) return n;
    }
    return {};
}

std::string Storage::resolve(std::string_view schema, std::string_view name) const
{
    auto& m = *impl_;
    if (!schema.empty()) {
        auto oid = schema_oid(schema);
        if (!oid || other_temp(schema)) return {};
        auto key = rel_key(*oid, name);
        return m.relation_exists(key) ? key : std::string{};
    }
    for (uint64_t oid: m.path_oids()) {
        auto key = rel_key(oid, name);
        if (m.relation_exists(key)) return key;
    }
    return {};
}

std::vector<uint64_t> Storage::search_schema_oids() const
{
    return impl_->path_oids();
}

std::vector<uint64_t> Storage::function_schema_oids() const
{
    auto r = impl_->path_oids();
    if (impl_->temp && !impl_->temp->name.empty()) {
        if (auto it = impl_->cat().schemas.find(impl_->temp->name); it != impl_->cat().schemas.end()) std::erase(r, it->second);
    }
    return r;
}

std::string Storage::shown(std::string_view schema, std::string_view name)
{
    return schema.empty() ? std::string(name) : std::format("{}.{}", schema, name);
}

Expected<uint64_t> Storage::creation_schema(std::string_view schema) const
{
    if (!schema.empty()) {
        auto oid = schema_oid(schema);
        if (!oid) return sql_error("3F000", std::format("schema \"{}\" does not exist", schema));
        return *oid;
    }
    for (const auto& p: impl_->path) {
        if (auto oid = schema_oid(p == "$user" ? impl_->user() : p)) return *oid;
    }
    return sql_error("3F000", "no schema has been selected to create in");
}

Expected<void> Storage::create_schema(std::string_view name)
{
    auto& m = *impl_;
    // The session's temporary schema is the session store's (SS-2).
    const bool tmp = m.temp && name == m.temp->name;
    LOGOS_TRY_VOID(m.write_on(tmp));
    LOGOS_TRY(auto oid, m.add_object(ObjDoc{.kind = "schema", .name = std::string(name), .refs = {DatabaseOid}}, tmp));
    m.wcat().schemas.emplace(std::string(name), oid);
    version_++;
    return {};
}

Expected<void> Storage::drop_schema(std::string_view name)
{
    auto& m = *impl_;
    auto it = m.wcat().schemas.find(name);
    LOGOS_TRY_VOID(m.write_on(temp_id(it->second)));
    LOGOS_TRY_VOID(m.remove_object(it->second));
    m.wcat().schemas.erase(it);
    version_++;
    return {};
}

Expected<int64_t> Storage::row_count(const Table& t)
{
    auto& m = *impl_;
    if (t.part_spec) {
        LOGOS_TRY(auto tree, partition_tree(*this, t.oid));
        if (!tree) return int64_t{0};
        auto sp = tree->spans.find(t.oid);
        if (sp == tree->spans.end()) return int64_t{0};
        int64_t n = 0;
        for (uint32_t i = sp->second.first; i < sp->second.second; i++) {
            auto r = tree->rels.find(tree->leaves[i]);
            if (r == tree->rels.end() || !r->second.table) continue;
            LOGOS_TRY(int64_t k, row_count(*r->second.table));
            n += k;
        }
        return n;
    }
    if (t.cluster >= 0) {
        LOGOS_TRY(auto* c, m.clustered(t.ctr));
        return catch_as_error([&]{ return int64_t(c->size()); });
    }
    LOGOS_TRY(auto* h, m.heap(t.ctr));
    return catch_as_error([&]{ return int64_t(h->size()); });
}

Expected<int64_t> Storage::relation_size(std::string_view key, RelPart part)
{
    auto& m = *impl_;
    std::vector<uint64_t> heap, ixs;
    if (auto t = m.cat().tables.find(key); t != m.cat().tables.end()) {
        if (part == RelPart::large_count) {
            // The large values the table has (T6): none without its large-value table.
            if (!t->second->large) return int64_t{0};
            LOGOS_TRY(auto* h, m.heap(t->second->large));
            return catch_as_error([&]{ return int64_t(h->size()); });
        }
        heap.push_back(t->second->ctr);
        if (t->second->large && part != RelPart::heap) heap.push_back(t->second->large);
        for (const auto& e: m.index_cols(*t->second)) ixs.push_back(e.first);
    }
    else if (auto i = m.cat().indexes.find(key); i != m.cat().indexes.end()) {
        if (i->second.ctr) heap.push_back(i->second.ctr);
    }
    std::vector<uint64_t> ctrs;
    if (part != RelPart::indexes) ctrs.insert(ctrs.end(), heap.begin(), heap.end());
    if (part == RelPart::indexes || part == RelPart::total) ctrs.insert(ctrs.end(), ixs.begin(), ixs.end());
    int64_t bytes = 0;
    for (uint64_t c: ctrs) {
        LOGOS_TRY_VOID(catch_as_error([&]{
            auto cur = m.inspect_blocks(ctr_id(c), temp_id(c));
            InspectBlockInfo<P> blk;
            while (cur->next(blk)) bytes += int64_t(blk.size);
        }));
    }
    return bytes;
}

std::vector<std::string> Storage::relations_in(uint64_t schema) const
{
    std::vector<std::string> r;
    for (const auto& [k, t]: impl_->cat().tables) {
        if (t->schema == schema) r.push_back(k);
    }
    for (const auto& [k, v]: impl_->cat().views) {
        if (v.schema == schema) r.push_back(k);
    }
    for (const auto& [k, q]: impl_->cat().sequences) {
        if (q->schema == schema) r.push_back(k);
    }
    return r;
}

const std::vector<std::string>& Storage::search_path() const noexcept
{
    return impl_->path;
}

void Storage::set_settings_source(const std::map<std::string, std::string>* settings) noexcept
{
    impl_->settings = settings;
}

void Storage::set_search_path(std::vector<std::string> path)
{
    impl_->path = std::move(path);
    set_public_on_search_path(std::ranges::contains(impl_->path, std::string("public")));
    rebind();
}

void Storage::rebind() noexcept
{
    // A commit after it publishes no catalog version: the others' writes
    // failed with 40001 at each new session (its user set at the startup)
    // under P3.2's load.
    auto& m = *impl_;
    const bool clean = version_ == m.committed_version;
    version_++;
    if (clean) m.committed_version = version_;
}

const std::shared_ptr<TempSchema>& Storage::temp() const noexcept
{
    return impl_->temp;
}

void Storage::set_temp(std::shared_ptr<TempSchema> t)
{
    auto& m = *impl_;
    if (t == m.temp) return;
    // The session store's snapshots let go, its catalog part taken off
    // (SS-2); outside a transaction (a server's sessions swap between them).
    if (!explicit_) {
        if (m.open()) m.drop_branch();
        m.tdrop(true);
    }
    m.temp = std::move(t);
    const bool clean = version_ == m.committed_version;
    if (!explicit_ && !m.draft_) m.restore_committed();
    version_++;
    if (clean) m.committed_version = version_;
}

bool Storage::temporary(std::string_view key) const
{
    const auto& c = impl_->cat();
    if (auto t = c.tables.find(key); t != c.tables.end()) return temp_id(t->second->oid);
    if (auto v = c.views.find(key); v != c.views.end()) return temp_id(v->second.oid);
    if (auto i = c.indexes.find(key); i != c.indexes.end()) return temp_id(i->second.oid);
    if (auto q = c.sequences.find(key); q != c.sequences.end()) return temp_id(q->second->oid);
    return false;
}

bool Storage::other_temp(std::string_view schema) const noexcept
{
    if (!is_temp_schema(schema)) return false;
    return !impl_->temp || impl_->temp->name != schema;
}

Expected<std::optional<std::pair<std::string, std::string>>> Storage::temp_relation_read(const std::string& sql) const
{
    auto& m = *impl_;
    std::optional<std::pair<std::string, std::string>> r;
    if (!m.temp || m.temp->name.empty()) return r;
    const auto tmp = schema_oid(m.temp->name);
    if (!tmp) return r;
    LOGOS_TRY(auto out, rewrite_view_refs(sql, [&](const ast::TableRef& t) -> std::optional<std::string> {
        const auto key = resolve(t.schema, t.name);
        if (!r && !key.empty() && key_schema(key) == *tmp) r.emplace(m.cat().views.contains(key) ? "view" : "table", t.name);
        return std::nullopt;
    }));
    (void)out;
    return r;
}

Expected<uint64_t> Storage::temp_creation_schema()
{
    auto& m = *impl_;
    if (!m.temp) m.temp = std::make_shared<TempSchema>();
    if (!m.temp->name.empty()) {
        if (auto it = m.cat().schemas.find(m.temp->name); it != m.cat().schemas.end()) return it->second;
    }
    else {
        // A number no schema has (one a dead process left is dropped at the open).
        do {
            m.temp->name = std::format("pg_temp_{}", m.next_temp++);
        } while (m.cat().schemas.contains(m.temp->name));
    }
    LOGOS_TRY_VOID(create_schema(m.temp->name));
    return m.cat().schemas.find(m.temp->name)->second;
}

Expected<void> Storage::rename(std::string_view key, std::string_view to)
{
    auto& m = *impl_;
    uint64_t oid = 0, schema = 0;
    if (auto t = m.wcat().tables.find(key); t != m.wcat().tables.end()) oid = t->second->oid, schema = t->second->schema;
    else if (auto v = m.wcat().views.find(key); v != m.wcat().views.end()) oid = v->second.oid, schema = v->second.schema;
    else if (auto i = m.wcat().indexes.find(key); i != m.wcat().indexes.end()) oid = i->second.oid, schema = i->second.schema;
    else if (auto q = m.wcat().sequences.find(key); q != m.wcat().sequences.end()) oid = q->second->oid, schema = q->second->schema;
    if (!oid) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "no relation {}", key);
    }
    LOGOS_TRY_VOID(m.write_on(temp_id(oid)));
    const std::string from_key(key);
    const std::string dest(to);
    const std::string dest_key = rel_key(schema, dest);
    const std::string schema_text = schema_name(schema);
    LOGOS_TRY(auto readers, dependents(from_key));

    // Its document and its name.
    LOGOS_TRY(auto o, m.object(oid));
    const std::string from = o.name;
    LOGOS_TRY(auto oc, m.objs(oid));
    LOGOS_TRY(auto old_key, Impl::key(name_key(o.schema, Impl::name_class(o.kind), o.name)));
    LOGOS_TRY_VOID(catch_as_error([&]{ oc.names->remove_key(old_key.view()); }));
    o.name = dest;
    LOGOS_TRY(auto nd, m.name_doc(oid, o.kind));
    LOGOS_TRY(auto new_key, Impl::key(name_key(o.schema, Impl::name_class(o.kind), o.name)));
    LOGOS_TRY(auto r, writ_upsert(*oc.names, new_key.view(), nd));
    (void)r;
    LOGOS_TRY(auto bytes, Impl::encode(o));
    LOGOS_TRY_VOID(m.obj_update(oid, bytes));

    // The engine's catalog.
    if (auto t = m.wcat().tables.find(from_key); t != m.wcat().tables.end()) {
        auto tp = std::make_shared<Table>(*t->second);   // the version's is not changed
        m.wcat().tables.erase(t);
        tp->name = dest;
        m.wcat().tables.emplace(dest_key, tp);
        for (auto& [n, ix]: m.wcat().indexes) {
            if (ix.table == from_key) ix.table = dest_key;
        }
    }
    else if (auto v = m.wcat().views.find(from_key); v != m.wcat().views.end()) {
        auto node = m.wcat().views.extract(v);
        node.key() = dest_key;
        node.mapped().name = dest;
        m.wcat().views.insert(std::move(node));
    }
    else if (auto q = m.wcat().sequences.find(from_key); q != m.wcat().sequences.end()) {
        auto qp = std::make_shared<Sequence>(*q->second);
        m.wcat().sequences.erase(q);
        qp->name = dest;
        // Its defaults read the new name (PostgreSQL's by OID).
        for (const auto& [toid, attnum]: qp->defaults) m.seq_default_set(*qp, toid, attnum);
        m.wcat().sequences.emplace(dest_key, std::move(qp));
    }
    else if (auto i = m.wcat().indexes.find(from_key); i != m.wcat().indexes.end()) {
        auto node = m.wcat().indexes.extract(i);
        node.key() = dest_key;
        node.mapped().name = dest;
        if (node.mapped().unique) {
            for (auto& u: m.wtable(node.mapped().table)->uniques) {
                if (u.name == from) u.name = dest;
            }
        }
        m.wcat().indexes.insert(std::move(node));
    }

    // The views that read it: their SQL, its references qualified (create_view),
    // reads the new name, the old one the alias of a reference without one.
    for (const auto& [vkey, voi]: readers) {
        auto renamed = [&](const ast::TableRef& r) -> std::optional<std::string> {
            if (r.schema != schema_text || r.name != from) return std::nullopt;
            return quote_ident(schema_text) + "." + quote_ident(dest) + (r.alias.empty() ? " " + quote_ident(from) : std::string());
        };
        if (auto mt = m.wcat().tables.find(vkey); mt != m.wcat().tables.end()) {   // G11: a materialized view
            LOGOS_TRY(auto sql, rewrite_view_refs(mt->second->mv_sql, renamed));
            LOGOS_TRY_VOID(m.write_on(temp_id(voi)));
            LOGOS_TRY(auto mo, m.object(voi));
            mo.mvquery = sql;
            LOGOS_TRY(auto mb, Impl::encode(mo));
            LOGOS_TRY_VOID(m.obj_update(voi, mb));
            LOGOS_TRY(auto stmts, parse_sql(sql));
            auto nt = std::make_shared<Table>(*mt->second);
            nt->mv_sql = sql;
            nt->mv_query = stmts[0]->query;
            mt->second = std::move(nt);
            continue;
        }
        auto& v = m.wcat().views.at(vkey);
        LOGOS_TRY(auto sql, rewrite_view_refs(v.sql, renamed));
        LOGOS_TRY_VOID(m.write_on(temp_id(v.oid)));
        LOGOS_TRY(auto vo, m.object(v.oid));
        vo.sql = sql;
        LOGOS_TRY(auto vb, Impl::encode(vo));
        LOGOS_TRY_VOID(m.obj_update(v.oid, vb));
        LOGOS_TRY(auto stmts, parse_sql(sql));
        v.sql = sql;
        v.query = stmts[0]->query;
    }
    version_++;
    return {};
}

Expected<void> Storage::create_view(View v)
{
    auto& m = *impl_;
    LOGOS_TRY_VOID(m.write_on(temp_id(v.schema)));
    ObjDoc o{.kind = "view", .name = v.name, .schema = v.schema, .refs = {v.schema}};
    // Its references qualified: it reads what they name now, whatever the
    // search path later (PostgreSQL's views refer by OID).
    LOGOS_TRY(auto sql, rewrite_view_refs(v.sql, [&](const ast::TableRef& r) -> std::optional<std::string> {
        const auto key = resolve(r.schema, r.name);
        if (key.empty()) return std::nullopt;
        uint64_t ref = 0;
        if (auto t = m.wcat().tables.find(key); t != m.wcat().tables.end()) ref = t->second->oid;
        else if (auto w = m.wcat().views.find(key); w != m.wcat().views.end()) ref = w->second.oid;
        if (ref && std::find(o.refs.begin(), o.refs.end(), ref) == o.refs.end()) o.refs.push_back(ref);
        return quote_ident(schema_name(key_schema(key))) + "." + quote_ident(r.name);
    }));
    LOGOS_TRY(auto stmts, parse_sql(sql));
    v.sql = o.sql = sql;
    v.query = stmts[0]->query;
    LOGOS_TRY(v.oid, m.add_object(o));
    m.wcat().views.emplace(rel_key(v.schema, v.name), std::move(v));
    version_++;
    return {};
}

Expected<void> Storage::set_partition_sql(std::string_view key, std::string sql)
{
    auto& m = *impl_;
    auto it = m.wcat().tables.find(key);
    if (it == m.wcat().tables.end() || !it->second->partition()) {
        return sql_error("42P01", std::format("relation \"{}\" does not exist", key));
    }
    LOGOS_TRY(auto stmts, parse_sql(sql));
    if (stmts.size() != 1 || !stmts[0]->part_bound) return sql_error("XX000", "a partition's SQL does not parse");
    std::shared_ptr<Table> parent;
    for (const auto& [k, x]: m.wcat().tables) {
        if (x->oid == it->second->part_parent) parent = x;
    }
    if (!parent) return sql_error("XX000", std::format("partition \"{}\": no parent", it->second->name));
    LOGOS_TRY(auto nt, partition_table_of(*parent, stmts[0], nullptr, it->second.get()));
    Impl::keep_partition_state(*nt, *it->second);
    nt->sql = std::move(sql);
    return redefine(key, std::move(nt));
}

Expected<void> Storage::refresh_partitions(uint64_t oid)
{
    auto& m = *impl_;
    std::shared_ptr<Table> parent;
    std::vector<std::string> kids;
    for (const auto& [k, x]: m.wcat().tables) {
        if (x->oid == oid) parent = x;
        if (x->part_parent == oid) kids.push_back(k);
    }
    if (!parent) return {};
    for (const auto& k: kids) {
        auto old = m.wcat().tables.at(k);
        LOGOS_TRY(auto stmts, parse_sql(old->sql));
        if (stmts.size() != 1 || !stmts[0]->part_bound) return sql_error("XX000", std::format("partition \"{}\": its SQL does not parse", old->name));
        LOGOS_TRY(auto nt, partition_table_of(*parent, stmts[0], nullptr, old.get()));
        Impl::keep_partition_state(*nt, *old);
        LOGOS_TRY_VOID(redefine(k, std::move(nt)));
    }
    return {};
}

Expected<void> Storage::set_matview_sql(std::string_view key, std::string sql)
{
    auto& m = *impl_;
    auto mt = m.wcat().tables.find(key);
    if (mt == m.wcat().tables.end() || !mt->second->matview()) {
        return sql_error("42P01", std::format("relation \"{}\" does not exist", key));
    }
    const uint64_t oid = mt->second->oid;
    LOGOS_TRY(auto stmts, parse_sql(sql));
    if (stmts.size() != 1 || !stmts[0]->query) return sql_error("XX000", "a materialized view's query does not parse");
    LOGOS_TRY_VOID(m.write_on(temp_id(oid)));
    LOGOS_TRY(auto mo, m.object(oid));
    mo.mvquery = sql;
    LOGOS_TRY(auto mb, Impl::encode(mo));
    LOGOS_TRY_VOID(m.obj_update(oid, mb));
    auto nt = std::make_shared<Table>(*mt->second);
    nt->mv_sql = std::move(sql);
    nt->mv_query = stmts[0]->query;
    mt->second = std::move(nt);
    return {};
}

Expected<void> Storage::replace_view(std::string_view key, View v)
{
    auto& m = *impl_;
    auto it = m.wcat().views.find(key);
    if (it == m.wcat().views.end()) return sql_error("42P01", std::format("relation \"{}\" does not exist", v.name));
    const uint64_t oid = it->second.oid;
    LOGOS_TRY_VOID(m.write_on(temp_id(oid)));
    LOGOS_TRY(auto o, m.object(oid));
    LOGOS_TRY(auto oc, m.objs(oid));
    for (uint64_t ref: o.refs) {
        LOGOS_TRY(auto k, m.dep_key(ref, oid));
        LOGOS_TRY_VOID(catch_as_error([&]{ oc.depends->remove(k); }));
    }
    o.refs = {v.schema};
    LOGOS_TRY(auto sql, rewrite_view_refs(v.sql, [&](const ast::TableRef& r) -> std::optional<std::string> {
        const auto k = resolve(r.schema, r.name);
        if (k.empty()) return std::nullopt;
        uint64_t ref = 0;
        if (auto t = m.wcat().tables.find(k); t != m.wcat().tables.end()) ref = t->second->oid;
        else if (auto w = m.wcat().views.find(k); w != m.wcat().views.end()) ref = w->second.oid;
        if (ref && ref != oid && std::find(o.refs.begin(), o.refs.end(), ref) == o.refs.end()) o.refs.push_back(ref);
        return quote_ident(schema_name(key_schema(k))) + "." + quote_ident(r.name);
    }));
    LOGOS_TRY(auto stmts, parse_sql(sql));
    o.sql = sql;
    LOGOS_TRY(auto bytes, Impl::encode(o));
    LOGOS_TRY_VOID(m.obj_update(oid, bytes));
    for (uint64_t ref: o.refs) {
        LOGOS_TRY(auto k, m.dep_key(ref, oid));
        LOGOS_TRY_VOID(catch_as_error([&]{ oc.depends->upsert(k); }));
    }
    View& w = it->second;
    w.cols = std::move(v.cols);
    w.sql = sql;
    w.query = stmts[0]->query;
    w.options = std::move(v.options);   // H-R5
    version_++;
    return {};
}

Expected<void> Storage::drop_view(std::string_view key)
{
    auto& m = *impl_;
    auto it = m.wcat().views.find(key);
    LOGOS_TRY_VOID(m.write_on(temp_id(it->second.oid)));
    for (const auto& tr: it->second.triggers) {
        LOGOS_TRY_VOID(m.remove_object(tr.oid));   // F5
    }
    LOGOS_TRY_VOID(m.remove_object(it->second.oid));
    m.wcat().views.erase(it);
    version_++;
    return {};
}

// ---- rows

Expected<void> Storage::stream(const Table& t, const std::function<Expected<bool> (int64_t, RowRef)>& fn,
                               const std::vector<uint8_t>* used, uint64_t from)
{
    return scan(t, nullptr, fn, used, from);
}

Expected<void> Storage::fetch(const Table& t, std::span<const int64_t> ids, const std::function<Expected<bool> (int64_t, RowRef)>& fn,
                              const std::vector<uint8_t>* used)
{
    return scan(t, &ids, fn, used);
}

// P1e: a partitioned table's rows are its leaves': read leaf by leaf, their
// RIDs tagged (part_rid).
Expected<void> Storage::scan_parted(const Table& t, const std::span<const int64_t>* ids, const std::function<Expected<bool> (int64_t, RowRef)>& fn,
                                    const std::vector<uint8_t>* used, uint64_t from)
{
    if (from) return sql_error("XX000", "a partitioned table is not read from a row number");
    LOGOS_TRY(auto tree, partition_tree(*this, t.oid));
    if (!tree) return {};
    auto sp = tree->spans.find(t.oid);
    if (sp == tree->spans.end()) return {};
    const auto [first, last] = sp->second;
    bool stopped = false;
    auto leaf_of = [&](uint32_t i) -> std::shared_ptr<Table> {
        auto r = tree->rels.find(tree->leaves[i]);
        return r == tree->rels.end() ? nullptr : table(r->second.key);
    };
    // E4: a leaf of another column order: its rows as `t`'s, the columns
    // read its own.
    Row conv;
    std::vector<uint8_t> leaf_used;
    auto read_leaf = [&](const Table& leaf, const std::span<const int64_t>* run, uint32_t tag) -> Expected<void> {
        const auto m = tree->orders.empty() ? ColMap{} : col_map(*tree, leaf.oid, t.oid);
        if (m.same()) [[likely]] {
            return scan(leaf, run, [&](int64_t id, RowRef r) -> Expected<bool> {
                LOGOS_TRY(bool more, fn(part_rid(tag, id), r));
                stopped = !more;
                return more;
            }, used);
        }
        if (used) leaf_used = m.used_from(*used, leaf.cols.size());
        return scan(leaf, run, [&](int64_t id, RowRef r) -> Expected<bool> {
            m.apply(r, conv);
            LOGOS_TRY(bool more, fn(part_rid(tag, id), conv));
            stopped = !more;
            return more;
        }, used ? &leaf_used : nullptr);
    };
    if (ids) {
        // A run of one leaf's RIDs by one read of the leaf (E2: one a row
        // cost a leaf's lookup and a read's setup each).
        const auto& all = *ids;
        std::vector<int64_t> locals;
        for (size_t i = 0; i < all.size() && !stopped;) {
            const uint32_t tag = part_tag(all[i]);
            size_t j = i;
            locals.clear();
            while (j < all.size() && part_tag(all[j]) == tag) locals.push_back(part_local(all[j++]));
            i = j;
            if (tag <= first || tag > last) continue;
            auto leaf = leaf_of(tag - 1);
            if (!leaf) continue;
            const std::span<const int64_t> run(locals);
            LOGOS_TRY_VOID(read_leaf(*leaf, &run, tag));
        }
        return {};
    }
    for (uint32_t i = first; i < last && !stopped; i++) {
        auto leaf = leaf_of(i);
        if (!leaf) continue;
        const uint32_t tag = i + 1;
        LOGOS_TRY_VOID(read_leaf(*leaf, nullptr, tag));
    }
    return {};
}

Expected<std::shared_ptr<Table>> Storage::part_leaf(const Table& t, int64_t rid)
{
    LOGOS_TRY(auto tree, partition_tree(*this, t.oid));
    const uint32_t tag = part_tag(rid);
    if (!tree || !tag || tag > tree->leaves.size()) return sql_error("XX000", std::format("a row of \"{}\" in no partition", t.name));
    auto r = tree->rels.find(tree->leaves[tag - 1]);
    std::shared_ptr<Table> leaf = r == tree->rels.end() ? nullptr : table(r->second.key);
    if (!leaf) return sql_error("XX000", std::format("a row of \"{}\" in no partition", t.name));
    return leaf;
}

Expected<void> Storage::scan(const Table& t, const std::span<const int64_t>* ids, const std::function<Expected<bool> (int64_t, RowRef)>& fn,
                             const std::vector<uint8_t>* used, uint64_t from)
{
    if (t.part_spec) [[unlikely]] return scan_parted(t, ids, fn, used, from);
    auto& m = *impl_;
    std::vector<SqlType> types;
    for (const auto& c: t.cols) types.push_back(c.type);
    Row row(t.cols.size());
    // The row's large values, read whole (T6); none without a large-value table.
    std::deque<std::string> pool;
    const auto get_large = m.get_large(t, pool);
    const dense::GetLarge* get = m.large_of(t) ? &get_large : nullptr;

    Expected<void> status{};
    // One row, read in place (or gathered when it spans leaves): decoded and
    // passed, its strings views into it; false to stop.
    auto one = [&](int64_t k, std::span<const uint8_t> bytes) -> bool {
        pool.clear();
        if (auto d = dense::decode(types, bytes, row, used, {}, get); !d) {
            status = Unexpected(std::move(d).error());
            return false;
        }
        auto more = fn(k, row);
        if (!more) {
            status = Unexpected(std::move(more).error());
            return false;
        }
        return *more;
    };
    if (t.cluster >= 0) {
        // By key: the key is the entry's, not in the row (T1).
        LOGOS_TRY(auto* c, m.clustered(t.ctr));
        const size_t kc = size_t(t.cluster);
        const TypeId kt = t.cols[kc].type.id;
        std::vector<uint8_t> buf;
        auto entry = [&](int64_t k, std::span<const uint8_t> bytes) -> bool {
            pool.clear();
            if (auto d = dense::decode(types, bytes, row, used, {}, get); !d) {
                status = Unexpected(std::move(d).error());
                return false;
            }
            row[kc] = Value::of_int(kt, k);
            auto more = fn(k, row);
            if (!more) {
                status = Unexpected(std::move(more).error());
                return false;
            }
            return *more;
        };
        LOGOS_TRY_VOID(catch_as_error([&]{
            if (ids) {
                for (int64_t id: *ids) {
                    auto ii = c->find_key(id);
                    if (!ii->is_found(id)) continue;
                    if (!entry(id, Impl::entry_bytes(ii, buf))) return;
                }
                return;
            }
            // A leaf at a time: its frame's keys and rows in place.
            for (auto cur = ctr::cursor(*c, from); cur; cur.advance()) {
                if (!entry(int64_t(cur.key()), Impl::run_bytes(cur, buf))) return;
            }
        }));
        return status;
    }
    LOGOS_TRY(auto* h, m.heap(t.ctr));
    LOGOS_TRY_VOID(catch_as_error([&]{
        if (ids) {
            // By RID: a descent each.
            for (int64_t id: *ids) {
                bool go = true;
                h->read(uint64_t(id), [&](Span<const uint8_t> r) { go = one(id, {r.data(), r.size()}); });
                if (!go) return;
            }
            return;
        }
        h->scan_at(from, [&](uint64_t rid, Span<const uint8_t> r) { return one(int64_t(rid), {r.data(), r.size()}); });
    }));
    return status;
}

Expected<std::pair<Rows, std::vector<int64_t>>> Storage::read(const Table& t, std::span<const int64_t> ids)
{
    std::vector<SqlType> types;
    for (const auto& c: t.cols) types.push_back(c.type);
    std::pair<Rows, std::vector<int64_t>> r{Rows(types), {}};
    LOGOS_TRY_VOID(fetch(t, ids, [&](int64_t id, RowRef row) -> Expected<bool> {
        LOGOS_TRY(uint32_t n, r.first.append(row));
        (void)n;
        r.second.push_back(id);
        return true;
    }));
    return r;
}

Expected<std::pair<Rows, std::vector<int64_t>>> Storage::read(const Table& t)
{
    std::vector<SqlType> types;
    for (const auto& c: t.cols) types.push_back(c.type);
    std::pair<Rows, std::vector<int64_t>> r{Rows(types), {}};
    LOGOS_TRY_VOID(stream(t, [&](int64_t id, RowRef row) -> Expected<bool> {
        LOGOS_TRY(uint32_t n, r.first.append(row));
        (void)n;
        r.second.push_back(id);
        return true;
    }));
    return r;
}

bool Storage::moves(const Table& t, const Row& old, const Row& row) const
{
    if (t.cluster < 0) return false;   // (a partitioned table's: the engine's routing)
    const size_t k = size_t(t.cluster);
    return old[k].i != row[k].i;
}

Expected<int64_t> Storage::insert(Table& t, const Row& row)
{
    if (t.part_spec) [[unlikely]] return sql_error("XX000", std::format("a row of the partitioned table \"{}\" not routed to a partition", t.name));
    return put(t, std::nullopt, row, nullptr);
}

Expected<int64_t> Storage::update(Table& t, int64_t rid, const Row& row, const Row& old)
{
    if (t.part_spec) [[unlikely]] {
        // P1e: in its leaf (the engine moved a row that leaves it).
        LOGOS_TRY(auto leaf, part_leaf(t, rid));
        LOGOS_TRY(auto tree, partition_tree(*this, t.oid));
        Row s1, s2;   // E4: the rows as the leaf's
        LOGOS_TRY(int64_t r, put(*leaf, part_local(rid), rel_row(*tree, t.oid, leaf->oid, row, s1), &rel_row(*tree, t.oid, leaf->oid, old, s2)));
        return part_rid(part_tag(rid), r);
    }
    return put(t, rid, row, &old);
}

// A row written: a new one (no rid) or one replaced; the indexes follow. Its RID.
Expected<int64_t> Storage::put(Table& t, std::optional<int64_t> rid, const Row& row, const Row* old)
{
    auto& m = *impl_;
    // A statement's writer: the database's began with it, else here; a
    // temporary table's the session store's (SS-2).
    LOGOS_TRY_VOID(m.write_on(temp_id(t.oid)));
    // The row's RID after: a heap's next or the same; a clustered table's key.
    int64_t new_rid = 0;
    if (t.cluster >= 0) {
        new_rid = row[size_t(t.cluster)].i;
    }
    else if (rid) {
        new_rid = *rid;
    }
    else {
        LOGOS_TRY(new_rid, m.next_rid(t.ctr));
    }
    const bool moved = old && *rid != new_rid;
    // F4: the inverse, while a savepoint is open on OLTP; done once written.
    std::optional<size_t> logged;
    if (m.logging(t)) logged = old ? m.log('u', t, new_rid, *rid, old, &row) : m.log('i', t, new_rid, 0, nullptr, &row);
    auto done = [&] { if (logged) m.undo[*logged].done = true; };
    Row nvals, ovals;
    TextPool pool;   // a derived index's keys' strings (G10)
    for (const auto& e: m.index_cols(t)) {
        LOGOS_TRY(bool nin, m.key_vals(t, e, row, nvals, pool));
        bool oin = false;
        if (old) {
            LOGOS_TRY(oin, m.key_vals(t, e, *old, ovals, pool));
        }
        bool same_key = old != nullptr && !moved && nin == oin;
        for (size_t c = 0; same_key && nin && c < nvals.size(); c++) {
            same_key = ovals[c].null == nvals[c].null
                       && (nvals[c].null || (compare(ovals[c], nvals[c]) == 0 && ovals[c].s == nvals[c].s));
        }
        if (same_key) continue;
        if (oin) {
            LOGOS_TRY_VOID(m.index_remove(e.first, ovals, *rid));
        }
        if (nin) {
            LOGOS_TRY_VOID(m.unique_check(t, e, nvals, new_rid));
            LOGOS_TRY_VOID(m.index_add(e.first, nvals, new_rid));
        }
    }
    for (const auto& g: m.gin_cols(t)) {
        TextPool gp;   // an expression's values (FTS4)
        LOGOS_TRY(const Value nv, m.gin_value(t, g, row, gp));
        Value ov;
        if (old) {
            LOGOS_TRY(ov, m.gin_value(t, g, *old, gp));
        }
        if (old && !moved) {
            if (ov.null == nv.null && (nv.null || (compare(ov, nv) == 0 && ov.s == nv.s))) continue;
        }
        if (old) {
            LOGOS_TRY_VOID(m.gin_remove(g, ov, *rid));
        }
        LOGOS_TRY_VOID(m.gin_add(g, nv, new_rid));
    }
    // The old row's large values: deleted once the new row is written (T6).
    std::vector<uint64_t> old_moved;
    if (old) {
        LOGOS_TRY(old_moved, m.moved_of(t, *rid));
    }
    if (t.cluster >= 0) {
        LOGOS_TRY(auto* c, m.clustered(t.ctr));
        LOGOS_TRY_VOID(catch_as_error([&]{
            m.encode_clustered(t, row);
            const std::span<const uint8_t> bytes(m.row_bytes.data(), m.row_bytes.size());
            if (moved) (void)c->remove(*rid);
            Impl::clustered_put(*c, new_rid, bytes);
        }));
        LOGOS_TRY_VOID(m.drop_moved(t, old_moved));
        if (!old) t.size_hint++;
        done();
        return new_rid;
    }
    LOGOS_TRY(auto* h, m.heap(t.ctr));
    std::vector<SqlType> types;
    for (const auto& c: t.cols) types.push_back(c.type);
    m.row_bytes.clear();
    const auto put_large = m.put_large(t);
    LOGOS_TRY_VOID(catch_as_error([&]{ dense::encode(types, row, m.row_bytes, &put_large); }));
    const Span<const uint8_t> bytes(m.row_bytes.data(), m.row_bytes.size());
    if (old) {
        LOGOS_TRY(bool there, catch_as_error([&]{ return h->update(uint64_t(*rid), bytes); }));
        if (!there) {
            return make_error(ErrorCode::INVALID_ARGUMENT, "table {}: no row {} to update", t.name, *rid);
        }
        LOGOS_TRY_VOID(m.drop_moved(t, old_moved));
        done();
        return *rid;
    }
    // A new row: the heap gives its RID, the one the indexes were given.
    LOGOS_TRY(uint64_t given, catch_as_error([&]{ return h->append(bytes); }));
    if (int64_t(given) != new_rid) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "table {}: the row's RID is {}, not {}", t.name, given, new_rid);
    }
    m.rids_given(t.ctr, new_rid + 1);
    t.size_hint = new_rid + 1;
    done();
    return new_rid;
}

Expected<void> Storage::append_rows(Table& t, size_t n, const std::function<void (size_t, Row&)>& row_at)
{
    if (t.part_spec) [[unlikely]] return sql_error("XX000", std::format("rows of the partitioned table \"{}\" not routed to a partition", t.name));
    auto& m = *impl_;
    // A statement's writer: the database's began with it, else here; a
    // temporary table's the session store's (SS-2).
    LOGOS_TRY_VOID(m.write_on(temp_id(t.oid)));
    // Under an OLTP savepoint (F4): a row at a time, each logged; a derived
    // UNIQUE index's (G10) checked at each entry.
    const bool derived_unique = std::ranges::any_of(m.index_cols(t), [](const Impl::IxCols& e) { return e.ix && e.ix->unique; });
    if (m.logging(t) || derived_unique) {
        Row r(t.cols.size());
        for (size_t i = 0; i < n; i++) {
            row_at(i, r);
            LOGOS_TRY(const int64_t id, insert(t, r));
            (void)id;
        }
        return {};
    }
    // Rows with large values: a row at a time (their values go to another
    // container while the row's is written).
    {
        std::vector<SqlType> types;
        bool strings = false;
        for (const auto& c: t.cols) {
            types.push_back(c.type);
            strings |= !dense::in_slot(c.type.id);
        }
        if (strings) {
            Row r(t.cols.size());
            bool large = false;
            for (size_t i = 0; i < n && !large; i++) {
                row_at(i, r);
                large = dense::encoded_size(types, r) > dense::LargeRow;
            }
            if (large) {
                for (size_t i = 0; i < n; i++) {
                    row_at(i, r);
                    LOGOS_TRY(const int64_t id, insert(t, r));
                    (void)id;
                }
                return {};
            }
        }
    }
    const auto ixs = m.index_cols(t);
    const auto gins = m.gin_cols(t);
    std::vector<Impl::KeyRun> runs(ixs.size()), gin_runs(gins.size());
    Row row(t.cols.size()), vals;
    TextPool pool;   // a derived index's keys' strings (G10)
    int64_t first = 0;
    if (t.cluster < 0) {
        LOGOS_TRY(first, m.next_rid(t.ctr));
    }
    // A clustered table's RIDs are the rows' keys.
    std::vector<int64_t> keys;
    for (size_t i = 0; i < n; i++) {
        row_at(i, row);
        const int64_t rid = t.cluster >= 0 ? row[size_t(t.cluster)].i : first + int64_t(i);
        if (t.cluster >= 0) keys.push_back(rid);
        for (size_t x = 0; x < ixs.size(); x++) {
            LOGOS_TRY(bool in, m.key_vals(t, ixs[x], row, vals, pool));
            if (in) { LOGOS_TRY_VOID(m.key_run_add(runs[x], vals, rid)); }
        }
        for (size_t x = 0; x < gins.size(); x++) {
            LOGOS_TRY(auto v, m.gin_value(t, gins[x], row, pool));
            LOGOS_TRY_VOID(m.gin_run_add(gin_runs[x], gins[x], v, rid));
        }
    }
    for (size_t x = 0; x < ixs.size(); x++) {
        LOGOS_TRY_VOID(m.index_add_sorted(ixs[x].first, runs[x]));
    }
    for (size_t x = 0; x < gins.size(); x++) {
        LOGOS_TRY_VOID(m.index_add_sorted(gins[x].ctr, gin_runs[x]));
    }

    if (t.cluster >= 0) {
        LOGOS_TRY(auto* c, m.clustered(t.ctr));
        // Keys increasing after the table's last: one append; else a row at a time.
        bool ordered = true;
        for (size_t i = 1; ordered && i < keys.size(); i++) ordered = keys[i - 1] < keys[i];
        LOGOS_TRY(bool after, catch_as_error([&]{
            const auto sz = c->size();
            return sz == 0 || keys.empty() || int64_t(c->seek_entry(sz - 1)->current_key()) < keys[0];
        }));
        if (ordered && after) {
            size_t i = 0;
            LOGOS_TRY_VOID(catch_as_error([&]{
                if (n == 0) return;
                c->append_entries([&](auto& buff) {
                    for (size_t k = 0; k < 256 && i < n; k++, i++) {
                        row_at(i, row);
                        m.encode_clustered(t, row);
                        buff.symbols().append_run(0, 1);
                        buff.keys().append(keys[i]);
                        buff.symbols().append_run(1, m.row_bytes.size());
                        buff.values().append(Span<const uint8_t>(m.row_bytes.data(), m.row_bytes.size()));
                    }
                    return i == n;
                });
            }));
        }
        else {
            for (size_t i = 0; i < n; i++) {
                row_at(i, row);
                m.encode_clustered(t, row);
                const std::span<const uint8_t> bytes(m.row_bytes.data(), m.row_bytes.size());
                LOGOS_TRY_VOID(catch_as_error([&]{ Impl::clustered_put(*c, keys[i], bytes); }));
            }
        }
        t.size_hint += int64_t(n);
        return {};
    }

    // The heap: one append of the rows, the RIDs from `first` on.
    LOGOS_TRY(auto* h, m.heap(t.ctr));
    std::vector<SqlType> types;
    for (const auto& c: t.cols) types.push_back(c.type);
    size_t i = 0;
    LOGOS_TRY(uint64_t rid, catch_as_error([&]{
        return h->append_rows([&](auto& buff) {
            // In parts: the producer is called again until it says it is done.
            for (size_t k = 0; k < 256 && i < n; k++, i++) {
                row_at(i, row);
                m.row_bytes.clear();
                dense::encode(types, row, m.row_bytes);
                buff.add_row(Span<const uint8_t>(m.row_bytes.data(), m.row_bytes.size()));
            }
            return i == n;
        });
    }));
    if (n > 0 && int64_t(rid) != first) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "table {}: the rows' first RID is {}, not {}", t.name, rid, first);
    }
    m.rids_given(t.ctr, first + int64_t(n));
    t.size_hint = first + int64_t(n);
    return {};
}

std::vector<GinIndex> Storage::gin_indexes_of(const Table& t)
{
    return impl_->gin_cols(t);
}

// The RIDs of a GIN query's rows, ascending (G3): of all (any) of its entries, or of
// its tree's (J5.3).
Expected<std::vector<int64_t>> Storage::gin_lookup(uint64_t ctr, const GinQuery& q)
{
    auto& m = *impl_;
    LOGOS_TRY(auto* ix, m.index_ctr(ctr));
    const bool any = q.mode == GinQuery::Mode::any;
    const bool graph = q.mode == GinQuery::Mode::graph && q.graph;
    const bool tree = q.mode == GinQuery::Mode::tree || graph;
    const bool at_least = q.mode == GinQuery::Mode::at_least;
    std::vector<std::pair<int64_t, uint32_t>> counted;   // at_least's: RID, its entries
    std::vector<std::vector<int64_t>> per_entry;
    std::vector<int64_t> r;
    for (size_t i = 0; i < q.entries.size(); i++) {
        const Value key = Value::of_text(TypeId::bytea, q.entries[i]);
        std::vector<int64_t> ids;
        if (i < q.prefix.size() && q.prefix[i]) {
            // FTS4: a prefix's entries, [p, p's successor): their rows, sorted, distinct.
            std::string next = q.entries[i];
            while (!next.empty() && uint8_t(next.back()) == 0xFF) next.pop_back();
            if (!next.empty()) next.back() = char(uint8_t(next.back()) + 1);
            const Value hi = Value::of_text(TypeId::bytea, next);
            LOGOS_TRY(ids, m.range_ids(*ix, {}, &key, false, next.empty() ? nullptr : &hi, true));
            std::ranges::sort(ids);
            ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
        }
        else {
            LOGOS_TRY(ids, m.ids(*ix, std::span<const Value>(&key, 1)));
        }
        if (at_least) {
            // R2: the entries' sorted RIDs merged, each with its number of entries.
            std::vector<std::pair<int64_t, uint32_t>> merged;
            merged.reserve(counted.size() + ids.size());
            size_t a = 0, b = 0;
            while (a < counted.size() || b < ids.size()) {
                if (b == ids.size() || (a < counted.size() && counted[a].first < ids[b])) merged.push_back(counted[a++]);
                else if (a == counted.size() || ids[b] < counted[a].first) merged.emplace_back(ids[b++], 1u);
                else {
                    merged.emplace_back(ids[b++], counted[a++].second + 1);
                }
            }
            counted = std::move(merged);
            continue;
        }
        if (tree) {
            per_entry.push_back(std::move(ids));
            continue;
        }
        if (i == 0) {
            r = std::move(ids);
            continue;
        }
        std::vector<int64_t> x;
        if (any) std::ranges::set_union(r, ids, std::back_inserter(x));
        else std::ranges::set_intersection(r, ids, std::back_inserter(x));
        r = std::move(x);
        if (!any && r.empty()) break;
    }
    if (at_least) {
        // The rows of min_count entries or more.
        for (const auto& [id, n]: counted) {
            if (n >= q.min_count) r.push_back(id);
        }
        return r;
    }
    if (!tree) return r;
    if (graph) {
        // R2b: GIN's default search mode, trgm_gin.c's consistent: a row of an
        // entry at least, kept when the graph matches its entries. As GIN's
        // triConsistent: a color trigram every path needs (no match with its
        // entries absent, all others present) restricts the candidates to its
        // entries' rows; their intersection is the candidates then.
        const GinGraph& g = *q.graph;
        GinGraph::Scratch w;
        std::vector<uint8_t> has(per_entry.size());
        auto rows_of = [&](size_t from, size_t to) {   // entries [from, to): their rows' union
            std::vector<int64_t> u;
            for (size_t i = from; i < to && i < per_entry.size(); i++) {
                std::vector<int64_t> m2;
                m2.reserve(u.size() + per_entry[i].size());
                std::ranges::set_union(u, per_entry[i], std::back_inserter(m2));
                u = std::move(m2);
            }
            return u;
        };
        std::optional<std::vector<int64_t>> cands;
        size_t j = 0;
        for (size_t c = 0; c < g.groups.size(); j += size_t(g.groups[c]), c++) {
            const size_t end = std::min(j + size_t(g.groups[c]), has.size());
            std::fill(has.begin(), has.end(), uint8_t(1));
            std::fill(has.begin() + ptrdiff_t(std::min(j, has.size())), has.begin() + ptrdiff_t(end), uint8_t(0));
            if (g.matches(has, w)) continue;
            auto u = rows_of(j, end);
            if (cands) {
                std::vector<int64_t> x;
                std::ranges::set_intersection(*cands, u, std::back_inserter(x));
                cands = std::move(x);
            }
            else {
                cands = std::move(u);
            }
            if (cands->empty()) return r;
        }
        if (!cands) cands = rows_of(0, per_entry.size());
        std::vector<size_t> at(per_entry.size());
        for (int64_t rid: *cands) {
            for (size_t i = 0; i < per_entry.size(); i++) {
                const auto& e = per_entry[i];
                at[i] = size_t(std::lower_bound(e.begin() + ptrdiff_t(at[i]), e.end(), rid) - e.begin());
                has[i] = at[i] < e.size() && e[at[i]] == rid;
            }
            if (g.matches(has, w)) r.push_back(rid);
        }
        return r;
    }
    // The nodes' arguments come before them: one pass, the root last.
    std::vector<std::vector<int64_t>> rows(q.nodes.size());
    for (size_t n = 0; n < q.nodes.size(); n++) {
        const auto& node = q.nodes[n];
        if (node.kind == GinQuery::Node::Kind::entry) {
            rows[n] = per_entry[node.entry];
            continue;
        }
        const bool is_and = node.kind == GinQuery::Node::Kind::and_;
        rows[n] = rows[node.args[0]];
        for (size_t a = 1; a < node.args.size(); a++) {
            std::vector<int64_t> x;
            const auto& y = rows[node.args[a]];
            if (is_and) std::ranges::set_intersection(rows[n], y, std::back_inserter(x));
            else std::ranges::set_union(rows[n], y, std::back_inserter(x));
            rows[n] = std::move(x);
        }
    }
    return std::move(rows.back());
}

std::vector<std::pair<uint64_t, std::vector<int>>> Storage::indexes_of(const Table& t)
{
    // A derived index's keys are not columns (G10): not the planner's.
    std::vector<std::pair<uint64_t, std::vector<int>>> r;
    if (t.cluster >= 0) r.emplace_back(t.ctr, t.uniques[0].cols);   // the table, by its key
    for (auto& e: impl_->index_cols(t)) {
        if (!e.ix) r.emplace_back(e.first, std::move(e.second));
    }
    return r;
}

std::vector<const Index*> Storage::derived_unique_indexes(const Table& t)
{
    std::vector<const Index*> r;
    for (const auto& e: impl_->index_cols(t)) {
        if (e.ix && e.ix->unique) r.push_back(e.ix);
    }
    return r;
}

Expected<std::vector<int64_t>> Storage::lookup(uint64_t ctr, std::span<const Value> eq, const Value* lo, bool lo_strict,
                                               const Value* hi, bool hi_strict)
{
    auto& m = *impl_;
    if (const Table* t = m.clustered_by(ctr)) {
        return m.clustered_range(*t, eq, lo, lo_strict, hi, hi_strict);
    }
    LOGOS_TRY(auto* ix, m.index_ctr(ctr));
    return m.range_ids(*ix, eq, lo, lo_strict, hi, hi_strict);
}

Expected<std::vector<int64_t>> Storage::lookup(uint64_t ctr, std::span<const Value> key)
{
    auto& m = *impl_;
    if (const Table* t = m.clustered_by(ctr)) {
        if (key.size() != 1) return std::vector<int64_t>{};
        return m.clustered_range(*t, {}, &key[0], false, &key[0], false);
    }
    LOGOS_TRY(auto* ix, m.index_ctr(ctr));
    return m.ids(*ix, key);
}

Expected<std::vector<int64_t>> Storage::lookup_nulls_equal(uint64_t ctr, std::span<const Value> key)
{
    auto& m = *impl_;
    LOGOS_TRY(auto* ix, m.index_ctr(ctr));
    return m.ids(*ix, key, true);
}

Expected<void> Storage::remove(const Table& t, int64_t rowid, const Row& old)
{
    if (t.part_spec) [[unlikely]] {
        LOGOS_TRY(auto leaf, part_leaf(t, rowid));
        LOGOS_TRY(auto tree, partition_tree(*this, t.oid));
        Row scratch;   // E4: `old` as the leaf's
        return remove(*leaf, part_local(rowid), rel_row(*tree, t.oid, leaf->oid, old, scratch));
    }
    auto& m = *impl_;
    // A statement's writer: the database's began with it, else here; a
    // temporary table's the session store's (SS-2).
    LOGOS_TRY_VOID(m.write_on(temp_id(t.oid)));
    std::optional<size_t> logged;
    if (m.logging(t)) logged = m.log('d', t, rowid, 0, &old, nullptr);
    auto done = [&] { if (logged) m.undo[*logged].done = true; };
    Row vals;
    TextPool pool;
    for (const auto& e: m.index_cols(t)) {
        LOGOS_TRY(bool in, m.key_vals(t, e, old, vals, pool));
        if (in) { LOGOS_TRY_VOID(m.index_remove(e.first, vals, rowid)); }
    }
    for (const auto& g: m.gin_cols(t)) {
        LOGOS_TRY(auto v, m.gin_value(t, g, old, pool));
        LOGOS_TRY_VOID(m.gin_remove(g, v, rowid));
    }
    LOGOS_TRY(auto moved, m.moved_of(t, rowid));
    if (t.cluster >= 0) {
        LOGOS_TRY(auto* c, m.clustered(t.ctr));
        LOGOS_TRY(bool there, catch_as_error([&]{ return c->remove(rowid); }));
        if (there) t.size_hint--;
        done();
        return m.drop_moved(t, moved);
    }
    LOGOS_TRY(auto* h, m.heap(t.ctr));
    LOGOS_TRY_VOID(catch_as_error([&]{ (void)h->remove(uint64_t(rowid)); }));
    done();
    return m.drop_moved(t, moved);
}

// ---- inspection (T-i)

std::string Inspection::ctr_text(uint64_t n)
{
    return ctr_id(n).to_u8().to_std_string();
}

Expected<std::optional<Inspection>> Inspection::open(SnpSharedPtr<IMemorySnapshot<CoreApiProfile>> snp)
{
    std::shared_ptr<Storage> s(new Storage());
    s->impl_ = std::make_unique<Storage::Impl>(Storage::Shared::make()); s->impl_->self = &*s;
    auto& m = *s->impl_;
    // The catalog's handles are the writer's types; on a committed snapshot
    // they only read (a mutation is refused: the snapshot is not active).
    m.snp = memoria_dynamic_pointer_cast<IMemoryWritableSnapshot<CoreApiProfile>>(std::move(snp));
    if (!m.snp) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "Inspection: not a memory store's snapshot");
    }
    LOGOS_TRY_VOID(catch_as_error([&]{ m.find_catalog(); }));
    if (!m.objects || !m.names || !m.depends) {
        return std::optional<Inspection>{};
    }
    LOGOS_TRY_VOID(m.load());

    Inspection in;
    in.st_ = s;
    auto schema_of = [&](uint64_t oid) { return s->schema_name(oid); };
    auto c = s->contents();
    for (const auto& t: c.tables) {
        Relation r{.oid = t->oid, .schema = schema_of(t->schema), .name = t->name, .kind = "table", .sql = t->sql};
        for (const auto& col: t->cols) r.cols.push_back(Column{col.name, type_name(col.type), col.not_null});
        LOGOS_TRY(auto o, m.object(t->oid));
        r.containers = o.containers;
        r.clustered = t->cluster >= 0;
        in.rels_.push_back(std::move(r));
    }
    for (const auto* v: c.views) {
        in.rels_.push_back(Relation{.oid = v->oid, .schema = schema_of(v->schema), .name = v->name, .kind = "view", .sql = v->sql});
    }
    for (const auto* ix: c.indexes) {
        Relation r{.oid = ix->oid, .schema = schema_of(ix->schema), .name = ix->name, .kind = "index", .sql = ix->sql};
        if (auto t = m.cat().tables.find(ix->table); t != m.cat().tables.end()) {
            r.table = schema_of(t->second->schema) + "." + t->second->name;
        }
        if (ix->ctr) r.containers = {ix->ctr};
        in.rels_.push_back(std::move(r));
    }
    std::ranges::sort(in.rels_, {}, &Relation::oid);
    return std::optional<Inspection>(std::move(in));
}

namespace {

void json_string(std::string_view v, std::string& out)
{
    out += '"';
    for (char ch: v) {
        const auto c = uint8_t(ch);
        switch (ch) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) out += std::format("\\u{:04x}", c);
                else out += ch;
        }
    }
    out += '"';
}

}

Expected<void> Inspection::rows(uint64_t oid, const std::function<bool (int64_t rid, std::string_view json)>& fn,
                                uint64_t from) const
{
    const Table* t = nullptr;
    for (const auto& [k, tp]: st_->impl_->cat().tables) {
        if (tp->oid == oid) t = tp.get();
    }
    if (!t) {
        return make_error(ErrorCode::NOT_FOUND, "no table of OID {}", oid);
    }
    std::string json;
    return st_->stream(*t, [&](int64_t rid, RowRef row) -> Expected<bool> {
        json = "{";
        for (size_t i = 0; i < row.size(); i++) {
            if (i) json += ",";
            json_string(t->cols[i].name, json);
            json += ":";
            const Value& v = row[i];
            if (v.null) {
                json += "null";
                continue;
            }
            auto text = format(v);
            if (!text) {
                json += "null";
                continue;
            }
            const bool number = is_integer(v.type) || v.type == TypeId::numeric
                                || (is_float(v.type) && std::isfinite(v.f));
            if (number || v.type == TypeId::boolean) {
                json += v.type == TypeId::boolean ? (v.b ? "true" : "false") : *text;
            }
            else {
                json_string(*text, json);
            }
        }
        json += "}";
        return fn(rid, json);
    }, nullptr, from);
}


Expected<std::unique_ptr<SpillCtr>> Storage::create_spill()
{
    auto& m = *impl_;
    LOGOS_TRY(auto* s, m.results_store());
    const uint64_t n = s->next_ctr++;
    LOGOS_TRY(auto ctr, catch_as_error([&]{
        auto ws = memoria_static_pointer_cast<IROStoreWritableSnapshotCtrOps<P>>(s->writer);
        return memoria::create(ws, SpillWords(), ctr_id(n));
    }));
    return std::unique_ptr<SpillCtr>(std::make_unique<SpillVector>(*s, n, std::move(ctr)));
}

uint64_t Storage::spills_alive() const noexcept
{
    uint64_t n = 0;
    for (const auto& [t, s]: impl_->results) n += s->spills;
    for (const auto& [t, s]: impl_->retired) n += s->spills;
    return n;
}

Expected<std::unique_ptr<RowTable>> Storage::create_row_table()
{
    auto& m = *impl_;
    LOGOS_TRY(auto* sp, m.results_store());
    auto& s = *sp;
    const uint64_t n = s.next_ctr++;
    LOGOS_TRY(auto ctr, catch_as_error([&]{
        auto ws = memoria_static_pointer_cast<IROStoreWritableSnapshotCtrOps<P>>(s.writer);
        return memoria::create(ws, Multimap<RowId, UTinyInt>(), ctr_id(n));
    }));
    return std::unique_ptr<RowTable>(std::make_unique<HeapTable>(s, n, std::move(ctr)));
}

void Storage::close_thread_results() noexcept
{
    auto& m = *impl_;
    m.prune_retired();
    auto it = m.results.find(std::this_thread::get_id());
    if (it == m.results.end() || it->second->alive || it->second->spills) return;
    m.results.erase(it);
}

uint64_t Storage::row_tables_alive() const noexcept
{
    uint64_t n = 0;
    for (const auto& [t, s]: impl_->results) n += s->alive;
    for (const auto& [t, s]: impl_->retired) n += s->alive;
    return n;
}

void Storage::adopt_writers() noexcept
{
    auto& m = *impl_;
    // The branch's writer held by this session: its fiber now this one (a
    // session of the same fiber waiting for it is a deadlock, 40P01).
    if (m.holds_writer && m.sh->fiber_waits) {
        std::lock_guard lk(m.sh->fiber_mutex);
        if (auto it = m.sh->writers.find(m.the_branch); it != m.sh->writers.end() && it->second.owner == &m) {
            it->second.fiber = fibers::this_fiber::get_id();
        }
    }
    auto r = catch_as_error([&]{
        if (m.owriter && m.owriter->is_active()) store::internal::adopt(m.owriter);
        if (m.snp) store::internal::adopt(m.snp);
        if (auto* s = m.ts(); s && s->writer && s->writer->is_active()) store::internal::adopt(s->writer);
        if (auto it = m.results.find(std::this_thread::get_id()); it != m.results.end() && it->second->writer) {
            store::internal::adopt(it->second->writer);
        }
    });
    (void)r;
}

uint64_t Storage::spills_made() const noexcept
{
    uint64_t n = 0;
    for (const auto& [t, s]: impl_->results) n += s->spills_made;
    for (const auto& [t, s]: impl_->retired) n += s->spills_made;
    return n;
}

}

namespace memoria::sql {

const PredefinedRole* predefined_role(std::string_view name) noexcept
{
    if (!name.starts_with("pg_")) return nullptr;
    for (const auto& p: PredefinedRoles) {
        if (p.name == name) return &p;
    }
    return nullptr;
}

const PredefinedRole* predefined_role_of_oid(uint32_t oid) noexcept
{
    for (const auto& p: PredefinedRoles) {
        if (p.oid == oid) return &p;
    }
    return nullptr;
}

}  // namespace memoria::sql
