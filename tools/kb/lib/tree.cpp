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

// Loading a tree: kb/kb.writ, the anchors and references in the scanned
// directories, the entries in kb/ with their Writ headers checked against the
// schema of docs/solutions-kb-design.md, section 3.

#include <memoria/kb/kb.hpp>

#include <logos/writ/text_parser.hpp>
#include <logos/writ/view.hpp>

#include <algorithm>
#include <format>
#include <fstream>
#include <regex>
#include <set>
#include <sstream>

namespace memoria::kb {

namespace {

using logos::writ::Object;

std::optional<std::string> read_file(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    if (!in) return std::nullopt;
    std::ostringstream s;
    s << in.rdbuf();
    return s.str();
}

std::string_view trim(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r')) s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) s.remove_suffix(1);
    return s;
}

std::vector<std::string_view> split_lines(std::string_view text) {
    std::vector<std::string_view> lines;
    std::size_t s = 0;
    while (s <= text.size()) {
        const std::size_t e = text.find('\n', s);
        if (e == std::string_view::npos) {
            if (s < text.size()) lines.push_back(text.substr(s));
            break;
        }
        lines.push_back(text.substr(s, e - s));
        s = e + 1;
    }
    return lines;
}

const std::regex& anchor_name_re() {
    static const std::regex re("[a-z0-9_]+(\\.[a-z0-9_]+)+");
    return re;
}

const std::regex& entry_id_re() {
    static const std::regex re("[a-z0-9]+(-[a-z0-9]+)*");
    return re;
}

const std::regex& date_re() {
    static const std::regex re("[0-9]{4}-[0-9]{2}-[0-9]{2}");
    return re;
}

bool cpp_file(const fs::path& p) {
    static const std::set<std::string> ext{".hpp", ".cpp", ".h", ".cc", ".hh", ".cxx", ".ipp", ".inl"};
    return ext.contains(p.extension().string());
}

// A Markdown heading's level and text, or level 0.
std::pair<int, std::string_view> heading(std::string_view line) {
    int level = 0;
    while (static_cast<std::size_t>(level) < line.size() && line[level] == '#') level++;
    if (level == 0 || level > 6 || static_cast<std::size_t>(level) >= line.size() || line[level] != ' ') return {0, {}};
    return {level, trim(line.substr(level + 1))};
}

bool fence(std::string_view line) {
    return trim(line).starts_with("```");
}

// The offset of each line's start.
std::vector<std::size_t> line_starts(std::string_view text) {
    std::vector<std::size_t> s{0};
    for (std::size_t i = 0; i < text.size(); i++) if (text[i] == '\n') s.push_back(i + 1);
    return s;
}

// --- Scanning ------------------------------------------------------------------

struct Scanner {
    Tree& tree;

    void finding(std::string code, std::string file, std::size_t line, std::string message,
                 std::vector<std::string> hints = {}) {
        tree.findings.push_back({std::move(code), Severity::error, std::move(file), line, std::move(message), std::move(hints)});
    }

    // A marker line: `prefix NAME suffix`, the whole trimmed line.
    static std::optional<std::string> marker(std::string_view line, std::string_view prefix, std::string_view suffix = {}) {
        line = trim(line);
        if (!line.starts_with(prefix) || !line.ends_with(suffix)) return std::nullopt;
        if (line.size() < prefix.size() + suffix.size()) return std::nullopt;
        return std::string(trim(line.substr(prefix.size(), line.size() - prefix.size() - suffix.size())));
    }

    bool valid_anchor(const std::string& name, const std::string& file, std::size_t line) {
        if (std::regex_match(name, anchor_name_re())) return true;
        finding("K3", file, line, std::format("malformed anchor name '{}'", name),
                {"an anchor name is dotted lower case, two parts or more: area.component.thing"});
        return false;
    }

