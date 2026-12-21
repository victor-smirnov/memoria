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

// HRPC directly over QUIC (docs/hrpc-quic.md, "Order of work", step 6), for
// the client program run with --transport quic (skipped otherwise): call IDs
// that are stream IDs, flow control on stream credit, a stalled channel
// beside others, a response before its channel data, cancellation from
// either side with its codes, held streams and their limits, malformed
// preambles and frames, waiting for stream credit, HRPC and HTTP/3 on one
// UDP port, a port of its own. Steps 7 and 8: a flood test per limit (call
// streams, resets, undeclared channels, channel streams, huge declared
// sizes, a small partial budget, slow CALLs and messages, a stalled
// consumer that is not a slow peer, the write timeout), SESSION_DRAIN and
// HRPC_REFUSED on the wire, HRPC_VERSION_ERROR. The servers run in this process on free
// ports; a raw peer on QuicLib (RawPeer) speaks the wire where a test needs
// what the session would never send.

#include "hrpc_tests_common.hpp"
#include "hrpc_test_transport.hpp"

#include <memoria/hrpc/hrpc_impl_session.hpp>
#include <memoria/reactor/hrpc/quic.hpp>
#include <memoria/reactor/reactor.hpp>

#include <memoria/http/h3_client.hpp>
#include <memoria/http/server.hpp>

#include <memoria/quic/client.hpp>
#include <memoria/quic/server.hpp>

#include <chrono>
#include <cstring>
#include <deque>
#include <map>
#include <set>
#include <string>
#include <vector>

using namespace memoria;
using namespace memoria::hrpc;
using namespace std::chrono_literals;

using memoria::reactor::hrpc::QuicCode;
using memoria::reactor::hrpc::QuicServer;
using memoria::reactor::hrpc::QuicServerConfig;
using memoria::reactor::hrpc::QuicClientOptions;
using memoria::reactor::hrpc::QuicSessionOptions;
using memoria::reactor::hrpc::QuicSessionStats;

namespace {

constexpr UID256 ADD       = UID256{41ull, 42ull, 43ull, 44ull};
constexpr UID256 SINK      = UID256{45ull, 46ull, 47ull, 48ull};
constexpr UID256 STALL     = UID256{49ull, 50ull, 51ull, 52ull};
constexpr UID256 TWO_SINKS = UID256{53ull, 54ull, 55ull, 56ull};
constexpr UID256 SOURCE    = UID256{57ull, 58ull, 59ull, 60ull};
constexpr UID256 WAIT      = UID256{61ull, 62ull, 63ull, 64ull};
constexpr UID256 PUSHER    = UID256{65ull, 66ull, 67ull, 68ull};
constexpr UID256 CLOSER    = UID256{69ull, 70ull, 71ull, 72ull};
constexpr UID256 SLOW      = UID256{73ull, 74ull, 75ull, 76ull};
constexpr UID256 ON_CLIENT = UID256{77ull, 78ull, 79ull, 80ull};
constexpr UID256 COUNTED   = UID256{93ull, 94ull, 95ull, 96ull};
constexpr UID256 SIZE      = UID256{97ull, 98ull, 99ull, 100ull};
constexpr UID256 SLEEPER   = UID256{101ull, 102ull, 103ull, 104ull};

void sleep_ms(int ms) {
    fibers::this_fiber::sleep_for(std::chrono::milliseconds(ms));
}

bool skip_unless_quic()
{
    return !test_transport().is_quic();
}

Message text_message(int64_t seq, std::size_t len)
{
    Message msg = Message::empty();
    std::string text(len, static_cast<char>('a' + seq % 26));
    msg.set_data(format_u8("{}:{}", seq, text));
    return msg;
}

Request add_request(int64_t a, int64_t b)
{
    auto rq = Request::make();
    rq.set_parameter(ARG1, a);
    rq.set_parameter(ARG2, b);
    return rq;
}

int64_t result_i64(const Response& rs) {
    return rs.result().value().as_i64().value();
}

// What the handlers saw, for the checks.
struct Seen {
    int64_t sum{};
    int64_t count{};
    bool cancelled{};
    bool listener{};
    int handlers_done{};
    int64_t first_sink_done{};
    std::string push_error;
    int running{};
    int max_running{};
};
Seen seen;

// Pops every message of input channel `idx`: their count.
Expected<int64_t> drain(const PoolSharedPtr<st::InputChannel>& ch)
{
    Message msg;
    int64_t count = 0;
    while (true) {
        LOGOS_TRY(bool got, ch->pop(msg));
        if (!got) {
            return count;
        }
        count++;
    }
}

Expected<Response> add_handler(ContextPtr ctx)
{
    LOGOS_TRY(auto params, ctx->request().parameters());
    LOGOS_TRY(int64_t a, params.expect_i64(ARG1));
    LOGOS_TRY(int64_t b, params.expect_i64(ARG2));
    return Response::ok(a + b);
}

// Counts the messages of its input channel.
Expected<Response> sink_handler(ContextPtr ctx)
{
    LOGOS_TRY(int64_t n, drain(ctx->input_channel(0)));
    seen.count = n;
    seen.handlers_done++;
    return Response::ok(n);
}

// Reads nothing for ARG1 ms, then counts.
Expected<Response> stall_handler(ContextPtr ctx)
{
    LOGOS_TRY(auto params, ctx->request().parameters());
    LOGOS_TRY(int64_t ms, params.expect_i64(ARG1));
    sleep_ms(static_cast<int>(ms));
    LOGOS_TRY(int64_t n, drain(ctx->input_channel(0)));
    return Response::ok(n);
}

// Channel 1 first, to its end, then channel 0.
Expected<Response> two_sinks_handler(ContextPtr ctx)
{
    LOGOS_TRY(int64_t second, drain(ctx->input_channel(1)));
    seen.first_sink_done = second;
    LOGOS_TRY(int64_t first, drain(ctx->input_channel(0)));
    return Response::ok(first + second);
}

// Pushes ARG1 small messages to its output channel and returns at once.
Expected<Response> source_handler(ContextPtr ctx)
{
    LOGOS_TRY(auto params, ctx->request().parameters());
    LOGOS_TRY(int64_t n, params.expect_i64(ARG1));
    auto out = ctx->output_channel(0);
    for (int64_t c = 0; c < n; c++) {
        LOGOS_TRY_VOID(out->push(text_message(c, 10)));
    }
    return Response::ok(n);
}

// Waits until it is cancelled (at most 5 s), in pop() (ARG1 0) or in a
// loop that computes (ARG1 1).
Expected<Response> wait_handler(ContextPtr ctx)
{
    LOGOS_TRY(auto params, ctx->request().parameters());
    LOGOS_TRY(int64_t mode, params.expect_i64(ARG1));
    seen.listener = false;
    ctx->set_cancel_listener([] { seen.listener = true; });
    if (mode == 0) {
        // A cancelled call's input ends in an error (M-R20), not clean.
        auto n = drain(ctx->input_channel(0));
        if (n || !ctx->is_cancelled()) {
            return make_error(ErrorCode::INTERNAL, "the input of a call not cancelled ended: {}",
                              n ? std::string("clean") : describe(n.error()));
        }
    }
    else {
        auto until = std::chrono::steady_clock::now() + 5s;
        while (!ctx->is_cancelled() && std::chrono::steady_clock::now() < until) {
            sleep_ms(2);
        }
    }
    seen.cancelled = ctx->is_cancelled();
    seen.handlers_done++;
    return Response::ok(ctx->is_cancelled());
}

// Pushes 1 KiB messages until its push fails or it is cancelled.
Expected<Response> pusher_handler(ContextPtr ctx)
{
    auto out = ctx->output_channel(0);
    int64_t pushed = 0;
    auto until = std::chrono::steady_clock::now() + 5s;
    while (!ctx->is_cancelled() && std::chrono::steady_clock::now() < until) {
        auto r = out->push(text_message(pushed, 1024));
        if (!r) {
            seen.push_error = to_string(r.error());
            break;
        }
        pushed++;
    }
    seen.cancelled = ctx->is_cancelled();
    seen.handlers_done++;
    return Response::ok(pushed);
}

// Closes its input channel at once and returns.
Expected<Response> closer_handler(ContextPtr ctx)
{
    LOGOS_TRY_VOID(ctx->input_channel(0)->close());
    sleep_ms(100);
    return Response::ok(true);
}

Expected<Response> slow_handler(ContextPtr ctx)
{
    sleep_ms(100);
    seen.handlers_done++;
    return Response::ok(true);
}

// Counts the handlers that run at once, each for 50 ms.
Expected<Response> counted_handler(ContextPtr ctx)
{
    seen.running++;
    seen.max_running = std::max(seen.max_running, seen.running);
    sleep_ms(50);
    seen.running--;
    seen.handlers_done++;
    return Response::ok(true);
}

// The length of its string parameter ARG1.
Expected<Response> size_handler(ContextPtr ctx)
{
    LOGOS_TRY(auto params, ctx->request().parameters());
    auto value = params.get(ARG1);
    if (!value || !value->as_str()) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "no string");
    }
    return Response::ok(static_cast<int64_t>(value->as_str()->size()));
}

// Sleeps ARG1 ms.
Expected<Response> sleeper_handler(ContextPtr ctx)
{
    LOGOS_TRY(auto params, ctx->request().parameters());
    LOGOS_TRY(int64_t ms, params.expect_i64(ARG1));
    seen.running++;
    sleep_ms(static_cast<int>(ms));
    seen.running--;
    seen.handlers_done++;
    return Response::ok(ms);
}

PoolSharedPtr<st::EndpointRepository> server_endpoints()
{
    auto endpoints = st::EndpointRepository::make();
    endpoints->add_handler(ADD, add_handler);
    endpoints->add_handler(SINK, sink_handler);
    endpoints->add_handler(STALL, stall_handler);
    endpoints->add_handler(TWO_SINKS, two_sinks_handler);
    endpoints->add_handler(SOURCE, source_handler);
    endpoints->add_handler(WAIT, wait_handler);
    endpoints->add_handler(PUSHER, pusher_handler);
    endpoints->add_handler(CLOSER, closer_handler);
    endpoints->add_handler(SLOW, slow_handler);
    endpoints->add_handler(COUNTED, counted_handler);
    endpoints->add_handler(SIZE, size_handler);
    endpoints->add_handler(SLEEPER, sleeper_handler);
    return endpoints;
}

