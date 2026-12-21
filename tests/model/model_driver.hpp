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

// The driver of the container model tests (README.md in this directory).
//
// An operation is data: a kind and its arguments, printed as
// "kind(a,b,c)". A test's harness makes the next one from the state and the
// phase of the run, applies it to the container and the model, and checks
// the leaves and paths it touched. The driver runs the phases: the tree
// grows to the depth the plan asks for, changes at its boundaries, is
// emptied, grows again, and changes some more. After each operation a few
// queries aimed at the tree's boundaries; full checks (every leaf, the
// container's check()) after steps 1, 2, 4, 8, ..., when the tree's height
// changes, at the end of each phase and at the end of the run.
//
// The queries after an operation take their random numbers from the seed
// and the operation's text, so a list of operations is a run of its own:
//   MEMORIA_MODEL_SEED=<seed> MEMORIA_MODEL_REPLAY='<list>' memoria_model_tests "<test>"
// (the list is "kind(a,b);kind;..."; white space in it does not matter)
// repeats it. On a failure the driver reduces the list to a small one that
// still fails (delta debugging over the steps, then over batch sizes, each
// candidate run in a child process) and prints it so.
//
// Environment, besides model_support.hpp's:
//   MEMORIA_MODEL_REPLAY          a list of operations to run instead of a generated one
//   MEMORIA_MODEL_SHRINK_SECONDS  the time the reduction may take (60; 0: none)
//   MEMORIA_MODEL_FULL_EVERY      a full check every N steps as well (0: only the schedule)
//   MEMORIA_MODEL_TRIAL_SECONDS   the time a candidate of the reduction may run (3 times the run, 5 at least)
//   MEMORIA_MODEL_REDUCE=1        with MEMORIA_MODEL_REPLAY: only reduce the list (for one that hangs)
//   MEMORIA_MODEL_HANG_SECONDS    print the steps so far and exit after this long (300; 0: never)

#include "model_support.hpp"

#include <memoria/core/tools/assert.hpp>

#include <cctype>
#include <chrono>
#include <csignal>
#include <fcntl.h>
#include <memory>
#include <string>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

namespace memoria::tests::model {

struct Op {
    std::string kind;
    std::vector<uint64_t> args;

    Op() = default;
    Op(std::string k, std::vector<uint64_t> a = {}): kind(std::move(k)), args(std::move(a)) {}

    uint64_t arg(size_t i) const { return i < args.size() ? args[i] : 0; }

    std::string text() const
    {
        std::string s = kind;
        if (!args.empty()) {
            s += "(";
            for (size_t c = 0; c < args.size(); c++) {
                s += (c ? "," : "") + std::to_string(args[c]);
            }
            s += ")";
        }
        return s;
    }
};

inline std::string ops_text(const std::vector<Op>& ops)
{
    std::string s;
    for (const auto& op: ops) {
        s += (s.empty() ? "" : ";") + op.text();
    }
    return s;
}

// The inverse of ops_text(): "kind(a,b);kind;kind(c)". White space is
// ignored, so that a line wrapped by the test framework still parses.
inline std::vector<Op> parse_ops(const std::string& text0)
{
    std::string text;
    for (char c: text0) {
        if (!std::isspace(static_cast<unsigned char>(c))) text += c;
    }
    std::vector<Op> ops;
    size_t i = 0;
    while (i < text.size())
    {
        Op op;
        while (i < text.size() && text[i] != '(' && text[i] != ';') op.kind += text[i++];
        if (i < text.size() && text[i] == '(') {
            i++;
            while (i < text.size() && text[i] != ')') {
                size_t end = 0;
                op.args.push_back(std::stoull(text.substr(i), &end, 0));
                i += end;
                if (i < text.size() && text[i] == ',') i++;
            }
            i++;
        }
        if (!op.kind.empty()) {
            ops.push_back(std::move(op));
        }
        if (i < text.size() && text[i] == ';') i++;
    }
    return ops;
}

inline uint64_t mix64(uint64_t x)
{
    x += 0x9e3779b97f4a7c15ull;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ull;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebull;
    return x ^ (x >> 31);
}

inline uint64_t text_hash(const std::string& s)
{
    uint64_t h = 1469598103934665603ull;
    for (char c: s) {
        h = (h ^ static_cast<uint8_t>(c)) * 1099511628211ull;
    }
    return h;
}

enum class Phase { grow, churn, drain, clear, tail };

inline const char* phase_name(Phase p)
{
    switch (p) {
        case Phase::grow:  return "grow";
        case Phase::churn: return "churn";
        case Phase::drain: return "drain";
        case Phase::clear: return "clear";
        case Phase::tail:  return "tail";
    }
    return "?";
}

// One container and its model, as the driver sees them.
class Harness {
public:
    virtual ~Harness() = default;

