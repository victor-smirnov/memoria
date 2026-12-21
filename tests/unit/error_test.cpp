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

// memoria::Error, Expected and the transition adapters (docs/error-model.md).

#include <memoria/core/error.hpp>

#include <logos/writ/config.hpp>

#include "expected_checks.hpp"

#include <catch2/catch_test_macros.hpp>

#include <sys/wait.h>
#include <unistd.h>

#include <csignal>
#include <cstdio>
#include <string>

using namespace memoria;
using memoria::tests::require_ok;

namespace {

constexpr unsigned PARSE_DIGIT_ERROR_LINE = __LINE__ + 4;

Expected<int> parse_digit(char c) {
    if (c < '0' || c > '9') {
        return make_error(ErrorCode::PARSE_ERROR, "'{}' is not a digit", c);
    }
    return c - '0';
}

Expected<int> parse_number(std::string_view text) {
    int value = 0;
    for (char c: text) {
        MEMORIA_TRY_CONTEXT(int digit, parse_digit(c), "while parsing \"{}\"", text);
        value = value * 10 + digit;
    }
    return value;
}

Expected<void> check_number(std::string_view text) {
    MEMORIA_TRY_VOID_CONTEXT(parse_number(text), "while checking");
    return {};
}

Expected<int> twice(std::string_view text) {
    LOGOS_TRY(int v, parse_number(text));
    return v * 2;
}

Expected<int> writ_failure() {
    return std::unexpected(logos::err(logos::writ::ErrCode::bad_image));
}

}

TEST_CASE("an error carries its code, message and source location", "[error]")
{
    auto r = parse_digit('x');
    REQUIRE(!r);
    const Error& e = r.error();
    REQUIRE(e.is_heap());
    CHECK(e.message() == "'x' is not a digit");
    CHECK(error_code(e) == ErrorCode::PARSE_ERROR);
    CHECK(error_category(e) == ErrorCategory::INVALID_ARGUMENT);
    CHECK(category_of(ErrorCode::END_OF_FILE) == ErrorCategory::IO);
    CHECK(category_of(ErrorCode::CLOSED) == ErrorCategory::CONFLICT);
    CHECK(to_string(ErrorCode::CLOSED) == "CLOSED");
    CHECK(category_of(ErrorCode::TLS) == ErrorCategory::IO);
    CHECK(to_string(ErrorCode::TLS) == "TLS");

    const ErrorInfo* info = error_info(e);
    REQUIRE(info != nullptr);
    CHECK(std::string_view(info->location().file_name()).ends_with("error_test.cpp"));
    CHECK(info->location().line() == PARSE_DIGIT_ERROR_LINE);
    CHECK(info->cause().empty());
    CHECK(error_cause(e) == nullptr);
#ifndef NDEBUG
    CHECK(!info->stacktrace().empty());
#else
    CHECK(info->stacktrace().empty());
#endif
}

TEST_CASE("Error is one word and moves", "[error]")
{
    static_assert(sizeof(Error) == 8);
    static_assert(!std::is_copy_constructible_v<Error>);
    static_assert(std::is_nothrow_move_constructible_v<Error>);

    Error e = make_error(ErrorCode::NOT_FOUND, "no container {}", 7);
    CHECK(error_code(e) == ErrorCode::NOT_FOUND);
    Error moved = std::move(e);
    CHECK(e.empty());
    CHECK(to_string(moved) == "no container 7");
}

TEST_CASE("the values pass through LOGOS_TRY and MEMORIA_TRY_CONTEXT", "[error]")
{
    CHECK(require_ok(parse_number("123")) == 123);
    CHECK(require_ok(twice("21")) == 42);
    REQUIRE_OK(check_number("7"));
}

TEST_CASE("MEMORIA_TRY_CONTEXT chains the error and keeps its code", "[error]")
{
    auto r = check_number("12x");
    REQUIRE(!r);
    CHECK(error_code(r.error()) == ErrorCode::PARSE_ERROR);
    CHECK(to_string(r.error()) == "while checking: while parsing \"12x\": 'x' is not a digit");

    const Error* c1 = error_cause(r.error());
    REQUIRE(c1);
    const Error* c2 = error_cause(*c1);
    REQUIRE(c2);
    CHECK(error_cause(*c2) == nullptr);
    CHECK(&root_cause(r.error()) == c2);
    CHECK(c2->message() == "'x' is not a digit");

    std::string d = describe(r.error());
    CHECK(d.find("PARSE_ERROR: while checking") == 0);
    CHECK(d.find("caused by PARSE_ERROR: 'x' is not a digit") != std::string::npos);
    CHECK(d.find(fmt::format("error_test.cpp:{}", PARSE_DIGIT_ERROR_LINE)) != std::string::npos);

    REQUIRE_ERROR(check_number("x"), ErrorCode::PARSE_ERROR);
    CHECK(!has_error_code(r.error(), ErrorCode::IO));
}

