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

// Calls in flight and the write timeout (docs/hrpc-quic.md, "Calls in flight
// on TCP" and "The write timeout on TCP").
//
// Over the transport the client program runs on (tcp, h2, h2c, h3, quic): a
// server of this process with a limit of 4 calls in flight; 1000 calls
// pipelined into it, and calls whose handlers wait for channel data that the
// caller sends after its later calls. Over TCP only, against a raw socket
// that plays the peer: the limit in the session start, a peer that ignores
// it, a peer that never reads (the write timeout) and one that reads slowly.

#include "hrpc_tests_common.hpp"
#include "hrpc_test_transport.hpp"

#include <memoria/hrpc/hrpc_impl_session.hpp>
#include <memoria/reactor/hrpc/hrpc.hpp>
#include <memoria/reactor/reactor.hpp>
#include <memoria/reactor/socket.hpp>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <string>
#include <vector>

using namespace memoria;
using namespace memoria::hrpc;
using namespace std::chrono_literals;

namespace {

constexpr UID256 BUSY   = UID256{101ull, 102ull, 103ull, 104ull};
constexpr UID256 POP    = UID256{105ull, 106ull, 107ull, 108ull};
constexpr UID256 LARGE  = UID256{109ull, 110ull, 111ull, 112ull};
constexpr UID256 LENGTH = UID256{113ull, 114ull, 115ull, 116ull};

// The handlers of the server in this process, counted.
int running = 0;
int max_running = 0;
int finished = 0;

void reset_counts() {
    running = max_running = finished = 0;
}

struct Running {
    Running() {
        running++;
        max_running = std::max(max_running, running);
    }
    ~Running() {
        running--;
        finished++;
    }
};

// Sleeps ARG1 ms.
Expected<Response> busy_handler(ContextPtr ctx)
{
    Running r;
    LOGOS_TRY(auto params, ctx->request().parameters());
    LOGOS_TRY(int64_t ms, params.expect_i64(ARG1));
    fibers::this_fiber::sleep_for(std::chrono::milliseconds(ms));
    return Response::ok(ms);
}

// Waits for one message on its input channel and answers with its value.
Expected<Response> pop_handler(ContextPtr ctx)
{
    Running r;
    Message msg;
    LOGOS_TRY(bool got, ctx->input_channel(0)->pop(msg));
    if (!got) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "no message");
    }
    return Response::ok(msg.data().value().as_i64().value());
}

// A string of ARG1 bytes.
Expected<Response> large_handler(ContextPtr ctx)
{
    Running r;
    LOGOS_TRY(auto params, ctx->request().parameters());
    LOGOS_TRY(int64_t size, params.expect_i64(ARG1));
    return Response::ok(format_u8("{}", std::string(static_cast<size_t>(size), 'r')));
}

// The length of its string parameter ARG1.
Expected<Response> length_handler(ContextPtr ctx)
{
    Running r;
    LOGOS_TRY(auto params, ctx->request().parameters());
    auto value = params.get(ARG1);
    if (!value || !value->as_str()) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "no string");
    }
    return Response::ok(static_cast<int64_t>(value->as_str()->size()));
}

PoolSharedPtr<st::EndpointRepository> limit_endpoints()
{
    auto endpoints = st::EndpointRepository::make();
    endpoints->add_handler(BUSY, busy_handler);
    endpoints->add_handler(POP, pop_handler);
    endpoints->add_handler(LARGE, large_handler);
    endpoints->add_handler(LENGTH, length_handler);
    return endpoints;
}

Request ms_request(int64_t ms)
{
    auto rq = Request::make();
    rq.set_parameter(ARG1, ms);
    return rq;
}

std::string result_of(const Expected<void>& r) {
    return r ? std::string("ok") : std::string(to_string(error_code(r.error())));
}

// A server of the test transport in this process with a call limit.
struct LimitServer {
    PoolSharedPtr<st::Server> server;
    std::vector<fibers::fiber> loops;
    fibers::fiber acceptor;

    explicit LimitServer(uint64_t max_calls)
    {
        TestSessionLimits limits;
        limits.max_concurrent_calls = max_calls;
        server = require_value(make_test_server(limit_endpoints(), 0, limits));
        require_value(server->listen());
        acceptor = fibers::fiber([this] {
            while (true) {
                auto session = server->new_session();
                if (!session) {
                    break;
                }
                loops.emplace_back([s = *session] { (void)s->handle_messages(); });
            }
        });
    }

