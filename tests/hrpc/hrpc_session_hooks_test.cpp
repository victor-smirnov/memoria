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

// The session's transport hooks (docs/hrpc-quic.md, "The HRPC side", changes
// 1 to 4): a transport that assigns call IDs, consumed() for every message an
// input channel gives out, the session's window turned off for a transport
// with its own flow control, and a call that stays registered until its
// response and the end of each of its input channels.
//
// Most tests run sessions in this process over FakeProvider, a transport that
// behaves as the QUIC provider will toward the session: it names calls, it
// does the flow control, and its peer may answer a call before the call's
// channel data. The last tests run the call lifetime over TCP.

#include "hrpc_tests_common.hpp"

#include <memoria/hrpc/hrpc_impl_input_channel.hpp>
#include <memoria/hrpc/hrpc_impl_output_channel.hpp>
#include <memoria/hrpc/hrpc_impl_session_base.hpp>

#include <memoria/reactor/hrpc/hrpc.hpp>
#include <memoria/reactor/hrpc/session.hpp>
#include <memoria/reactor/reactor.hpp>
#include <memoria/reactor/socket.hpp>

#include <memoria/fibers/condition_variable.hpp>

#include <cstring>
#include <deque>
#include <memory>
#include <optional>
#include <vector>

using namespace memoria;
using namespace memoria::hrpc;

namespace {

constexpr UID256 SINK   = UID256{201ull, 202ull, 203ull, 204ull};
constexpr UID256 SOURCE = UID256{205ull, 206ull, 207ull, 208ull};
constexpr UID256 SILENT = UID256{209ull, 210ull, 211ull, 212ull};
constexpr UID256 SOME_ENDPOINT = UID256{213ull, 214ull, 215ull, 216ull};

void sleep_ms(int ms) {
    reactor::engine().sleep_for(std::chrono::milliseconds(ms));
}

st::HRPCOutputChannelImpl* impl(const PoolSharedPtr<st::OutputChannel>& ch) {
    return static_cast<st::HRPCOutputChannelImpl*>(ch.get());
}

st::HRPCInputChannelImpl* impl(const PoolSharedPtr<st::InputChannel>& ch) {
    return static_cast<st::HRPCInputChannelImpl*>(ch.get());
}

size_t registered_calls(const PoolSharedPtr<st::Session>& session) {
    return static_cast<st::HRPCSessionBase*>(session.get())->registered_calls();
}

Message make_message(int64_t seq, size_t len)
{
    Message msg = Message::empty();
    msg.set_data(format_u8("{}:{}", seq, std::string(len, 'x')));
    return msg;
}

int64_t seq_of(const Message& msg)
{
    auto str = msg.data().value().as_str().value();
    return std::stoll(std::string(str.substr(0, str.find(':'))));
}

// A channel message with a document, framed as the session frames it.
Bytes channel_message(MessageType type, CallID call_id, ChannelCode code, const Message& msg)
{
    auto imm = memoria::hrpc::detail::writ_must(
        logos::writ::compactify(msg.doc(), logos::writ::CompactifyOpts{.front = MessageHeader::basic_size()}),
        "test frame"
    );
    auto data = *imm.framed_span();
    MessageHeader* header = new (data.data()) MessageHeader(0);
    header->set_message_size(static_cast<uint32_t>(data.size()));
    header->set_message_type(type);
    header->set_call_id(call_id);
    header->set_channel_code(code);
    return Bytes(data.begin(), data.end());
}

// A response of StatusCode::OK with `result`, framed.
Bytes return_message(CallID call_id, int64_t result)
{
    auto rs = Response::ok(result);
    auto imm = memoria::hrpc::detail::writ_must(
        logos::writ::compactify(rs.doc(), logos::writ::CompactifyOpts{.front = MessageHeader::basic_size()}),
        "test frame"
    );
    auto data = *imm.framed_span();
    MessageHeader* header = new (data.data()) MessageHeader(0);
    header->set_message_size(static_cast<uint32_t>(data.size()));
    header->set_message_type(MessageType::RETURN);
    header->set_call_id(call_id);
    return Bytes(data.begin(), data.end());
}

Bytes close_message(MessageType type, CallID call_id, ChannelCode code)
{
    Bytes bytes = header_message(0, type, call_id);
    MessageHeader header;
    std::memcpy(&header, bytes.data(), sizeof(header));
    header.set_channel_code(code);
    std::memcpy(bytes.data(), &header, sizeof(header));
    return bytes;
}

Bytes credit_message(MessageType type, CallID call_id, ChannelCode code, uint64_t consumed)
{
    alignas(MessageHeader) uint8_t buf[64]{};
    MessageHeader* header = new (buf) MessageHeader(HeaderOptF::CREDIT | 0);
    header->set_message_type(type);
    header->set_call_id(call_id);
    header->set_channel_code(code);
    header->set_opt_credit(consumed);
    header->set_message_size(static_cast<uint32_t>(header->header_size()));
    return Bytes(buf, buf + header->header_size());
}


// One direction of a fake link: whole frames, in order.
struct Pipe {
    std::deque<Bytes> frames;
    fibers::mutex mutex;
    fibers::condition_variable changed;
    bool closed{};

