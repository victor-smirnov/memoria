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

// pg_hba.conf (docs/msqld-cluster-design.md, C5, CL6): the reading of
// PostgreSQL's format, its errors per line, and check_hba's first match.

#include <memoria/pgwire/hba.hpp>

#include <catch2/catch_test_macros.hpp>

#include <map>

using namespace memoria::pgwire;

namespace {

HbaFile parse(std::string_view text, std::map<std::string, std::string> files = {})
{
    return parse_hba("/etc/m/pg_hba.conf", text, [files](const std::string& p) -> std::optional<std::string> {
        auto it = files.find(p);
        if (it == files.end()) return std::nullopt;
        return it->second;
    });
}

HbaConnection conn(std::string_view ip, std::string user, std::string db, bool ssl = false)
{
    HbaConnection c;
    auto a = parse_ip(ip);
    REQUIRE(a);
    c.family = a->first;
    c.addr = a->second;
    c.user = std::move(user);
    c.database = std::move(db);
    c.ssl = ssl;
    return c;
}

}  // namespace

TEST_CASE("pg_hba.conf: fields, lists, quotes, continuations, comments", "[pgwire][hba]")
{
    const auto f = parse(
        "# a comment\n"
        "\n"
        "host    all        all     127.0.0.1/32    trust   # trailing\n"
        "hostssl app,\"all\"  +staff  10.0.0.0  255.0.0.0  scram-sha-256\n"
        "host    sameuser   all \\\n"
        "        ::1/128    md5\n");
    REQUIRE(f.ok());
    REQUIRE(f.lines.size() == 3);
    CHECK(f.lines[0].line == 3);
    CHECK(f.lines[0].method == "trust");
    CHECK(f.lines[0].netmask == "255.255.255.255");
    CHECK(f.lines[1].type == "hostssl");
    REQUIRE(f.lines[1].databases.size() == 2);
    CHECK(f.lines[1].databases[1].text == "all");
    CHECK(f.lines[1].databases[1].quoted);
    CHECK(f.lines[1].users[0].text == "+staff");
    CHECK(f.lines[1].netmask == "255.0.0.0");
    CHECK(f.lines[2].line == 5);   // a continued line: its first line's number
    CHECK(f.lines[2].family == 6);
    CHECK(f.lines[2].netmask == "ffff:ffff:ffff:ffff:ffff:ffff:ffff:ffff");
}

TEST_CASE("pg_hba.conf: each bad line its error, the others rules", "[pgwire][hba]")
{
    const auto f = parse(
        "local all all trust\n"
        "host all all 10.0.0.0/33 trust\n"
        "host all all db.example.com trust\n"
        "host all all 10.0.0.1 trust\n"
        "host all all all ident\n"
        "host all all all frobnicate\n"
        "host all all all trust clientcert=verify-full\n"
        "hots all all all trust\n"
        "host all\n"
        "host \"all all all trust\n"
        "host all all all trust\n");
    REQUIRE(f.lines.size() == 11);
    CHECK(!f.ok());
    // local: a rule that matches nothing here (no Unix-domain socket), with a note (H-R14).
    CHECK(f.lines[0].error.empty());
    CHECK(f.lines[0].note.find("local connections are not supported") != std::string::npos);
    CHECK(f.lines[1].error == "invalid CIDR mask in address \"10.0.0.0/33\"");
    CHECK(f.lines[2].error.find("host names are not supported") != std::string::npos);
    CHECK(f.lines[3].error == "invalid IP mask \"trust\": Name or service not known");
    CHECK(f.lines[4].error.find("not supported by this build") != std::string::npos);
    CHECK(f.lines[5].error == "invalid authentication method \"frobnicate\"");
    CHECK(f.lines[6].error.find("clientcert") != std::string::npos);
    CHECK(f.lines[7].error == "invalid connection type \"hots\"");
    CHECK(f.lines[8].error == "end-of-line before role specification");
    CHECK(f.lines[9].error == "end-of-line before role specification");   // the quote runs to the line's end
    CHECK(f.lines[10].error.empty());
    // A line with an error matches nothing; the rule after it does.
    const auto* r = check_hba(f, conn("10.0.0.1", "u", "d"));
    REQUIRE(r);
    CHECK(r->line == 11);
}

