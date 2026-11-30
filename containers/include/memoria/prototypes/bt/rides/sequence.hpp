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

// Sequences of rides as values (docs/btfl-rides-design.md, "The model":
// sequences of rides). A ride's result feeds the next ride's start or
// target:
//
//   constexpr RideSequence rank_range = ride_sequence({
//       .name  = "rank_range",
//       .steps = {
//           {&seek_rank, argument()},                 // descend to `start`
//           {&skip_fw_count, argument_minus_guide()}, // on to `end`
//       },
//   });
//
// The start of a step follows from its ride: from the root, or from a
// position, which is the caller's for step 0 and the final position of the
// step before for the others (in its final leaf, translated to the ride's
// stream through the structure stream when the two rides' streams differ).
// The target of a step is the run's argument for it, that argument minus
// the guide the step before accumulated (an absolute target made relative
// to where the step before ended), or a side accumulator of the step before
// plus the argument.
//
// The rides of a sequence are named constexpr Rides (pointers to them), so
// the sequence is a constexpr value and the compiler sees all of it.
// check() checks it as a whole: each ride, then how the steps connect.
// describe() prints both. Plain C++, no reflection.

#include <memoria/prototypes/bt/rides/check.hpp>
#include <memoria/prototypes/bt/rides/result.hpp>

#include <string>
#include <vector>

namespace memoria::bt::rides {

enum class TargetFrom: uint8_t {
    none,                   // no step: the steps of a sequence end here
    argument,               // the run's argument for the step
    argument_minus_guide,   // the argument minus the guide of the step before
    side_plus_argument      // a side accumulator of the step before plus the argument
};

struct TargetLink {
    TargetFrom from{TargetFrom::none};
    int side{-1};
};

constexpr TargetLink argument() noexcept { return TargetLink{TargetFrom::argument, -1}; }
constexpr TargetLink argument_minus_guide() noexcept { return TargetLink{TargetFrom::argument_minus_guide, -1}; }
constexpr TargetLink side_plus_argument(int side) noexcept { return TargetLink{TargetFrom::side_plus_argument, side}; }

inline constexpr int max_steps = 4;

// A step is a ride and its target link. A step is there when its link is:
// whether the address of a ride is null is not a constant expression under
// UBSan's null checks for an inline variable template.
struct SeqStep {
    const Ride* ride{};
    TargetLink target{};

    constexpr bool present() const noexcept { return target.from != TargetFrom::none; }
};

struct RideSequence {
    const char* name{""};
    SeqStep steps[max_steps]{};