    ~LimitServer()
    {
        (void)server->stop(0ms);
        (void)acceptor.join();
        for (auto& l: loops) {
            (void)l.join();
        }
    }

    uint16_t port() {return test_server_port(*server);}
};

struct LimitClient {
    PoolSharedPtr<st::Session> session;
    fibers::fiber loop;

    explicit LimitClient(uint16_t port)
    {
        session = require_value(open_test_session(st::EndpointRepository::make(), port));
        loop = fibers::fiber([s = session] { (void)s->handle_messages(); });
    }

    ~LimitClient()
    {
        (void)session->close();
        (void)loop.join();
    }

    // The session's call accounting: none over QUIC, which has stream credit.
    st::HRPCSessionImpl* impl() {
        return dynamic_cast<st::HRPCSessionImpl*>(session.get());
    }
};

}


TEST_CASE( "Calls in flight: 1000 pipelined calls over a limit of 4 run at most 4 at once, all answered" ) {
    reset_counts();
    LimitServer server(4);
    LimitClient client(server.port());

    // call() returns once the call is sent; past 4 without a response it
    // waits (TCP and HTTP: the limit in the server's session start; QUIC:
    // the call streams' credit).
    std::vector<PoolSharedPtr<st::Call>> calls;
    size_t most_in_flight = 0;
    for (int i = 0; i < 1000; i++) {
        calls.push_back(require_value(client.session->call(BUSY, ms_request(i % 10 == 0 ? 1 : 0))));
        if (auto* impl = client.impl(); impl && !test_transport().is_quic()) {
            most_in_flight = std::max<size_t>(most_in_flight, impl->calls_in_flight());
        }
    }
    int ok = 0;
    for (auto& call: calls) {
        auto rs = require_value(call->wait());
        ok += rs.status_code() == StatusCode::OK;
    }
    CHECK(ok == 1000);
    CHECK(finished == 1000);
    CHECK(max_running <= 4);
    CHECK(max_running >= 2);
    if (!test_transport().is_quic()) {
        CHECK(client.impl()->peer_max_concurrent_calls() == 4);
        CHECK(most_in_flight <= 4);
        CHECK(most_in_flight >= 2);
    }
}


TEST_CASE( "Calls in flight: handlers that wait for channel data sent after later calls all finish" ) {
    // The deadlock case. Each handler waits for one message on its input
    // channel; the caller pushes it 20 ms after the call, by which time its
    // later calls have gone out. If the server took those CALLs in and
    // stopped reading at the fifth, the data for the four running handlers
    // would sit behind it in the stream and nothing would move. The caller
    // waits in call() instead, so the data goes out and the handlers finish.
    reset_counts();
    LimitServer server(4);
    LimitClient client(server.port());

    constexpr int CALLS = 16;
    std::vector<PoolSharedPtr<st::Call>> calls;
    std::vector<fibers::fiber> pushers;
    for (int i = 0; i < CALLS; i++) {
        auto rq = Request::make();
        rq.set_output_channels(1);
        auto call = require_value(client.session->call(POP, rq));
        calls.push_back(call);
        pushers.emplace_back([call, i]() {
            fibers::this_fiber::sleep_for(20ms);
            Message msg = Message::empty();
            msg.set_data(static_cast<int64_t>(i));
            (void)call->output_channel(0)->push(msg);
            (void)call->output_channel(0)->close();
        });
    }
    for (auto& p: pushers) {
        p.join();
    }
    for (int i = 0; i < CALLS; i++) {
        auto rs = require_value(calls[i]->wait());
        REQUIRE(rs.status_code() == StatusCode::OK);
        CHECK(rs.result().value().as_i64().value() == i);
    }
    CHECK(max_running <= 4);
    CHECK(finished == CALLS);
}


// ---------------------------------------------------------------- over TCP, against a raw peer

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

Bytes doc_frame(MessageType type, CallID call_id, uint32_t optionals, const Doc& doc,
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
    if (extra) {
        extra(*header);
    }
    return Bytes(data.begin(), data.end());
}

