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

// HRPC over QUIC on a bad path (docs/hrpc-quic.md, "Tests", step 9): the
// datagrams of a client connection, or of a server's endpoint, pass a
// FaultInjector (memoria/quic/faults.hpp) that loses, delays, reorders and
// duplicates them, cuts the path for a while, or moves the client to a new
// port. Under each, a workload of calls, uploads and downloads must finish:
// every call answered, every channel's messages delivered whole and in
// order, nothing stuck past a deadline.
//
// The tests are hidden ([.]) from the main run of the client program and run
// as their own ctest entry (hrpc.reactor.quic.faults, Catch filter
// "[faults]"). Each prints the seed of its injector; MEMORIA_QUIC_FAULT_SEED
// repeats a run.

#include "hrpc_tests_common.hpp"
#include "hrpc_test_transport.hpp"

#include <memoria/reactor/hrpc/quic.hpp>
#include <memoria/reactor/reactor.hpp>

#include <memoria/quic/faults.hpp>

#include <chrono>
#include <cstdio>
#include <string>
#include <vector>

using namespace memoria;
using namespace memoria::hrpc;
using namespace std::chrono_literals;

using memoria::quic::FaultAction;
using memoria::quic::FaultDirection;
using memoria::quic::FaultInjector;
using memoria::quic::FaultRule;
using memoria::reactor::hrpc::QuicServer;
using memoria::reactor::hrpc::QuicServerConfig;
using memoria::reactor::hrpc::QuicClientOptions;

