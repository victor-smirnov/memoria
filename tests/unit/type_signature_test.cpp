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

// ADR 0062 R11g: container type declarations through Writ/C++. The expected
// values (data/type_signature_hermes.tsv: declaration, to_cxx_string, type hash)
// are Hermes's at the C++ floor, for every declaration a full tests-rr run parses.

#include <memoria/core/reflection/reflection.hpp>
#include <memoria/core/reflection/type_signature.hpp>

#include "expected_checks.hpp"

#include <catch2/catch_test_macros.hpp>

#include <fstream>
#include <sstream>
#include <string>
#include <vector>

using namespace memoria;
using memoria::tests::require_ok;

namespace {

struct Row { std::string decl, cxx, hash; };

std::vector<Row> hermes_rows() {
    std::ifstream in(MEMORIA_UNIT_DATA_DIR "/type_signature_hermes.tsv");
    std::vector<Row> rows;
    std::string line;
    while (std::getline(in, line)) {
        auto a = line.find('\t'), b = line.find('\t', a + 1);
        rows.push_back({line.substr(0, a), line.substr(a + 1, b - a - 1), line.substr(b + 1)});
    }
    return rows;
}

std::string str(const UID256& uid) { std::ostringstream ss; ss << uid; return ss.str(); }

}

TEST_CASE("type declarations normalize and hash as Hermes did", "[type_signature]") {
    auto rows = hermes_rows();
    REQUIRE(rows.size() == 61);
    for (const Row& r: rows) {
        INFO(r.decl);
        CHECK(require_ok(normalize_type_declaration(r.decl)).to_std_string() == r.cxx);
        CHECK(require_ok(TypeSignature::make_normalized(r.decl)).name().to_std_string() == r.cxx);
        CHECK(str(require_ok(compute_full_type_hash(r.decl))) == r.hash);
        CHECK(str(compute_full_type_hash_normalized(r.cxx)) == r.hash);
    }
}

TEST_CASE("a text that is no declaration is refused", "[type_signature]") {
    CHECK_ERROR(normalize_type_declaration("Map<"), ErrorCode::PARSE_ERROR);
    CHECK_ERROR(TypeSignature::make_normalized("memoria::Map<memoria::BigInt,>"), ErrorCode::PARSE_ERROR);
    CHECK_ERROR(compute_full_type_hash("memoria::Dyn<256_u8>"), ErrorCode::PARSE_ERROR);
}