    // The next operation for the phase, made from the current state.
    // Phase::clear asks for one that empties the container.
    virtual Op generate(Rng& rng, Phase phase) = 0;

    // Applies the operation (its arguments clamped to the state), mirrors it
    // on the model and checks what it touched. The trace has begun the step.
    virtual void apply(const Op& op) = 0;

    // `n` queries, aimed at the tree's boundaries, against the model.
    virtual void queries(Rng& rng, size_t n) = 0;

    // Every leaf against the model and the container's check().
    virtual void full() = 0;

    virtual size_t size() = 0;
    virtual size_t height() = 0;
    virtual size_t leaves() = 0;

    // The argument of an operation of this kind that is a batch size, for
    // the reduction; -1 for none.
    virtual int count_arg(const std::string& kind) const { (void)kind; return -1; }

    // A failed run leaves the store as it is; temporary files go.
    virtual void cleanup() {}
};

struct Plan {
    size_t height{3};        // levels the tree grows to
    size_t grow_limit{600};  // steps to reach them
    size_t churn{1200};      // steps that change the grown tree
    size_t cycles{3};        // times it is emptied and grown again
    size_t drain_limit{150}; // removal steps before one that empties it
    size_t tail{300};        // steps after each growth again
    size_t queries{6};       // queries after a step
    bool drains{true};       // the container can be emptied

    // MEMORIA_MODEL_SCALE scales the steps of each phase and the cycles.
    Plan scaled_plan() const
    {
        Plan p = *this;
        p.churn = scaled(churn);
        p.tail = scaled(tail);
        p.cycles = scaled(cycles);
        return p;
    }
};

struct RunStats {
    size_t steps{};
    size_t full_checks{};
    size_t max_height{};
    size_t root_grew{};
    size_t root_shrank{};
    size_t leaves_added{};
    size_t leaves_removed{};
    size_t emptied{};

    std::string text() const
    {
        return std::to_string(steps) + " steps, " + std::to_string(full_checks) + " full checks, height up to " +
               std::to_string(max_height) + ", root grew " + std::to_string(root_grew) + " and shrank " +
               std::to_string(root_shrank) + " times, leaves added " + std::to_string(leaves_added) +
               ", removed " + std::to_string(leaves_removed) + ", emptied " + std::to_string(emptied) + " times";
    }
};

// Runs operations on a harness: the checks after each, the schedule of full
// checks, the counts of structure changes.
class Runner {
    Trace& trace_;
    Harness& h_;
    uint64_t seed_;
    Plan plan_;
    size_t next_full_{1};
    size_t height_{};
    size_t leaves_{};

public:
    RunStats stats;

    Runner(Trace& trace, Harness& h, uint64_t seed, const Plan& plan):
        trace_(trace), h_(h), seed_(seed), plan_(plan)
    {
        height_ = h_.height();
        leaves_ = h_.leaves();
    }

    static size_t full_every() {
        static size_t n = env_u64("MEMORIA_MODEL_FULL_EVERY", 0);
        return n;
    }

    void full()
    {
        stats.full_checks++;
        h_.full();
    }

    void run(const Op& op)
    {
        size_t step = ++stats.steps;
        trace_.begin(step, op.text());
        h_.apply(op);

        Rng q(mix64(seed_ ^ text_hash(op.text())));
        h_.queries(q, plan_.queries);

        size_t height = h_.height();
        size_t leaves = h_.leaves();
        bool due = step == next_full_ || (full_every() && step % full_every() == 0);
        if (step == next_full_) {
            next_full_ *= 2;
        }
        if (height != height_) {
            (height > height_ ? stats.root_grew : stats.root_shrank) += height > height_ ? height - height_ : height_ - height;
            due = true;
        }
        if (leaves > leaves_) stats.leaves_added += leaves - leaves_;
        else stats.leaves_removed += leaves_ - leaves;
        if (h_.size() == 0) stats.emptied++;
        height_ = height;
        leaves_ = leaves;
        stats.max_height = std::max(stats.max_height, height);
        if (due) {
            full();
        }
    }