namespace {

constexpr UID256 F_ADD    = UID256{201ull, 202ull, 203ull, 204ull};
constexpr UID256 F_SINK   = UID256{205ull, 206ull, 207ull, 208ull};
constexpr UID256 F_SOURCE = UID256{209ull, 210ull, 211ull, 212ull};
constexpr UID256 F_SLEEP  = UID256{213ull, 214ull, 215ull, 216ull};

void sleep_ms(int64_t ms) {
    fibers::this_fiber::sleep_for(std::chrono::milliseconds(ms));
}

bool skip_unless_quic() {
    return !test_transport().is_quic();
}

Message seq_message(int64_t seq, std::size_t len)
{
    Message msg = Message::empty();
    std::string text(len, static_cast<char>('a' + seq % 26));
    msg.set_data(format_u8("{}:{}", seq, text));
    return msg;
}

// The message's number, or -1 for a message that is not whole.
int64_t seq_of(const Message& msg, std::size_t len)
{
    auto str = msg.data().value().as_str().value();
    auto colon = str.find(':');
    if (colon == std::string_view::npos || str.size() != colon + 1 + len) {
        return -1;
    }
    return std::stoll(std::string(str.substr(0, colon)));
}

Expected<Response> add_handler(ContextPtr ctx)
{
    LOGOS_TRY(auto params, ctx->request().parameters());
    LOGOS_TRY(int64_t a, params.expect_i64(ARG1));
    LOGOS_TRY(int64_t b, params.expect_i64(ARG2));
    return Response::ok(a + b);
}

// Reads its input channel to the end; the count, or an error at the first
// message out of order (ARG1: the size of each message's text).
Expected<Response> sink_handler(ContextPtr ctx)
{
    LOGOS_TRY(auto params, ctx->request().parameters());
    LOGOS_TRY(int64_t len, params.expect_i64(ARG1));
    auto in = ctx->input_channel(0);
    Message msg;
    int64_t count = 0;
    while (true) {
        LOGOS_TRY(bool got, in->pop(msg));
        if (!got) {
            break;
        }
        if (int64_t seq = seq_of(msg, static_cast<std::size_t>(len)); seq != count) {
            return make_error(ErrorCode::INTERNAL, "message {} arrived as number {}", seq, count);
        }
        count++;
    }
    return Response::ok(count);
}

// Pushes ARG1 messages of ARG2 bytes, in order.
Expected<Response> source_handler(ContextPtr ctx)
{
    LOGOS_TRY(auto params, ctx->request().parameters());
    LOGOS_TRY(int64_t n, params.expect_i64(ARG1));
    LOGOS_TRY(int64_t len, params.expect_i64(ARG2));
    auto out = ctx->output_channel(0);
    for (int64_t c = 0; c < n; c++) {
        LOGOS_TRY_VOID(out->push(seq_message(c, static_cast<std::size_t>(len))));
    }
    LOGOS_TRY_VOID(out->close());
    return Response::ok(n);
}

Expected<Response> sleep_handler(ContextPtr ctx)
{
    LOGOS_TRY(auto params, ctx->request().parameters());
    LOGOS_TRY(int64_t ms, params.expect_i64(ARG1));
    auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    while (!ctx->is_cancelled() && std::chrono::steady_clock::now() < until) {
        sleep_ms(5);
    }
    return Response::ok(ms);
}

Request add_request(int64_t a, int64_t b)
{
    auto rq = Request::make();
    rq.set_parameter(ARG1, a);
    rq.set_parameter(ARG2, b);
    return rq;
}

std::string code_of(const Expected<void>& r) {
    return r ? std::string("ok") : std::string(to_string(error_code(r.error())));
}

// An injector with the run's seed, printed so that a failure can be
// repeated with MEMORIA_QUIC_FAULT_SEED.
std::shared_ptr<FaultInjector> injector(std::string_view what)
{
    uint64_t seed = FaultInjector::seed_from_env();
    std::printf("faults: %.*s: seed 0x%016llx (MEMORIA_QUIC_FAULT_SEED=0x%016llx repeats it)\n",
                static_cast<int>(what.size()), what.data(), static_cast<unsigned long long>(seed),
                static_cast<unsigned long long>(seed));
    std::fflush(stdout);
    return std::make_shared<FaultInjector>(seed);
}

std::string counters(const FaultInjector& f)
{
    auto& s = f.stats();
    return fmt::format("sent {} (dropped {}, delayed {}, reordered {}, duplicated {}), received {} (dropped {}, "
                       "delayed {}, reordered {}, duplicated {}), path changes {}",
                       s.send.seen, s.send.dropped, s.send.delayed, s.send.reordered, s.send.duplicated,
                       s.receive.seen, s.receive.dropped, s.receive.delayed, s.receive.reordered,
                       s.receive.duplicated, s.path_changes);
}

struct FaultServer {
    PoolSharedPtr<QuicServer> server;
    std::vector<PoolSharedPtr<st::Session>> sessions;
    std::vector<std::string> results;
    std::vector<fibers::fiber> loops;
    fibers::fiber acceptor;

    explicit FaultServer(QuicServerConfig config)
    {
        auto endpoints = st::EndpointRepository::make();
        endpoints->add_handler(F_ADD, add_handler);
        endpoints->add_handler(F_SINK, sink_handler);
        endpoints->add_handler(F_SOURCE, source_handler);
        endpoints->add_handler(F_SLEEP, sleep_handler);
        server = require_value(reactor::hrpc::make_quic_server(std::move(config), endpoints));
        require_value(server->listen());
        acceptor = fibers::fiber([this] {
            while (true) {
                auto session = server->new_session();
                if (!session) {
                    break;
                }
                sessions.push_back(*session);
                loops.emplace_back([this, s = *session] {
                    results.push_back(code_of(s->handle_messages()));
                });
            }
        });
    }

    ~FaultServer() {
        stop(1s);
    }

    uint16_t port() const {return server->port();}

