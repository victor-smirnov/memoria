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

// Channel flow control on the TCP transport (docs/hrpc-quic.md, "Order of
// work", step 1): a sender waits while a window is in flight, both sides
// count the framed bytes, and the receiver grants credit with the total it
// has consumed. The server runs in this process on a port the system picks,
// with its own endpoints, so a test can set the window and read the
// channels' counters.

#include "hrpc_tests_common.hpp"

#include <memoria/hrpc/hrpc_impl_input_channel.hpp>
#include <memoria/hrpc/hrpc_impl_output_channel.hpp>

#include <memoria/reactor/hrpc/hrpc.hpp>
#include <memoria/reactor/reactor.hpp>

#include <algorithm>
#include <chrono>
#include <vector>

using namespace memoria;
using namespace memoria::hrpc;

namespace {

constexpr UID256 SINK      = UID256{101ull, 102ull, 103ull, 104ull};
constexpr UID256 SOURCE    = UID256{105ull, 106ull, 107ull, 108ull};
constexpr UID256 STALLED   = UID256{109ull, 110ull, 111ull, 112ull};
constexpr UID256 ECHO      = UID256{113ull, 114ull, 115ull, 116ull};

void sleep_ms(int ms) {
    reactor::engine().sleep_for(std::chrono::milliseconds(ms));
}

st::HRPCOutputChannelImpl* impl(const PoolSharedPtr<st::OutputChannel>& ch) {
    return static_cast<st::HRPCOutputChannelImpl*>(ch.get());
}

st::HRPCInputChannelImpl* impl(const PoolSharedPtr<st::InputChannel>& ch) {
    return static_cast<st::HRPCInputChannelImpl*>(ch.get());
}

// A message whose payload is a string of `len` bytes, tagged with `seq`.
Message make_message(int64_t seq, size_t len)
{
    Message msg = Message::empty();
    std::string text(len, static_cast<char>('a' + seq % 26));
    msg.set_data(format_u8("{}:{}", seq, text));
    return msg;
}

int64_t seq_of(const Message& msg)
{
    auto str = msg.data().value().as_str().value();
    auto colon = str.find(':');
    return std::stoll(std::string(str.substr(0, colon)));
}

// An HRPC server and a client session to it, both in this process, with the
// same channel window on both sides.
struct LocalSession {
    PoolSharedPtr<st::EndpointRepository> endpoints = st::EndpointRepository::make();
    PoolSharedPtr<reactor::hrpc::TCPServer> server;
    PoolSharedPtr<st::Session> server_session;
    PoolSharedPtr<st::Session> client;
    fibers::fiber server_loop;
    fibers::fiber client_loop;

    void start(uint64_t window)
    {
        auto server_cfg = TCPServerSocketConfig::of_host("127.0.0.1", 0);
        server_cfg.set_channel_buffer_size(window);
        server = require_value(reactor::hrpc::make_tcp_server(server_cfg, endpoints));
        require_value(server->listen());

        fibers::fiber acceptor([&]() -> Expected<void> {
            LOGOS_TRY(server_session, server->new_session());
            return {};
        });

        auto client_cfg = TCPClientSocketConfig::of_host("127.0.0.1", server->port());
        client_cfg.set_channel_buffer_size(window);
        client = require_value(reactor::hrpc::open_tcp_session(client_cfg, st::EndpointRepository::make()));
        require_value(acceptor.join());

        server_loop = fibers::fiber([s = server_session]{ return s->handle_messages(); });
        client_loop = fibers::fiber([s = client]{ return s->handle_messages(); });
    }

    void stop()
    {
        require_value(client->close());
        require_value(client_loop.join());
        require_value(server_loop.join());
    }
};

// The most bytes a channel may have in flight: the sender starts a message
// only below the window, so a window less one byte plus one message.
uint64_t in_flight_bound(uint64_t window, uint64_t max_message) {
    return window - 1 + max_message;
}

}


