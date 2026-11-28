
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


#include <memoria/core/tools/time.hpp>

#include <memoria/hrpc/hrpc.hpp>
#include <memoria/hrpc/hrpc_async.hpp>

#include <memoria/hrpc/hrpc.hpp>

#include <memoria/memoria_core.hpp>

#include "hrpc_tests_common.hpp"
#include "hrpc_test_transport.hpp"

#include <memoria/reactor/hrpc/hrpc.hpp>

#include <memoria/reactor/reactor.hpp>
#include <memoria/reactor/application.hpp>

#include <cstdio>

// The server of the HRPC tests: serves one session over the transport of
// --transport (hrpc_test_transport.hpp), then exits.

using namespace memoria;
using namespace memoria::reactor;

int main(int argc, char** argv, char** envp) {
    InitMemoriaCoreExplicit();

    if (auto parsed = parse_test_transport(argc, argv); !parsed) {
        std::fprintf(stderr, "%s\n", to_string(parsed.error()).c_str());
        return 2;
    }
    if (auto init = init_test_transport(true); !init) {
        std::fprintf(stderr, "%s\n", describe(init.error()).c_str());
        finish_test_transport(true);
        return 1;
    }

    int status = Application::run(
        argc, argv,
        [&]() -> int
    {
        ShutdownOnScopeExit hh;

        int result;

        in_fiber([&]{
            println("HRPC Server over {} on port {}", test_transport().name, test_transport().port);

            auto endpoints = memoria::hrpc::st::EndpointRepository::make();

            endpoints->add_handler(NORMAL_RQ_TEST, normal_rq_handler);
            endpoints->add_handler(ERRORS_TEST, errors_handler);
            endpoints->add_handler(INPUT_CHANNEL_TEST, input_stream_handler);
            endpoints->add_handler(OUTPUT_CHANNEL_TEST, output_stream_handler);
            endpoints->add_handler(CANCEL_RQ_TEST, cancel_rq_handler);

            auto server = value_or_terminate(make_test_server(endpoints, test_transport().port));
            value_or_terminate(server->listen());

            fibers::fiber ff_server([&]() -> Expected<void> {
                LOGOS_TRY(auto conn, server->new_session());
                println("New server connection");

                LOGOS_TRY_VOID(conn->handle_messages());
                println("Server connection is done");
                return conn->close();
            });

            result = 0;
            if (auto done = ff_server.join(); !done) {
                println("Server session failed: {}", done.error());
                result = 1;
            }
            if (auto stopped = stop_test_server(*server); !stopped) {
                println("Server stop failed: {}", stopped.error());
                result = 1;
            }
        }).join().get();   // a fiber of void: its join() has no error to give

        return result;
    });

    finish_test_transport(true);
    return status;
}
