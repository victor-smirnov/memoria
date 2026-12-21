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

// A broken peer: malformed messages, a peer that disconnects in the middle of
// a call, bad channel credit, a peer that ignores the channel window, a peer
// with another protocol version; the TCP limits (a message above the size
// limit, a message that stops coming, an idle session, a message that grows
// its buffer) and the drain on the TCP wire (SESSION_DRAIN to a peer that
// announced it, none to one from before it, late calls refused). The HRPC
// side runs in this process against a raw TCP socket that plays the peer, on
// a free port of 127.0.0.1.

#include "hrpc_tests_common.hpp"

#include <memoria/reactor/hrpc/hrpc.hpp>
#include <memoria/reactor/reactor.hpp>
#include <memoria/reactor/socket.hpp>
#include <memoria/hrpc/hrpc_impl_session_base.hpp>

#include <chrono>
#include <cstring>
#include <functional>
#include <optional>
#include <string>
#include <vector>

using namespace memoria;
using namespace memoria::hrpc;

namespace {

constexpr UID256 SOME_ENDPOINT = UID256{11ull, 12ull, 13ull, 14ull};

// One whole frame from the stream: the header, then the rest of the size it
// declares.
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

// A raw TCP peer on a free port.
struct RawServer {
    reactor::ServerSocket socket;

    static RawServer make() {
        auto socket = require_value(reactor::ServerSocket::create(reactor::IPAddress(127, 0, 0, 1), 0));
        require_value(socket.listen());
        return RawServer{socket};
    }

    uint16_t port() const {
        return socket.port();
    }
};

// What the peer does after the session start: given the client's CALL frame,
// writes what it wants (or nothing) before the connection closes.
using PeerScript = std::function<Expected<void> (BinaryOutputStream&, const Bytes& call_frame)>;

// Accepts one connection; echoes the client's session start (it is a valid
// session start for the client too), reads one call, runs the script and
// closes the connection without a session close.
fibers::fiber run_peer(RawServer& server, PeerScript script)
{
    return fibers::fiber([&server, script]() -> Expected<void> {
        LOGOS_TRY(auto data, server.socket.accept());
        LOGOS_TRY(auto conn, reactor::ServerSocketConnection::create(std::move(data)));
        auto in = conn.input();
        auto out = conn.output();

        LOGOS_TRY(auto start, read_frame(in));
        LOGOS_TRY_VOID(out.write_fully(start.data(), start.size()));

        LOGOS_TRY(auto call, read_frame(in));
        LOGOS_TRY_VOID(script(out, call));
        return conn.close();
    });
}

// As run_peer(), with the connection's input for the script.
using PeerIoScript = std::function<Expected<void> (BinaryInputStream&, BinaryOutputStream&, const Bytes& call_frame)>;

fibers::fiber run_peer_io(RawServer& server, PeerIoScript script)
{
    return fibers::fiber([&server, script]() -> Expected<void> {
        LOGOS_TRY(auto data, server.socket.accept());
        LOGOS_TRY(auto conn, reactor::ServerSocketConnection::create(std::move(data)));
        auto in = conn.input();
        auto out = conn.output();

        LOGOS_TRY(auto start, read_frame(in));
        LOGOS_TRY_VOID(out.write_fully(start.data(), start.size()));

        LOGOS_TRY(auto call, read_frame(in));
        LOGOS_TRY_VOID(script(in, out, call));
        return conn.close();
    });
}

// A credit message: the total of bytes consumed from a channel.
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

struct ClientSide {
    PoolSharedPtr<st::Session> session;
    fibers::basic_fiber<void> loop;
    Expected<void> loop_result{};

    explicit ClientSide(uint16_t port, uint64_t window = 0)
    {
        auto cfg = TCPClientSocketConfig::of_host("127.0.0.1", port);
        if (window) {
            cfg.set_channel_buffer_size(window);
        }
        session = require_value(reactor::hrpc::open_tcp_session(cfg, st::EndpointRepository::make()));
        loop = fibers::fiber([s = session]() -> Expected<void> {
            return s->handle_messages();
        });
    }

    Expected<void> join() {
        return loop.join();
    }
};

Request some_request() {
    auto rq = Request::make();
    rq.set_parameter(ARG1, 1);
    return rq;
}

}


