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

// msql's remote connection (docs/msql-design.md, M1, M-d): PostgreSQL's
// protocol to msqld or to a PostgreSQL server, as libpq connects: the
// target as a URI (postgres://user:password@host:port/db?sslmode=...) or
// key=value pairs (host, port, user, dbname, password, sslmode, sslrootcert,
// application_name, connect_timeout, options), the PG* environment
// variables for what it leaves out, ~/.pgpass, a password asked on the
// terminal.

#include "connection.hpp"

#include <map>
#include <memory>
#include <optional>
#include <string>

namespace memoria::msql {

// A target that names a remote database: a URI or key=value pairs.
bool is_remote_target(const std::string& target);

// The target's parameters; an error for a malformed one.
std::optional<std::map<std::string, std::string>> parse_conninfo(const std::string& target, std::string& error);

std::unique_ptr<Connection> open_remote(const std::string& target, std::optional<RunError>& err);

// psql's (libpq's) LINE n: and the caret under an error's position (1-based,
// in characters of `query`); empty when there is none.
std::string error_position_text(const std::string& query, int position);

}
