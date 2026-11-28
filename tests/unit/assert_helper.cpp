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

// memoria_assert_helper <mode>: fails a MEMORIA_ASSERT, for the death tests of
// assertion_scope_test.cpp, which run it as a child process.
//
//   plain        the assert outside any scope: prints the failure, terminates
//   after-scope  enters and leaves an AssertionScope first, then the same
//   terminate    memoria::terminate() outside any scope
//   scoped       the assert inside a scope: catches AssertionFailure, prints
//                "caught: <what>" and exits 0

#include <memoria/core/tools/assert.hpp>

#include <cstdio>
#include <string_view>

namespace {

int fail_assert(int a, int b) {
    MEMORIA_ASSERT(a, ==, b);
    return a;
}

}

int main(int argc, char** argv) {
    std::string_view mode = argc > 1 ? argv[1] : "";
    if (mode == "plain") {
        fail_assert(1, 2);
        return 0;
    }
    if (mode == "after-scope") {
        {
            memoria::AssertionScope scope;
        }
        fail_assert(3, 4);
        return 0;
    }
    if (mode == "terminate") {
        memoria::terminate("helper terminate");
    }
    if (mode == "scoped") {
        memoria::AssertionScope scope;
        try {
            fail_assert(5, 6);
        }
        catch (const memoria::AssertionFailure& e) {
            std::printf("caught: %s\n", e.what());
            return 0;
        }
        return 1;
    }
    std::fprintf(stderr, "usage: memoria_assert_helper plain|after-scope|terminate|scoped\n");
    return 2;
}
