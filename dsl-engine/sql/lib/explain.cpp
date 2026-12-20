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

// EXPLAIN (docs/sql-engine-design.md 6.5, R4): the plan's tree, a line a node.

#include "engine.hpp"
#include "gin.hpp"

#include <memoria/tables/relation.hpp>

#include <algorithm>
#include <format>

namespace memoria::sql {

namespace {

std::string join_name(ast::JoinKind k)
{
    switch (k) {
        case ast::JoinKind::inner: return "Inner";
        case ast::JoinKind::cross: return "Cross";
        case ast::JoinKind::left: return "Left";
        case ast::JoinKind::right: return "Right";
        case ast::JoinKind::full: return "Full";
    }
    return "?";
}

std::string external_line(const Plan& p)
{
    const External& e = *p.ext;
    if (p.pattern < 0) return std::format("External {} (no access pattern: refused when run)", e.name);
    if (p.bind_cols.empty()) return std::format("External Scan {}", e.name);
    std::string cols;
    for (auto c: p.bind_cols) cols += (cols.empty() ? "" : ", ") + e.cols[c];
    return std::format("External {} by ({})", e.name, cols);
}

std::string line(const Plan& p)
{
    switch (p.kind) {
        case PK::one: return "Result";
        case PK::scan: {
            if (!p.table) return std::string("Scan ?");
            if (p.part) {
                // E2: Append px (3 partitions; pruned by (a); px1 by index (a))
                const PartRead& r = *p.part;
                std::string s = std::format("Append {} ({} partitions", p.table->name, r.leaves.size());
                std::vector<uint32_t> by;
                for (const auto& e: r.eqs) by.push_back(e.first);
                for (const auto& b: r.ranges) by.push_back(b.col);
                std::ranges::sort(by);
                by.erase(std::unique(by.begin(), by.end()), by.end());
                if (!by.empty()) {
                    s += "; pruned by (";
                    for (size_t i = 0; i < by.size(); i++) s += (i ? ", " : "") + p.table->cols[by[i]].name;
                    s += ")";
                }
                for (const auto& lf: r.leaves) {
                    if (!lf.ix.ctr) continue;
                    std::string cols;
                    for (size_t i = 0; i < lf.ix.cols.size(); i++) cols += (i ? ", " : "") + p.table->cols[lf.ix.cols[i]].name;
                    s += std::format("; {} by index ({})", lf.table->name, cols);
                }
                return s + ")";
            }
            if (!p.index) return std::format("Scan {}", p.table->name);
            if (p.gin) {
                return std::format("Bitmap Heap Scan {} (gin {}: {} {})", p.table->name, p.gin->index,
                                   p.gin->col < p.table->cols.size() ? p.table->cols[p.gin->col].name : std::string("expr"),
                                   gin_strategy_op(GinStrategy(p.gin->strategy)));
            }
            std::string cols;
            for (size_t i = 0; i < p.exprs.size(); i++) cols += (i ? ", " : "") + p.table->cols[p.bind_cols[i]].name;
            if (!p.in_items.empty()) {
                cols += std::format("{}{} of {} values", cols.empty() ? "" : "; ", p.table->cols[p.bind_cols.back()].name, p.in_items.size());
            }
            else if (p.lo || p.hi) {
                cols += std::format("{}range of {}", cols.empty() ? "" : "; ", p.table->cols[p.bind_cols.back()].name);
            }
            return std::format("Index Scan {} ({})", p.table->name, cols);
        }
        case PK::values: return std::format("Values ({} rows)", p.rows.size());
        case PK::filter: return "Filter";
        case PK::project: return std::format("Project ({} columns)", p.exprs.size());
        case PK::join:
            return p.exprs.empty() ? std::format("Nested Loop {} Join", join_name(p.join))
                                   : std::format("Hash {} Join ({} keys)", join_name(p.join), p.exprs.size());
        case PK::aggregate: return std::format("Aggregate ({} keys, {} aggregates)", p.exprs.size(), p.aggs.size());
        case PK::sort: return std::format("Sort ({} keys)", p.exprs.size());
        case PK::limit: return "Limit";
        case PK::distinct: return p.exprs.empty() ? "Distinct" : std::format("Distinct On ({} keys)", p.exprs.size());
        case PK::setop: {
            const char* op = p.setop == ast::SetOp::union_ ? "Union" : p.setop == ast::SetOp::intersect ? "Intersect" : "Except";
            return std::format("{}{}", op, p.all ? " All" : "");
        }
        case PK::recursive: return std::format("Recursive Union{}", p.all ? " All" : "");
        case PK::worktable: return "WorkTable Scan";
        case PK::lookup: return "Lookup";
        case PK::extend: return "Extend";
        case PK::range: return p.series ? std::format("Function Scan {}", p.names.empty() ? "" : p.names[0]) : "Range";
        case PK::apply: return "Apply (per row)";
        case PK::window: return std::format("Window ({} functions)", p.wins.size());
        case PK::project_set: return "ProjectSet";
        case PK::external: return external_line(p);
        case PK::bind_join: return p.join == ast::JoinKind::left ? "Bind Left Join (per row)" : "Bind Join (per row)";
        case PK::lateral: return std::format("Lateral{} (per row)", p.join == ast::JoinKind::left ? " Left" : "");
    }
    return "?";
}

void walk(const Plan& p, int depth, std::vector<std::string>& out)
{
    std::string s = depth ? std::string(size_t(depth - 1) * 6, ' ') + "  ->  " : std::string();
    s += line(p);
    if (p.jit) s += " [compiled]";
    out.push_back(std::move(s));
    if (p.in) walk(*p.in, depth + 1, out);
    if (p.in2) walk(*p.in2, depth + 1, out);
}

}

std::vector<std::string> explain(const Plan& p)
{
    std::vector<std::string> out;
    walk(p, 0, out);
    return out;
}

}
