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

// SQL cursors' moves (docs/sql-session-messages-design.md, S3): PostgreSQL's
// DoPortalRunFetch over rows taken at DECLARE.

#include "engine.hpp"

#include <algorithm>

namespace memoria::sql {

namespace {

Unexpected backward_refused()
{
    return sql_error_detail_hint("55000", "cursor can only scan forward", "", "Declare it with SCROLL option to enable backward scan.");
}

}

int64_t cursor_needs(const Cursor& c, const ast::FetchDef& f)
{
    auto ahead = [&](int64_t k) { return k > INT64_MAX - c.pos ? INT64_MAX : c.pos + k; };
    const auto& d = f.dir;
    if (d == "next") return ahead(1);
    if (d == "first") return 1;
    if (d == "last") return INT64_MAX;
    if (d == "absolute") return f.count < 0 ? INT64_MAX : f.count;
    if (d == "relative") return f.count > 0 ? ahead(f.count) : c.pos;
    if (d == "forward") return f.all ? INT64_MAX : f.count > 0 ? ahead(f.count) : c.pos;
    if (d == "backward") {
        if (f.all || f.count >= 0) return c.pos;
        return f.count == INT64_MIN ? INT64_MAX : ahead(-f.count);   // forward
    }
    return c.pos;   // prior: back
}

Expected<std::vector<size_t>> cursor_fetch(Cursor& c, const ast::FetchDef& f)
{
    const int64_t n = c.base + int64_t(c.rows.size());
    std::vector<size_t> out;
    // The row at a position, if it is one.
    auto row_at = [&](int64_t p) {
        if (p >= 1 && p <= n) out.push_back(size_t(p - 1));
    };
    // Forward over `k` rows (k > 0) or backward over -k; all: to the end.
    auto step = [&](int64_t k, bool all) -> Expected<void> {
        if (all) k = k >= 0 ? INT64_MAX : INT64_MIN;
        if (k > 0) {
            const int64_t to = c.pos + std::min(k, n + 1 - c.pos);
            for (int64_t p = c.pos + 1; p <= std::min(to, n); p++) out.push_back(size_t(p - 1));
            c.pos = to;
        }
        else if (k < 0) {
            if (!c.scroll) return backward_refused();
            const int64_t to = c.pos - std::min(k == INT64_MIN ? INT64_MAX : -k, c.pos);
            for (int64_t p = c.pos - 1; p >= std::max<int64_t>(to, 1); p--) out.push_back(size_t(p - 1));
            c.pos = to;
        }
        else {
            // FORWARD 0, RELATIVE 0: the current row again (a move back and forth).
            if (!c.scroll && c.pos >= 1 && c.pos <= n) return backward_refused();
            row_at(c.pos);
        }
        return {};
    };
    // To a position, one row (ABSOLUTE).
    auto absolute = [&](int64_t k) -> Expected<void> {
        int64_t to;
        if (k > 0) to = std::min(k, n + 1);
        else if (k < 0) to = std::max<int64_t>(n + 1 + std::max(k, -n - 1), 0);
        else to = 0;
        if (!c.scroll && to <= c.pos && !(to == c.pos && (to < 1 || to > n))) return backward_refused();
        c.pos = to;
        row_at(to);
        return {};
    };

    const auto& d = f.dir;
    Expected<void> r;
    if (d == "next") r = step(1, false);
    else if (d == "prior") r = step(-1, false);
    else if (d == "first") r = absolute(1);
    else if (d == "last") r = absolute(-1);
    else if (d == "absolute") r = absolute(f.count);
    else if (d == "relative") {
        if (f.count == 0) r = step(0, false);
        else {
            // One row, `count` away.
            if (!c.scroll && f.count < 0) return backward_refused();
            const int64_t to = f.count > 0 ? (c.pos > n + 1 - f.count ? n + 1 : c.pos + f.count)
                                           : (f.count < -c.pos ? 0 : c.pos + f.count);   // no overflow: 0 <= pos <= n + 1
            c.pos = to;
            row_at(to);
        }
    }
    else if (d == "forward") r = step(f.count, f.all);
    else if (d == "backward") r = step(f.all ? -1 : (f.count == INT64_MIN ? INT64_MAX : -f.count), f.all);
    else return sql_error("42601", "unknown FETCH direction " + d);
    LOGOS_TRY_VOID(std::move(r));
    return out;
}

void cursors_at_end(Cursors& cs, bool commit)
{
    for (auto it = cs.by_name.begin(); it != cs.by_name.end();) {
        Cursor& c = *it->second;
        if (!c.hold || (!commit && c.in_txn)) {
            it = cs.by_name.erase(it);
            continue;
        }
        c.in_txn = false;
        ++it;
    }
}

}