std::string code_of(const Expected<void>& r) {
    return r ? std::string("ok") : std::string(to_string(error_code(r.error())));
}

// A server in this process, its sessions each in a fiber of its own.
struct LocalServer {
    PoolSharedPtr<QuicServer> server;
    std::vector<PoolSharedPtr<st::Session>> sessions;
    std::vector<std::string> results;
    std::vector<std::string> errors;
    std::vector<fibers::fiber> loops;
    fibers::fiber acceptor;

    explicit LocalServer(QuicServerConfig config, std::shared_ptr<reactor::hrpc::QuicSharedPort> shared = nullptr)
    {
        server = require_value(reactor::hrpc::make_quic_server(std::move(config), server_endpoints(), shared));
        require_value(server->listen());
        acceptor = fibers::fiber([this] {
            while (true) {
                auto session = server->new_session();
                if (!session) {
                    break;
                }
                sessions.push_back(*session);
                loops.emplace_back([this, s = *session] {
                    auto r = s->handle_messages();
                    results.push_back(code_of(r));
                    if (!r) {
                        errors.push_back(to_string(r.error()));
                    }
                });
            }
        });
    }

    ~LocalServer() {
        stop();
    }

    uint16_t port() const {return server->port();}

    QuicSessionStats stats(std::size_t i = 0) const {
        return reactor::hrpc::quic_session_stats(sessions.at(i)).value();
    }

    void stop()
    {
        if (!acceptor.joinable()) {
            return;
        }
        require_value(server->stop(1s));
        (void)acceptor.join();
        for (auto& l: loops) {
            if (l.joinable()) {
                (void)l.join();
            }
        }
    }
};

QuicServerConfig server_config(QuicSessionOptions session = {})
{
    QuicServerConfig config = test_quic_server_config(0);
    config.session = session;
    return config;
}

// A session to `port` with its loop.
struct LocalClient {
    PoolSharedPtr<st::EndpointRepository> endpoints = st::EndpointRepository::make();
    PoolSharedPtr<st::Session> session;
    fibers::fiber loop;
    std::string result;

    LocalClient(uint16_t port, QuicSessionOptions options = {})
    {
        endpoints->add_handler(ON_CLIENT, add_handler);
        QuicClientOptions o = test_quic_client_options(port);
        o.session = options;
        session = require_value(reactor::hrpc::open_quic_session(o, endpoints));
        loop = fibers::fiber([this] {
            result = code_of(session->handle_messages());
        });
    }

    ~LocalClient() {
        close();
    }

    QuicSessionStats stats() const {
        return reactor::hrpc::quic_session_stats(session).value();
    }

    void close()
    {
        if (loop.joinable()) {
            (void)session->close();
            (void)loop.join();
        }
    }
};

// Waits until `pred` holds, at most `timeout`.
template <typename Pred>
bool eventually(Pred pred, std::chrono::milliseconds timeout = 3s)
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


// ---------------------------------------------------------------- the raw peer

using Bytes = std::vector<uint8_t>;

// A message as the session frames it: the header, its optional fields, the
// document.
Bytes frame(MessageType type, CallID call_id, ChannelCode code, uint32_t optionals, const Doc& doc,
            const std::function<void(MessageHeader&)>& extra = {})
{
    std::size_t header_size = MessageHeader::header_size_for(optionals);
    auto imm = memoria::hrpc::detail::writ_must(
        logos::writ::compactify(doc, logos::writ::CompactifyOpts{.front = header_size}), "test frame");
    auto data = *imm.framed_span();
    MessageHeader* header = new (data.data()) MessageHeader(optionals);
    header->set_message_size(static_cast<uint32_t>(data.size()));
    header->set_message_type(type);
    header->set_call_id(call_id);
    header->set_channel_code(code);
    if (extra) {
        extra(*header);
    }
    return Bytes(data.begin(), data.end());
}

Bytes session_start(uint64_t version = PROTOCOL_VERSION.value())
{
    auto meta = ConnectionMetadata::make();
    meta.set_channel_buffer_size(64 * 1024);
    meta.set_features(SESSION_FEATURES);
    return frame(MessageType::SESSION_START, version, 0, 0, meta.doc());
}

Bytes call_frame(CallID call_id, const UID256& endpoint, Request rq)
{
    return frame(MessageType::CALL, call_id, 0, HeaderOptF::ENDPOINT_ID | 0, rq.doc(), [&](MessageHeader& h) {
        h.set_opt_endpoint_id(endpoint);
    });
}

Bytes channel_frame(MessageType type, CallID call_id, ChannelCode code, int64_t seq)
{
    return frame(type, call_id, code, 0, text_message(seq, 10).doc());
}

Bytes preamble(uint8_t type, ChannelCode code, CallID call_id)
{
    Bytes p(16, 0);
    p[0] = type;
    wire::store_le<uint16_t>(p.data() + 2, code);
    wire::store_le<uint64_t>(p.data() + 8, call_id);
    return p;
}

Bytes operator+(Bytes a, const Bytes& b)
{
    a.insert(a.end(), b.begin(), b.end());
    return a;
}

// What one direction of a stream sends: pieces that ngtcp2 points into
// until they are acknowledged.
struct OutBuffer {
    std::deque<Bytes> pieces;
    uint64_t front{0};
    uint64_t sent{0};
    uint64_t end{0};
    bool fin{false};
    bool fin_sent{false};

    void push(const Bytes& bytes) {
        if (!bytes.empty()) {
            pieces.push_back(bytes);
            end += bytes.size();
        }
    }
    bool pending() const noexcept {return sent < end || (fin && !fin_sent);}

    std::size_t unsent(ngtcp2_vec* vec, std::size_t n) const noexcept
    {
        std::size_t count = 0;
        uint64_t offset = front;
        for (const Bytes& p: pieces) {
            uint64_t p_end = offset + p.size();
            if (count < n && p_end > sent) {
                uint64_t skip = sent > offset ? sent - offset : 0;
                vec[count].base = const_cast<uint8_t*>(p.data()) + skip;
                vec[count].len = static_cast<std::size_t>(p.size() - skip);
                count++;
            }
            offset = p_end;
        }
        return count;
    }
    void written(uint64_t bytes) noexcept {
        sent += bytes;
        if (fin && sent == end) {
            fin_sent = true;
        }
    }
    void acked(uint64_t bytes) noexcept {
        uint64_t to = front + bytes;
        while (!pieces.empty() && front + pieces.front().size() <= to) {
            front += pieces.front().size();
            pieces.pop_front();
        }
    }
};

// A QUIC application that sends what the test says and records what comes:
// each stream's bytes, its FIN, a reset's code, its close and code.
class RawApp final: public quic::QuicApplication {
public:
    struct Stream {
        OutBuffer out;
        Bytes in;
        bool in_fin{false};
        bool blocked{false};
        bool shut{false};
        bool reset{false};
        uint64_t reset_code{};
        bool closed{false};
        bool close_code_set{false};
        uint64_t close_code{};
        // MAX_STREAM_DATA frames the server sent for this stream.
        int extended{0};
    };
    std::map<int64_t, Stream> streams;
    quic::QuicConnection* c{};
    bool ended{false};
    // Gives the peer no credit back: a reader that never reads.
    bool hold_credit{false};

    int start() noexcept override {return 0;}

    int recv_stream_data(uint32_t flags, int64_t id, std::span<const uint8_t> data) noexcept override
    {
        Stream& s = streams[id];
        s.in.insert(s.in.end(), data.begin(), data.end());
        if (flags & NGTCP2_STREAM_DATA_FLAG_FIN) {
            s.in_fin = true;
        }
        if (!hold_credit) {
            ngtcp2_conn_extend_max_stream_offset(c->conn(), id, data.size());
            ngtcp2_conn_extend_max_offset(c->conn(), data.size());
        }
        return 0;
    }
    int acked_stream_data(int64_t id, uint64_t bytes) noexcept override {
        streams[id].out.acked(bytes);
        return 0;
    }
    int stream_close(uint32_t flags, int64_t id, uint64_t code) noexcept override
    {
        Stream& s = streams[id];
        s.closed = true;
        s.close_code_set = flags & NGTCP2_STREAM_CLOSE_FLAG_APP_ERROR_CODE_SET;
        s.close_code = code;
        return 0;
    }
    int stream_reset(int64_t id, uint64_t, uint64_t code) noexcept override
    {
        Stream& s = streams[id];
        s.reset = true;
        s.reset_code = code;
        return 0;
    }
    int extend_max_stream_data(int64_t id, uint64_t) noexcept override {
        streams[id].blocked = false;
        streams[id].extended++;
        c->kick();
        return 0;
    }
    ngtcp2_ssize next_data(int64_t& stream_id, bool& fin, ngtcp2_vec* vec, std::size_t veccnt) noexcept override
    {
        for (auto& [id, s]: streams) {
            if (s.blocked || s.shut || !s.out.pending()) {
                continue;
            }
            stream_id = id;
            std::size_t n = s.out.unsent(vec, veccnt);
            uint64_t given = 0;
            for (std::size_t i = 0; i < n; i++) {
                given += vec[i].len;
            }
            fin = s.out.fin && s.out.sent + given == s.out.end;
            return static_cast<ngtcp2_ssize>(n);
        }
        stream_id = -1;
        return 0;
    }
    int data_written(int64_t id, uint64_t bytes) noexcept override {
        streams[id].out.written(bytes);
        return 0;
    }
    int stream_blocked(int64_t id) noexcept override {
        streams[id].blocked = true;
        return 0;
    }
    int stream_shut_wr(int64_t id) noexcept override {
        streams[id].shut = true;
        return 0;
    }
    void cancel_all(std::string_view) noexcept override {
        ended = true;
    }

