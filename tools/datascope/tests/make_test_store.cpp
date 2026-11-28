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

// datascope_make_test_store <kind> <path>: builds the store fixture of
// tests/unit/fixtures/store_fixture.hpp, for the datascope CTest sessions.

#include "store_fixture.hpp"

#include <exception>
#include <iostream>
#include <string_view>

int main(int argc, char** argv) {
    using namespace memoria::fixture;
    if (argc != 3) {
        std::cerr << "usage: datascope_make_test_store swmr-cow|swmr-cowlite|lmdb|memory <path>\n";
        return 2;
    }
    std::string_view name = argv[1];
    for (auto k: all_kinds()) {
        if (name != kind_name(k)) continue;
        try {
            build(k, argv[2]);
            return 0;
        }
        catch (const std::exception& e) {
            std::cerr << "datascope_make_test_store: " << e.what() << '\n';
            return 1;
        }
    }
    std::cerr << "datascope_make_test_store: unknown kind " << name << '\n';
    return 2;
}
