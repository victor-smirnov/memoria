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

#include <memoria/datascope/format.hpp>
#include <memoria/datascope/session.hpp>

#include <istream>
#include <ostream>
#include <string_view>

namespace memoria::datascope {

// Runs the statements of `sql` and prints each result in `format`. Returns false
// (after printing "error: ..." to `err`) when a statement fails.
bool run_sql(Session& s, std::string_view sql, Format format, std::ostream& out, std::ostream& err);

struct ShellOptions {
    Format format = Format::table;
    bool prompt = false;   // print prompts (an interactive terminal)
};

// The interactive shell: SQL statements end with ';' and may span lines. Commands:
//   .help  .tables  .schema [name]  .mode table|jsonl|csv  .quit
//   .stores  .open [--lock] <name> <path>  .close <name>
//   open <name>=<path> ...   close <name>
// Returns the number of commands and statements that failed.
int run_shell(Session& s, std::istream& in, std::ostream& out, std::ostream& err, ShellOptions opts = {});

}
