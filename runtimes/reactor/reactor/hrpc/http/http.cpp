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

// HRPC over HTTP/2 and HTTP/3 (docs/hrpc-transport.md, "HTTP/2 and HTTP/3").
//
// A session's provider reads and writes one HTTP stream: on the server the
// SessionStream of the session route's handler, on the client an
// Http2Stream or Http3Stream. The provider frames messages as TCP does; the
// session validates the rest. The server's route handler hands the session
// to new_session() and then waits, in its own fiber, until the session is
// over and no fiber is inside the stream: the stream lives only while the
// handler runs.

#include <memoria/reactor/hrpc/http.hpp>
#include <memoria/reactor/hrpc/session.hpp>

#include <memoria/fibers/condition_variable.hpp>
#include <memoria/fibers/fiber.hpp>
#include <memoria/fibers/mutex.hpp>

#include <algorithm>
#include <charconv>
#include <cstring>
#include <deque>
#include <span>
#include <vector>

namespace memoria::reactor::hrpc {

namespace {

using Clock = std::chrono::steady_clock;

std::string version_text() {
    return std::to_string(PROTOCOL_VERSION.value());
}

ProtocolConfig protocol_config(const HttpSessionOptions& options)
{
    ProtocolConfig config(memoria::hrpc::detail::make_root_record(2));
    config.set_channel_buffer_size(options.channel_buffer_size);
    config.set_max_concurrent_calls(options.max_concurrent_calls);
    return config;
}

// One HTTP stream as the provider sees it, on either side.
class StreamPort {
public:
    virtual ~StreamPort() noexcept = default;
    virtual Expected<std::span<const uint8_t>> read() = 0;
    virtual Expected<void> write(std::string_view data) = 0;
    virtual Expected<void> write_owned(http::OwnedBytes bytes) = 0;
    // This side's end of the stream (END_STREAM, FIN).
    virtual Expected<void> finish() = 0;
    // Ends the stream at once (a reset); fibers inside it wake.
    virtual void reset() noexcept = 0;
    // Reset by either side, or gone with the connection.
    virtual bool is_reset() const noexcept = 0;
};

class ServerPort final: public StreamPort {
    http::SessionStream& s_;
public:
    explicit ServerPort(http::SessionStream& s) noexcept: s_(s) {}
    Expected<std::span<const uint8_t>> read() override {return s_.read();}
    Expected<void> write(std::string_view data) override {return s_.write(data);}
    Expected<void> write_owned(http::OwnedBytes bytes) override {return s_.write_owned(std::move(bytes));}
    Expected<void> finish() override {return s_.finish({});}
    void reset() noexcept override {s_.close_now();}
    bool is_reset() const noexcept override {return s_.is_reset();}
};

class H2ClientPort final: public StreamPort {
    std::shared_ptr<HttpConnection> connection_;
    std::unique_ptr<http::Http2Stream> s_;
public:
    H2ClientPort(std::shared_ptr<HttpConnection> connection, std::unique_ptr<http::Http2Stream> s) noexcept:
        connection_(std::move(connection)), s_(std::move(s))
    {}
    ~H2ClientPort() noexcept override {
        s_.reset();     // before the connection it belongs to
    }
    Expected<std::span<const uint8_t>> read() override {return s_->read();}
    Expected<void> write(std::string_view data) override {return s_->write(data);}
    Expected<void> write_owned(http::OwnedBytes bytes) override {return s_->write_owned(std::move(bytes));}
    Expected<void> finish() override {return s_->finish();}
    void reset() noexcept override {s_->reset();}
    bool is_reset() const noexcept override {return s_->reset_code() != 0 || s_->closed();}
};

class H3ClientPort final: public StreamPort {
    std::shared_ptr<HttpConnection> connection_;
    std::unique_ptr<http::Http3Stream> s_;
public:
    H3ClientPort(std::shared_ptr<HttpConnection> connection, std::unique_ptr<http::Http3Stream> s) noexcept:
        connection_(std::move(connection)), s_(std::move(s))
    {}
    ~H3ClientPort() noexcept override {
        s_.reset();
    }
    Expected<std::span<const uint8_t>> read() override {return s_->read();}
    Expected<void> write(std::string_view data) override {return s_->write(data);}
    Expected<void> write_owned(http::OwnedBytes bytes) override {return s_->write_owned(std::move(bytes));}
    Expected<void> finish() override {return s_->finish();}
    void reset() noexcept override {s_->reset();}
    bool is_reset() const noexcept override {return s_->reset_code() != 0 || s_->closed();}
};


// What the provider, the server's route handler and the client's linger
// fiber share.
struct StreamState {
    std::unique_ptr<StreamPort> port;       // null once the stream is gone
    U8String peer;
    std::size_t owned_write_bytes{};
    std::size_t max_message_bytes{};