    void put(Bytes frame) {
        frames.push_back(std::move(frame));
        changed.notify_all();
    }

    void close() {
        closed = true;
        changed.notify_all();
    }

    // The next frame; none when the pipe is closed and drained.
    std::optional<Bytes> take()
    {
        std::unique_lock<fibers::mutex> lock(mutex);
        changed.wait(lock, [&]{ return !frames.empty() || closed; });
        if (frames.empty()) {
            return std::nullopt;
        }
        Bytes frame = std::move(frames.front());
        frames.pop_front();
        return frame;
    }
};

struct ConsumedRecord {
    CallID call_id;
    ChannelCode code;
    ChannelSide side;
    uint64_t bytes;
};

struct FakeOptions {
    // The first call ID this side's transport assigns, and the step (QUIC's
    // bidirectional streams: 0, 4, 8 for the client, 1, 5, 9 for the
    // server). No first ID: the session counts.
    std::optional<CallID> first_call_id;
    CallID call_id_step{4};
    // The transport does the channels' flow control.
    bool flow_control{true};
};

// A MessageProvider over two pipes. It records what the session writes and
// what it reports consumed.
class FakeProvider final: public st::MessageProvider {
    std::shared_ptr<Pipe> in_;
    std::shared_ptr<Pipe> out_;
    FakeOptions options_;
    std::optional<CallID> next_call_id_;
    bool closed_{};
    U8String name_;

public:
    std::vector<ConsumedRecord> consumed_log;
    std::vector<std::pair<MessageType, CallID>> written;

    FakeProvider(std::shared_ptr<Pipe> in, std::shared_ptr<Pipe> out, FakeOptions options, U8String name):
        in_(std::move(in)), out_(std::move(out)), options_(options),
        next_call_id_(options.first_call_id), name_(std::move(name))
    {}

    bool needs_session_id() override {
        return false;
    }

    Expected<RawMessagePtr> read_message() override
    {
        auto frame = in_->take();
        if (!frame) {
            return RawMessagePtr{nullptr, ::free};
        }
        auto buffer = allocate_system<uint8_t>(frame->size());
        std::memcpy(buffer.get(), frame->data(), frame->size());
        return std::move(buffer);
    }

    Expected<void> write_message(const MessageHeader& header, const uint8_t* data) override
    {
        if (closed_ || out_->closed) {
            return make_error(ErrorCode::CLOSED, "fake transport {} is closed", name_);
        }
        written.emplace_back(header.message_type(), header.call_id());
        out_->put(Bytes(data, data + header.message_size()));
        return {};
    }

    Expected<void> close() override
    {
        if (!closed_) {
            closed_ = true;
            out_->close();
            in_->close();
        }
        return {};
    }

    bool is_closed() override {
        return closed_;
    }

    U8String peer() override {
        return name_;
    }

    Expected<Optional<CallID>> new_call_id() override
    {
        if (!next_call_id_) {
            return Optional<CallID>{};
        }
        CallID id = *next_call_id_;
        *next_call_id_ += options_.call_id_step;
        return Optional<CallID>{id};
    }

    void consumed(CallID call_id, ChannelCode code, ChannelSide side, uint64_t bytes) override {
        consumed_log.push_back(ConsumedRecord{call_id, code, side, bytes});
    }