    void stop(std::chrono::milliseconds drain)
    {
        if (!acceptor.joinable()) {
            return;
        }
        require_value(server->stop(drain));
        (void)acceptor.join();
        for (auto& l: loops) {
            if (l.joinable()) {
                (void)l.join();
            }
        }
    }
};

QuicServerConfig server_config(std::shared_ptr<FaultInjector> faults = nullptr,
                               std::chrono::milliseconds idle = 60'000ms)
{
    QuicServerConfig config = test_quic_server_config(0);
    config.quic.faults = std::move(faults);
    config.quic.idle_timeout = idle;
    return config;
}

struct FaultClient {
    PoolSharedPtr<st::Session> session;
    fibers::fiber loop;
    std::string result;
    bool ended{false};
    bool drained{false};

    FaultClient(uint16_t port, std::shared_ptr<FaultInjector> faults, std::chrono::milliseconds idle = 30'000ms,
                std::chrono::milliseconds keep_alive = 0ms)
    {
        QuicClientOptions o = test_quic_client_options(port);
        o.quic.faults = std::move(faults);
        o.quic.idle_timeout = idle;
        o.quic.keep_alive = keep_alive;
        session = require_value(reactor::hrpc::open_quic_session(o, st::EndpointRepository::make()));
        session->set_drain_listener([this] { drained = true; });
        loop = fibers::fiber([this] {
            result = code_of(session->handle_messages());
            ended = true;
        });
    }

    ~FaultClient() {
        close();
    }

    void close()
    {
        if (loop.joinable()) {
            (void)session->close();
            (void)loop.join();
        }
    }
};

template <typename Pred>
bool eventually(Pred pred, std::chrono::milliseconds timeout)
{
    auto until = std::chrono::steady_clock::now() + timeout;
    while (!pred()) {
        if (std::chrono::steady_clock::now() >= until) {
            return false;
        }
        sleep_ms(5);
    }
    return true;
}

// Calls, uploads and downloads at once on one session.
struct Workload {
    int calls{40};              // ADD calls, in 8 fibers
    int uploads{3};             // calls with an output channel to F_SINK
    int downloads{3};           // calls with an input channel from F_SOURCE
    int64_t messages{800};      // per channel: about 1,400 datagrams each way in all
    std::size_t bytes{700};     // per message

    int calls_ok{};
    int uploads_ok{};
    int downloads_ok{};
    int running{};
    std::vector<std::string> errors;
    std::chrono::milliseconds took{};

    bool all_ok() const {
        return calls_ok == calls && uploads_ok == uploads && downloads_ok == downloads && errors.empty();
    }

    std::string summary() const {
        return fmt::format("calls {}/{}, uploads {}/{}, downloads {}/{}, {} ms{}{}", calls_ok, calls, uploads_ok, uploads,
                           downloads_ok, downloads, took.count(), errors.empty() ? "" : "; first error: ",
                           errors.empty() ? std::string() : errors.front());
    }

    // Runs it; false if it has not finished within `deadline` (the session
    // is closed then, to end what waits).
    bool run(const PoolSharedPtr<st::Session>& session, std::chrono::milliseconds deadline,
             const std::function<void(int64_t)>& at_message = {})
    {
        auto t0 = std::chrono::steady_clock::now();
        std::vector<fibers::fiber> fibers;
        auto fail = [this](std::string what, const Error& e) {
            errors.push_back(what + ": " + to_string(e));
        };
        constexpr int CALL_FIBERS = 8;
        for (int f = 0; f < CALL_FIBERS; f++) {
            running++;
            fibers.emplace_back([&, f] {
                for (int c = f; c < calls; c += CALL_FIBERS) {
                    auto call = session->call(F_ADD, add_request(c, 1000));
                    if (!call) {fail("call", call.error()); break;}
                    auto rs = (*call)->wait();
                    if (!rs) {fail("call", rs.error()); break;}
                    if (rs->result().value().as_i64().value() == c + 1000) {
                        calls_ok++;
                    }
                }
                running--;
            });
        }
        for (int u = 0; u < uploads; u++) {
            running++;
            fibers.emplace_back([&, u] {
                auto rq = Request::make();
                rq.set_output_channels(1);
                rq.set_parameter(ARG1, static_cast<int64_t>(bytes));
                auto call = session->call(F_SINK, rq);
                if (!call) {fail("upload", call.error()); running--; return;}
                auto out = (*call)->output_channel(0);
                for (int64_t m = 0; m < messages; m++) {
                    if (auto p = out->push(seq_message(m, bytes)); !p) {
                        fail("upload push", p.error());
                        break;
                    }
                    if (u == 0 && at_message) {
                        at_message(m);
                    }
                }
                (void)out->close();
                auto rs = (*call)->wait();
                if (!rs) {fail("upload", rs.error());}
                else if (rs->status_code() != StatusCode::OK) {
                    errors.push_back("upload: an error response (a message out of order or missing)");
                }
                else if (rs->result().value().as_i64().value() == messages) {
                    uploads_ok++;
                }
                running--;
            });
        }
        for (int d = 0; d < downloads; d++) {
            running++;
            fibers.emplace_back([&] {
                auto rq = Request::make();
                rq.set_input_channels(1);
                rq.set_parameter(ARG1, messages);
                rq.set_parameter(ARG2, static_cast<int64_t>(bytes));
                auto call = session->call(F_SOURCE, rq);
                if (!call) {fail("download", call.error()); running--; return;}
                auto in = (*call)->input_channel(0);
                Message msg;
                int64_t count = 0;
                bool in_order = true;
                while (true) {
                    auto got = in->pop(msg);
                    if (!got) {fail("download pop", got.error()); break;}
                    if (!*got) {break;}
                    if (seq_of(msg, bytes) != count) {
                        in_order = false;
                    }
                    count++;
                }
                auto rs = (*call)->wait();
                if (!rs) {fail("download", rs.error());}
                else if (!in_order) {errors.push_back("download: a message out of order");}
                else if (count == messages && rs->result().value().as_i64().value() == messages) {
                    downloads_ok++;
                }
                running--;
            });
        }
        bool finished = eventually([this] { return running == 0; }, deadline);
        took = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0);
        if (!finished) {
            (void)session->close();
        }
        for (auto& f: fibers) {
            (void)f.join();
        }
        return finished;
    }
};

const char* direction_name(FaultDirection d)
{
    switch (d) {
        case FaultDirection::SEND: return "client to server";
        case FaultDirection::RECEIVE: return "server to client";
        default: return "both ways";
    }
}

}


