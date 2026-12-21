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

// The server across CPUs and fibers: the fairness budget, SO_REUSEPORT,
// graceful stop.

#include "http_test_support.hpp"

#include <memoria/http/client.hpp>
#include <memoria/http/server.hpp>

#include <memoria/reactor/reactor.hpp>
#include <memoria/reactor/application.hpp>

#include <atomic>
#include <chrono>
#include <optional>
#include <set>

using namespace memoria;
using namespace memoria::http;
using namespace memoria::http::tests;
using namespace std::chrono_literals;

namespace {

const reactor::IPAddress LOCALHOST(127, 0, 0, 1);

Routes routes()
{
    Routes r;
    r.add(Method::GET, "/hello", [](Request&) -> Expected<Response> {
        return Response::text(200, "hello\n");
    });
    r.add(Method::GET, "/cpu", [](Request&) -> Expected<Response> {
        return Response::text(200, std::to_string(reactor::engine().cpu()));
    });
    r.add(Method::GET, "/slow", [](Request&) -> Expected<Response> {
        fibers::this_fiber::sleep_for(300ms);
        return Response::text(200, "slow\n");
    });
    return r;
}

struct FloodResult {
    ServerStats stats;
    uint64_t probe_turns{};
    std::chrono::microseconds max_late{};
    std::size_t answered{};
};

// The server and a probe on CPU 0; a client on CPU 1 that keeps the
// server's socket full of pipelined requests, so the server's connection
// fiber always finds data and would never wait.
FloodResult flood(std::size_t yield_bytes, uint32_t yield_requests)
{
    ServerConfig config;
    config.yield_after_bytes = yield_bytes;
    config.yield_after_requests = yield_requests;
    auto server = REQUIRE_OK(Server::start(config, routes()));
    uint16_t port = server->port();

    bool stop = false;
    uint64_t turns = 0;
    fibers::fiber probe([&] {
        while (!stop) {
            turns++;
            fibers::this_fiber::yield();
        }
    });
    Watchdog watchdog;

    constexpr std::size_t REQUESTS = 40'000;
    std::size_t answered = 0;
    reactor::engine().run_at_v(1, [&] {
        auto client = REQUIRE_OK(Client::connect(LOCALHOST, port));
        std::string batch;
        for (int i = 0; i < 500; i++) {
            batch += "GET /hello HTTP/1.1\r\nHost: x\r\n\r\n";
        }
        fibers::fiber writer([&]() -> Expected<void> {
            for (std::size_t sent = 0; sent < REQUESTS; sent += 500) {
                LOGOS_TRY_VOID(client->send_raw(batch));
            }
            return {};
        });
        while (answered < REQUESTS) {
            auto r = REQUIRE_OK(client->receive());
            if (!r) {
                break;
            }
            answered++;
        }
        REQUIRE_OK(writer.join());
        REQUIRE_OK(client->close());
    });

    FloodResult result;
    result.probe_turns = turns;
    watchdog.stop();
    stop = true;
    (void)probe.join();
    result.max_late = watchdog.max_late();
    result.answered = answered;
    REQUIRE_OK(server->stop(1s));
    result.stats = server->stats();
    return result;
}

}

// Without a budget, a connection whose socket always has data holds its
// CPU; with one it yields, and the other fibers of the CPU run between its
// requests.
HTTP_TEST_THREADS(server_fairness_budget, 2)
{
    FloodResult with = flood(64 * 1024, 32);
    FloodResult without = flood(0, 0);

    note(fmt::format("with the budget: {} yields by the budget, the probe ran {} times, the watchdog at most {} us late",
                     with.stats.budget_yields, with.probe_turns, with.max_late.count()));
    note(fmt::format("without: {} yields, the probe ran {} times, the watchdog at most {} us late",
                     without.stats.budget_yields, without.probe_turns, without.max_late.count()));

    CHECK(with.answered == 40'000 && without.answered == 40'000, "40000 pipelined requests answered both times");
    CHECK(with.stats.budget_yields >= 100, fmt::format("the budget made the connection yield ({} times)", with.stats.budget_yields));
    CHECK(without.stats.budget_yields == 0, "no budget, no budget yields");
    CHECK(with.probe_turns >= with.stats.budget_yields,
          "the probe fiber ran at least once per budget yield: the connection did not hold the CPU");
    TIMING_CHECK(with.max_late < 10ms, fmt::format("with the budget the watchdog was at most {} us late (limit 10 ms)", with.max_late.count()));
}