    bool has_channel_flow_control() override {
        return options_.flow_control;
    }

    size_t written_of(MessageType type) const
    {
        size_t n = 0;
        for (auto& w: written) {
            n += w.first == type;
        }
        return n;
    }
};

ProtocolConfig protocol_config(uint64_t window)
{
    ProtocolConfig config(memoria::hrpc::detail::make_root_record(1));
    config.set_channel_buffer_size(window);
    return config;
}

PoolSharedPtr<st::Session> make_session(
    const PoolSharedPtr<FakeProvider>& provider,
    const PoolSharedPtr<st::EndpointRepository>& endpoints,
    uint64_t window,
    SessionSide side
)
{
    return reactor::hrpc::make_pooled<reactor::hrpc::ReactorHRPCSession>(
        endpoints, PoolSharedPtr<st::MessageProvider>(provider), protocol_config(window), side);
}

// A client and a server session over a fake link, both in this process.
struct FakeLink {
    PoolSharedPtr<st::EndpointRepository> server_endpoints = st::EndpointRepository::make();
    PoolSharedPtr<st::EndpointRepository> client_endpoints = st::EndpointRepository::make();
    PoolSharedPtr<FakeProvider> client_provider;
    PoolSharedPtr<FakeProvider> server_provider;
    PoolSharedPtr<st::Session> client;
    PoolSharedPtr<st::Session> server;
    fibers::fiber client_loop;
    fibers::fiber server_loop;

    void start(FakeOptions client_options, FakeOptions server_options, uint64_t window)
    {
        auto to_server = std::make_shared<Pipe>();
        auto to_client = std::make_shared<Pipe>();
        client_provider = reactor::hrpc::make_pooled<FakeProvider>(to_client, to_server, client_options, "fake client");
        server_provider = reactor::hrpc::make_pooled<FakeProvider>(to_server, to_client, server_options, "fake server");
        client = make_session(client_provider, client_endpoints, window, SessionSide::CLIENT);
        server = make_session(server_provider, server_endpoints, window, SessionSide::SERVER);
        server_loop = fibers::fiber([s = server]{ return s->handle_messages(); });
        client_loop = fibers::fiber([s = client]{ return s->handle_messages(); });
    }

    void stop()
    {
        require_value(client->close());
        require_value(client_loop.join());
        require_value(server_loop.join());
    }
};

FakeOptions quic_like_client() {
    return FakeOptions{.first_call_id = 0, .call_id_step = 4, .flow_control = true};
}

FakeOptions quic_like_server() {
    return FakeOptions{.first_call_id = 1, .call_id_step = 4, .flow_control = true};
}

// One session over a fake transport whose peer is played by the test: it
// reads what the session writes from `from_session` and writes the peer's
// frames into `to_session`.
struct ScriptedPeer {
    std::shared_ptr<Pipe> to_session = std::make_shared<Pipe>();
    std::shared_ptr<Pipe> from_session = std::make_shared<Pipe>();
    PoolSharedPtr<FakeProvider> provider;
    PoolSharedPtr<st::Session> session;
    fibers::fiber loop;

    void start(FakeOptions options, uint64_t window = 64 * 1024)
    {
        provider = reactor::hrpc::make_pooled<FakeProvider>(to_session, from_session, options, "scripted peer");
        session = make_session(provider, st::EndpointRepository::make(), window, SessionSide::CLIENT);
        loop = fibers::fiber([s = session]{ return s->handle_messages(); });

        // The session start, echoed: it is a valid start for this side too.
        auto start = from_session->take();
        REQUIRE(start);
        CHECK(message_type_of(*start) == MessageType::SESSION_START);
        to_session->put(*start);
    }

    Bytes next_frame()
    {
        auto frame = from_session->take();
        REQUIRE(frame);
        return *frame;
    }

    // The peer ends the link.
    void hang_up() {
        to_session->close();
    }
};

Request some_request() {
    auto rq = Request::make();
    rq.set_parameter(ARG1, 1);
    return rq;
}

}