TEST_CASE( "QUIC faults: loss of 1%, 5% and 20%, each way and both ways, during calls and channels", "[.][faults]" ) {
    if (skip_unless_quic()) {
        SKIP("--transport quic only");
    }
    for (int percent: {1, 5, 20})
    {
        double rate = percent / 100.0;
        for (FaultDirection d: {FaultDirection::SEND, FaultDirection::RECEIVE, FaultDirection::BOTH})
        {
            std::string what = fmt::format("loss {}% {}", percent, direction_name(d));
            auto faults = injector(what);
            FaultServer server(server_config());
            FaultClient client(server.port(), faults);
            faults->add(FaultRule::loss(rate, d));

            Workload w;
            if (rate > 0.1) {
                w.messages = 300;
            }
            bool finished = w.run(client.session, 60s);
            std::printf("faults: %s: %s; %s\n", what.c_str(), w.summary().c_str(), counters(*faults).c_str());
            INFO(what << ", seed " << faults->seed() << ": " << w.summary());
            CHECK(finished);
            CHECK(w.all_ok());
            auto& s = faults->stats();
            CHECK(s.send.dropped + s.receive.dropped > 0);
            client.close();
            CHECK(client.result == "ok");
        }
    }
}


TEST_CASE( "QUIC faults: loss at the server's endpoint, both ways", "[.][faults]" ) {
    if (skip_unless_quic()) {
        SKIP("--transport quic only");
    }
    auto faults = injector("loss 5% at the server");
    FaultServer server(server_config(faults));
    faults->add(FaultRule::loss(0.05, FaultDirection::BOTH));
    // The handshake goes through the loss too.
    FaultClient client(server.port(), nullptr);

    Workload w;
    bool finished = w.run(client.session, 60s);
    std::printf("faults: server endpoint: %s; %s\n", w.summary().c_str(), counters(*faults).c_str());
    INFO("seed " << faults->seed() << ": " << w.summary());
    CHECK(finished);
    CHECK(w.all_ok());
    CHECK(faults->stats().send.dropped > 0);
    CHECK(faults->stats().receive.dropped > 0);
}


