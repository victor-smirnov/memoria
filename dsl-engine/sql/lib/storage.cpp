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
#include "gin.hpp"
#include <sys/stat.h>
#include <unistd.h>
#include <fcntl.h>
#include <memoria/sql/dense_key.hpp>
#include <memoria/sql/inspect.hpp>
#include <memoria/sql/dense_row.hpp>
#include <memoria/store/internal/writer.hpp>
#include "temporal_cells.hpp"

#include <memoria/sql/parser.hpp>

#include <array>
#include <cstring>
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
};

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

fibers::mutex& the_statement_lock()
{
    if (!statement_lock) statement_lock = new fibers::mutex();   // the thread's, for its life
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
    if (!stack_top) stack_top = static_cast<const char*>(__builtin_frame_address(0));
}

StackAnchor::~StackAnchor() noexcept
{
    stack_top = prev_;
    if (locked_) {
        statement_held = false;
        the_statement_lock().unlock();
    }
}

StackSuspend::StackSuspend() noexcept: saved_(stack_top), locked_(holds_statement_lock())
{
    std::tie(session_, storage_) = session_scope_state();
    float_digits_ = extra_float_digits();
    regex_ = pgre_raw::suspend_regex_state();
    stack_top = nullptr;
    if (locked_) {
        statement_held = false;
        the_statement_lock().unlock();
    }
}

StackSuspend::~StackSuspend() noexcept
{
    if (locked_) {
        the_statement_lock().lock();
        statement_owner = fibers::this_fiber::get_id();
        statement_held = true;
    }
    stack_top = saved_;
    set_session_scope_state(session_, storage_);
    set_extra_float_digits(float_digits_);
    pgre_raw::resume_regex_state(std::move(regex_));
}

bool stack_too_deep() noexcept
{
    const char* here = static_cast<const char*>(__builtin_frame_address(0));
    return stack_top && here < stack_top && size_t(stack_top - here) > MaxStackDepth;
}

Unexpected stack_depth_error()
{
    return sql_error_detail("54001", "stack depth limit exceeded",
                            std::format("The statement nests deeper than {} kB of stack.", MaxStackDepth / 1024));
}

Expected<void> check_nesting(std::string_view src)
{
    // The parser's recursion: a level a parenthesis, a bracket, a prefix
    // operator (NOT, unary + - ~) not followed yet by its operand.
    constexpr int MaxNesting = 200;
    int depth = 0, prefix = 0, worst = 0;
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
        if (c == ';') { depth = 0; prefix = 0; }
        i++;
        if (worst > MaxNesting) break;
    }
    if (worst > MaxNesting) {
        return sql_error_detail("54001", "stack depth limit exceeded",
                                std::format("The statement nests deeper than {} levels.", MaxNesting));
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
    for (auto m: {DetailMark, HintMark, ContextMark}) {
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
        for (auto m: {DetailMark, HintMark, ContextMark}) {
            if (const auto d = text.find(m); d != std::string::npos) text.resize(d);
        }
    }
    return text;
}

std::string sql_detail(const Error& e) { return sql_field(e, DetailMark); }
std::string sql_hint(const Error& e) { return sql_field(e, HintMark); }
std::string sql_context(const Error& e) { return sql_field(e, ContextMark); }

std::string sqlstate(const Error& e)
{
    const auto t = sql_tail(to_string(e));
    return t.at == std::string::npos ? std::string("XX000") : t.state;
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

Error with_context(Error&& e, std::string_view context)
{
    const std::string own = sql_context(e);
    const std::string all = own.empty() ? std::string(context) : own + "\n" + std::string(context);
    return std::move(sql_error_fields(sqlstate(e), sql_message(e), sql_detail(e), sql_hint(e), all).error());
}

Error with_position(Error&& e, uint32_t pos)
{
    const std::string text = to_string(e);
    const auto t = sql_tail(text);
    if (t.at == std::string::npos || t.position || t.unplaced) return std::move(e);
    return make_error(error_code(e), "{} (SQLSTATE {} at {})", text.substr(0, t.at), t.state, pos);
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
struct Catalog {
    std::map<std::string, std::shared_ptr<Table>, std::less<>> tables;
    std::map<std::string, Index, std::less<>> indexes;
    std::map<std::string, View, std::less<>> views;
    std::map<std::string, uint64_t, std::less<>> schemas;   // name: OID
    std::map<std::string, std::shared_ptr<const Sequence>, std::less<>> sequences;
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
    // The version's number (Shared::generation when it was published): a
    // session takes the two together (P3.2: a session made on another thread
    // while a version was published took the new version with the old
    // number, and its next write failed with 40001).
    uint64_t generation{};
};

struct Storage::Shared {
    IMemoryStorePtr<P> store;
    // The OLTP store instead (P0, docs/msqld-parallelism-design.md): one
    // linear branch, its history ephemeral, its file the database.
    SharedPtr<IOLTPStore<P>> oltp;
    bool oltp_temp{};     // a file of its own (MEMORIA_SQL_STORE=oltp): removed at the end
    // The commits made, a snapshot read's mark: a writer of a transaction
    // that read finds the head moved by them.
    uint64_t commits{};
    std::string path;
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
    ApiProfileSnapshotID<P> head{};
    uint32_t head_branches{};
    std::map<ApiProfileSnapshotID<P>, uint32_t> branches_on;   // the older masters'
    std::map<ApiProfileSnapshotID<P>, SnpSharedPtr<IMemorySnapshot<P>>> to_drop;

    void add_branch(const ApiProfileSnapshotID<P>& id)
    {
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

    uint32_t branches(const ApiProfileSnapshotID<P>& id) const
    {
        if (id == head) return head_branches;
        auto it = branches_on.find(id);
        return it == branches_on.end() ? 0 : it->second;
    }

    // A branch on `id` ended: the old master dropped when it was the last.
    void end_branch(const ApiProfileSnapshotID<P>& id)
    {
        if (id == head) {
            if (head_branches) head_branches--;
            if (head_branches || to_drop.empty()) return;
        }
        else if (auto it = branches_on.find(id); it != branches_on.end()) {
            if (--it->second) return;
            branches_on.erase(it);
        }
        if (auto d = to_drop.find(id); d != to_drop.end()) {
            auto old = std::move(d->second);
            to_drop.erase(d);
            auto r = catch_as_error([&]{ old->drop(); });
            (void)r;
        }
    }

    // One writer per branch (P0, docs/msqld-parallelism-design.md: SWMR's
    // model; the memory store's branches each have theirs): a session that
    // writes holds its branch from its first write to its transaction's end,
    // another that would write waits. The SQL engine writes the main branch.
    struct BranchWriter {
        const void* owner{};
        std::thread::id thread;
        fibers::fiber::id fiber;
    };
    std::mutex writer_mutex;
    std::condition_variable writer_freed;
    std::map<std::string, BranchWriter, std::less<>> writers;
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
    uint64_t durable{};    // the commits a consistency point covers
    bool flushing{};
    SharedPtr<ISWMRStoreReadOnlySnapshot<P>> durable_view;
    // How long the flusher lets writers that hold or wait for the branch
    // commit into its consistency point.
    std::chrono::microseconds commit_delay{2000};

    uint32_t next_temp{1};    // pg_temp_<n>: one per session


    ~Shared()
    {
        durable_view.reset();
        if (oltp) {
            auto r = catch_as_error([&]{ oltp->close(); });
            (void)r;
            oltp.reset();
            if (oltp_temp) ::unlink(path.c_str());
        }
    }
    uint32_t since_pack{};    // statements since the store's history was packed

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
    SharedPtr<ISWMRStoreReadOnlySnapshot<P>> head;
    uint64_t sequence{};
    int domain{-1};   // the thread's domain at the open (P3.4)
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
    thread_readers.push_back(std::make_shared<ThreadReader>(ThreadReader{hub, hub.get(), std::move(ctx), {}, 0}));
    return thread_readers.back();
}

// The thread's snapshot of the published head (opened again when the store
// published a later one).
SharedPtr<ISWMRStoreReadOnlySnapshot<P>> thread_head(ThreadReader& r, const OLTPReaderHub& hub)
{
    // Reopened at a new commit, or when the thread was moved to another
    // domain (P3.4): the open takes that domain's cache.
    if (!r.head || hub.published_sequence() != r.sequence || store::current_domain() != r.domain) {
        r.head.reset();
        r.domain = store::current_domain();
        r.head = r.ctx->open();
        r.sequence = r.ctx->sequence();
    }
    return r.head;
}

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
            if (!hub || hub->published_sequence() != t->sequence) {
                t->head.reset();
                t->ctx->release();
            }
        }
    });
    (void)r;
}