TEST_CASE( "A transport that assigns call IDs names the calls of both sides" ) {
    FakeLink link;
    link.server_endpoints->add_handler(SINK, [](PoolSharedPtr<st::Context> ctx) -> Expected<Response> {
        LOGOS_TRY(auto params, ctx->request().parameters());
        LOGOS_TRY(int64_t arg, params.expect_i64(ARG1));
        return Response::ok(arg);
    });
    link.client_endpoints->add_handler(SINK, [](PoolSharedPtr<st::Context>) -> Expected<Response> {
        return Response::ok(-1);
    });
    link.start(quic_like_client(), quic_like_server(), 64 * 1024);

    // The client's first call has ID 0, a valid ID like any other.
    for (int64_t c = 0; c < 3; c++) {
        auto rq = Request::make();
        rq.set_parameter(ARG1, c + 10);
        auto call = require_value(link.client->call(SINK, rq));
        CHECK(call->call_id() == static_cast<CallID>(4 * c));
        auto rs = require_value(call->wait());
        CHECK(rs.result().value().as_i64().value() == c + 10);
    }

    auto server_call = require_value(link.server->call(SINK, Request::make()));
    CHECK(server_call->call_id() == 1);
    CHECK(require_value(server_call->wait()).result().value().as_i64().value() == -1);

    // The transport's IDs are on the wire.
    std::vector<CallID> client_calls, server_calls;
    for (auto& w: link.client_provider->written) {
        if (w.first == MessageType::CALL) {
            client_calls.push_back(w.second);
        }
    }
    for (auto& w: link.server_provider->written) {
        if (w.first == MessageType::CALL) {
            server_calls.push_back(w.second);
        }
    }
    CHECK(client_calls == std::vector<CallID>{0, 4, 8});
    CHECK(server_calls == std::vector<CallID>{1});

    CHECK(registered_calls(link.client) == 0);
    CHECK(registered_calls(link.server) == 0);
    link.stop();
}


TEST_CASE( "Without a transport ID the session counts call IDs as before" ) {
    FakeLink link;
    link.server_endpoints->add_handler(SINK, [](PoolSharedPtr<st::Context>) -> Expected<Response> {
        return Response::ok(0);
    });
    FakeOptions counting{.first_call_id = std::nullopt, .flow_control = false};
    link.start(counting, counting, 64 * 1024);

    auto first = require_value(link.client->call(SINK, Request::make()));
    auto second = require_value(link.client->call(SINK, Request::make()));
    CHECK(first->call_id() == 2);
    CHECK(second->call_id() == 4);
    require_value(first->wait());
    require_value(second->wait());
    link.stop();
}


TEST_CASE( "With the transport's flow control the session sends no credit and does not wait" ) {
    constexpr uint64_t WINDOW = 2 * 1024;
    constexpr int64_t MESSAGES = 500;     // about 40 windows

    FakeLink link;
    bool consumer_stalled = true;
    int64_t pushed = 0;
    int64_t pushed_while_stalled = 0;
    link.server_endpoints->add_handler(SINK, [&](PoolSharedPtr<st::Context> ctx) -> Expected<Response> {
        auto ch = ctx->input_channel(0);
        while (consumer_stalled) {
            sleep_ms(5);
        }
        int64_t count{};
        Message msg;
        while (true) {
            LOGOS_TRY(bool got, ch->pop(msg));
            if (!got) {
                break;
            }
            if (seq_of(msg) != count) {
                return Response::ok(-1);
            }
            count++;
        }
        return Response::ok(count);
    });
    link.start(quic_like_client(), quic_like_server(), WINDOW);

    auto rq = Request::make();
    rq.set_output_channels(1);
    auto call = require_value(link.client->call(SINK, rq));
    auto ch = call->output_channel(0);

    fibers::fiber producer([&]() -> Expected<void> {
        for (int64_t c = 0; c < MESSAGES; c++) {
            LOGOS_TRY_VOID(ch->push(make_message(c, 64)));
            pushed++;
        }
        return ch->close();
    });

    // No window holds the producer: the transport would.
    for (int c = 0; c < 200 && pushed < MESSAGES; c++) {
        sleep_ms(5);
    }
    pushed_while_stalled = pushed;
    CHECK(pushed_while_stalled == MESSAGES);
    CHECK(impl(ch)->bytes_in_flight() > 10 * WINDOW);

    consumer_stalled = false;
    require_value(producer.join());
    auto rs = require_value(call->wait());
    CHECK(rs.result().value().as_i64().value() == MESSAGES);

    // The receiver held far more than a window without calling it the
    // peer's fault, and no credit went either way.
    CHECK(link.server_provider->written_of(MessageType::CALL_CHANNEL_CREDIT) == 0);
    CHECK(link.server_provider->written_of(MessageType::CONTEXT_CHANNEL_CREDIT) == 0);
    CHECK(link.client_provider->written_of(MessageType::CALL_CHANNEL_CREDIT) == 0);
    CHECK(link.client_provider->written_of(MessageType::CONTEXT_CHANNEL_CREDIT) == 0);
    CHECK(impl(ch)->credited_bytes() == 0);
    link.stop();
}