TEST_CASE( "A peer that disconnects mid-call fails the call with CLOSED" ) {
    auto server = RawServer::make();
    auto peer = run_peer(server, [](auto&, const Bytes&) -> Expected<void> {
        return {};
    });

    ClientSide client(server.port());

    auto call = require_value(client.session->call(SOME_ENDPOINT, some_request()));
    auto rs = call->wait();
    REQUIRE(!rs);
    CHECK(error_code(rs.error()) == ErrorCode::CLOSED);
    CHECK(call->is_completed());

    // The transport ended between messages: the session ends normally.
    require_value(client.join());
    require_value(peer.join());
    CHECK(client.session->is_closed());

    // A closed session takes no more calls.
    auto again = client.session->call(SOME_ENDPOINT, some_request());
    REQUIRE(!again);
    CHECK(error_code(again.error()) == ErrorCode::CLOSED);
}


TEST_CASE( "A peer that disconnects inside a message ends the session with END_OF_FILE" ) {
    auto server = RawServer::make();
    auto peer = run_peer(server, [](BinaryOutputStream& out, const Bytes& call) -> Expected<void> {
        // Half of the header of the response.
        Bytes rs = header_message(0, MessageType::RETURN, call_id_of(call));
        LOGOS_TRY_VOID(out.write_fully(rs.data(), rs.size() / 2));
        return {};
    });

    ClientSide client(server.port());

    auto call = require_value(client.session->call(SOME_ENDPOINT, some_request()));
    auto rs = call->wait();
    REQUIRE(!rs);
    CHECK(error_code(rs.error()) == ErrorCode::CLOSED);

    auto done = client.join();
    REQUIRE(!done);
    CHECK(has_error_code(done.error(), ErrorCode::END_OF_FILE));
    require_value(peer.join());
}


TEST_CASE( "A malformed response fails its call with PARSE_ERROR" ) {
    auto server = RawServer::make();
    auto peer = run_peer(server, [](BinaryOutputStream& out, const Bytes& call) -> Expected<void> {
        // A response without a document.
        Bytes rs = header_message(0, MessageType::RETURN, call_id_of(call));
        LOGOS_TRY_VOID(out.write_fully(rs.data(), rs.size()));
        return {};
    });

    ClientSide client(server.port());

    auto call = require_value(client.session->call(SOME_ENDPOINT, some_request()));
    auto rs = call->wait();
    REQUIRE(!rs);
    CHECK(error_code(rs.error()) == ErrorCode::PARSE_ERROR);

    // The session ends with the error.
    auto done = client.join();
    REQUIRE(!done);
    CHECK(error_code(done.error()) == ErrorCode::PARSE_ERROR);
    (void)peer.join();
}


TEST_CASE( "A malformed message ends the server's session with PARSE_ERROR" ) {
    auto endpoints = st::EndpointRepository::make();
    auto server = require_value(reactor::hrpc::make_tcp_server(TCPServerSocketConfig::of_host("127.0.0.1", 0), endpoints));
    require_value(server->listen());

    fibers::fiber server_loop([&]() -> Expected<void> {
        LOGOS_TRY(auto session, server->new_session());
        return session->handle_messages();
    });

    auto client = require_value(reactor::ClientSocket::create(reactor::IPAddress(127, 0, 0, 1), server->port()));
    auto out = client.output();

    Bytes bytes;
    SECTION("a size below a header") {
        bytes = header_message(0, MessageType::SESSION_START, PROTOCOL_VERSION.value());
        uint32_t size = 8;
        std::memcpy(bytes.data(), &size, sizeof(size));
    }
    SECTION("a size above the limit") {
        bytes = header_message(0, MessageType::SESSION_START, PROTOCOL_VERSION.value());
        uint32_t size = MESSAGE_SIZE_LIMIT + 8;
        std::memcpy(bytes.data(), &size, sizeof(size));
    }
    SECTION("an unknown message type") {
        bytes = header_message(0, static_cast<MessageType>(50), 0);
    }
    SECTION("a call before the session start") {
        bytes = header_message(HeaderOptF::ENDPOINT_ID | 0, MessageType::CALL, 2);
    }
    SECTION("a session start without a document") {
        bytes = header_message(0, MessageType::SESSION_START, PROTOCOL_VERSION.value());
    }
    SECTION("a credit message without its count") {
        bytes = header_message(0, MessageType::CALL_CHANNEL_CREDIT, 2);
    }
    SECTION("a session start with a credit field") {
        bytes = header_message(HeaderOptF::CREDIT | 0, MessageType::SESSION_START, PROTOCOL_VERSION.value());
    }
    SECTION("a session start whose document is garbage") {
        bytes = header_message(0, MessageType::SESSION_START, PROTOCOL_VERSION.value());
        size_t header_size = bytes.size();
        bytes.resize(header_size + 128, 0xAB);
        uint32_t size = static_cast<uint32_t>(bytes.size());
        std::memcpy(bytes.data(), &size, sizeof(size));
    }

    require_value(out.write_fully(bytes.data(), bytes.size()));

    auto done = server_loop.join();
    REQUIRE(!done);
    CHECK(error_code(done.error()) == ErrorCode::PARSE_ERROR);

    // The server closed the connection.
    uint8_t byte;
    auto in = client.input();
    auto rd = in.read_fully(&byte, 1);
    CHECK((!rd || *rd == 0));

    (void)client.close();
}


