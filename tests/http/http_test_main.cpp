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

//   http_tests --list     the test names
//   http_tests NAME       runs one test; exit status 0 if it passed

#include "http_test_support.hpp"

#include <memoria/reactor/application.hpp>
#include <memoria/reactor/reactor.hpp>

#include <cstring>
#include <string>
#include <vector>

using namespace memoria;
using namespace memoria::http;
using namespace memoria::http::tests;

namespace memoria::http::tests {
std::vector<TestCase>& registry();
}

int main(int argc, char** argv)
{
    if (argc == 2 && std::strcmp(argv[1], "--list") == 0) {
        for (auto& t: registry()) {
            std::printf("%s\n", t.name);
        }
        return 0;
    }
    if (argc != 2) {
        std::fprintf(stderr, "usage: http_tests --list | http_tests NAME\n");
        return 2;
    }

    const TestCase* test = nullptr;
    for (auto& t: registry()) {
        if (std::strcmp(t.name, argv[1]) == 0) {
            test = &t;
        }
    }
    if (!test) {
        std::fprintf(stderr, "http_tests: no test named %s\n", argv[1]);
        return 2;
    }

    // Before anything else uses OpenSSL, and before the reactors start.
    if (auto r = init_tls(TlsInitOptions{.count_allocations = true}); !r) {
        std::printf("FAIL init_tls: %s\n", to_string(r.error()).c_str());
        return 1;
    }
    if (auto r = make_pki(); !r) {
        std::printf("FAIL test certificates: %s\n", describe(r.error()).c_str());
        remove_pki();
        return 1;
    }

    std::string threads = std::to_string(test->threads);
    std::vector<char*> args{argv[0], const_cast<char*>("--threads"), threads.data(), nullptr};
    int status = reactor::Application::run(static_cast<int>(args.size() - 1), args.data(), [test] {
        reactor::ShutdownOnScopeExit shutdown;
        test->fn();
        return failures() == 0 ? 0 : 1;
    });

    remove_pki();
    std::printf("%s %s\n", status == 0 ? "PASSED" : "FAILED", test->name);
    return status;
}