TEST_CASE( "consumed() reports each message an input channel gives out, on both sides" ) {
    constexpr int64_t MESSAGES = 300;

    FakeLink link;
    uint64_t server_received = 0;
    link.server_endpoints->add_handler(SINK, [&](PoolSharedPtr<st::Context> ctx) -> Expected<Response> {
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
        server_received = impl(ch)->received_bytes();
        return Response::ok(count);
    });
    link.client_endpoints->add_handler(SOURCE, [&](PoolSharedPtr<st::Context> ctx) -> Expected<Response> {
        auto out = ctx->output_channel(0);
        for (int64_t c = 0; c < MESSAGES; c++) {
            LOGOS_TRY_VOID(out->push(make_message(c, c % 100)));
        }
        LOGOS_TRY_VOID(out->close());
        return Response::ok(MESSAGES);
    });
    link.start(quic_like_client(), quic_like_server(), 64 * 1024);

    // The client's call 0 into a server context: the server's provider hears
    // of a context's input channel.
    auto rq = Request::make();
    rq.set_output_channels(1);
    auto call = require_value(link.client->call(SINK, rq));
    auto out = call->output_channel(0);
    for (int64_t c = 0; c < MESSAGES; c++) {
        require_value(out->push(make_message(c, 2 * c)));
    }
    require_value(out->close());
    CHECK(require_value(call->wait()).result().value().as_i64().value() == MESSAGES);

    uint64_t sum = 0;
    for (auto& r: link.server_provider->consumed_log) {
        CHECK(r.call_id == 0);
        CHECK(r.code == 0);
        CHECK(r.side == ChannelSide::CONTEXT);
        CHECK(r.bytes >= MessageHeader::basic_size());
        sum += r.bytes;
    }
    CHECK(link.server_provider->consumed_log.size() == MESSAGES);
    // The same bytes the sender counted and the receiver received.
    CHECK(sum == impl(out)->sent_bytes());
    CHECK(sum == server_received);

    // The server's call 1 into a client context: the server's provider hears
    // of a call's input channel, consumed as it is popped.
    link.server_provider->consumed_log.clear();
    auto srq = Request::make();
    srq.set_input_channels(1);
    auto server_call = require_value(link.server->call(SOURCE, srq));
    CHECK(server_call->call_id() == 1);
    auto in = server_call->input_channel(0);
    Message msg;
    int64_t received = 0;
    while (require_value(in->pop(msg))) {
        CHECK(seq_of(msg) == received);
        received++;
        CHECK(link.server_provider->consumed_log.size() == static_cast<size_t>(received));
    }
    CHECK(received == MESSAGES);
    require_value(server_call->wait());

    sum = 0;
    for (auto& r: link.server_provider->consumed_log) {
        CHECK(r.call_id == 1);
        CHECK(r.side == ChannelSide::CALL);
        sum += r.bytes;
    }
    CHECK(sum == impl(in)->consumed_bytes());
    CHECK(link.client_provider->consumed_log.empty());
    link.stop();
}


