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

#include <memoria/datascope/shell.hpp>

#include <sstream>
#include <string>

namespace memoria::datascope {

namespace {

std::string_view trim(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r' || s.front() == '\n')) s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r' || s.back() == '\n')) s.remove_suffix(1);
    return s;
}

std::vector<std::string_view> words(std::string_view s) {
    std::vector<std::string_view> out;
    while (true) {
        s = trim(s);
        if (s.empty()) return out;
        auto e = s.find_first_of(" \t");
        out.push_back(s.substr(0, e));
        if (e == std::string_view::npos) return out;
        s = s.substr(e);
    }
}

constexpr std::string_view help_text =
    "SQL statements end with ';' and may span lines. WITH RECURSIVE walks hierarchies.\n"
    "  .help                  this text\n"
    "  .tables                the relations\n"
    "  .schema [name]         columns, types, docs and access patterns\n"
    "  .mode table|jsonl|csv  the output format\n"
    "  .stores                the stores opened for inspection\n"
    "  .open [--lock] <name> <path>\n"
    "                         open a store for inspection under a name (its store_id);\n"
    "                         --lock takes a shared lock (SWMR), which fails beside a writer\n"
    "  .close <name>          close a store\n"
    "  .quit                  leave (also end of input)\n"
    "  open <name>=<path> ... the same as .open, several stores at once\n"
    "  close <name>           the same as .close\n";

// `open a=/x b=/y` -> pairs; std::invalid_argument on a malformed item.
std::vector<std::pair<std::string_view, std::string_view>> store_args(const std::vector<std::string_view>& w) {
    std::vector<std::pair<std::string_view, std::string_view>> out;
    for (std::size_t i = 1; i < w.size(); i++) {
        auto eq = w[i].find('=');
        if (eq == std::string_view::npos || eq == 0 || eq + 1 == w[i].size())
            throw std::invalid_argument("open: expected <name>=<path>, got " + std::string(w[i]));
        out.emplace_back(w[i].substr(0, eq), w[i].substr(eq + 1));
    }
    if (out.empty()) throw std::invalid_argument("open: expected <name>=<path>");
    return out;
}

}

bool run_sql(Session& s, std::string_view sql, Format format, std::ostream& out, std::ostream& err) {
    auto printer = make_printer(format, out);
    bool open = false;
    try {
        s.db().stream(sql,
            [&](std::vector<std::string> names) {
                if (open) printer->end();
                printer->columns(names);
                open = true;
            },
            [&](std::vector<introspect::Value> row) {
                printer->row(row);
                return true;
            });
        if (open) printer->end();
        return true;
    }
    catch (const std::exception& e) {
        if (open) printer->end();
        err << "error: " << e.what() << '\n';
        err.flush();
        return false;
    }
}

int run_shell(Session& s, std::istream& in, std::ostream& out, std::ostream& err, ShellOptions opts) {
    int failures = 0;
    std::string buffer;
    std::string line;
    auto prompt = [&] {
        if (!opts.prompt) return;
        out << (buffer.empty() ? "datascope> " : "      ...> ");
        out.flush();
    };

    auto command = [&](std::string_view text) -> bool {   // false: quit
        auto w = words(text);
        auto& cmd = w[0];
        try {
            if (cmd == ".quit" || cmd == ".exit") return false;
            if (cmd == ".help") out << help_text;
            else if (cmd == ".tables") {
                for (auto& r: s.catalog().relations()) out << r->name() << '\n';
            }
            else if (cmd == ".schema") {
                bool found = w.size() == 1;
                for (auto& r: s.catalog().relations()) {
                    if (w.size() > 1 && r->name() != w[1]) continue;
                    found = true;
                    describe(*r, out);
                }
                if (!found) throw std::invalid_argument("no relation named " + std::string(w[1]));
            }
            else if (cmd == ".mode") {
                if (w.size() != 2) out << to_string(opts.format) << '\n';
                else if (auto f = parse_format(w[1])) opts.format = *f;
                else throw std::invalid_argument("unknown mode " + std::string(w[1]) + " (table, jsonl, csv)");
            }
            else if (cmd == ".stores") {
                for (auto& st: s.stores())
                    out << st.name << '=' << st.path << " (" << st.kind << ", " << st.profile
                        << (st.shared_lock ? ", locked" : "") << ")\n";
            }
            else if (cmd == ".open") {
                bool lock = w.size() > 1 && w[1] == "--lock";
                std::size_t at = lock ? 2 : 1;
                if (w.size() != at + 2) throw std::invalid_argument(".open: expected .open [--lock] <name> <path>");
                s.open_store(w[at], w[at + 1], lock);
            }
            else if (cmd == ".close") {
                if (w.size() != 2) throw std::invalid_argument(".close: expected .close <name>");
                s.close_store(w[1]);
            }
            else if (cmd == "open") {
                for (auto& [name, path]: store_args(w)) s.open_store(name, path);
            }
            else if (cmd == "close") {
                if (w.size() != 2) throw std::invalid_argument("close: expected close <name>");
                s.close_store(w[1]);
            }
            else throw std::invalid_argument("unknown command " + std::string(cmd) + " (.help lists them)");
        }
        catch (const std::exception& e) {
            err << "error: " << e.what() << '\n';
            err.flush();
            failures++;
        }
        out.flush();
        return true;
    };

    auto is_command = [](std::string_view t) {
        return t.starts_with('.') || t.starts_with("open ") || t == "open" || t.starts_with("close ") || t == "close";
    };

    prompt();
    while (std::getline(in, line)) {
        auto t = trim(line);
        if (buffer.empty()) {
            if (t.empty()) { prompt(); continue; }
            if (is_command(t)) {
                if (!command(t)) return failures;
                prompt();
                continue;
            }
        }
        buffer += line;
        buffer += '\n';
        if (introspect::sqlite::is_complete(buffer)) {
            if (!run_sql(s, buffer, opts.format, out, err)) failures++;
            buffer.clear();
        }
        prompt();
    }
    if (!trim(buffer).empty() && !run_sql(s, buffer, opts.format, out, err)) failures++;
    if (opts.prompt) out << '\n';
    return failures;
}

}
