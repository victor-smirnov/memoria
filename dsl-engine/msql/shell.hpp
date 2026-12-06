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

// msql's shell (docs/msql-design.md, M5): input by lines from the terminal,
// a file, -c's strings; statements to the connection; results printed as
// psql prints them; psql's meta-commands.

#include "connection.hpp"
#include "line_editor.hpp"
#include "printer.hpp"
#include "scanner.hpp"

#include <functional>
#include <map>
#include <memory>
#include <ostream>
#include <string>

namespace memoria::msql {

// How a target names a database: empty (memory), a file, a URL or
// "key=value" string (remote).
std::unique_ptr<Connection> connect(const std::string& target, std::optional<RunError>& err);

class Shell {
public:
    explicit Shell(std::unique_ptr<Connection> conn, std::string target);

    PrintOptions print;
    std::map<std::string, std::string> vars;   // \set's: ON_ERROR_STOP, QUIET, ECHO
    bool timing{};
    bool expanded_auto{};

    // Runs a source of lines; false when ON_ERROR_STOP stopped it (or \q).
    // `name` labels errors as psql's "psql:FILE:LINE:" (empty: the terminal's).
    enum class End { done, error_stop, quit };
    End run_lines(const std::function<bool (std::string&)>& next, const std::string& name);
    End run_terminal(LineEditor& ed);
    End run_string(const std::string& text);   // -c
    End run_file(const std::string& path);     // -f, \i

    bool had_error() const noexcept { return had_error_; }

private:
    End statement(const std::string& sql, const std::string& where);
    End meta(const std::string& line, const std::string& where, Scanner& sc);
    void report(const RunError& e, const std::string& where);
    void print_notices(const std::string& where);
    void emit(const std::string& text);   // results: to \o's file or stdout, paged on a terminal
    std::string prompt(const Scanner& sc, bool first) const;
    bool on_error_stop() const;
    bool quiet() const;
    void describe(const std::vector<std::string>& args, const std::string& cmd, const std::string& where);
    bool query_rows(const std::string& sql, ResultSet& rs, const std::string& where);

    std::unique_ptr<Connection> conn_;
    std::string target_;
    std::unique_ptr<std::ostream> out_file_;
    LineEditor* editor_{};
    bool had_error_{};
    int depth_{};   // \i's nesting
    std::vector<std::string> dirs_;   // the directories of the scripts being run (\ir's)
};

}