// A session start of a peer that asks for no call limit.
Bytes plain_start()
{
    auto meta = ConnectionMetadata::make();
    meta.set_channel_buffer_size(64 * 1024);
    meta.set_features(SESSION_FEATURES);
    return doc_frame(MessageType::SESSION_START, PROTOCOL_VERSION.value(), 0, meta.doc());
}

Bytes call_frame(CallID call_id, const UID256& endpoint, Request rq)
{
    return doc_frame(MessageType::CALL, call_id, HeaderOptF::ENDPOINT_ID | 0, rq.doc(), [&](MessageHeader& h) {
        h.set_opt_endpoint_id(endpoint);
    });
}

// The document of a frame.
Doc doc_of(const Bytes& frame)
{
    MessageHeader header;
    std::memcpy(&header, frame.data(), sizeof(header));
    auto buffer = allocate_system<uint8_t>(frame.size());
    std::memcpy(buffer.get(), frame.data(), frame.size());
    auto deleter = buffer.get_deleter();
    std::unique_ptr<uint8_t[], void (*)(void*)> owned(buffer.release(), deleter);
    auto doc = Doc::from_buffer(std::move(owned), frame.size(), header.header_size());
    REQUIRE(doc);
    return std::move(*doc);
}

// A TCP server of this process: its sessions' loops, and how each ended.
struct TcpServer {
    PoolSharedPtr<reactor::hrpc::TCPServer> server;
    fibers::fiber acceptor;
    std::vector<fibers::fiber> loops;
    std::vector<std::string> results;
    std::vector<std::string> errors;

    explicit TcpServer(TCPServerSocketConfig cfg)
    {
        server = require_value(reactor::hrpc::make_tcp_server(cfg, limit_endpoints()));
        require_value(server->listen());
        acceptor = fibers::fiber([this] {
            while (true) {
                auto session = server->new_session();
                if (!session) {
                    break;
                }
                loops.emplace_back([this, s = *session] {
                    auto r = s->handle_messages();
                    results.push_back(result_of(r));
                    errors.push_back(r ? std::string() : describe(r.error()));
                });
            }
        });
    }

    ~TcpServer()
    {
        (void)server->stop(0ms);
        (void)acceptor.join();
        for (auto& l: loops) {
            (void)l.join();
        }
    }

    // Waits until a session's loop has ended.
    bool ended(std::chrono::milliseconds timeout)
    {
        auto until = std::chrono::steady_clock::now() + timeout;
        while (results.empty()) {
            if (std::chrono::steady_clock::now() >= until) {
                return false;
            }
            fibers::this_fiber::sleep_for(5ms);
        }
        return true;
    }
};

TCPServerSocketConfig server_config()
{
    return TCPServerSocketConfig::of_host("127.0.0.1", 0);
}

// A raw client that has started its session.
struct RawClient {
    reactor::ClientSocket socket;
    BinaryInputStream in;
    BinaryOutputStream out;
    Bytes server_start;

    explicit RawClient(uint16_t port):
        socket(require_value(reactor::ClientSocket::create(reactor::IPAddress(127, 0, 0, 1), port))),
        in(socket.input()), out(socket.output())
    {
        Bytes start = plain_start();
        require_value(out.write_fully(start.data(), start.size()));
        server_start = require_value(read_frame(in));
    }

    ~RawClient() {
        (void)socket.close();
    }

    void send(const Bytes& frame) {
        require_value(out.write_fully(frame.data(), frame.size()));
    }

    ConnectionMetadata start_metadata() {
        return ConnectionMetadata(doc_of(server_start).root_object().as_tiny_map());
    }
};

bool tcp_only()
{
    // These tests make their own TCP sockets; once is enough.
    return test_transport().name == "tcp";
}

// A raw TCP server: accepts one connection, echoes the session start (a
// valid start for the client too) and hands the connection to a script.
struct RawServer {
    reactor::ServerSocket socket;

    RawServer():
        socket(require_value(reactor::ServerSocket::create(reactor::IPAddress(127, 0, 0, 1), 0)))
    {
        require_value(socket.listen());
    }

    uint16_t port() const {return socket.port();}
};

}