// One server per CPU on one port: the kernel spreads connections over them.
HTTP_TEST_THREADS(server_reuseport_spreads_connections, 4)
{
    ServerConfig config;
    auto group = REQUIRE_OK(ServerGroup::start(config, routes()));
    CHECK(group->size() == 4, "four servers");

    constexpr int CONNECTIONS = 64;
    std::set<std::string> cpus;
    for (int i = 0; i < CONNECTIONS; i++)
    {
        auto client = REQUIRE_OK(Client::connect(LOCALHOST, group->port()));
        auto r = REQUIRE_OK(client->get("/cpu"));
        cpus.insert(r.body);
        REQUIRE_OK(client->close());
    }
    auto stats = group->stats();
    std::string spread;
    uint64_t total = 0;
    bool each = true;
    for (std::size_t c = 0; c < stats.size(); c++) {
        spread += fmt::format("{}CPU {}: {}", c ? ", " : "", c, stats[c].connections);
        total += stats[c].connections;
        each = each && stats[c].connections > 0;
    }
    note(spread);
    CHECK(cpus.size() == 4 && each, "every CPU accepted connections");
    CHECK(total == CONNECTIONS, "and they add up");
    REQUIRE_OK(group->stop());
}

// stop(): the listeners close (the acceptors wake), an idle keep-alive
// connection closes at once, a request in progress finishes with
// "Connection: close", and stop() returns when the connections are gone.
HTTP_TEST_THREADS(server_graceful_stop, 2)
{
    ServerConfig config;
    auto group = REQUIRE_OK(ServerGroup::start(config, routes()));
    uint16_t port = group->port();

    auto idle = REQUIRE_OK(Client::connect(LOCALHOST, port));
    auto first = REQUIRE_OK(idle->get("/hello"));
    CHECK(first.status == 200, "an idle keep-alive connection");

    auto busy = REQUIRE_OK(Client::connect(LOCALHOST, port));
    REQUIRE_OK(busy->send(ClientRequest{.target = "/slow"}));
    reactor::engine().sleep_for(50ms);        // the handler is running

    auto t0 = std::chrono::steady_clock::now();
    std::optional<Error> stop_error;
    fibers::fiber stopper([&] {
        auto r = group->stop(5s);
        if (!r) {
            stop_error = std::move(r.error());
        }
    });

    auto slow = REQUIRE_OK(busy->receive());
    CHECK(slow && slow->status == 200 && slow->body == "slow\n", "the request in progress is answered");
    CHECK(slow && std::string(slow->find_header("Connection").value_or("")) == "close", "with Connection: close");
    CHECK(REQUIRE_OK(busy->wait_closed()), "then its connection closes");
    CHECK(REQUIRE_OK(idle->wait_closed()), "the idle connection closes");

    (void)stopper.join();
    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    CHECK(!stop_error, "stop() succeeded");
    TIMING_CHECK(ms < 2000, fmt::format("stop() returned once the connections drained ({} ms; the drain limit was 5 s)", ms));

    auto after = Client::connect(LOCALHOST, port);
    CHECK(!after, "nothing listens after stop()");
}


// ---------------------------------------------------------------- M-R14 (docs/memoria-review.md)

namespace {
std::atomic<bool> mr14_done{false};
}

// A fiber still READY when the event loop ends runs in ~Scheduler, which
// unique_ptr::reset() called after it had set the reactor's scheduler to
// null: the fiber's first call to the reactor dereferenced it (SIGSEGV).
HTTP_TEST(reactor_mr14_shutdown_ready_fiber)
{
    fibers::fiber f([] {
        // Until the event loop has ended (this CPU takes no more messages
        // then), and a few turns after.
        int after = 0;
        while (after < 1000) {
            fibers::this_fiber::yield();
            // Used: a discarded call is optimized out with its dereference.
            volatile void* running = reactor::engine().running_fiber();
            (void)running;
            if (mr14_done.load() && !reactor::app().accepting(reactor::engine().cpu())) {
                after++;
            }
        }
    });
    f.detach();
    mr14_done = true;
}