    void add_anchor(std::string name, const std::string& file, std::size_t line,
                    std::size_t begin_line, std::size_t end_line, const std::string& normalized) {
        Anchor a{std::move(name), file, line, begin_line, end_line, {}};
        if (normalized.empty()) {
            finding("K3", file, line, std::format("anchor {} covers nothing", a.name),
                    {"an anchor comment goes right before the declaration (or the Markdown section) it names"});
        }
        else {
            a.stamp = stamp_of(normalized);
        }
        tree.anchors.push_back(std::move(a));
    }

    void scan_cpp(const std::string& rel, std::string_view text) {
        const auto lines = split_lines(text);
        const auto starts = line_starts(text);
        for (std::size_t n = 0; n < lines.size(); n++) {
            const std::string_view l = lines[n];
            if (auto name = marker(l, "// kb-anchor-file:")) {
                if (valid_anchor(*name, rel, n + 1)) {
                    add_anchor(*name, rel, n + 1, 1, lines.size(), normalize_code(text));
                }
            }
            else if (auto name = marker(l, "// kb-anchor:")) {
                if (!valid_anchor(*name, rel, n + 1)) continue;
                const std::size_t begin = n + 1 < starts.size() ? starts[n + 1] : text.size();
                const std::size_t end = declaration_end(text, begin);
                const std::string covered = end > begin ? normalize_code(text.substr(begin, end - begin)) : std::string{};
                std::size_t first = begin;
                while (first < end && (text[first] == ' ' || text[first] == '\t' || text[first] == '\n' || text[first] == '\r')) first++;
                add_anchor(*name, rel, n + 1, line_of(text, first), line_of(text, end > begin ? end - 1 : begin), covered);
            }
            else if (auto id = marker(l, "// kb:"); id && std::regex_match(*id, entry_id_re())) {
                // Only `// kb: <id>` alone on its line: a comment that merely starts
                // with "kb:" (prose about kb) is not a reference.
                tree.refs.push_back({*id, rel, n + 1});
            }
        }
    }

    void scan_markdown(const std::string& rel, std::string_view text) {
        const auto lines = split_lines(text);
        bool in_fence = false;
        for (std::size_t n = 0; n < lines.size(); n++) {
            if (fence(lines[n])) { in_fence = !in_fence; continue; }
            if (in_fence) continue;
            if (auto name = marker(lines[n], "<!-- kb-anchor:", "-->")) {
                if (!valid_anchor(*name, rel, n + 1)) continue;
                // The section of the first heading at or after the comment, up to
                // the next heading of its level or higher.
                std::size_t h = n;
                bool f = false;
                int level = 0;
                for (; h < lines.size(); h++) {
                    if (fence(lines[h])) { f = !f; continue; }
                    if (!f && (level = heading(lines[h]).first) > 0) break;
                }
                std::size_t e = h + 1;
                f = false;
                for (; e < lines.size(); e++) {
                    if (fence(lines[e])) { f = !f; continue; }
                    const int lv = f ? 0 : heading(lines[e]).first;
                    if (lv > 0 && lv <= level) break;
                }
                std::string section;
                for (std::size_t k = n + 1; k < e && k < lines.size(); k++) {
                    section += lines[k];
                    section += '\n';
                }
                add_anchor(*name, rel, n + 1, n + 2, std::min(e, lines.size()), normalize_markdown(section));
            }
            else if (auto id = marker(lines[n], "<!-- kb:", "-->"); id && std::regex_match(*id, entry_id_re())) {
                tree.refs.push_back({*id, rel, n + 1});
            }
        }
    }