TEST_CASE( "QUIC faults: reordering and delay", "[.][faults]" ) {
    if (skip_unless_quic()) {
        SKIP("--transport quic only");
    }
    auto faults = injector("reordering");
    FaultServer server(server_config());
    FaultClient client(server.port(), faults);
    // A fifth of the datagrams held in groups of four and passed on newest
    // first; one in ten delayed by 5 ms besides, so later ones overtake it.
    faults->add(FaultRule{.action = FaultAction::REORDER, .direction = FaultDirection::BOTH, .probability = 0.2,
                          .delay = 5ms, .count = 4});
    faults->add(FaultRule{.action = FaultAction::DELAY, .direction = FaultDirection::BOTH, .probability = 0.1,
                          .delay = 5ms});

    Workload w;
    bool finished = w.run(client.session, 60s);
    std::printf("faults: reordering: %s; %s\n", w.summary().c_str(), counters(*faults).c_str());
    INFO("seed " << faults->seed() << ": " << w.summary());
    CHECK(finished);
    CHECK(w.all_ok());
    auto& s = faults->stats();
    CHECK(s.send.reordered + s.receive.reordered > 0);
    CHECK(s.send.delayed + s.receive.delayed > 0);
}


TEST_CASE( "QUIC faults: duplicated datagrams", "[.][faults]" ) {
    if (skip_unless_quic()) {
        SKIP("--transport quic only");
    }
    auto faults = injector("duplication");
    FaultServer server(server_config());
    FaultClient client(server.port(), faults);
    // A fifth of the datagrams twice: half of those at once, half 3 ms later.
    faults->add(FaultRule{.action = FaultAction::DUPLICATE, .direction = FaultDirection::BOTH, .probability = 0.1,
                          .delay = 0ms});
    faults->add(FaultRule{.action = FaultAction::DUPLICATE, .direction = FaultDirection::BOTH, .probability = 0.1,
                          .delay = 3ms});

    Workload w;
    bool finished = w.run(client.session, 60s);
    std::printf("faults: duplication: %s; %s\n", w.summary().c_str(), counters(*faults).c_str());
    INFO("seed " << faults->seed() << ": " << w.summary());
    CHECK(finished);
    CHECK(w.all_ok());
    CHECK(faults->stats().send.duplicated + faults->stats().receive.duplicated > 0);
}


