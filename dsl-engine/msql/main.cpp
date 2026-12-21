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

// msql: the interactive shell of Memoria's SQL engine (docs/msql-design.md).
// Its options are psql's where psql has them.

#include "shell.hpp"
#include "remote.hpp"

#include <optional>
#include <termios.h>

#include <memoria/sql/parser.hpp>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>

using namespace memoria;
using namespace memoria::msql;

namespace {

const char* Usage =
    "msql is the interactive shell of Memoria's SQL engine.\n"
    "\n"
    "Usage:\n"
    "  msql [OPTION]... [TARGET]\n"
    "\n"
    "TARGET: a database file (made when it is not there, written at exit and at \\checkpoint),\n"
    "none for a database in memory; postgres://... and key=value strings name remote ones.\n"
    "\n"
    "Options:\n"
    "  -c, --command=COMMAND    run the command (SQL or a meta-command), then exit\n"
    "  -f, --file=FILE          run the commands of the file, then exit\n"
    "  -v, --set=NAME=VALUE     set a variable (ON_ERROR_STOP=1: stop at the first error, exit 3)\n"
    "  -1, --single-transaction run -c and -f in one transaction\n"
    "  -o, --output=FILE        send results to the file\n"
    "  -q, --quiet              no command tags or messages\n"
    "  -X, --no-psqlrc          (accepted: msql reads no startup file)\n"
    "  -A, --no-align           unaligned output\n"
    "  -t, --tuples-only        rows only\n"
    "  -x, --expanded           expanded records\n"
    "  -F, --field-separator=S  unaligned output's separator (default '|')\n"
    "  -P, --pset=VAR[=ARG]     a \\pset option\n"
    "      --csv                CSV output\n"
    "      --db=PATH            the database file (as TARGET)\n"
    "\n"
    "A remote database (msqld or PostgreSQL), as psql's; the PG* environment variables,\n"
    "~/.pgpass and a password prompt as libpq's:\n"
    "  -h, --host=HOST          the server's host (a directory: its Unix socket)\n"
    "  -p, --port=PORT          the server's port (5432)\n"
    "  -U, --username=USER      the user\n"
    "  -d, --dbname=DBNAME      the database name, or a postgres:// or key=value string\n"
    "  -w, --no-password        never ask for a password\n"
    "  -W, --password           ask for the password before connecting\n"
    "      --parse              parse each line of the input as statements: the errors (the grammar's check)\n"
    "      --help, --version\n";

// "-fVALUE", "-f VALUE", "--file=VALUE", "--file VALUE".
bool option(int& i, int argc, char** argv, const char* s, const char* l, std::string& value)
{
    const std::string a = argv[i];
    const std::string ll = std::string("--") + l;
    if (a == s || a == ll) {
        if (i + 1 >= argc) {
            std::cerr << "msql: option " << a << " needs a value\n";
            std::exit(1);
        }
        value = argv[++i];
        return true;
    }
    if (a.starts_with(ll + "=")) {
        value = a.substr(ll.size() + 1);
        return true;
    }
    if (a.size() > 2 && a.starts_with(s) && !a.starts_with("--")) {
        value = a.substr(2);
        return true;
    }
    return false;
}

int parse_check(std::istream& in)
{
    int bad = 0;
    for (std::string l; std::getline(in, l);) {
        if (l.empty()) continue;
        auto r = sql::parse_sql(l);
        if (!r) {
            bad++;
            std::cout << "ERROR " << to_string(r.error()) << " :: " << l << "\n";
        }
    }
    return bad ? 1 : 0;
}

}

