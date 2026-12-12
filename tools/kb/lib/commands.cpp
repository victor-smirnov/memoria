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

// The commands of the kb tool (docs/solutions-kb-design.md, section 6).

#include <memoria/kb/kb.hpp>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <format>
#include <fstream>
#include <regex>
#include <sstream>
#include <set>

namespace memoria::kb {

namespace {

std::string quote_shell(std::string_view s) {
    std::string q = "'";
    for (char c: s) {
        if (c == '\'') q += "'\\''";
        else q += c;
    }
    return q + "'";
}

// Runs a shell command; its stdout, and its exit status.
std::pair<std::string, int> run(const std::string& command) {
    std::string out;
    FILE* p = ::popen(command.c_str(), "r");
    if (!p) return {{}, -1};
    char buf[4096];
    std::size_t n;
    while ((n = std::fread(buf, 1, sizeof buf, p)) > 0) out.append(buf, n);
    const int rc = ::pclose(p);
    return {out, rc};
}

CommandResult fail(std::string message, int status = 1) {
    return {status, {}, std::move(message)};
}

const char* state_of(const Tree& tree, const Entry::AnchorRef& ref) {
    const Anchor* a = tree.anchor(ref.name);
    if (!a) return "not defined";
    if (a->stamp.empty()) return "covers nothing";
    if (ref.stamp.empty()) return "not stamped";
    return ref.stamp == a->stamp ? "ok" : "stale";
}

bool names_anchor(const Entry& e, std::string_view name) {
    return std::ranges::any_of(e.anchors, [&](const auto& a) { return a.name == name; }) ||
           std::ranges::any_of(e.evidence, [&](const auto& ev) { return std::ranges::find(ev.anchors, name) != ev.anchors.end(); });
}

std::string indent_of(std::string_view text, std::size_t pos) {
    std::size_t s = text.rfind('\n', pos == 0 ? 0 : pos - 1);
    s = s == std::string_view::npos ? 0 : s + 1;
    return std::string(pos - s, ' ');
}

}

CommandResult cmd_check(const Tree& tree) {
    const auto findings = check(tree);
    return {has_errors(findings) ? 1 : 0, format(findings), {}};
}

CommandResult cmd_anchors(const Tree& tree, std::string_view pattern) {
    std::vector<const Anchor*> as;
    for (const auto& a: tree.anchors) {
        if (pattern.empty() || a.name.find(pattern) != std::string::npos) as.push_back(&a);
    }
    std::ranges::sort(as, [](const Anchor* a, const Anchor* b) { return a->name < b->name; });
    std::string out;
    for (const Anchor* a: as) {
        out += std::format("{}  {}:{}-{}  {}\n", a->name, a->file, a->begin_line, a->end_line,
                           a->stamp.empty() ? "(covers nothing)" : a->stamp);
    }
    return {0, out, {}};
}

CommandResult cmd_who(const Tree& tree, std::string_view what) {
    std::string out;
    auto entries_of = [&](const Anchor& a) {
        out += std::format("{}  {}:{}-{}\n", a.name, a.file, a.begin_line, a.end_line);
        bool any = false;
        for (const auto& e: tree.entries) {
            if (!names_anchor(e, a.name)) continue;
            any = true;
            std::string state;
            for (const auto& r: e.anchors) if (r.name == a.name) state = std::format("  ({})", state_of(tree, r));
            out += std::format("    {}{}\n", e.file, state);
        }
        if (!any) out += "    (no entry)\n";
    };

    if (const Anchor* a = tree.anchor(what)) {
        for (const auto& x: tree.anchors) if (x.name == what) entries_of(x);
        (void)a;
        return {0, out, {}};
    }

    // FILE[:LINE]
    std::string file(what);
    std::size_t line = 0;
    if (const std::size_t colon = file.rfind(':'); colon != std::string::npos) {
        const std::string tail = file.substr(colon + 1);
        if (!tail.empty() && std::ranges::all_of(tail, [](char c) { return c >= '0' && c <= '9'; })) {
            line = std::stoul(tail);
            file.resize(colon);
        }
    }
    std::error_code ec;
    // Relative to the root, or, when no such file is there, to the current
    // directory (M-R10: `./x.hpp` and paths from a subdirectory matched
    // nothing).
    if (!fs::path(file).is_absolute() && !fs::exists(fs::path(tree.root) / file, ec) && fs::exists(file, ec)) {
        file = fs::absolute(file, ec).string();
    }
    if (fs::path(file).is_absolute()) file = fs::relative(file, tree.root, ec).generic_string();
    else file = fs::path(file).lexically_normal().generic_string();
    bool found = false;
    for (const auto& a: tree.anchors) {
        if (a.file != file) continue;
        if (line && (line < a.begin_line || line > a.end_line) && line != a.line) continue;
        entries_of(a);
        found = true;
    }
    for (const auto& r: tree.refs) {
        if (r.file != file || (line && r.line != line)) continue;
        out += std::format("{}:{}  kb: {}{}\n", r.file, r.line, r.id, tree.entry(r.id) ? "" : "  (no such entry)");
        found = true;
    }
    if (!found) {
        return fail(std::format("kb who: '{}' is not an anchor, and no anchor or reference is at {}\n"
                                "    give an anchor's name (kb anchors lists them), or FILE[:LINE] relative to the root\n",
                                what, line ? std::format("{}:{}", file, line) : file));
    }
    return {0, out, {}};
}

CommandResult cmd_show(const Tree& tree, std::string_view id) {
    const Entry* e = tree.entry(id);
    if (!e) return fail(std::format("kb show: no entry {} (kb/{}.md)\n", id, id));
    std::string out = std::format("{}  status: {}  reviewed: {}{}\n", e->file, e->status, e->reviewed,
                                  e->stamped_at.empty() ? "" : "  stamped at: " + e->stamped_at);
    if (!e->anchors.empty()) {
        out += "anchors:\n";
        for (const auto& r: e->anchors) {
            const Anchor* a = tree.anchor(r.name);
            out += std::format("    {}  {}  {}\n", r.name,
                               a ? std::format("{}:{}-{}", a->file, a->begin_line, a->end_line) : std::string("-"),
                               state_of(tree, r));
        }
    }
    for (const auto& x: e->examples) out += std::format("example: {}\n", x.name);
    for (const auto& d: e->docs) out += std::format("doc: {}\n", d.name);
    for (const auto& ev: e->evidence) out += std::format("evidence: {} = {}\n", ev.name, ev.value.empty() ? "(not measured)" : ev.value);
    out += "\n";

    // The body, with [ev:NAME] replaced by the value.
    std::size_t line = 1, i = 0;
    while (i < e->text.size() && line < e->body_line) { if (e->text[i++] == '\n') line++; }
    while (i < e->text.size() && e->text[i] == '\n') i++;
    std::string body = e->text.substr(i);
    for (const auto& ev: e->evidence) {
        const std::string tag = std::format("[ev:{}]", ev.name);
        const std::string value = ev.value.empty() ? tag + " (not measured)" : ev.value;
        for (std::size_t p = body.find(tag); p != std::string::npos; p = body.find(tag, p + value.size())) {
            body.replace(p, tag.size(), value);
        }
    }
    out += body;
    return {0, out, {}};
}

CommandResult cmd_stamp(const Tree& tree, std::string_view id, const std::vector<std::string>& names,
                        std::string_view today, std::string_view head) {
    const Entry* e = tree.entry(id);
    if (!e) return fail(std::format("kb stamp: no entry {} (kb/{}.md)\n", id, id));
    if (e->header_end == 0) return fail(std::format("kb stamp: {} has no header; kb check says why\n", e->file));
    // Its fields are partial: a rewrite lost what the reader did not take
    // (M-R10: anchors written as a list became {}, and the entry passed).
    if (!e->valid) return fail(std::format("kb stamp: {} breaks the schema; kb check says how, fix it first\n", e->file));

    for (const auto& n: names) {
        if (std::ranges::none_of(e->anchors, [&](const auto& a) { return a.name == n; })) {
            return fail(std::format("kb stamp: {} does not name anchor {}; add it to anchors first\n", e->file, n));
        }
    }
    std::vector<std::pair<std::string, std::string>> stamps;
    std::string problems;
    for (const auto& r: e->anchors) {
        const bool selected = names.empty() || std::ranges::find(names, r.name) != names.end();
        if (!selected) { stamps.emplace_back(r.name, r.stamp); continue; }
        const Anchor* a = tree.anchor(r.name);
        if (!a) problems += std::format("    {}:{}: anchor {} is not defined\n", e->file, r.line, r.name);
        else if (a->stamp.empty()) problems += std::format("    {}:{}: anchor {} covers nothing\n", a->file, a->line, r.name);
        else stamps.emplace_back(r.name, a->stamp);
    }
    if (!problems.empty()) return fail("kb stamp: nothing written:\n" + problems);

    const std::string_view header = std::string_view(e->text).substr(e->header_begin, e->header_end - e->header_begin);
    const std::string blanked = blank_comments(header, false);
    const auto fields = map_entries(blanked, blanked.find('{'));
    auto field = [&](std::string_view k) -> const KeySpan* {
        for (const auto& f: fields) if (f.key == k) return &f;
        return nullptr;
    };
    const KeySpan* anchors = field("anchors");
    const KeySpan* reviewed = field("reviewed");
    if (!anchors || !reviewed) return fail(std::format("kb stamp: {} has no anchors or reviewed field\n", e->file));

    const std::string indent = indent_of(header, anchors->key_pos);
    std::string block = "{";
    for (std::size_t i = 0; i < stamps.size(); i++) {
        block += std::format("{}\n{}  \"{}\": \"{}\"", i ? "," : "", indent, stamps[i].first, stamps[i].second);
    }
    block += stamps.empty() ? "}" : "\n" + indent + "}";

    struct Edit { std::size_t begin, end; std::string text; };
    std::vector<Edit> edits{{anchors->value_begin, anchors->value_end, block},
                            {reviewed->value_begin, reviewed->value_end, std::format("\"{}\"", today)}};
    if (!head.empty()) {
        if (const KeySpan* s = field("stamped_at")) edits.push_back({s->value_begin, s->value_end, std::format("\"{}\"", head)});
        else edits.push_back({anchors->value_end, anchors->value_end, std::format(",\n{}stamped_at: \"{}\"", indent, head)});
    }
    std::ranges::sort(edits, [](const Edit& a, const Edit& b) { return a.begin > b.begin; });
    std::string text = e->text;
    for (const auto& ed: edits) text.replace(e->header_begin + ed.begin, ed.end - ed.begin, ed.text);

    std::ofstream o(tree.root / e->file, std::ios::binary | std::ios::trunc);
    if (!o || !(o << text)) return fail(std::format("kb stamp: cannot write {}\n", e->file));
    return {0, std::format("{}: stamped {} anchor(s), reviewed {}\n", e->file,
                           names.empty() ? stamps.size() : names.size(), today), {}};
}

CommandResult cmd_diff(const Tree& tree, std::string_view id) {
    const Entry* e = tree.entry(id);
    if (!e) return fail(std::format("kb diff: no entry {} (kb/{}.md)\n", id, id));
    if (e->stamped_at.empty()) {
        return fail(std::format("kb diff: {} has no stamped_at: it was never stamped, so there is nothing to diff against\n", e->file));
    }
    std::set<std::string> files;
    for (const auto& r: e->anchors) if (const Anchor* a = tree.anchor(r.name)) files.insert(a->file);
    if (files.empty()) return fail(std::format("kb diff: none of the anchors of {} is defined\n", e->file));
    // The files the anchors were in at the stamp too: an anchor moved to
    // another file since shows where it came from (M-R20, M-R10's open item:
    // only its new file was diffed).
    for (const auto& r: e->anchors) {
        auto [out, rc] = run(std::format("git -C {} grep -l -F {} {} --", quote_shell(tree.root.string()),
                                         quote_shell(std::format("kb-anchor: {}", r.name)), quote_shell(e->stamped_at)));
        if (rc != 0) continue;     // none then, or git's error: the diff reports it
        std::istringstream lines(out);
        for (std::string line; std::getline(lines, line);) {
            // "<commit>:<path>"
            if (auto colon = line.find(':'); colon != std::string::npos && colon + 1 < line.size()) {
                files.insert(line.substr(colon + 1));
            }
        }
    }
    std::string cmd = std::format("git -C {} diff {} --", quote_shell(tree.root.string()), quote_shell(e->stamped_at));
    for (const auto& f: files) cmd += " " + quote_shell(f);
    auto [out, rc] = run(cmd);
    if (rc != 0) return fail(std::format("kb diff: `{}` failed\n", cmd));
    return {0, out, {}};
}

CommandResult cmd_new(const Tree& tree, std::string_view id, std::string_view today) {
    static const std::regex re("[a-z0-9]+(-[a-z0-9]+)*");
    if (!std::regex_match(std::string(id), re)) {
        return fail(std::format("kb new: '{}' is not an entry id: lower case words joined by '-', named after the problem\n", id));
    }
    const fs::path p = tree.root / "kb" / std::format("{}.md", id);
    std::error_code ec;
    if (fs::exists(p, ec)) return fail(std::format("kb new: kb/{}.md exists\n", id));
    const std::string text = std::format(
R"(```writ
{{
  id: "{0}",
  title: "TODO: the problem, as a user would state it",
  status: "planned",
  reviewed: "{1}",

  problem: "TODO: what has to be done, and under which constraints",
  forces: [],

  use_when: ["TODO: when Memoria fits"],
  avoid_when: [
    {{ if: "TODO: what breaks the fit", instead: "TODO: what to use then", because: "TODO: why" }}
  ],
  alternatives: [],

  anchors: {{}},
  docs: [],
  examples: [],
  evidence: [],
  related: []
}}
```

# TODO: the title

How to solve the problem with Memoria, step by step, with the example's code.
)", id, today);
    std::ofstream o(p, std::ios::binary);
    if (!o || !(o << text)) return fail(std::format("kb new: cannot write kb/{}.md\n", id));
    return {0, std::format("kb/{}.md: written; kb check lists what is still to fill in (the TODOs)\n", id), {}};
}

std::string today() {
    const auto d = std::chrono::floor<std::chrono::days>(std::chrono::system_clock::now());
    return std::format("{:%F}", std::chrono::year_month_day{d});
}

std::string git_head(const fs::path& root) {
    auto [out, rc] = run(std::format("git -C {} rev-parse --short=9 HEAD 2>/dev/null", quote_shell(root.string())));
    if (rc != 0) return {};
    while (!out.empty() && (out.back() == '\n' || out.back() == '\r')) out.pop_back();
    return out;
}

}
