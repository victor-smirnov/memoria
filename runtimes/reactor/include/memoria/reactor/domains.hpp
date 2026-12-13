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

// Domains (docs/msqld-parallelism-design.md, P3.4): sets of cores and the
// memory node their caches and heaps take memory from. A thread runs on its
// domain's cores; the threads of a domain share its caches.
//
// - discover_topology(): the cores the process may run on (its affinity, so
//   its cgroup's cpuset), each core's NUMA node and the cores sharing each L3,
//   from /sys/devices/system (no libnuma, no hwloc). Without them: one node 0
//   of the allowed cores, no L3 groups.
// - make_domains(spec, topology): "numa" (a domain per node), "l3" (a domain
//   per L3 cache; "numa" without L3 information) or the administrator's list
//   "CORES@NODE; ...", CORES as Linux's lists ("0-7,16-23"), @NODE optional
//   when the cores are of one node. Checked: every core allowed to the
//   process and in one domain only, every node existing, no domain empty; a
//   refusal names the core or the node.
// - pin_current_thread(domain): the calling thread runs on the domain's cores.

#pragma once

#include <memoria/core/error.hpp>

#include <pthread.h>
#include <sched.h>

#include <algorithm>
#include <charconv>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace memoria::reactor {

struct Topology {
    std::vector<int> allowed;               // cores the process may run on, ascending
    std::map<int, int> node_of;             // core: its NUMA node
    std::vector<int> nodes;                 // the nodes, ascending
    std::vector<std::vector<int>> l3;       // cores sharing an L3, each ascending
};

struct CpuDomain {
    int id{};
    std::vector<int> cores;                 // ascending
    int node{};
    friend bool operator==(const CpuDomain&, const CpuDomain&) = default;
};

// Linux's CPU list ("0-7,16-23", "3", ""), ascending, without repeats.
inline Expected<std::vector<int>> parse_cpu_list(std::string_view text)
{
    std::vector<int> r;
    auto trim = [](std::string_view s) {
        while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\n')) s.remove_prefix(1);
        while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\n')) s.remove_suffix(1);
        return s;
    };
    text = trim(text);
    if (text.empty()) return r;
    auto number = [&](std::string_view s) -> Expected<int> {
        s = trim(s);
        int v = -1;
        auto [p, ec] = std::from_chars(s.data(), s.data() + s.size(), v);
        if (s.empty() || ec != std::errc() || p != s.data() + s.size() || v < 0 || v > 65535) {
            return make_error(ErrorCode::PARSE_ERROR, "\"{}\" is not a core's number", s);
        }
        return v;
    };
    size_t i = 0;
    while (i <= text.size()) {
        size_t end = text.find(',', i);
        if (end == std::string_view::npos) end = text.size();
        const std::string_view item = text.substr(i, end - i);
        const size_t dash = item.find('-');
        LOGOS_TRY(int from, number(item.substr(0, dash)));
        int to = from;
        if (dash != std::string_view::npos) {
            LOGOS_TRY(int hi, number(item.substr(dash + 1)));
            to = hi;
            if (to < from) return make_error(ErrorCode::PARSE_ERROR, "\"{}\": a range from a higher core to a lower", trim(item));
        }
        for (int c = from; c <= to; c++) r.push_back(c);
        i = end + 1;
    }
    std::sort(r.begin(), r.end());
    r.erase(std::unique(r.begin(), r.end()), r.end());
    return r;
}

// The shortest list for `cores` ("0-7,16-23").
inline std::string format_cpu_list(const std::vector<int>& cores)
{
    std::string r;
    for (size_t i = 0; i < cores.size();) {
        size_t j = i;
        while (j + 1 < cores.size() && cores[j + 1] == cores[j] + 1) j++;
        if (!r.empty()) r += ',';
        r += std::to_string(cores[i]);
        if (j > i) r += '-' + std::to_string(cores[j]);
        i = j + 1;
    }
    return r;
}

// "0-7,16-23@0; 8-15,24-31@0": what make_domains() takes back.
inline std::string describe_domains(const std::vector<CpuDomain>& ds)
{
    std::string r;
    for (const auto& d: ds) {
        if (!r.empty()) r += "; ";
        r += format_cpu_list(d.cores) + "@" + std::to_string(d.node);
    }
    return r;
}

inline Topology discover_topology()
{
    Topology t;
    cpu_set_t set;
    CPU_ZERO(&set);
    if (sched_getaffinity(0, sizeof set, &set) == 0) {
        for (int c = 0; c < CPU_SETSIZE; c++) {
            if (CPU_ISSET(c, &set)) t.allowed.push_back(c);
        }
    }
    auto read_line = [](const std::filesystem::path& p) {
        std::ifstream in(p);
        std::string s;
        std::getline(in, s);
        return s;
    };
    std::error_code ec;
    for (const auto& e: std::filesystem::directory_iterator("/sys/devices/system/node", ec)) {
        const std::string name = e.path().filename().string();
        if (!name.starts_with("node") || name.size() == 4 || name.find_first_not_of("0123456789", 4) != std::string::npos) continue;
        const int node = std::atoi(name.c_str() + 4);
        if (auto cores = parse_cpu_list(read_line(e.path() / "cpulist"))) {
            t.nodes.push_back(node);
            for (int c: *cores) t.node_of[c] = node;
        }
    }
    std::sort(t.nodes.begin(), t.nodes.end());
    std::vector<std::vector<int>> groups;
    for (int c: t.allowed) {
        const auto p = std::filesystem::path("/sys/devices/system/cpu") / ("cpu" + std::to_string(c)) / "cache" / "index3" / "shared_cpu_list";
        if (auto cores = parse_cpu_list(read_line(p)); cores && !cores->empty()) {
            if (std::find(groups.begin(), groups.end(), *cores) == groups.end()) groups.push_back(*cores);
        }
    }
    std::sort(groups.begin(), groups.end());
    t.l3 = std::move(groups);
    return t;
}

