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

// PostgreSQL's regular expressions (docs/sql-regex-design.md) outside a
// statement, as pg_hba.conf's /regex tokens use them (hba.c's
// regcomp_auth_token and regexec_auth_token: ARE, the C collation; H-R14).

#include <optional>
#include <string>
#include <string_view>

namespace memoria::sql {

// The pattern's error (pg_regerror's text); none: it compiles.
std::optional<std::string> auth_regex_error(std::string_view pattern);

// Whether the pattern is found in `text`; false when it does not compile.
bool auth_regex_search(std::string_view pattern, std::string_view text);

}  // namespace memoria::sql
