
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


#include <memoria/hrpc/hrpc.hpp>

#include <memoria/memoria_core.hpp>

#include "hrpc_tests_common.hpp"
#include "hrpc_test_transport.hpp"

#include <memoria/reactor/hrpc/hrpc.hpp>

#include <memoria/reactor/reactor.hpp>
#include <memoria/reactor/application.hpp>


#include <catch2/catch_session.hpp>

#include <cstdio>
#include <cstdlib>
#include <string>
#include <string_view>
#include <vector>

// The client of the HRPC tests: runs the Catch2 tests over a session to
// reactor_hrpc_tests_server, over the transport of --transport
// (hrpc_test_transport.hpp).

using namespace memoria;
using namespace memoria::reactor;


int main(int argc, char** argv, char** envp)
{
    InitMemoriaCoreExplicit();

    if (auto parsed = parse_test_transport(argc, argv); !parsed) {
        std::fprintf(stderr, "%s\n", to_string(parsed.error()).c_str());
        return 2;
    }
    if (auto init = init_test_transport(false); !init) {
        std::fprintf(stderr, "%s\n", describe(init.error()).c_str());
        return 1;
    }

    return Application::run(
        argc, argv,
        [&]() -> int
    {
        ShutdownOnScopeExit hh;

        int result;

        in_fiber([&]{
            println("HRPC Client running Catch2 tests over {} on port {}", test_transport().name, test_transport().port);

            auto endpoints = memoria::hrpc::st::EndpointRepository::make();

            auto session = value_or_terminate(open_test_session(endpoints, test_transport().port));

            set_session(session);
            auto dtr = MakeOnScopeExit([]{
                set_session(SessionPtr{});
            });

            fibers::fiber ff_conn_h([=]() -> Expected<void> {
                LOGOS_TRY_VOID(session->handle_messages());
                println("Client connection is done");
                return {};
            });

            // MEMORIA_HRPC_CATCH_ARGS: Catch's options and test specs,
            // separated by spaces (a debugging aid: "-d yes [quic]").
            std::vector<std::string> catch_args{"test"};
            if (const char* extra = std::getenv("MEMORIA_HRPC_CATCH_ARGS")) {
                std::string_view rest(extra);
                while (!rest.empty()) {
                    auto space = rest.find(' ');
                    auto word = rest.substr(0, space);
                    if (!word.empty()) {
                        catch_args.emplace_back(word);
                    }
                    rest = space == std::string_view::npos ? std::string_view{} : rest.substr(space + 1);
                }
            }
            std::vector<const char*> catch_argv;
            for (auto& a: catch_args) {
                catch_argv.push_back(a.c_str());
            }
            catch_argv.push_back(nullptr);
            result = Catch::Session().run(static_cast<int>(catch_args.size()), catch_argv.data());

            value_or_terminate(session->close());
            println("Session has been closed");
            if (auto done = ff_conn_h.join(); !done) {
                println("Client session failed: {}", done.error());
                result = 1;
            }

            println("Client is done");
        }).join().get();   // a fiber of void: its join() has no error to give

        return result;
    });
}