    fibers::mutex mutex;
    fibers::condition_variable changed;
    bool closed{false};                     // this side closed
    bool read_ended{false};                 // the peer's end came, or a read failed
    bool event{false};                      // the server: drain, reset or the connection's end
    uint32_t calls{0};                      // reads and writes in progress

    // The piece of the body the reader is in.
    std::span<const uint8_t> piece;
    std::size_t piece_pos{0};

    void notify() noexcept {
        changed.notify_all();
    }
};

// A read or a write in progress: the server's handler waits for none before
// the stream goes.
class CallGuard {
    StreamState& s_;
public:
    explicit CallGuard(StreamState& s) noexcept: s_(s) {s_.calls++;}
    ~CallGuard() noexcept {
        s_.calls--;
        s_.notify();
    }
};


class HttpMessageProvider final: public st::MessageProvider {
    std::shared_ptr<StreamState> s_;
    std::chrono::milliseconds linger_;
    bool client_;

public:
    HttpMessageProvider(std::shared_ptr<StreamState> state, std::chrono::milliseconds linger, bool client) noexcept:
        s_(std::move(state)), linger_(linger), client_(client)
    {}

    ~HttpMessageProvider() noexcept override = default;

    bool needs_session_id() override {
        return false;
    }

    U8String peer() override {
        return s_->peer;
    }

    // Closed by this side (a reset stream is closed when the session closes
    // it, so that close() still reaches the stream).
    bool is_closed() override {
        return s_->closed || !s_->port;
    }

