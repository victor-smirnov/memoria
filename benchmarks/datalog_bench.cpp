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

// Datalog programs on the engine's core (docs/sql-engine-design.md, 5.5):
// recursion over numbers and over symbols, a join with negation, aggregates
// bound per group.
//
//   datalog_bench [program]
//
// With `program`, that program's run once, inside `q_run` (callgrind
// --toggle-collect=*q_run*); without, every program: the best of 3 runs. The
// facts are in the program's text: parsing and analysis are outside `q_run`.

#include <memoria/ee/analysis.hpp>
#include <memoria/sql/datalog_engine.hpp>
#include <memoria/sql/datalog.hpp>

#include <fmt/format.h>

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <utility>
#include <vector>

using namespace memoria;

namespace {

struct Program {
    std::string name;
    std::string text;
    std::string output;   // the relation whose size is printed
};

std::vector<Program> programs()
{
    std::vector<Program> r;
    {
        // A chain of 600: 180,300 paths, 599 rounds.
        std::string s = ".decl edge(x:number, y:number)\n.decl path(x:number, y:number)\n";
        for (int i = 0; i < 600; i++) s += fmt::format("edge({}, {}).\n", i, i + 1);
        s += "path(x, y) :- edge(x, y).\npath(x, z) :- path(x, y), edge(y, z).\n";
        r.push_back({"tc_chain", s, "path"});
    }
    {
        // A random graph of 1,000 nodes and 1,400 edges.
        std::string s = ".decl edge(x:number, y:number)\n.decl path(x:number, y:number)\n";
        uint64_t x = 12345;
        auto next = [&] { x = x * 6364136223846793005ull + 1442695040888963407ull; return int((x >> 33) % 1000); };
        for (int i = 0; i < 1400; i++) s += fmt::format("edge({}, {}).\n", next(), next());
        s += "path(x, y) :- edge(x, y).\npath(x, z) :- path(x, y), edge(y, z).\n";
        r.push_back({"tc_random", s, "path"});
    }
    {
        // Same over symbols: a chain of 300 names.
        std::string s = ".decl edge(x:symbol, y:symbol)\n.decl path(x:symbol, y:symbol)\n";
        for (int i = 0; i < 300; i++) s += fmt::format("edge(\"node{}\", \"node{}\").\n", i, i + 1);
        s += "path(x, y) :- edge(x, y).\npath(x, z) :- path(x, y), edge(y, z).\n";
        r.push_back({"tc_symbols", s, "path"});
    }
    {
        // 50,000 employees in 1,000 departments: a join, a negation, and
        // aggregates bound per department.
        std::string s = ".decl emp(id:number, d:number, sal:number)\n.decl dept(d:number)\n"
                        ".decl rich(d:number)\n.decl poor(d:number)\n.decl stats(d:number, n:number, t:number, m:number)\n";
        uint64_t x = 777;
        auto next = [&] { x = x * 6364136223846793005ull + 1442695040888963407ull; return int((x >> 33) % 1000); };
        for (int i = 0; i < 1000; i++) s += fmt::format("dept({}).\n", i);
        for (int i = 0; i < 50000; i++) s += fmt::format("emp({}, {}, {}).\n", i, next(), next());
        s += "rich(d) :- emp(_, d, s), s > 998.\n"
             "poor(d) :- dept(d), !rich(d).\n"
             "stats(d, n, t, m) :- dept(d), n = count : { emp(_, d, _) }, t = sum s : { emp(_, d, s) }, m = max s : { emp(_, d, s) }.\n";
        r.push_back({"emp", s, "stats"});
    }
    return r;
}

sql::DatalogEngine make(const Program& p)
{
    auto parsed = sql::parse_datalog(p.text, p.name + ".dl");
    if (!parsed) {
        fmt::print(stderr, "{}\n", to_string(parsed.error()));
        std::exit(1);
    }
    auto a = ee::analyse(std::move(*parsed));
    if (!a) {
        fmt::print(stderr, "{}\n", to_string(a.error()));
        std::exit(1);
    }
    return sql::DatalogEngine(std::move(*a));
}

[[gnu::noinline]] void q_run(sql::DatalogEngine& in)
{
    if (auto r = in.run(); !r) {
        fmt::print(stderr, "{}\n", to_string(r.error()));
        std::exit(1);
    }
}

}

int main(int argc, char** argv)
{
    const std::string only = argc > 1 ? argv[1] : "";
    for (const auto& p: programs()) {
        if (!only.empty() && p.name != only) continue;
        if (!only.empty()) {
            auto in = make(p);
            q_run(in);
            fmt::print("{} {} tuples\n", p.name, in.lines(p.output).size());
            return 0;
        }
        double best = 1e300;
        size_t tuples = 0;
        for (int i = 0; i < 3; i++) {
            auto in = make(p);
            const auto t0 = std::chrono::steady_clock::now();
            q_run(in);
            const auto t1 = std::chrono::steady_clock::now();
            best = std::min(best, std::chrono::duration<double, std::milli>(t1 - t0).count());
            tuples = in.lines(p.output).size();
        }
        fmt::print("{:<12} {:9.1f} ms  ({} tuples of {})\n", p.name, best, tuples, p.output);
    }
    return 0;
}