namespace detail {

inline int node_of(const Topology& t, int core)
{
    auto it = t.node_of.find(core);
    return it == t.node_of.end() ? (t.nodes.empty() ? 0 : t.nodes.front()) : it->second;
}

inline std::vector<int> allowed_of(const Topology& t, const std::vector<int>& cores)
{
    std::vector<int> r;
    std::set_intersection(cores.begin(), cores.end(), t.allowed.begin(), t.allowed.end(), std::back_inserter(r));
    return r;
}

}

inline Expected<std::vector<CpuDomain>> make_domains(std::string_view spec, const Topology& t)
{
    std::vector<CpuDomain> ds;
    if (t.allowed.empty()) return make_error(ErrorCode::INVALID_ARGUMENT, "domains: the process may run on no core");
    const std::string_view s = spec;
    if (s == "numa" || s.empty() || (s == "l3" && t.l3.empty())) {
        std::map<int, std::vector<int>> by_node;
        for (int c: t.allowed) by_node[detail::node_of(t, c)].push_back(c);
        for (auto& [node, cores]: by_node) ds.push_back(CpuDomain{int(ds.size()), std::move(cores), node});
        return ds;
    }
    if (s == "l3") {
        std::vector<int> covered;
        for (const auto& g: t.l3) {
            auto cores = detail::allowed_of(t, g);
            if (cores.empty()) continue;
            covered.insert(covered.end(), cores.begin(), cores.end());
            ds.push_back(CpuDomain{int(ds.size()), cores, detail::node_of(t, cores.front())});
        }
        std::sort(covered.begin(), covered.end());
        // Allowed cores without L3 information: a domain of their own.
        std::vector<int> rest;
        std::set_difference(t.allowed.begin(), t.allowed.end(), covered.begin(), covered.end(), std::back_inserter(rest));
        if (!rest.empty()) ds.push_back(CpuDomain{int(ds.size()), rest, detail::node_of(t, rest.front())});
        return ds;
    }
    // The administrator's.
    std::map<int, int> domain_of;   // core: its domain's number (1-based, as written)
    size_t i = 0;
    while (i <= s.size()) {
        size_t end = s.find(';', i);
        if (end == std::string_view::npos) end = s.size();
        std::string_view item = s.substr(i, end - i);
        i = end + 1;
        while (!item.empty() && item.front() == ' ') item.remove_prefix(1);
        while (!item.empty() && item.back() == ' ') item.remove_suffix(1);
        if (item.empty() && end == s.size() && !ds.empty()) break;   // a trailing ';'
        const int number = int(ds.size()) + 1;
        const size_t at = item.find('@');
        auto cores = parse_cpu_list(item.substr(0, at));
        if (!cores) {
            return make_error(ErrorCode::PARSE_ERROR, "domain {} (\"{}\"): {}", number, item, to_string(cores.error()));
        }
        if (cores->empty()) return make_error(ErrorCode::INVALID_ARGUMENT, "domain {} (\"{}\") has no cores", number, item);
        for (int c: *cores) {
            if (!std::binary_search(t.allowed.begin(), t.allowed.end(), c)) {
                return make_error(ErrorCode::INVALID_ARGUMENT, "core {} of domain {} is not one the process may run on (allowed: {})",
                                  c, number, format_cpu_list(t.allowed));
            }
            if (auto [it, fresh] = domain_of.emplace(c, number); !fresh) {
                return make_error(ErrorCode::INVALID_ARGUMENT, "core {} is in domains {} and {}", c, it->second, number);
            }
        }
        int node;
        if (at != std::string_view::npos) {
            const std::string_view n = item.substr(at + 1);
            int v = -1;
            auto [p, ec] = std::from_chars(n.data(), n.data() + n.size(), v);
            if (n.empty() || ec != std::errc() || p != n.data() + n.size()) {
                return make_error(ErrorCode::PARSE_ERROR, "domain {}: \"{}\" is not a memory node's number", number, n);
            }
            if (!t.nodes.empty() ? !std::binary_search(t.nodes.begin(), t.nodes.end(), v) : v != 0) {
                std::vector<int> nodes = t.nodes.empty() ? std::vector<int>{0} : t.nodes;
                return make_error(ErrorCode::INVALID_ARGUMENT, "memory node {} of domain {} does not exist (nodes: {})",
                                  v, number, format_cpu_list(nodes));
            }
            node = v;
        }
        else {
            node = detail::node_of(t, cores->front());
            for (int c: *cores) {
                if (detail::node_of(t, c) != node) {
                    return make_error(ErrorCode::INVALID_ARGUMENT,
                                      "domain {}: cores {} and {} are of memory nodes {} and {}; name its node (CORES@NODE)",
                                      number, cores->front(), c, node, detail::node_of(t, c));
                }
            }
        }
        ds.push_back(CpuDomain{number - 1, std::move(*cores), node});
    }
    if (ds.empty()) return make_error(ErrorCode::INVALID_ARGUMENT, "domains: none given");
    return ds;
}

// The calling thread runs on `d`'s cores.
inline Expected<void> pin_current_thread(const CpuDomain& d)
{
    cpu_set_t set;
    CPU_ZERO(&set);
    for (int c: d.cores) CPU_SET(c, &set);
    if (int rc = pthread_setaffinity_np(pthread_self(), sizeof set, &set); rc != 0) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "the thread not bound to cores {}: error {}", format_cpu_list(d.cores), rc);
    }
    return {};
}

}
