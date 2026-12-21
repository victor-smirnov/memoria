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

// kb/rpc-service.md: an HRPC service and its client in one process, on the
// reactor, over TCP on the loopback: an endpoint (a UID) with a handler, a
// request with named parameters, a response with a result or an error.

#include <memoria/hrpc/hrpc.hpp>
#include <memoria/memoria_core.hpp>
#include <memoria/reactor/application.hpp>
#include <memoria/reactor/hrpc/hrpc.hpp>
#include <memoria/reactor/reactor.hpp>

#include <cstdio>
#include <string>

using namespace memoria;
using namespace memoria::reactor;
namespace rpc = memoria::hrpc;

namespace {

// An endpoint is named by a UID256, fixed for the service.
constexpr UID256 WORD_COUNT = UID256{0x5f3a9c1d2e4b6a70ull, 0x1b2c3d4e5f607182ull, 0x93a4b5c6d7e8f901ull, 0x0123456789abcdefull};
constexpr NamedCode TEXT = NamedCode(1, "text");

// The handler: parameters in, a result or an error out (Expected).
Expected<rpc::Response> word_count(PoolSharedPtr<rpc::st::Context> context) {
    LOGOS_TRY(auto params, context->request().parameters());
    LOGOS_TRY(std::string text, params.expect_str(TEXT));
    int64_t words = 0;
    bool in_word = false;
    for (char c: text) {
        const bool space = c == ' ' || c == '\n' || c == '\t';
        if (!space && !in_word) words++;
        in_word = !space;
    }
    return rpc::Response::ok(words);
}

}

int main(int argc, char** argv) {
    InitMemoriaCoreExplicit();

    return Application::run(argc, argv, [&]() -> int {
        ShutdownOnScopeExit shutdown;
        int result = 1;

        in_fiber([&] {
            auto endpoints = rpc::st::EndpointRepository::make();
            endpoints->add_handler(WORD_COUNT, word_count);

            // Port 0: the system picks one; the server says which.
            auto server = value_or_terminate(
                reactor::hrpc::make_tcp_server(rpc::TCPServerSocketConfig::of_host("127.0.0.1", 0), endpoints));
            value_or_terminate(server->listen());

            // The server's side of one session, in a fiber of its own.
            fibers::fiber serving([&]() -> Expected<void> {
                LOGOS_TRY(auto session, server->new_session());
                LOGOS_TRY_VOID(session->handle_messages());
                return session->close();
            });

            // The client: a session, a fiber reading its messages, a call.
            auto client_endpoints = rpc::st::EndpointRepository::make();
            auto session = value_or_terminate(reactor::hrpc::open_tcp_session(
                rpc::TCPClientSocketConfig::of_host("127.0.0.1", server->port()), client_endpoints));
            fibers::fiber reading([=]() -> Expected<void> { return session->handle_messages(); });

            auto rq = rpc::Request::make();
            rq.set_parameter(TEXT, std::string("the quick brown fox jumps over the lazy dog"));
            auto call = value_or_terminate(session->call(WORD_COUNT, rq));
            auto rs = value_or_terminate(call->wait());

            const bool ok = rs.status_code() == rpc::StatusCode::OK && rs.result() &&
                            rs.result()->as_i64() == 9;

            // A request without its parameter: the handler's error is the
            // response, the session goes on.
            auto bad = value_or_terminate(session->call(WORD_COUNT, rpc::Request::make()));
            auto brs = value_or_terminate(bad->wait());
            const bool refused = brs.status_code() != rpc::StatusCode::OK;

            value_or_terminate(session->close());
            (void)reading.join();
            const bool served = static_cast<bool>(serving.join());
            (void)server->stop(std::chrono::milliseconds(2'000));

            if (!ok) std::fputs("FAILED: the word count is not 9\n", stderr);
            if (!refused) std::fputs("FAILED: a request without its parameter is not refused\n", stderr);
            if (!served) std::fputs("FAILED: the server's session did not end cleanly\n", stderr);
            result = ok && refused && served ? 0 : 1;
            if (result == 0) std::puts("rpc-service: ok");
        }).join().get();

        return result;
    });
}