    void scan() {
        std::vector<fs::path> files;
        auto excluded = [&](const std::string& rel) {
            return std::ranges::any_of(tree.config.exclude, [&](const std::string& x) {
                return rel == x || rel.starts_with(x + "/");
            });
        };
        for (const auto& dir: tree.config.scan) {
            const fs::path base = tree.root / dir;
            std::error_code ec;
            if (!fs::is_directory(base, ec)) {
                finding("K1", "kb/kb.writ", 0, std::format("scan directory '{}' does not exist", dir));
                continue;
            }
            for (auto it = fs::recursive_directory_iterator(base, ec); it != fs::recursive_directory_iterator(); it.increment(ec)) {
                if (ec) break;
                const std::string rel = fs::relative(it->path(), tree.root).generic_string();
                const std::string fname = it->path().filename().string();
                if (it->is_directory()) {
                    if (fname.starts_with(".") || excluded(rel)) it.disable_recursion_pending();
                    continue;
                }
                if (excluded(rel)) continue;
                if (cpp_file(it->path()) || it->path().extension() == ".md") files.push_back(it->path());
            }
        }
        std::ranges::sort(files);
        files.erase(std::unique(files.begin(), files.end()), files.end());
        for (const auto& p: files) {
            const auto text = read_file(p);
            if (!text) continue;
            const std::string rel = fs::relative(p, tree.root).generic_string();
            if (p.extension() == ".md") scan_markdown(rel, *text);
            else scan_cpp(rel, *text);
        }
    }
};

// --- Entries -------------------------------------------------------------------

// Reads an entry's header against the schema. Findings carry the entry's lines.
struct EntryReader {
    Tree& tree;
    Entry& e;
    std::string blanked;            // the header, comments blanked
    std::vector<KeySpan> fields;    // the root map's entries (offsets in `blanked`)

    std::size_t line_at(std::size_t header_offset) const {
        return line_of(e.text, e.header_begin + header_offset);
    }

    void error(std::size_t line, std::string message, std::vector<std::string> hints = {}) {
        tree.findings.push_back({"K1", Severity::error, e.file, line, std::move(message), std::move(hints)});
        e.valid = false;
    }

    const KeySpan* field(std::string_view key) const {
        for (const auto& f: fields) if (f.key == key) return &f;
        return nullptr;
    }

    std::size_t field_line(std::string_view key) const {
        const KeySpan* f = field(key);
        return f ? line_at(f->key_pos) : e.header_line;
    }

    // The line of `"s"` within a field's value; the field's line if not found.
    std::size_t string_line(std::string_view key, std::string_view s) const {
        const KeySpan* f = field(key);
        if (!f) return e.header_line;
        const std::string quoted = std::format("\"{}\"", s);
        const std::size_t p = blanked.find(quoted, f->value_begin);
        return p != std::string::npos && p < f->value_end ? line_at(p) : line_at(f->key_pos);
    }

    std::optional<std::string> string(const Object& o, std::string_view what, std::size_t line) {
        auto s = o.as_str();
        if (!s) {
            error(line, std::format("{} must be a string", what));
            return std::nullopt;
        }
        if (s->starts_with("TODO")) {
            error(line, std::format("{} is unfinished: \"{}\"", what, *s),
                  {"replace the TODO with the text"});
        }
        return std::string(*s);
    }

    std::vector<std::string> strings(const Object& o, std::string_view key) {
        std::vector<std::string> out;
        const std::size_t line = field_line(key);
        if (!o.is_array()) {
            error(line, std::format("{} must be an array of strings", key));
            return out;
        }
        for (std::uint64_t i = 0; i < o.size(); i++) {
            if (auto s = string(*o.at(i), std::format("{}[{}]", key, i), line)) out.push_back(std::move(*s));
        }
        return out;
    }

    // An array of maps with exactly the `required` keys and some of `optional`.
    template <typename Fn>
    void records(const Object& o, std::string_view key, std::initializer_list<std::string_view> required,
                 std::initializer_list<std::string_view> optional, Fn&& each) {
        const std::size_t line = field_line(key);
        if (!o.is_array()) {
            error(line, std::format("{} must be an array of maps", key));
            return;
        }
        for (std::uint64_t i = 0; i < o.size(); i++) {
            const Object r = *o.at(i);
            const std::string what = std::format("{}[{}]", key, i);
            if (!r.is_map()) {
                error(line, std::format("{} must be a map", what));
                continue;
            }
            for (auto k: required) {
                if (!r.get(k)) error(line, std::format("{} has no '{}'", what, k));
            }
            r.as_map().for_each([&](std::string_view k, logos::writ::AnyVal) {
                const bool known = std::ranges::find(required, k) != required.end() ||
                                   std::ranges::find(optional, k) != optional.end();
                if (!known) {
                    error(line, std::format("{} has an unknown field '{}'", what, k),
                          {std::format("the fields of {} are: {}", key, join(required, optional))});
                }
            });
            each(r, what, line);
        }
    }