TEST_CASE( "A credit above the bytes sent ends the session with PARSE_ERROR" ) {
    auto server = RawServer::make();
    auto peer = run_peer(server, [](BinaryOutputStream& out, const Bytes& call) -> Expected<void> {
        // Nothing was pushed to the call's output channel yet.
        Bytes credit = credit_message(MessageType::CONTEXT_CHANNEL_CREDIT, call_id_of(call), 0, 1000);
        LOGOS_TRY_VOID(out.write_fully(credit.data(), credit.size()));
        return {};
    });

    ClientSide client(server.port());

    auto rq = some_request();
    rq.set_output_channels(1);
    auto call = require_value(client.session->call(SOME_ENDPOINT, rq));

    auto done = client.join();
    REQUIRE(!done);
    CHECK(has_error_code(done.error(), ErrorCode::PARSE_ERROR));
    CHECK(describe(done.error()).find("above the 0 bytes sent") != std::string::npos);
    (void)peer.join();
}


TEST_CASE( "A credit that goes back ends the session with PARSE_ERROR" ) {
    auto server = RawServer::make();
    auto peer = run_peer_io(server, [](BinaryInputStream& in, BinaryOutputStream& out, const Bytes& call) -> Expected<void> {
        LOGOS_TRY(auto pushed, read_frame(in));
        uint64_t size = pushed.size();
        Bytes credit = credit_message(MessageType::CONTEXT_CHANNEL_CREDIT, call_id_of(call), 0, size);
        LOGOS_TRY_VOID(out.write_fully(credit.data(), credit.size()));
        Bytes back = credit_message(MessageType::CONTEXT_CHANNEL_CREDIT, call_id_of(call), 0, size - 8);
        LOGOS_TRY_VOID(out.write_fully(back.data(), back.size()));
        return {};
    });

    ClientSide client(server.port());

    auto rq = some_request();
    rq.set_output_channels(1);
    auto call = require_value(client.session->call(SOME_ENDPOINT, rq));
    Message msg = Message::empty();
    msg.set_data(42);
    require_value(call->output_channel(0)->push(msg));

    auto done = client.join();
    REQUIRE(!done);
    CHECK(has_error_code(done.error(), ErrorCode::PARSE_ERROR));
    CHECK(describe(done.error()).find("below the previous one") != std::string::npos);
    (void)peer.join();
}


TEST_CASE( "A peer that ignores the channel window ends the session with PARSE_ERROR" ) {
    constexpr uint64_t WINDOW = 4096;
    auto server = RawServer::make();
    auto peer = run_peer(server, [](BinaryOutputStream& out, const Bytes& call) -> Expected<void> {
        // Messages of 3 KiB: the second starts below the window and is
        // allowed; the third starts past it.
        Message msg = Message::empty();
        msg.set_data(format_u8("{}", std::string(3000, 'x')));
        for (int c = 0; c < 3; c++) {
            Bytes frame = channel_message(MessageType::CONTEXT_CHANNEL_MESSAGE, call_id_of(call), 0, msg);
            LOGOS_TRY_VOID(out.write_fully(frame.data(), frame.size()));
        }
        return {};
    });

    // The peer echoes this side's session start, so the window is WINDOW.
    ClientSide client(server.port(), WINDOW);

    auto rq = some_request();
    rq.set_input_channels(1);
    auto call = require_value(client.session->call(SOME_ENDPOINT, rq));

    auto done = client.join();
    REQUIRE(!done);
    CHECK(has_error_code(done.error(), ErrorCode::PARSE_ERROR));
    CHECK(describe(done.error()).find("the window is 4096") != std::string::npos);
    (void)peer.join();
}