TEST_CASE( "TCP: the session start carries the call limit, and a peer that ignores it is held back" ) {
    if (!tcp_only()) {
        SKIP("over TCP only");
    }
    reset_counts();
    auto cfg = server_config();
    cfg.set_max_concurrent_calls(4);
    TcpServer server(cfg);
    RawClient client(server.server->port());
    REQUIRE(client.start_metadata().max_concurrent_calls() == 4);

    // 40 calls at once, against the limit: the server parks the fifth, stops
    // reading until a handler finishes, and so on. All are answered.
    constexpr int CALLS = 40;
    Bytes all;
    for (int i = 0; i < CALLS; i++) {
        Bytes f = call_frame(2 + 2 * i, BUSY, ms_request(10));
        all.insert(all.end(), f.begin(), f.end());
    }
    client.send(all);

    int answered = 0;
    while (answered < CALLS) {
        auto frame = require_value(read_frame(client.in));
        REQUIRE(message_type_of(frame) == MessageType::RETURN);
        answered++;
    }
    CHECK(max_running <= 4);
    CHECK(max_running >= 2);
    CHECK(finished == CALLS);
}


TEST_CASE( "TCP: a call limit of 0 is off: none in the session start, every call runs at once" ) {
    if (!tcp_only()) {
        SKIP("over TCP only");
    }
    reset_counts();
    auto cfg = server_config();
    cfg.set_max_concurrent_calls(0);
    TcpServer server(cfg);
    RawClient client(server.server->port());
    CHECK(client.start_metadata().max_concurrent_calls() == 0);

    constexpr int CALLS = 12;
    for (int i = 0; i < CALLS; i++) {
        client.send(call_frame(2 + 2 * i, BUSY, ms_request(100)));
    }
    for (int i = 0; i < CALLS; i++) {
        auto frame = require_value(read_frame(client.in));
        REQUIRE(message_type_of(frame) == MessageType::RETURN);
    }
    CHECK(max_running == CALLS);
}


TEST_CASE( "TCP: a peer that never reads fails the writer after the write timeout, and the session ends" ) {
    if (!tcp_only()) {
        SKIP("over TCP only");
    }
    RawServer server;
    bool done = false;
    fibers::fiber peer([&]() -> Expected<void> {
        LOGOS_TRY(auto data, server.socket.accept());
        LOGOS_TRY(auto conn, reactor::ServerSocketConnection::create(std::move(data)));
        auto in = conn.input();
        auto out = conn.output();
        LOGOS_TRY(auto start, read_frame(in));
        LOGOS_TRY_VOID(out.write_fully(start.data(), start.size()));
        // Reads nothing more.
        while (!done) {
            fibers::this_fiber::sleep_for(10ms);
        }
        return conn.close();
    });

    auto cfg = TCPClientSocketConfig::of_host("127.0.0.1", server.port());
    cfg.set_write_timeout(300ms);
    auto session = require_value(reactor::hrpc::open_tcp_session(cfg, st::EndpointRepository::make()));
    Expected<void> loop_result{};
    fibers::fiber loop([&] { loop_result = session->handle_messages(); });

    // 32 MiB: more than the socket buffers of both sides hold.
    auto rq = Request::make();
    rq.set_parameter(ARG1, format_u8("{}", std::string(32 * 1024 * 1024, 'w')));
    auto t0 = std::chrono::steady_clock::now();
    auto call = session->call(LENGTH, rq);
    auto took = std::chrono::steady_clock::now() - t0;
    REQUIRE(!call);
    CHECK(error_code(call.error()) == ErrorCode::IO);
    CHECK(describe(call.error()).find("read nothing") != std::string::npos);
    CHECK(took >= 250ms);
    CHECK(took < 5s);

    loop.join();
    REQUIRE(!loop_result);
    CHECK(has_error_code(loop_result.error(), ErrorCode::IO));
    CHECK(session->is_closed());

    done = true;
    (void)peer.join();
}