    void write(int64_t id, const Bytes& bytes, bool fin = false)
    {
        Stream& s = streams[id];
        s.out.push(bytes);
        if (fin) {
            s.out.fin = true;
        }
        c->kick();
    }
};

// A raw client: a QUIC connection of ALPN hrpc/1 with a RawApp.
struct RawPeer {
    std::unique_ptr<RawApp> app = std::make_unique<RawApp>();
    std::unique_ptr<quic::QuicClientConnection> quic;

    explicit RawPeer(uint16_t port)
    {
        QuicClientOptions o = test_quic_client_options(port);
        o.quic.handshake_timeout = 3s;
        quic = require_value(quic::QuicClientConnection::start(o.address, o.port, std::move(o.quic),
                                                               reactor::hrpc::quic_application_info({}), *app));
        app->c = quic.get();
        require_value(quic->wait_connected());
    }

    ~RawPeer() {
        quic.reset();
    }

    int64_t open(bool bidi)
    {
        int64_t id = try_open(bidi);
        REQUIRE(id >= 0);
        return id;
    }

    // -1 when the server's stream credit does not allow another.
    int64_t try_open(bool bidi)
    {
        int64_t id = -1;
        int rv = bidi ? ngtcp2_conn_open_bidi_stream(quic->conn(), &id, nullptr)
                      : ngtcp2_conn_open_uni_stream(quic->conn(), &id, nullptr);
        if (rv != 0) {
            return -1;
        }
        app->streams[id];
        return id;
    }

    // A control stream with the session start.
    int64_t start_session()
    {
        int64_t id = open(false);
        app->write(id, preamble(0, 0, 0) + session_start());
        return id;
    }

    void reset(int64_t id, QuicCode code)
    {
        ngtcp2_conn_shutdown_stream_write(quic->conn(), 0, id, static_cast<uint64_t>(code));
        app->streams[id].shut = true;
        quic->kick();
    }

    RawApp::Stream& stream(int64_t id) {return app->streams[id];}

    bool wait_ended(std::chrono::milliseconds timeout = 3s) {return quic->wait_ended(timeout);}
};

// The message types of the frames in `bytes` (a stream's data).
std::vector<MessageType> frame_types(const Bytes& bytes, std::size_t from = 0)
{
    std::vector<MessageType> types;
    std::size_t pos = from;
    while (pos + MessageHeader::basic_size() <= bytes.size()) {
        MessageHeader h;
        std::memcpy(&h, bytes.data() + pos, sizeof(h));
        if (h.message_size() < MessageHeader::basic_size() || pos + h.message_size() > bytes.size()) {
            break;
        }
        types.push_back(h.message_type());
        pos += h.message_size();
    }
    return types;
}

uint64_t code(QuicCode c) {return static_cast<uint64_t>(c);}

}


TEST_CASE( "QUIC: call IDs are the stream IDs, 0 first, and the server calls the client on its own" ) {
    if (skip_unless_quic()) {
        SKIP("--transport quic only");
    }
    LocalServer server(server_config());
    LocalClient client(server.port());

    auto first = require_value(client.session->call(ADD, add_request(2, 3)));
    CHECK(first->call_id() == 0);
    CHECK(result_i64(require_value(first->wait())) == 5);
    auto second = require_value(client.session->call(ADD, add_request(4, 5)));
    CHECK(second->call_id() == 4);
    CHECK(result_i64(require_value(second->wait())) == 9);

    // The server's calls are on its own streams: 1, 5, ...
    REQUIRE(eventually([&] { return server.sessions.size() == 1; }));
    auto back = require_value(server.sessions[0]->call(ON_CLIENT, add_request(10, 20)));
    CHECK(back->call_id() == 1);
    CHECK(result_i64(require_value(back->wait())) == 30);

    auto peer = dynamic_cast<st::HRPCSessionImpl&>(*client.session).peer();
    CHECK(std::string_view(peer).starts_with("quic 127.0.0.1:"));
}


TEST_CASE( "QUIC: a stalled consumer holds the producer at the stream window" ) {
    if (skip_unless_quic()) {
        SKIP("--transport quic only");
    }
    LocalServer server(server_config());
    LocalClient client(server.port());

    auto rq = Request::make();
    rq.set_output_channels(1);
    rq.set_parameter(ARG1, 300);      // the handler reads nothing for 300 ms
    auto call = require_value(client.session->call(STALL, rq));
    auto out = call->output_channel(0);

    constexpr int64_t MESSAGES = 400;     // about 420 KiB, several windows
    int64_t pushed = 0;
    fibers::fiber producer([&] {
        for (int64_t c = 0; c < MESSAGES; c++) {
            require_value(out->push(text_message(c, 1024)));
            pushed++;
        }
        require_value(out->close());
    });

    sleep_ms(200);
    // The window is 64 KiB: about 60 messages of 1 KiB, and one more that
    // waits, are out; the rest wait for the consumer.
    int64_t during_stall = pushed;
    CHECK(during_stall > 10);
    CHECK(during_stall < 80);

    auto rs = require_value(call->wait());
    (void)producer.join();
    CHECK(result_i64(rs) == MESSAGES);

    REQUIRE(server.sessions.size() == 1);
    auto st = server.stats();
    CHECK(st.max_unread_channel_bytes <= 64 * 1024);
    CHECK(st.max_unread_channel_bytes > 32 * 1024);
    CHECK(client.stats().credit_waits >= 1);
}


TEST_CASE( "QUIC: a stalled channel holds back neither its call's other channel nor other calls" ) {
    if (skip_unless_quic()) {
        SKIP("--transport quic only");
    }
    LocalServer server(server_config());
    LocalClient client(server.port());
    seen = {};

    auto rq = Request::make();
    rq.set_output_channels(2);
    auto call = require_value(client.session->call(TWO_SINKS, rq));

    // Channel 0 is read only after channel 1 has ended: it fills its window
    // and its producer waits.
    bool first_done = false;
    fibers::fiber stalled([&] {
        for (int64_t c = 0; c < 300; c++) {
            require_value(call->output_channel(0)->push(text_message(c, 1024)));
        }
        require_value(call->output_channel(0)->close());
        first_done = true;
    });
    sleep_ms(50);
    CHECK(!first_done);

    // Channel 1 runs at full speed beside it: more than its window.
    for (int64_t c = 0; c < 300; c++) {
        require_value(call->output_channel(1)->push(text_message(c, 1024)));
    }
    require_value(call->output_channel(1)->close());

    // Other calls meanwhile.
    for (int i = 0; i < 20; i++) {
        auto other = require_value(client.session->call(ADD, add_request(i, 1)));
        CHECK(result_i64(require_value(other->wait())) == i + 1);
    }

    CHECK(eventually([&] { return seen.first_sink_done == 300; }));
    auto rs = require_value(call->wait());
    (void)stalled.join();
    CHECK(result_i64(rs) == 600);
}


TEST_CASE( "QUIC: a response before the channel data, the data still comes" ) {
    if (skip_unless_quic()) {
        SKIP("--transport quic only");
    }
    LocalServer server(server_config());
    LocalClient client(server.port());

    for (int round = 0; round < 20; round++)
    {
        auto rq = Request::make();
        rq.set_input_channels(1);
        rq.set_parameter(ARG1, 50);
        auto call = require_value(client.session->call(SOURCE, rq));
        // The response first: the channel's messages may arrive after it.
        auto rs = require_value(call->wait());
        CHECK(result_i64(rs) == 50);
        CHECK(require_value(drain(call->input_channel(0))) == 50);
    }
    // Every call was released with its last channel's end.
    auto& impl = dynamic_cast<st::HRPCSessionBase&>(*client.session);
    CHECK(eventually([&] { return impl.registered_calls() == 0; }));
}


TEST_CASE( "QUIC: the caller cancels; the handler learns at once and still answers" ) {
    if (skip_unless_quic()) {
        SKIP("--transport quic only");
    }
    LocalServer server(server_config());
    LocalClient client(server.port());

    SECTION("while the handler waits in pop()") {
        seen = {};
        auto rq = Request::make();
        rq.set_output_channels(1);
        rq.set_parameter(ARG1, 0);
        auto call = require_value(client.session->call(WAIT, rq));
        require_value(call->output_channel(0)->push(text_message(1, 10)));
        sleep_ms(30);
        require_value(call->cancel());
        auto rs = require_value(call->wait());
        CHECK(rs.status_code() == StatusCode::OK);
        CHECK(rs.result().value().as_bool().value() == true);
        CHECK(seen.listener);
        // The caller's channel was reset with the call: a push fails.
        CHECK(!call->output_channel(0)->push(text_message(2, 10)));
    }
    SECTION("while the handler computes") {
        seen = {};
        auto rq = Request::make();
        rq.set_parameter(ARG1, 1);
        auto call = require_value(client.session->call(WAIT, rq));
        sleep_ms(30);
        auto t0 = std::chrono::steady_clock::now();
        require_value(call->cancel());
        auto rs = require_value(call->wait());
        auto took = std::chrono::steady_clock::now() - t0;
        CHECK(rs.result().value().as_bool().value() == true);
        CHECK(took < 1s);
        CHECK(seen.listener);
    }
    SECTION("while the handler waits in push()") {
        seen = {};
        auto rq = Request::make();
        rq.set_input_channels(1);
        auto call = require_value(client.session->call(PUSHER, rq));
        // Nothing is read: the handler's push waits at the window.
        sleep_ms(100);
        require_value(call->cancel());
        auto rs = require_value(call->wait());
        CHECK(rs.status_code() == StatusCode::OK);
        CHECK(eventually([&] { return seen.handlers_done == 1; }));
        CHECK(seen.cancelled);
        CHECK(result_i64(rs) > 10);
    }
    // The call stream credit came back: more calls run.
    for (int i = 0; i < 5; i++) {
        auto c = require_value(client.session->call(ADD, add_request(i, i)));
        CHECK(result_i64(require_value(c->wait())) == 2 * i);
    }
}


