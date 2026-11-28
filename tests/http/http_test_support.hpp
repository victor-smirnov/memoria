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

// The HTTP tests' harness. Each test is a function run on reactor CPU 0 of
// its own process (`http_tests NAME`, one CTest test per name), with the
// number of reactor threads it asks for. CHECK records a failure and goes
// on; REQUIRE_OK stops the process. Certificates are made when the process
// starts, in a temporary directory that is removed at exit: no private key
// is committed.

#include <memoria/http/tls.hpp>

#include <memoria/core/error.hpp>
#include <memoria/fibers/fiber.hpp>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <string_view>

namespace memoria::http::tests {

struct TestCase {
    const char* name;
    void (*fn)();
    int threads;
};

bool register_test(const char* name, void (*fn)(), int threads);

int& failures();
void fail_now();     // flushes and exits with 1

void check(bool condition, std::string_view what, const char* file, int line);

// A check on time. It fails only when MEMORIA_SPIKE_STRICT_TIMING=1 (as the
// spikes do); otherwise a miss is printed as "warn", because a loaded machine
// delays threads without anything in the code being wrong.
void timing_check(bool condition, std::string_view what, const char* file, int line);

void note(std::string_view text);

template <typename T>
T require_ok(Expected<T>&& result, std::string_view what, const char* file, int line)
{
    if (!result) {
        std::printf("FAIL %s:%d %.*s: %s\n", file, line, static_cast<int>(what.size()), what.data(),
                    describe(result.error()).c_str());
        fail_now();
    }
    if constexpr (!std::is_void_v<T>) {
        return std::move(*result);
    }
}

// The certificates of the tests, made at start.
struct TestPki {
    std::string dir;
    std::string ca_file;            // trusts `localhost`, `a_test`, `b_test`
    std::string other_ca_file;      // trusts none of them
    TlsCertificate localhost;       // DNS:localhost, IP:127.0.0.1
    TlsCertificate a_test;          // DNS:a.test
    TlsCertificate b_test;          // DNS:b.test
    TlsCertificate mismatched;      // localhost's chain with a_test's key
};

const TestPki& pki();
// In a new temporary directory, or in `dir` (made if missing; the HRPC tests'
// server makes them there for its client).
Expected<void> make_pki(const std::string& dir = {});
void remove_pki() noexcept;

// TLS contexts over pki(): a server for localhost (ALPN h2 and http/1.1, or
// http/1.1 only), a client that trusts the test CA (ALPN http/1.1, or h2).
std::shared_ptr<TlsContext> server_tls();
std::shared_ptr<TlsContext> server_tls_h1();
std::shared_ptr<TlsContext> client_tls();
std::shared_ptr<TlsContext> client_tls_h2();

// A fiber that sleeps 1 ms in a loop and records how late it wakes.
class Watchdog {
    std::chrono::steady_clock::duration max_late_{};
    uint64_t ticks_{};
    bool stop_{false};
    fibers::fiber fiber_;
public:
    Watchdog();
    ~Watchdog();
    void stop();
    std::chrono::microseconds max_late() const {
        return std::chrono::duration_cast<std::chrono::microseconds>(max_late_);
    }
    uint64_t ticks() const {return ticks_;}
};

bool contains(std::string_view text, std::string_view part);

}

#define HTTP_TEST_THREADS(name, threads)                                                          \
    static void name();                                                                           \
    [[maybe_unused]] static const bool name##_registered =                                        \
        ::memoria::http::tests::register_test(#name, name, threads);                              \
    static void name()

#define HTTP_TEST(name) HTTP_TEST_THREADS(name, 1)

#define CHECK(cond, what) ::memoria::http::tests::check(static_cast<bool>(cond), what, __FILE__, __LINE__)
#define TIMING_CHECK(cond, what) ::memoria::http::tests::timing_check(static_cast<bool>(cond), what, __FILE__, __LINE__)
#define REQUIRE_OK(expr) ::memoria::http::tests::require_ok((expr), #expr, __FILE__, __LINE__)
