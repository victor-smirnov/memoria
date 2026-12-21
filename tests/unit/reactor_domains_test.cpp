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

// Domains (runtimes/reactor/include/memoria/reactor/domains.hpp,
// docs/msqld-parallelism-design.md P3.4a): discovered, given, checked.

#include <memoria/reactor/domains.hpp>

#include <catch2/catch_test_macros.hpp>

#include <string>

using namespace memoria;
using namespace memoria::reactor;

namespace {

std::vector<int> range(int from, int to)
{
    std::vector<int> r;
    for (int c = from; c <= to; c++) r.push_back(c);
    return r;
}

// A Ryzen 5950X: 32 threads, one node, two L3 complexes (0-7,16-23 and 8-15,24-31).
Topology ryzen()
{
    Topology t;
    t.allowed = range(0, 31);
    for (int c: t.allowed) t.node_of[c] = 0;
    t.nodes = {0};
    auto a = range(0, 7), b = range(8, 15);
    for (int c = 16; c <= 23; c++) a.push_back(c);
    for (int c = 24; c <= 31; c++) b.push_back(c);
    t.l3 = {a, b};
    return t;
}

// Two nodes of 8 cores, the process allowed 2-13.
Topology two_nodes()
{
    Topology t;
    t.allowed = range(2, 13);
    for (int c = 0; c < 16; c++) t.node_of[c] = c / 8;
    t.nodes = {0, 1};
    t.l3 = {range(0, 7), range(8, 15)};
    return t;
}

std::string message_of(const Expected<std::vector<CpuDomain>>& r)
{
    return r ? std::string("none") : to_string(r.error());
}

template <typename T>
T ok(Expected<T>&& r)
{
    if (!r) FAIL(to_string(r.error()));
    return std::move(*r);
}

bool has(const std::string& s, std::string_view part) { return s.find(part) != std::string::npos; }

}

TEST_CASE("domains: CPU lists", "[domains]")
{
    CHECK(ok(parse_cpu_list("0-7,16-23")) == [] { auto r = range(0, 7); for (int c = 16; c <= 23; c++) r.push_back(c); return r; }());
    CHECK(ok(parse_cpu_list(" 3 ")) == std::vector<int>{3});
    CHECK(ok(parse_cpu_list("")).empty());
    CHECK(ok(parse_cpu_list("5,1-2,2")) == std::vector<int>{1, 2, 5});
    CHECK_FALSE(parse_cpu_list("7-3"));
    CHECK_FALSE(parse_cpu_list("a"));
    CHECK_FALSE(parse_cpu_list("1,,2"));
    CHECK(format_cpu_list({0, 1, 2, 3, 8, 10, 11}) == "0-3,8,10-11");
    // A list formatted is parsed back.
    const std::vector<int> v{0, 2, 3, 4, 9};
    CHECK(ok(parse_cpu_list(format_cpu_list(v))) == v);
}

TEST_CASE("domains: discovered", "[domains]")
{
    const auto t = ryzen();
    auto numa = ok(make_domains("numa", t));
    REQUIRE(numa.size() == 1);
    CHECK(numa[0].cores == range(0, 31));
    auto l3 = ok(make_domains("l3", t));
    REQUIRE(l3.size() == 2);
    CHECK(describe_domains(l3) == "0-7,16-23@0; 8-15,24-31@0");
    // The description is taken back as the administrator's.
    CHECK(ok(make_domains(describe_domains(l3), t)) == l3);

    const auto two = two_nodes();
    auto n2 = ok(make_domains("numa", two));
    CHECK(describe_domains(n2) == "2-7@0; 8-13@1");   // the allowed cores only
    CHECK(describe_domains(ok(make_domains("l3", two))) == "2-7@0; 8-13@1");

    // No L3 information: "l3" is "numa"; no node information: node 0.
    Topology bare;
    bare.allowed = range(0, 3);
    CHECK(describe_domains(ok(make_domains("l3", bare))) == "0-3@0");

    // The machine's own: every allowed core in one domain.
    const auto here = discover_topology();
    auto mine = make_domains("numa", here);
    REQUIRE(mine);
    size_t n = 0;
    for (const auto& d: *mine) n += d.cores.size();
    CHECK(n == here.allowed.size());
}

TEST_CASE("domains: the administrator's, checked", "[domains]")
{
    const auto t = two_nodes();
    auto ok = make_domains("2-5; 6-7@0 ;8-13@1;", t);
    REQUIRE(ok);
    CHECK(describe_domains(*ok) == "2-5@0; 6-7@0; 8-13@1");
    CHECK((*ok)[2].id == 2);

    // Each refusal names what is wrong.
    auto m = message_of(make_domains("2-5; 14@1", t));
    CHECK(has(m, "core 14 of domain 2 is not one the process may run on (allowed: 2-13)"));
    m = message_of(make_domains("2-5; 5-6", t));
    CHECK(has(m, "core 5 is in domains 1 and 2"));
    m = message_of(make_domains("2-5@3", t));
    CHECK(has(m, "memory node 3 of domain 1 does not exist (nodes: 0-1)"));
    m = message_of(make_domains("6-9", t));
    CHECK(has(m, "domain 1: cores 6 and 8 are of memory nodes 0 and 1; name its node"));
    m = message_of(make_domains("2-5; ; 8", t));
    CHECK(has(m, "domain 2 (\"\") has no cores"));
    m = message_of(make_domains("2-x", t));
    CHECK(has(m, "domain 1 (\"2-x\")"));
    m = message_of(make_domains("2@z", t));
    CHECK(has(m, "\"z\" is not a memory node's number"));
    CHECK(has(message_of(make_domains("numa", Topology{})), "the process may run on no core"));
}
