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

// msql's connection (docs/msql-design.md, M1): what the shell runs statements
// on, embedded (the engine in this process, in memory or a file) or remote
// (PostgreSQL's protocol, M2). The shell's formats and meta-commands see only
// this.

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace memoria::msql {

// A statement's result as the protocol has it: a row description and rows of
// texts (NULL: none), or only a command tag.
struct ResultSet {
    std::vector<std::string> names;
    std::vector<uint32_t> types;     // PostgreSQL's type OIDs
    std::vector<std::vector<std::optional<std::string>>> rows;
    bool has_rows{};                 // a RowDescription came: printed as a table
    std::string tag;                 // "SELECT 3", "CREATE TABLE", ...
    bool copy_out{};                 // a COPY TO STDOUT's (psql prints no tag)
};

struct RunError {
    std::string severity{"ERROR"};
    std::string sqlstate;
    std::string message;
    std::string detail;
    std::string hint;
    std::string context;   // ErrorResponse 'W'
    int position{};       // a remote server's: 1-based, in characters of `query`
    std::string query;
};

// A notice of the server (psql prints it as it comes).
struct Notice {
    std::string severity;
    std::string message;
    std::string detail;
};

// A NOTIFY received (docs/sql-notify-design.md).
struct Notification {
    int32_t pid{};
    std::string channel;
    std::string payload;
};

// A COPY's data (docs/sql-copy-design.md), the shell's: `in` gives a COPY FROM
// STDIN's chunks (nullopt: its end), `out` takes a COPY TO STDOUT's.
struct CopyIO {
    std::function<std::optional<std::string>()> in;
    std::function<void (std::string_view)> out;
};

class Connection {
public:
    virtual ~Connection() = default;
    // The COPYs' data of the next run (the shell sets it before each).
    CopyIO copy_io;

    // The statements of `sql`, in order, each result to `out` as it ends;
    // the first error ends the run and is returned.
    virtual std::optional<RunError> run(std::string_view sql, const std::function<void (ResultSet&&)>& out) = 0;

    // 'I' idle, 'T' in a transaction, 'E' in a failed transaction.
    virtual char status() const = 0;

    // The database's name for the prompt, and \conninfo's text.
    virtual std::string name() const = 0;
    virtual std::string info() const = 0;

    // The embedded database written to its file (CHECKPOINT); false when it
    // has none.
    virtual std::optional<RunError> checkpoint() = 0;

    // The session's end: an embedded database's file written if it changed;
    // its error is the exit's.
    virtual std::optional<RunError> finish() { return std::nullopt; }

    // Notices since the last call, in order.
    virtual std::vector<Notice> notices() { return {}; }
    // Notifications received since the last call, in order.
    virtual std::vector<Notification> notifications() { return {}; }
};

// The engine in this process: in memory (path empty) or in the file.
std::unique_ptr<Connection> open_embedded(const std::string& path, std::optional<RunError>& err);

}
