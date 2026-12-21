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


// mdatalog: runs a Datalog program (Soufflé's syntax, docs/sql-engine-design.md,
// 5.1) as `souffle` does:
//
//   mdatalog program.dl [-F facts-dir] [-D output-dir | -D- | --expect dir] [--stats]
//
// .input relations are read from the facts directory, .output relations written
// into the output directory (-D-: to stdout). --expect compares every output
// relation with <dir>/<name>.csv as a set of lines (the Soufflé corpus' tests,
// tests/datalog), and .printsize relations with <dir>/<program>.out, Soufflé's standard
// output, when it is there. Errors go to stderr, exit code 1.

#include <memoria/sql/datalog_engine.hpp>
#include <memoria/sql/datalog.hpp>

#include <algorithm>
#include <set>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>

using namespace memoria;

namespace {

// The relations a rule reads negated: such a relation is often the bound of a
// generator (`gen(x+1) :- gen(x), !lim(x).`), and without its facts the
// program does not end, in batch too. The check leaves their facts alone.
std::set<std::string> negated_relations(const ee::Program& p)
{
    std::set<std::string> negated;
    for (const auto& r: p.rules) {
        for (const auto& l: r.body) {
            if (l.kind == ee::LitKind::negation) negated.insert(l.atom.rel);
        }
    }
    return negated;
}

// The relations whose rules are all facts, but the negated ones.
std::set<std::string> fact_relations(const ee::Program& p)
{
    std::set<std::string> with_body, facts;
    for (const auto& r: p.rules) (r.body.empty() ? facts : with_body).insert(r.head.rel);
    const auto negated = negated_relations(p);
    std::set<std::string> out;
    for (const auto& f: facts) {
        if (!with_body.contains(f) && !negated.contains(f)) out.insert(f);
    }
    return out;
}

// `strip`: without the facts of fact_relations (the check gives them).
Expected<sql::DatalogEngine> make_engine(const std::string& text, const std::string& file, bool strip = false)
{
    LOGOS_TRY(auto program, sql::parse_datalog(text, file));
    if (strip) {
        const auto fr = fact_relations(program);
        std::erase_if(program.rules, [&](const ee::Rule& r) { return fr.contains(r.head.rel); });
    }
    LOGOS_TRY(auto analysed, ee::analyse(std::move(program)));
    return sql::DatalogEngine(std::move(analysed));
}

// The law of the incremental mode on a program (docs/sql-engine-design.md, 8.2,
// I5): a part of the facts in batch, the rest in steps with deletions of what
// is there and reinsertions of what was deleted; after each step every
// relation equals a batch run over the facts of the moment.
bool has_witness(const ee::ExprPtr& e);

bool body_has_witness(const std::vector<ee::Literal>& body)
{
    for (const auto& l: body) {
        if (l.kind == ee::LitKind::constraint) {
            if (has_witness(l.cond)) return true;
            continue;
        }
        for (const auto& x: l.atom.args) {
            if (has_witness(x)) return true;
        }
    }
    return false;
}

bool has_witness(const ee::ExprPtr& e)
{
    if (!e) return false;
    if (e->op == ee::ExprOp::aggregate && (!e->witnesses.empty() || body_has_witness(e->body))) return true;
    for (const auto& x: e->args) {
        if (has_witness(x)) return true;
    }
    return false;
}

int dbsp_check(const std::string& text, const std::string& file, const std::string& facts, uint64_t seed)
{
    if (text.find("ord(") != std::string::npos || text.find("autoinc(") != std::string::npos) {
        // ord numbers symbols in the order they come, autoinc counts: both
        // depend on the order of the facts, which the check changes.
        std::cout << "dbsp-check: skipped (ord or autoinc)\n";
        return 0;
    }
    if (text.find("choice-domain") != std::string::npos) {
        // A choice keeps the first tuple of a key that comes: not incremental.
        std::cout << "dbsp-check: skipped (choice-domain)\n";
        return 0;
    }
    auto all = make_engine(text, file);
    if (!all) { std::cerr << to_string(all.error()) << "\n"; return 1; }
    if (auto r = all->load_inputs(facts); !r) { std::cerr << to_string(r.error()) << "\n"; return 1; }
    if (auto r = all->run(); !r) { std::cerr << to_string(r.error()) << "\n"; return 1; }
    const auto fr = fact_relations(all->program());
    for (const auto& r: all->program().rules) {
        bool w = body_has_witness(r.body);
        for (const auto& x: r.head.args) w = w || has_witness(x);
        if (w) {
            // Of equal extrema the witness is the first met (Soufflé's choice
            // is its own): it depends on the order of the facts.
            std::cout << "dbsp-check: skipped (an aggregate's witness)\n";
            return 0;
        }
    }

    // A tuple with records goes from engine to engine as text: a record is a
    // reference into its engine's table (docs/sql-engine-design.md, 5.2.1, V7.2).
    struct Fact {
        std::string rel;
        std::vector<sql::Value> tuple;
        bool present{};
        std::vector<std::string> text;   // a tuple with records: its fields
    };
    auto has_records = [&](const std::string& rel) {
        const auto& p = all->program();
        const auto& attrs = p.rels[size_t(p.find_rel(rel))].attrs;
        return std::ranges::any_of(attrs, [](const ee::Attr& a) { return !a.record.empty(); });
    };
    auto fact = [&](std::string rel, std::vector<sql::Value> t, bool present) {
        Fact f{rel, std::move(t), present, {}};
        if (has_records(rel)) {
            for (size_t c = 0; c < f.tuple.size(); c++) f.text.push_back(all->field_text(rel, c, f.tuple[c]));
        }
        return f;
    };
    // The fact's values in an engine (a tuple with records parsed there).
    auto in = [&](sql::DatalogEngine& e, const Fact& f) -> Expected<std::vector<sql::Value>> {
        if (f.text.empty()) return f.tuple;
        std::vector<std::string_view> v(f.text.begin(), f.text.end());
        return e.parse_tuple(f.rel, v);
    };
    std::vector<Fact> pool;
    const auto negated = negated_relations(all->program());
    std::vector<Fact> fixed;
    for (const auto& rel: all->program().rels) {
        if (!rel.input && !fr.contains(rel.name)) continue;
        if (rel.input && negated.contains(rel.name)) {
            // Loaded once, not changed (as the negated facts above).
            for (auto& t: all->tuples(rel.name)) fixed.push_back(fact(rel.name, std::move(t), true));
            continue;
        }
        for (auto& t: all->tuples(rel.name)) pool.push_back(fact(rel.name, std::move(t), false));
    }
    uint64_t x = seed * 0x9E3779B97F4A7C15ull + 1;
    auto rnd = [&]() { x = x * 6364136223846793005ull + 1442695040888963407ull; return double(x >> 11) / double(1ull << 53); };

    auto inc = make_engine(text, file, true);
    if (!inc) { std::cerr << to_string(inc.error()) << "\n"; return 1; }
    auto add = [&](sql::DatalogEngine& e, const Fact& f) -> Expected<void> {
        LOGOS_TRY(auto t, in(e, f));
        return e.add_tuple(f.rel, t);
    };
    for (const auto& f: fixed) {
        if (auto r = add(*inc, f); !r) { std::cerr << to_string(r.error()) << "\n"; return 1; }
    }
    std::vector<size_t> pending;
    for (size_t i = 0; i < pool.size(); i++) {
        if (rnd() < 0.6) {
            pool[i].present = true;
            if (auto r = add(*inc, pool[i]); !r) { std::cerr << to_string(r.error()) << "\n"; return 1; }
        }
        else {
            pending.push_back(i);
        }
    }
    if (auto r = inc->run(); !r) { std::cerr << to_string(r.error()) << "\n"; return 1; }

    const int steps = 4;
    size_t next = 0;
    for (int st = 0; st < steps; st++) {
        std::vector<sql::DatalogChange> ch;
        const size_t upto = st + 1 == steps ? pending.size() : std::min(pending.size(), next + pending.size() / steps + 1);
        std::vector<bool> touched(pool.size(), false);
        for (; next < upto; next++) {
            Fact& f = pool[pending[next]];
            f.present = true;
            touched[pending[next]] = true;
            ch.push_back({f.rel, *in(*inc, f), 1});
        }
        for (size_t i = 0; i < pool.size(); i++) {
            if (touched[i]) continue;
            Fact& f = pool[i];
            const double r = rnd();
            if (f.present && r < 0.15) {
                f.present = false;
                ch.push_back({f.rel, *in(*inc, f), -1});
            }
            else if (!f.present && st > 0 && r < 0.3 && std::find(pending.begin() + long(next), pending.end(), i) == pending.end()) {
                f.present = true;   // a deleted fact again
                ch.push_back({f.rel, *in(*inc, f), 1});
            }
        }
        auto d = inc->step(ch);
        if (!d) { std::cerr << "step " << st << ": " << to_string(d.error()) << "\n"; return 1; }

        auto ref = make_engine(text, file, true);
        if (!ref) { std::cerr << to_string(ref.error()) << "\n"; return 1; }
        for (const auto& f: fixed) {
            if (auto r = add(*ref, f); !r) { std::cerr << to_string(r.error()) << "\n"; return 1; }
        }
        for (const auto& f: pool) {
            if (f.present) {
                if (auto r = add(*ref, f); !r) { std::cerr << to_string(r.error()) << "\n"; return 1; }
            }
        }
        if (auto r = ref->run(); !r) { std::cerr << to_string(r.error()) << "\n"; return 1; }
        for (const auto& rel: ref->program().rels) {
            // As text, in its order: the engines' records' references differ.
            auto want = ref->lines(rel.name);
            auto got = inc->lines(rel.name);
            std::ranges::sort(want);
            std::ranges::sort(got);
            if (want != got) {
                std::cerr << "dbsp-check: step " << st << ", relation " << rel.name << ": " << got.size()
                          << " tuples incrementally, " << want.size() << " in batch\n";
                std::vector<std::string> extra, missing;
                std::set_difference(got.begin(), got.end(), want.begin(), want.end(), std::back_inserter(extra));
                std::set_difference(want.begin(), want.end(), got.begin(), got.end(), std::back_inserter(missing));
                for (size_t i = 0; i < extra.size() && i < 5; i++) std::cerr << "  extra   " << extra[i] << "\n";
                for (size_t i = 0; i < missing.size() && i < 5; i++) std::cerr << "  missing " << missing[i] << "\n";
                return 1;
            }
        }
    }
    const auto& s = inc->stats();
    std::cout << "dbsp-check: " << pool.size() << " facts, " << steps << " steps equal; strata continued " << s.continued
              << ", recomputed " << s.recomputed << "\n";
    return 0;
}

}

