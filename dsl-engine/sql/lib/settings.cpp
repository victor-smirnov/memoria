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

#include "settings.hpp"
#include "ts_objects.hpp"

#include <memoria/sql/timezone.hpp>
#include "engine.hpp"
#include <memoria/sql/database.hpp>

#include <algorithm>
#include <array>
#include <map>
#include <memory>
#include <mutex>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <format>
#include <optional>

namespace memoria::sql {

namespace {

using K = ParamDef::Kind;

bool iequal(std::string_view a, std::string_view b)
{
    return std::ranges::equal(a, b, [](char x, char y) { return std::tolower(uint8_t(x)) == std::tolower(uint8_t(y)); });
}

// DateStyle: the output style ISO and the input order MDY are what the engine
// reads and writes; PostgreSQL's spellings of them.
constexpr std::array<std::string_view, 5> DateStyles{"ISO, MDY", "ISO", "MDY", "ISO,MDY", "MDY, ISO"};
constexpr std::array<std::string_view, 2> Utf8{"UTF8", "UNICODE"};
constexpr std::array<std::string_view, 1> Postgres{"postgres"};
constexpr std::array<std::string_view, 3> On{"on", "true", "1"};
constexpr std::array<std::string_view, 3> Off{"off", "false", "0"};
constexpr std::array<std::string_view, 1> Hex{"hex"};
constexpr std::array<std::string_view, 1> C{"C"};
constexpr std::array<std::string_view, 4> Isolation{"serializable", "repeatable read", "read committed", "read uncommitted"};
constexpr std::array<std::string_view, 9> MessageLevels{"debug5", "debug4", "debug3", "debug2", "debug1", "log", "notice", "warning", "error"};
constexpr std::array<std::string_view, 3> Exclusion{"partition", "on", "off"};
constexpr std::array<std::string_view, 10> IcuValidation{"disabled", "debug5", "debug4", "debug3", "debug2", "debug1", "log", "notice", "warning", "error"};
constexpr std::array<std::string_view, 3> PlanCacheModes{"auto", "force_generic_plan", "force_custom_plan"};
constexpr std::array<std::string_view, 3> VariableConflicts{"error", "use_variable", "use_column"};
constexpr std::array<std::string_view, 2> Compressions{"pglz", "lz4"};
constexpr std::array<std::string_view, 3> ReplicationRoles{"origin", "replica", "local"};
constexpr std::array<std::string_view, 5> SyncCommit{"local", "remote_write", "remote_apply", "on", "off"};
constexpr std::array<std::string_view, 1> TableAms{"heap"};
constexpr std::array<std::string_view, 2> XmlOptions{"content", "document"};
constexpr double IntMax = 2147483647.0;
constexpr double DblMax = 1.79769313486231570815e+308;
using U = ParamDef::Unit;

// The planner's and the executor's settings of PostgreSQL (enable_*, costs,
// memory, parallelism) are kept and shown, as scripts and tests set them; the
// engine's plans do not read them (docs/sql-testing-plan.md, V3).
//
// The engine runs one transaction at a time (msqld's transaction lock): every
// isolation level asked for is had, and it is shown as asked.
constexpr std::array Params{
    ParamDef{"application_name", "", K::any, true},
    // PB5: autovacuum's (PGC_SIGHUP, PostgreSQL 19's defaults; the engine keeps
    // no dead rows: none read). pg-boss reads the thresholds.
    ParamDef{"autovacuum", "on", K::boolean, false, {}, U::none, 0, 0, true},
    ParamDef{"autovacuum_analyze_scale_factor", "0.1", K::real, false, {}, U::none, 0, 100, true},
    ParamDef{"autovacuum_analyze_threshold", "50", K::integer, false, {}, U::none, 0, IntMax, true},
    ParamDef{"autovacuum_max_workers", "3", K::integer, false, {}, U::none, 1, 262143, true},
    ParamDef{"autovacuum_naptime", "1min", K::integer, false, {}, U::s, 1, 2147483, true},
    ParamDef{"autovacuum_vacuum_cost_limit", "-1", K::integer, false, {}, U::none, -1, 10000, true},
    ParamDef{"autovacuum_vacuum_insert_scale_factor", "0.2", K::real, false, {}, U::none, 0, 100, true},
    ParamDef{"autovacuum_vacuum_insert_threshold", "1000", K::integer, false, {}, U::none, -1, IntMax, true},
    ParamDef{"autovacuum_vacuum_max_threshold", "100000000", K::integer, false, {}, U::none, -1, IntMax, true},
    ParamDef{"autovacuum_vacuum_scale_factor", "0.2", K::real, false, {}, U::none, 0, 100, true},
    ParamDef{"autovacuum_vacuum_threshold", "50", K::integer, false, {}, U::none, 0, IntMax, true},
    ParamDef{"bytea_output", "hex", K::one_of, false, Hex},
    ParamDef{"check_function_bodies", "on", K::boolean, false},
    ParamDef{"client_encoding", "UTF8", K::one_of, true, Utf8},
    ParamDef{"client_min_messages", "notice", K::enumeration, false, MessageLevels},
    ParamDef{"constraint_exclusion", "partition", K::enumeration, false, Exclusion},
    ParamDef{"cpu_index_tuple_cost", "0.005", K::real, false, {}, U::none, 0, DblMax},
    ParamDef{"cpu_operator_cost", "0.0025", K::real, false, {}, U::none, 0, DblMax},
    ParamDef{"cpu_tuple_cost", "0.01", K::real, false, {}, U::none, 0, DblMax},
    ParamDef{"DateStyle", "ISO, MDY", K::one_of, true, DateStyles},
    ParamDef{"deadlock_timeout", "1s", K::integer, false, {}, U::ms, 1, IntMax},   // G13: an advisory lock's wait
    ParamDef{"default_statistics_target", "100", K::integer, false, {}, U::none, 1, 10000},
    // pg_dump's (docs/sql-pg-dump-design.md): set by a dump's header, read by nothing.
    ParamDef{"default_table_access_method", "heap", K::enumeration, false, TableAms},
    ParamDef{"default_tablespace", "", K::any, false},
    ParamDef{"default_toast_compression", "pglz", K::enumeration, false, Compressions},
    ParamDef{"default_transaction_deferrable", "off", K::boolean, false},
    ParamDef{"default_transaction_isolation", "serializable", K::enumeration, false, Isolation},
    ParamDef{"default_transaction_read_only", "off", K::one_of, true, Off},
    // FTS2: to_tsvector's and to_tsquery's configuration (initdb's for the
    // locales C, POSIX and C.UTF-8: english).
    ParamDef{"default_text_search_config", "pg_catalog.english", K::ts_config, false},
    ParamDef{"effective_cache_size", "4GB", K::integer, false, {}, U::blocks, 1, IntMax},
    ParamDef{"enable_async_append", "on", K::boolean, false},
    ParamDef{"enable_bitmapscan", "on", K::boolean, false},
    ParamDef{"enable_distinct_reordering", "on", K::boolean, false},
    ParamDef{"enable_gathermerge", "on", K::boolean, false},
    ParamDef{"enable_group_by_reordering", "on", K::boolean, false},
    ParamDef{"enable_hashagg", "on", K::boolean, false},
    ParamDef{"enable_hashjoin", "on", K::boolean, false},
    ParamDef{"enable_incremental_sort", "on", K::boolean, false},
    ParamDef{"enable_indexonlyscan", "on", K::boolean, false},
    ParamDef{"enable_indexscan", "on", K::boolean, false},
    ParamDef{"enable_material", "on", K::boolean, false},
    ParamDef{"enable_memoize", "on", K::boolean, false},
    ParamDef{"enable_mergejoin", "on", K::boolean, false},
    ParamDef{"enable_nestloop", "on", K::boolean, false},
    ParamDef{"enable_parallel_append", "on", K::boolean, false},
    ParamDef{"enable_parallel_hash", "on", K::boolean, false},
    ParamDef{"enable_partition_pruning", "on", K::boolean, false},
    ParamDef{"enable_partitionwise_aggregate", "off", K::boolean, false},
    ParamDef{"enable_partitionwise_join", "off", K::boolean, false},
    ParamDef{"enable_presorted_aggregate", "on", K::boolean, false},
    ParamDef{"enable_self_join_elimination", "on", K::boolean, false},
    ParamDef{"enable_seqscan", "on", K::boolean, false},
    ParamDef{"enable_sort", "on", K::boolean, false},
    ParamDef{"enable_tidscan", "on", K::boolean, false},
    ParamDef{"extra_float_digits", "1", K::integer, false, {}, U::none, -15, 3},
    ParamDef{"from_collapse_limit", "8", K::integer, false, {}, U::none, 1, IntMax},
    ParamDef{"geqo_threshold", "12", K::integer, false, {}, U::none, 2, IntMax},
    ParamDef{"icu_validation_level", "warning", K::enumeration, false, IcuValidation},   // G15
    ParamDef{"idle_in_transaction_session_timeout", "0", K::integer, false, {}, U::ms, 0, IntMax},
    ParamDef{"in_hot_standby", "off", K::fixed, true},
    ParamDef{"integer_datetimes", "on", K::fixed, true},
    ParamDef{"IntervalStyle", "postgres", K::one_of, true, Postgres},
    ParamDef{"is_superuser", "on", K::fixed, true},
    ParamDef{"jit", "off", K::boolean, false},
    ParamDef{"jit_above_cost", "100000", K::real, false, {}, U::none, -1, DblMax},
    ParamDef{"jit_inline_above_cost", "500000", K::real, false, {}, U::none, -1, DblMax},
    ParamDef{"jit_optimize_above_cost", "500000", K::real, false, {}, U::none, -1, DblMax},
    ParamDef{"join_collapse_limit", "8", K::integer, false, {}, U::none, 1, IntMax},
    ParamDef{"lc_messages", "C", K::one_of, false, C},
    ParamDef{"lc_monetary", "C", K::one_of, false, C},
    ParamDef{"lc_numeric", "C", K::one_of, false, C},
    ParamDef{"lc_time", "C", K::one_of, false, C},
    ParamDef{"lock_timeout", "0", K::integer, false, {}, U::ms, 0, IntMax},
    ParamDef{"maintenance_work_mem", "64MB", K::integer, false, {}, U::kB, 1024, IntMax},
    ParamDef{"max_connections", "100", K::fixed, false},   // msqld's --max-connections (X-R7)
    ParamDef{"max_identifier_length", "63", K::fixed, false},
    ParamDef{"max_parallel_maintenance_workers", "2", K::integer, false, {}, U::none, 0, 1024},
    ParamDef{"max_parallel_workers", "8", K::integer, false, {}, U::none, 0, 1024},
    ParamDef{"max_parallel_workers_per_gather", "2", K::integer, false, {}, U::none, 0, 1024},
    ParamDef{"min_parallel_index_scan_size", "512kB", K::integer, false, {}, U::blocks, 0, 715827882},
    ParamDef{"min_parallel_table_scan_size", "8MB", K::integer, false, {}, U::blocks, 0, 715827882},
    ParamDef{"parallel_leader_participation", "on", K::boolean, false},
    ParamDef{"parallel_setup_cost", "1000", K::real, false, {}, U::none, 0, DblMax},
    ParamDef{"parallel_tuple_cost", "0.1", K::real, false, {}, U::none, 0, DblMax},
    // R1 (docs/sql-fts-extensions-design.md): pg_trgm's, the module built in.
    ParamDef{"pg_trgm.similarity_threshold", "0.3", K::real, false, {}, U::none, 0, 1},
    ParamDef{"pg_trgm.strict_word_similarity_threshold", "0.5", K::real, false, {}, U::none, 0, 1},
    ParamDef{"pg_trgm.word_similarity_threshold", "0.6", K::real, false, {}, U::none, 0, 1},
    ParamDef{"plan_cache_mode", "auto", K::enumeration, false, PlanCacheModes},
    // PL/pgSQL's (docs/sql-functions-design.md, 4): read when a function is compiled.
    ParamDef{"plpgsql.check_asserts", "on", K::boolean, false},
    ParamDef{"plpgsql.extra_errors", "none", K::any, false},
    ParamDef{"plpgsql.extra_warnings", "none", K::any, false},
    ParamDef{"plpgsql.print_strict_params", "off", K::boolean, false},
    ParamDef{"plpgsql.variable_conflict", "error", K::enumeration, false, VariableConflicts},
    ParamDef{"random_page_cost", "4", K::real, false, {}, U::none, 0, DblMax},
    ParamDef{"restrict_nonsystem_relation_kind", "", K::any, false},
    // G7: SET ROLE's (none: the session user's).
    ParamDef{"role", "none", K::any, false},
    ParamDef{"row_security", "on", K::boolean, false},
    ParamDef{"scram_iterations", "4096", K::fixed, true},
    ParamDef{"seq_page_cost", "1", K::real, false, {}, U::none, 0, DblMax},
    ParamDef{"server_encoding", "UTF8", K::fixed, true},
    ParamDef{"server_version", "17.0 (Memoria SQL)", K::fixed, true},
    ParamDef{"server_version_num", "170000", K::fixed, false},
    ParamDef{"session_authorization", "memoria", K::any, true},
    // F5: which triggers fire (pg_trigger.tgenabled 'O' and 'A' at origin and local, 'R' and 'A' at replica).
    ParamDef{"session_replication_role", "origin", K::enumeration, false, ReplicationRoles},
    ParamDef{"standard_conforming_strings", "on", K::one_of, true, On},
    ParamDef{"statement_timeout", "0", K::integer, false, {}, U::ms, 0, IntMax},
    ParamDef{"synchronize_seqscans", "on", K::boolean, false},
    ParamDef{"synchronous_commit", "on", K::enumeration, false, SyncCommit},
    ParamDef{"temp_buffers", "8MB", K::integer, false, {}, U::blocks, 100, 1073741823},
    ParamDef{"TimeZone", "UTC", K::timezone, true},
    ParamDef{"transaction_deferrable", "off", K::boolean, false},
    ParamDef{"transaction_isolation", "serializable", K::enumeration, false, Isolation},
    ParamDef{"transaction_read_only", "off", K::boolean, false},
    ParamDef{"transaction_timeout", "0", K::integer, false, {}, U::ms, 0, IntMax},
    ParamDef{"work_mem", "4MB", K::integer, false, {}, U::kB, 64, IntMax},
    ParamDef{"xmloption", "content", K::enumeration, false, XmlOptions},
};

// A unit's name and its size in the base unit (PostgreSQL's memory_unit_conversion_table,
// time_unit_conversion_table), largest first.
struct UnitName {
    std::string_view name;
    double size;
};
constexpr std::array<UnitName, 6> TimeUnits{{{"d", 86400000}, {"h", 3600000}, {"min", 60000}, {"s", 1000}, {"ms", 1}, {"us", 0.001}}};
constexpr std::array<UnitName, 5> MemoryUnits{{{"TB", 1073741824.0}, {"GB", 1048576}, {"MB", 1024}, {"kB", 1}, {"B", 1.0 / 1024}}};

// The size of a unit's name in the parameter's base unit; none: not one of its units.
std::optional<double> unit_size(ParamDef::Unit u, std::string_view name)
{
    if (u == ParamDef::Unit::ms || u == ParamDef::Unit::s) {
        for (const auto& t: TimeUnits) {
            if (t.name == name) return u == ParamDef::Unit::s ? t.size / 1000 : t.size;
        }
    }
    else if (u == ParamDef::Unit::kB || u == ParamDef::Unit::blocks) {
        for (const auto& m: MemoryUnits) {
            if (m.name == name) return u == ParamDef::Unit::blocks ? m.size / 8 : m.size;
        }
    }
    return std::nullopt;
}

std::string_view base_unit_name(ParamDef::Unit u)
{
    switch (u) {
        case ParamDef::Unit::ms: return "ms";
        case ParamDef::Unit::s: return "s";
        case ParamDef::Unit::kB: return "kB";
        case ParamDef::Unit::blocks: return "8kB";
        default: return "";
    }
}

// An integer as SHOW gives it: in the largest unit that divides it (above 0).
std::string show_integer(const ParamDef& p, int64_t v)
{
    if (p.unit == ParamDef::Unit::none || v <= 0) return std::to_string(v);
    if (p.unit == ParamDef::Unit::ms || p.unit == ParamDef::Unit::s) {
        const int64_t ms = p.unit == ParamDef::Unit::s ? v * 1000 : v;
        for (const auto& t: TimeUnits) {
            if (t.size >= 1 && ms % int64_t(t.size) == 0) return std::format("{}{}", ms / int64_t(t.size), t.name);
        }
    }
    const int64_t kb = p.unit == ParamDef::Unit::blocks ? v * 8 : v;
    for (const auto& m: MemoryUnits) {
        if (m.size >= 1 && kb % int64_t(m.size) == 0) return std::format("{}{}", kb / int64_t(m.size), m.name);
    }
    return std::to_string(v);
}

// PostgreSQL's parse_int: strtol's forms (0x..., a sign), a fraction or an
// exponent through strtod, a unit after spaces, rounded; none: not a value.
std::optional<int64_t> parse_int(const ParamDef& p, std::string_view value, std::string_view& hint)
{
    const std::string text(value);
    const char* b = text.c_str();
    char* end = nullptr;
    errno = 0;
    double v = double(std::strtol(b, &end, 0));
    if (end == b || errno == ERANGE) return std::nullopt;
    if (*end == '.' || *end == 'e' || *end == 'E') {
        errno = 0;
        v = std::strtod(b, &end);
        if (end == b || errno == ERANGE) return std::nullopt;
    }
    if (std::isnan(v)) return std::nullopt;
    while (std::isspace(uint8_t(*end))) end++;
    if (*end) {
        std::string unit;
        while (*end && std::isalpha(uint8_t(*end)) && unit.size() < 3) unit += *end++;
        while (std::isspace(uint8_t(*end))) end++;
        if (*end) return std::nullopt;
        auto size = unit_size(p.unit, unit);
        if (!size) {
            hint = p.unit == ParamDef::Unit::ms || p.unit == ParamDef::Unit::s ? "Valid units for this parameter are \"us\", \"ms\", \"s\", \"min\", \"h\", and \"d\"."
                 : p.unit == ParamDef::Unit::none ? ""
                 : "Valid units for this parameter are \"B\", \"kB\", \"MB\", \"GB\", and \"TB\".";
            return std::nullopt;
        }
        v *= *size;
    }
    v = std::rint(v);
    if (v > IntMax || v < -IntMax - 1) {
        hint = "Value exceeds integer range.";
        return std::nullopt;
    }
    return int64_t(v);
}

std::string show_real(double v)
{
    char buf[64];
    std::snprintf(buf, sizeof buf, "%g", v);
    return buf;
}

auto invalid_value(const ParamDef& p, std::string_view value, std::string_view hint = {})
{
    return sql_error_detail_hint("22023", std::format("invalid value for parameter \"{}\": \"{}\"", p.name, value), {}, hint);
}

}

std::pair<std::string, std::string> setting_in_base_unit(const ParamDef& p, std::string_view shown)
{
    if (p.kind != ParamDef::Kind::integer || p.unit == ParamDef::Unit::none) return {std::string(shown), {}};
    std::string_view hint;
    auto v = parse_int(p, shown, hint);
    if (!v) return {std::string(shown), {}};
    return {std::to_string(*v), std::string(base_unit_name(p.unit))};
}

std::span<const ParamDef> params()
{
    return Params;
}

namespace {
std::map<std::string, std::string, std::less<>>& server_defaults()
{
    static std::map<std::string, std::string, std::less<>> m;
    return m;
}
}

std::string_view param_default(const ParamDef& p)
{
    const auto& m = server_defaults();
    if (m.empty()) return p.value;
    auto it = m.find(p.name);
    return it != m.end() ? std::string_view(it->second) : p.value;
}

void set_server_default(std::string_view name, std::string value)
{
    if (const ParamDef* p = find_param(name)) server_defaults()[std::string(p->name)] = std::move(value);
}

namespace {

// G16: custom options (PostgreSQL's placeholder variables, "class.name"):
// each made by its first SET, then known to every session (pointers stable).
struct CustomParams {
    std::mutex m;
    std::map<std::string, std::unique_ptr<std::pair<std::string, ParamDef>>, std::less<>> by_name;
};

CustomParams& customs()
{
    static CustomParams c;
    return c;
}

}

const ParamDef* find_param(std::string_view name)
{
    for (const auto& p: Params) {
        if (iequal(p.name, name)) return &p;
    }
    if (name.find('.') == std::string_view::npos) return nullptr;
    std::string key(name);
    for (auto& ch: key) ch = char(std::tolower(uint8_t(ch)));
    auto& c = customs();
    std::lock_guard lock(c.m);
    auto it = c.by_name.find(key);
    return it == c.by_name.end() ? nullptr : &it->second->second;
}

bool valid_custom_name(std::string_view name)
{
    // PostgreSQL's valid_custom_variable_name: identifiers joined by dots, at least one dot.
    bool dot = false, start = true;
    for (char ch: name) {
        if (ch == '.') {
            if (start) return false;
            dot = start = true;
            continue;
        }
        const auto b = uint8_t(ch);
        const bool letter = std::isalpha(b) || ch == '_' || b >= 0x80;
        if (!letter && !(std::isdigit(b) && !start) && !(ch == '$' && !start)) return false;
        start = false;
    }
    return dot && !start;
}

const ParamDef* custom_param(std::string_view name)
{
    if (const ParamDef* p = find_param(name)) return p;
    if (!valid_custom_name(name)) return nullptr;
    std::string key(name);
    for (auto& ch: key) ch = char(std::tolower(uint8_t(ch)));
    auto& c = customs();
    std::lock_guard lock(c.m);
    auto& slot = c.by_name[key];
    if (!slot) {
        slot = std::make_unique<std::pair<std::string, ParamDef>>(key, ParamDef{});
        slot->second.name = slot->first;
        slot->second.value = "";
        slot->second.kind = ParamDef::Kind::any;
    }
    return &slot->second;
}

std::string clean_application_name(std::string_view value)
{
    // PostgreSQL's check_application_name: pg_clean_ascii (a byte outside
    // printable ASCII as \xNN), then NAMEDATALEN - 1 bytes (Q-R27: kept whole).
    std::string r;
    for (char c: value) {
        const auto b = uint8_t(c);
        if (b < 32 || b > 126) r += std::format("\\x{:02x}", b);
        else r += c;
    }
    if (r.size() > 63) r.resize(63);
    return r;
}

std::optional<int64_t> setting_integer(std::string_view name, std::string_view text)
{
    const ParamDef* p = find_param(name);
    if (!p || p->kind != K::integer) return std::nullopt;
    std::string_view hint;
    return parse_int(*p, text, hint);
}

Expected<std::string> check_setting(const ParamDef& p, std::string_view value, const tsearch::Objects* objs)
{
    switch (p.kind) {
        case K::any:
            if (iequal(p.name, "application_name")) return clean_application_name(value);
            return std::string(value);
        case K::integer: {
            std::string_view hint;
            auto v = parse_int(p, value, hint);
            if (!v) return invalid_value(p, value, hint);
            if (double(*v) < p.min || double(*v) > p.max) {
                const auto u = base_unit_name(p.unit);
                const std::string sp = u.empty() ? "" : " ";
                return sql_error("22023", std::format("{}{}{} is outside the valid range for parameter \"{}\" ({}{}{} .. {}{}{})", *v, sp, u,
                                                      p.name, int64_t(p.min), sp, u, int64_t(p.max), sp, u));
            }
            return show_integer(p, *v);
        }
        case K::real: {
            const std::string text(value);
            char* end = nullptr;
            errno = 0;
            const double v = std::strtod(text.c_str(), &end);
            const char* e = end;
            while (e && std::isspace(uint8_t(*e))) e++;
            if (end == text.c_str() || errno == ERANGE || std::isnan(v) || (e && *e)) return invalid_value(p, value);
            if (v < p.min || v > p.max) {
                return sql_error("22023", std::format("{} is outside the valid range for parameter \"{}\" ({} .. {})", show_real(v), p.name,
                                                      show_real(p.min), show_real(p.max)));
            }
            return show_real(v);
        }
        case K::enumeration: {
            std::string v(value);
            for (char& c: v) c = char(std::tolower(uint8_t(c)));
            if (v == "debug" && iequal(p.name, "client_min_messages")) return std::string("debug2");
            for (auto a: p.accepted) {
                if (a == v) return std::string(a);
            }
            // An enum with on and off takes the Boolean spellings (PostgreSQL's hidden entries).
            if (std::ranges::find(p.accepted, std::string_view("on")) != p.accepted.end()) {
                if (v == "true" || v == "yes" || v == "1") return std::string("on");
                if (v == "false" || v == "no" || v == "0") return std::string("off");
            }
            if (iequal(p.name, "default_table_access_method")) {   // check_default_table_access_method's
                return sql_error_detail_hint("22023", std::format("invalid value for parameter \"{}\": \"{}\"", p.name, value),
                                             std::format("Table access method \"{}\" does not exist.", value), {});
            }
            std::string hint = "Available values: ";
            for (size_t i = 0; i < p.accepted.size(); i++) hint += std::string(i ? ", " : "") + std::string(p.accepted[i]);
            return invalid_value(p, value, hint + ".");
        }
        case K::ts_config: {
            // check_default_text_search_config: a configuration's name,
            // kept qualified (the built-ins are pg_catalog's; FTS3: a user's its schema's).
            const auto parts = name_parts(value);
            std::optional<uint32_t> oid;
            if (parts.size() == 1) oid = tsearch::oid_of(objs, 'c', {}, parts[0]);
            else if (parts.size() == 2) oid = tsearch::oid_of(objs, 'c', parts[0], parts[1]);
            if (!oid) return invalid_value(p, value);
            auto c = tsearch::config_of(objs, *oid);
            return sql_ident(c->builtin() ? std::string("pg_catalog") : objs->schema_name(c->schema)) + "." + sql_ident(c->name);
        }
        case K::timezone: {
            // PostgreSQL's check_timezone; SHOW shows the zone's name.
            LOGOS_TRY(auto z, TimeZone::parse(value));
            return z.name();
        }
        case K::fixed:
            return sql_error("55P02", std::format("parameter \"{}\" cannot be changed", p.name));
        case K::boolean: {
            // PostgreSQL's parse_bool: a unique prefix of true, false, yes,
            // no; on, off; 1, 0.
            std::string v(value);
            for (char& c: v) c = char(std::tolower(uint8_t(c)));
            auto prefix = [&](std::string_view word, size_t min) {
                return v.size() >= min && v.size() <= word.size() && word.starts_with(v);
            };
            if (prefix("true", 1) || prefix("yes", 1) || v == "on" || v == "1") return std::string("on");
            if (prefix("false", 1) || prefix("no", 1) || prefix("off", 2) || v == "0") return std::string("off");
            return sql_error("22023", std::format("parameter \"{}\" requires a Boolean value", p.name));
        }
        case K::one_of:
            if (iequal(p.name, "client_encoding")) {
                // PostgreSQL's clean_encoding_name: letters and digits only,
                // so 'utf-8', "UTF_8" and utf8 name one encoding (asyncpg
                // sends client_encoding='utf-8' with the quotes).
                std::string clean;
                for (char c: value) {
                    if (std::isalnum(uint8_t(c))) clean += c;
                }
                for (auto a: p.accepted) {
                    if (iequal(a, clean)) return std::string(p.value);
                }
                return sql_error("22023", std::format("invalid value for parameter \"{}\": \"{}\" (Memoria SQL has '{}' only)",
                                                      p.name, value, p.value));
            }
            for (auto a: p.accepted) {
                if (iequal(a, value)) return std::string(p.accepted[0] == "on" || p.accepted[0] == "off" ? p.accepted[0] : p.value);
            }
            return sql_error("22023", std::format("invalid value for parameter \"{}\": \"{}\" (Memoria SQL has '{}' only)",
                                                  p.name, value, p.value));
    }
    return std::string(value);
}

}