TEST_CASE( "QUIC: cancels and closes carry their codes on the wire" ) {
    if (skip_unless_quic()) {
        SKIP("--transport quic only");
    }
    LocalServer server(server_config());

    SECTION("a raw caller's RESET_STREAM HRPC_CANCELLED cancels the handler, which answers") {
        seen = {};
        RawPeer peer(server.port());
        peer.start_session();
        int64_t call = peer.open(true);
        auto rq = Request::make();
        rq.set_parameter(ARG1, 1);
        peer.app->write(call, call_frame(static_cast<CallID>(call), WAIT, rq));
        REQUIRE(eventually([&] { return peer.stream(call).out.front == peer.stream(call).out.end; }));
        peer.reset(call, QuicCode::CANCELLED);
        REQUIRE(eventually([&] { return peer.stream(call).in_fin; }));
        CHECK(seen.cancelled);
        auto types = frame_types(peer.stream(call).in);
        CHECK(types == std::vector<MessageType>{MessageType::RETURN});
    }
    SECTION("a receiver that closes its input channel stops the stream with HRPC_CHANNEL_CLOSED") {
        RawPeer peer(server.port());
        peer.start_session();
        int64_t call = peer.open(true);
        auto rq = Request::make();
        rq.set_output_channels(1);
        peer.app->write(call, call_frame(static_cast<CallID>(call), CLOSER, rq));
        int64_t ch = peer.open(false);
        Bytes data = preamble(1, 0, static_cast<CallID>(call));
        for (int i = 0; i < 10; i++) {
            data = data + channel_frame(MessageType::CALL_CHANNEL_MESSAGE, static_cast<CallID>(call), 0, i);
        }
        peer.app->write(ch, data);
        // ngtcp2 answers STOP_SENDING with its RESET_STREAM; the stream
        // closes with the receiver's code.
        CHECK(eventually([&] { return peer.stream(ch).closed; }));
        CHECK(peer.stream(ch).close_code_set);
        CHECK(peer.stream(ch).close_code == code(QuicCode::CHANNEL_CLOSED));
        CHECK(eventually([&] { return peer.stream(call).in_fin; }));
    }
    SECTION("over the session: the sender's push is CLOSED") {
        LocalClient client(server.port());
        auto rq = Request::make();
        rq.set_output_channels(1);
        auto call = require_value(client.session->call(CLOSER, rq));
        auto out = call->output_channel(0);
        bool closed = eventually([&] {
            auto r = out->push(text_message(1, 10));
            return !r && has_error_code(r.error(), ErrorCode::CLOSED);
        });
        CHECK(closed);
        CHECK(require_value(call->wait()).status_code() == StatusCode::OK);
    }
}


namespace {

// A server of raw applications that answers every call stream by resetting
// it with `code`, after the session start.
struct ResettingServer {
    struct App final: public quic::QuicApplication {
        RawApp raw;
        uint64_t code;
        uint64_t version;
        int64_t control{-1};
        explicit App(quic::QuicConnection& c, uint64_t code, uint64_t version): code(code), version(version) {raw.c = &c;}
        int start() noexcept override {
            ngtcp2_conn_open_uni_stream(raw.c->conn(), &control, nullptr);
            raw.write(control, preamble(0, 0, 0) + session_start(version));
            return 0;
        }
        int recv_stream_data(uint32_t flags, int64_t id, std::span<const uint8_t> data) noexcept override {
            raw.recv_stream_data(flags, id, data);
            if (ngtcp2_is_bidi_stream(id)) {
                ngtcp2_conn_shutdown_stream_write(raw.c->conn(), 0, id, code);
                raw.c->kick();
            }
            return 0;
        }
        int acked_stream_data(int64_t id, uint64_t b) noexcept override {return raw.acked_stream_data(id, b);}
        int extend_max_stream_data(int64_t id, uint64_t m) noexcept override {return raw.extend_max_stream_data(id, m);}
        ngtcp2_ssize next_data(int64_t& id, bool& fin, ngtcp2_vec* v, std::size_t n) noexcept override {
            return raw.next_data(id, fin, v, n);
        }
        int data_written(int64_t id, uint64_t b) noexcept override {return raw.data_written(id, b);}
        int stream_blocked(int64_t id) noexcept override {return raw.stream_blocked(id);}
        int stream_shut_wr(int64_t id) noexcept override {return raw.stream_shut_wr(id);}
    };

    std::unique_ptr<quic::QuicServer> server;

    // `version`: the protocol version of its SESSION_START.
    explicit ResettingServer(QuicCode code, uint64_t version = PROTOCOL_VERSION.value())
    {
        quic::QuicRegistry registry;
        uint64_t c = static_cast<uint64_t>(code);
        require_value(registry.add({reactor::hrpc::quic_application_info({}), [c, version](quic::QuicConnection& conn) {
            return std::unique_ptr<quic::QuicApplication>(new App(conn, c, version));
        }}));
        quic::QuicConfig config = test_quic_server_config(0).quic;
        server = require_value(quic::QuicServer::start(config, std::move(registry)));
    }
    ~ResettingServer() {
        (void)server->stop(0ms);
    }
};

}


namespace {

// A server of raw applications that records what comes and answers nothing
// but the session start.
struct RecordingServer {
    struct App final: public quic::QuicApplication {
        RawApp& raw;
        int64_t control{-1};
        explicit App(quic::QuicConnection& c, RawApp& r): raw(r) {raw.c = &c;}
        int start() noexcept override {
            ngtcp2_conn_open_uni_stream(raw.c->conn(), &control, nullptr);
            raw.write(control, preamble(0, 0, 0) + session_start());
            return 0;
        }
        int recv_stream_data(uint32_t flags, int64_t id, std::span<const uint8_t> data) noexcept override {
            return raw.recv_stream_data(flags, id, data);
        }
        int acked_stream_data(int64_t id, uint64_t b) noexcept override {return raw.acked_stream_data(id, b);}
        int stream_close(uint32_t f, int64_t id, uint64_t c) noexcept override {return raw.stream_close(f, id, c);}
        int stream_reset(int64_t id, uint64_t s, uint64_t c) noexcept override {return raw.stream_reset(id, s, c);}
        int extend_max_stream_data(int64_t id, uint64_t m) noexcept override {return raw.extend_max_stream_data(id, m);}
        ngtcp2_ssize next_data(int64_t& id, bool& fin, ngtcp2_vec* v, std::size_t n) noexcept override {
            return raw.next_data(id, fin, v, n);
        }
        int data_written(int64_t id, uint64_t b) noexcept override {return raw.data_written(id, b);}
        int stream_blocked(int64_t id) noexcept override {return raw.stream_blocked(id);}
        int stream_shut_wr(int64_t id) noexcept override {return raw.stream_shut_wr(id);}
    };

    RawApp raw;
    std::unique_ptr<quic::QuicServer> server;

    RecordingServer()
    {
        quic::QuicRegistry registry;
        require_value(registry.add({reactor::hrpc::quic_application_info({}), [this](quic::QuicConnection& conn) {
            return std::unique_ptr<quic::QuicApplication>(new App(conn, raw));
        }}));
        server = require_value(quic::QuicServer::start(test_quic_server_config(0).quic, std::move(registry)));
    }
    ~RecordingServer() {
        (void)server->stop(0ms);
    }
};

Bytes cancel_frame(CallID call_id)
{
    Bytes b(MessageHeader::basic_size(), 0);
    MessageHeader* h = new (b.data()) MessageHeader();
    h->set_message_size(MessageHeader::basic_size());
    h->set_message_type(MessageType::CANCEL_CALL);
    h->set_call_id(call_id);
    return b;
}

}


// Step 11: the caller's side of a call stream ends with its CALL, and a
// cancel goes on the control stream (docs/hrpc-quic.md, "Cancellation and
// error codes", as built in step 11).
TEST_CASE( "QUIC: the CALL carries the caller's FIN, and a cancel goes on the control stream" ) {
    if (skip_unless_quic()) {
        SKIP("--transport quic only");
    }
    SECTION("our caller: FIN with the CALL, CANCEL_CALL on its control stream, the call stream not reset") {
        RecordingServer server;
        LocalClient client(server.server->port());
        auto rq = Request::make();
        rq.set_parameter(ARG1, 1);
        auto call = require_value(client.session->call(WAIT, rq));
        CHECK(call->call_id() == 0);
        auto& s0 = server.raw.streams[0];
        REQUIRE(eventually([&] { return s0.in_fin; }));
        CHECK(frame_types(s0.in) == std::vector<MessageType>{MessageType::CALL});
        require_value(call->cancel());
        // The client's control stream is its first unidirectional one, 2.
        auto& control = server.raw.streams[2];
        REQUIRE(eventually([&] {
            auto types = frame_types(control.in, 16);
            return types.size() == 2 && types[1] == MessageType::CANCEL_CALL;
        }));
        MessageHeader start, cancel;
        std::memcpy(&start, control.in.data() + 16, sizeof(start));
        std::memcpy(&cancel, control.in.data() + 16 + start.message_size(), sizeof(cancel));
        CHECK(cancel.call_id() == 0);
        sleep_ms(30);
        CHECK(!s0.reset);
        client.close();
    }

    LocalServer server(server_config());
    SECTION("a raw caller's CALL with FIN and a CANCEL_CALL on the control stream: the handler learns, and answers") {
        seen = {};
        RawPeer peer(server.port());
        int64_t control = peer.start_session();
        int64_t call = peer.open(true);
        auto rq = Request::make();
        rq.set_parameter(ARG1, 1);
        peer.app->write(call, call_frame(static_cast<CallID>(call), WAIT, rq), true);
        REQUIRE(eventually([&] { return peer.stream(call).out.front == peer.stream(call).out.end; }));
        sleep_ms(20);
        auto t0 = std::chrono::steady_clock::now();
        peer.app->write(control, cancel_frame(static_cast<CallID>(call)));
        REQUIRE(eventually([&] { return peer.stream(call).in_fin; }));
        CHECK(std::chrono::steady_clock::now() - t0 < 1s);
        CHECK(seen.cancelled);
        CHECK(seen.listener);
        CHECK(frame_types(peer.stream(call).in) == std::vector<MessageType>{MessageType::RETURN});
        CHECK(!peer.wait_ended(50ms));
    }
    SECTION("a cancel that comes before its CALL waits for the call") {
        seen = {};
        RawPeer peer(server.port());
        int64_t control = peer.start_session();
        int64_t first = peer.open(true);        // 0: its CALL comes last
        int64_t second = peer.open(true);       // 4: a whole call, answered
        peer.app->write(second, call_frame(static_cast<CallID>(second), ADD, add_request(1, 2)), true);
        REQUIRE(eventually([&] { return frame_types(peer.stream(second).in).size() == 1; }));
        peer.app->write(control, cancel_frame(static_cast<CallID>(first)));
        sleep_ms(50);
        auto rq = Request::make();
        rq.set_parameter(ARG1, 1);              // computes until cancelled, at most 5 s
        auto t0 = std::chrono::steady_clock::now();
        peer.app->write(first, call_frame(static_cast<CallID>(first), WAIT, rq), true);
        REQUIRE(eventually([&] { return peer.stream(first).in_fin; }));
        CHECK(std::chrono::steady_clock::now() - t0 < 1s);
        CHECK(seen.cancelled);
        CHECK(frame_types(peer.stream(first).in) == std::vector<MessageType>{MessageType::RETURN});
        // A cancel of a call that has completed does nothing.
        peer.app->write(control, cancel_frame(static_cast<CallID>(second)));
        CHECK(!peer.wait_ended(100ms));
    }
    SECTION("a cancel naming a call the peer cannot have made closes the connection with HRPC_PROTOCOL_ERROR") {
        for (CallID bad: {CallID{1}, CallID{2}, CallID{4 * 1000}})
        {
            RawPeer peer(server.port());
            int64_t control = peer.start_session();
            peer.app->write(control, cancel_frame(bad));
            REQUIRE(peer.wait_ended());
            CHECK(peer.quic->closed_by_application());
            CHECK(peer.quic->close_error_code() == code(QuicCode::PROTOCOL_ERROR));
        }
    }
}