    Expected<RawMessagePtr> read_message() override;
    Expected<void> write_message(const MessageHeader& header, const uint8_t* data) override;
    Expected<void> write_message(const MessageHeader& header, st::MessageBuffer&& buffer) override;
    Expected<void> close() override;

private:
    Unexpected gone() const {
        return make_error(ErrorCode::CLOSED, "HRPC: the stream to {} is closed", s_->peer);
    }
    // Copies up to `size` bytes of the body into `out`: 0 at its end.
    Expected<std::size_t> take(uint8_t* out, std::size_t size);
    Expected<void> write_bytes(std::size_t size, const uint8_t* data, st::MessageBuffer* buffer);
};


Expected<std::size_t> HttpMessageProvider::take(uint8_t* out, std::size_t size)
{
    StreamState& s = *s_;
    std::size_t n = 0;
    while (n < size)
    {
        if (s.piece_pos == s.piece.size())
        {
            if (s.read_ended || !s.port) {
                break;
            }
            auto piece = s.port->read();
            if (!piece) {
                s.read_ended = true;
                s.notify();
                return std::unexpected(std::move(piece.error()));
            }
            s.piece = *piece;
            s.piece_pos = 0;
            if (s.piece.empty()) {
                s.read_ended = true;
                s.notify();
                break;
            }
        }
        std::size_t k = std::min(size - n, s.piece.size() - s.piece_pos);
        std::memcpy(out + n, s.piece.data() + s.piece_pos, k);
        s.piece_pos += k;
        n += k;
    }
    return n;
}

Expected<RawMessagePtr> HttpMessageProvider::read_message()
{
    StreamState& s = *s_;
    if (!s.port) {
        return gone();
    }
    CallGuard guard(s);

    constexpr size_t basic_header_size = MessageHeader::basic_size();
    alignas(MessageHeader) uint8_t header_buf[basic_header_size]{0,};

    MEMORIA_TRY_CONTEXT(size_t sz1, take(header_buf, sizeof(header_buf)),
        "HRPC: reading a message header from {}", s.peer);
    if (sz1 == 0) {
        // The peer ended the stream between messages.
        return RawMessagePtr{nullptr, ::free};
    }
    if (sz1 < sizeof(header_buf)) {
        return make_error(ErrorCode::END_OF_FILE,
            "HRPC: {} ended the stream inside a message header ({} of {} bytes)", s.peer, sz1, sizeof(header_buf));
    }

    MessageHeader* header = ptr_cast<MessageHeader>(header_buf);
    size_t message_size = header->message_size();
    // The session's limit, and a buffer that grows with what arrives, as on
    // TCP (M-R6: the stream took MESSAGE_SIZE_LIMIT, not the configured
    // limit, and allocated the whole declared size for a header alone,
    // unchecked).
    if (message_size < basic_header_size || message_size > s.max_message_bytes) {
        return make_error(ErrorCode::PARSE_ERROR,
            "HRPC: a message from {} has size {}, outside [{}, {}]", s.peer, message_size, basic_header_size, s.max_message_bytes);
    }

    constexpr size_t INITIAL_BYTES = 1024 * 1024;
    size_t capacity = std::min(message_size, INITIAL_BYTES);
    auto buffer = allocate_system<uint8_t>(capacity);
    if (!buffer) {
        panic("HRPC: out of memory for a message of {} bytes", capacity);
    }
    std::memcpy(buffer.get(), header_buf, basic_header_size);

    size_t fill = basic_header_size;
    while (fill < message_size)
    {
        if (fill == capacity) {
            capacity = std::min(message_size, capacity * 2);
            auto grown = reallocate_system<uint8_t>(buffer.get(), capacity);
            if (!grown) {
                panic("HRPC: out of memory for a message of {} bytes", capacity);
            }
            (void)buffer.release();
            buffer = std::move(grown);
        }
        MEMORIA_TRY_CONTEXT(size_t got, take(buffer.get() + fill, capacity - fill),
            "HRPC: reading a message of {} bytes from {}", message_size, s.peer);
        if (got == 0) {
            return make_error(ErrorCode::END_OF_FILE,
                "HRPC: {} ended the stream inside a message ({} of {} bytes)", s.peer, fill, message_size);
        }
        fill += got;
    }
    return std::move(buffer);
}

Expected<void> HttpMessageProvider::write_bytes(std::size_t size, const uint8_t* data, st::MessageBuffer* buffer)
{
    StreamState& s = *s_;
    if (s.closed || !s.port) {
        return make_error(ErrorCode::CLOSED, "HRPC: writing a message of {} bytes to {}: the stream is closed", size, s.peer);
    }
    CallGuard guard(s);
    Expected<void> written;
    if (buffer && size >= s.owned_write_bytes)
    {
        // The stream keeps the message's buffer until it is sent (HTTP/2)
        // or acknowledged (HTTP/3).
        auto owner = std::make_unique<st::MessageBuffer>(std::move(*buffer));
        written = s.port->write_owned(http::OwnedBytes::of(std::move(owner), data, size));
    }
    else {
        written = s.port->write(std::string_view(reinterpret_cast<const char*>(data), size));
    }
    MEMORIA_TRY_VOID_CONTEXT(std::move(written), "HRPC: writing a message of {} bytes to {}", size, s.peer);
    return {};
}

Expected<void> HttpMessageProvider::write_message(const MessageHeader& header, const uint8_t* data) {
    return write_bytes(header.message_size(), data, nullptr);
}

Expected<void> HttpMessageProvider::write_message(const MessageHeader& header, st::MessageBuffer&& buffer)
{
    const uint8_t* data = buffer.data();
    return write_bytes(header.message_size(), data, &buffer);
}

Expected<void> HttpMessageProvider::close()
{
    StreamState& s = *s_;
    if (s.closed) {
        return {};
    }
    s.closed = true;
    Expected<void> result;
    if (s.port && !s.port->is_reset())
    {
        auto finished = s.port->finish();
        if (!finished && !has_error_code(finished.error(), ErrorCode::CLOSED)) {
            result = with_context(std::move(finished.error()), "HRPC: ending the stream to {}", s.peer);
        }
    }
    s.notify();

    if (client_ && s.port && !s.read_ended && linger_.count() > 0)
    {
        // A reader may wait for the server's end of the stream; one that
        // does not come in time is a reset.
        fibers::fiber([state = s_, linger = linger_] {
            auto until = fibers::detail::deadline_after(linger);
            {
                std::unique_lock<fibers::mutex> lock(state->mutex);
                while (!state->read_ended && state->port && Clock::now() < until) {
                    state->changed.wait_until(lock, until);
                }
            }
            if (!state->read_ended && state->port) {
                state->port->reset();
            }
        }).detach();
    }
    return result;
}


// ---------------------------------------------------------------- the server

struct ServerState {
    PoolSharedPtr<st::EndpointRepository> endpoints;
    HttpSessionOptions options;
    std::deque<PoolSharedPtr<st::Session>> queue;
    fibers::mutex mutex;
    fibers::condition_variable changed;
    bool stopping{false};
    // The sessions made, for stop()'s drain.
    std::vector<pool::WeakPtr<st::Session>> sessions;
};

http::Response text_response(int status, std::string text) {
    return http::Response::text(status, std::move(text));
}

// The route handler: one session per stream, for as long as it lasts.
Expected<void> serve_session(const std::shared_ptr<ServerState>& server, http::Request& request, http::SessionStream& stream)
{
    auto answer = [&](int status, std::string_view text, http::Headers headers = {}) -> Expected<void> {
        http::Response response = text_response(status, std::string(text) + "\n");
        for (auto& h: headers) {
            response.header(h.first, h.second);
        }
        LOGOS_TRY_VOID(stream.start(response.status, response.headers, response.body.size()));
        LOGOS_TRY_VOID(stream.write(response.body));
        return stream.finish({});
    };

    auto content_type = request.find_header("content-type");
    if (!content_type || *content_type != HRPC_CONTENT_TYPE) {
        return answer(415, "415 Unsupported Media Type: an HRPC session is application/x-memoria-hrpc");
    }
    std::string ours = version_text();
    auto version = request.find_header(HRPC_VERSION_HEADER);
    if (!version || *version != ours) {
        return answer(400, "400 Bad Request: another HRPC version", {{std::string(HRPC_VERSION_HEADER), ours}});
    }
    if (server->stopping || stream.draining()) {
        return answer(503, "503 Service Unavailable: the server is stopping");
    }

    LOGOS_TRY_VOID(stream.start(200, {{"content-type", std::string(HRPC_CONTENT_TYPE)},
                                      {std::string(HRPC_VERSION_HEADER), ours}}));

    const HttpSessionOptions& options = server->options;
    auto state = std::make_shared<StreamState>();
    state->port = std::make_unique<ServerPort>(stream);
    state->peer = format_u8("{} {} stream {}", stream.protocol(), stream.address(), stream.stream_id());
    state->owned_write_bytes = options.owned_write_bytes;
    state->max_message_bytes = std::min<uint64_t>(options.max_message_bytes, MESSAGE_SIZE_LIMIT);

    auto provider = make_pooled<HttpMessageProvider>(state, options.linger, false);
    PoolSharedPtr<st::Session> session = make_pooled<ReactorHRPCSession>(
        server->endpoints, PoolSharedPtr<st::MessageProvider>(provider), protocol_config(options), SessionSide::SERVER);

    stream.set_observer([raw = state.get()] {
        raw->event = true;
        raw->notify();
    });
    server->queue.push_back(session);
    std::erase_if(server->sessions, [](pool::WeakPtr<st::Session>& w) { return w.lock().is_null(); });
    server->sessions.emplace_back(session);
    server->changed.notify_all();

    // The stream lives while this fiber does: wait until the session is
    // over and no fiber is inside the stream. The server's stop and a reset
    // with no reader end the session from here.
    // Nothing between a check and the wait below switches fibers, so no
    // notification is lost.
    bool close_asked = false;
    Clock::time_point linger_until = Clock::time_point::max();
    while (true)
    {
        if (state->closed && state->calls == 0) {
            break;
        }
        if (!close_asked && !state->closed && (stream.draining() || (stream.is_reset() && state->calls == 0))) {
            // Stopping: SESSION_CLOSE, then the end of the stream. Reset
            // with no fiber inside the stream: no one else will notice.
            close_asked = true;
            (void)session->close();
            continue;
        }
        if (state->closed)
        {
            // A fiber still reads: the client's end of the stream should
            // follow ours; past the linger the stream is reset.
            auto now = Clock::now();
            if (linger_until == Clock::time_point::max()) {
                linger_until = now + options.linger;
            }
            else if (now >= linger_until) {
                stream.close_now();
                linger_until = now + std::chrono::hours(1);
                continue;
            }
        }
        std::unique_lock<fibers::mutex> lock(state->mutex);
        if (!state->event) {
            if (state->closed) {
                state->changed.wait_until(lock, linger_until);
            }
            else {
                state->changed.wait(lock);
            }
        }
        state->event = false;
    }

    stream.set_observer({});
    state->port.reset();
    return {};
}


class HttpServerImpl final: public HttpServer {
    HttpServerConfig config_;
    http::Routes routes_;
    std::shared_ptr<ServerState> state_;
    std::unique_ptr<http::Server> server_;

public:
    HttpServerImpl(HttpServerConfig config, const PoolSharedPtr<st::EndpointRepository>& endpoints, http::Routes routes):
        config_(std::move(config)),
        routes_(std::move(routes)),
        state_(std::make_shared<ServerState>())
    {
        state_->endpoints = endpoints;
        state_->options = config_.session;
    }