TEST_CASE( "A stalled consumer blocks the producer" ) {
    constexpr uint64_t WINDOW = 16 * 1024;
    constexpr int64_t MESSAGES = 2000;     // about 20 windows

    LocalSession s;
    bool consumer_stalled = true;
    uint64_t max_unconsumed = 0;
    uint64_t max_message = 0;

    s.endpoints->add_handler(STALLED, [&](PoolSharedPtr<st::Context> ctx) -> Expected<Response> {
        auto ch = ctx->input_channel(0);
        // Does not pop while the test looks at the producer.
        while (consumer_stalled) {
            sleep_ms(5);
        }
        max_unconsumed = impl(ch)->received_bytes() - impl(ch)->consumed_bytes();

        int64_t count{}, expected{};
        Message msg;
        while (true) {
            LOGOS_TRY(bool got, ch->pop(msg));
            if (!got) {
                break;
            }
            if (seq_of(msg) != expected++) {
                return Response::ok(-1);
            }
            count++;
        }
        return Response::ok(count);
    });
    s.start(WINDOW);

    auto rq = Request::make();
    rq.set_output_channels(1);
    auto call = require_value(s.client->call(STALLED, rq));
    auto ch = call->output_channel(0);

    int64_t pushed = 0;
    fibers::fiber producer([&]() -> Expected<void> {
        for (int64_t c = 0; c < MESSAGES; c++) {
            auto msg = make_message(c, 64);
            uint64_t before = impl(ch)->sent_bytes();
            LOGOS_TRY_VOID(ch->push(msg));
            pushed++;
            max_message = std::max<uint64_t>(max_message, impl(ch)->sent_bytes() - before);
        }
        return ch->close();
    });

    // The producer runs until a window is in flight, then waits.
    sleep_ms(300);
    int64_t pushed_while_stalled = pushed;
    uint64_t in_flight = impl(ch)->bytes_in_flight();
    sleep_ms(100);

    CHECK(pushed == pushed_while_stalled);
    CHECK(pushed_while_stalled < MESSAGES);
    CHECK(in_flight >= WINDOW);
    CHECK(in_flight <= in_flight_bound(WINDOW, max_message));
    CHECK(impl(ch)->credited_bytes() == 0);

    consumer_stalled = false;
    require_value(producer.join());
    auto rs = require_value(call->wait());
    CHECK(rs.result().value().as_i64().value() == MESSAGES);

    // The receiver held what the sender had in flight, no more.
    CHECK(max_unconsumed == in_flight);
    s.stop();
}


TEST_CASE( "A channel never has more than a window in flight" ) {
    constexpr uint64_t WINDOW = 8 * 1024;
    constexpr int64_t MESSAGES = 3000;

    LocalSession s;
    uint64_t receiver_max_unconsumed = 0;
    uint64_t receiver_bytes = 0;

    s.endpoints->add_handler(SINK, [&](PoolSharedPtr<st::Context> ctx) -> Expected<Response> {
        auto ch = ctx->input_channel(0);
        int64_t count{};
        Message msg;
        while (true) {
            receiver_max_unconsumed = std::max(receiver_max_unconsumed,
                impl(ch)->received_bytes() - impl(ch)->consumed_bytes());
            LOGOS_TRY(bool got, ch->pop(msg));
            if (!got) {
                break;
            }
            if (seq_of(msg) != count) {
                return Response::ok(-1);
            }
            count++;
            // A slow consumer, so the window fills.
            if (count % 50 == 0) {
                sleep_ms(1);
            }
        }
        receiver_bytes = impl(ch)->consumed_bytes();
        return Response::ok(count);
    });
    s.start(WINDOW);

    auto rq = Request::make();
    rq.set_output_channels(1);
    auto call = require_value(s.client->call(SINK, rq));
    auto ch = call->output_channel(0);

    // Messages of different sizes, some above half the window.
    uint64_t sender_max_in_flight = 0;
    uint64_t max_message = 0;
    for (int64_t c = 0; c < MESSAGES; c++) {
        size_t len = (c * 7919) % 5000;
        uint64_t before = impl(ch)->sent_bytes();
        require_value(ch->push(make_message(c, len)));
        max_message = std::max(max_message, impl(ch)->sent_bytes() - before);
        sender_max_in_flight = std::max(sender_max_in_flight, impl(ch)->bytes_in_flight());
    }
    uint64_t sent = impl(ch)->sent_bytes();
    require_value(ch->close());

    auto rs = require_value(call->wait());
    CHECK(rs.result().value().as_i64().value() == MESSAGES);

    CHECK(sender_max_in_flight >= WINDOW);
    CHECK(sender_max_in_flight <= in_flight_bound(WINDOW, max_message));
    CHECK(receiver_max_unconsumed <= in_flight_bound(WINDOW, max_message));
    // Both sides counted the same bytes.
    CHECK(receiver_bytes == sent);
    s.stop();
}