// Step 11: a call costs one packet each way at the server. The call credit
// rides with the RETURN, the caller's FIN with the CALL, and the ACKs with
// the data. Packets do not depend on the machine's load; the bound leaves
// room for a retransmission now and then.
TEST_CASE( "QUIC: a call costs about one packet each way", "[packets]" ) {
    if (skip_unless_quic()) {
        SKIP("--transport quic only");
    }
    LocalServer server(server_config());
    LocalClient client(server.port());
    for (int i = 0; i < 20; i++) {
        auto c = require_value(client.session->call(ADD, add_request(i, 1)));
        require_value(c->wait());
    }
    auto before = server.server->stats();
    constexpr int CALLS = 400;
    for (int i = 0; i < CALLS; i++) {
        auto c = require_value(client.session->call(ADD, add_request(i, 1)));
        CHECK(result_i64(require_value(c->wait())) == i + 1);
    }
    auto after = server.server->stats();
    double in = static_cast<double>(after.packets_received - before.packets_received) / CALLS;
    double out = static_cast<double>(after.packets_sent - before.packets_sent) / CALLS;
    INFO("packets per call: " << in << " in, " << out << " out");
    CHECK(in < 1.5);
    CHECK(out < 1.5);
}


TEST_CASE( "QUIC: a callee that resets a call fails it with CLOSED and the code's name" ) {
    if (skip_unless_quic()) {
        SKIP("--transport quic only");
    }
    ResettingServer server(QuicCode::CANCELLED);
    LocalClient client(server.server->port());
    auto call = require_value(client.session->call(ADD, add_request(1, 2)));
    auto rs = call->wait();
    REQUIRE(!rs);
    CHECK(has_error_code(rs.error(), ErrorCode::CLOSED));
    CHECK(to_string(rs.error()).find("HRPC_CANCELLED") != std::string::npos);
    // The session itself goes on.
    CHECK(!client.session->is_closed());
}


TEST_CASE( "QUIC: a channel stream before its call is held, then delivered after it" ) {
    if (skip_unless_quic()) {
        SKIP("--transport quic only");
    }
    LocalServer server(server_config());
    seen = {};
    RawPeer peer(server.port());
    peer.start_session();
    int64_t call = peer.open(true);
    int64_t ch = peer.open(false);
    Bytes data = preamble(1, 0, static_cast<CallID>(call));
    for (int i = 0; i < 5; i++) {
        data = data + channel_frame(MessageType::CALL_CHANNEL_MESSAGE, static_cast<CallID>(call), 0, i);
    }
    peer.app->write(ch, data, true);
    REQUIRE(eventually([&] { return peer.stream(ch).out.front == peer.stream(ch).out.end; }));
    sleep_ms(50);
    REQUIRE(server.sessions.size() == 1);
    CHECK(server.stats().max_held_streams >= 1);

    auto rq = Request::make();
    rq.set_output_channels(1);
    peer.app->write(call, call_frame(static_cast<CallID>(call), SINK, rq));
    REQUIRE(eventually([&] { return frame_types(peer.stream(call).in).size() == 1; }));
    CHECK(seen.count == 5);
    CHECK(server.stats().held_stopped == 0);
}


// Found by the fault tests (step 9): with the first packet of call stream 0
// lost, call 4 arrives first, and a channel of call 0 that came before its
// retransmitted CALL was taken for the channel of a completed call (its ID
// was below the largest call seen) and stopped; the handler then waited for
// the channel's end forever.
TEST_CASE( "QUIC: a channel of a call whose stream comes after a later call's is held, not stopped", "[quic-order]" ) {
    if (skip_unless_quic()) {
        SKIP("--transport quic only");
    }
    LocalServer server(server_config());
    seen = {};
    RawPeer peer(server.port());
    peer.start_session();
    int64_t late_call = peer.open(true);       // 0: nothing on it yet
    int64_t other = peer.open(true);           // 4: a whole call, answered
    peer.app->write(other, call_frame(static_cast<CallID>(other), ADD, add_request(1, 2)));
    REQUIRE(eventually([&] { return frame_types(peer.stream(other).in).size() == 1; }));

    int64_t ch = peer.open(false);
    Bytes data = preamble(1, 0, static_cast<CallID>(late_call));
    for (int i = 0; i < 5; i++) {
        data = data + channel_frame(MessageType::CALL_CHANNEL_MESSAGE, static_cast<CallID>(late_call), 0, i);
    }
    peer.app->write(ch, data, true);
    REQUIRE(eventually([&] { return peer.stream(ch).out.front == peer.stream(ch).out.end; }));
    sleep_ms(50);
    REQUIRE(server.sessions.size() == 1);
    CHECK(server.stats().late_channels_stopped == 0);

    auto rq = Request::make();
    rq.set_output_channels(1);
    peer.app->write(late_call, call_frame(static_cast<CallID>(late_call), SINK, rq));
    REQUIRE(eventually([&] { return frame_types(peer.stream(late_call).in).size() == 1; }));
    CHECK(seen.count == 5);
}


TEST_CASE( "QUIC: held streams are stopped past their time and past their count" ) {
    if (skip_unless_quic()) {
        SKIP("--transport quic only");
    }
    SECTION("a channel stream for a call that never comes") {
        QuicSessionOptions options;
        options.header_timeout = 300ms;
        LocalServer server(server_config(options));
        RawPeer peer(server.port());
        peer.start_session();
        int64_t ch = peer.open(false);
        // Call 8 is a stream of the client the peer never opens.
        peer.app->write(ch, preamble(1, 0, 8) + channel_frame(MessageType::CALL_CHANNEL_MESSAGE, 8, 0, 1));
        auto t0 = std::chrono::steady_clock::now();
        REQUIRE(eventually([&] { return peer.stream(ch).closed; }));
        auto took = std::chrono::steady_clock::now() - t0;
        CHECK(took >= 250ms);
        CHECK(peer.stream(ch).close_code == code(QuicCode::STREAM_CREATION_ERROR));
        CHECK(server.stats().held_stopped == 1);
        // The connection goes on.
        int64_t call = peer.open(true);
        peer.app->write(call, call_frame(static_cast<CallID>(call), ADD, add_request(1, 1)));
        CHECK(eventually([&] { return frame_types(peer.stream(call).in).size() == 1; }));
        CHECK(!peer.quic->ended());
    }
    SECTION("more held streams than the limit") {
        QuicSessionOptions options;
        options.held_streams = 2;
        LocalServer server(server_config(options));
        RawPeer peer(server.port());
        peer.start_session();
        std::vector<int64_t> streams;
        for (CallID call: {4, 8, 12, 16}) {
            int64_t ch = peer.open(false);
            streams.push_back(ch);
            peer.app->write(ch, preamble(1, 0, call));
            sleep_ms(20);
        }
        int stopped = 0;
        CHECK(eventually([&] {
            stopped = 0;
            for (int64_t ch: streams) {
                stopped += peer.stream(ch).closed && peer.stream(ch).close_code == code(QuicCode::STREAM_CREATION_ERROR);
            }
            return stopped == 2;
        }, 2s));
        CHECK(server.stats().held_stopped == 2);
        CHECK(server.stats().max_held_streams <= 3);
    }
}