TEST_CASE( "A client of protocol version 1 is refused with UNSUPPORTED" ) {
    auto endpoints = st::EndpointRepository::make();
    auto server = require_value(reactor::hrpc::make_tcp_server(TCPServerSocketConfig::of_host("127.0.0.1", 0), endpoints));
    require_value(server->listen());

    fibers::fiber server_loop([&]() -> Expected<void> {
        LOGOS_TRY(auto session, server->new_session());
        return session->handle_messages();
    });

    auto client = require_value(reactor::ClientSocket::create(reactor::IPAddress(127, 0, 0, 1), server->port()));
    auto out = client.output();
    auto in = client.input();

    // A version 1 session start: the version is checked before the document.
    Bytes start = header_message(0, MessageType::SESSION_START, 1);
    require_value(out.write_fully(start.data(), start.size()));

    auto done = server_loop.join();
    REQUIRE(!done);
    CHECK(error_code(done.error()) == ErrorCode::UNSUPPORTED);
    CHECK(describe(done.error()).find("speaks HRPC protocol version 1, this side speaks version 2") != std::string::npos);

    // The server answered with its own session start, so the old peer learns
    // the version it is refused for, and then closed the connection.
    auto answer = require_value(read_frame(in));
    MessageHeader header;
    std::memcpy(&header, answer.data(), sizeof(header));
    CHECK(header.message_type() == MessageType::SESSION_START);
    CHECK(header.call_id() == PROTOCOL_VERSION.value());

    uint8_t byte;
    auto rd = in.read_fully(&byte, 1);
    CHECK((!rd || *rd == 0));
    (void)client.close();
}


TEST_CASE( "A server of protocol version 1 is refused with UNSUPPORTED" ) {
    auto server = RawServer::make();
    fibers::fiber peer([&server]() -> Expected<void> {
        LOGOS_TRY(auto data, server.socket.accept());
        LOGOS_TRY(auto conn, reactor::ServerSocketConnection::create(std::move(data)));
        auto in = conn.input();
        auto out = conn.output();

        // The client's start, answered as a version 1 server would: the
        // same document under version 1.
        LOGOS_TRY(auto start, read_frame(in));
        uint64_t version = 1;
        std::memcpy(start.data() + 8, &version, sizeof(version));
        LOGOS_TRY_VOID(out.write_fully(start.data(), start.size()));

        // The client closes the connection.
        uint8_t byte;
        (void)in.read_fully(&byte, 1);
        return conn.close();
    });

    ClientSide client(server.port());
    auto done = client.join();
    REQUIRE(!done);
    CHECK(error_code(done.error()) == ErrorCode::UNSUPPORTED);
    CHECK(describe(done.error()).find("speaks HRPC protocol version 1") != std::string::npos);
    (void)peer.join();
}


// ---------------------------------------------------------------- limits and the drain over TCP

namespace {

constexpr UID256 TCP_SLEEP = UID256{15ull, 16ull, 17ull, 18ull};
constexpr UID256 TCP_SIZE  = UID256{19ull, 20ull, 21ull, 22ull};

// Sleeps ARG1 ms.
Expected<Response> tcp_sleep_handler(ContextPtr ctx)
{
    LOGOS_TRY(auto params, ctx->request().parameters());
    LOGOS_TRY(int64_t ms, params.expect_i64(ARG1));
    fibers::this_fiber::sleep_for(std::chrono::milliseconds(ms));
    return Response::ok(ms);
}

// Counts its cancel listener's runs; waits until cancelled, at most 2 s, and
// then 200 ms more: the session ends while it runs.
constexpr UID256 TCP_CANCEL = UID256{23ull, 24ull, 25ull, 26ull};
int cancel_listener_runs = 0;

Expected<Response> tcp_cancel_handler(ContextPtr ctx)
{
    ctx->set_cancel_listener([] { cancel_listener_runs++; });
    auto until = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (!ctx->is_cancelled() && std::chrono::steady_clock::now() < until) {
        fibers::this_fiber::sleep_for(std::chrono::milliseconds(5));
    }
    fibers::this_fiber::sleep_for(std::chrono::milliseconds(200));
    return Response::ok(ctx->is_cancelled());
}

// A response of a string of ARG1 bytes.
constexpr UID256 TCP_BIG = UID256{27ull, 28ull, 29ull, 30ull};

Expected<Response> tcp_big_handler(ContextPtr ctx)
{
    LOGOS_TRY(auto params, ctx->request().parameters());
    LOGOS_TRY(int64_t n, params.expect_i64(ARG1));
    return Response::ok(U8String(std::string(static_cast<size_t>(n), 'x')));
}

// The length of its string parameter ARG1.
Expected<Response> tcp_size_handler(ContextPtr ctx)
{
    LOGOS_TRY(auto params, ctx->request().parameters());
    auto value = params.get(ARG1);
    if (!value || !value->as_str()) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "no string");
    }
    return Response::ok(static_cast<int64_t>(value->as_str()->size()));
}

// A frame with a document, as the session frames it.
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