int main(int argc, char** argv)
{
    std::string file, facts = ".", out = ".", expect;
    bool stats = false;
    int64_t dbsp_seed = -1;
    for (int i = 1; i < argc; i++) {
        std::string a = argv[i];
        if (a == "-F" && i + 1 < argc) facts = argv[++i];
        else if (a.rfind("-F", 0) == 0 && a.size() > 2) facts = a.substr(2);
        else if (a == "-D" && i + 1 < argc) out = argv[++i];
        else if (a.rfind("-D", 0) == 0 && a.size() > 2) out = a.substr(2);
        else if (a == "--stats") stats = true;
        else if (a == "--expect" && i + 1 < argc) expect = argv[++i];
        else if (a == "--dbsp-check" && i + 1 < argc) dbsp_seed = std::stoll(argv[++i]);
        else if (!a.empty() && a[0] != '-') file = a;
        else {
            std::cerr << "usage: mdatalog program.dl [-F facts-dir] [-D output-dir | -D-] [--stats] [--expect dir] [--dbsp-check seed]\n";
            return 2;
        }
    }
    if (file.empty()) {
        std::cerr << "usage: mdatalog program.dl [-F facts-dir] [-D output-dir | -D-] [--stats] [--expect dir] [--dbsp-check seed]\n";
        return 2;
    }
    std::ifstream in(file);
    if (!in) {
        std::cerr << "mdatalog: cannot read " << file << "\n";
        return 1;
    }
    std::stringstream ss;
    ss << in.rdbuf();
    const std::string text = ss.str();
    if (dbsp_seed >= 0) {
        return dbsp_check(text, file, facts, uint64_t(dbsp_seed));
    }

    auto program = sql::parse_datalog(text, file);
    if (!program) {
        std::cerr << to_string(program.error()) << "\n";
        return 1;
    }
    auto analysed = ee::analyse(std::move(*program));
    if (!analysed) {
        std::cerr << to_string(analysed.error()) << "\n";
        return 1;
    }
    sql::DatalogEngine interp(std::move(*analysed));
    if (auto r = interp.load_inputs(facts); !r) {
        std::cerr << to_string(r.error()) << "\n";
        return 1;
    }
    if (auto r = interp.run(); !r) {
        std::cerr << to_string(r.error()) << "\n";
        return 1;
    }
    if (!expect.empty()) {
        int bad = 0;
        // .printsize's lines against Soufflé's standard output (`<program>.out`), when it is there.
        if (std::ifstream f(std::filesystem::path(expect) / (std::filesystem::path(file).stem().string() + ".out")); f) {
            std::set<std::string> printed;
            for (std::string l; std::getline(f, l);) printed.insert(l);
            for (const auto& rel: interp.program().rels) {
                if (!rel.printsize) continue;
                const std::string l = rel.name + "\t" + std::to_string(interp.size(rel.name));
                if (!printed.contains(l)) {
                    std::cerr << "printsize: '" << l << "' is not in the expected output\n";
                    bad++;
                }
            }
        }
        for (const auto& rel: interp.program().rels) {
            if (!rel.output) {
                continue;
            }
            auto it = rel.output_params.find("filename");
            const std::string name = it == rel.output_params.end() ? rel.name + ".csv" : it->second;
            std::ifstream f(std::filesystem::path(expect) / name);
            if (!f) {
                std::cerr << name << ": no expected file\n";
                bad++;
                continue;
            }
            // Every line, an empty one too: a tuple whose text is empty
            // (M-R20, M-R13's open item: empty lines were dropped on both
            // sides, and such a tuple missing or extra was not seen).
            std::vector<std::string> want;
            for (std::string l; std::getline(f, l);) {
                want.push_back(l);
            }
            auto d = rel.output_params.find("delimiter");
            // A symbol may hold a line break: the lines are the text's, as in the file.
            std::vector<std::string> got;
            for (const auto& t: interp.lines(rel.name, d == rel.output_params.end() ? "\t" : d->second)) {
                size_t from = 0;
                for (size_t pos; (pos = t.find('\n', from)) != std::string::npos; from = pos + 1) {
                    got.push_back(t.substr(from, pos - from));
                }
                got.push_back(t.substr(from));
            }
            std::sort(want.begin(), want.end());
            std::sort(got.begin(), got.end());
            if (got != want) {
                bad++;
                std::vector<std::string> miss, extra;
                std::set_difference(want.begin(), want.end(), got.begin(), got.end(), std::back_inserter(miss));
                std::set_difference(got.begin(), got.end(), want.begin(), want.end(), std::back_inserter(extra));
                std::cerr << name << ": " << miss.size() << " missing, " << extra.size() << " extra\n";
                for (size_t i = 0; i < std::min<size_t>(miss.size(), 5); i++) std::cerr << "  - " << miss[i] << "\n";
                for (size_t i = 0; i < std::min<size_t>(extra.size(), 5); i++) std::cerr << "  + " << extra[i] << "\n";
            }
        }
        return bad ? 1 : 0;
    }
    if (out == "-") {
        for (const auto& rel: interp.program().rels) {
            if (rel.output) {
                std::cout << "---------------\n" << rel.name << "\n===============\n";
                for (const auto& l: interp.lines(rel.name)) {
                    std::cout << l << "\n";
                }
                std::cout << "===============\n";
            }
        }
    }
    else if (auto r = interp.write_outputs(out, std::cout); !r) {
        std::cerr << to_string(r.error()) << "\n";
        return 1;
    }
    if (stats) {
        std::cerr << "iterations " << interp.stats().iterations << ", derived " << interp.stats().derived
                  << ", compiled " << interp.stats().compiled << "\n";
    }
    return 0;
}