TEST_CASE( "QUIC: a malformed preamble or frame closes the connection with its code" ) {
    if (skip_unless_quic()) {
        SKIP("--transport quic only");
    }
    LocalServer server(server_config());

    struct Case {
        const char* what;
        QuicCode code;
        std::function<void(RawPeer&)> send;
    };
    std::vector<Case> cases = {
        {"a preamble with a reserved byte set", QuicCode::STREAM_CREATION_ERROR, [](RawPeer& p) {
            Bytes pre = preamble(0, 0, 0);
            pre[1] = 1;
            p.app->write(p.open(false), pre);
        }},
        {"a stream of an unknown type", QuicCode::STREAM_CREATION_ERROR, [](RawPeer& p) {
            p.app->write(p.open(false), preamble(7, 0, 0));
        }},
        {"a channel stream that names a stream that is not a call", QuicCode::STREAM_CREATION_ERROR, [](RawPeer& p) {
            p.start_session();
            p.app->write(p.open(false), preamble(1, 0, 2));
        }},
        {"a channel stream for a call of the server it never made", QuicCode::STREAM_CREATION_ERROR, [](RawPeer& p) {
            p.start_session();
            p.app->write(p.open(false), preamble(1, 0, 101));
        }},
        {"a second control stream", QuicCode::PROTOCOL_ERROR, [](RawPeer& p) {
            p.start_session();
            p.app->write(p.open(false), preamble(0, 0, 0));
        }},
        {"a control stream that does not begin with SESSION_START", QuicCode::PROTOCOL_ERROR, [](RawPeer& p) {
            p.app->write(p.open(false), preamble(0, 0, 0) + call_frame(0, ADD, add_request(1, 1)));
        }},
        {"a message smaller than a header", QuicCode::PROTOCOL_ERROR, [](RawPeer& p) {
            p.start_session();
            Bytes bad(16, 0);
            wire::store_le<uint32_t>(bad.data(), 8);
            p.app->write(p.open(true), bad);
        }},
        {"a message above the size limit", QuicCode::MESSAGE_TOO_LARGE, [](RawPeer& p) {
            p.start_session();
            Bytes bad(16, 0);
            wire::store_le<uint32_t>(bad.data(), MESSAGE_SIZE_LIMIT + 1);
            p.app->write(p.open(true), bad);
        }},
        {"a call whose header names another call than its stream", QuicCode::PROTOCOL_ERROR, [](RawPeer& p) {
            p.start_session();
            p.app->write(p.open(true), call_frame(40, ADD, add_request(1, 1)));
        }},
        {"a channel message of the wrong type for its stream", QuicCode::PROTOCOL_ERROR, [](RawPeer& p) {
            p.start_session();
            int64_t call = p.open(true);
            auto rq = Request::make();
            rq.set_output_channels(1);
            p.app->write(call, call_frame(static_cast<CallID>(call), SINK, rq));
            p.app->write(p.open(false), preamble(1, 0, static_cast<CallID>(call)) +
                         channel_frame(MessageType::CONTEXT_CHANNEL_MESSAGE, static_cast<CallID>(call), 0, 1));
        }},
        {"a stream that ends inside a message", QuicCode::PROTOCOL_ERROR, [](RawPeer& p) {
            p.start_session();
            Bytes call = call_frame(0, ADD, add_request(1, 1));
            call.resize(call.size() - 4);
            p.app->write(p.open(true), call, true);
        }},
    };

    std::size_t sessions_before = 0;
    for (auto& c: cases)
    {
        INFO(c.what);
        RawPeer peer(server.port());
        c.send(peer);
        REQUIRE(peer.wait_ended());
        CHECK(peer.quic->closed_by_application());
        CHECK(peer.quic->close_error_code() == code(c.code));
        // The server's session ended with PARSE_ERROR (a session is made
        // at the handshake, so each case has one).
        REQUIRE(eventually([&] { return server.results.size() == sessions_before + 1; }));
        CHECK(server.results.back() == "PARSE_ERROR");
        sessions_before = server.results.size();
    }
    // The port still serves.
    LocalClient client(server.port());
    auto call = require_value(client.session->call(ADD, add_request(2, 2)));
    CHECK(result_i64(require_value(call->wait())) == 4);
}


TEST_CASE( "QUIC: calls and channels past the stream credit wait for it" ) {
    if (skip_unless_quic()) {
        SKIP("--transport quic only");
    }
    QuicSessionOptions options;
    options.max_concurrent_calls = 2;
    options.max_channel_streams = 3;      // the control stream and two channels
    LocalServer server(server_config(options));
    LocalClient client(server.port());
    seen = {};

    std::vector<PoolSharedPtr<st::Call>> calls;
    for (int i = 0; i < 6; i++) {
        calls.push_back(require_value(client.session->call(SLOW, Request::make())));
    }
    for (auto& c: calls) {
        CHECK(require_value(c->wait()).status_code() == StatusCode::OK);
    }
    CHECK(seen.handlers_done == 6);
    CHECK(client.stats().stream_id_waits >= 1);

    // Six calls with a channel each, over two channel streams at a time.
    std::vector<fibers::fiber> pushers;
    std::vector<int64_t> results(6, -1);
    for (int i = 0; i < 6; i++) {
        pushers.emplace_back([&, i] {
            auto rq = Request::make();
            rq.set_output_channels(1);
            auto call = require_value(client.session->call(SINK, rq));
            for (int m = 0; m < 20; m++) {
                require_value(call->output_channel(0)->push(text_message(m, 100)));
            }
            require_value(call->output_channel(0)->close());
            results[i] = result_i64(require_value(call->wait()));
        });
    }
    for (auto& p: pushers) {
        (void)p.join();
    }
    for (int i = 0; i < 6; i++) {
        CHECK(results[i] == 20);
    }
}


TEST_CASE( "QUIC: HRPC and HTTP/3 on one UDP port, the channel window holds" ) {
    if (skip_unless_quic()) {
        SKIP("--transport quic only");
    }
    auto port = reactor::hrpc::QuicSharedPort::make({});

    http::Routes routes;
    routes.add(http::Method::GET, "/hello", [](http::Request&) -> Expected<http::Response> {
        return http::Response::text(200, "hello\n");
    });
    http::ServerConfig hc;
    hc.http3.enabled = true;
    hc.http3.tls = test_quic_server_tls({"h3", std::string(reactor::hrpc::HRPC_QUIC_ALPN)});
    hc.http3.retry = http::Http3Config::Retry::NEVER;
    hc.http3.applications.push_back(port->application());
    auto http_server = require_value(http::Server::start(hc, routes));
    uint16_t udp = http_server->h3_port();

    LocalServer server(QuicServerConfig{}, port);
    CHECK(server.port() == 0);

    // HTTP/3 on the port.
    http::Http3ClientConfig h3c;
    h3c.tls = test_quic_client_tls({"h3"});
    h3c.server_name = "localhost";
    auto h3 = require_value(http::Http3Client::connect(reactor::IPAddress(127, 0, 0, 1), udp, h3c));
    auto r = require_value(h3->get("/hello"));
    CHECK(r.status == 200);

    // HRPC on the same port.
    LocalClient client(udp);
    auto add = require_value(client.session->call(ADD, add_request(20, 22)));
    CHECK(result_i64(require_value(add->wait())) == 42);

    // HTTP/3's stream window there is 256 KiB, and auto-tuning would grow
    // HRPC's 64 KiB window toward it; the port's ceiling holds it.
    auto rq = Request::make();
    rq.set_output_channels(1);
    rq.set_parameter(ARG1, 200);
    auto call = require_value(client.session->call(STALL, rq));
    for (int64_t c = 0; c < 1500; c++) {
        require_value(call->output_channel(0)->push(text_message(c, 1024)));
        if (c % 300 == 299) {
            // Pauses let the consumer's grants come close together, the
            // case where auto-tuning doubles a window.
            sleep_ms(1);
        }
    }
    require_value(call->output_channel(0)->close());
    CHECK(result_i64(require_value(call->wait())) == 1500);
    auto st = server.stats();
    CHECK(st.max_unread_channel_bytes <= 64 * 1024);

    r = require_value(h3->get("/hello"));
    CHECK(r.status == 200);
    h3.reset();
    client.close();
    server.stop();
    require_value(http_server->stop(1s));
}


TEST_CASE( "QUIC: a server on a port of its own stops with its sessions open" ) {
    if (skip_unless_quic()) {
        SKIP("--transport quic only");
    }
    auto server = std::make_unique<LocalServer>(server_config());
    LocalClient a(server->port());
    LocalClient b(server->port());
    CHECK(result_i64(require_value(require_value(a.session->call(ADD, add_request(1, 1)))->wait())) == 2);
    CHECK(result_i64(require_value(require_value(b.session->call(ADD, add_request(2, 2)))->wait())) == 4);
    CHECK(server->server->stats().live_connections == 2);

    server->stop();
    // CONNECTION_CLOSE with HRPC_NO_ERROR: the clients' sessions end in
    // order.
    CHECK(eventually([&] { return a.session->is_closed() && b.session->is_closed(); }));
    a.close();
    b.close();
    CHECK(a.result == "ok");
    CHECK(b.result == "ok");
    // The server drained the sessions first: a call is REFUSED (retry elsewhere).
    auto late = a.session->call(ADD, add_request(1, 1));
    CHECK((!late && has_error_code(late.error(), ErrorCode::REFUSED)));
    CHECK(server->server->stats().live_connections == 0);
}


// ---------------------------------------------------------------- limits (step 7)

namespace {

// A frame header that declares `size` bytes, for a message that never comes
// whole.
Bytes declared_header(MessageType type, CallID call_id, uint32_t size)
{
    Bytes h(16, 0);
    MessageHeader header;
    header.set_message_size(size);
    header.set_message_type(type);
    header.set_call_id(call_id);
    std::memcpy(h.data(), &header, sizeof(header));
    return h;
}

Request sleeper_request(int64_t ms)
{
    auto rq = Request::make();
    rq.set_parameter(ARG1, ms);
    return rq;
}

}


