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

// The recoverable failures of core functions are Expected values
// (docs/error-model.md, layer 1).

#include <unistd.h>
#include <memoria/core/tools/uid_256.hpp>
#include <memoria/core/tools/uid_64.hpp>
#include <memoria/core/tools/stream.hpp>
#include <memoria/core/tools/writ_message.hpp>
#include <memoria/core/strings/strings.hpp>
#include <memoria/core/regexp/icu_regexp.hpp>
#include <memoria/core/reflection/reflection.hpp>

#include "expected_checks.hpp"

#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <sstream>
#include <string>

using namespace memoria;
using memoria::tests::require_ok;

TEST_CASE("UID texts that do not parse are PARSE_ERROR", "[core_errors][uid]")
{
    CHECK_ERROR(UID256::parse("not a uid"), ErrorCode::PARSE_ERROR);
    CHECK_ERROR(UID64::parse("{x}"), ErrorCode::PARSE_ERROR);

    // A payload longer than the type holds was a terminating bounds check
    // deeper down; parse() refuses it.
    std::string long_payload = "{1|" + std::string(80, 'a') + "}";
    CHECK_ERROR(UID256::parse(U8StringView(long_payload)), ErrorCode::PARSE_ERROR);

    UID256 uid = UID256::make_random();
    CHECK(require_ok(UID256::parse(uid.to_u8())) == uid);

    // The stream form fails the stream instead of throwing.
    std::istringstream bad("{garbage");
    UID256 u;
    CHECK_FALSE(static_cast<bool>(bad >> u));
    std::istringstream good(uid.to_u8().to_std_string());
    CHECK(static_cast<bool>(good >> u));
    CHECK(u == uid);
}

TEST_CASE("number and boolean texts", "[core_errors][strings]")
{
    CHECK(require_ok(ConvertToLongLong("12K")) == 12 * 1024);
    CHECK(require_ok(ConvertToULongInt("3m")) == 3000000ul);
    CHECK(require_ok(ConvertToDouble("2.5")) == 2.5);
    CHECK(require_ok(ConvertToBool("yes")));
    CHECK_ERROR(ConvertToLongInt("12Q"), ErrorCode::PARSE_ERROR);
    CHECK_ERROR(ConvertToDouble("2.5x"), ErrorCode::PARSE_ERROR);
    CHECK_ERROR(ConvertToBool("maybe"), ErrorCode::PARSE_ERROR);
}

TEST_CASE("a regular expression that does not compile is PARSE_ERROR", "[core_errors][regexp]")
{
    CHECK_ERROR(ICURegexPattern::compile(u"(unclosed"), ErrorCode::PARSE_ERROR);
    auto pattern = require_ok(ICURegexPattern::compile(u"[0-9]+"));
    CHECK(pattern.matcher(u"123").matches());
}

TEST_CASE("an unregistered type is NOT_FOUND", "[core_errors][reflection]")
{
    CHECK_ERROR(get_type_reflection(UID256::make_random()), ErrorCode::NOT_FOUND);
}

TEST_CASE("file streams keep their first failure", "[core_errors][stream]")
{
    CHECK_ERROR(FileInputStreamHandler::create("/nonexistent/dir/file.bin"), ErrorCode::IO);
    CHECK_ERROR(FileOutputStreamHandler::create("/nonexistent/dir/file.bin"), ErrorCode::IO);

    auto path = std::filesystem::temp_directory_path() / (std::string("memoria-core-errors-stream-") + std::to_string(::getpid()) + ".bin");
    {
        auto out = require_ok(FileOutputStreamHandler::create(path.c_str()));
        *out << int64_t{42} << int32_t{7};
        out->close();
        REQUIRE_OK(out->take_status());
    }
    {
        auto in = require_ok(FileInputStreamHandler::create(path.c_str()));
        int64_t a{};
        int32_t b{};
        *in >> a >> b;
        REQUIRE_OK(in->take_status());
        CHECK(a == 42);
        CHECK(b == 7);

        // Past the end: the read gives zero and the stream remembers why.
        int64_t c = 5;
        *in >> c;
        CHECK(c == 0);
        CHECK(in->failed());
        int32_t d = 5;
        *in >> d;
        CHECK(d == 0);
        CHECK_ERROR(in->take_status(), ErrorCode::END_OF_FILE);
        CHECK_FALSE(in->failed());
    }
    std::filesystem::remove(path);
}

TEST_CASE("a file stream's buffered tail that cannot be written fails its close", "[core_errors][stream]")
{
    // /dev/full takes the open and refuses every write (ENOSPC): the bytes
    // sit in the buffer until close (review Q-R15: close ignored the failure).
    if (!std::filesystem::exists("/dev/full")) SKIP("no /dev/full");
    auto out = require_ok(FileOutputStreamHandler::create("/dev/full"));
    *out << int64_t{42};
    REQUIRE_FALSE(out->failed());
    out->close();
    CHECK_ERROR(out->take_status(), ErrorCode::IO);
}

TEST_CASE("WritMessage reports missing and mistyped fields", "[core_errors][writ]")
{
    auto msg = require_ok(WritMessage::parse(R"({"code": "run", "n": 3})"));
    CHECK(require_ok(msg.str("code")) == "run");
    CHECK(require_ok(msg.i64("n")) == 3);
    CHECK_ERROR(msg.str("missing"), ErrorCode::NOT_FOUND);
    CHECK_ERROR(msg.i64("code"), ErrorCode::INVALID_ARGUMENT);
    CHECK_ERROR(WritMessage::parse("{ unbalanced"), ErrorCode::INVALID_ARGUMENT);
}