// A session start of protocol version 2, with the features or without
// (a peer from before SESSION_DRAIN).
Bytes start_frame(bool features)
{
    auto meta = ConnectionMetadata::make();
    meta.set_channel_buffer_size(64 * 1024);
    if (features) {
        meta.set_features(SESSION_FEATURES);
    }
    return doc_frame(MessageType::SESSION_START, PROTOCOL_VERSION.value(), 0, meta.doc());
}

Bytes tcp_call_frame(CallID call_id, const UID256& endpoint, Request rq)
{
    return doc_frame(MessageType::CALL, call_id, HeaderOptF::ENDPOINT_ID | 0, rq.doc(), [&](MessageHeader& h) {
        h.set_opt_endpoint_id(endpoint);
    });
}

// The response in a RETURN frame.
Response response_of(const Bytes& frame)
{
    MessageHeader header;
    std::memcpy(&header, frame.data(), sizeof(header));
    auto buffer = allocate_system<uint8_t>(frame.size());
    std::memcpy(buffer.get(), frame.data(), frame.size());
    auto deleter = buffer.get_deleter();
    std::unique_ptr<uint8_t[], void (*)(void*)> owned(buffer.release(), deleter);
    auto doc = Doc::from_buffer(std::move(owned), frame.size(), header.header_size());
    REQUIRE(doc);
    return Response(doc->root_object().as_tiny_map());
}

// A TCP server of this process with its session's loop.
struct TcpServerSide {
    PoolSharedPtr<reactor::hrpc::TCPServer> server;
    PoolSharedPtr<st::Session> session;
    fibers::basic_fiber<void> loop;
    std::string result;

    explicit TcpServerSide(TCPServerSocketConfig cfg = TCPServerSocketConfig::of_host("127.0.0.1", 0))
    {
        auto endpoints = st::EndpointRepository::make();
        endpoints->add_handler(TCP_SLEEP, tcp_sleep_handler);
        endpoints->add_handler(TCP_SIZE, tcp_size_handler);
        endpoints->add_handler(TCP_CANCEL, tcp_cancel_handler);
        endpoints->add_handler(TCP_BIG, tcp_big_handler);
        server = require_value(reactor::hrpc::make_tcp_server(cfg, endpoints));
        require_value(server->listen());
        loop = fibers::fiber([this] {
            auto session = server->new_session();
            if (!session) {
                result = "no session";
                return;
            }
            this->session = *session;
            auto r = (*session)->handle_messages();
            result = r ? std::string("ok") : std::string(to_string(error_code(r.error())));
        });
    }

    ~TcpServerSide() {
        (void)server->stop(std::chrono::milliseconds(0));
        if (loop.joinable()) {
            (void)loop.join();
        }
    }
};

// A raw client that has started its session.
struct RawTcpClient {
    reactor::ClientSocket socket;
    BinaryInputStream in;
    BinaryOutputStream out;
    Bytes server_start;

    RawTcpClient(uint16_t port, bool features):
        socket(require_value(reactor::ClientSocket::create(reactor::IPAddress(127, 0, 0, 1), port))),
        in(socket.input()), out(socket.output())
    {
        Bytes start = start_frame(features);
        require_value(out.write_fully(start.data(), start.size()));
        server_start = require_value(read_frame(in));
    }

    void send(const Bytes& frame) {
        require_value(out.write_fully(frame.data(), frame.size()));
    }

    // The frames until the server closes the connection.
    std::vector<Bytes> frames_to_end()
    {
        std::vector<Bytes> frames;
        while (true) {
            auto frame = read_frame(in);
            if (!frame) {
                break;
            }
            frames.push_back(std::move(*frame));
        }
        return frames;
    }
};

Request sleep_rq(int64_t ms)
{
    auto rq = Request::make();
    rq.set_parameter(ARG1, ms);
    return rq;
}

bool is_refusal(const Response& rs)
{
    return rs.status_code() == StatusCode::ERROR && rs.error().type() == ErrorType::HRPC &&
           rs.error().get(HrpcError::CODE).value().as_i64().value() == static_cast<int64_t>(HrpcErrors::REFUSED);
}

}


TEST_CASE( "TCP: a message above the configured size ends the session before its body is read" ) {
    auto cfg = TCPServerSocketConfig::of_host("127.0.0.1", 0);
    cfg.set_max_message_bytes(1024 * 1024);
    TcpServerSide server(cfg);
    RawTcpClient client(server.server->port(), true);

    Bytes big = header_message(0, MessageType::CALL, 2);
    uint32_t size = 2 * 1024 * 1024;
    std::memcpy(big.data(), &size, sizeof(size));
    client.send(big);

    (void)server.loop.join();
    CHECK(server.result == "PARSE_ERROR");
    uint8_t byte;
    auto rd = client.in.read_fully(&byte, 1);
    CHECK((!rd || *rd == 0));
}