TEST_CASE( "QUIC limits: a call-stream flood waits for the credit, the handlers stay within it" ) {
    if (skip_unless_quic()) {
        SKIP("--transport quic only");
    }
    QuicSessionOptions options;
    options.max_concurrent_calls = 4;
    LocalServer server(server_config(options));
    seen = {};
    RawPeer peer(server.port());
    peer.start_session();

    // 40 calls opened as fast as the credit lets them. A call's credit comes
    // back when its stream has closed: the caller ends its side when the
    // response has come.
    std::vector<int64_t> calls;
    std::set<int64_t> finished;
    auto finish_answered = [&] {
        for (int64_t id: calls) {
            if (!finished.count(id) && frame_types(peer.stream(id).in).size() == 1) {
                peer.app->write(id, {}, true);
                finished.insert(id);
            }
        }
    };
    int blocked = 0;
    auto until = std::chrono::steady_clock::now() + 5s;
    while (calls.size() < 40 && std::chrono::steady_clock::now() < until) {
        finish_answered();
        int64_t id = peer.try_open(true);
        if (id < 0) {
            blocked++;
            sleep_ms(2);
            continue;
        }
        peer.app->write(id, call_frame(static_cast<CallID>(id), COUNTED, Request::make()));
        calls.push_back(id);
    }
    REQUIRE(calls.size() == 40);
    CHECK(blocked > 0);
    CHECK(eventually([&] {
        for (int64_t id: calls) {
            if (frame_types(peer.stream(id).in).size() != 1) {
                return false;
            }
        }
        return true;
    }, 5s));
    CHECK(seen.handlers_done == 40);
    CHECK(seen.max_running <= 4);
    CHECK(seen.max_running >= 2);
}


TEST_CASE( "QUIC limits: a flood of cancelled calls closes the connection with HRPC_EXCESSIVE_LOAD" ) {
    if (skip_unless_quic()) {
        SKIP("--transport quic only");
    }
    QuicServerConfig config = server_config();
    config.quic.reset_burst = 20;
    config.quic.reset_rate = 1;
    LocalServer server(config);
    seen = {};
    RawPeer peer(server.port());
    peer.start_session();

    int resets = 0;
    for (int i = 0; i < 200 && !peer.quic->ended(); i++) {
        int64_t call = peer.try_open(true);
        if (call < 0) {
            sleep_ms(2);
            continue;
        }
        auto rq = Request::make();
        rq.set_parameter(ARG1, 1);
        peer.app->write(call, call_frame(static_cast<CallID>(call), WAIT, rq));
        if (!eventually([&] { return peer.stream(call).out.front == peer.stream(call).out.end || peer.quic->ended(); })) {
            break;
        }
        peer.reset(call, QuicCode::CANCELLED);
        resets++;
    }
    REQUIRE(peer.wait_ended());
    CHECK(peer.quic->closed_by_application());
    CHECK(peer.quic->close_error_code() == code(QuicCode::EXCESSIVE_LOAD));
    CHECK(resets >= 20);
    CHECK(resets < 60);
}


TEST_CASE( "QUIC limits: a channel stream for a channel the call did not declare is a connection error" ) {
    if (skip_unless_quic()) {
        SKIP("--transport quic only");
    }
    LocalServer server(server_config());

    SECTION("after the call") {
        RawPeer peer(server.port());
        peer.start_session();
        int64_t call = peer.open(true);
        auto rq = Request::make();
        rq.set_output_channels(1);
        peer.app->write(call, call_frame(static_cast<CallID>(call), SINK, rq));
        REQUIRE(eventually([&] { return peer.stream(call).out.front == peer.stream(call).out.end; }));
        sleep_ms(50);
        peer.app->write(peer.open(false), preamble(1, 2, static_cast<CallID>(call)));
        REQUIRE(peer.wait_ended());
        CHECK(peer.quic->close_error_code() == code(QuicCode::STREAM_CREATION_ERROR));
    }
    SECTION("before the call, held until it comes") {
        RawPeer peer(server.port());
        peer.start_session();
        int64_t call = peer.open(true);
        peer.app->write(peer.open(false), preamble(1, 5, static_cast<CallID>(call)));
        sleep_ms(50);
        auto rq = Request::make();
        rq.set_output_channels(1);
        peer.app->write(call, call_frame(static_cast<CallID>(call), SINK, rq));
        REQUIRE(peer.wait_ended());
        CHECK(peer.quic->close_error_code() == code(QuicCode::STREAM_CREATION_ERROR));
    }
    REQUIRE(eventually([&] { return server.results.size() == 1; }));
    CHECK(server.results[0] == "PARSE_ERROR");
}


TEST_CASE( "QUIC limits: channel streams past the credit are not opened" ) {
    if (skip_unless_quic()) {
        SKIP("--transport quic only");
    }
    QuicSessionOptions options;
    options.max_channel_streams = 3;      // the control stream and two channels
    LocalServer server(server_config(options));
    RawPeer peer(server.port());
    peer.start_session();
    int64_t call = peer.open(true);
    auto rq = Request::make();
    rq.set_output_channels(4);
    peer.app->write(call, call_frame(static_cast<CallID>(call), SINK, rq));
    CHECK(peer.try_open(false) >= 0);
    CHECK(peer.try_open(false) >= 0);
    // The third channel stream has no credit until one of the others closes.
    CHECK(peer.try_open(false) < 0);
    CHECK(!peer.quic->ended());
}


TEST_CASE( "QUIC limits: huge declared sizes allocate no more than the stream windows" ) {
    if (skip_unless_quic()) {
        SKIP("--transport quic only");
    }
    SECTION("20 calls of 32 MiB that never come") {
        LocalServer server(server_config());
        RawPeer peer(server.port());
        peer.start_session();
        for (int i = 0; i < 20; i++) {
            int64_t call = peer.open(true);
            peer.app->write(call, declared_header(MessageType::CALL, static_cast<CallID>(call), 32u << 20) + Bytes(1024, 0));
        }
        REQUIRE(eventually([&] { return server.sessions.size() == 1 && server.stats().budget_waits >= 19; }));
        sleep_ms(50);
        auto st = server.stats();
        INFO("waits " << st.budget_waits << " partial " << st.max_partial_bytes << " allocated " << st.max_allocated_bytes);
        // One message is let into the budget, alone; the others wait with at
        // most their window received.
        CHECK(st.max_partial_bytes >= (32u << 20));
        CHECK(st.max_partial_bytes < (33u << 20));
        CHECK(st.max_allocated_bytes <= 20 * (64 * 1024 + 4 * 1024));
        CHECK(!peer.quic->ended());
    }
    SECTION("a size above max_message_bytes, before anything is allocated") {
        QuicSessionOptions options;
        options.max_message_bytes = 1 << 20;
        LocalServer server(server_config(options));
        RawPeer peer(server.port());
        peer.start_session();
        peer.app->write(peer.open(true), declared_header(MessageType::CALL, 0, 2u << 20));
        REQUIRE(peer.wait_ended());
        CHECK(peer.quic->close_error_code() == code(QuicCode::MESSAGE_TOO_LARGE));
        REQUIRE(eventually([&] { return server.results.size() == 1; }));
        CHECK(server.stats().max_allocated_bytes == 0);
    }
}


TEST_CASE( "QUIC limits: large messages over a small partial budget all arrive, one at a time" ) {
    if (skip_unless_quic()) {
        SKIP("--transport quic only");
    }
    QuicSessionOptions options;
    options.partial_message_bytes = 3 << 20;
    LocalServer server(server_config(options));
    LocalClient client(server.port());

    constexpr int CALLS = 6;
    constexpr int64_t BYTES = 2 << 20;
    std::vector<int64_t> results(CALLS, -1);
    std::vector<fibers::fiber> callers;
    for (int i = 0; i < CALLS; i++) {
        callers.emplace_back([&, i] {
            auto rq = Request::make();
            rq.set_parameter(ARG1, format_u8("{}", std::string(BYTES, static_cast<char>('a' + i))));
            results[i] = result_i64(require_value(require_value(client.session->call(SIZE, rq))->wait()));
        });
    }
    for (auto& c: callers) {
        (void)c.join();
    }
    for (int i = 0; i < CALLS; i++) {
        CHECK(results[i] == BYTES);
    }
    auto st = server.stats();
    CHECK(st.budget_waits >= 1);
    CHECK(st.max_partial_bytes <= (3u << 20));
    CHECK(st.max_allocated_bytes <= CALLS * (BYTES + 4096));
}


TEST_CASE( "QUIC limits: a CALL that does not complete and a message that stops coming are stopped" ) {
    if (skip_unless_quic()) {
        SKIP("--transport quic only");
    }
    SECTION("a CALL past the header timeout") {
        QuicSessionOptions options;
        options.header_timeout = 300ms;
        LocalServer server(server_config(options));
        RawPeer peer(server.port());
        peer.start_session();
        int64_t call = peer.open(true);
        Bytes part = call_frame(static_cast<CallID>(call), ADD, add_request(1, 1));
        part.resize(20);
        auto t0 = std::chrono::steady_clock::now();
        peer.app->write(call, part);
        REQUIRE(eventually([&] { return peer.stream(call).reset; }));
        CHECK(std::chrono::steady_clock::now() - t0 >= 250ms);
        CHECK(peer.stream(call).reset_code == code(QuicCode::CANCELLED));
        CHECK(server.stats().slow_calls_stopped == 1);
        // The connection goes on.
        int64_t next = peer.open(true);
        peer.app->write(next, call_frame(static_cast<CallID>(next), ADD, add_request(2, 2)));
        CHECK(eventually([&] { return frame_types(peer.stream(next).in).size() == 1; }));
        CHECK(!peer.quic->ended());
    }
    SECTION("a channel message past the message timeout") {
        QuicSessionOptions options;
        options.message_timeout = 300ms;
        LocalServer server(server_config(options));
        RawPeer peer(server.port());
        peer.start_session();
        int64_t call = peer.open(true);
        auto rq = Request::make();
        rq.set_output_channels(1);
        peer.app->write(call, call_frame(static_cast<CallID>(call), SINK, rq));
        int64_t ch = peer.open(false);
        Bytes part = channel_frame(MessageType::CALL_CHANNEL_MESSAGE, static_cast<CallID>(call), 0, 1);
        part.resize(part.size() / 2);
        auto t0 = std::chrono::steady_clock::now();
        peer.app->write(ch, preamble(1, 0, static_cast<CallID>(call)) + part);
        // STOP_SENDING HRPC_CANCELLED; the channel fails for the handler,
        // which answers with its error.
        REQUIRE(eventually([&] { return peer.stream(ch).closed; }));
        CHECK(std::chrono::steady_clock::now() - t0 >= 250ms);
        CHECK(peer.stream(ch).close_code == code(QuicCode::CANCELLED));
        CHECK(eventually([&] { return frame_types(peer.stream(call).in).size() == 1; }));
        CHECK(server.stats().slow_messages_stopped == 1);
        CHECK(!peer.quic->ended());
    }
}


