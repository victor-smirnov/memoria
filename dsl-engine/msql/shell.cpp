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

#include "shell.hpp"
#include "remote.hpp"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <cerrno>
#include <sys/stat.h>
#include <cstdint>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <iostream>
#include <sstream>

#include <unistd.h>
#include <utility>

namespace memoria::msql {

namespace {

// The statement is a COPY ... FROM STDIN: its words outside quotes and
// comments, "copy" first and "from stdin" after.
bool copy_from_stdin(std::string_view sql)
{
    std::vector<std::string> words, last;   // the statement's; the one before a ";"
    std::string w;
    auto end_word = [&] {
        if (!w.empty()) words.push_back(std::exchange(w, {}));
    };
    for (size_t i = 0; i < sql.size(); i++) {
        const char c = sql[i];
        if (c == '\'' || c == '"') {
            end_word();
            const auto close = sql.find(c, i + 1);
            if (close == std::string_view::npos) break;
            words.push_back(std::string(1, c));
            i = close;
        }
        else if (c == '-' && i + 1 < sql.size() && sql[i + 1] == '-') {
            end_word();
            const auto nl = sql.find('\n', i);
            if (nl == std::string_view::npos) break;
            i = nl;
        }
        else if (c == '/' && i + 1 < sql.size() && sql[i + 1] == '*') {
            end_word();
            const auto close = sql.find("*/", i + 2);
            if (close == std::string_view::npos) break;
            i = close + 1;
        }
        else if (std::isalnum(static_cast<unsigned char>(c)) || c == '_') {
            w += char(std::tolower(static_cast<unsigned char>(c)));
        }
        else {
            end_word();
            if (c == ';' && !words.empty()) last = std::exchange(words, {});
        }
    }
    end_word();
    if (words.empty()) words = std::move(last);
    if (words.empty() || words[0] != "copy") return false;
    for (size_t k = 1; k + 1 < words.size(); k++) {
        if (words[k] == "from" && words[k + 1] == "stdin") return true;
    }
    return false;
}

std::string trim(std::string_view s)
{
    size_t a = 0, b = s.size();
    while (a < b && std::isspace(uint8_t(s[a]))) a++;
    while (b > a && std::isspace(uint8_t(s[b - 1]))) b--;
    return std::string(s.substr(a, b - a));
}

// A meta-command's words: spaces split them, '...' quotes one ('' a quote).
std::vector<std::string> words(std::string_view s)
{
    std::vector<std::string> r;
    size_t i = 0;
    while (i < s.size()) {
        while (i < s.size() && std::isspace(uint8_t(s[i]))) i++;
        if (i >= s.size()) break;
        std::string w;
        if (s[i] == '\'') {
            i++;
            while (i < s.size()) {
                if (s[i] == '\'') {
                    if (i + 1 < s.size() && s[i + 1] == '\'') {
                        w += '\'';
                        i += 2;
                        continue;
                    }
                    i++;
                    break;
                }
                w += s[i++];
            }
        }
        else {
            while (i < s.size() && !std::isspace(uint8_t(s[i]))) w += s[i++];
        }
        r.push_back(std::move(w));
    }
    return r;
}

// \connect's words as psql's OT_SQLIDHACK reads them: a word's parts may be
// '...' ('' a quote) and "..." ("" a quote), the quotes dropped, the case kept
// (A-R6: a name in double quotes was taken with its quotes, and a space in it
// split it).
std::vector<std::string> connect_words(std::string_view s)
{
    std::vector<std::string> r;
    size_t i = 0;
    while (i < s.size()) {
        while (i < s.size() && std::isspace(uint8_t(s[i]))) i++;
        if (i >= s.size()) break;
        std::string w;
        while (i < s.size() && !std::isspace(uint8_t(s[i]))) {
            const char q = s[i];
            if (q != '\'' && q != '"') {
                w += s[i++];
                continue;
            }
            i++;
            while (i < s.size()) {
                if (s[i] == q) {
                    if (i + 1 < s.size() && s[i + 1] == q) {
                        w += q;
                        i += 2;
                        continue;
                    }
                    i++;
                    break;
                }
                w += s[i++];
            }
        }
        r.push_back(std::move(w));
    }
    return r;
}

std::string sql_literal(std::string_view s)
{
    std::string r = "'";
    for (char c: s) {
        if (c == '\'') r += '\'';
        r += c;
    }
    return r + "'";
}

bool truthy(std::string_view v)
{
    std::string l(v);
    std::transform(l.begin(), l.end(), l.begin(), [](unsigned char c) { return std::tolower(c); });
    return l == "on" || l == "1" || l == "true" || l == "yes";
}

std::optional<bool> on_off(const std::vector<std::string>& a, size_t i, bool current)
{
    if (a.size() <= i) return !current;
    std::string l = a[i];
    std::transform(l.begin(), l.end(), l.begin(), [](unsigned char c) { return std::tolower(c); });
    if (l == "on" || l == "true" || l == "1" || l == "yes") return true;
    if (l == "off" || l == "false" || l == "0" || l == "no") return false;
    return std::nullopt;
}

const char* HelpText =
    "General\n"
    "  \\q                     quit msql\n"
    "  \\? | help              this help\n"
    "  \\h                     the SQL statements msql's engine runs\n"
    "  \\c[onnect] TARGET      connect to another database (a file, memory: '', a URL)\n"
    "  \\c DBNAME [USER [HOST [PORT]]]  another database of the server connected to ('-': as now;\n"
    "                         a file then is ./NAME)\n"
    "  \\conninfo              the current connection\n"
    "  \\checkpoint            write the embedded database to its file\n"
    "\n"
    "Query buffer\n"
    "  \\g                     run the query buffer\n"
    "  \\p                     show the query buffer\n"
    "  \\r                     reset (clear) the query buffer\n"
    "  \\e                     edit the query buffer (or the last query) with $EDITOR\n"
    "\n"
    "Input/Output\n"
    "  \\copy ...              COPY with the client's file: \\copy t FROM 'f' (CSV), \\copy (query) TO 'f'\n"
    "  \\i FILE                run the commands of the file\n"
    "  \\ir FILE               as \\i, the path relative to the script it is in\n"
    "  \\o [FILE]              send results to the file (none: to the terminal)\n"
    "  \\echo TEXT             write the text\n"
    "  \\! [COMMAND]           run a shell command\n"
    "\n"
    "Informational\n"
    "  \\d [NAME]              the relations, or one relation's columns and indexes\n"
    "  \\dt, \\dv, \\di [PAT]    tables, views, indexes\n"
    "  \\dn                    schemas\n"
    "  \\l                     databases\n"
    "\n"
    "Formatting\n"
    "  \\a                     toggle aligned and unaligned output\n"
    "  \\t [on|off]            rows only (no headers, no footers)\n"
    "  \\x [on|off|auto]       expanded records\n"
    "  \\pset NAME [VALUE]     format (aligned, unaligned, csv, json), null, fieldsep, tuples_only, footer, pager\n"
    "  \\timing [on|off]       time each statement\n"
    "\n"
    "Variables\n"
    "  \\set [NAME [VALUE]]    set a variable, or list them (ON_ERROR_STOP, QUIET, ECHO)\n"
    "  \\unset NAME            unset a variable\n";

const char* SqlHelp =
    "The SQL of Memoria's engine (PostgreSQL's dialect, docs/sql-engine-design.md):\n"
    "  SELECT, VALUES, WITH [RECURSIVE], set operations, window functions\n"
    "  INSERT ... [ON CONFLICT] [RETURNING], UPDATE, DELETE, TRUNCATE\n"
    "  CREATE / DROP TABLE, INDEX, VIEW, SCHEMA; ALTER TABLE ADD/DROP/RENAME COLUMN, RENAME TO\n"
    "  BEGIN, COMMIT, ROLLBACK, SAVEPOINT, RELEASE, ROLLBACK TO\n"
    "  SET, RESET, SHOW, EXPLAIN, CHECKPOINT\n";

}

// key=value pairs as libpq reads them: a value quoted when it has a space,
// a quote or a backslash, or is empty.
static std::string conninfo_text(const std::map<std::string, std::string>& kv)
{
    std::string r;
    for (const auto& [k, v]: kv) {
        if (!r.empty()) r += ' ';
        r += k + '=';
        const bool quote = v.empty() || v.find_first_of(" '\\") != std::string::npos;
        if (!quote) {
            r += v;
            continue;
        }
        r += '\'';
        for (char c: v) {
            if (c == '\'' || c == '\\') r += '\\';
            r += c;
        }
        r += '\'';
    }
    return r;
}

std::unique_ptr<Connection> connect(const std::string& target, std::optional<RunError>& err)
{
    if (is_remote_target(target)) {
#ifdef MSQL_REMOTE
        return open_remote(target, err);
#else
        err = RunError{"FATAL", "08001", "msql is built without remote connections (no OpenSSL): " + target, {}, {}};
        return nullptr;
#endif
    }
    return open_embedded(target, err);
}

Shell::Shell(std::unique_ptr<Connection> conn, std::string target): conn_(std::move(conn)), target_(std::move(target))
{
}

bool Shell::on_error_stop() const
{
    auto it = vars.find("ON_ERROR_STOP");
    return it != vars.end() && truthy(it->second);
}

bool Shell::quiet() const
{
    auto it = vars.find("QUIET");
    return it != vars.end() && truthy(it->second);
}

std::string Shell::prompt(const Scanner& sc, bool first) const
{
    std::string p = conn_ ? conn_->name() : "!";
    p += first ? '=' : sc.state();
    if (conn_) {
        const char s = conn_->status();
        if (s == 'T') p += '*';
        else if (s == 'E') p += '!';
    }
    return p + "> ";
}

void Shell::print_notices(const std::string& where)
{
    // psql's: to stderr as they come, with the script's place in -f.
    std::string text;
    for (const auto& n: conn_->notices()) {
        if (!where.empty()) text += "msql:" + where + ": ";
        text += n.severity + ":  " + n.message + "\n";
        if (!n.detail.empty()) text += "DETAIL:  " + n.detail + "\n";
    }
    if (text.empty()) return;
    std::cout.flush();
    std::cerr << text;
    std::cerr.flush();
}

void Shell::report(const RunError& e, const std::string& where)
{
    had_error_ = true;
    std::string text = where.empty() ? std::string() : "msql:" + where + ": ";
    text += e.severity + ":  " + e.message + "\n";
    text += error_position_text(e.query, e.position);
    if (!e.detail.empty()) text += "DETAIL:  " + e.detail + "\n";
    if (!e.hint.empty()) text += "HINT:  " + e.hint + "\n";
    if (!e.context.empty()) text += "CONTEXT:  " + e.context + "\n";
    std::cout.flush();
    std::cerr << text;
    std::cerr.flush();
}

void Shell::emit(const std::string& text)
{
    if (text.empty()) return;
    if (out_file_) {
        *out_file_ << text;
        out_file_->flush();
        return;
    }
    if (editor_ && editor_->interactive()) {
        const auto pager_var = vars.find("PAGER");
        const bool paging = pager_var == vars.end() || truthy(pager_var->second);
        const size_t lines = size_t(std::count(text.begin(), text.end(), '\n'));
        size_t widest = 0, at = 0;
        while (at < text.size()) {
            const auto nl = text.find('\n', at);
            const size_t end = nl == std::string::npos ? text.size() : nl;
            widest = std::max(widest, display_width(std::string_view(text).substr(at, end - at)));
            at = end + 1;
        }
        if (paging && (lines + 1 >= size_t(editor_->rows()) || widest > size_t(editor_->columns()))) {
            const char* pager = std::getenv("MSQL_PAGER");
            if (!pager || !*pager) pager = std::getenv("PSQL_PAGER");
            if (!pager || !*pager) pager = std::getenv("PAGER");
            const std::string cmd = pager && *pager ? pager : "less -S";
            std::cout.flush();
            if (std::FILE* p = ::popen(cmd.c_str(), "w")) {
                std::fwrite(text.data(), 1, text.size(), p);
                ::pclose(p);
                return;
            }
        }
    }
    std::cout << text;
    std::cout.flush();
}

bool Shell::query_rows(const std::string& sql, ResultSet& rs, const std::string& where)
{
    bool got = false;
    auto err = conn_->run(sql, [&](ResultSet&& r) {
        if (r.has_rows) {
            rs = std::move(r);
            got = true;
        }
    });
    if (err) {
        report(*err, where);
        return false;
    }
    return got;
}

Shell::End Shell::statement(const std::string& sql, const std::string& where_given)
{
    std::string where = where_given;
    if (!conn_) {
        report(RunError{"ERROR", "08003", "no connection to the database (\\c TARGET)", {}, {}}, where);
        return on_error_stop() ? End::error_stop : End::done;
    }
    if (auto e = vars.find("ECHO"); e != vars.end() && (e->second == "all" || e->second == "queries")) {
        emit(sql + "\n");
    }
    const auto t0 = std::chrono::steady_clock::now();
    std::string out;
    // COPY TO STDOUT's data: the query output's, before its tag. COPY FROM
    // STDIN's: the source's lines up to "\." (psql's handleCopyIn).
    // psql prints no tag for a COPY whose data went to the query output.
    bool copied_out = false;
    conn_->copy_io.out = [&](std::string_view b) {
        out.append(b);
        copied_out = true;
    };
    // A COPY that began reading and failed: the rest of its data read up to
    // "\." (psql sends it all before the server's error).
    enum class Copying: uint8_t { no, reading, ended } copying = Copying::no;
    conn_->copy_io.in = [this, &copying]() -> std::optional<std::string> {
        std::string l;
        copying = Copying::reading;
        if (!copy_lines_ || !copy_lines_(l) || l == "\\." || l == "\\.\r") {
            copying = Copying::ended;
            return std::nullopt;
        }
        return l + "\n";
    };
    copy_banner_ = false;
    if (copy_override_.in) conn_->copy_io.in = copy_override_.in;
    if (copy_override_.out) conn_->copy_io.out = copy_override_.out;
    struct ResetCopy {
        Connection& c;
        ~ResetCopy() { c.copy_io = {}; }
    } reset_copy{*conn_};
    auto err = conn_->run(sql, [&](ResultSet&& rs) {
        if (copying != Copying::no && !copy_override_.in && where_now_) where = where_now_();
        print_notices(where);
        std::ostringstream ss;
        if (rs.has_rows) {
            PrintOptions o = print;
            if (expanded_auto && !o.expanded && o.format == Format::aligned && editor_ && editor_->interactive()) {
                std::ostringstream probe;
                print_result(rs, o, probe);
                const std::string p = probe.str();
                const auto nl = p.find('\n');
                if (display_width(std::string_view(p).substr(0, nl)) > size_t(editor_->columns())) o.expanded = true;
            }
            print_result(rs, o, ss);
        }
        const bool dml = rs.tag.starts_with("INSERT") || rs.tag.starts_with("UPDATE") || rs.tag.starts_with("DELETE");
        // Q-R21: one that wrote nothing printed its tag.
        const bool copy_to_output = (copied_out || rs.copy_out) && !copy_override_.out && rs.tag.starts_with("COPY ");
        if ((!rs.has_rows || dml) && !quiet() && !rs.tag.empty() && !copy_to_output) ss << rs.tag << "\n";
        copied_out = false;
        out += ss.str();
    });
    // A COPY FROM STDIN that failed before it read (no table, a bad option,
    // an aborted transaction): its data is skipped up to "\." as psql does
    // (Q-R21: the lines ran as SQL, "\." was an invalid command, and the
    // statement after it was lost).
    const bool unread = err && copying == Copying::no && !copy_override_.in && copy_from_stdin(sql);
    if (copying == Copying::reading && !copy_override_.in) {
        while (conn_->copy_io.in()) {}
    }
    if (copying != Copying::no && !copy_override_.in && where_now_) where = where_now_();
    if (unread) {
        while (conn_->copy_io.in()) {}   // its error is at the statement's line
    }
    print_notices(where);
    emit(out);
    // psql's, after the command's output.
    for (const auto& n: conn_->notifications()) {
        if (n.payload.empty()) {
            emit(std::format("Asynchronous notification \"{}\" received from server process with PID {}.\n", n.channel, n.pid));
        }
        else {
            emit(std::format("Asynchronous notification \"{}\" with payload \"{}\" received from server process with PID {}.\n",
                             n.channel, n.payload, n.pid));
        }
    }
    if (timing) {
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        emit(std::format("Time: {:.3f} ms\n", ms));
    }
    if (err) {
        report(*err, where);
        if (on_error_stop()) return End::error_stop;
    }
    return End::done;
}

void Shell::describe(const std::vector<std::string>& args, const std::string& cmd, const std::string& where)
{
    if (!conn_) return;
    const std::string pat = args.size() > 1 ? args[1] : std::string();
    std::string schema_cond = "table_schema NOT IN ('pg_catalog', 'information_schema')";
    std::string name_cond;
    if (!pat.empty()) {
        const auto dot = pat.find('.');
        if (dot != std::string::npos) {
            schema_cond = "table_schema = " + sql_literal(pat.substr(0, dot));
            name_cond = " AND table_name = " + sql_literal(pat.substr(dot + 1));
        }
        else {
            name_cond = " AND table_name = " + sql_literal(pat);
        }
    }
    auto list = [&](const std::string& sql, const std::string& title, const std::string& none) {
        ResultSet rs;
        if (!query_rows(sql, rs, where)) return;
        if (rs.rows.empty()) {
            emit(none + "\n");
            return;
        }
        PrintOptions o = print;
        o.title = title;
        o.expanded = false;
        std::ostringstream ss;
        print_result(rs, o, ss);
        emit(ss.str());
    };
    if (cmd == "\\l") {
        list("SELECT datname AS \"Name\", pg_get_userbyid(datdba) AS \"Owner\", pg_encoding_to_char(encoding) AS \"Encoding\", "
             "datcollate AS \"Collate\", datctype AS \"Ctype\" FROM pg_catalog.pg_database ORDER BY 1",
             "List of databases", "Did not find any databases.");
        return;
    }
    if (cmd == "\\dn") {
        list("SELECT schema_name AS \"Name\" FROM information_schema.schemata "
             "WHERE schema_name NOT LIKE 'pg\\_%' AND schema_name <> 'information_schema' ORDER BY 1",
             "List of schemas", "Did not find any schemas.");
        return;
    }
    if (cmd == "\\di") {
        std::string cond = "schemaname NOT IN ('pg_catalog', 'information_schema')";
        if (!pat.empty()) cond += " AND (indexname = " + sql_literal(pat) + " OR tablename = " + sql_literal(pat) + ")";
        list("SELECT schemaname AS \"Schema\", indexname AS \"Name\", 'index' AS \"Type\", tablename AS \"Table\" "
             "FROM pg_catalog.pg_indexes WHERE " + cond + " ORDER BY 1, 2",
             "List of relations", "Did not find any relations.");
        return;
    }
    if (cmd == "\\dt" || cmd == "\\dv" || (cmd == "\\d" && pat.empty())) {
        std::string kinds = cmd == "\\dt" ? "'BASE TABLE'" : cmd == "\\dv" ? "'VIEW'" : "'BASE TABLE', 'VIEW'";
        list("SELECT table_schema AS \"Schema\", table_name AS \"Name\", "
             "CASE table_type WHEN 'BASE TABLE' THEN 'table' WHEN 'VIEW' THEN 'view' ELSE lower(table_type) END AS \"Type\" "
             "FROM information_schema.tables WHERE " + schema_cond + name_cond + " AND table_type IN (" + kinds + ") ORDER BY 1, 2",
             "List of relations", pat.empty() ? "Did not find any relations." : "Did not find any relation named \"" + pat + "\".");
        return;
    }
    // \d NAME: its columns, then its indexes (a table) or its definition (a view).
    ResultSet rel;
    if (!query_rows("SELECT table_schema, table_name, table_type FROM information_schema.tables WHERE " + schema_cond + name_cond +
                    " ORDER BY 1 LIMIT 1", rel, where)) {
        return;
    }
    if (rel.rows.empty()) {
        report(RunError{"ERROR", "42P01", "Did not find any relation named \"" + pat + "\".", {}, {}}, where);
        return;
    }
    const std::string schema = rel.rows[0][0].value_or(""), name = rel.rows[0][1].value_or("");
    const bool view = rel.rows[0][2].value_or("") == "VIEW";
    ResultSet cols;
    if (!query_rows("SELECT column_name AS \"Column\", data_type AS \"Type\", "
                    "CASE is_nullable WHEN 'NO' THEN 'not null' ELSE '' END AS \"Nullable\" "
                    "FROM information_schema.columns WHERE table_schema = " + sql_literal(schema) +
                    " AND table_name = " + sql_literal(name) + " ORDER BY ordinal_position", cols, where)) {
        return;
    }
    PrintOptions o = print;
    o.title = (view ? "View \"" : "Table \"") + schema + "." + name + "\"";
    o.footer = false;
    o.expanded = false;
    std::ostringstream ss;
    print_result(cols, o, ss);
    std::string text = ss.str();
    if (!text.empty() && text.back() == '\n') text.pop_back();   // the table's blank line after the sections
    if (view) {
        ResultSet def;
        if (query_rows("SELECT view_definition FROM information_schema.views WHERE table_schema = " + sql_literal(schema) +
                       " AND table_name = " + sql_literal(name), def, where) && !def.rows.empty()) {
            text += "View definition:\n " + def.rows[0][0].value_or("") + "\n";
        }
    }
    else {
        ResultSet ix;
        if (query_rows("SELECT indexname, indexdef FROM pg_catalog.pg_indexes WHERE schemaname = " + sql_literal(schema) +
                       " AND tablename = " + sql_literal(name) + " ORDER BY 1", ix, where) && !ix.rows.empty()) {
            text += "Indexes:\n";
            for (const auto& r: ix.rows) {
                std::string def = r[1].value_or("");
                const auto on = def.find(" USING ");
                const auto paren = def.find('(');
                const std::string cols_part = on != std::string::npos ? def.substr(on + 7)
                                            : paren != std::string::npos ? def.substr(paren) : def;
                const bool unique = def.starts_with("CREATE UNIQUE");
                text += "    \"" + r[0].value_or("") + "\"" + (unique ? " UNIQUE," : "") + " " + cols_part + "\n";
            }
        }
    }
    emit(text + "\n");
}

Shell::End Shell::meta(const std::string& line, const std::string& where, Scanner& sc)
{
    const auto a = words(line);
    if (a.empty()) return End::done;
    const std::string& cmd = a[0];
    auto arg_rest = [&]() -> std::string {
        const auto at = line.find(cmd);
        return trim(std::string_view(line).substr(at + cmd.size()));
    };
    if (cmd == "\\q" || cmd == "\\quit") return End::quit;
    if (cmd == "\\?") {
        emit(HelpText);
        return End::done;
    }
    if (cmd == "\\h" || cmd == "\\help") {
        emit(SqlHelp);
        return End::done;
    }
    if (cmd == "\\g") {
        std::string q = sc.pending();
        sc.reset();
        if (trim(q).empty()) {
            if (editor_ && !editor_->history().empty()) q = editor_->history().back();
            else return End::done;
        }
        return statement(q, where);
    }
    if (cmd == "\\p") {
        emit(sc.empty() ? "Query buffer is empty.\n" : sc.pending());
        return End::done;
    }
    if (cmd == "\\r") {
        sc.reset();
        if (!quiet()) emit("Query buffer reset (cleared).\n");
        return End::done;
    }
    if (cmd == "\\e") {
        const char* ed = std::getenv("MSQL_EDITOR");
        if (!ed || !*ed) ed = std::getenv("EDITOR");
        if (!ed || !*ed) ed = "vi";
        const auto tmp = std::filesystem::temp_directory_path() / std::format("msql-edit-{}.sql", ::getpid());
        {
            std::ofstream f(tmp);
            if (!sc.empty()) f << sc.pending();
            else if (editor_ && !editor_->history().empty()) f << editor_->history().back() << "\n";
        }
        const int rc = std::system((std::string(ed) + " " + tmp.string()).c_str());
        std::ifstream f(tmp);
        std::stringstream ss;
        ss << f.rdbuf();
        std::filesystem::remove(tmp);
        sc.reset();
        if (rc != 0) return End::done;
        for (auto& s: sc.feed(ss.str())) {
            if (editor_) editor_->add_history(trim(s));
            if (auto e = statement(s, where); e != End::done) return e;
        }
        return End::done;
    }
    if (cmd == "\\i" || cmd == "\\include" || cmd == "\\ir" || cmd == "\\include_relative") {
        if (a.size() < 2) {
            report(RunError{"ERROR", "", cmd + ": missing required argument", {}, {}}, where);
            return End::done;
        }
        // \ir: relative to the script it is in (psql's).
        std::filesystem::path p = a[1];
        if ((cmd == "\\ir" || cmd == "\\include_relative") && p.is_relative() && !dirs_.empty()) p = dirs_.back() / p;
        return run_file(p.string());
    }
    if (cmd == "\\o" || cmd == "\\out") {
        if (a.size() < 2) {
            out_file_.reset();
        }
        else {
            auto f = std::make_unique<std::ofstream>(a[1]);
            if (!*f) report(RunError{"ERROR", "", a[1] + ": cannot write", {}, {}}, where);
            else out_file_ = std::move(f);
        }
        return End::done;
    }
    if (cmd == "\\echo") {
        std::string t;
        for (size_t i = 1; i < a.size(); i++) t += (i > 1 ? " " : "") + a[i];
        std::cout << t << "\n";
        return End::done;
    }
    if (cmd == "\\!") {
        const std::string c = arg_rest();
        std::cout.flush();
        (void)std::system(c.empty() ? (std::getenv("SHELL") ? std::getenv("SHELL") : "/bin/sh") : c.c_str());
        return End::done;
    }
    if (cmd == "\\conninfo") {
        emit((conn_ ? conn_->info() : std::string("You are not connected.")) + "\n");
        return End::done;
    }
    if (cmd == "\\c" || cmd == "\\connect") {
        const auto ca = connect_words(line);
        std::string t = ca.size() > 1 ? ca[1] : std::string();
        // Connected to a server: a word that is not a connection string and
        // has no '/' is another of its databases (A-R6: a name with a '.'
        // was taken for a file, and made in the working directory; a file
        // is "./name"), psql's \c DBNAME [USER [HOST [PORT]]] ('-': the
        // current one's); none: the same again.
        if (is_remote_target(target_) && !is_remote_target(t) && t.find('/') == std::string::npos) {
            std::string error;
            if (auto kv = parse_conninfo(target_, error)) {
                const char* keys[] = {"dbname", "user", "host", "port"};
                for (size_t i = 0; i < 4 && i + 1 < ca.size(); i++) {
                    if (ca[i + 1] != "-") (*kv)[keys[i]] = ca[i + 1];
                }
                t = conninfo_text(*kv);
            }
        }
        else if (t == "-" || ca.size() == 1) {
            t = target_;   // the current one again ('' is memory)
        }
        std::optional<RunError> err;
        auto c = connect(t, err);
        if (!c) {
            report(err.value_or(RunError{}), where);
            std::cerr << "Previous connection kept\n";   // psql's pg_log_info: stderr
            return on_error_stop() ? End::error_stop : End::done;
        }
        conn_ = std::move(c);
        target_ = t;
        if (!quiet()) emit(conn_->info() + "\n");
        return End::done;
    }
    if (cmd == "\\checkpoint") {
        if (conn_) {
            if (auto e = conn_->checkpoint()) report(*e, where);
            else if (!quiet()) emit("CHECKPOINT\n");
        }
        return End::done;
    }
    if (cmd == "\\d" || cmd == "\\dt" || cmd == "\\dv" || cmd == "\\di" || cmd == "\\dn" || cmd == "\\l" || cmd == "\\d+" || cmd == "\\dt+") {
        describe(a, cmd.back() == '+' ? cmd.substr(0, cmd.size() - 1) : cmd, where);
        return End::done;
    }
    if (cmd == "\\a") {
        print.format = print.format == Format::aligned ? Format::unaligned : Format::aligned;
        if (!quiet()) emit(print.format == Format::aligned ? "Output format is aligned.\n" : "Output format is unaligned.\n");
        return End::done;
    }
    if (cmd == "\\t") {
        auto v = on_off(a, 1, print.tuples_only);
        if (v) print.tuples_only = *v;
        if (!quiet()) emit(print.tuples_only ? "Tuples only is on.\n" : "Tuples only is off.\n");
        return End::done;
    }
    if (cmd == "\\x") {
        if (a.size() > 1 && a[1] == "auto") {
            expanded_auto = true;
            print.expanded = false;
            if (!quiet()) emit("Expanded display is used automatically.\n");
            return End::done;
        }
        auto v = on_off(a, 1, print.expanded);
        if (v) {
            print.expanded = *v;
            expanded_auto = false;
        }
        if (!quiet()) emit(print.expanded ? "Expanded display is on.\n" : "Expanded display is off.\n");
        return End::done;
    }
    if (cmd == "\\timing") {
        auto v = on_off(a, 1, timing);
        if (v) timing = *v;
        if (!quiet()) emit(timing ? "Timing is on.\n" : "Timing is off.\n");
        return End::done;
    }
    if (cmd == "\\pset") {
        if (a.size() < 2) {
            const char* f = print.format == Format::aligned ? "aligned" : print.format == Format::unaligned ? "unaligned"
                          : print.format == Format::csv ? "csv" : "json";
            emit(std::format("expanded     {}\nfieldsep     '{}'\nfooter       {}\nformat       {}\nnull         '{}'\ntuples_only  {}\n",
                             print.expanded ? "on" : "off", print.field_sep, print.footer ? "on" : "off", f, print.null_text,
                             print.tuples_only ? "on" : "off"));
            return End::done;
        }
        const std::string& n = a[1];
        const std::string v = a.size() > 2 ? a[2] : std::string();
        if (n == "format") {
            if (v == "aligned") print.format = Format::aligned;
            else if (v == "unaligned") print.format = Format::unaligned;
            else if (v == "csv") print.format = Format::csv;
            else if (v == "json") print.format = Format::json;
            else {
                report(RunError{"ERROR", "", "\\pset: allowed formats are aligned, unaligned, csv, json", {}, {}}, where);
                return End::done;
            }
            if (!quiet()) emit("Output format is " + v + ".\n");
        }
        else if (n == "null") {
            print.null_text = v;
            if (!quiet()) emit("Null display is \"" + v + "\".\n");
        }
        else if (n == "fieldsep") {
            print.field_sep = v;
            if (!quiet()) emit("Field separator is \"" + v + "\".\n");
        }
        else if (n == "tuples_only") {
            if (auto b = on_off(a, 2, print.tuples_only)) print.tuples_only = *b;
            if (!quiet()) emit(print.tuples_only ? "Tuples only is on.\n" : "Tuples only is off.\n");
        }
        else if (n == "footer") {
            if (auto b = on_off(a, 2, print.footer)) print.footer = *b;
            if (!quiet()) emit(print.footer ? "Default footer is on.\n" : "Default footer is off.\n");
        }
        else if (n == "expanded" || n == "x") {
            if (auto b = on_off(a, 2, print.expanded)) print.expanded = *b;
            if (!quiet()) emit(print.expanded ? "Expanded display is on.\n" : "Expanded display is off.\n");
        }
        else if (n == "pager") {
            vars["PAGER"] = v.empty() ? "off" : v;
            if (!quiet()) emit(truthy(vars["PAGER"]) ? "Pager is used for long output.\n" : "Pager usage is off.\n");
        }
        else {
            report(RunError{"ERROR", "", "\\pset: unknown option: " + n, {}, {}}, where);
        }
        return End::done;
    }
    if (cmd == "\\set") {
        if (a.size() < 2) {
            std::string t;
            for (const auto& [k, v]: vars) t += k + " = '" + v + "'\n";
            emit(t);
        }
        else {
            std::string v;
            for (size_t i = 2; i < a.size(); i++) v += a[i];
            vars[a[1]] = v;
        }
        return End::done;
    }
    if (cmd == "\\unset") {
        if (a.size() > 1) vars.erase(a[1]);
        return End::done;
    }
    if (cmd == "\\copy") return copy_meta(arg_rest(), where);
    report(RunError{"ERROR", "", "invalid command " + cmd + "\nTry \\? for help.", {}, {}}, where);
    return End::done;
}

// psql's \copy: COPY with STDIN or STDOUT, the file the client's.
//   \copy { table [(cols)] | (query) } { from | to } { 'file' | stdin | stdout | pstdin | pstdout } [rest]
Shell::End Shell::copy_meta(const std::string& args, const std::string& where)
{
    // psql's client-side errors (pg_log_error): "error: ", not a server's ERROR.
    auto client_error = [&](const std::string& m) {
        had_error_ = true;
        std::cout.flush();
        std::cerr << (where.empty() ? std::string() : "msql:" + where + ": ") << "error: " << m << "\n";
        std::cerr.flush();
        return on_error_stop() ? End::error_stop : End::done;
    };
    auto fail = [&](const std::string& m) { return client_error("\\copy: " + m); };
    // do_copy's: the file's name and strerror, a directory refused (Q-R21:
    // COPY 0 from a directory).
    auto file_error = [&](const std::string& path, int err) { return client_error(path + ": " + std::strerror(err)); };
    auto is_directory = [](const std::string& path) {
        struct stat sb;
        return ::stat(path.c_str(), &sb) == 0 && S_ISDIR(sb.st_mode);
    };
    // The direction: the first FROM or TO outside parentheses and quotes.
    size_t at = std::string::npos, depth = 0;
    bool from = false;
    for (size_t i = 0; i < args.size(); i++) {
        const char c = args[i];
        if (c == '\'' || c == '"') {
            const size_t e = args.find(c, i + 1);
            if (e == std::string::npos) break;
            i = e;
            continue;
        }
        if (c == '(') depth++;
        else if (c == ')') depth = depth ? depth - 1 : 0;
        if (depth || (i > 0 && !std::isspace(static_cast<unsigned char>(args[i - 1])))) continue;
        auto word = [&](std::string_view w) {
            if (args.size() < i + w.size()) return false;
            for (size_t k = 0; k < w.size(); k++) {
                if (std::tolower(static_cast<unsigned char>(args[i + k])) != w[k]) return false;
            }
            return i + w.size() == args.size() || std::isspace(static_cast<unsigned char>(args[i + w.size()]));
        };
        if (word("from") || word("to")) {
            from = word("from");
            at = i;
            break;
        }
    }
    if (at == std::string::npos || at == 0) return fail("parse error at end of line");
    const std::string head = trim(std::string_view(args).substr(0, at));
    size_t p = at + (from ? 4 : 2);
    while (p < args.size() && std::isspace(static_cast<unsigned char>(args[p]))) p++;
    std::string target;
    if (p < args.size() && args[p] == '\'') {
        for (p++; p < args.size(); p++) {
            if (args[p] == '\'') {
                if (p + 1 < args.size() && args[p + 1] == '\'') {
                    target += '\'';
                    p++;
                    continue;
                }
                p++;
                break;
            }
            target += args[p];
        }
    }
    else {
        while (p < args.size() && !std::isspace(static_cast<unsigned char>(args[p]))) target += args[p++];
    }
    if (target.empty()) return fail("parse error at end of line");
    const std::string tail = trim(std::string_view(args).substr(std::min(p, args.size())));
    std::string lower = target;
    for (auto& c: lower) c = char(std::tolower(static_cast<unsigned char>(c)));
    if (lower == "program") return fail("PROGRAM is not supported by msql");
    const std::string sql = "COPY " + head + (from ? " FROM STDIN " : " TO STDOUT ") + tail;
    struct Reset {
        CopyIO& c;
        ~Reset() { c = {}; }
    } reset{copy_override_};
    if (lower == "stdin" || lower == "stdout" || lower == "pstdout") return statement(sql, where);
    if (lower == "pstdin") {
        copy_override_.in = []() -> std::optional<std::string> {
            std::string l;
            if (!std::getline(std::cin, l) || l == "\\.") return std::nullopt;
            return l + "\n";
        };
        return statement(sql, where);
    }
    if (from) {
        if (is_directory(target)) return client_error(target + ": cannot copy from/to a directory");
        errno = 0;
        auto f = std::make_shared<std::ifstream>(target, std::ios::binary);
        if (!*f) return file_error(target, errno ? errno : ENOENT);
        copy_override_.in = [f]() -> std::optional<std::string> {
            std::string b(65536, '\0');
            f->read(b.data(), std::streamsize(b.size()));
            b.resize(size_t(f->gcount()));
            if (b.empty()) return std::nullopt;
            return b;
        };
    }
    else {
        if (is_directory(target)) return client_error(target + ": cannot copy from/to a directory");
        errno = 0;
        auto f = std::make_shared<std::ofstream>(target, std::ios::binary | std::ios::trunc);
        if (!*f) return file_error(target, errno ? errno : EACCES);
        copy_override_.out = [f](std::string_view b) { f->write(b.data(), std::streamsize(b.size())); };
    }
    return statement(sql, where);
}

Shell::End Shell::run_lines(const std::function<bool (std::string&)>& next, const std::string& name)
{
    Scanner sc;
    std::string line;
    int n = 0;
    auto saved = std::exchange(copy_lines_, [&](std::string& l) {
        if (!next(l)) return false;
        n++;
        return true;
    });
    struct Restore {
        std::function<bool (std::string&)>& f;
        std::function<bool (std::string&)> v;
        ~Restore() { f = std::move(v); }
    } restore{copy_lines_, std::move(saved)};
    auto saved_where = std::exchange(where_now_, [&]() { return name.empty() ? std::string() : name + ":" + std::to_string(n); });
    struct RestoreWhere {
        std::function<std::string ()>& f;
        std::function<std::string ()> v;
        ~RestoreWhere() { f = std::move(v); }
    } restore_where{where_now_, std::move(saved_where)};
    while (next(line)) {
        n++;
        const std::string where = name.empty() ? std::string() : name + ":" + std::to_string(n);
        if (sc.empty() && trim(line).starts_with("\\")) {
            if (auto e = meta(trim(line), where, sc); e != End::done) return e;
            continue;
        }
        if (!sc.empty() && trim(line).starts_with("\\")) {
            if (auto e = meta(trim(line), where, sc); e != End::done) return e;
            continue;
        }
        for (auto& s: sc.feed(line + "\n")) {
            if (auto e = statement(s, where); e != End::done) return e;
        }
    }
    // The text after the last ';' runs too (psql's -c and -f do).
    if (!sc.empty()) {
        const std::string rest = sc.pending();
        sc.reset();
        return statement(rest, name.empty() ? std::string() : name + ":" + std::to_string(n));
    }
    return End::done;
}

bool Shell::finish()
{
    if (!conn_) return true;
    if (auto e = conn_->finish()) {
        report(*e, {});
        return false;
    }
    return true;
}

Shell::End Shell::run_string(const std::string& text)
{
    // -c: a meta-command, or SQL (psql sends it whole; its statements in turn here).
    if (trim(text).starts_with("\\")) {
        Scanner sc;
        return meta(trim(text), "", sc);
    }
    Scanner sc;
    // psql -c's COPY FROM STDIN reads the process's stdin.
    copy_lines_ = [](std::string& l) { return bool(std::getline(std::cin, l)); };
    for (auto& s: sc.feed(text)) {
        if (auto e = statement(s, ""); e != End::done) return e;
    }
    if (!sc.empty()) return statement(sc.pending(), "");
    return End::done;
}

Shell::End Shell::run_file(const std::string& path)
{
    if (depth_ > 16) {
        report(RunError{"ERROR", "", path + ": \\i nested too deep", {}, {}}, "");
        return End::error_stop;
    }
    std::ifstream f(path);
    if (!f) {
        report(RunError{"ERROR", "", path + ": No such file or directory", {}, {}}, "");
        return on_error_stop() ? End::error_stop : End::done;
    }
    depth_++;
    dirs_.push_back(std::filesystem::path(path).parent_path().string());
    const End e = run_lines([&](std::string& l) { return bool(std::getline(f, l)); }, path);   // psql's: the path as given
    dirs_.pop_back();
    depth_--;
    return e;
}

Shell::End Shell::run_terminal(LineEditor& ed)
{
    editor_ = &ed;
    if (!ed.interactive()) {
        // Lines from a pipe: psql names them <stdin> in errors.
        return run_lines([&](std::string& l) { return ed.read("", l) != LineEditor::Status::eof; }, "<stdin>");
    }
    Scanner sc;
    std::string statement_text;   // the lines of the statement being written: one history entry
    // psql's prompt for COPY FROM STDIN's lines.
    copy_lines_ = [&](std::string& l) {
        if (!copy_banner_) {
            std::cout << "Enter data to be copied followed by a newline.\n"
                         "End with a backslash and a period on a line by itself, or an EOF signal.\n";
            copy_banner_ = true;
        }
        return ed.read(">> ", l) == LineEditor::Status::line;
    };
    while (true) {
        std::string line;
        const auto st = ed.read(prompt(sc, sc.empty()), line);
        if (st == LineEditor::Status::eof) {
            std::cout << "\\q\n";
            return End::quit;
        }
        if (st == LineEditor::Status::interrupted) {
            sc.reset();
            statement_text.clear();
            continue;
        }
        const std::string t = trim(line);
        if (sc.empty() && (t == "help" || t == "quit" || t == "exit")) {
            if (t == "help") {
                emit("You are using msql, the shell of Memoria's SQL engine.\n"
                     "Type:  \\? for msql's commands\n"
                     "       \\h for the SQL statements\n"
                     "       \\q to quit\n");
                continue;
            }
            return End::quit;
        }
        if (t.starts_with("\\")) {
            ed.add_history(t);
            if (auto e = meta(t, "", sc); e == End::quit) return e;
            continue;
        }
        statement_text += (statement_text.empty() ? "" : "\n") + line;
        auto done = sc.feed(line + "\n");
        for (auto& s: done) {
            (void)statement(s, "");
        }
        if (!done.empty() || sc.empty()) {
            ed.add_history(trim(statement_text));
            statement_text = sc.empty() ? std::string() : sc.pending();
        }
    }
}

}