TEST_CASE( "TCP: a message that stops coming ends the session after the message timeout" ) {
    auto cfg = TCPServerSocketConfig::of_host("127.0.0.1", 0);
    cfg.set_message_timeout(std::chrono::milliseconds(300));
    TcpServerSide server(cfg);
    RawTcpClient client(server.server->port(), true);

    // A header that declares 60 MiB, then 10 bytes and nothing more: the
    // buffer is not 60 MiB, and the connection ends at the timeout.
    Bytes start = header_message(0, MessageType::CALL, 2);
    uint32_t size = 60 * 1024 * 1024;
    std::memcpy(start.data(), &size, sizeof(size));
    start.resize(start.size() + 10, 0);
    auto t0 = std::chrono::steady_clock::now();
    client.send(start);

    (void)server.loop.join();
    auto took = std::chrono::steady_clock::now() - t0;
    CHECK(server.result == "IO");
    CHECK(took >= std::chrono::milliseconds(250));
    CHECK(took < std::chrono::milliseconds(3000));
}


TEST_CASE( "TCP: an idle session is not timed out, and a large message arrives whole" ) {
    auto cfg = TCPServerSocketConfig::of_host("127.0.0.1", 0);
    cfg.set_message_timeout(std::chrono::milliseconds(100));
    TcpServerSide server(cfg);

    auto ccfg = TCPClientSocketConfig::of_host("127.0.0.1", server.server->port());
    ccfg.set_message_timeout(std::chrono::milliseconds(100));
    auto session = require_value(reactor::hrpc::open_tcp_session(ccfg, st::EndpointRepository::make()));
    fibers::fiber loop([&] { (void)session->handle_messages(); });

    // Idle for longer than the timeout: between messages nothing is timed.
    fibers::this_fiber::sleep_for(std::chrono::milliseconds(400));

    // 5 MiB in one request: the buffer grows from 1 MiB as it comes.
    auto rq = Request::make();
    rq.set_parameter(ARG1, format_u8("{}", std::string(5 * 1024 * 1024, 'q')));
    auto rs = require_value(require_value(session->call(TCP_SIZE, rq))->wait());
    CHECK(rs.status_code() == StatusCode::OK);
    CHECK(rs.result().value().as_i64().value() == 5 * 1024 * 1024);

    require_value(session->close());
    (void)loop.join();
}