TEST_CASE( "TCP: handlers that answer a peer that never reads write one at a time and fail after the write timeout" ) {
    if (!tcp_only()) {
        SKIP("over TCP only");
    }
    reset_counts();
    auto cfg = server_config();
    cfg.set_write_timeout(300ms);
    TcpServer server(cfg);
    RawClient client(server.server->port());

    // Eight responses of 4 MiB: their writers queue for the socket instead of
    // all waiting on it (the reactor's sockets take at most four waiters),
    // and their bytes do not interleave.
    for (int i = 0; i < 8; i++) {
        auto rq = Request::make();
        rq.set_parameter(ARG1, static_cast<int64_t>(4 * 1024 * 1024));
        client.send(call_frame(2 + 2 * i, LARGE, rq));
    }
    auto t0 = std::chrono::steady_clock::now();
    REQUIRE(server.ended(5s));
    auto took = std::chrono::steady_clock::now() - t0;
    CHECK(server.results[0] == "IO");
    CHECK(server.errors[0].find("read nothing") != std::string::npos);
    CHECK(took >= 250ms);

    // What the server wrote is whole frames: the responses in order, up to
    // where the connection was closed.
    int whole = 0;
    while (true) {
        auto frame = read_frame(client.in);
        if (!frame) {
            break;
        }
        REQUIRE(message_type_of(*frame) == MessageType::RETURN);
        whole++;
    }
    CHECK(whole < 8);
    CHECK(finished == 8);
}


TEST_CASE( "TCP: a peer that reads slowly is not timed out" ) {
    if (!tcp_only()) {
        SKIP("over TCP only");
    }
    constexpr size_t SIZE = 24 * 1024 * 1024;
    RawServer server;
    fibers::fiber peer([&]() -> Expected<void> {
        LOGOS_TRY(auto data, server.socket.accept());
        LOGOS_TRY(auto conn, reactor::ServerSocketConnection::create(std::move(data)));
        auto in = conn.input();
        auto out = conn.output();
        LOGOS_TRY(auto start, read_frame(in));
        LOGOS_TRY_VOID(out.write_fully(start.data(), start.size()));

        // The CALL, 256 KiB every 25 ms: about 10 MiB/s, and never a pause
        // near the timeout.
        Bytes frame(MessageHeader::basic_size());
        LOGOS_TRY(size_t sz, in.read_fully(frame.data(), frame.size()));
        if (sz < frame.size()) {
            return make_error(ErrorCode::END_OF_FILE, "test peer: no header");
        }
        uint32_t size;
        std::memcpy(&size, frame.data(), sizeof(size));
        frame.resize(size);
        size_t fill = MessageHeader::basic_size();
        while (fill < size) {
            LOGOS_TRY(size_t rr, in.read(frame.data() + fill, std::min<size_t>(256 * 1024, size - fill)));
            if (rr == 0) {
                return make_error(ErrorCode::END_OF_FILE, "test peer: the stream ended inside the call");
            }
            fill += rr;
            fibers::this_fiber::sleep_for(25ms);
        }

        MessageHeader header;
        std::memcpy(&header, frame.data(), sizeof(header));
        Bytes rs = doc_frame(MessageType::RETURN, header.call_id(), 0, Response::ok(static_cast<int64_t>(size)).doc());
        LOGOS_TRY_VOID(out.write_fully(rs.data(), rs.size()));

        // Until the client closes.
        uint8_t byte;
        (void)in.read_fully(&byte, 1);
        return conn.close();
    });

    auto cfg = TCPClientSocketConfig::of_host("127.0.0.1", server.port());
    cfg.set_write_timeout(300ms);
    auto session = require_value(reactor::hrpc::open_tcp_session(cfg, st::EndpointRepository::make()));
    Expected<void> loop_result{};
    fibers::fiber loop([&] { loop_result = session->handle_messages(); });

    auto rq = Request::make();
    rq.set_parameter(ARG1, format_u8("{}", std::string(SIZE, 's')));
    auto t0 = std::chrono::steady_clock::now();
    auto call = require_value(session->call(LENGTH, rq));
    auto rs = require_value(call->wait());
    auto took = std::chrono::steady_clock::now() - t0;
    CHECK(rs.status_code() == StatusCode::OK);
    CHECK(rs.result().value().as_i64().value() > static_cast<int64_t>(SIZE));
    // Longer than the timeout: the writer was blocked again and again.
    CHECK(took > 300ms);

    require_value(session->close());
    loop.join();
    CHECK(loop_result);
    require_value(peer.join());
}
