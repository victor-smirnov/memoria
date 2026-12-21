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

// The checks between the entries and the code (docs/solutions-kb-design.md,
// section 5) and how their findings are printed.

#include <memoria/kb/kb.hpp>

#include <algorithm>
#include <format>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include <tuple>

namespace memoria::kb {

namespace {

std::size_t edit_distance(std::string_view a, std::string_view b) {
    std::vector<std::size_t> row(b.size() + 1);
    for (std::size_t j = 0; j <= b.size(); j++) row[j] = j;
    for (std::size_t i = 1; i <= a.size(); i++) {
        std::size_t diag = row[0];
        row[0] = i;
        for (std::size_t j = 1; j <= b.size(); j++) {
            const std::size_t up = row[j];
            row[j] = std::min({row[j] + 1, row[j - 1] + 1, diag + (a[i - 1] == b[j - 1] ? 0 : 1)});
            diag = up;
        }
    }
    return row[b.size()];
}

// Up to three defined names near `name`: by edit distance, or by sharing its
// last part (a moved anchor keeps it).
std::vector<std::string> nearest(const std::vector<std::string>& names, std::string_view name) {
    std::vector<std::pair<std::size_t, std::string>> scored;
    const std::string_view last = name.substr(name.rfind('.') + 1);
    for (const auto& n: names) {
        const std::size_t d = edit_distance(n, name);
        const bool same_last = std::string_view(n).substr(n.rfind('.') + 1) == last;
        if (d <= 3 || same_last) scored.emplace_back(same_last ? std::min<std::size_t>(d, 1) : d, n);
    }
    std::ranges::sort(scored);
    std::vector<std::string> out;
    for (std::size_t i = 0; i < scored.size() && i < 3; i++) out.push_back(scored[i].second);
    return out;
}

std::string join(const std::vector<std::string>& v) {
    std::string s;
    for (const auto& x: v) { if (!s.empty()) s += ", "; s += x; }
    return s;
}

// The headings of a Markdown file, outside code fences.
std::set<std::string> headings(const fs::path& p) {
    std::set<std::string> out;
    std::ifstream in(p);
    std::string line;
    bool fence = false;
    while (std::getline(in, line)) {
        std::string_view l = line;
        if (l.starts_with("```")) { fence = !fence; continue; }
        if (fence || !l.starts_with('#')) continue;
        std::size_t k = 0;
        while (k < l.size() && l[k] == '#') k++;
        if (k < l.size() && l[k] == ' ') {
            std::string_view h = l.substr(k + 1);
            while (!h.empty() && (h.back() == ' ' || h.back() == '\r')) h.remove_suffix(1);
            out.emplace(h);
        }
    }
    return out;
}

struct Checker {
    const Tree& tree;
    std::vector<Finding> out;

    void add(std::string code, Severity s, std::string file, std::size_t line, std::string message,
             std::vector<std::string> hints = {}) {
        out.push_back({std::move(code), s, std::move(file), line, std::move(message), std::move(hints)});
    }

    std::string where(const Anchor& a) const {
        return std::format("{}:{}", a.file, a.begin_line);
    }

    void run() {
        std::vector<std::string> names;
        std::map<std::string, std::vector<const Anchor*>> defined;
        for (const auto& a: tree.anchors) {
            defined[a.name].push_back(&a);
            names.push_back(a.name);
        }
        std::ranges::sort(names);
        names.erase(std::unique(names.begin(), names.end()), names.end());

        // K3: an anchor defined twice.
        for (const auto& [name, as]: defined) {
            if (as.size() < 2) continue;
            for (const Anchor* a: as) {
                std::vector<std::string> others;
                for (const Anchor* b: as) if (b != a) others.push_back(std::format("{}:{}", b->file, b->line));
                add("K3", Severity::error, a->file, a->line, std::format("anchor {} is defined more than once", name),
                    {std::format("also at {}", join(others))});
            }
        }

        std::set<std::string> referenced;
        for (const auto& e: tree.entries) {
            check_anchors(e, names, referenced);
            check_examples(e);
            check_docs(e);
            check_related(e);
            check_evidence(e, names, referenced);
        }

        // K5: a reference from the code to an entry that does not exist.
        for (const auto& r: tree.refs) {
            if (tree.entry(r.id)) continue;
            add("K5", Severity::error, r.file, r.line, std::format("kb: {} names no entry", r.id),
                {std::format("there is no kb/{}.md; fix the name or kb new {}", r.id, r.id)});
        }

        // K10: an anchor no entry names.
        for (const auto& a: tree.anchors) {
            if (referenced.contains(a.name)) continue;
            add("K10", Severity::warning, a.file, a.line, std::format("anchor {} is named by no entry", a.name),
                {"add it to an entry's anchors, or remove the comment"});
        }
    }