TEST_CASE( "Many channels on one session, both ways, with a stalled one" ) {
    constexpr uint64_t WINDOW = 4 * 1024;
    constexpr int CALLS = 8;
    constexpr int64_t MESSAGES = 1500;

    LocalSession s;

    // Two input channels to sum, one output channel to echo the count.
    s.endpoints->add_handler(ECHO, [&](PoolSharedPtr<st::Context> ctx) -> Expected<Response> {
        int64_t total = 0;
        for (size_t c = 0; c < ctx->input_channels(); c++) {
            auto in = ctx->input_channel(c);
            Message msg;
            int64_t expected = 0;
            while (true) {
                LOGOS_TRY(bool got, in->pop(msg));
                if (!got) {
                    break;
                }
                if (seq_of(msg) != expected++) {
                    return Response::ok(-1);
                }
                total++;
            }
        }
        auto out = ctx->output_channel(0);
        for (int64_t c = 0; c < MESSAGES; c++) {
            LOGOS_TRY_VOID(out->push(make_message(c, 30)));
        }
        LOGOS_TRY_VOID(out->close());
        return Response::ok(total);
    });

    // A source whose reader does not read until the others are done.
    s.endpoints->add_handler(SOURCE, [&](PoolSharedPtr<st::Context> ctx) -> Expected<Response> {
        auto out = ctx->output_channel(0);
        for (int64_t c = 0; c < MESSAGES; c++) {
            LOGOS_TRY_VOID(out->push(make_message(c, 100)));
        }
        LOGOS_TRY_VOID(out->close());
        return Response::ok(MESSAGES);
    });
    s.start(WINDOW);

    auto stalled_rq = Request::make();
    stalled_rq.set_input_channels(1);
    auto stalled_call = require_value(s.client->call(SOURCE, stalled_rq));

    std::vector<fibers::fiber> workers;
    std::vector<int64_t> results(CALLS, -2);
    for (int c = 0; c < CALLS; c++) {
        workers.emplace_back([&, c]() -> Expected<void> {
            auto rq = Request::make();
            rq.set_output_channels(2);
            rq.set_input_channels(1);
            LOGOS_TRY(auto call, s.client->call(ECHO, rq));

            std::vector<fibers::fiber> pushers;
            for (size_t ch = 0; ch < 2; ch++) {
                pushers.emplace_back([&, ch]() -> Expected<void> {
                    auto out = call->output_channel(ch);
                    for (int64_t m = 0; m < MESSAGES; m++) {
                        LOGOS_TRY_VOID(out->push(make_message(m, 20 + (m % 200))));
                    }
                    return out->close();
                });
            }
            auto in = call->input_channel(0);
            Message msg;
            int64_t received = 0;
            while (true) {
                LOGOS_TRY(bool got, in->pop(msg));
                if (!got) {
                    break;
                }
                received++;
            }
            for (auto& p: pushers) {
                LOGOS_TRY_VOID(p.join());
            }
            LOGOS_TRY(auto rs, call->wait());
            results[c] = rs.result().value().as_i64().value() == 2 * MESSAGES && received == MESSAGES ? 1 : -1;
            return {};
        });
    }

    for (auto& w: workers) {
        require_value(w.join());
    }
    for (int c = 0; c < CALLS; c++) {
        CHECK(results[c] == 1);
    }

    // The stalled channel's sender waits with a window in flight; the other
    // channels were not held back by it.
    CHECK_FALSE(stalled_call->is_completed());
    auto in = stalled_call->input_channel(0);
    Message msg;
    int64_t received = 0;
    while (require_value(in->pop(msg))) {
        received++;
    }
    CHECK(received == MESSAGES);
    CHECK(require_value(stalled_call->wait()).result().value().as_i64().value() == MESSAGES);
    s.stop();
}