TEST_CASE( "TCP: the server's stop sends SESSION_DRAIN to a peer that announced it" ) {
    TcpServerSide server;
    RawTcpClient client(server.server->port(), true);
    REQUIRE(message_type_of(client.server_start) == MessageType::SESSION_START);

    client.send(tcp_call_frame(2, TCP_SLEEP, sleep_rq(300)));
    fibers::this_fiber::sleep_for(std::chrono::milliseconds(50));
    fibers::fiber stopper([&] { (void)server.server->stop(std::chrono::milliseconds(5'000)); });

    // The drain comes first: the limit is the largest call served plus one.
    auto drain = require_value(read_frame(client.in));
    REQUIRE(message_type_of(drain) == MessageType::SESSION_DRAIN);
    CHECK(call_id_of(drain) == 3);
    CHECK(drain.size() == MessageHeader::basic_size());

    // A call past the limit is refused; the running one finishes; then the
    // server closes.
    client.send(tcp_call_frame(4, TCP_SLEEP, sleep_rq(0)));
    auto frames = client.frames_to_end();
    (void)stopper.join();

    bool refused = false, finished = false, closed = false;
    for (auto& f: frames) {
        if (message_type_of(f) == MessageType::RETURN && call_id_of(f) == 4) {
            refused = is_refusal(response_of(f));
        }
        if (message_type_of(f) == MessageType::RETURN && call_id_of(f) == 2) {
            finished = response_of(f).status_code() == StatusCode::OK;
        }
        closed = closed || message_type_of(f) == MessageType::SESSION_CLOSE;
    }
    CHECK(refused);
    CHECK(finished);
    CHECK(closed);
    (void)server.loop.join();
    CHECK(server.result == "ok");
}


TEST_CASE( "TCP: a peer from before SESSION_DRAIN gets none, and its late call is refused" ) {
    TcpServerSide server;
    RawTcpClient client(server.server->port(), false);

    client.send(tcp_call_frame(2, TCP_SLEEP, sleep_rq(300)));
    fibers::this_fiber::sleep_for(std::chrono::milliseconds(50));
    fibers::fiber stopper([&] { (void)server.server->stop(std::chrono::milliseconds(5'000)); });
    // stop() drains at once; the call goes after it.
    fibers::this_fiber::sleep_for(std::chrono::milliseconds(50));
    client.send(tcp_call_frame(4, TCP_SLEEP, sleep_rq(0)));

    auto frames = client.frames_to_end();
    (void)stopper.join();

    bool drained = false, refused = false, finished = false;
    for (auto& f: frames) {
        drained = drained || message_type_of(f) == MessageType::SESSION_DRAIN;
        if (message_type_of(f) == MessageType::RETURN && call_id_of(f) == 4) {
            refused = is_refusal(response_of(f));
        }
        if (message_type_of(f) == MessageType::RETURN && call_id_of(f) == 2) {
            finished = response_of(f).status_code() == StatusCode::OK;
        }
    }
    CHECK(!drained);
    CHECK(refused);
    CHECK(finished);
}


// ---------------------------------------------------------------- M-R6 (docs/memoria-review.md)

TEST_CASE( "M-R6: a second RETURN leaves the call's open input channel to the session's end", "[memoria-review][mr6-ret]" ) {
    // The peer answers twice, then closes the connection: the client's
    // reader of the call's input channel ends with the session. The second
    // RETURN unregistered the call, and the reader hung for ever.
    auto server = RawServer::make();
    auto peer = run_peer(server, [](BinaryOutputStream& out, const Bytes& call) -> Expected<void> {
        Bytes rs = doc_frame(MessageType::RETURN, call_id_of(call), 0, Response::ok(int64_t{1}).doc());
        LOGOS_TRY_VOID(out.write_fully(rs.data(), rs.size()));
        LOGOS_TRY_VOID(out.write_fully(rs.data(), rs.size()));
        fibers::this_fiber::sleep_for(std::chrono::milliseconds(50));
        return {};
    });

    ClientSide client(server.port());
    auto rq = some_request();
    rq.set_input_channels(1);
    auto call = require_value(client.session->call(SOME_ENDPOINT, rq));
    require_value(call->wait());

    bool ended = false;
    fibers::fiber reader([&, channel = call->input_channel(0)] {
        Message msg;
        while (true) {
            auto popped = channel->pop(msg);
            if (!popped || !*popped) {
                break;
            }
        }
        ended = true;
    });
    for (int c = 0; c < 200 && !ended; c++) {
        fibers::this_fiber::sleep_for(std::chrono::milliseconds(10));
    }
    CHECK(ended);
    if (ended) {
        reader.join();
    }
    else {
        reader.detach();    // lost: nothing will wake it
    }
    (void)client.join();
    (void)peer.join();
}


TEST_CASE( "M-R6: a CALL with the ID of a running call ends the session with PARSE_ERROR", "[memoria-review][mr6-call]" ) {
    // It was dropped without an answer.
    TcpServerSide server;
    RawTcpClient client(server.server->port(), true);
    client.send(tcp_call_frame(2, TCP_SLEEP, sleep_rq(300)));
    client.send(tcp_call_frame(2, TCP_SLEEP, sleep_rq(300)));
    fibers::this_fiber::sleep_for(std::chrono::milliseconds(100));
    require_value(client.socket.close());
    (void)server.loop.join();
    CHECK(server.result == "PARSE_ERROR");
}


TEST_CASE( "M-R6: a stop with a drain of milliseconds::max() lets a running call finish", "[memoria-review][mr6-drain]" ) {
    // now + drain overflowed: every session was closed at once.
    TcpServerSide server;
    auto ccfg = TCPClientSocketConfig::of_host("127.0.0.1", server.server->port());
    auto session = require_value(reactor::hrpc::open_tcp_session(ccfg, st::EndpointRepository::make()));
    fibers::fiber loop([&] { (void)session->handle_messages(); });

    auto call = require_value(session->call(TCP_SLEEP, sleep_rq(200)));
    fibers::this_fiber::sleep_for(std::chrono::milliseconds(50));
    (void)server.server->stop(std::chrono::milliseconds::max());
    auto rs = call->wait();
    REQUIRE(rs);
    CHECK(rs->status_code() == StatusCode::OK);
    (void)session->close();
    (void)loop.join();
}


TEST_CASE( "M-R6: a handler's cancel listener runs once", "[memoria-review][mr6-cancel]" ) {
    // A CANCEL_CALL, the session's end and the read loop's end each ran it.
    cancel_listener_runs = 0;
    {
        TcpServerSide server;
        auto ccfg = TCPClientSocketConfig::of_host("127.0.0.1", server.server->port());
        auto session = require_value(reactor::hrpc::open_tcp_session(ccfg, st::EndpointRepository::make()));
        fibers::fiber loop([&] { (void)session->handle_messages(); });

        auto call = require_value(session->call(TCP_CANCEL, Request::make()));
        fibers::this_fiber::sleep_for(std::chrono::milliseconds(50));
        require_value(call->cancel());
        fibers::this_fiber::sleep_for(std::chrono::milliseconds(50));
        (void)session->close();
        (void)loop.join();
        (void)server.loop.join();
        fibers::this_fiber::sleep_for(std::chrono::milliseconds(300));
    }
    CHECK(cancel_listener_runs == 1);
}


TEST_CASE( "M-R6: a completion function set after the call completed runs", "[memoria-review][mr6-completion]" ) {
    TcpServerSide server;
    auto ccfg = TCPClientSocketConfig::of_host("127.0.0.1", server.server->port());
    auto session = require_value(reactor::hrpc::open_tcp_session(ccfg, st::EndpointRepository::make()));
    fibers::fiber loop([&] { (void)session->handle_messages(); });

    auto call = require_value(session->call(TCP_SLEEP, sleep_rq(1)));
    require_value(call->wait());
    int runs = 0;
    int64_t value = -1;
    call->on_complete([&](Expected<Response> rs) {
        runs++;
        if (rs) {
            value = rs->result().value().as_i64().value();
        }
    });
    call = decltype(call){};    // the function holds no call
    fibers::this_fiber::sleep_for(std::chrono::milliseconds(20));
    CHECK(runs == 1);
    CHECK(value == 1);
    (void)session->close();
    (void)loop.join();
}


// M-R20 (M-R6's open item): a peer that stopped reading held the stop: the
// SESSION_DRAIN and the SESSION_CLOSE waited in the write path, up to the
// write timeout each (for ever with none), past the drain deadline.
TEST_CASE( "M-R20: the server's stop keeps its deadline against a peer that stopped reading", "[memoria-review]" ) {
    TcpServerSide server;
    RawTcpClient client(server.server->port(), true);

    // Responses the client never reads fill the socket's buffers; the
    // server's writer then waits in the write path.
    for (CallID id = 2; id < 2 + 2 * 48; id += 2) {
        client.send(tcp_call_frame(id, TCP_BIG, sleep_rq(512 * 1024)));
    }
    fibers::this_fiber::sleep_for(std::chrono::milliseconds(300));

    auto t0 = std::chrono::steady_clock::now();
    (void)server.server->stop(std::chrono::milliseconds(300));
    auto took = std::chrono::steady_clock::now() - t0;
    CHECK(took < std::chrono::seconds(3));
    (void)server.loop.join();
}


// M-R20 (M-R6's open item): the windows bound each channel, nothing bounded
// the session. Past its input budget the session reads no more until its
// handlers read; one message may pass it.
TEST_CASE( "M-R20: a session holds at most its input budget of unread channel data", "[memoria-review]" ) {
    constexpr uint64_t BUDGET = 128 * 1024;
    auto cfg = TCPServerSocketConfig::of_host("127.0.0.1", 0);
    cfg.set_max_session_input_bytes(BUDGET);
    TcpServerSide server(cfg);
    RawTcpClient client(server.server->port(), true);

    // Eight calls whose handlers sleep without reading their input, each
    // sent 50 KiB, within its 64 KiB window: 400 KiB in all.
    Message msg = Message::empty();
    msg.set_data(format_u8("{}", std::string(10'000, 'x')));
    for (CallID id = 2; id < 2 + 2 * 8; id += 2) {
        auto rq = sleep_rq(1'000);
        rq.set_output_channels(1);
        client.send(tcp_call_frame(id, TCP_SLEEP, rq));
        for (int c = 0; c < 5; c++) {
            client.send(channel_message(MessageType::CALL_CHANNEL_MESSAGE, id, 0, msg));
        }
    }
    fibers::this_fiber::sleep_for(std::chrono::milliseconds(300));
    REQUIRE(!server.session.is_null());
    auto& impl = dynamic_cast<st::HRPCSessionBase&>(*server.session);
    CHECK(impl.input_buffered() > BUDGET);
    CHECK(impl.input_buffered() <= BUDGET + 11'000);

    // The handlers end without reading: their inputs are released, and the
    // session reads the rest.
    auto frames = std::vector<Bytes>{};
    while (frames.size() < 8) {
        auto f = read_frame(client.in);
        REQUIRE(f);
        if (message_type_of(*f) == MessageType::RETURN) {
            frames.push_back(std::move(*f));
        }
    }
    CHECK(impl.input_buffered() == 0);
}