TEST_CASE( "With the session's window on, consumed() is called and credit flows" ) {
    constexpr uint64_t WINDOW = 2 * 1024;
    constexpr int64_t MESSAGES = 400;

    FakeLink link;
    link.server_endpoints->add_handler(SINK, [&](PoolSharedPtr<st::Context> ctx) -> Expected<Response> {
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
    FakeOptions tcp_like{.first_call_id = std::nullopt, .flow_control = false};
    link.start(tcp_like, tcp_like, WINDOW);

    auto rq = Request::make();
    rq.set_output_channels(1);
    auto call = require_value(link.client->call(SINK, rq));
    auto out = call->output_channel(0);
    uint64_t max_in_flight = 0;
    for (int64_t c = 0; c < MESSAGES; c++) {
        require_value(out->push(make_message(c, 64)));
        max_in_flight = std::max(max_in_flight, impl(out)->bytes_in_flight());
    }
    require_value(out->close());
    CHECK(require_value(call->wait()).result().value().as_i64().value() == MESSAGES);

    CHECK(link.server_provider->consumed_log.size() == MESSAGES);
    // A context's input channel grants with CONTEXT_CHANNEL_CREDIT.
    CHECK(link.server_provider->written_of(MessageType::CONTEXT_CHANNEL_CREDIT) > 0);
    CHECK(max_in_flight < WINDOW + 200);
    link.stop();
}


TEST_CASE( "A credit message over a transport with its own flow control is malformed" ) {
    ScriptedPeer peer;
    peer.start(quic_like_client());

    auto rq = some_request();
    rq.set_output_channels(1);
    auto call = require_value(peer.session->call(SOME_ENDPOINT, rq));
    Bytes call_frame = peer.next_frame();
    CHECK(message_type_of(call_frame) == MessageType::CALL);

    peer.to_session->put(credit_message(MessageType::CONTEXT_CHANNEL_CREDIT, call->call_id(), 0, 0));

    auto done = peer.loop.join();
    REQUIRE(!done);
    CHECK(has_error_code(done.error(), ErrorCode::PARSE_ERROR));
    CHECK(describe(done.error()).find("its own flow control") != std::string::npos);
    auto rs = call->wait();
    REQUIRE(!rs);
    CHECK(error_code(rs.error()) == ErrorCode::CLOSED);
}


TEST_CASE( "A response that arrives before the channel data completes the call, and the data still comes" ) {
    ScriptedPeer peer;
    peer.start(quic_like_client());

    auto rq = some_request();
    rq.set_input_channels(2);
    auto call = require_value(peer.session->call(SOME_ENDPOINT, rq));
    Bytes call_frame = peer.next_frame();
    CallID id = call_id_of(call_frame);
    CHECK(id == 0);
    CHECK(registered_calls(peer.session) == 1);

    // The response first, as on QUIC, where it has a stream of its own.
    peer.to_session->put(return_message(id, 7));
    auto rs = require_value(call->wait());
    CHECK(rs.result().value().as_i64().value() == 7);
    CHECK(call->is_completed());
    // Completed, but not released: its input channels are open.
    CHECK(registered_calls(peer.session) == 1);

    // Channel 1 ends without data; the call stays for channel 0.
    peer.to_session->put(close_message(MessageType::CONTEXT_CLOSE_INPUT_CHANNEL, id, 1));
    for (int64_t c = 0; c < 3; c++) {
        peer.to_session->put(channel_message(MessageType::CONTEXT_CHANNEL_MESSAGE, id, 0, make_message(c, 10)));
    }

    auto in1 = call->input_channel(1);
    Message msg;
    CHECK_FALSE(require_value(in1->pop(msg)));
    CHECK(registered_calls(peer.session) == 1);

    auto in0 = call->input_channel(0);
    for (int64_t c = 0; c < 3; c++) {
        REQUIRE(require_value(in0->pop(msg)));
        CHECK(seq_of(msg) == c);
    }
    CHECK(registered_calls(peer.session) == 1);

    peer.to_session->put(close_message(MessageType::CONTEXT_CLOSE_INPUT_CHANNEL, id, 0));
    CHECK_FALSE(require_value(in0->pop(msg)));
    // Every input channel has ended: the call is released.
    CHECK(registered_calls(peer.session) == 0);

    // Each message was reported consumed, with the call's side.
    CHECK(peer.provider->consumed_log.size() == 3);
    for (auto& r: peer.provider->consumed_log) {
        CHECK(r.call_id == 0);
        CHECK(r.code == 0);
        CHECK(r.side == ChannelSide::CALL);
    }

    peer.hang_up();
    require_value(peer.loop.join());
}


TEST_CASE( "A completed call whose input channel this side closes is released" ) {
    ScriptedPeer peer;
    peer.start(quic_like_client());

    auto rq = some_request();
    rq.set_input_channels(1);
    auto call = require_value(peer.session->call(SOME_ENDPOINT, rq));
    CallID id = call_id_of(peer.next_frame());

    peer.to_session->put(return_message(id, 1));
    require_value(call->wait());
    CHECK(registered_calls(peer.session) == 1);

    require_value(call->input_channel(0)->close());
    CHECK(registered_calls(peer.session) == 0);
    Bytes closed = peer.next_frame();
    CHECK(message_type_of(closed) == MessageType::CALL_CLOSE_OUTPUT_CHANNEL);

    // Data for it that crossed the close is dropped.
    peer.to_session->put(channel_message(MessageType::CONTEXT_CHANNEL_MESSAGE, id, 0, make_message(0, 10)));
    peer.hang_up();
    require_value(peer.loop.join());
}


TEST_CASE( "A call that ends with its session fails its open input channels" ) {
    ScriptedPeer peer;
    peer.start(quic_like_client());

    auto rq = some_request();
    rq.set_input_channels(1);
    auto call = require_value(peer.session->call(SOME_ENDPOINT, rq));
    CallID id = call_id_of(peer.next_frame());

    peer.to_session->put(return_message(id, 1));
    require_value(call->wait());

    // The link ends before the channel does.
    peer.hang_up();
    require_value(peer.loop.join());

    Message msg;
    auto popped = call->input_channel(0)->pop(msg);
    REQUIRE(!popped);
    CHECK(error_code(popped.error()) == ErrorCode::CLOSED);
    CHECK(registered_calls(peer.session) == 0);
}


// Over TCP.

namespace {

Expected<Bytes> read_frame(BinaryInputStream& in)
{
    Bytes frame(MessageHeader::basic_size());
    LOGOS_TRY(size_t sz, in.read_fully(frame.data(), frame.size()));
    if (sz < frame.size()) {
        return make_error(ErrorCode::END_OF_FILE, "test peer: the stream ended inside a header");
    }
    uint32_t size;
    std::memcpy(&size, frame.data(), sizeof(size));
    frame.resize(size);
    LOGOS_TRY(size_t sz2, in.read_fully(frame.data() + MessageHeader::basic_size(), size - MessageHeader::basic_size()));
    if (sz2 < size - MessageHeader::basic_size()) {
        return make_error(ErrorCode::END_OF_FILE, "test peer: the stream ended inside a message");
    }
    return frame;
}

Expected<void> write_frame(BinaryOutputStream& out, const Bytes& frame) {
    LOGOS_TRY_VOID(out.write_fully(frame.data(), frame.size()));
    return {};
}

// An HRPC server and a client session to it over TCP in this process.
struct LocalTcpSession {
    PoolSharedPtr<st::EndpointRepository> endpoints = st::EndpointRepository::make();
    PoolSharedPtr<reactor::hrpc::TCPServer> server;
    PoolSharedPtr<st::Session> server_session;
    PoolSharedPtr<st::Session> client;
    fibers::fiber server_loop;
    fibers::fiber client_loop;

    void start()
    {
        server = require_value(reactor::hrpc::make_tcp_server(TCPServerSocketConfig::of_host("127.0.0.1", 0), endpoints));
        require_value(server->listen());

        fibers::fiber acceptor([&]() -> Expected<void> {
            LOGOS_TRY(server_session, server->new_session());
            return {};
        });
        client = require_value(reactor::hrpc::open_tcp_session(
            TCPClientSocketConfig::of_host("127.0.0.1", server->port()), st::EndpointRepository::make()));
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

}


TEST_CASE( "Over TCP, channel data after the response is delivered and the call stays until the channel ends" ) {
    auto socket = require_value(reactor::ServerSocket::create(reactor::IPAddress(127, 0, 0, 1), 0));
    require_value(socket.listen());

    // The peer answers first and sends the channel's messages and its close
    // after the response, once the client has seen the response.
    bool response_seen = false;
    fibers::fiber peer([&]() -> Expected<void> {
        LOGOS_TRY(auto data, socket.accept());
        LOGOS_TRY(auto conn, reactor::ServerSocketConnection::create(std::move(data)));
        auto in = conn.input();
        auto out = conn.output();

        LOGOS_TRY(auto start, read_frame(in));
        LOGOS_TRY_VOID(write_frame(out, start));
        LOGOS_TRY(auto call, read_frame(in));
        CallID id = call_id_of(call);

        LOGOS_TRY_VOID(write_frame(out, return_message(id, 5)));
        while (!response_seen) {
            sleep_ms(2);
        }
        for (int64_t c = 0; c < 5; c++) {
            LOGOS_TRY_VOID(write_frame(out, channel_message(MessageType::CONTEXT_CHANNEL_MESSAGE, id, 0, make_message(c, 100))));
        }
        LOGOS_TRY_VOID(write_frame(out, close_message(MessageType::CONTEXT_CLOSE_INPUT_CHANNEL, id, 0)));

        // The client's session close ends the connection.
        uint8_t byte;
        (void)in.read_fully(&byte, 1);
        return conn.close();
    });

    auto client = require_value(reactor::hrpc::open_tcp_session(
        TCPClientSocketConfig::of_host("127.0.0.1", socket.port()), st::EndpointRepository::make()));
    fibers::fiber loop([s = client]{ return s->handle_messages(); });

    auto rq = some_request();
    rq.set_input_channels(1);
    auto call = require_value(client->call(SOME_ENDPOINT, rq));
    auto rs = require_value(call->wait());
    CHECK(rs.result().value().as_i64().value() == 5);
    CHECK(registered_calls(client) == 1);
    response_seen = true;

    auto in = call->input_channel(0);
    Message msg;
    for (int64_t c = 0; c < 5; c++) {
        REQUIRE(require_value(in->pop(msg)));
        CHECK(seq_of(msg) == c);
    }
    CHECK_FALSE(require_value(in->pop(msg)));
    CHECK(registered_calls(client) == 0);

    require_value(client->close());
    require_value(loop.join());
    require_value(peer.join());
}


TEST_CASE( "Over TCP, a handler that returns without closing its output channel ends it" ) {
    LocalTcpSession s;
    s.endpoints->add_handler(SILENT, [](PoolSharedPtr<st::Context> ctx) -> Expected<Response> {
        // Two messages, no close.
        LOGOS_TRY_VOID(ctx->output_channel(0)->push(make_message(0, 10)));
        LOGOS_TRY_VOID(ctx->output_channel(0)->push(make_message(1, 10)));
        return Response::ok(2);
    });
    s.start();

    auto rq = Request::make();
    rq.set_input_channels(2);
    auto call = require_value(s.client->call(SILENT, rq));
    CHECK(require_value(call->wait()).result().value().as_i64().value() == 2);

    // On TCP the closes come before the response, so the call is released
    // with it.
    CHECK(registered_calls(s.client) == 0);

    Message msg;
    auto in = call->input_channel(0);
    REQUIRE(require_value(in->pop(msg)));
    CHECK(seq_of(msg) == 0);
    REQUIRE(require_value(in->pop(msg)));
    CHECK(seq_of(msg) == 1);
    CHECK_FALSE(require_value(in->pop(msg)));
    CHECK_FALSE(require_value(call->input_channel(1)->pop(msg)));
    s.stop();
}


TEST_CASE( "Over TCP, a cancelled handler's output channels end for the caller" ) {
    LocalTcpSession s;
    s.endpoints->add_handler(SILENT, [](PoolSharedPtr<st::Context> ctx) -> Expected<Response> {
        while (!ctx->is_cancelled()) {
            sleep_ms(2);
        }
        return Response::ok(ctx->is_cancelled());
    });
    s.start();

    auto rq = Request::make();
    rq.set_input_channels(1);
    auto call = require_value(s.client->call(SILENT, rq));
    require_value(call->cancel());
    CHECK(require_value(call->wait()).result().value().as_bool().value());

    Message msg;
    CHECK_FALSE(require_value(call->input_channel(0)->pop(msg)));
    CHECK(registered_calls(s.client) == 0);
    s.stop();
}