TEST_CASE( "QUIC faults: an outage shorter than the idle timeout is ridden out", "[.][faults]" ) {
    if (skip_unless_quic()) {
        SKIP("--transport quic only");
    }
    auto faults = injector("short outage");
    FaultServer server(server_config(nullptr, 3'000ms));
    FaultClient client(server.port(), faults, 3'000ms);

    // 1 s of nothing either way, a third into the first upload.
    Workload w;
    w.messages = 300;
    bool cut = false;
    bool finished = w.run(client.session, 60s, [&](int64_t m) {
        if (m == 100 && !cut) {
            cut = true;
            faults->add(FaultRule::outage(1'000ms, FaultDirection::BOTH));
        }
    });
    std::printf("faults: short outage: %s; %s\n", w.summary().c_str(), counters(*faults).c_str());
    INFO("seed " << faults->seed() << ": " << w.summary());
    CHECK(cut);
    CHECK(finished);
    CHECK(w.all_ok());
    CHECK(faults->stats().send.dropped > 0);
    CHECK(w.took >= 1'000ms);
    client.close();
    CHECK(client.result == "ok");
}


TEST_CASE( "QUIC faults: an outage longer than the idle timeout ends the session on both sides", "[.][faults]" ) {
    if (skip_unless_quic()) {
        SKIP("--transport quic only");
    }
    auto faults = injector("long outage");
    FaultServer server(server_config(nullptr, 1'000ms));
    FaultClient client(server.port(), faults, 1'000ms);
    REQUIRE(require_value(require_value(client.session->call(F_ADD, add_request(1, 2)))->wait()).status_code() == StatusCode::OK);
    REQUIRE(server.sessions.size() == 1);

    // A call that runs, a download that waits, then nothing for 5 s.
    auto rq = Request::make();
    rq.set_parameter(ARG1, 4'000);
    auto slow = require_value(client.session->call(F_SLEEP, rq));
    sleep_ms(50);
    auto t0 = std::chrono::steady_clock::now();
    faults->add(FaultRule::outage(5'000ms, FaultDirection::BOTH));

    // The client's connection idles out: the call fails with CLOSED, the
    // session's loop ends. The server's ends too (its idle timer is the
    // smaller of the two, 1 s).
    auto rs = slow->wait();
    auto took = std::chrono::steady_clock::now() - t0;
    std::printf("faults: long outage: the call ended after %lld ms: %s; %s\n",
                static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(took).count()),
                rs ? "a response" : to_string(rs.error()).c_str(), counters(*faults).c_str());
    REQUIRE(!rs);
    CHECK(error_code(rs.error()) == ErrorCode::CLOSED);
    CHECK(took < 4'000ms);
    CHECK(eventually([&] { return client.ended; }, 5s));
    CHECK(client.result == "CLOSED");
    CHECK(eventually([&] { return server.results.size() == 1; }, 5s));
    if (!server.results.empty()) {
        CHECK(server.results[0] == "CLOSED");
    }
    // New calls fail at once.
    auto late = client.session->call(F_ADD, add_request(1, 2));
    CHECK(!late);
}


TEST_CASE( "QUIC faults: a NAT rebinding and an active migration during long channel transfers", "[.][faults]" ) {
    if (skip_unless_quic()) {
        SKIP("--transport quic only");
    }
    // One or the other per connection (docs/hrpc-quic.md, "Connection
    // migration": ngtcp2 1.16 answers a rebinding followed soon by a
    // migration with CONNECTION_ID_LIMIT_ERROR).
    for (bool nat: {true, false})
    {
        std::string what = nat ? "NAT rebinding" : "active migration";
        auto faults = injector(what);
        FaultServer server(server_config());
        FaultClient client(server.port(), faults);

        Workload w;
        w.calls = 10;
        w.uploads = 2;
        w.downloads = 2;
        w.messages = 1'500;
        w.bytes = 1'000;
        bool moved = false;
        bool finished = w.run(client.session, 60s, [&](int64_t m) {
            if (m == 500 && !moved) {
                moved = true;
                faults->change_path(nat);
            }
        });
        auto stats = server.server->stats();
        std::printf("faults: %s: %s; %s; the server saw %llu migrations\n", what.c_str(), w.summary().c_str(),
                    counters(*faults).c_str(), static_cast<unsigned long long>(stats.migrations));
        INFO(what << ", seed " << faults->seed() << ": " << w.summary());
        CHECK(moved);
        CHECK(finished);
        CHECK(w.all_ok());
        CHECK(faults->stats().path_changes == 1);
        CHECK(stats.migrations >= 1);
        client.close();
        CHECK(client.result == "ok");
    }
}


TEST_CASE( "QUIC faults: the server drains under 5% loss", "[.][faults]" ) {
    if (skip_unless_quic()) {
        SKIP("--transport quic only");
    }
    auto faults = injector("drain under loss");
    FaultServer server(server_config());
    // The server's CONNECTION_CLOSE may be lost, and its closing period
    // (three PTOs, ~3 ms here) is shorter than the PINGs' 200 ms: the client
    // ends because the server drained and its calls ended (it closes itself),
    // not by the server's close (review M-R7: it failed 1 run in 100 when it
    // waited for that close).
    FaultClient client(server.port(), faults, 30'000ms, 200ms);
    REQUIRE(require_value(require_value(client.session->call(F_ADD, add_request(1, 2)))->wait()).status_code() == StatusCode::OK);
    faults->add(FaultRule::loss(0.05, FaultDirection::BOTH));

    std::vector<PoolSharedPtr<st::Call>> running;
    for (int i = 0; i < 4; i++) {
        auto rq = Request::make();
        rq.set_parameter(ARG1, 400);
        running.push_back(require_value(client.session->call(F_SLEEP, rq)));
    }
    // An upload made before the drain runs through it.
    auto rq = Request::make();
    rq.set_output_channels(1);
    rq.set_parameter(ARG1, int64_t(700));
    auto upload = require_value(client.session->call(F_SINK, rq));
    constexpr int64_t MESSAGES = 1'000;
    fibers::fiber pusher([&] {
        auto out = upload->output_channel(0);
        for (int64_t m = 0; m < MESSAGES; m++) {
            if (!out->push(seq_message(m, 700))) {
                break;
            }
        }
        (void)out->close();
    });
    sleep_ms(100);
    // The next two datagrams from the server are lost for certain: the
    // SESSION_DRAIN is among them, or right behind them.
    uint64_t next = faults->seen(FaultDirection::RECEIVE);
    faults->add(FaultRule{.action = FaultAction::DROP, .direction = FaultDirection::RECEIVE, .first = next, .last = next + 2});
    fibers::fiber stopper([&] { server.stop(10s); });

    CHECK(eventually([&] { return client.drained; }, 10s));
    auto late = client.session->call(F_ADD, add_request(1, 2));
    CHECK(!late);
    if (!late) {
        CHECK(error_code(late.error()) == ErrorCode::REFUSED);
    }
    for (auto& c: running) {
        auto rs = c->wait();
        CHECK(rs.has_value());
        if (rs) {
            CHECK(rs->result().value().as_i64().value() == 400);
        }
    }
    (void)pusher.join();
    auto uploaded = upload->wait();
    REQUIRE(uploaded.has_value());
    CHECK(uploaded->status_code() == StatusCode::OK);
    CHECK(uploaded->result().value().as_i64().value() == MESSAGES);
    (void)stopper.join();
    std::printf("faults: drain under loss: %s\n", counters(*faults).c_str());
    CHECK(eventually([&] { return client.ended; }, 10s));
    CHECK(client.result == "ok");
    REQUIRE(server.results.size() == 1);
    CHECK(server.results[0] == "ok");
    CHECK(faults->stats().receive.dropped >= 2);
}


TEST_CASE( "QUIC faults: a lost CONNECTION_CLOSE leaves the server to its idle timeout", "[.][faults]" ) {
    if (skip_unless_quic()) {
        SKIP("--transport quic only");
    }
    auto faults = injector("lost close");
    FaultServer server(server_config(nullptr, 1'000ms));
    FaultClient client(server.port(), faults, 1'000ms);
    REQUIRE(require_value(require_value(client.session->call(F_ADD, add_request(1, 2)))->wait()).status_code() == StatusCode::OK);
    REQUIRE(server.sessions.size() == 1);

    faults->add(FaultRule::loss(1.0, FaultDirection::SEND));
    client.close();
    CHECK(client.result == "ok");
    // The server never hears of it and ends by its idle timer.
    CHECK(eventually([&] { return server.results.size() == 1; }, 5s));
    if (!server.results.empty()) {
        CHECK(server.results[0] == "CLOSED");
    }
}