TEST_CASE( "QUIC limits: a consumer that stalls is not taken for a slow peer" ) {
    if (skip_unless_quic()) {
        SKIP("--transport quic only");
    }
    QuicSessionOptions options;
    options.message_timeout = 100ms;
    LocalServer server(server_config(options));
    LocalClient client(server.port(), options);

    auto rq = Request::make();
    rq.set_output_channels(1);
    rq.set_parameter(ARG1, 500);        // reads nothing for 500 ms
    auto call = require_value(client.session->call(STALL, rq));
    auto out = call->output_channel(0);
    for (int64_t c = 0; c < 300; c++) {
        require_value(out->push(text_message(c, 1000)));
    }
    require_value(out->close());
    CHECK(result_i64(require_value(call->wait())) == 300);
    CHECK(server.stats().slow_messages_stopped == 0);
}


// The message timeout counts from the moment the window opens. A peer that
// filled the window with half a message, then waited out a stalled
// consumer, has the whole timeout to send the rest; before the fix the
// clock ran from the last byte before the stall, and the stream was stopped
// at the first check after the consumer came back.
TEST_CASE( "QUIC limits: the message timeout starts when a closed window opens" ) {
    if (skip_unless_quic()) {
        SKIP("--transport quic only");
    }
    QuicSessionOptions options;
    options.message_timeout = 300ms;
    options.channel_window_bytes = 4096;
    LocalServer server(server_config(options));
    RawPeer peer(server.port());
    peer.start_session();

    int64_t call = peer.open(true);
    auto rq = Request::make();
    rq.set_output_channels(1);
    rq.set_parameter(ARG1, 600);        // reads nothing for 600 ms
    peer.app->write(call, call_frame(static_cast<CallID>(call), STALL, rq));

    // Whole messages past three quarters of the window, then half of one:
    // the peer may not send, and a message is in progress.
    int64_t ch = peer.open(false);
    Bytes data = preamble(1, 0, static_cast<CallID>(call));
    int64_t n = 0;
    while (data.size() < 3 * 4096 / 4) {
        data = data + channel_frame(MessageType::CALL_CHANNEL_MESSAGE, static_cast<CallID>(call), 0, n++);
    }
    Bytes last = channel_frame(MessageType::CALL_CHANNEL_MESSAGE, static_cast<CallID>(call), 0, n++);
    std::size_t half = last.size() / 2;
    REQUIRE(data.size() + half < 4096);
    data.insert(data.end(), last.begin(), last.begin() + half);
    peer.app->write(ch, data);

    // The consumer comes back and credits what it read; the peer answers
    // late, but within the timeout of the window's opening.
    REQUIRE(eventually([&] { return peer.app->streams[ch].extended > 0; }, 5s));
    sleep_ms(150);
    peer.app->write(ch, Bytes(last.begin() + half, last.end()), true);

    REQUIRE(eventually([&] { return frame_types(peer.stream(call).in).size() == 1; }, 5s));
    CHECK(server.stats().slow_messages_stopped == 0);
    CHECK(!peer.quic->ended());
}


TEST_CASE( "QUIC limits: a peer that takes nothing is reset after the write timeout" ) {
    if (skip_unless_quic()) {
        SKIP("--transport quic only");
    }
    QuicSessionOptions options;
    options.write_timeout = 300ms;
    LocalServer server(server_config(options));
    RawPeer peer(server.port());
    peer.app->hold_credit = true;
    peer.start_session();

    int64_t call = peer.open(true);
    auto rq = Request::make();
    rq.set_input_channels(1);
    rq.set_parameter(ARG1, 20'000);
    peer.app->write(call, call_frame(static_cast<CallID>(call), SOURCE, rq));

    // The source fills the channel's window and waits; past the timeout the
    // stream is reset, its push fails, and it answers with the error.
    REQUIRE(eventually([&] { return frame_types(peer.stream(call).in).size() == 1; }, 5s));
    bool reset = false;
    for (auto& [id, s]: peer.app->streams) {
        if (!ngtcp2_is_bidi_stream(id) && (id & 1) && s.reset && s.reset_code == code(QuicCode::CANCELLED)) {
            reset = true;
        }
    }
    CHECK(reset);
    CHECK(server.stats().write_timeouts >= 1);
    CHECK(!peer.quic->ended());
}


// ---------------------------------------------------------------- the graceful end (step 8)

TEST_CASE( "QUIC drain: SESSION_DRAIN on the control stream, a later call reset with HRPC_REFUSED" ) {
    if (skip_unless_quic()) {
        SKIP("--transport quic only");
    }
    LocalServer server(server_config());
    seen = {};
    RawPeer peer(server.port());
    peer.start_session();
    int64_t first = peer.open(true);
    REQUIRE(first == 0);
    peer.app->write(first, call_frame(0, SLEEPER, sleeper_request(300)));
    sleep_ms(50);

    fibers::fiber stopper([&] { server.stop(); });

    // The server's control stream (3): its preamble, SESSION_START, then
    // SESSION_DRAIN with the limit 1 (call 0 is served).
    REQUIRE(eventually([&] { return frame_types(peer.stream(3).in, 16).size() == 2; }));
    auto types = frame_types(peer.stream(3).in, 16);
    CHECK(types == std::vector<MessageType>{MessageType::SESSION_START, MessageType::SESSION_DRAIN});
    {
        const Bytes& in = peer.stream(3).in;
        MessageHeader start;
        std::memcpy(&start, in.data() + 16, sizeof(start));
        MessageHeader drain;
        std::memcpy(&drain, in.data() + 16 + start.message_size(), sizeof(drain));
        CHECK(drain.call_id() == 1);
        CHECK(drain.message_size() == 16);
    }

    // A call opened after the drain is refused, not run.
    int64_t late = peer.open(true);
    peer.app->write(late, call_frame(static_cast<CallID>(late), SLEEPER, sleeper_request(0)));
    REQUIRE(eventually([&] { return peer.stream(late).reset; }));
    CHECK(peer.stream(late).reset_code == code(QuicCode::REFUSED));

    // The running call finishes; then the connection closes in order.
    CHECK(eventually([&] { return frame_types(peer.stream(first).in).size() == 1; }));
    REQUIRE(peer.wait_ended());
    CHECK(peer.quic->closed_by_application());
    CHECK(peer.quic->close_error_code() == code(QuicCode::NO_ERROR));
    (void)stopper.join();
    CHECK(seen.handlers_done == 1);
}


TEST_CASE( "QUIC drain: the client's call refused by a draining server fails with REFUSED" ) {
    if (skip_unless_quic()) {
        SKIP("--transport quic only");
    }
    LocalServer server(server_config());
    LocalClient client(server.port());
    seen = {};
    auto running = require_value(client.session->call(SLEEPER, sleeper_request(300)));
    // The server has the call: it is below the drain's limit.
    REQUIRE(eventually([&] { return server.sessions.size() == 1 && seen.running == 1; }));

    // The server's session drains by itself; the client learns of it.
    require_value(server.sessions[0]->drain());
    REQUIRE(eventually([&] { return client.session->peer_draining(); }));
    auto late = client.session->call(ADD, add_request(1, 1));
    REQUIRE(!late);
    CHECK(has_error_code(late.error(), ErrorCode::REFUSED));
    CHECK(result_i64(require_value(running->wait())) == 300);
    CHECK(eventually([&] { return client.session->is_closed(); }));
    client.close();
    CHECK(client.result == "ok");
}


TEST_CASE( "QUIC: another protocol version is refused with HRPC_VERSION_ERROR" ) {
    if (skip_unless_quic()) {
        SKIP("--transport quic only");
    }
    SECTION("a client of version 1") {
        LocalServer server(server_config());
        RawPeer peer(server.port());
        int64_t control = peer.open(false);
        peer.app->write(control, preamble(0, 0, 0) + session_start(1));
        REQUIRE(peer.wait_ended());
        CHECK(peer.quic->closed_by_application());
        CHECK(peer.quic->close_error_code() == code(QuicCode::VERSION_ERROR));
        REQUIRE(eventually([&] { return server.results.size() == 1; }));
        CHECK(server.results[0] == "UNSUPPORTED");
        // The server's own SESSION_START went out before the close.
        CHECK(frame_types(peer.stream(3).in, 16) == std::vector<MessageType>{MessageType::SESSION_START});
    }
    SECTION("a server of version 1") {
        ResettingServer server(QuicCode::CANCELLED, 1);
        LocalClient client(server.server->port());
        REQUIRE(eventually([&] { return client.session->is_closed(); }));
        client.close();
        CHECK(client.result == "UNSUPPORTED");
    }
}


// The frames of the aioquic wire check (tests/hrpc/aioquic_wire_check.py;
// docs/hrpc-quic.md, step 9): the Writ documents of a SESSION_START, of a
// call to NORMAL_RQ_TEST with 1 and 2, and of its response, as this side's
// encoder makes them, in hex. The script frames them itself. Hidden: run with
// MEMORIA_HRPC_CATCH_ARGS="[wire-dump]".
TEST_CASE( "QUIC: the documents of the aioquic wire check", "[.][wire-dump]" ) {
    auto hex = [](const Bytes& b, std::size_t from) {
        std::string text;
        for (std::size_t c = from; c < b.size(); c++) {
            text += fmt::format("{:02x}", b[c]);
        }
        return text;
    };
    auto start = session_start();
    auto call = call_frame(0, NORMAL_RQ_TEST, add_request(1, 2));
    auto ret = frame(MessageType::RETURN, 0, 0, 0, Response::ok(int64_t(3)).doc());
    std::printf("wire-dump session_start %s\n", hex(start, 16).c_str());
    std::printf("wire-dump call %s\n", hex(call, 48).c_str());
    std::printf("wire-dump return %s\n", hex(ret, 16).c_str());
    std::fflush(stdout);
}