    static std::string join(std::initializer_list<std::string_view> a, std::initializer_list<std::string_view> b) {
        std::string s;
        for (auto x: a) { if (!s.empty()) s += ", "; s += x; }
        for (auto x: b) { if (!s.empty()) s += ", "; s += x; s += " (optional)"; }
        return s;
    }

    void read() {
        // The header: the first fenced `writ` block, at the top of the file.
        const auto starts = line_starts(e.text);
        const auto lines = split_lines(e.text);
        std::size_t n = 0;
        while (n < lines.size() && trim(lines[n]).empty()) n++;
        if (n >= lines.size() || trim(lines[n]) != "```writ") {
            std::vector<std::string> hints{"a file of kb/ that is not an entry is listed in pages of kb/kb.writ"};
            if (std::regex_match(e.id, entry_id_re())) hints.push_back(std::format("kb new <id> writes an entry's skeleton"));
            error(n < lines.size() ? n + 1 : 1, std::format("{} has no header: an entry starts with a ```writ block", e.file),
                  std::move(hints));
            return;
        }
        std::size_t close = n + 1;
        while (close < lines.size() && trim(lines[close]) != "```") close++;
        if (close >= lines.size()) {
            error(n + 1, "the ```writ header is not closed");
            return;
        }
        e.header_begin = starts[n + 1];
        e.header_end = starts[close];
        e.header_line = n + 2;
        e.body_line = close + 2;
        e.valid = true;

        const std::string_view header = std::string_view(e.text).substr(e.header_begin, e.header_end - e.header_begin);
        // Writ's parser reads the header as written, comments included (Writ
        // 0.171.1); the scan for the fields' places reads it with comments blanked.
        blanked = blank_comments(header, false);
        logos::writ::TextParseError perr;
        auto doc = logos::writ::text_parse(header, &perr);
        if (!doc) {
            error(line_at(perr.pos), std::format("the header does not parse: {}", perr.msg),
                  {"the header is Writ text: { key: value, .. }, strings in double quotes, no trailing commas"});
            return;
        }
        const Object root = doc->root_object();
        if (!root.is_map()) {
            error(e.header_line, "the header must be a map");
            return;
        }
        const std::size_t open = blanked.find('{');
        fields = map_entries(blanked, open);

        static constexpr std::string_view known[] = {
            "id", "title", "status", "reviewed", "problem", "forces", "use_when", "avoid_when",
            "alternatives", "anchors", "stamped_at", "docs", "examples", "evidence", "related"};
        static constexpr std::string_view required[] = {
            "id", "title", "status", "reviewed", "problem", "use_when", "avoid_when", "anchors"};

        for (const auto& f: fields) {
            if (std::ranges::find(known, f.key) == std::end(known)) {
                error(line_at(f.key_pos), std::format("unknown field '{}'", f.key),
                      {"the fields are: id, title, status, reviewed, problem, forces, use_when, avoid_when, "
                       "alternatives, anchors, stamped_at, docs, examples, evidence, related"});
            }
        }
        for (auto k: required) {
            if (!root.get(k)) error(e.header_line, std::format("required field '{}' is missing", k));
        }

        if (auto o = root.get("id")) {
            if (auto id = string(*o, "id", field_line("id")); id && *id != e.id) {
                error(field_line("id"), std::format("id \"{}\" differs from the file name ({}.md)", *id, e.id));
            }
        }
        if (auto o = root.get("title")) string(*o, "title", field_line("title"));
        if (auto o = root.get("problem")) string(*o, "problem", field_line("problem"));
        if (auto o = root.get("status")) {
            if (auto s = string(*o, "status", field_line("status"))) {
                e.status = *s;
                if (*s != "works" && *s != "partial" && *s != "planned") {
                    error(field_line("status"), std::format("status \"{}\" is not one of works, partial, planned", *s));
                }
            }
        }
        if (auto o = root.get("reviewed")) {
            if (auto s = string(*o, "reviewed", field_line("reviewed"))) {
                e.reviewed = *s;
                if (!std::regex_match(*s, date_re())) error(field_line("reviewed"), "reviewed must be a date, YYYY-MM-DD");
            }
        }
        if (auto o = root.get("stamped_at")) {
            if (auto s = string(*o, "stamped_at", field_line("stamped_at"))) {
                // A commit: it goes to git as an argument (M-R20, M-R10's
                // open item: any text did, `--output=...` as git's option).
                static const std::regex commit("[0-9a-f]{7,64}");
                if (!std::regex_match(*s, commit)) {
                    error(field_line("stamped_at"), "stamped_at must be a commit hash, 7 to 64 hex digits");
                }
                else {
                    e.stamped_at = *s;
                }
            }
        }
        if (auto o = root.get("forces")) strings(*o, "forces");
        if (auto o = root.get("use_when")) {
            if (strings(*o, "use_when").empty()) error(field_line("use_when"), "use_when is empty");
        }
        if (auto o = root.get("avoid_when")) {
            records(*o, "avoid_when", {"if", "instead", "because"}, {}, [&](const Object& r, const std::string& what, std::size_t line) {
                for (auto k: {"if", "instead", "because"}) {
                    if (auto v = r.get(k)) string(*v, std::format("{}.{}", what, k), line);
                }
            });
            if (o->is_array() && o->size() == 0) {
                error(field_line("avoid_when"), "avoid_when is empty",
                      {"say when Memoria is the wrong tool and what to use instead (docs/solutions-kb-design.md, section 1)"});
            }
        }
        if (auto o = root.get("alternatives")) {
            records(*o, "alternatives", {"name", "try_first_if", "fails_when"}, {}, [&](const Object& r, const std::string& what, std::size_t line) {
                for (auto k: {"name", "try_first_if", "fails_when"}) {
                    if (auto v = r.get(k)) string(*v, std::format("{}.{}", what, k), line);
                }
            });
        }
        if (auto o = root.get("anchors")) {
            if (!o->is_map()) {
                error(field_line("anchors"), "anchors must be a map: { \"area.component.thing\": \"<stamp>\", .. }");
            }
            else {
                const KeySpan* f = field("anchors");
                const std::size_t aopen = f ? blanked.find('{', f->value_begin) : std::string::npos;
                if (aopen != std::string::npos) {
                    for (const auto& a: map_entries(blanked, aopen)) {
                        auto v = o->get(a.key);
                        std::string stamp;
                        if (v) {
                            if (auto s = v->as_str()) stamp = std::string(*s);
                            else error(line_at(a.key_pos), std::format("the stamp of {} must be a string", a.key));
                        }
                        e.anchors.push_back({a.key, stamp, line_at(a.key_pos)});
                    }
                }
                if (o->size() == 0 && e.status != "planned") {
                    error(field_line("anchors"), "anchors is empty",
                          {"name the code the solution depends on; only a planned entry may have none"});
                }
            }
        }
        for (auto [key, out]: {std::pair{"docs", &e.docs}, std::pair{"examples", &e.examples}, std::pair{"related", &e.related}}) {
            if (auto o = root.get(key)) {
                for (auto& s: strings(*o, key)) {
                    const std::size_t line = string_line(key, s);
                    out->push_back({std::move(s), line});
                }
            }
        }
        if (auto o = root.get("evidence")) {
            records(*o, "evidence", {"name"}, {"probe", "args", "metric", "value", "unit", "measured", "anchors"},
                    [&](const Object& r, const std::string& what, std::size_t line) {
                Entry::Evidence ev;
                if (auto v = r.get("name")) {
                    if (auto s = string(*v, what + ".name", line)) ev.name = *s;
                }
                ev.line = ev.name.empty() ? line : string_line("evidence", ev.name);
                if (auto v = r.get("value")) {
                    ev.value = v->as_str() ? std::string(*v->as_str()) : v->to_string();
                    if (auto u = r.get("unit"); u && u->as_str()) ev.value += " " + std::string(*u->as_str());
                }
                if (auto v = r.get("anchors")) {
                    if (!v->is_array()) error(line, what + ".anchors must be an array of strings");
                    else for (std::uint64_t i = 0; i < v->size(); i++) {
                        if (auto s = v->at(i)->as_str()) ev.anchors.emplace_back(*s);
                        else error(line, what + ".anchors must be an array of strings");
                    }
                }
                e.evidence.push_back(std::move(ev));
            });
        }
    }
};

Config read_config(Tree& tree) {
    Config c;
    const auto text = read_file(tree.root / "kb" / "kb.writ");
    auto fail = [&](std::size_t line, std::string m) {
        tree.findings.push_back({"K1", Severity::error, "kb/kb.writ", line, std::move(m), {}});
    };
    if (!text) {
        fail(0, "cannot read kb/kb.writ");
        return c;
    }
    logos::writ::TextParseError perr;
    auto doc = logos::writ::text_parse(*text, &perr);
    if (!doc) {
        fail(line_of(*text, perr.pos), std::format("kb/kb.writ does not parse: {}", perr.msg));
        return c;
    }
    const Object root = doc->root_object();
    if (!root.is_map()) {
        fail(1, "kb/kb.writ must be a map");
        return c;
    }
    for (auto [key, out]: {std::pair{"scan", &c.scan}, std::pair{"exclude", &c.exclude}, std::pair{"pages", &c.pages}}) {
        auto o = root.get(key);
        if (!o) continue;
        if (!o->is_array()) { fail(1, std::format("{} must be an array of strings", key)); continue; }
        for (std::uint64_t i = 0; i < o->size(); i++) {
            if (auto s = o->at(i)->as_str()) out->emplace_back(*s);
            else fail(1, std::format("{} must be an array of strings", key));
        }
    }
    root.as_map().for_each([&](std::string_view k, logos::writ::AnyVal) {
        if (k != "scan" && k != "exclude" && k != "pages") fail(1, std::format("kb/kb.writ: unknown field '{}' (scan, exclude, pages)", k));
    });
    return c;
}

}

const Anchor* Tree::anchor(std::string_view name) const {
    for (const auto& a: anchors) if (a.name == name) return &a;
    return nullptr;
}

const Entry* Tree::entry(std::string_view id) const {
    for (const auto& e: entries) if (e.id == id) return &e;
    return nullptr;
}

std::optional<fs::path> find_root(const fs::path& start) {
    std::error_code ec;
    fs::path p = fs::absolute(start, ec);
    while (true) {
        if (fs::exists(p / "kb" / "kb.writ", ec)) return p;
        if (!p.has_parent_path() || p.parent_path() == p) return std::nullopt;
        p = p.parent_path();
    }
}

Tree load(const fs::path& root) {
    Tree tree;
    tree.root = root;
    tree.config = read_config(tree);
    Scanner{tree}.scan();

    std::vector<fs::path> files;
    std::error_code ec;
    for (const auto& de: fs::directory_iterator(root / "kb", ec)) {
        if (de.is_regular_file() && de.path().extension() == ".md") files.push_back(de.path());
    }
    std::ranges::sort(files);
    for (const auto& p: files) {
        const std::string name = p.filename().string();
        if (std::ranges::find(tree.config.pages, name) != tree.config.pages.end()) continue;
        Entry e;
        e.id = p.stem().string();
        e.file = "kb/" + name;
        e.text = read_file(p).value_or("");
        EntryReader{tree, e, {}, {}}.read();
        if (e.header_end != 0 && !std::regex_match(e.id, entry_id_re())) {
            tree.findings.push_back({"K1", Severity::error, e.file, 0,
                                     std::format("entry id '{}' is not lower case words joined by '-'", e.id),
                                     {"the file name is the id: rename the file and its id field"}});
        }
        tree.entries.push_back(std::move(e));
    }
    return tree;
}

}
