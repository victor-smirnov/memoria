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

// pg_hba.conf as PostgreSQL reads it (docs/msqld-cluster-design.md, C5, CL6):
// its lines, each a rule or an error (pg_hba_file_rules shows both), and the
// first rule that matches a connection (hba.c's check_hba).
//
// The format, PostgreSQL's hba.c's reading ported (tokenize_auth_file,
// next_token, parse_hba_line; H-R14 checked it against PostgreSQL 19's
// pg_hba_file_rules): a line's fields separated by blanks; '#' to the line's
// end a comment; a '\' at a line's end joins the next line to it; a field a
// list of tokens separated by ',' (blanks and commas before a token skipped);
// a '"' anywhere in a token quotes up to the next one ("" inside: a quote;
// none: to the line's end); a token that starts with a quote is a name, not a
// keyword. Lines `include FILE`, `include_if_exists FILE`, `include_dir DIR`
// (its *.conf files in name order), relative to the file's directory. A token
// `@FILE` (in any field) the tokens of the file.
//
//   TYPE      host, hostssl, hostnossl, hostnogssenc; `local` and hostgssenc
//             kept as rules that match nothing (msqld has no Unix-domain
//             socket, no GSSAPI), shown with a note; hostssl without TLS too
//   DATABASE  all, sameuser, samerole (samegroup), replication (no such
//             connections: never), a name, /regex (PostgreSQL's ARE when the
//             reader gives its engine)
//   USER      all, a name, +role (its members, itself too), /regex
//   ADDRESS   all, samehost, samenet, ADDR/BITS, or ADDR and a MASK field
//             (numeric IPv4 or IPv6, getaddrinfo's; a host name: an error,
//             after PostgreSQL's own checks of the line)
//   METHOD    trust, reject, scram-sha-256, md5 (SCRAM: the verifiers are
//             SCRAM's, PostgreSQL's), password (a cleartext password checked
//             against the verifier); PostgreSQL's others: an error, after its
//             own checks of the line
//   OPTIONS   PostgreSQL's checks; none taken (clientcert, clientname: no
//             client certificates)

#include <array>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace memoria::pgwire {

struct HbaToken {
    std::string text;
    bool quoted{};   // it starts with a quote: a name, not a keyword (PostgreSQL's initial_quote)
};

struct HbaLine {
    std::string file;
    int line{};
    std::string type;                     // host, hostssl, hostnossl, hostnogssenc, local, hostgssenc
    std::vector<HbaToken> databases;      // @files expanded
    std::vector<HbaToken> users;
    std::string address;                  // as pg_hba_file_rules shows it: all, samehost, samenet, the address
    std::string netmask;                  // the mask field's, or the CIDR's as a mask; empty: none
    std::string method;
    std::vector<std::string> options;     // name=value
    std::string error;                    // none: a rule
    // A rule that never matches here, why (local, hostgssenc, hostssl without
    // TLS): pg_hba_file_rules' error column, as PostgreSQL's hostssl's.
    std::string note;

    // The address parsed: kind 0 all, 1 samehost, 2 samenet, 3 an address
    // and mask (family 4 or 6; IPv4 in the first 4 bytes).
    int addr_kind{};
    int family{};
    std::array<uint8_t, 16> addr{};
    std::array<uint8_t, 16> mask{};
};

// The /regex tokens' engine: `check` a pattern's error (none: it compiles),
// `search` whether the pattern is found in a name. Empty: std::regex's
// (ECMAScript); msqld gives PostgreSQL's (ARE, the C collation, hba.c's).
struct HbaRegex {
    std::function<std::optional<std::string>(std::string_view pattern)> check;
    std::function<bool(std::string_view pattern, std::string_view text)> search;
};

struct HbaOptions {
    HbaRegex regex;
    bool ssl{true};   // the server takes TLS (hostssl lines can match)
};

struct HbaFile {
    std::string path;
    HbaRegex regex;
    std::vector<HbaLine> lines;   // in order, the included files' at their include
    bool ok() const noexcept
    {
        for (const auto& l: lines) {
            if (!l.error.empty()) return false;
        }
        return true;
    }
};

// The file at `path` read and parsed; a file that can not be read: one line
// of its error (line 0).
HbaFile read_hba(const std::string& path, const HbaOptions& options = {});

// The text of a file `path` parsed; `read` reads an included file (none: it
// is missing).
HbaFile parse_hba(const std::string& path, std::string_view text,
                  const std::function<std::optional<std::string>(const std::string&)>& read,
                  const HbaOptions& options = {});

// A connection's attributes for check_hba. The peer's address: family 4 or
// 6 (0: unknown, no address rule matches it).
struct HbaConnection {
    bool ssl{};
    int family{};
    std::array<uint8_t, 16> addr{};
    std::string user;
    std::string database;
    // Whether `user` is a member of the role (directly or not); false when
    // either is no role.
    std::function<bool(std::string_view role)> member_of;
};

// The first rule that matches (lines with errors skipped, and local and
// hostgssenc ones); none: nullptr.
const HbaLine* check_hba(const HbaFile& file, const HbaConnection& c);

// "127.0.0.1" or "::1" parsed (family 4 or 6); nullopt: not an address.
std::optional<std::pair<int, std::array<uint8_t, 16>>> parse_ip(std::string_view text);

}  // namespace memoria::pgwire