int main(int argc, char** argv)
{
    struct Action {
        char kind;   // 'c' or 'f'
        std::string text;
    };
    std::vector<Action> actions;
    std::vector<std::pair<std::string, std::string>> vars, psets;
    std::string target, output, fieldsep;
    std::vector<std::pair<std::string, std::string>> remote;   // -h, -p, -U, -d as conninfo pairs
    bool ask_password = false;
    bool have_target = false, quiet = false, align = true, tuples = false, expanded = false, csv = false;
    bool single = false, parse = false;
    // Short options together as getopt reads them (psql's): "-At" is "-A -t",
    // "-tc SQL" and "-tcSQL" give -c its value (A-R6: "-At" was unknown).
    std::vector<std::string> split{argv[0]};
    for (int i = 1; i < argc; i++) {
        const std::string_view a = argv[i];
        const std::string_view flags = "qXAtx1wW", valued = "cfvPohpUdF";
        bool together = a.size() > 2 && a[0] == '-' && a[1] != '-';
        for (size_t k = 1; together && k < a.size() && valued.find(a[k - 1]) == std::string_view::npos; k++) {
            if (flags.find(a[k]) == std::string_view::npos && valued.find(a[k]) == std::string_view::npos) together = false;
        }
        if (!together) {
            split.emplace_back(a);
            continue;
        }
        for (size_t k = 1; k < a.size(); k++) {
            split.push_back(std::string("-") + a[k]);
            if (valued.find(a[k]) != std::string_view::npos) {
                if (k + 1 < a.size()) split.emplace_back(a.substr(k + 1));
                break;
            }
        }
    }
    std::vector<char*> split_argv;
    for (auto& x: split) split_argv.push_back(x.data());
    split_argv.push_back(nullptr);
    argc = int(split.size());
    argv = split_argv.data();
    for (int i = 1; i < argc; i++) {
        const std::string a = argv[i];
        std::string v;
        if (a == "--help" || a == "-?") {
            std::cout << Usage;
            return 0;
        }
        if (a == "--version" || a == "-V") {
            std::cout << "msql (Memoria SQL) 0.1\n";
            return 0;
        }
        if (option(i, argc, argv, "-c", "command", v)) actions.push_back({'c', v});
        else if (option(i, argc, argv, "-f", "file", v)) actions.push_back({'f', v});
        else if (option(i, argc, argv, "-v", "set", v) || option(i, argc, argv, "-v", "variable", v)) {
            const auto eq = v.find('=');
            vars.emplace_back(v.substr(0, eq), eq == std::string::npos ? std::string() : v.substr(eq + 1));
        }
        else if (option(i, argc, argv, "-P", "pset", v)) {
            const auto eq = v.find('=');
            psets.emplace_back(v.substr(0, eq), eq == std::string::npos ? std::string() : v.substr(eq + 1));
        }
        else if (option(i, argc, argv, "-o", "output", v)) output = v;
        else if (option(i, argc, argv, "-h", "host", v)) remote.emplace_back("host", v);
        else if (option(i, argc, argv, "-p", "port", v)) remote.emplace_back("port", v);
        else if (option(i, argc, argv, "-U", "username", v)) remote.emplace_back("user", v);
        else if (option(i, argc, argv, "-d", "dbname", v)) remote.emplace_back("dbname", v);
        else if (a == "-w" || a == "--no-password") remote.emplace_back("password", "");
        else if (a == "-W" || a == "--password") ask_password = true;
        else if (option(i, argc, argv, "-F", "field-separator", v)) fieldsep = v;
        else if (a == "--db" && i + 1 < argc) {
            target = argv[++i];
            have_target = true;
        }
        else if (a.starts_with("--db=")) {
            target = a.substr(5);
            have_target = true;
        }
        else if (a == "-q" || a == "--quiet") quiet = true;
        else if (a == "-X" || a == "--no-psqlrc") {}
        else if (a == "-A" || a == "--no-align") align = false;
        else if (a == "-t" || a == "--tuples-only") tuples = true;
        else if (a == "-x" || a == "--expanded") expanded = true;
        else if (a == "--csv") csv = true;
        else if (a == "-1" || a == "--single-transaction") single = true;
        else if (a == "--parse") parse = true;
        else if (a.starts_with("-") && a != "-") {
            std::cerr << "msql: unknown option " << a << "\nTry \"msql --help\" for more information.\n";
            return 1;
        }
        else if (!have_target) {
            target = a;
            have_target = true;
        }
        else {
            std::cerr << "msql: extra argument \"" << a << "\" ignored\n";
        }
    }
    if (parse) {
        if (have_target) {
            std::ifstream f(target);
            if (!f) {
                std::cerr << "msql: cannot read " << target << "\n";
                return 1;
            }
            return parse_check(f);
        }
        return parse_check(std::cin);
    }

    // -h, -p, -U, -d: a remote target as key=value pairs (with a remote
    // TARGET too: its pairs first, the options' after).
    if (!remote.empty()) {
        if (have_target && !is_remote_target(target)) {
            std::cerr << "msql: " << target << " is a database file: -h, -p, -U, -d name remote databases\n";
            return 1;
        }
        std::string kv = have_target ? target : std::string();
        for (const auto& [k, x]: remote) {
            if (k == "password") continue;
            std::string q;
            for (char c: x) {
                if (c == '\'' || c == '\\') q += '\\';
                q += c;
            }
            kv += (kv.empty() ? "" : " ") + k + "='" + q + "'";
        }
        target = kv;
        have_target = true;
    }
    if (ask_password) {
        // As psql's -W: the prompt before connecting, the answer as PGPASSWORD.
        termios old{};
        const bool tty = tcgetattr(0, &old) == 0;
        // psql's: the user named when -U gave one.
        std::string user;
        for (const auto& [k, v]: remote) {
            if (k == "user") user = v;
        }
        if (tty) {   // echo off before the prompt (ask_password's reason)
            termios t = old;
            t.c_lflag &= ~tcflag_t(ECHO);
            tcsetattr(0, TCSAFLUSH, &t);
        }
        std::cerr << (user.empty() ? std::string("Password: ") : "Password for user " + user + ": ") << std::flush;
        std::string pw;
        std::getline(std::cin, pw);
        if (tty) tcsetattr(0, TCSANOW, &old);
        std::cerr << "\n";
        setenv("PGPASSWORD", pw.c_str(), 1);
    }

    std::optional<RunError> err;
    auto conn = connect(target, err);
    if (!conn) {
        std::cerr << "msql: error: " << (err ? err->message : std::string("cannot connect")) << "\n";
        if (err && !err->detail.empty()) std::cerr << "DETAIL:  " << err->detail << "\n";
        return 2;
    }
    Shell sh(std::move(conn), target);
    for (auto& [k, v]: vars) sh.vars[k] = v;
    if (quiet) sh.vars["QUIET"] = "on";
    if (!align) sh.print.format = Format::unaligned;
    if (csv) sh.print.format = Format::csv;
    if (tuples) sh.print.tuples_only = true;
    if (expanded) sh.print.expanded = true;
    if (!fieldsep.empty()) sh.print.field_sep = fieldsep;
    // psql's -P and -1 say nothing of their own: \pset's messages and the
    // BEGIN / COMMIT tags are not printed.
    auto silently = [&](const std::string& cmd) {
        const auto was = sh.vars.find("QUIET");
        const std::optional<std::string> old = was == sh.vars.end() ? std::nullopt : std::optional(was->second);
        sh.vars["QUIET"] = "on";
        (void)sh.run_string(cmd);
        if (old) sh.vars["QUIET"] = *old;
        else sh.vars.erase("QUIET");
    };
    for (auto& [k, v]: psets) {
        silently("\\pset " + k + (v.empty() ? "" : " '" + v + "'"));
    }
    if (!output.empty()) (void)sh.run_string("\\o " + output);

    // The database's last write failed: the commits are lost, the exit is 1
    // (review Q-R15: 0).
    auto code = [&](Shell::End e) {
        const bool written = sh.finish();
        if (e == Shell::End::error_stop) return 3;
        return written ? 0 : 1;
    };
    if (!actions.empty()) {
        if (single) silently("BEGIN");
        Shell::End e = Shell::End::done;
        for (const auto& act: actions) {
            if (act.kind == 'c') {
                e = sh.run_string(act.text);
            }
            else if (act.text == "-") {   // -f -: standard input
                LineEditor ed(stdin, stdout, "");
                e = sh.run_terminal(ed);
            }
            else {
                e = sh.run_file(act.text);
            }
            if (e != Shell::End::done) break;
        }
        if (single) silently(e == Shell::End::error_stop ? "ROLLBACK" : "COMMIT");
        return code(e);
    }

    std::string history;
    if (const char* h = std::getenv("MSQL_HISTORY")) history = h;
    else if (const char* home = std::getenv("HOME")) history = (std::filesystem::path(home) / ".msql_history").string();
    LineEditor ed(stdin, stdout, history);
    if (ed.interactive()) {
        std::cout << "msql (Memoria SQL) 0.1, " << (target.empty() ? std::string("a database in memory") : "the database " + target)
                  << "\nType \"help\" for help.\n\n";
    }
    return code(sh.run_terminal(ed));
}
