// Copyright 2023 Victor Smirnov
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

#include <memoria/reactor/application.hpp>
#include <memoria/tests/runner/process.hpp>
#include <memoria/core/strings/format.hpp>

#include <memoria/core/strings/u8_string_view.hpp>

#include <memory>

using namespace memoria;

int main(int argc, char** argv)
{
    return reactor::Application::run(argc, argv, []() -> int {
        reactor::ShutdownOnScopeExit shutdown;

        std::vector<U8String> args;

        auto proc = std::make_shared<memoria::tests::Process>("/usr/bin/ls", args);

        proc->set_output_handler([](auto str, bool){
            println("out: {}", str);
        });

        proc->run();

        return 0;
    });
}