TEST_CASE("pg_hba.conf: includes and @files", "[pgwire][hba]")
{
    const auto f = parse(
        "include extra.conf\n"
        "include_if_exists missing.conf\n"
        "host @dbs.txt @/etc/users.txt all scram-sha-256\n"
        "include nowhere.conf\n",
        {{"/etc/m/extra.conf", "host all admin 192.168.0.0/16 trust\n"},
         {"/etc/m/dbs.txt", "app, \"sales\"\n# none\nhr\n"},
         {"/etc/users.txt", "ann bob"}});
    REQUIRE(f.lines.size() == 3);
    CHECK(f.lines[0].file == "/etc/m/extra.conf");
    CHECK(f.lines[0].line == 1);
    REQUIRE(f.lines[1].databases.size() == 3);
    CHECK(f.lines[1].databases[2].text == "hr");
    REQUIRE(f.lines[1].users.size() == 2);
    CHECK(f.lines[1].users[1].text == "bob");
    CHECK(f.lines[2].error == "could not open file \"/etc/m/nowhere.conf\": No such file or directory");

    // An include of itself: the nesting bound, not a hang.
    const auto loop = parse("include self.conf\n", {{"/etc/m/self.conf", "include self.conf\n"}});
    CHECK(!loop.ok());
    CHECK(loop.lines.back().error.find("maximum nesting depth exceeded") != std::string::npos);
}

TEST_CASE("pg_hba.conf: check_hba's first match", "[pgwire][hba]")
{
    const auto f = parse(
        "hostnossl all      all      10.1.0.0/16   reject\n"
        "hostssl   all      all      10.1.0.0/16   scram-sha-256\n"
        "host      sameuser all      10.2.0.0/16   trust\n"
        "host      samerole all      10.3.0.0/16   trust\n"
        "host      app      +staff   10.4.0.0/16   password\n"
        "host      /^tmp_   /^bot\\d  10.5.0.0/16   trust\n"
        "host      all      all      ::1/128       trust\n"
        "host      \"sameuser\" all  10.6.0.0/16   trust\n");
    REQUIRE(f.ok());
    auto line = [&](HbaConnection c) { const auto* r = check_hba(f, c); return r ? r->line : 0; };

    CHECK(line(conn("10.1.2.3", "u", "d")) == 1);
    CHECK(line(conn("10.1.2.3", "u", "d", true)) == 2);
    CHECK(line(conn("10.2.0.9", "ann", "ann")) == 3);
    CHECK(line(conn("10.2.0.9", "ann", "bob")) == 0);

    auto staff = [](std::string_view role) { return role == "staff"; };
    auto c = conn("10.3.0.1", "ann", "staff");
    CHECK(line(c) == 0);         // not a member
    c.member_of = staff;
    CHECK(line(c) == 4);         // samerole: a member of the role named as the database
    c = conn("10.4.0.1", "ann", "app");
    c.member_of = staff;
    CHECK(line(c) == 5);
    c.member_of = {};
    CHECK(line(c) == 0);

    CHECK(line(conn("10.5.0.1", "bot7", "tmp_x")) == 6);
    CHECK(line(conn("10.5.0.1", "bot", "tmp_x")) == 0);
    CHECK(line(conn("::1", "u", "d")) == 7);
    CHECK(line(conn("10.6.0.1", "u", "u")) == 0);         // quoted: the database named sameuser
    CHECK(line(conn("10.6.0.1", "u", "sameuser")) == 8);

    HbaConnection none;   // an unknown peer: only `all` addresses match
    none.user = "u";
    none.database = "d";
    CHECK(check_hba(f, none) == nullptr);
}

TEST_CASE("pg_hba.conf: a file that can not be read", "[pgwire][hba]")
{
    const auto f = read_hba("/nonexistent/pg_hba.conf");
    REQUIRE(f.lines.size() == 1);
    CHECK(f.lines[0].error == "could not open file \"/nonexistent/pg_hba.conf\": No such file or directory");
}