struct Storage::Impl {
    explicit Impl(std::shared_ptr<Shared> s): sh(std::move(s)) { sh->sessions++; }
    ~Impl()
    {
        check_head_thread();
        sh->sessions--;
        // A transaction left open: its writer rolled back, its snapshots released.
        if (open()) drop_branch();
        release_writer();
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
    // wait_event Lock).
    std::function<void (bool)> on_wait;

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
    struct Waiting {
        const std::function<void (bool)>& f;
        explicit Waiting(const std::function<void (bool)>& fn): f(fn) { if (f) f(true); }
        ~Waiting() { if (f) f(false); }
    };

    // The branch's writer taken: at once when free; else waited for, as
    // PostgreSQL's lock waits (lock_timeout: 55P03). A writer that is a
    // session of this thread can not end while this one waits: 40P01 at once
    // (sessions of one thread, interleaved by their program).
    Expected<void> acquire_writer()
    {
        if (holds_writer) return {};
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
            Waiting waiting(on_wait);
            while (!free()) {
                if (interrupt && interrupt->requested()) {
                    interrupt->clear();   // consumed: the next statement runs
                    return sql_error("57014", "canceling statement due to user request");
                }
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
            Waiting waiting(on_wait);
            sh->writer_waiters++;
            struct Leave {
                uint32_t& n;
                ~Leave() { n--; }
            } leave{sh->writer_waiters};
            while (w.owner) {
                if (interrupt && interrupt->requested()) {
                    interrupt->clear();   // consumed: the next statement runs
                    return sql_error("57014", "canceling statement due to user request");
                }
                auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(10);
                if (bound.count() > 0 && deadline < until) until = deadline;
                sh->fiber_cv.wait_until(lk, until);
                if (w.owner && bound.count() > 0 && std::chrono::steady_clock::now() >= deadline) {
                    return wait_timed_out();
                }
            }
        }
        w.owner = this;
        w.fiber = fibers::this_fiber::get_id();
        holds_writer = true;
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
        SharedPtr<ISWMRStoreReadOnlySnapshot<P>> head;
        auto r = catch_as_error([&]{
            head = sh->oltp->open();
            sh->oltp->flush();
        });
        if (r) {
            if (target > sh->durable) {
                sh->durable = target;
                sh->durable_view = std::move(head);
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
    std::shared_ptr<const Catalog> remote_pair()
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
            auto r = thread_reader(sh->hub);
            auto c = sh->catalog.load();
            auto h = thread_head(*r, *sh->hub);
            if (!sh->catalog_changing.load(std::memory_order_seq_cst) && sh->catalog.load() == c) {
                check_head_thread();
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
    bool is_oltp() const noexcept { return bool(sh->oltp); }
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
    InspectCursorPtr<InspectBlockInfo<P>> inspect_blocks(const CtrID& c)
    {
        if (is_oltp()) {
            auto ro = oview ? oview : sh->oltp->open();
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
    const Catalog& cat() const noexcept { return draft_ ? *draft_ : *cat_; }
    Catalog& wcat()
    {
        if (!draft_) draft_ = std::make_shared<Catalog>(*cat_);
        catalog_touched = true;
        return *draft_;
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
        cat_ = std::move(draft_);
        sh->catalog.store(cat_);
        sh->generation.store(seen_generation);
        committed_version = version;
        catalog_touched = false;
    }

    bool catalog_changed(uint64_t version) const { return catalog_touched || version != committed_version; }

    // The published version taken (a rollback, a refresh).
    void restore_committed()
    {
        draft_.reset();
        cat_ = sh->catalog.load();
        seen_generation = cat_ ? cat_->generation : 0;
        catalog_touched = false;
    }

    // The session's search path (SET search_path): PostgreSQL's default; as
    // it was when the transaction began and at its savepoints.
    std::vector<std::string> path{"$user", "public"};
    std::shared_ptr<TempSchema> temp;   // the session's temporary schema
    uint32_t& next_temp{sh->next_temp};
    std::vector<std::string> txn_path;
    const std::map<std::string, std::string>* settings{};
    // "$user": the session's user (PostgreSQL's: a schema of the user's name, when there is one).
    std::string user() const
    {
        if (settings) {
            if (auto it = settings->find("session_authorization"); it != settings->end()) return it->second;
        }
        return "memoria";
    }
    std::vector<std::vector<std::string>> sp_paths;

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
        if (is_oltp() && !on_home()) {
            if (!pending_head) {
                // No refresh before (a transaction's view dropped): a head of
                // the session's catalog version, or none.
                if (remote_pair() != cat_ || draft_) {
                    pending_head.reset();
                    return sql_error("40001", "could not serialize access due to a concurrent change of the catalog");
                }
            }
            return catch_as_error([&]{
                check_head_thread();
                oview = std::move(pending_head);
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
                oview = sh->durable_view ? sh->durable_view : sh->oltp->open();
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
    Expected<void> writer()
    {
        if (writing()) return {};
        if (MMA_UNLIKELY(!on_home())) return remote_write_error();
        LOGOS_TRY_VOID(acquire_writer());
        if (!view && !oview) {
            LOGOS_TRY_VOID(open_view());
        }
        // The writer begins on the branch's head: what other writers
        // committed since the view is written on, not lost. Their rows are
        // found in the head's containers; a catalog changed since this
        // session's (their DDL) is not: 40001.
        if (view_commits != sh->commits && seen_generation != sh->generation) {
            release_writer();
            return sql_error("40001", "could not serialize access due to concurrent update");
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
                owriter = store::internal::begin(*sh->oltp);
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
        ApiProfileSnapshotID<P> base{};
        std::vector<CtrSharedPtr<CtrReferenceable<P>>> ctrs;
    } read_before;

    // `txn_end`: the transaction's end, its writer released (ROLLBACK TO
    // replaces the branch and keeps both).
    void drop_branch(bool txn_end = true)
    {
        heaps.clear();
        clustereds.clear();
        index_ctrs.clear();
        reset_catalog();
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
        if (++since_pack >= 64) {
            since_pack = 0;
            auto r = catch_as_error([&]{ store->pack(); });
            (void)r;
        }
    }
    uint32_t& since_pack{sh->since_pack};

    // The transaction's savepoints, and every snapshot it committed on its way
    // (marks): dropped when it ends, none of them a master.
    std::vector<std::pair<std::string, decltype(snp)>> savepoints;
    std::vector<decltype(snp)> marks;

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
        LOGOS_TRY(auto h, catch_as_error([&]{ return find<Clustered>(reader(), ctr_id(n)); }));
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
        const uint64_t c = wcat().next_ctr++;
        LOGOS_TRY_VOID(catch_as_error([&]{ memoria::create(wsnp(), Heap(), ctr_id(c)); }));
        LOGOS_TRY(auto o, object(t.oid));
        o.containers.push_back(c);
        LOGOS_TRY(auto bytes, encode(o));
        LOGOS_TRY_VOID(catch_as_error([&]{ objects->update(t.oid, bytes); }));
        // The catalog's table changed in the draft (a version's is not);
        // one not in it (a temporary table) is the session's own.
        const auto k = rel_key(t.schema, t.name);
        if (auto it = cat().tables.find(k); it != cat().tables.end() && it->second->oid == t.oid) wtable(k)->large = c;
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
        LOGOS_TRY(auto h, catch_as_error([&]{ return find<Heap>(reader(), ctr_id(n)); }));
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
        LOGOS_TRY(auto h, catch_as_error([&]{ return find<IndexCtr>(reader(), ctr_id(n)); }));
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
    Expected<std::vector<int64_t>> ids(ICtrApi<IndexCtr, P>& ix, std::span<const Value> vals)
    {
        std::vector<int64_t> r;
        for (const auto& v: vals) {
            if (v.null) return r;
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

    // The table's index containers: (container, columns).
    std::vector<std::pair<uint64_t, std::vector<int>>> index_cols(const Table& t)
    {
        std::vector<std::pair<uint64_t, std::vector<int>>> r;
        for (const auto& u: t.uniques) {
            if (u.ctr && u.ctr != t.ctr) r.emplace_back(u.ctr, u.cols);
        }
        for (const auto& [n, ix]: cat().indexes) {
            if (ix.table == rel_key(t.schema, t.name) && ix.ctr && !ix.unique && !ix.gin) r.emplace_back(ix.ctr, ix.cols);
        }
        return r;
    }

    // The table's GIN indexes (G2).
    std::vector<GinIndex> gin_cols(const Table& t)
    {
        std::vector<GinIndex> r;
        for (const auto& [n, ix]: cat().indexes) {
            if (ix.table != rel_key(t.schema, t.name) || !ix.ctr || !ix.gin) continue;
            const auto oc = gin_opclass(ix.opclass, t.cols[size_t(ix.cols[0])].type.id);
            r.push_back(GinIndex{ix.ctr, ix.cols[0], uint8_t(oc ? *oc : GinOpclass::jsonb_ops), ix.name});
        }
        return r;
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
        if (ix.gin) {
            const auto oc = gin_opclass(ix.opclass, t.cols[size_t(ix.cols[0])].type.id);
            const GinIndex g{ix.ctr, ix.cols[0], uint8_t(oc ? *oc : GinOpclass::jsonb_ops), ix.name};
            for (size_t i = 0; i < rows.first.size(); i++) {
                LOGOS_TRY_VOID(gin_run_add(run, g, rows.first.cell(i, size_t(g.col)), rows.second[i]));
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
        LOGOS_TRY(auto* map, lw::ObjectMap::create(arena, 16));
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
        if (o.next_oid) {
            LOGOS_TRY(auto no, detail::dt_make_int(arena, int64_t(o.next_oid)));
            LOGOS_TRY_VOID(map->put("nextoid", no, arena));
        }
        if (o.datoid) {
            LOGOS_TRY(auto no, detail::dt_make_int(arena, int64_t(o.datoid)));
            LOGOS_TRY_VOID(map->put("datoid", no, arena));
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
        o.keys = nums("keys");
        o.key_names = str("keynames");
        o.next_oid = num("nextoid");
        o.datoid = uint32_t(num("datoid"));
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
        return 'r';
    }

    Expected<U8StringView> dep_key(uint64_t referenced, uint64_t referencing)
    {
        const Value v = Value::of_int(TypeId::int8, int64_t(referenced));
        return tuple_key(std::span<const Value>(&v, 1), int64_t(referencing));
    }

    // An object made: its document (its OID the RID given), its name, the
    // reverse entries of its references.
    Expected<uint64_t> add_object(const ObjDoc& made)
    {
        ObjDoc o = made;
        if (!o.pg_oid) {
            LOGOS_TRY(o.pg_oid, alloc_pg_oid());
        }
        LOGOS_TRY(auto bytes, encode(o));
        LOGOS_TRY(uint64_t oid, catch_as_error([&]{ return objects->append(bytes); }));
        name_pg_oid(oid, o.pg_oid);
        LOGOS_TRY(auto nd, name_doc(oid, o.kind));
        LOGOS_TRY(auto img, key(name_key(o.schema, name_class(o.kind), o.name)));
        LOGOS_TRY(auto r, writ_upsert(*names, img.view(), nd));
        (void)r;
        for (uint64_t ref: o.refs) {
            LOGOS_TRY(auto k, dep_key(ref, oid));
            LOGOS_TRY_VOID(catch_as_error([&]{ depends->upsert(k); }));
        }
        return oid;
    }

    Expected<ObjDoc> object(uint64_t oid)
    {
        std::vector<uint8_t> bytes;
        LOGOS_TRY(bool found, catch_as_error([&]{
            return objects->read(oid, [&](std::span<const uint8_t> row) { bytes.assign(row.begin(), row.end()); });
        }));
        if (!found) {
            return make_error(ErrorCode::CORRUPT_DATA, "no catalog object of OID {}", oid);
        }
        return decode(bytes);
    }

    // An object dropped: its document, its name, its references' reverse entries.
    Expected<void> remove_object(uint64_t oid)
    {
        LOGOS_TRY(auto o, object(oid));
        for (uint64_t ref: o.refs) {
            LOGOS_TRY(auto k, dep_key(ref, oid));
            LOGOS_TRY_VOID(catch_as_error([&]{ depends->remove(k); }));
        }
        LOGOS_TRY(auto img, key(name_key(o.schema, name_class(o.kind), o.name)));
        LOGOS_TRY_VOID(catch_as_error([&]{ names->remove_key(img.view()); }));
        LOGOS_TRY_VOID(catch_as_error([&]{ objects->remove(oid); }));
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
    std::vector<std::pair<char, std::string>> wanted_keys(const Table* t)
    {
        // Sorted (assign_keys compares them with the catalog's, in its order;
        // S-R3: a view's were not, its row type renumbered at each DDL).
        std::vector<std::pair<char, std::string>> r{{'a', ""}, {'t', ""}};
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
            if (nn[i]) r.emplace_back('n', std::format("{}_{}_not_null", t->name, t->cols[i].name));
            if (t->cols[i].default_ && !t->cols[i].identity) r.emplace_back('d', t->cols[i].name);   // an identity's: none (SQ3)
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
        auto one = [&](uint64_t rid, const Table* t) -> Expected<void> {
            live.insert(rid);
            const auto want = wanted_keys(t);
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
                LOGOS_TRY(uint32_t pg, alloc_pg_oid());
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
            return catch_as_error([&]{ objects->update(rid, bytes); });
        };
        for (const auto& [k, t]: c.tables) {
            LOGOS_TRY_VOID(one(t->oid, t.get()));
        }
        for (const auto& [k, v]: c.views) {
            LOGOS_TRY_VOID(one(v.oid, nullptr));
        }
        for (auto it = c.key_oids.begin(); it != c.key_oids.end();) {
            if (live.contains(std::get<0>(it->first))) { ++it; continue; }
            c.key_oid_set.erase(it->second);
            it = c.key_oids.erase(it);
        }
        // The OID counter (S-R9): the database object's (RID 1).
        if (c.next_pg != c.written_next_pg) {
            LOGOS_TRY(auto o, object(1));
            o.next_oid = c.next_pg;
            LOGOS_TRY(auto bytes, encode(o));
            LOGOS_TRY_VOID(catch_as_error([&]{ objects->update(1, bytes); }));
            c.written_next_pg = c.next_pg;
        }
        return {};
    }

    Expected<uint32_t> alloc_pg_oid()
    {
        std::lock_guard lock(key_mutex);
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

Expected<std::unique_ptr<Storage>> Storage::create(std::string oltp_path, bool oltp_temp)
{
    static std::once_flag init;
    std::call_once(init, []{ InitMemoriaExplicit(); });

    std::unique_ptr<Storage> s(new Storage());
    s->impl_ = std::make_unique<Impl>(std::make_shared<Storage::Shared>());
    auto& m = *s->impl_;
    LOGOS_TRY_VOID(catch_as_error([&]{
        if (!oltp_path.empty()) {
            m.sh->path = oltp_path;
            m.sh->oltp_temp = oltp_temp;
            // 4 MiB, grown as the data needs (docs/swmr-file-growth-design.md;
            // A-R7: 64 MiB at once was a server's of many small databases'
            // space each, at the same costs: 300k rows, writers' tps).
            m.sh->oltp = create_oltp_store(U8String(oltp_path), SWMRParams(4));
            m.sh->oltp->set_async(false);
            m.sh->fiber_waits = true;
            m.sh->hub = m.sh->oltp->reader_hub();
            m.owriter = store::internal::begin(*m.sh->oltp);
        }
        else {
            m.store = create_memory_store();
            m.snp = store::internal::branch(*m.store->master());
        }
        memoria::create(m.wsnp(), Objects(), ctr_id(ObjectsCtr));
        memoria::create(m.wsnp(), Names(WritKey::of<Varchar>(), WritDoc()), ctr_id(NamesCtr));
        memoria::create(m.wsnp(), Depends(), ctr_id(DependsCtr));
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
        LOGOS_TRY_VOID(catch_as_error([&]{ m.sh->durable_view = m.sh->oltp->open(); }));
        m.sh->durable = m.sh->commits;
    }
    m.keep_committed(s->version_);
    LOGOS_TRY_VOID(attach_catalog_relations(*s));
    return std::move(s);
}

Expected<std::unique_ptr<Storage>> Storage::open(std::string path, bool oltp)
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
    if (!std::filesystem::exists(path, ec) && oltp) {
        return create(std::move(path));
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
    if (is_oltp) {
        std::unique_ptr<Storage> s(new Storage());
        s->impl_ = std::make_unique<Impl>(std::make_shared<Storage::Shared>());
        auto& m = *s->impl_;
        m.sh->path = std::move(path);
        LOGOS_TRY_VOID(catch_as_error([&]{
            m.sh->oltp = open_oltp_store(U8String(m.sh->path));
            m.sh->oltp->set_async(false);
            m.sh->fiber_waits = true;
            m.sh->hub = m.sh->oltp->reader_hub();
            m.sh->durable_view = m.sh->oltp->open();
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
    s->impl_ = std::make_unique<Impl>(std::make_shared<Storage::Shared>());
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
    LOGOS_TRY_VOID(catch_as_error([&]{ m.sh->oltp->set_cache_bounds(OLTPCacheBounds{writer, domain, reader}); }));
    return true;
}

std::optional<uint64_t> Storage::device_reads()
{
    auto& m = *impl_;
    if (!m.is_oltp() || !m.on_home()) return std::nullopt;
    return m.sh->oltp->device_reads();
}

std::optional<uint64_t> Storage::cache_resident_bytes()
{
    auto& m = *impl_;
    if (!m.is_oltp() || !m.on_home()) return std::nullopt;
    return m.sh->oltp->cache_resident_bytes();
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
    if (m.is_oltp()) {
        // The file is the store: a consistency point if the head is not one.
        impl_->sh->dirty = false;
        StackSuspend suspend;   // a flush waits for an open writer: its statements run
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

Expected<void> Storage::Impl::load()
{
    wcat().tables.clear();
    wcat().indexes.clear();
    wcat().views.clear();
    wcat().schemas.clear();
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

    for (auto& [oid, o]: objs) {
        saw_containers(o);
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
        LOGOS_TRY(auto stmts, parse_sql(o.sql));
        // A table's: its CREATE TABLE and the ALTER TABLEs since (T-h).
        if (stmts.empty() || (stmts.size() != 1 && o.kind != "table")) {
            return make_error(ErrorCode::CORRUPT_DATA, "a catalog object's SQL is not one statement: {}", o.sql);
        }
        const auto& s = *stmts[0];
        if (o.kind == "table") {
            LOGOS_TRY(auto t, table_of(s));
            for (size_t i = 1; i < stmts.size(); i++) {
                if (stmts[i]->kind != ast::SK::alter_table) {
                    return make_error(ErrorCode::CORRUPT_DATA, "table {}: not an ALTER TABLE in its SQL: {}", o.name, stmts[i]->text);
                }
                LOGOS_TRY_VOID(apply_alter(*t, *stmts[i]));
            }
            unqualify_checks(*t);   // written with the names the table had
            t->name = o.name;   // the document's: a rename does not rewrite the SQL
            t->schema = o.schema;
            t->oid = oid;
            t->sql = o.sql;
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
            if (t == wcat().tables.end()) {
                return make_error(ErrorCode::CORRUPT_DATA, "an index of no table: {}", o.sql);
            }
            ix.table = t->first;
            for (const auto& c: s.cols) {
                ix.cols.push_back(t->second->find(c));
            }
            ix.ctr = o.containers.empty() ? 0 : o.containers[0];
            ix.gin = s.object_kind == "gin";
            if (ix.gin && !s.opclasses.empty()) ix.opclass = s.opclasses[0];
            if (ix.unique) {
                t->second->uniques.push_back(UniqueKey{ix.name, ix.cols, ix.ctr});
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
            wcat().views.emplace(rel_key(v.schema, v.name), std::move(v));
        }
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
            LOGOS_TRY_VOID(m.acquire_writer());
        }
        refresh();
        auto r = m.open_view();
        if (!r) {
            m.release_writer();
            return r;
        }
    }
    if (write) return m.writer();
    return {};
}

void Storage::set_lock_timeout(std::chrono::milliseconds lock, std::chrono::milliseconds statement) noexcept
{
    impl_->lock_timeout = lock;
    impl_->stmt_timeout = statement;
}

void Storage::set_wait_hook(std::function<void (bool)> fn)
{
    impl_->on_wait = std::move(fn);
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

bool Storage::refresh()
{
    auto& m = *impl_;
    if (!m.on_home()) {
        // P3.2: the catalog version and the head together.
        if (m.open() || explicit_) return false;
        auto c = m.remote_pair();
        if (c == m.cat_ && !m.draft_) return false;
        m.draft_.reset();
        m.cat_ = std::move(c);
        m.catalog_touched = false;
        m.seen_generation = m.cat_->generation;
        version_++;
        m.committed_version = version_;
        return true;
    }
    if (m.open() || explicit_ || m.seen_generation == m.sh->generation) return false;
    m.restore_committed();
    version_++;
    m.committed_version = version_;
    return true;
}

bool Storage::oltp() const noexcept { return impl_->is_oltp(); }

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
        LOGOS_TRY_VOID(catch_as_error([&]{ m.objects->update(DatabaseOid, bytes); }));
        m.wcat().database_oid = oid;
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

std::unique_ptr<Storage> Storage::session() const
{
    std::unique_ptr<Storage> s(new Storage());
    s->impl_ = std::make_unique<Impl>(impl_->sh);
    s->impl_->restore_committed();
    s->impl_->committed_version = s->version_;
    return s;
}

// kb-anchor: sql.storage.end_statement
Expected<void> Storage::end_statement(bool ok, bool wrote)
{
    if (explicit_) {
        // A statement of a transaction block that changed the catalog: its
        // relations' keys' OIDs now, the ones its later reads and its commit
        // see (S-R10: given at the commit, a read before saw others).
        auto& m = *impl_;
        if (ok && m.writing() && m.catalog_changed(version_) && m.keys_version != version_) {
            LOGOS_TRY_VOID(m.assign_keys());
            m.keys_version = version_;
        }
        return {};
    }
    auto& m = *impl_;
    if (!m.open()) {
        return {};
    }
    // A sequence's state changed: the transaction writes (S2).
    wrote = wrote || m.seq_changed;
    if (!wrote || !m.writing()) {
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
    // The relations' keys' OIDs of a changed catalog (series 6 R1).
    if (ok && m.catalog_changed(version_)) {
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
    if (ok && m.is_oltp()) {
        // The OLTP store's commit (P4): one that changed the catalog is a
        // consistency point at once; one of rows only is made without, and
        // waits for the group's (wait_durable).
        const bool catalog = m.catalog_changed(version_);
        // P3.2: the readers of other threads wait while the head is
        // published before the catalog version that goes with it.
        struct Changing {
            std::atomic<bool>& flag;
            bool on;
            ~Changing() { if (on) flag.store(false, std::memory_order_seq_cst); }
        } changing{m.sh->catalog_changing, catalog};
        if (catalog) m.sh->catalog_changing.store(true, std::memory_order_seq_cst);
        auto r = catch_as_error([&]{
            store::internal::commit(m.owriter, catalog ? ConsistencyPoint::YES : ConsistencyPoint::NO);
        });
        uint64_t seq = 0;
        if (r) {
            seq = ++m.sh->commits;
            if (catalog) {
                auto h = catch_as_error([&]{ return m.sh->oltp->open(); });
                if (h) {
                    m.sh->durable = seq;
                    m.sh->durable_view = std::move(*h);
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
            if (l) m.keep_committed(version_);
            return r;
        }
        if (catalog) {
            m.keep_committed(version_);
            return {};
        }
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
                if (m.sh->branches(m.base) > 1) m.sh->to_drop[m.base] = before;
                else before->drop();
            }
        });
        m.drop_branch();
        if (!r) {
            // The store's state after a failed commit: read again.
            version_++;
            LOGOS_TRY_VOID(m.open_view());
            auto l = m.load();
            m.drop_branch();
            if (l) m.keep_committed(version_);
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

// kb-anchor: sql.storage.savepoint
Expected<void> Storage::savepoint(std::string_view name)
{
    if (!explicit_) {
        return sql_error("25P01", "SAVEPOINT can only be used in transaction blocks");
    }
    auto& m = *impl_;
    if (m.is_oltp()) {
        // The OLTP store has one linear branch: no snapshot to go back to
        // (docs/msqld-parallelism-design.md, P0).
        return sql_error("0A000", "savepoints are not supported by this database's store (OLTP)");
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
        m.snp = store::internal::branch(*mark);
    }));
    return m.reopen();
}

Expected<void> Storage::rollback_to(std::string_view name)
{
    if (!explicit_) {
        return sql_error("25P01", "ROLLBACK TO SAVEPOINT can only be used in transaction blocks");
    }
    auto& m = *impl_;
    auto it = std::find_if(m.savepoints.rbegin(), m.savepoints.rend(), [&](const auto& s) { return s.first == name; });
    if (it == m.savepoints.rend()) {
        return sql_error("3B001", std::format("savepoint \"{}\" does not exist", name));
    }
    // The savepoint stays; the later ones go (their snapshots are marks).
    m.savepoints.erase(it.base(), m.savepoints.end());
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
    return m.load();
}

Expected<void> Storage::release(std::string_view name)
{
    if (!explicit_) {
        return sql_error("25P01", "RELEASE SAVEPOINT can only be used in transaction blocks");
    }
    auto& m = *impl_;
    auto it = std::find_if(m.savepoints.rbegin(), m.savepoints.rend(), [&](const auto& s) { return s.first == name; });
    if (it == m.savepoints.rend()) {
        return sql_error("3B001", std::format("savepoint \"{}\" does not exist", name));
    }
    m.savepoints.erase(std::prev(it.base()), m.savepoints.end());
    m.sp_paths.resize(m.savepoints.size());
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
    impl_->txn_wrote = false;
    impl_->txn_path = impl_->path;
    impl_->sp_paths.clear();
    return {};
}

Expected<void> Storage::commit()
{
    if (!explicit_) {
        return {};
    }
    explicit_ = false;
    const bool wrote = impl_->txn_wrote;
    impl_->txn_wrote = false;
    return end_statement(true, wrote);
}

void Storage::mark_written() noexcept
{
    impl_->txn_wrote = true;
}

Expected<void> Storage::rollback()
{
    if (!explicit_) {
        return {};
    }
    explicit_ = false;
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
    return c;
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
    LOGOS_TRY_VOID(writing());
    auto& m = *impl_;
    q->ctr = m.wcat().next_ctr++;
    LOGOS_TRY_VOID(catch_as_error([&]{ memoria::create(m.wsnp(), Heap(), ctr_id(q->ctr)); }));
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
    LOGOS_TRY_VOID(writing());
    auto& m = *impl_;
    auto it = m.wcat().sequences.find(key);
    if (it == m.wcat().sequences.end()) return make_error(ErrorCode::INVALID_ARGUMENT, "no sequence {}", key);
    LOGOS_TRY(auto o, m.object(it->second->oid));
    o.sql = q->sql;
    LOGOS_TRY(auto bytes, Impl::encode(o));
    LOGOS_TRY_VOID(catch_as_error([&]{ m.objects->update(q->oid, bytes); }));
    it->second = std::move(q);
    version_++;
    return {};
}

Expected<void> Storage::relink_sequence(std::string_view key, uint64_t owner, int16_t owner_col,
                                        std::vector<std::pair<uint64_t, int16_t>> defaults, bool identity)
{
    LOGOS_TRY_VOID(writing());
    auto& m = *impl_;
    auto it = m.wcat().sequences.find(key);
    if (it == m.wcat().sequences.end()) return make_error(ErrorCode::INVALID_ARGUMENT, "no sequence {}", key);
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
    LOGOS_TRY_VOID(catch_as_error([&]{ m.objects->update(q->oid, bytes); }));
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
    LOGOS_TRY_VOID(writing());
    auto& m = *impl_;
    auto it = m.wcat().sequences.find(key);
    if (it == m.wcat().sequences.end()) return make_error(ErrorCode::INVALID_ARGUMENT, "no sequence {}", key);
    const uint64_t c = it->second->ctr;
    // Its state in the transaction's cache goes with it (S-R2: the commit
    // wrote it to the dropped heap: XX000).
    m.seq_cache.erase(it->second->oid);
    m.heaps.erase(c);
    LOGOS_TRY_VOID(catch_as_error([&]{ m.wsnp()->drop_ctr(ctr_id(c)); }));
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
            while (j < w.size() && (text[i + j] | 0x20) == w[j]) j++;
            if (j == w.size()) return true;
        }
        return false;
    };
    m.views_seq = std::ranges::any_of(c->views, [&](const auto& kv) {
        return has(kv.second.sql, "nextval") || has(kv.second.sql, "setval");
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

Expected<void> Storage::create_table(std::shared_ptr<Table> t)
{
    LOGOS_TRY_VOID(writing());   // a write's statement began the writer; else here
    auto& m = *impl_;
    if (t->uniques.size() > MaxUniqueKeys) {
        return sql_error("54011", std::format("tables can have at most {} unique keys", MaxUniqueKeys));
    }
    t->ctr = m.wcat().next_ctr++;
    t->size_hint = 1;
    t->cluster = cluster_column(*t);
    if (t->cluster >= 0) {
        LOGOS_TRY_VOID(catch_as_error([&]{ memoria::create(m.wsnp(), Clustered(), ctr_id(t->ctr)); }));
    }
    else {
        LOGOS_TRY_VOID(catch_as_error([&]{ memoria::create(m.wsnp(), Heap(), ctr_id(t->ctr)); }));
    }
    ObjDoc o{.kind = "table", .name = t->name, .schema = t->schema, .tablespace = DefaultTablespaceOid,
             .refs = {t->schema, DefaultTablespaceOid}, .containers = {t->ctr}, .sql = t->sql};
    for (size_t k = 0; k < t->uniques.size(); k++) {
        t->uniques[k].ctr = 0;
        if (k == 0 && t->cluster >= 0) {
            t->uniques[k].ctr = t->ctr;   // the table is its primary key's index
        }
        else if (indexable(*t, t->uniques[k].cols)) {
            t->uniques[k].ctr = m.wcat().next_ctr++;
            LOGOS_TRY_VOID(catch_as_error([&]{ memoria::create(m.wsnp(), IndexCtr(), ctr_id(t->uniques[k].ctr)); }));
        }
        o.containers.push_back(t->uniques[k].ctr);
    }
    LOGOS_TRY(t->oid, m.add_object(o));
    m.wcat().tables[rel_key(t->schema, t->name)] = std::move(t);
    version_++;
    return {};
}

Expected<void> Storage::drop_table(std::string_view name)
{
    LOGOS_TRY_VOID(writing());   // a write's statement began the writer; else here
    auto& m = *impl_;
    auto it = m.wcat().tables.find(name);
    // Its indexes first: they refer to it.
    for (auto ix = m.wcat().indexes.begin(); ix != m.wcat().indexes.end();) {
        if (ix->second.table == name) {
            if (ix->second.ctr) {
                m.index_ctrs.erase(ix->second.ctr);
                const uint64_t ic = ix->second.ctr;
                LOGOS_TRY_VOID(catch_as_error([&]{ m.wsnp()->drop_ctr(ctr_id(ic)); }));
            }
            LOGOS_TRY_VOID(m.remove_object(ix->second.oid));
            ix = m.wcat().indexes.erase(ix);
        }
        else {
            ++ix;
        }
    }
    LOGOS_TRY(auto o, m.object(it->second->oid));
    std::vector<uint64_t> dropped;
    for (uint64_t c: o.containers) {
        if (!c || std::ranges::find(dropped, c) != dropped.end()) continue;
        dropped.push_back(c);
        m.heaps.erase(c);
        m.clustereds.erase(c);
        m.index_ctrs.erase(c);
        LOGOS_TRY_VOID(catch_as_error([&]{ m.wsnp()->drop_ctr(ctr_id(c)); }));
    }
    LOGOS_TRY_VOID(m.remove_object(it->second->oid));
    m.wcat().tables.erase(it);
    version_++;
    return {};
}

namespace {

std::string index_sql(const Index& ix, const Table& t, std::string_view schema)
{
    std::string sql = std::format("CREATE {}INDEX {} ON {}.{} {}(", ix.unique ? "UNIQUE " : "", sql_ident(ix.name),
                                  sql_ident(schema), sql_ident(t.name), ix.gin ? "USING gin " : "");
    for (size_t i = 0; i < ix.cols.size(); i++) sql += (i ? ", " : "") + sql_ident(t.cols[size_t(ix.cols[i])].name);
    if (ix.gin && !ix.opclass.empty()) sql += " " + ix.opclass;
    return sql + ")";
}

}

Expected<void> Storage::redefine(std::string_view key, std::shared_ptr<Table> nt)
{
    LOGOS_TRY_VOID(writing());   // a write's statement began the writer; else here
    auto& m = *impl_;
    auto it = m.wcat().tables.find(key);
    LOGOS_TRY(auto o, m.object(nt->oid));
    o.sql = nt->sql;
    LOGOS_TRY(auto bytes, Impl::encode(o));
    LOGOS_TRY_VOID(catch_as_error([&]{ m.objects->update(nt->oid, bytes); }));
    // Its indexes' SQL names its columns: written again (a column renamed).
    const std::string schema = schema_name(nt->schema);
    for (auto& [ik, ix]: m.wcat().indexes) {
        if (ix.table != key) continue;
        ix.sql = index_sql(ix, *nt, schema);
        LOGOS_TRY(auto io, m.object(ix.oid));
        io.sql = ix.sql;
        LOGOS_TRY(auto ib, Impl::encode(io));
        LOGOS_TRY_VOID(catch_as_error([&]{ m.objects->update(ix.oid, ib); }));
    }
    it->second = std::move(nt);
    version_++;
    return {};
}

Expected<void> Storage::rebuild(std::string_view key, std::shared_ptr<Table> nt, size_t n,
                                const std::function<void (size_t, Row&)>& row_at,
                                std::span<const int64_t> rids)
{
    LOGOS_TRY_VOID(writing());   // a write's statement began the writer; else here
    auto& m = *impl_;
    const std::string k(key);
    auto old = m.wcat().tables.find(k)->second;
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
            c = nt->find(old->cols[size_t(c)].name);
            all &= c >= 0;
        }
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
            LOGOS_TRY_VOID(catch_as_error([&]{ m.wsnp()->drop_ctr(ctr_id(ic)); }));
        }
        m.wcat().indexes.erase(i);
    }
    // The table's own containers.
    LOGOS_TRY(auto o, m.object(old->oid));
    std::vector<uint64_t> dropped;
    for (uint64_t c: o.containers) {
        if (!c || std::ranges::find(dropped, c) != dropped.end()) continue;
        dropped.push_back(c);
        m.heaps.erase(c);
        m.clustereds.erase(c);
        m.index_ctrs.erase(c);
        LOGOS_TRY_VOID(catch_as_error([&]{ m.wsnp()->drop_ctr(ctr_id(c)); }));
    }

    // The new definition's containers, as CREATE TABLE's (its own keys only).
    std::erase_if(nt->uniques, [&](const UniqueKey& u) { return std::ranges::find(ix_names, u.name) != ix_names.end(); });
    nt->ctr = m.wcat().next_ctr++;
    nt->size_hint = 1;
    nt->large = 0;
    nt->cluster = cluster_column(*nt);
    if (nt->cluster >= 0) {
        LOGOS_TRY_VOID(catch_as_error([&]{ memoria::create(m.wsnp(), Clustered(), ctr_id(nt->ctr)); }));
    }
    else {
        LOGOS_TRY_VOID(catch_as_error([&]{ memoria::create(m.wsnp(), Heap(), ctr_id(nt->ctr)); }));
    }
    o.containers = {nt->ctr};
    for (size_t u = 0; u < nt->uniques.size(); u++) {
        nt->uniques[u].ctr = 0;
        if (u == 0 && nt->cluster >= 0) {
            nt->uniques[u].ctr = nt->ctr;
        }
        else if (indexable(*nt, nt->uniques[u].cols)) {
            nt->uniques[u].ctr = m.wcat().next_ctr++;
            LOGOS_TRY_VOID(catch_as_error([&]{ memoria::create(m.wsnp(), IndexCtr(), ctr_id(nt->uniques[u].ctr)); }));
        }
        o.containers.push_back(nt->uniques[u].ctr);
    }
    o.sql = nt->sql;
    LOGOS_TRY(auto bytes, Impl::encode(o));
    LOGOS_TRY_VOID(catch_as_error([&]{ m.objects->update(nt->oid, bytes); }));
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
            ix.ctr = m.wcat().next_ctr++;
            LOGOS_TRY_VOID(catch_as_error([&]{ memoria::create(m.wsnp(), IndexCtr(), ctr_id(ix.ctr)); }));
            LOGOS_TRY(auto rows, read(*nt));
            LOGOS_TRY_VOID(m.index_fill(ix, *nt, rows));
        }
        LOGOS_TRY(auto io, m.object(ix.oid));
        io.sql = ix.sql;
        io.containers = {ix.ctr};
        LOGOS_TRY(auto ib, Impl::encode(io));
        LOGOS_TRY_VOID(catch_as_error([&]{ m.objects->update(ix.oid, ib); }));
        if (ix.unique) nt->uniques.push_back(UniqueKey{ix.name, ix.cols, ix.ctr});
        m.wcat().indexes.emplace(rel_key(ix.schema, ix.name), std::move(ix));
    }
    version_++;
    return {};
}

Expected<void> Storage::truncate(Table& t)
{
    LOGOS_TRY_VOID(writing());   // a write's statement began the writer; else here
    auto& m = *impl_;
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
            m.wsnp()->drop_ctr(ctr_id(c));
            memoria::create(m.wsnp(), IndexCtr(), ctr_id(c));
        }));
    }
    version_++;
    return {};
}

Expected<void> Storage::create_index(Index ix)
{
    LOGOS_TRY_VOID(writing());   // a write's statement began the writer; else here
    auto& m = *impl_;
    auto t = m.wtable(ix.table);   // its unique keys change: the draft's own
    if (indexable(*t, ix.cols)) {
        // The container, filled from the rows there.
        ix.ctr = m.wcat().next_ctr++;
        LOGOS_TRY_VOID(catch_as_error([&]{ memoria::create(m.wsnp(), IndexCtr(), ctr_id(ix.ctr)); }));
        // The rows read first: the scan does not run under writes. Their keys
        // sorted, one batch (C7).
        LOGOS_TRY(auto rows, read(*t));
        LOGOS_TRY_VOID(m.index_fill(ix, *t, rows));
    }
    ix.schema = t->schema;
    ObjDoc o{.kind = "index", .name = ix.name, .schema = ix.schema, .tablespace = DefaultTablespaceOid,
             .refs = {ix.schema, DefaultTablespaceOid, t->oid}, .containers = {ix.ctr}, .sql = ix.sql};
    LOGOS_TRY(ix.oid, m.add_object(o));
    if (ix.unique) {
        t->uniques.push_back(UniqueKey{ix.name, ix.cols, ix.ctr});
    }
    m.wcat().indexes.emplace(rel_key(ix.schema, ix.name), std::move(ix));
    version_++;
    return {};
}

Expected<void> Storage::drop_index(std::string_view name)
{
    LOGOS_TRY_VOID(writing());   // a write's statement began the writer; else here
    auto& m = *impl_;
    auto it = m.wcat().indexes.find(name);
    if (it->second.unique) {
        auto& u = m.wtable(it->second.table)->uniques;
        std::erase_if(u, [&](const UniqueKey& k) { return k.name == it->second.name; });
    }
    if (it->second.ctr) {
        const uint64_t ic = it->second.ctr;
        m.index_ctrs.erase(ic);
        LOGOS_TRY_VOID(catch_as_error([&]{ m.wsnp()->drop_ctr(ctr_id(ic)); }));
    }
    LOGOS_TRY_VOID(m.remove_object(it->second.oid));
    m.wcat().indexes.erase(it);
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
    LOGOS_TRY(auto refs, m.ids(*m.depends, std::span<const Value>(&key, 1)));
    for (int64_t ref: refs) {
        for (const auto& [n, v]: m.cat().views) {
            if (v.oid == uint64_t(ref)) r.emplace_back(n, v.oid);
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
    LOGOS_TRY_VOID(writing());   // a write's statement began the writer; else here
    auto& m = *impl_;
    LOGOS_TRY(auto oid, m.add_object(ObjDoc{.kind = "schema", .name = std::string(name), .refs = {DatabaseOid}}));
    m.wcat().schemas.emplace(std::string(name), oid);
    version_++;
    return {};
}

Expected<void> Storage::drop_schema(std::string_view name)
{
    LOGOS_TRY_VOID(writing());   // a write's statement began the writer; else here
    auto& m = *impl_;
    auto it = m.wcat().schemas.find(name);
    LOGOS_TRY_VOID(m.remove_object(it->second));
    m.wcat().schemas.erase(it);
    version_++;
    return {};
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
        for (const auto& [c, cols]: m.index_cols(*t->second)) ixs.push_back(c);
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
            auto cur = m.inspect_blocks(ctr_id(c));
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
    if (t == impl_->temp) return;
    impl_->temp = std::move(t);
    version_++;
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
    LOGOS_TRY_VOID(writing());   // a write's statement began the writer; else here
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
    LOGOS_TRY_VOID(writing());   // a write's statement began the writer; else here
    auto& m = *impl_;
    uint64_t oid = 0, schema = 0;
    if (auto t = m.wcat().tables.find(key); t != m.wcat().tables.end()) oid = t->second->oid, schema = t->second->schema;
    else if (auto v = m.wcat().views.find(key); v != m.wcat().views.end()) oid = v->second.oid, schema = v->second.schema;
    else if (auto i = m.wcat().indexes.find(key); i != m.wcat().indexes.end()) oid = i->second.oid, schema = i->second.schema;
    else if (auto q = m.wcat().sequences.find(key); q != m.wcat().sequences.end()) oid = q->second->oid, schema = q->second->schema;
    if (!oid) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "no relation {}", key);
    }
    const std::string from_key(key);
    const std::string dest(to);
    const std::string dest_key = rel_key(schema, dest);
    const std::string schema_text = schema_name(schema);
    LOGOS_TRY(auto readers, dependents(from_key));

    // Its document and its name.
    LOGOS_TRY(auto o, m.object(oid));
    const std::string from = o.name;
    LOGOS_TRY(auto old_key, Impl::key(name_key(o.schema, Impl::name_class(o.kind), o.name)));
    LOGOS_TRY_VOID(catch_as_error([&]{ m.names->remove_key(old_key.view()); }));
    o.name = dest;
    LOGOS_TRY(auto nd, m.name_doc(oid, o.kind));
    LOGOS_TRY(auto new_key, Impl::key(name_key(o.schema, Impl::name_class(o.kind), o.name)));
    LOGOS_TRY(auto r, writ_upsert(*m.names, new_key.view(), nd));
    (void)r;
    LOGOS_TRY(auto bytes, Impl::encode(o));
    LOGOS_TRY_VOID(catch_as_error([&]{ m.objects->update(oid, bytes); }));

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
        auto& v = m.wcat().views.at(vkey);
        LOGOS_TRY(auto sql, rewrite_view_refs(v.sql, [&](const ast::TableRef& r) -> std::optional<std::string> {
            if (r.schema != schema_text || r.name != from) return std::nullopt;
            return quote_ident(schema_text) + "." + quote_ident(dest) + (r.alias.empty() ? " " + quote_ident(from) : std::string());
        }));
        LOGOS_TRY(auto vo, m.object(v.oid));
        vo.sql = sql;
        LOGOS_TRY(auto vb, Impl::encode(vo));
        LOGOS_TRY_VOID(catch_as_error([&]{ m.objects->update(v.oid, vb); }));
        LOGOS_TRY(auto stmts, parse_sql(sql));
        v.sql = sql;
        v.query = stmts[0]->query;
    }
    version_++;
    return {};
}

Expected<void> Storage::create_view(View v)
{
    LOGOS_TRY_VOID(writing());   // a write's statement began the writer; else here
    auto& m = *impl_;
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

Expected<void> Storage::replace_view(std::string_view key, View v)
{
    LOGOS_TRY_VOID(writing());   // a write's statement began the writer; else here
    auto& m = *impl_;
    auto it = m.wcat().views.find(key);
    if (it == m.wcat().views.end()) return sql_error("42P01", std::format("relation \"{}\" does not exist", v.name));
    const uint64_t oid = it->second.oid;
    LOGOS_TRY(auto o, m.object(oid));
    for (uint64_t ref: o.refs) {
        LOGOS_TRY(auto k, m.dep_key(ref, oid));
        LOGOS_TRY_VOID(catch_as_error([&]{ m.depends->remove(k); }));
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
    LOGOS_TRY_VOID(catch_as_error([&]{ m.objects->update(oid, bytes); }));
    for (uint64_t ref: o.refs) {
        LOGOS_TRY(auto k, m.dep_key(ref, oid));
        LOGOS_TRY_VOID(catch_as_error([&]{ m.depends->upsert(k); }));
    }
    View& w = it->second;
    w.cols = std::move(v.cols);
    w.sql = sql;
    w.query = stmts[0]->query;
    version_++;
    return {};
}

Expected<void> Storage::drop_view(std::string_view key)
{
    LOGOS_TRY_VOID(writing());   // a write's statement began the writer; else here
    auto& m = *impl_;
    auto it = m.wcat().views.find(key);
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

Expected<void> Storage::scan(const Table& t, const std::span<const int64_t>* ids, const std::function<Expected<bool> (int64_t, RowRef)>& fn,
                             const std::vector<uint8_t>* used, uint64_t from)
{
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
    if (t.cluster < 0) return false;
    const size_t k = size_t(t.cluster);
    return old[k].i != row[k].i;
}

Expected<int64_t> Storage::insert(Table& t, const Row& row)
{
    return put(t, std::nullopt, row, nullptr);
}

Expected<int64_t> Storage::update(Table& t, int64_t rid, const Row& row, const Row& old)
{
    return put(t, rid, row, &old);
}

// A row written: a new one (no rid) or one replaced; the indexes follow. Its RID.
Expected<int64_t> Storage::put(Table& t, std::optional<int64_t> rid, const Row& row, const Row* old)
{
    LOGOS_TRY_VOID(writing());   // a write's statement began the writer; else here
    auto& m = *impl_;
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
    Row nvals, ovals;
    for (const auto& [ctr, cols]: m.index_cols(t)) {
        nvals.resize(cols.size());
        ovals.resize(cols.size());
        bool same_key = old != nullptr && !moved;
        for (size_t c = 0; c < cols.size(); c++) {
            nvals[c] = row[size_t(cols[c])];
            if (old) {
                ovals[c] = (*old)[size_t(cols[c])];
                same_key = same_key && ovals[c].null == nvals[c].null
                           && (nvals[c].null || (compare(ovals[c], nvals[c]) == 0 && ovals[c].s == nvals[c].s));
            }
        }
        if (same_key) continue;
        if (old) {
            LOGOS_TRY_VOID(m.index_remove(ctr, ovals, *rid));
        }
        LOGOS_TRY_VOID(m.index_add(ctr, nvals, new_rid));
    }
    for (const auto& g: m.gin_cols(t)) {
        const Value& nv = row[size_t(g.col)];
        if (old && !moved) {
            const Value& ov = (*old)[size_t(g.col)];
            if (ov.null == nv.null && (nv.null || (compare(ov, nv) == 0 && ov.s == nv.s))) continue;
        }
        if (old) {
            LOGOS_TRY_VOID(m.gin_remove(g, (*old)[size_t(g.col)], *rid));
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
        return *rid;
    }
    // A new row: the heap gives its RID, the one the indexes were given.
    LOGOS_TRY(uint64_t given, catch_as_error([&]{ return h->append(bytes); }));
    if (int64_t(given) != new_rid) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "table {}: the row's RID is {}, not {}", t.name, given, new_rid);
    }
    m.rids_given(t.ctr, new_rid + 1);
    t.size_hint = new_rid + 1;
    return new_rid;
}

Expected<void> Storage::append_rows(Table& t, size_t n, const std::function<void (size_t, Row&)>& row_at)
{
    LOGOS_TRY_VOID(writing());   // a write's statement began the writer; else here
    auto& m = *impl_;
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
            const auto& cols = ixs[x].second;
            vals.resize(cols.size());
            for (size_t c = 0; c < cols.size(); c++) vals[c] = row[size_t(cols[c])];
            LOGOS_TRY_VOID(m.key_run_add(runs[x], vals, rid));
        }
        for (size_t x = 0; x < gins.size(); x++) {
            LOGOS_TRY_VOID(m.gin_run_add(gin_runs[x], gins[x], row[size_t(gins[x].col)], rid));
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
    const bool tree = q.mode == GinQuery::Mode::tree;
    std::vector<std::vector<int64_t>> per_entry;
    std::vector<int64_t> r;
    for (size_t i = 0; i < q.entries.size(); i++) {
        const Value key = Value::of_text(TypeId::bytea, q.entries[i]);
        LOGOS_TRY(auto ids, m.ids(*ix, std::span<const Value>(&key, 1)));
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
    if (!tree) return r;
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
    auto r = impl_->index_cols(t);
    if (t.cluster >= 0) r.insert(r.begin(), {t.ctr, t.uniques[0].cols});   // the table, by its key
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

Expected<void> Storage::remove(const Table& t, int64_t rowid, const Row& old)
{
    LOGOS_TRY_VOID(writing());   // a write's statement began the writer; else here
    auto& m = *impl_;
    Row vals;
    for (const auto& [ctr, cols]: m.index_cols(t)) {
        vals.resize(cols.size());
        for (size_t c = 0; c < cols.size(); c++) vals[c] = old[size_t(cols[c])];
        LOGOS_TRY_VOID(m.index_remove(ctr, vals, rowid));
    }
    for (const auto& g: m.gin_cols(t)) {
        LOGOS_TRY_VOID(m.gin_remove(g, old[size_t(g.col)], rowid));
    }
    LOGOS_TRY(auto moved, m.moved_of(t, rowid));
    if (t.cluster >= 0) {
        LOGOS_TRY(auto* c, m.clustered(t.ctr));
        LOGOS_TRY(bool there, catch_as_error([&]{ return c->remove(rowid); }));
        if (there) t.size_hint--;
        return m.drop_moved(t, moved);
    }
    LOGOS_TRY(auto* h, m.heap(t.ctr));
    LOGOS_TRY_VOID(catch_as_error([&]{ (void)h->remove(uint64_t(rowid)); }));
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
    s->impl_ = std::make_unique<Storage::Impl>(std::make_shared<Storage::Shared>());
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

}