TEST_CASE( "Credit messages under load in both directions" ) {
    // A window of 2 KiB is a credit every few messages.
    constexpr uint64_t WINDOW = 2 * 1024;
    constexpr int64_t MESSAGES = 20000;

    LocalSession s;
    uint64_t server_sent = 0, server_credited = 0;

    s.endpoints->add_handler(ECHO, [&](PoolSharedPtr<st::Context> ctx) -> Expected<Response> {
        auto in = ctx->input_channel(0);
        auto out = ctx->output_channel(0);
        Message msg;
        int64_t count = 0;
        while (true) {
            LOGOS_TRY(bool got, in->pop(msg));
            if (!got) {
                break;
            }
            if (seq_of(msg) != count) {
                return Response::ok(-1);
            }
            // Each message goes back on the output channel.
            LOGOS_TRY_VOID(out->push(msg));
            count++;
        }
        server_sent = impl(out)->sent_bytes();
        LOGOS_TRY_VOID(out->close());
        server_credited = impl(out)->credited_bytes();
        return Response::ok(count);
    });
    s.start(WINDOW);

    auto rq = Request::make();
    rq.set_output_channels(1);
    rq.set_input_channels(1);
    auto call = require_value(s.client->call(ECHO, rq));
    auto out = call->output_channel(0);
    auto in = call->input_channel(0);

    fibers::fiber producer([&]() -> Expected<void> {
        for (int64_t c = 0; c < MESSAGES; c++) {
            LOGOS_TRY_VOID(out->push(make_message(c, c % 300)));
        }
        return out->close();
    });

    Message msg;
    int64_t received = 0;
    bool in_order = true;
    while (require_value(in->pop(msg))) {
        in_order = in_order && seq_of(msg) == received;
        received++;
    }
    require_value(producer.join());
    auto rs = require_value(call->wait());

    CHECK(in_order);
    CHECK(received == MESSAGES);
    CHECK(rs.result().value().as_i64().value() == MESSAGES);

    // Credit came back all the time: what the client sent is credited up to
    // less than half a window, and the same on the server's channel.
    uint64_t client_sent = impl(out)->sent_bytes();
    CHECK(client_sent - impl(out)->credited_bytes() < WINDOW / 2);
    CHECK(impl(in)->consumed_bytes() == server_sent);
    CHECK(server_sent - server_credited <= in_flight_bound(WINDOW, 400));
    s.stop();
}


TEST_CASE( "A channel with the default window, larger messages than it" ) {
    // A message larger than the window goes when nothing is in flight.
    LocalSession s;
    s.endpoints->add_handler(SINK, [&](PoolSharedPtr<st::Context> ctx) -> Expected<Response> {
        auto ch = ctx->input_channel(0);
        int64_t count{};
        Message msg;
        while (true) {
            LOGOS_TRY(bool got, ch->pop(msg));
            if (!got) {
                break;
            }
            count++;
        }
        return Response::ok(count);
    });
    s.start(ProtocolConfig::CHANNEL_BUFFER_SIZE_DEFAULT);
    CHECK(ProtocolConfig::CHANNEL_BUFFER_SIZE_DEFAULT == 64 * 1024);

    auto rq = Request::make();
    rq.set_output_channels(1);
    auto call = require_value(s.client->call(SINK, rq));
    auto ch = call->output_channel(0);
    for (int64_t c = 0; c < 20; c++) {
        require_value(ch->push(make_message(c, 100 * 1024)));
        CHECK(impl(ch)->bytes_in_flight() <= in_flight_bound(64 * 1024, 101 * 1024));
    }
    require_value(ch->close());
    CHECK(require_value(call->wait()).result().value().as_i64().value() == 20);
    s.stop();
}


TEST_CASE( "A call's output channels close when its response arrives" ) {
    // The handler returns without reading: once the response is in, a push
    // that would wait for credit returns CLOSED.
    LocalSession s;
    s.endpoints->add_handler(SINK, [&](PoolSharedPtr<st::Context>) -> Expected<Response> {
        return Response::ok(0);
    });
    s.start(4 * 1024);

    auto rq = Request::make();
    rq.set_output_channels(1);
    auto call = require_value(s.client->call(SINK, rq));
    require_value(call->wait());

    auto ch = call->output_channel(0);
    auto pushed = ch->push(make_message(0, 10));
    REQUIRE(!pushed);
    CHECK(error_code(pushed.error()) == ErrorCode::CLOSED);
    s.stop();
}


TEST_CASE( "A released call closes the peer's output channel" ) {
    // The handler pushes into a call the client drops: without the close it
    // would wait for credit forever.
    LocalSession s;
    bool handler_done = false;
    Expected<void> handler_push{};
    s.endpoints->add_handler(SOURCE, [&](PoolSharedPtr<st::Context> ctx) -> Expected<Response> {
        auto out = ctx->output_channel(0);
        for (int64_t c = 0; c < 100000; c++) {
            handler_push = out->push(make_message(c, 100));
            if (!handler_push) {
                break;
            }
        }
        handler_done = true;
        return Response::ok(0);
    });
    s.start(4 * 1024);

    {
        auto rq = Request::make();
        rq.set_input_channels(1);
        auto call = require_value(s.client->call(SOURCE, rq));
        sleep_ms(50);
    }

    for (int c = 0; c < 200 && !handler_done; c++) {
        sleep_ms(5);
    }
    CHECK(handler_done);
    REQUIRE(!handler_push);
    CHECK(error_code(handler_push.error()) == ErrorCode::CLOSED);
    s.stop();
}