    void check_anchors(const Entry& e, const std::vector<std::string>& names, std::set<std::string>& referenced) {
        for (const auto& ref: e.anchors) {
            referenced.insert(ref.name);
            const Anchor* a = tree.anchor(ref.name);
            if (!a) {
                std::vector<std::string> hints;
                if (auto near = nearest(names, ref.name); !near.empty()) hints.push_back("defined near it: " + join(near));
                hints.push_back(std::format("kb anchors {} lists the anchors that match", ref.name.substr(0, ref.name.find('.'))));
                add("K2", Severity::error, e.file, ref.line, std::format("anchor {} is not defined", ref.name), std::move(hints));
                continue;
            }
            if (a->stamp.empty()) continue;   // K3 says it covers nothing
            if (ref.stamp.empty()) {
                add("K4", Severity::error, e.file, ref.line, std::format("anchor {} is not stamped", ref.name),
                    {std::format("review the entry against {}; then kb stamp {}", where(*a), e.id)});
            }
            else if (ref.stamp != a->stamp) {
                add("K4", Severity::error, e.file, ref.line,
                    std::format("stale: {} describes {}, which changed", e.file, ref.name),
                    {std::format("at {}", where(*a)),
                     std::format("see:  kb diff {}{}", e.id, e.stamped_at.empty() ? "" : std::format("   (git diff {}.. of the anchored files)", e.stamped_at)),
                     std::format("then: review the entry; kb stamp {}", e.id)});
            }
        }
    }

    void check_examples(const Entry& e) {
        const std::string dir = std::format("kb/examples/{}/", e.id);
        for (const auto& x: e.examples) {
            std::error_code ec;
            if (!x.name.starts_with(dir)) {
                add("K6", Severity::error, e.file, x.line, std::format("example {} is not under {}", x.name, dir),
                    {"an entry's examples live in kb/examples/<id>/, where ctest builds and runs them"});
            }
            else if (!fs::is_regular_file(tree.root / x.name, ec)) {
                add("K6", Severity::error, e.file, x.line, std::format("example {} does not exist", x.name));
            }
        }
        if (e.status == "works" && e.examples.empty()) {
            add("K6", Severity::error, e.file, e.header_line, "status works, but the entry has no example",
                {std::format("add a program to {} that shows the solution, or set status to partial", dir)});
        }
    }

    void check_docs(const Entry& e) {
        for (const auto& d: e.docs) {
            const std::size_t hash = d.name.find('#');
            const std::string path = d.name.substr(0, hash);
            std::error_code ec;
            if (!fs::is_regular_file(tree.root / path, ec)) {
                add("K7", Severity::error, e.file, d.line, std::format("document {} does not exist", path));
                continue;
            }
            if (hash == std::string::npos) continue;
            const std::string h = d.name.substr(hash + 1);
            if (!headings(tree.root / path).contains(h)) {
                add("K7", Severity::error, e.file, d.line, std::format("{} has no heading \"{}\"", path, h),
                    {"the part after '#' is a heading's text as written, without the leading #'s"});
            }
        }
    }

    void check_related(const Entry& e) {
        for (const auto& r: e.related) {
            if (tree.entry(r.name)) continue;
            add("K5", Severity::error, e.file, r.line, std::format("related entry {} does not exist", r.name));
        }
    }

    void check_evidence(const Entry& e, const std::vector<std::string>& names, std::set<std::string>& referenced) {
        std::set<std::string> evidence;
        for (const auto& ev: e.evidence) {
            if (!ev.name.empty() && !evidence.insert(ev.name).second) {
                add("K1", Severity::error, e.file, ev.line, std::format("evidence {} is named twice", ev.name));
            }
            for (const auto& a: ev.anchors) {
                referenced.insert(a);
                if (tree.anchor(a)) continue;
                std::vector<std::string> hints;
                if (auto near = nearest(names, a); !near.empty()) hints.push_back("defined near it: " + join(near));
                add("K2", Severity::error, e.file, ev.line, std::format("evidence {}: anchor {} is not defined", ev.name, a), std::move(hints));
            }
        }
        // K8: [ev:NAME] in the body.
        if (e.body_line == 0) return;
        std::size_t line = 1;
        for (std::size_t i = 0; i < e.text.size(); i++) {
            if (e.text[i] == '\n') { line++; continue; }
            if (line < e.body_line || e.text.compare(i, 4, "[ev:") != 0) continue;
            const std::size_t close = e.text.find(']', i);
            if (close == std::string::npos) break;
            const std::string name = e.text.substr(i + 4, close - i - 4);
            if (!evidence.contains(name)) {
                add("K8", Severity::error, e.file, line, std::format("[ev:{}] names no evidence of the entry", name),
                    {"a number in the body is cited from the header's evidence by name"});
            }
        }
    }
};

}

std::vector<Finding> check(const Tree& tree) {
    Checker c{tree, tree.findings};
    c.run();
    std::ranges::stable_sort(c.out, [](const Finding& a, const Finding& b) {
        return std::tie(a.file, a.line) < std::tie(b.file, b.line);
    });
    return std::move(c.out);
}

bool has_errors(const std::vector<Finding>& findings) {
    return std::ranges::any_of(findings, [](const Finding& f) { return f.severity == Severity::error; });
}

std::string format(const std::vector<Finding>& findings) {
    std::string s;
    std::size_t errors = 0, warnings = 0;
    for (const auto& f: findings) {
        (f.severity == Severity::error ? errors : warnings)++;
        if (f.line) s += std::format("{}:{}: ", f.file, f.line);
        else s += std::format("{}: ", f.file);
        s += std::format("{} {}: {}\n", f.severity == Severity::error ? "error" : "warning", f.code, f.message);
        for (const auto& h: f.hints) s += std::format("    {}\n", h);
    }
    if (!findings.empty()) s += std::format("kb: {} error(s), {} warning(s)\n", errors, warnings);
    return s;
}

}
