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

// kb/http-server.md: an HTTP server on the reactor with two routes, asked by
// the reactor's HTTP/1.1 client in the same process, then stopped gracefully.

#include <memoria/http/client.hpp>
#include <memoria/http/server.hpp>
#include <memoria/memoria_core.hpp>
#include <memoria/reactor/application.hpp>
#include <memoria/reactor/reactor.hpp>

#include <chrono>
#include <cstdio>
#include <string>

using namespace memoria;
using namespace memoria::reactor;
namespace http = memoria::http;

int main(int argc, char** argv) {
    InitMemoriaCoreExplicit();

    return Application::run(argc, argv, [&]() -> int {
        ShutdownOnScopeExit shutdown;
        int result = 1;

        in_fiber([&] {
            // Handlers run in fibers on the server's CPU; they return a
            // response or an error (Expected).
            http::Routes routes;
            routes.add(http::Method::GET, "/hello", [](http::Request&) -> Expected<http::Response> {
                return http::Response::text(200, "hello\n");
            });
            routes.add(http::Method::POST, "/words", [](http::Request& rq) -> Expected<http::Response> {
                int words = 0;
                bool in_word = false;
                for (char c: rq.body()) {
                    const bool space = c == ' ' || c == '\n' || c == '\t';
                    if (!space && !in_word) words++;
                    in_word = !space;
                }
                return http::Response::text(200, std::to_string(words));
            });

            http::ServerConfig config;   // 127.0.0.1, port 0: a free one; plain TCP
            auto server = value_or_terminate(http::Server::start(config, std::move(routes)));

            auto client = value_or_terminate(http::Client::connect(IPAddress(127, 0, 0, 1), server->port()));
            auto hello = value_or_terminate(client->get("/hello"));

            http::ClientRequest post;
            post.method = "POST";
            post.target = "/words";
            post.body = "the quick brown fox jumps over the lazy dog";
            auto words = value_or_terminate(client->request(post));

            auto missing = value_or_terminate(client->get("/nothing"));
            value_or_terminate(client->close());
            value_or_terminate(server->stop(std::chrono::seconds(1)));

            const bool ok = hello.status == 200 && hello.body == "hello\n" &&
                            words.status == 200 && words.body == "9" &&
                            missing.status == 404;
            if (!ok) {
                std::fprintf(stderr, "FAILED: %d '%s', %d '%s', %d\n", hello.status, hello.body.c_str(),
                             words.status, words.body.c_str(), missing.status);
            }
            result = ok ? 0 : 1;
            if (ok) std::puts("http-server: ok");
        }).join().get();

        return result;
    });
}
