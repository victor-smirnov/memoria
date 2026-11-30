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

#pragma once

// What a ride returns and what its trace records, the same for the compiled
// ride (driver.hpp) and the interpreter (interpreter.hpp), so that the two
// are compared field by field and step by step.

#include <memoria/prototypes/bt/rides/ride.hpp>

#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <vector>

namespace memoria::bt::rides {

inline constexpr size_t no_position = std::numeric_limits<size_t>::max();

// The accumulated measures: the guide's (one or two) and the side
// accumulators', in the order of the description. Relative to the start of
// the ride: from the root, a prefix from the first element; from a
// position, what the ride passed from there (forward [start, found),
// backward (found, start]); uptree, the prefix before the position.
struct Accumulated {
    uint64_t guide[max_guide_measures]{};
    uint64_t also[max_side]{};

    bool operator==(const Accumulated&) const = default;
};

struct Result {
    bool found{};
    bool exact{};           // MAX: the key at the position equals the target
    bool before_start{};
    bool after_end{};
    size_t leaf_pos{};      // in the ride's stream, in the final leaf
    size_t leaf_size{};     // the final leaf's size in that stream
    Accumulated acc{};

    bool operator==(const Result&) const = default;
};

// One node of a ride.
struct TraceStep {
    int level{};            // 0 for a leaf
    bool climbing{};        // on the way up of a ride from a position
    size_t from{};          // the range searched: forward [from, to), backward
    size_t to{};            //   from `from` down to `to` (0); uptree [0, to)
    size_t chosen{};        // the child or the position; no_position when not found
    bool found{};
    Accumulated before{};
    Accumulated after{};

    bool operator==(const TraceStep&) const = default;
};

using Trace = std::vector<TraceStep>;

inline std::string pos_text(size_t p) {
    return p == no_position ? std::string("none") : std::to_string(p);
}

inline std::string acc_text(const Accumulated& a, const Ride& r)
{
    std::string out = "guide";
    for (int i = 0; i < max_guide_measures; i++) {
        if (r.guide.m[i].valid()) out += " " + std::to_string(a.guide[i]);
    }
    for (int i = 0; i < max_side; i++) {
        if (r.also[i].valid()) out += (i == 0 ? ", also " : " ") + std::to_string(a.also[i]);
    }
    return out;
}

inline std::string result_text(const Result& x, const Ride& r)
{
    std::string out = "position " + std::to_string(x.leaf_pos) + " of " + std::to_string(x.leaf_size);
    if (x.found) out += ", found";
    if (x.exact) out += ", exact";
    if (x.before_start) out += ", before the start";
    if (x.after_end) out += ", after the end";
    return out + "; " + acc_text(x.acc, r);
}

inline std::string step_text(const TraceStep& s, const Ride& r)
{
    std::string out = (s.level ? "branch level " + std::to_string(s.level) : std::string("leaf"));
    out += s.climbing ? " (up)" : "";
    out += ": [" + pos_text(s.from) + ", " + pos_text(s.to) + ") -> " + pos_text(s.chosen);
    out += s.found ? " found; " : " not found; ";
    out += acc_text(s.before, r) + " => " + acc_text(s.after, r);
    return out;
}

inline std::string trace_text(const Trace& t, const Ride& r)
{
    std::string out;
    for (const TraceStep& s: t) {
        out += "  " + step_text(s, r) + "\n";
    }
    return out;
}

// The first difference of two traces, or empty.
inline std::string trace_diff(const Trace& a, const Trace& b, const Ride& r)
{
    size_t n = a.size() < b.size() ? a.size() : b.size();
    for (size_t i = 0; i < n; i++) {
        if (!(a[i] == b[i])) {
            return "step " + std::to_string(i) + ": " + step_text(a[i], r) + " vs " + step_text(b[i], r);
        }
    }
    if (a.size() != b.size()) {
        return "the traces have " + std::to_string(a.size()) + " and " + std::to_string(b.size()) + " steps";
    }
    return {};
}

}
