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
#include "engine.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <format>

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

// The planner's and the executor's settings of PostgreSQL (enable_*, costs,
// memory, parallelism) are kept and shown, as scripts and tests set them; the
// engine's plans do not read them (docs/sql-testing-plan.md, V3).
//
// The engine runs one transaction at a time (msqld's transaction lock): every
// isolation level asked for is had, and it is shown as asked.
constexpr std::array Params{
    ParamDef{"application_name", "", K::any, true},
    ParamDef{"bytea_output", "hex", K::one_of, false, Hex},
    ParamDef{"client_encoding", "UTF8", K::one_of, true, Utf8},
    ParamDef{"client_min_messages", "notice", K::any, false},
    ParamDef{"constraint_exclusion", "partition", K::any, false},
    ParamDef{"cpu_index_tuple_cost", "0.005", K::any, false},
    ParamDef{"cpu_operator_cost", "0.0025", K::any, false},
    ParamDef{"cpu_tuple_cost", "0.01", K::any, false},
    ParamDef{"DateStyle", "ISO, MDY", K::one_of, true, DateStyles},
    ParamDef{"default_statistics_target", "100", K::any, false},
    ParamDef{"default_toast_compression", "pglz", K::any, false},
    ParamDef{"default_transaction_deferrable", "off", K::boolean, false},
    ParamDef{"default_transaction_isolation", "serializable", K::any, false},
    ParamDef{"default_transaction_read_only", "off", K::one_of, true, Off},
    ParamDef{"effective_cache_size", "4GB", K::any, false},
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
    ParamDef{"extra_float_digits", "1", K::any, false},
    ParamDef{"from_collapse_limit", "8", K::any, false},
    ParamDef{"geqo_threshold", "12", K::any, false},
    ParamDef{"idle_in_transaction_session_timeout", "0", K::any, false},
    ParamDef{"in_hot_standby", "off", K::fixed, true},
    ParamDef{"integer_datetimes", "on", K::fixed, true},
    ParamDef{"IntervalStyle", "postgres", K::one_of, true, Postgres},
    ParamDef{"is_superuser", "on", K::fixed, true},
    ParamDef{"jit", "off", K::boolean, false},
    ParamDef{"jit_above_cost", "100000", K::any, false},
    ParamDef{"jit_inline_above_cost", "500000", K::any, false},
    ParamDef{"jit_optimize_above_cost", "500000", K::any, false},
    ParamDef{"join_collapse_limit", "8", K::any, false},
    ParamDef{"lc_messages", "C", K::one_of, false, C},
    ParamDef{"lc_monetary", "C", K::one_of, false, C},
    ParamDef{"lc_numeric", "C", K::one_of, false, C},
    ParamDef{"lc_time", "C", K::one_of, false, C},
    ParamDef{"lock_timeout", "0", K::any, false},
    ParamDef{"maintenance_work_mem", "64MB", K::any, false},
    ParamDef{"max_identifier_length", "63", K::fixed, false},
    ParamDef{"max_parallel_maintenance_workers", "2", K::any, false},
    ParamDef{"max_parallel_workers", "8", K::any, false},
    ParamDef{"max_parallel_workers_per_gather", "2", K::any, false},
    ParamDef{"min_parallel_index_scan_size", "512kB", K::any, false},
    ParamDef{"min_parallel_table_scan_size", "8MB", K::any, false},
    ParamDef{"parallel_leader_participation", "on", K::boolean, false},
    ParamDef{"parallel_setup_cost", "1000", K::any, false},
    ParamDef{"parallel_tuple_cost", "0.1", K::any, false},
    ParamDef{"plan_cache_mode", "auto", K::any, false},
    ParamDef{"random_page_cost", "4", K::any, false},
    ParamDef{"restrict_nonsystem_relation_kind", "", K::any, false},
    ParamDef{"row_security", "on", K::boolean, false},
    ParamDef{"scram_iterations", "4096", K::fixed, true},
    ParamDef{"seq_page_cost", "1", K::any, false},
    ParamDef{"server_encoding", "UTF8", K::fixed, true},
    ParamDef{"server_version", "17.0 (Memoria SQL)", K::fixed, true},
    ParamDef{"server_version_num", "170000", K::fixed, false},
    ParamDef{"session_authorization", "memoria", K::any, true},
    ParamDef{"standard_conforming_strings", "on", K::one_of, true, On},
    ParamDef{"statement_timeout", "0", K::any, false},
    ParamDef{"synchronous_commit", "on", K::boolean, false},
    ParamDef{"temp_buffers", "8MB", K::any, false},
    ParamDef{"TimeZone", "UTC", K::timezone, true},
    ParamDef{"transaction_deferrable", "off", K::boolean, false},
    ParamDef{"transaction_isolation", "serializable", K::any, false},
    ParamDef{"transaction_read_only", "off", K::boolean, false},
    ParamDef{"work_mem", "4MB", K::any, false},
};

}

std::span<const ParamDef> params()
{
    return Params;
}

const ParamDef* find_param(std::string_view name)
{
    for (const auto& p: Params) {
        if (iequal(p.name, name)) return &p;
    }
    return nullptr;
}

Expected<std::string> check_setting(const ParamDef& p, std::string_view value)
{
    switch (p.kind) {
        case K::any:
        case K::timezone:
            return std::string(value);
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