    ~HttpServerImpl() noexcept override
    {
        if (server_) {
            (void)stop(std::chrono::milliseconds(0));
        }
    }

    Expected<void> listen() override
    {
        if (server_) {
            return make_error(ErrorCode::INVALID_ARGUMENT, "HRPC: the HTTP server listens already");
        }
        http::Routes routes = routes_;
        routes.add_session(http::Method::POST, config_.session.path,
            [state = state_](http::Request& request, http::SessionStream& stream) -> Expected<void> {
                return serve_session(state, request, stream);
            });
        MEMORIA_TRY_CONTEXT(server_, http::Server::start(config_.http, std::move(routes)),
            "HRPC: starting an HTTP server on {}:{}", config_.http.address, config_.http.port);
        return {};
    }

    Expected<PoolSharedPtr<st::Session>> new_session() override
    {
        ServerState& s = *state_;
        std::unique_lock<fibers::mutex> lock(s.mutex);
        while (s.queue.empty() && !s.stopping) {
            s.changed.wait(lock);
        }
        if (s.queue.empty()) {
            return make_error(ErrorCode::CLOSED, "HRPC: the HTTP server on port {} is stopping", port());
        }
        auto session = std::move(s.queue.front());
        s.queue.pop_front();
        return session;
    }

    uint16_t port() const override {
        return server_ ? server_->port() : 0;
    }