TEST_CASE("caused_by() sets the cause of a new error", "[error]")
{
    Error io = make_error(ErrorCode::END_OF_FILE, "read past end of file");
    Error block = make_error(ErrorCode::CORRUPT_DATA, "block {} is corrupt", 42).caused_by(std::move(io));
    Expected<int> r = make_error(ErrorCode::IO, "snapshot open failed").caused_by(std::move(block));

    REQUIRE(!r);
    CHECK(to_string(r.error()) == "snapshot open failed: block 42 is corrupt: read past end of file");
    CHECK(error_code(r.error()) == ErrorCode::IO);
    CHECK(has_error_code(r.error(), ErrorCode::CORRUPT_DATA));
    CHECK(error_code(root_cause(r.error())) == ErrorCode::END_OF_FILE);
}

TEST_CASE("a Writ/C++ scalar error passes through unchanged", "[error]")
{
    auto r = writ_failure();
    REQUIRE(!r);
    CHECK(r.error().is_scalar());
    CHECK(r.error().code() == static_cast<uint64_t>(logos::writ::ErrCode::bad_image));
    CHECK(error_category(r.error()) == ErrorCategory::CORRUPT_DATA);
    CHECK(to_string(r.error()) == "writ::bad_image");

    auto wrapped = [&]() -> Expected<int> {
        MEMORIA_TRY_CONTEXT(int v, writ_failure(), "while loading metadata");
        return v;
    }();
    REQUIRE(!wrapped);
    CHECK(to_string(wrapped.error()) == "while loading metadata: writ::bad_image");
    CHECK(error_category(wrapped.error()) == ErrorCategory::CORRUPT_DATA);
    CHECK(error_cause(wrapped.error())->is_scalar());

    Error unknown = logos::Err::from_code(0x77);
    CHECK(error_code(unknown) == ErrorCode::INTERNAL);
    CHECK(to_string(unknown) == "error code 0x77");
}

TEST_CASE("an Error formats with fmt", "[error]")
{
    Error e = make_error(ErrorCode::CONFLICT, "writer already active");
    CHECK(fmt::format("[{}]", e) == "[writer already active]");
    CHECK(to_string(ErrorCode::OUT_OF_SPACE) == "OUT_OF_SPACE");
    CHECK(to_string(ErrorCategory::UNSUPPORTED) == "UNSUPPORTED");
    CHECK(Catch::StringMaker<logos::Err>::convert(e) == "writer already active");
}

TEST_CASE("panic() and value_or_terminate() terminate with the message", "[error]")
{
    auto run = [](auto&& fn) {
        int fds[2];
        REQUIRE(::pipe(fds) == 0);
        std::fflush(stdout);
        pid_t pid = ::fork();
        REQUIRE(pid >= 0);
        if (pid == 0) {
            ::dup2(fds[1], STDOUT_FILENO);
            ::dup2(fds[1], STDERR_FILENO);
            ::close(fds[0]);
            fn();
            ::_exit(0);
        }
        ::close(fds[1]);
        std::string out;
        char buf[512];
        ssize_t n;
        while ((n = ::read(fds[0], buf, sizeof buf)) > 0) out.append(buf, n);
        ::close(fds[0]);
        int status = 0;
        ::waitpid(pid, &status, 0);
        CHECK(WIFSIGNALED(status));
        CHECK(WTERMSIG(status) == SIGABRT);
        return out;
    };

    std::string p = run([] { panic("broken invariant {}", 17); });
    CHECK(p.find("PANIC: broken invariant 17 at") != std::string::npos);
    CHECK(p.find("error_test.cpp") != std::string::npos);

    std::string v = run([] { (void)value_or_terminate(parse_number("4w")); });
    CHECK(v.find("PARSE_ERROR: 'w' is not a digit") != std::string::npos);

    CHECK(value_or_terminate(parse_number("44")) == 44);
}