// H-R14 (docs/pg-gaps-cluster-review.md): PostgreSQL's tokenizer and checks,
// where the reading before differed from PostgreSQL 19's.
TEST_CASE("pg_hba.conf: PostgreSQL's tokens", "[pgwire][hba]")
{
    const auto f = parse(
        "host al\"l\" a,,b 127.1/32 trust\n"       // a quote not at the start: a keyword; empty tokens skipped
        "host \"/^x\" +,\"+r\" ::1/128 tru\\\n"   // a quoted regex: still one; a continuation joins without a blank
        "st\n"
        ", host all all 10.0.0.0/8 reject\n"           // commas before a token skipped
        "@types all all 10.0.0.0/8 reject\n"           // @file in any field
        "host all all 10.0.0.0/8 trust \\",
        {{"/etc/m/types", "host,hostssl"}});
    REQUIRE(f.lines.size() == 5);
    REQUIRE(f.lines[0].error.empty());
    CHECK(f.lines[0].databases[0].text == "all");
    CHECK(!f.lines[0].databases[0].quoted);
    REQUIRE(f.lines[0].users.size() == 2);
    CHECK(f.lines[0].address == "127.0.0.1");
    REQUIRE(f.lines[1].error.empty());
    CHECK(f.lines[1].method == "trust");
    CHECK(f.lines[1].databases[0].quoted);
    CHECK(f.lines[2].error.empty());
    CHECK(f.lines[3].error == "multiple values specified for connection type");
    CHECK(f.lines[4].error.empty());   // a '\\' at the file's end: dropped

    auto line = [&](HbaConnection c) { const auto* r = check_hba(f, c); return r ? r->line : 0; };
    CHECK(line(conn("127.0.0.1", "a", "anything")) == 1);   // al"l" is all
    // "/^x" quoted: a pattern still (PostgreSQL's); "+" alone: no role.
    CHECK(line(conn("::1", "+", "xyz")) == 0);
    auto c = conn("::1", "u", "xyz");
    c.member_of = [](std::string_view r) { return r == "r"; };
    CHECK(line(c) == 0);   // "+r" quoted: the role named +r
    c.user = "+r";
    CHECK(line(c) == 2);
    c.database = "/^x";
    CHECK(line(c) == 0);
}

TEST_CASE("pg_hba.conf: PostgreSQL's checks before msqld's refusals", "[pgwire][hba]")
{
    const auto f = parse(
        "host all all db.example.com/24 trust\n"
        "host all all db.example.com trust x=1\n"
        "host all all 10.0.0.1/32 trust clientcert=verify-full\n"
        "host all all 10.0.0.1/32 ldap\n"
        "host all all 10.0.0.1/32 peer\n"
        "hostssl all all 10.0.0.1/32 scram-sha-256 clientcert=verify-ca\n"
        "hostgssenc all all all trust\n"
        "local all all peer\n");
    REQUIRE(f.lines.size() == 8);
    CHECK(f.lines[0].error == "specifying both host name and CIDR mask is invalid: \"db.example.com/24\"");
    CHECK(f.lines[1].error == "unrecognized authentication option name: \"x\"");
    CHECK(f.lines[2].error == "clientcert can only be configured for \"hostssl\" rows");
    CHECK(f.lines[3].error.find("requires argument \"ldapbasedn\"") != std::string::npos);
    CHECK(f.lines[4].error == "peer authentication is only supported on local sockets");
    CHECK(f.lines[5].error == "clientcert is not supported: msqld does not verify client certificates");
    // Lines that can not match here are kept: a file of PostgreSQL's loads.
    CHECK(f.lines[6].error.empty());
    CHECK(f.lines[7].error.empty());
    HbaConnection any = conn("10.0.0.1", "u", "d");
    const auto g = parse("hostgssenc all all all trust\nlocal all all trust\n");
    CHECK(g.ok());
    CHECK(check_hba(g, any) == nullptr);
}

TEST_CASE("pg_hba.conf: hostssl without TLS: a rule with a note", "[pgwire][hba]")
{
    HbaOptions o;
    o.ssl = false;
    const auto f = parse_hba("/etc/m/pg_hba.conf", "hostssl all all all trust\n",
                             [](const std::string&) -> std::optional<std::string> { return std::nullopt; }, o);
    REQUIRE(f.lines.size() == 1);
    CHECK(f.ok());
    CHECK(f.lines[0].note == "hostssl record cannot match because SSL is disabled");
    CHECK(check_hba(f, conn("10.0.0.1", "u", "d")) == nullptr);
}