    uint16_t h3_port() const override {
        return server_ ? server_->h3_port() : 0;
    }

    http::ServerStats stats() const override {
        return server_ ? server_->stats() : http::ServerStats{};
    }

    Expected<void> stop(std::chrono::milliseconds drain) override
    {
        ServerState& s = *state_;
        s.stopping = true;
        s.changed.notify_all();
        // Sessions nobody took: no one will run them.
        auto queued = std::move(s.queue);
        s.queue.clear();
        for (auto& session: queued) {
            (void)session->close();
        }
        // The sessions drain first: their running calls finish, new ones
        // are refused.
        auto until = fibers::detail::deadline_after(drain);    // saturated (M-R6)
        std::vector<PoolSharedPtr<st::Session>> live;
        for (auto& weak: s.sessions) {
            if (auto session = weak.lock(); !session.is_null()) {
                live.push_back(session);
            }
        }
        s.sessions.clear();
        drain_sessions(live, drain);
        if (!server_) {
            return {};
        }
        auto left = until == Clock::time_point::max()
            ? std::chrono::milliseconds::max()
            : std::max(std::chrono::duration_cast<std::chrono::milliseconds>(until - Clock::now()), std::chrono::milliseconds(0));
        auto stopped = server_->stop(left);
        server_.reset();
        return stopped;
    }
};


Unexpected open_failure(const HttpConnection& c, const HttpSessionOptions& options, int status)
{
    ErrorCode code = ErrorCode::IO;
    std::string_view why = "an unexpected answer";
    switch (status) {
        case 404: case 405: code = ErrorCode::NOT_FOUND; why = "no session route"; break;
        case 400: case 415: case 505: code = ErrorCode::UNSUPPORTED; why = "another HRPC version or protocol"; break;
        case 503: code = ErrorCode::CLOSED; why = "no more sessions"; break;
        default: break;
    }
    return make_error(code, "HRPC: opening a session with {} {} at {}: {} {}",
        c.protocol(), c.address(), options.path, status, why);
}

}


// ---------------------------------------------------------------- the client

HttpConnection::HttpConnection(Key, std::unique_ptr<http::Http2Client> h2, std::unique_ptr<http::Http3Client> h3,
                               std::string protocol, std::string address) noexcept:
    h2_(std::move(h2)), h3_(std::move(h3)), protocol_(std::move(protocol)), address_(std::move(address))
{}

HttpConnection::~HttpConnection() noexcept = default;

Expected<std::shared_ptr<HttpConnection>> HttpConnection::connect_h2(
    const reactor::IPAddress& address, uint16_t port, http::Http2ClientConfig config)
{
    std::string protocol = config.tls ? "h2" : "h2c";
    std::string where = fmt::format("{}:{}", address, port);
    MEMORIA_TRY_CONTEXT(auto client, http::Http2Client::connect(address, port, std::move(config)),
        "HRPC: connecting to {} {}", protocol, where);
    return std::make_shared<HttpConnection>(Key{}, std::move(client), nullptr, std::move(protocol), std::move(where));
}

Expected<std::shared_ptr<HttpConnection>> HttpConnection::connect_h3(
    const reactor::IPAddress& address, uint16_t port, http::Http3ClientConfig config)
{
    if (config.keep_alive.count() == 0 && config.idle_timeout.count() > 0) {
        config.keep_alive = config.idle_timeout / 2;
    }
    std::string where = fmt::format("{}:{}", address, port);
    MEMORIA_TRY_CONTEXT(auto client, http::Http3Client::connect(address, port, std::move(config)),
        "HRPC: connecting to h3 {}", where);
    return std::make_shared<HttpConnection>(Key{}, nullptr, std::move(client), "h3", std::move(where));
}

Expected<void> HttpConnection::close()
{
    if (h2_) {
        MEMORIA_TRY_VOID_CONTEXT(h2_->close(), "HRPC: closing the connection to {} {}", protocol_, address_);
    }
    if (h3_) {
        MEMORIA_TRY_VOID_CONTEXT(h3_->close(), "HRPC: closing the connection to {} {}", protocol_, address_);
    }
    return {};
}

Expected<PoolSharedPtr<st::Session>> open_http_session(
    std::shared_ptr<HttpConnection> connection,
    const PoolSharedPtr<st::EndpointRepository>& endpoints,
    const HttpSessionOptions& options
)
{
    http::ClientRequest request;
    request.method = "POST";
    request.target = options.path;
    request.headers = {{"content-type", std::string(HRPC_CONTENT_TYPE)}, {std::string(HRPC_VERSION_HEADER), version_text()}};

    auto check = [&](const http::ClientResponse& head) -> Expected<void> {
        if (head.status != 200) {
            return open_failure(*connection, options, head.status);
        }
        auto type = head.find_header("content-type");
        if (!type || *type != HRPC_CONTENT_TYPE) {
            return make_error(ErrorCode::UNSUPPORTED, "HRPC: opening a session with {} {} at {}: the answer is not {}",
                connection->protocol(), connection->address(), options.path, HRPC_CONTENT_TYPE);
        }
        return {};
    };

    auto state = std::make_shared<StreamState>();
    state->owned_write_bytes = options.owned_write_bytes;
    state->max_message_bytes = std::min<uint64_t>(options.max_message_bytes, MESSAGE_SIZE_LIMIT);
    if (http::Http2Client* h2 = connection->h2())
    {
        MEMORIA_TRY_CONTEXT(auto stream, h2->open(request),
            "HRPC: opening a session with {} {}", connection->protocol(), connection->address());
        MEMORIA_TRY_CONTEXT(auto head, stream->response(),
            "HRPC: opening a session with {} {}", connection->protocol(), connection->address());
        LOGOS_TRY_VOID(check(head));
        state->peer = format_u8("{} {} stream {}", connection->protocol(), connection->address(), stream->id());
        state->port = std::make_unique<H2ClientPort>(connection, std::move(stream));
    }
    else
    {
        http::Http3Client* h3 = connection->h3();
        MEMORIA_TRY_CONTEXT(auto stream, h3->open(request),
            "HRPC: opening a session with h3 {}", connection->address());
        MEMORIA_TRY_CONTEXT(auto head, stream->response(),
            "HRPC: opening a session with h3 {}", connection->address());
        LOGOS_TRY_VOID(check(head));
        state->peer = format_u8("h3 {} stream {}", connection->address(), stream->id());
        state->port = std::make_unique<H3ClientPort>(connection, std::move(stream));
    }

    auto provider = make_pooled<HttpMessageProvider>(state, options.linger, true);
    return PoolSharedPtr<st::Session>(make_pooled<ReactorHRPCSession>(
        endpoints, PoolSharedPtr<st::MessageProvider>(provider), protocol_config(options), SessionSide::CLIENT));
}


Expected<PoolSharedPtr<HttpServer>> make_http_server(
    HttpServerConfig config,
    const PoolSharedPtr<st::EndpointRepository>& endpoints,
    http::Routes routes
)
{
    return PoolSharedPtr<HttpServer>(make_pooled<HttpServerImpl>(std::move(config), endpoints, std::move(routes)));
}

}