    // The steps up to the first empty one.
    constexpr int size() const noexcept {
        int n = 0;
        while (n < max_steps && steps[n].present()) n++;
        return n;
    }
};

constexpr RideSequence ride_sequence(const RideSequence& s) noexcept { return s; }

// Where step i starts.
enum class StepStart: uint8_t { root, caller, previous };

constexpr StepStart step_start(const RideSequence& s, int i) noexcept
{
    if (s.steps[i].ride->start == Start::root) return StepStart::root;
    return i == 0 ? StepStart::caller : StepStart::previous;
}

// The target of step i from the argument and the result of the step before.
constexpr uint64_t step_target(const RideSequence& s, int i, uint64_t arg, const Result* prev) noexcept
{
    const TargetLink& t = s.steps[i].target;
    switch (t.from) {
        case TargetFrom::none:
        case TargetFrom::argument:             return arg;
        case TargetFrom::argument_minus_guide: return arg - prev->acc.guide[0];
        case TargetFrom::side_plus_argument:   return prev->acc.also[t.side] + arg;
    }
    return arg;
}

// ---------------------------------------------------------------------------
// The checker

namespace detail {

constexpr bool guide_additive(const Guide& g) noexcept
{
    return (g.pred == Pred::ge || g.pred == Pred::gt || g.pred == Pred::reaches || g.pred == Pred::custom) &&
           g.m[0].valid() && g.m[0].agg != Agg::max;
}

}

template <typename L, typename C>
constexpr std::vector<std::string> check(const L& l, const C& caps, const RideSequence& s)
{
    std::vector<std::string> out;
    const int n = s.size();
    auto problem = [&](int i, const std::string& what) {
        out.push_back(i < 0 ? str("sequence '", s.name, "': ", what)
                            : str("sequence '", s.name, "', step ", dec(i), ": ", what));
    };

    if (n == 0) {
        problem(-1, "it has no rides");
        return out;
    }
    for (int i = n; i < max_steps; i++) {
        if (s.steps[i].present()) {
            problem(i, "it follows an empty step");
        }
    }

    for (int i = 0; i < n; i++)
    {
        const Ride& r = *s.steps[i].ride;
        for (const std::string& m: check(l, caps, r)) {
            problem(i, m);
        }

        const TargetLink& t = s.steps[i].target;
        const bool from_previous_target = t.from != TargetFrom::argument;

        if (from_previous_target && i == 0) {
            problem(i, "its target comes from the step before it, and there is none");
            continue;
        }
        if (from_previous_target && r.guide.m[0].agg == Agg::max) {
            problem(i, str("its guide ", guide_text(r.guide), " takes a key, not a number from step ", dec(i - 1)));
        }
        if (i == 0) continue;

        const Ride& p = *s.steps[i - 1].ride;
        if (t.from == TargetFrom::argument_minus_guide && !detail::guide_additive(p.guide)) {
            problem(i, str("its target is the argument minus the guide of step ", dec(i - 1), ", and that guide (",
                           guide_text(p.guide), ") accumulates nothing"));
        }
        if (t.from == TargetFrom::side_plus_argument && (t.side < 0 || t.side >= max_side || !p.also[t.side].valid())) {
            problem(i, str("its target reads side accumulator ", dec(t.side), " of step ", dec(i - 1), ", which has ",
                           dec(p.sides()), " side accumulators"));
        }

        const StepStart st = step_start(s, i);
        if (st == StepStart::root && !from_previous_target) {
            problem(i, str("it takes nothing from step ", dec(i - 1),
                           ": it starts from the root and its target is an argument; run it as a ride of its own"));
        }
        if (st == StepStart::previous) {
            const int ps = ride_stream(l, p), rs = ride_stream(l, r);
            if (ps != rs) {
                std::string tp = detail::translation_problem(l, caps, ps, rs);
                if (!tp.empty()) {
                    problem(i, str("it starts where step ", dec(i - 1), " ended, in stream ", dec(ps),
                                   ", and its positions are in stream ", dec(rs), ": ", tp));
                }
            }
        }
    }
    return out;
}

// ---------------------------------------------------------------------------
// Text

template <typename L>
constexpr std::string step_start_text(const L& l, const RideSequence& s, int i)
{
    switch (step_start(s, i)) {
        case StepStart::root:   return "from the root";
        case StepStart::caller: return "at the caller's position";
        case StepStart::previous: {
            const int ps = ride_stream(l, *s.steps[i - 1].ride), rs = ride_stream(l, *s.steps[i].ride);
            std::string out = str("where step ", dec(i - 1), " ended");
            if (ps != rs) put(out, str(", its position translated in the leaf from stream ", dec(ps), " to stream ", dec(rs)));
            return out;
        }
    }
    return "?";
}

constexpr std::string step_target_text(const RideSequence& s, int i)
{
    const TargetLink& t = s.steps[i].target;
    switch (t.from) {
        case TargetFrom::none:
        case TargetFrom::argument:
            return str("argument ", dec(i));
        case TargetFrom::argument_minus_guide:
            return str("argument ", dec(i), " minus the guide of step ", dec(i - 1));
        case TargetFrom::side_plus_argument: {
            const Ride& p = *s.steps[i - 1].ride;
            const bool ok = t.side >= 0 && t.side < max_side && p.also[t.side].valid();
            return str("side accumulator ", dec(t.side), ok ? str(" (", measure_text(p.also[t.side]), ")") : std::string(""),
                       " of step ", dec(i - 1), " plus argument ", dec(i));
        }
    }
    return "?";
}

// The description of every step's ride, with how the steps connect.
template <typename L, typename C>
constexpr std::string describe(const L& l, const C& caps, const RideSequence& s)
{
    const int n = s.size();
    std::string out = str("sequence '", s.name, "': ", dec(n), n == 1 ? " ride\n" : " rides\n");
    for (int i = 0; i < n; i++) {
        put(out, str("step ", dec(i), ": start ", step_start_text(l, s, i), "; target ", step_target_text(s, i), "\n"));
        std::string rd = describe(l, caps, *s.steps[i].ride);
        put(out, "  ");
        for (std::size_t c = 0; c < rd.size(); c++) {
            out.push_back(rd[c]);
            if (rd[c] == '\n' && c + 1 < rd.size()) put(out, "  ");
        }
    }
    for (const std::string& p: check(l, caps, s)) {
        put(out, str("problem: ", p, "\n"));
    }
    return out;
}

// ---------------------------------------------------------------------------
// Results and traces of a sequence

struct SequenceResult {
    int size{};
    Result steps[max_steps]{};

    bool operator==(const SequenceResult& o) const {
        if (size != o.size) return false;
        for (int i = 0; i < size; i++) {
            if (!(steps[i] == o.steps[i])) return false;
        }
        return true;
    }

    const Result& last() const { return steps[size - 1]; }
};

// One trace per step.
using SequenceTrace = std::vector<Trace>;

inline std::string sequence_result_text(const SequenceResult& r, const RideSequence& s)
{
    std::string out;
    for (int i = 0; i < r.size; i++) {
        out += "step " + std::to_string(i) + ": " + result_text(r.steps[i], *s.steps[i].ride) + "\n";
    }
    return out;
}

inline std::string sequence_trace_text(const SequenceTrace& t, const RideSequence& s)
{
    std::string out;
    for (size_t i = 0; i < t.size(); i++) {
        out += "step " + std::to_string(i) + ":\n" + trace_text(t[i], *s.steps[i].ride);
    }
    return out;
}

// The first difference of two traces of a sequence, or empty.
inline std::string sequence_trace_diff(const SequenceTrace& a, const SequenceTrace& b, const RideSequence& s)
{
    const size_t n = a.size() < b.size() ? a.size() : b.size();
    for (size_t i = 0; i < n; i++) {
        std::string d = trace_diff(a[i], b[i], *s.steps[i].ride);
        if (!d.empty()) return "step " + std::to_string(i) + ": " + d;
    }
    if (a.size() != b.size()) {
        return "the traces have " + std::to_string(a.size()) + " and " + std::to_string(b.size()) + " steps";
    }
    return {};
}

}
