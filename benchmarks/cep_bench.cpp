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

// The CEP benchmark (docs/sql-engine-design.md, 8.2, I6): transactions as
// events stepped through cep/alerts.dl in batches, the 60 s window's expiry as
// deletions; the events are cep/drools/CepBench.java's (the same generator).
//
//   cep_bench EVENTS BATCH [alerts-out]

#include <memoria/ee/analysis.hpp>
#include <memoria/sql/datalog.hpp>
#include <memoria/sql/datalog_engine.hpp>

#include <fmt/format.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

using namespace memoria;

namespace {

constexpr int64_t ACCOUNTS = 100;
constexpr int64_t WINDOW = 60;
constexpr int64_t PER_SECOND = 20;

struct Event {
    int64_t id, acct, amount, ts;
};

std::vector<Event> events(int n)
{
    std::vector<Event> r;
    uint64_t x = 12345;
    for (int i = 0; i < n; i++) {
        x = x * 6364136223846793005ull + 1442695040888963407ull;
        r.push_back({i, int64_t((x >> 33) % ACCOUNTS), int64_t((x >> 13) % 1000), i / PER_SECOND});
    }
    return r;
}

sql::Value num(int64_t v) { return sql::Value::of_int(sql::TypeId::int8, v); }

sql::DatalogChange tx(const Event& e, int w)
{
    return {"tx", {num(e.id), num(e.acct), num(e.amount), num(e.ts)}, w};
}

[[gnu::noinline]] int64_t q_run(sql::DatalogEngine& en, const std::vector<Event>& evs, int batch, uint64_t& alerts)
{
    std::deque<const Event*> window;
    std::vector<sql::DatalogChange> ch;
    int64_t live = 0;
    for (size_t i = 0; i < evs.size(); i += size_t(batch)) {
        ch.clear();
        const size_t end = std::min(evs.size(), i + size_t(batch));
        for (size_t j = i; j < end; j++) {
            ch.push_back(tx(evs[j], 1));
            window.push_back(&evs[j]);
        }
        const int64_t now = evs[end - 1].ts;
        while (!window.empty() && window.front()->ts < now - WINDOW) {
            ch.push_back(tx(*window.front(), -1));
            window.pop_front();
        }
        auto d = en.step(ch);
        if (!d) {
            fmt::print(stderr, "{}\n", to_string(d.error()));
            std::exit(1);
        }
        for (const auto& x: *d) {
            if (x.rel == "alert") {
                live += x.weight;
                alerts += x.weight > 0;
            }
        }
    }
    return live;
}

}

int main(int argc, char** argv)
{
    const int n = argc > 1 ? std::atoi(argv[1]) : 200000;
    const int batch = argc > 2 ? std::atoi(argv[2]) : 1;
    std::ifstream f(MEMORIA_CEP_RULES);
    std::stringstream ss;
    ss << f.rdbuf();
    auto parsed = sql::parse_datalog(ss.str(), "alerts.dl");
    if (!parsed) {
        fmt::print(stderr, "{}\n", to_string(parsed.error()));
        return 1;
    }
    auto analysed = ee::analyse(std::move(*parsed));
    if (!analysed) {
        fmt::print(stderr, "{}\n", to_string(analysed.error()));
        return 1;
    }
    sql::DatalogEngine en(std::move(*analysed));
    for (int64_t a = 0; a < ACCOUNTS; a += 10) {
        const sql::Value t[] = {num(a)};
        if (!en.add_tuple("trusted", t)) return 1;
    }
    if (!en.run()) return 1;
    const auto evs = events(n);
    uint64_t raised = 0;
    const auto t0 = std::chrono::steady_clock::now();
    const int64_t live = q_run(en, evs, batch, raised);
    const double ns = double(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
    fmt::print("memoria events {} batch {}: {:.1f} ms, {:.2f} us/event, {:.0f} events/s, alerts {} (raised {}), "
               "steps {}, recomputed {}\n",
               n, batch, ns / 1e6, ns / 1e3 / n, n / (ns / 1e9), live, raised, en.stats().steps, en.stats().recomputed);
    if (argc > 3) {
        std::ofstream out(argv[3]);
        for (const auto& l: en.lines("alert")) out << l << "\n";
    }
    return 0;
}
