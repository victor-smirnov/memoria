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

// UID64, UID256 and IPv4 texts, read by core/lib/uid_parse.cpp and by the parser
// peg_gen_cpp generates from runtimes/reactor/grammars/ip_address.peg, against
// the corpus data/uid_ipv4_text.tsv (see its header).

#include <memoria/core/tools/uid_64.hpp>
#include <memoria/core/tools/uid_256.hpp>
#include <memoria/reactor/socket.hpp>

#include <catch2/catch_test_macros.hpp>

#include <cstdio>
#include <fstream>
#include <sstream>
#include <string>

using namespace memoria;

namespace {

std::string unescape(const std::string& s) {
    std::string o;
    for (size_t i = 0; i < s.size(); i++) {
        if (s[i] == '\\' && i + 1 < s.size()) {
            char c = s[++i];
            o += c == 't' ? '\t' : c == 'n' ? '\n' : c == 'r' ? '\r' : c == 'v' ? '\v' : c == 'f' ? '\f' : c;
        }
        else o += s[i];
    }
    return o;
}

std::string uid64_result(const UID64& u) {
    std::ostringstream ss;
    ss << u.to_u8() << " v=" << u.value() << " m=" << u.metadata();
    return ss.str();
}

std::string uid256_result(const UID256& u) {
    std::string s = u.to_u8().to_std_string();
    char buf[24];
    for (size_t c = 0; c < UID256::NUM_ATOMS; c++) {
        std::snprintf(buf, sizeof buf, " %016llx", (unsigned long long)u.atom(c));
        s += buf;
    }
    return s;
}

std::string read(const std::string& kind, const std::string& in) {
    try {
        if (kind == "U64") { auto u = UID64::parse(U8StringView(in)); return u ? uid64_result(*u) : "ERROR"; }
        if (kind == "U256") { auto u = UID256::parse(U8StringView(in)); return u ? uid256_result(*u) : "ERROR"; }
        if (kind == "U64S") { std::istringstream ss(in); UID64 u; if (!(ss >> u)) return "ERROR"; return uid64_result(u); }
        if (kind == "U256S") { std::istringstream ss(in); UID256 u; if (!(ss >> u)) return "ERROR"; return uid256_result(u); }
        if (kind == "IP4") { auto a = reactor::parse_ipv4(U8StringView(in)); return a ? a->to_string() : "ERROR"; }
        return "UNKNOWN KIND";
    }
    catch (...) {
        return "ERROR";
    }
}

}

TEST_CASE("UID64, UID256 and IPv4 texts read as the corpus says", "[uid][ipv4][writ]")
{
    std::ifstream data(MEMORIA_UNIT_DATA_DIR "/uid_ipv4_text.tsv");
    REQUIRE(data.good());

    size_t rows = 0, accepted = 0;
    std::string line;
    while (std::getline(data, line)) {
        if (line.empty() || line[0] == '#') continue;
        size_t t1 = line.find('\t'), t2 = line.find('\t', t1 + 1), t3 = line.find('\t', t2 + 1);
        std::string kind = line.substr(0, t1);
        std::string input = line.substr(t1 + 1, t2 - t1 - 1);
        std::string expected = line.substr(t2 + 1, t3 == std::string::npos ? std::string::npos : t3 - t2 - 1);
        INFO(kind << " " << input);
        CHECK(read(kind, unescape(input)) == expected);
        rows++;
        accepted += expected != "ERROR";
    }
    // The corpus covers each kind on both sides.
    CHECK(rows == 4017);
    CHECK(accepted == 649);
}

// M-R20: a UID's text reads back as the UID, and a field that does not fit is
// an error, not truncated.
TEST_CASE("M-R20: UID texts round-trip and refuse fields that do not fit", "[uid][memoria-review]")
{
    for (UID64 u: {UID64{}, UID64(1, 0), UID64(1, 15), UID64((uint64_t{1} << 60) - 1, 7)}) {
        auto back = UID64::parse(u.to_u8());
        REQUIRE(back);
        CHECK(back->value() == u.value());
        CHECK(back->metadata() == u.metadata());
    }
    for (const char* bad: {"{1152921504606846976}", "{1|16}", "{1|42}", "{0|5}"}) {
        INFO(bad);
        CHECK_FALSE(UID64::parse(U8StringView(bad)));
    }
    for (UID256 u: {UID256{}, UID256::make_type2(255, 9), UID256::make_type3(65535, 9)}) {
        auto back = UID256::parse(u.to_u8());
        REQUIRE(back);
        CHECK(*back == u);
    }
    for (const char* bad: {"{2|ab|256|1}", "{3|ab|65536|1}", "{0|ab}"}) {
        INFO(bad);
        CHECK_FALSE(UID256::parse(U8StringView(bad)));
    }
}