    void finish()
    {
        trace_.begin(stats.steps + 1, "final check");
        full();
        Rng q(mix64(seed_ ^ 0x66696e616cull));
        h_.queries(q, plan_.queries * 8);
    }

    void replay(const std::vector<Op>& ops)
    {
        for (const auto& op: ops) {
            run(op);
        }
        finish();
    }

    // The phases; every operation made goes to `ops` before it runs.
    void generate(Rng& rng, std::vector<Op>& ops)
    {
        auto step = [&](Phase phase) {
            ops.push_back(h_.generate(rng, phase));
            run(ops.back());
        };
        auto grow = [&](const char* what) {
            size_t n = 0;
            while (h_.height() < plan_.height) {
                trace_.expect(n++ < plan_.grow_limit, std::string(what) + ": the tree has " + std::to_string(h_.height()) +
                              " levels after " + std::to_string(plan_.grow_limit) + " steps, the plan asks for " +
                              std::to_string(plan_.height));
                step(Phase::grow);
            }
            full();
        };

        grow("growing");
        for (size_t c = 0; c < plan_.churn; c++) {
            step(Phase::churn);
        }
        full();

        for (size_t cycle = 0; cycle < plan_.cycles; cycle++)
        {
            if (plan_.drains) {
                size_t n = 0;
                while (h_.size() > 0) {
                    step(n++ < plan_.drain_limit ? Phase::drain : Phase::clear);
                    trace_.expect(n < plan_.drain_limit + 10, "the container is not empty after " + std::to_string(n) + " removal steps");
                }
                // A removal of everything leaves a root leaf. Removals one
                // by one may leave the root with one empty leaf: a child
                // smaller than the root does not take its place.
                trace_.expect(h_.height() <= 2, "the emptied tree has " + std::to_string(h_.height()) + " levels");
                full();
                grow("growing again");
            }
            for (size_t c = 0; c < plan_.tail; c++) {
                step(Phase::tail);
            }
            full();
        }
        finish();

        trace_.expect(stats.root_grew + 1 >= plan_.height, "the root did not grow to the plan's height");
        trace_.expect(!plan_.drains || stats.root_shrank > 0, "the root never shrank");
        trace_.expect(stats.leaves_added > 0, "no leaf was added");
    }
};

// A run that hangs: after MEMORIA_MODEL_HANG_SECONDS (300; 0: never) the
// process prints the operations so far as a replay line and exits, so that
// MEMORIA_MODEL_REDUCE can reduce them. Best effort: the handler builds a
// string, which a process that hangs (not one that crashed) survives.
namespace detail {
inline const std::vector<Op>* hang_ops{};
inline std::string hang_test;
inline uint64_t hang_seed{};

inline void on_hang(int)
{
    std::string s = "\n" + hang_test + ": no result in time (a hang?) after " +
                    std::to_string(hang_ops ? hang_ops->size() : 0) + " steps\n  replay: MEMORIA_MODEL_SEED=" +
                    std::to_string(hang_seed) + " MEMORIA_MODEL_REDUCE=1 MEMORIA_MODEL_REPLAY='" +
                    (hang_ops ? ops_text(*hang_ops) : std::string()) + "' memoria_model_tests \"" + hang_test + "\"\n";
    ssize_t w = ::write(1, s.data(), s.size());
    (void)w;
    std::_Exit(3);
}
}

inline uint64_t shrink_seconds() {
    return env_u64("MEMORIA_MODEL_SHRINK_SECONDS", 60);
}

using MakeHarness = std::function<std::unique_ptr<Harness> (Trace&)>;

namespace detail {

// Runs `ops` in a child process; true when it fails (an exception, an
// assertion, a crash, or no result in `seconds`: a hang). `message` gets
// the failure's text.
inline bool replay_fails(const std::string& test, uint64_t seed, const Plan& plan, const MakeHarness& make,
                         const std::vector<Op>& ops, unsigned seconds, std::string& message)
{
    int fds[2];
    if (::pipe(fds) != 0) {
        return false;
    }
    std::cout.flush();
    std::cerr.flush();
    pid_t pid = ::fork();
    if (pid < 0) {
        ::close(fds[0]);
        ::close(fds[1]);
        return false;
    }
    if (pid == 0)
    {
        ::close(fds[0]);
        int null = ::open("/dev/null", O_WRONLY);
        if (null >= 0) {
            ::dup2(null, 1);
            ::dup2(null, 2);
        }
        ::signal(SIGALRM, SIG_DFL);
        ::alarm(seconds ? seconds : 1);
        int status = 0;
        std::string what;
        {
            AssertionScope scope;
            try {
                Trace trace(test, seed);
                auto h = make(trace);
                Runner r(trace, *h, seed, plan);
                r.replay(ops);
                h->cleanup();
            }
            catch (const std::exception& ex) {
                what = ex.what();
                status = 1;
            }
            catch (...) {
                what = "an exception that is not a std::exception";
                status = 1;
            }
        }
        if (!what.empty()) {
            ssize_t w = ::write(fds[1], what.data(), what.size());
            (void)w;
        }
        ::close(fds[1]);
        std::_Exit(status);
    }

    ::close(fds[1]);
    std::string out;
    char buf[4096];
    ssize_t n;
    while ((n = ::read(fds[0], buf, sizeof(buf))) > 0) {
        out.append(buf, static_cast<size_t>(n));
    }
    ::close(fds[0]);

    int wstatus = 0;
    ::waitpid(pid, &wstatus, 0);
    bool failed = (WIFEXITED(wstatus) && WEXITSTATUS(wstatus) != 0) || WIFSIGNALED(wstatus);
    if (failed) {
        message = !out.empty() ? out :
                  WIFSIGNALED(wstatus) && WTERMSIG(wstatus) == SIGALRM ? "no result in " + std::to_string(seconds) + " s (a hang)" :
                  WIFSIGNALED(wstatus) ? "killed by signal " + std::to_string(WTERMSIG(wstatus)) :
                  "exit status " + std::to_string(WEXITSTATUS(wstatus));
    }
    return failed;
}

}

// Reduces a failing list: delta debugging over the steps (remove chunks of
// n, then 2n pieces, while the rest still fails), then halves the batch
// sizes. Bounded by MEMORIA_MODEL_SHRINK_SECONDS; a candidate that runs
// longer than `trial_seconds` counts as failing (a hang).
inline std::string shrink(const std::string& test, uint64_t seed, const Plan& plan, const MakeHarness& make,
                          const Harness* proto, std::vector<Op> ops, unsigned trial_seconds)
{
    using Clock = std::chrono::steady_clock;
    const auto budget = std::chrono::seconds(shrink_seconds());
    const auto start = Clock::now();
    auto left = [&]() -> long {
        return std::chrono::duration_cast<std::chrono::seconds>(budget - (Clock::now() - start)).count();
    };

    size_t trials = 0;
    std::string message;
    auto fails = [&](const std::vector<Op>& candidate) {
        long l = left();
        if (l <= 0) return false;
        trials++;
        std::string m;
        bool f = detail::replay_fails(test, seed, plan, make, candidate,
                                      std::min(trial_seconds, static_cast<unsigned>(l)), m);
        if (f) message = m;
        return f;
    };

    const size_t original = ops.size();
    if (!fails(ops)) {
        return "  the reduction: the list does not fail when replayed in a child process (" + std::to_string(original) +
               " steps)\n";
    }

    size_t n = 2;
    while (ops.size() >= 2 && left() > 0)
    {
        size_t chunk = (ops.size() + n - 1) / n;
        bool reduced = false;
        for (size_t from = 0; from < ops.size() && left() > 0; from += chunk)
        {
            std::vector<Op> rest(ops.begin(), ops.begin() + static_cast<ptrdiff_t>(from));
            rest.insert(rest.end(), ops.begin() + static_cast<ptrdiff_t>(std::min(ops.size(), from + chunk)), ops.end());
            if (!rest.empty() && fails(rest)) {
                ops = std::move(rest);
                n = std::max<size_t>(n - 1, 2);
                reduced = true;
                break;
            }
        }
        if (!reduced) {
            if (n >= ops.size()) break;
            n = std::min(ops.size(), n * 2);
        }
    }

    // Batch sizes, halved while the list fails.
    for (size_t i = 0; i < ops.size() && left() > 0; i++)
    {
        int a = proto ? proto->count_arg(ops[i].kind) : -1;
        if (a < 0 || static_cast<size_t>(a) >= ops[i].args.size()) continue;
        while (ops[i].args[static_cast<size_t>(a)] > 1 && left() > 0) {
            auto candidate = ops;
            candidate[i].args[static_cast<size_t>(a)] /= 2;
            if (!fails(candidate)) break;
            ops = std::move(candidate);
        }
    }

    long spent = std::chrono::duration_cast<std::chrono::seconds>(Clock::now() - start).count();
    std::string s = "  reduced from " + std::to_string(original) + " to " + std::to_string(ops.size()) + " steps in " +
                    std::to_string(spent) + " s (" + std::to_string(trials) + " runs" +
                    (left() <= 0 ? ", out of time" : "") + "); the reduced run fails with:\n    " + message + "\n";
    s += "  replay: MEMORIA_MODEL_SEED=" + std::to_string(seed) + " MEMORIA_MODEL_REPLAY='" + ops_text(ops) +
         "' memoria_model_tests \"" + test + "\"";
    return s;
}

// A model test: runs the plan once per seed (or the list of
// MEMORIA_MODEL_REPLAY); on a failure reduces the list and reports both.
inline void model_test(const std::string& test, uint64_t seed0, const Plan& plan0, const MakeHarness& make)
{
    const Plan plan = plan0.scaled_plan();
    run_seeds(test, seed0, [&](Trace& trace, Rng& rng) {
        const char* replay = std::getenv("MEMORIA_MODEL_REPLAY");
        const uint64_t trial_env = env_u64("MEMORIA_MODEL_TRIAL_SECONDS", 0);

        // MEMORIA_MODEL_REDUCE=1 with a list: only the reduction, each
        // candidate in a child process (for a list that hangs or crashes).
        if (replay && *replay && env_u64("MEMORIA_MODEL_REDUCE", 0)) {
            auto proto = make(trace);
            std::string report = shrink(test, trace.seed(), plan, make, proto.get(), parse_ops(replay),
                                        static_cast<unsigned>(trial_env ? trial_env : 30));
            std::cout << test << ": " << report << std::endl;
            proto->cleanup();
            trace.fail("the reduction of MEMORIA_MODEL_REPLAY:\n" + report);
        }

        std::vector<Op> ops;
        std::string failure;

        detail::hang_ops = &ops;
        detail::hang_test = test;
        detail::hang_seed = trace.seed();
        const uint64_t hang = env_u64("MEMORIA_MODEL_HANG_SECONDS", 300);
        if (hang) {
            ::signal(SIGALRM, detail::on_hang);
            ::alarm(static_cast<unsigned>(hang));
        }
        std::unique_ptr<Harness> h;
        auto t0 = std::chrono::steady_clock::now();
        RunStats stats;
        {
            AssertionScope scope;
            try {
                h = make(trace);
                Runner r(trace, *h, trace.seed(), plan);
                try {
                    if (replay && *replay) {
                        ops = parse_ops(replay);
                        r.replay(ops);
                    }
                    else {
                        r.generate(rng, ops);
                    }
                }
                catch (...) {
                    stats = r.stats;
                    throw;
                }
                stats = r.stats;
            }
            catch (const std::exception& ex) {
                failure = ex.what();
            }
            catch (...) {
                failure = "an exception that is not a std::exception";
            }
        }
        ::alarm(0);
        detail::hang_ops = nullptr;
        double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        std::cout << test << ": " << stats.text() << ", " << secs << " s" << std::endl;

        if (failure.empty()) {
            h->cleanup();
            return;
        }

        // The failed run's store may be in any state; it is not destroyed.
        if (h) {
            h->cleanup();
        }
        Harness* proto = h.release();
        std::string report = "\n  steps: " + std::to_string(ops.size()) + ", failed after " + std::to_string(secs) + " s\n";
        if (!(replay && *replay) && shrink_seconds() > 0 && !ops.empty()) {
            std::cout << test << ": reducing the failing list of " << ops.size() << " steps" << std::endl;
            unsigned trial = static_cast<unsigned>(trial_env ? trial_env : std::max(5.0, 3 * secs + 2));
            report += shrink(test, trace.seed(), plan, make, proto, ops, trial);
        }
        else {
            report += "  replay: MEMORIA_MODEL_SEED=" + std::to_string(trace.seed()) + " MEMORIA_MODEL_REPLAY='" +
                      ops_text(ops) + "' memoria_model_tests \"" + test + "\"";
        }
        // The framework wraps long lines; the replay line goes out whole too.
        std::cout << test << ": " << report << std::endl;
        throw ModelFailure(failure + report);
    });
}

}
