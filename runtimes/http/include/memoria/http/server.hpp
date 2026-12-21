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

#pragma once

// The HTTP server (docs/http-design.md, "The server"): HTTP/1.1 and HTTP/2
// over plain TCP or TLS, and HTTP/3 over QUIC (Http3Config), one Server per
// reactor CPU. HTTP/1.1 has a fiber per connection; HTTP/2 a reader and a
// writer fiber per connection and a handler fiber per stream; HTTP/3 a
// receiver fiber per CPU, a fiber per QUIC connection and a handler fiber per
// stream. Handlers are the same for all three: a handler does not know the
// version unless it asks (Request::version_major()).
//
//   Routes routes;
//   routes.add(Method::GET, "/hello", [](Request&) -> Expected<Response> {
//       return Response::text(200, "hello\n");
//   });
//   LOGOS_TRY(auto group, ServerGroup::start(config, routes));   // every CPU
//   ...
//   LOGOS_TRY_VOID(group->stop());
//
// An HTTP/1.1 handler runs in the connection's fiber, so a handler that waits
// (on a store, another CPU, a timer) holds only its own connection; with
// pipelining, the responses still leave in request order. An HTTP/2 or
// HTTP/3 handler runs in its stream's fiber and holds only its stream.

#include <memoria/http/message.hpp>
#include <memoria/http/tls.hpp>

#include <memoria/quic/application.hpp>

#include <memoria/reactor/socket.hpp>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace memoria::quic {
class QuicRouter;
}

namespace memoria::http {

using quic::QuicRouter;

// A request body read piece by piece (Routes::add_streaming()).
class BodyReader {
public:
    virtual ~BodyReader() noexcept = default;

    // The next piece of the body, blocking the fiber; empty at its end. The
    // bytes stay valid until the next read(). A malformed body is
    // ErrorCode::PARSE_ERROR, one over the size limit ErrorCode::OUT_OF_SPACE,
    // a client that went away ErrorCode::END_OF_FILE; the server answers the
    // first two itself (400, 413) if the handler has not started a response.
    // HTTP/2 and HTTP/3: a stream the client reset (HTTP/3: or stopped
    // reading), or one the server reset (a timeout, the connection's end), is
    // ErrorCode::CLOSED, here and in every ResponseWriter call; the handler
    // should return.
    [[nodiscard]] virtual Expected<std::span<const uint8_t>> read() = 0;

    // The rest of the body appended to `out`.
    [[nodiscard]] Expected<void> read_all(std::string& out);
};

// A response written piece by piece (Routes::add_streaming()).
class ResponseWriter {
public:
    virtual ~ResponseWriter() noexcept = default;

    // The status line and headers. With a length the body must have exactly
    // that many bytes; without one HTTP/1.1 sends it chunked and HTTP/1.0
    // until the connection closes. Content-Length, Transfer-Encoding and
    // Connection are the server's: a handler's are dropped, but
    // "Connection: close" closes the connection after the response.
    [[nodiscard]] virtual Expected<void> start(int status, const Headers& headers,
                                               std::optional<uint64_t> content_length = std::nullopt) = 0;

    // A piece of the body. Buffered; large pieces and full buffers go out
    // at once, blocking the fiber while the client is slow. HTTP/2: past
    // Http2Config::stream_output_bytes the fiber blocks until the writer
    // fiber has taken the bytes, which waits for the client's window. HTTP/3:
    // past Http3Config::stream_output_bytes it blocks until the client has
    // acknowledged them.
    [[nodiscard]] virtual Expected<void> write(std::string_view data) = 0;

    // Sends what is buffered.
    [[nodiscard]] virtual Expected<void> flush() = 0;

    // Ends the body; `trailers` are sent with a chunked body only (HTTP/1.1)
    // or with any body (HTTP/2, HTTP/3). If a handler returns without
    // finish(), the server finishes for it.
    [[nodiscard]] virtual Expected<void> finish(const Headers& trailers = {}) = 0;

    virtual bool started() const noexcept = 0;
    virtual bool finished() const noexcept = 0;
};

// The stream of a session route (Routes::add_session(), docs/http-design.md,
// "Session routes"): a request whose body and response both last as long as
// the session, read by one fiber while another writes (HRPC over HTTP/2 and
// HTTP/3, docs/hrpc-transport.md). HTTP/2 and HTTP/3 only.
class SessionStream: public BodyReader, public ResponseWriter {
public:
    // "h2" (TLS), "h2c" or "h3".
    virtual std::string_view protocol() const noexcept = 0;
    // The client's address and port: "127.0.0.1:41234".
    virtual std::string address() const = 0;
    virtual int64_t stream_id() const noexcept = 0;

    // write() without the copy: the stream keeps `bytes` until it has sent
    // them (HTTP/2) or the client has acknowledged them (HTTP/3). Blocks as
    // write() does.
    [[nodiscard]] virtual Expected<void> write_owned(OwnedBytes bytes) = 0;

    // Called without switching fibers when the server begins to stop (it
    // sent GOAWAY), and when the stream is reset or its connection ends: the
    // handler should end the session. Replaces an earlier one; called on the
    // server's CPU while the handler runs.
    virtual void set_observer(std::function<void()> observer) = 0;
    virtual bool draining() const noexcept = 0;
    virtual bool is_reset() const noexcept = 0;

    // Ends the stream at once: HTTP/2 resets it (NO_ERROR once the response
    // has ended, CANCEL before), HTTP/3 stops reading (STOP_SENDING
    // H3_NO_ERROR) and resets an unfinished response. Fibers in read() or
    // write() return ErrorCode::CLOSED.
    virtual void close_now() noexcept = 0;
};

// A handler of a request with its whole body (at most the route's body limit).
// An error is answered with 500.
using Handler = std::function<Expected<Response>(Request&)>;

// A handler that reads the body and writes the response itself. An error
// before start() is answered with 500; after it, the connection closes,
// since the client can't be told.
using StreamHandler = std::function<Expected<void>(Request&, BodyReader&, ResponseWriter&)>;

// A session route's handler: a stream handler whose stream is exempt from
// the request body limit and the body timeout, and is counted against
// SessionConfig's limits instead of the request limits. An HTTP/1.1 request
// for its path gets 505.
using SessionHandler = std::function<Expected<void>(Request&, SessionStream&)>;

struct RouteOptions {
    // The largest request body; ServerLimits::max_body_bytes if not set.
    std::optional<uint64_t> max_body_bytes;
};

// Exact path and method. HEAD finds a GET route if it has none of its own;
// a path with other methods only gets 405 with Allow, an unknown path 404.
// kb-anchor: runtime.http.routes
class Routes {
public:
    struct Route {
        Method method{Method::GET};
        Handler handler;
        StreamHandler stream_handler;
        SessionHandler session_handler;
        RouteOptions options;
    };

    struct Match {
        const Route* route{};
        bool path_known{false};
        std::string allow;          // the path's methods, for 405
    };

    Routes& add(Method method, std::string path, Handler handler, RouteOptions options = {});
    Routes& add_streaming(Method method, std::string path, StreamHandler handler, RouteOptions options = {});
    // A session route (SessionHandler).
    Routes& add_session(Method method, std::string path, SessionHandler handler);

    // Takes every request that no route matches, instead of 404 and 405.
    Routes& fallback(Handler handler, RouteOptions options = {});

    Match find(Method method, std::string_view path) const;
    bool empty() const noexcept {return by_path_.empty() && !fallback_;}
    bool has_sessions() const noexcept {return sessions_;}

private:
    struct Hash {
        using is_transparent = void;
        std::size_t operator()(std::string_view s) const noexcept {return std::hash<std::string_view>{}(s);}
    };
    std::unordered_map<std::string, std::vector<Route>, Hash, std::equal_to<>> by_path_;
    std::optional<Route> fallback_;
    bool sessions_{false};

    Match find_exact(Method method, std::string_view path) const;
};


struct ServerLimits {
    // The request line and the header fields together; over it 431.
    std::size_t max_head_bytes{32 * 1024};
    // The request target alone; over it 414.
    std::size_t max_target_bytes{8 * 1024};
    // Header fields of one request (and trailer fields, separately); over it 431.
    uint32_t max_headers{100};
    // A request body; over it 413 (before reading it when Content-Length says so).
    uint64_t max_body_bytes{1024 * 1024};
    // A body the handler did not read is read and dropped up to this size
    // to keep the connection; a larger one closes it.
    uint64_t max_discard_bytes{64 * 1024};
};

// What a client may take. A connection that runs out of time is closed
// without a response (as nginx does for 408).
struct ServerTimeouts {
    using ms = std::chrono::milliseconds;
    // From the connection (TLS: including the handshake) or from the first
    // byte of a request to the end of its header fields.
    ms header{10'000};
    // Between two reads of a request body.
    ms body{30'000};
    // A keep-alive connection waiting for its next request.
    ms idle{60'000};
    // A write that the client does not take (its receive window stays full).
    ms write{30'000};
    // After the server's last response: reading and dropping what the
    // client still sends, so the close does not reset the response away.
    ms linger{2'000};
    // How often the server checks the deadlines.
    ms resolution{100};
};

// HTTP/2 (docs/http-design.md, "HTTP/2"): over TLS when ALPN selects "h2"
// (TlsServerConfig::alpn has it by default), and on plain TCP as h2c with
// prior knowledge (a connection that starts with the HTTP/2 preface).
// ServerLimits apply as for HTTP/1.1; max_head_bytes is also
// SETTINGS_MAX_HEADER_LIST_SIZE.
struct Http2Config {
    bool enabled{true};
    // SETTINGS_MAX_CONCURRENT_STREAMS, and the most handler fibers one
    // connection runs at once (a stream beyond them is refused).
    uint32_t max_concurrent_streams{100};
    // SETTINGS_INITIAL_WINDOW_SIZE: what a client may send on a stream
    // before its handler reads it. Windows open as the handler reads.
    uint32_t stream_window_bytes{256 * 1024};
    // The connection's receive window, over all its streams.
    uint32_t connection_window_bytes{1024 * 1024};
    // SETTINGS_MAX_FRAME_SIZE (16 KiB to 16 MiB - 1).
    uint32_t max_frame_bytes{16 * 1024};
    // A handler's write() blocks while this much of its response waits for
    // the writer fiber and the client's window.
    std::size_t stream_output_bytes{64 * 1024};
    // The stack of a stream's handler fiber (0: the reactor's default, 16
    // MiB). The tests' handlers use 8 KiB, 24 KiB when they make an Error
    // (with its stack trace); a handler that needs more sets it here.
    std::size_t handler_stack_bytes{64 * 1024};

    // Against floods (docs/http-design.md, "Attacks"). A rate limit is a
    // token bucket: `burst` at once, `rate` per second after; a connection
    // over one gets GOAWAY with ENHANCE_YOUR_CALM.
    // RST_STREAM from the client (rapid reset, CVE-2023-44487).
    uint32_t reset_burst{1000};
    uint32_t reset_rate{33};
    // PING and SETTINGS from the client.
    uint32_t control_burst{1000};
    uint32_t control_rate{100};
    // nghttp2's "glitches": frames that are allowed but useless.
    uint32_t glitch_burst{1000};
    uint32_t glitch_rate{33};
    // CONTINUATION frames after one HEADERS (CVE-2024-27316 and kin).
    uint32_t max_continuations{8};
    // SETTINGS and PING ACKs queued for a client that does not read them.
    uint32_t max_outbound_ack{1000};
};

// HTTP/3 (docs/http-design.md, "HTTP/3"): nghttp3 on QuicLib's QUIC
// endpoints, a UDP socket per CPU (ngtcp2 with OpenSSL's QUIC TLS API). The
// handlers are the same as for HTTP/1.1 and HTTP/2. ServerLimits and
// ServerTimeouts apply as for HTTP/2; max_head_bytes is the largest field
// section (431 above). The QUIC limits here are the endpoint's, for every
// application on the port.
struct Http3Config {
    bool enabled{false};
    // The UDP port; 0: the number of the server's TCP port.
    uint16_t port{0};
    // A server context for QUIC (TLS 1.3) whose ALPN offers "h3" (and the
    // tokens of `applications`).
    std::shared_ptr<TlsContext> tls;
    // The key material of the connection IDs, the stateless reset tokens
    // and the Retry tokens, 32 bytes or more. Empty: random per Server or
    // ServerGroup, so resets and tokens do not outlive the process.
    std::string secret;

    // The client's bidirectional stream credit (initial_max_streams_bidi),
    // which is also the most handler fibers one connection runs: credit for
    // a new stream comes back when a stream has closed and its handler has
    // returned.
    uint32_t max_concurrent_streams{100};
    // What a client may send on a stream before its handler reads it.
    uint64_t stream_window_bytes{256 * 1024};
    // The connection's receive window, over all its streams.
    uint64_t connection_window_bytes{1024 * 1024};
    // A handler's write() blocks while this much of its response is not yet
    // acknowledged by the client.
    std::size_t stream_output_bytes{64 * 1024};
    // The stack of a stream's handler fiber (0: the reactor's default).
    std::size_t handler_stack_bytes{64 * 1024};
    // QUIC's max_idle_timeout; 0: ServerTimeouts::idle. The handshake must
    // complete within ServerTimeouts::header.
    std::chrono::milliseconds idle_timeout{0};

    // Address validation by Retry (RFC 9000, 8.1.2): never, for every new
    // connection, or once `retry_above_handshakes` handshakes run on one CPU.
    enum class Retry: uint8_t {NEVER, UNDER_LOAD, ALWAYS};
    Retry retry{Retry::UNDER_LOAD};
    uint32_t retry_above_handshakes{64};
    // QUIC connections on one CPU; a new one past this is refused
    // (CONNECTION_CLOSE with CONNECTION_REFUSED, no state kept).
    uint32_t max_connections{4096};

    // QPACK: the dynamic table the client's encoder may use, and the streams
    // that may wait for its updates.
    std::size_t qpack_table_bytes{4096};
    std::size_t qpack_blocked_streams{16};

    // Against floods (docs/http-design.md, "HTTP/3"), token buckets as for
    // HTTP/2; a connection over one is closed with H3_EXCESSIVE_LOAD.
    // RESET_STREAM and STOP_SENDING from the client.
    uint32_t reset_burst{1000};
    uint32_t reset_rate{33};
    // PING frames from the client on an idle connection (no stream open,
    // nothing of the server's unacknowledged); a busy client PINGs as part of
    // its acknowledgements.
    uint32_t ping_burst{1000};
    uint32_t ping_rate{100};
    // ngtcp2's and nghttp3's "glitches" (frames that are allowed but useless).
    uint32_t glitch_burst{1000};
    uint32_t glitch_rate{33};
    // Stateless resets one CPU sends.
    uint32_t stateless_reset_burst{100};
    uint32_t stateless_reset_rate{100};

    // UDP segmentation offloads and the socket's buffers.
    bool gso{true};
    bool gro{true};
    int receive_buffer{4 << 20};
    int send_buffer{4 << 20};

    // Alt-Svc: h3=":port" on HTTP/1.1 and HTTP/2 responses, with this max age.
    bool advertise{true};
    uint32_t alt_svc_max_age{86400};

    // More QUIC applications on the same UDP port, chosen by ALPN
    // (docs/hrpc-quic.md, "Refactor"): each a token that `tls` offers, its
    // transport parameters and a factory for its per-connection state. "h3"
    // is the port's first application: its transport parameters start every
    // connection, and its codes close one whose ALPN is not chosen yet. Each
    // CPU calls the factories of its own copy.
    std::vector<quic::QuicApplicationEntry> applications;
};

// Session routes (Routes::add_session(), docs/http-design.md, "Session
// routes"). Every other limit and timeout of the server applies to session
// streams too, but for the request body limit and the body timeout; the
// header timeout applies to their heads, the write timeout to a response that
// does not move while it has bytes waiting.
struct SessionConfig {
    // Sessions at once on one connection and on one Server (one CPU); a
    // session past either gets 503. HTTP/2 adds max_per_connection to the
    // SETTINGS_MAX_CONCURRENT_STREAMS it sends; HTTP/3 gives a session's
    // stream credit back when it starts, so sessions do not take the request
    // streams' credit.
    uint32_t max_per_connection{16};
    uint32_t max_per_server{4096};
    // A connection with a session and nothing received for this long gets a
    // PING (HTTP/2: a PING frame; HTTP/3: ngtcp2's keep-alive, a QUIC PING);
    // 0: none.
    std::chrono::milliseconds keepalive{15'000};
    // HTTP/2: a keep-alive PING without its ACK for this long closes the
    // connection. HTTP/3: QUIC's idle timeout ends a connection whose PINGs
    // go unacknowledged.
    std::chrono::milliseconds keepalive_timeout{10'000};
};

// kb-anchor: runtime.http.server_config
struct ServerConfig {
    reactor::IPAddress address{127, 0, 0, 1};
    uint16_t port{0};                   // 0: a free port (Server::port())
    std::shared_ptr<TlsContext> tls;    // nullptr: plain TCP
    ServerLimits limits;
    ServerTimeouts timeouts;
    // Cooperative scheduling: a connection whose socket always has data
    // never blocks, so it yields to the other fibers of its CPU after this
    // many bytes read and written, or this many requests, without waiting
    // (0: never).
    std::size_t yield_after_bytes{64 * 1024};
    uint32_t yield_after_requests{32};
    std::size_t read_buffer_bytes{16 * 1024};
    Http2Config http2;
    Http3Config http3;
    SessionConfig sessions;
    // Of a connection's fiber (HTTP/1.1: it runs the handlers; HTTP/2: the
    // reader); 0: the reactor's default.
    std::size_t fiber_stack_bytes{0};
    // SO_REUSEPORT (ServerGroup sets it).
    bool reuse_port{false};
    // Failures that are not the client's: I/O errors, failed TLS handshakes,
    // handler errors. Called on the server's CPU; a ServerGroup calls it on
    // every CPU, so it must be thread-safe there.
    std::function<void(const Error&)> on_error;
};

// Counters of one Server (one CPU).
struct ServerStats {
    uint64_t connections{};         // accepted
    uint64_t live_connections{};
    uint64_t requests{};            // answered, by handlers or by the server
    uint64_t rejected{};            // 4xx/5xx answers the server made itself (parse errors, limits, 404)
    uint64_t handler_errors{};
    uint64_t timeouts{};
    uint64_t tls_failures{};        // handshakes that failed
    uint64_t io_errors{};
    uint64_t budget_yields{};       // yields by the fairness budget

    // Session routes, HTTP/2 and HTTP/3 together.
    uint64_t sessions{};            // started
    uint64_t live_sessions{};
    uint64_t sessions_refused{};    // past SessionConfig's limits (503)
    uint64_t keepalive_pings{};     // HTTP/2 PINGs sent for sessions
    uint64_t keepalive_timeouts{};  // connections closed for a PING without its ACK

    uint64_t h2_connections{};
    uint64_t h2_streams{};          // requests on HTTP/2 streams
    uint64_t h2_refused_streams{};  // beyond the handler limit (REFUSED_STREAM)
    uint64_t h2_resets_received{};  // streams the client reset
    uint64_t h2_resets_sent{};      // streams the server reset with an error code
    uint64_t h2_goaways{};          // GOAWAY with an error code (protocol errors, floods)
    // Peaks over all streams and connections: unconsumed request bytes of a
    // stream, queued response bytes of a stream, nghttp2's memory of a
    // connection, handler fibers of a connection.
    uint64_t h2_max_stream_input{};
    uint64_t h2_max_stream_output{};
    uint64_t h2_max_session_bytes{};
    uint64_t h2_max_handlers{};

    // HTTP/3. Connections are also counted in `connections` and
    // `live_connections`.
    uint64_t h3_connections{};      // QUIC connections the server took (handshakes begun)
    uint64_t h3_streams{};          // requests on HTTP/3 streams
    uint64_t h3_resets_received{};  // RESET_STREAM or STOP_SENDING from the client
    uint64_t h3_resets_sent{};      // streams the server reset with an error code
    uint64_t h3_error_closes{};     // CONNECTION_CLOSE with an error code (protocol errors, floods)
    uint64_t h3_idle_closes{};      // ended by QUIC's idle timeout
    uint64_t h3_retries{};          // Retry packets sent
    uint64_t h3_invalid_tokens{};   // Initials with a token that failed
    uint64_t h3_refused{};          // Initials refused (max_connections, stopping)
    uint64_t h3_version_negotiations{};
    uint64_t h3_stateless_resets{};
    uint64_t h3_forwarded{};        // packets sent on to the CPU that owns their connection
    uint64_t h3_forwarded_in{};     // packets other CPUs sent on to this one
    uint64_t h3_dropped{};          // packets for nothing (undecodable, unknown, late)
    uint64_t h3_migrations{};       // a connection's client moved to another address
    uint64_t h3_packets_received{};
    uint64_t h3_packets_sent{};
    uint64_t h3_gso_buffers{};      // buffers of one or more packets, one send each
    uint64_t h3_unknown_alpn{};     // handshakes refused for their ALPN (no application of the port has it)
    // Peaks: unread request bytes of a stream, unacknowledged response bytes
    // of a stream, ngtcp2's and nghttp3's memory of a connection, handler
    // fibers of a connection, handshakes at once on the CPU.
    uint64_t h3_max_stream_input{};
    uint64_t h3_max_stream_output{};
    uint64_t h3_max_session_bytes{};
    uint64_t h3_max_handlers{};
    uint64_t h3_max_handshakes{};

    ServerStats& operator+=(const ServerStats& other) noexcept;
};

// One server on the calling reactor CPU: a listening socket, an acceptor
// fiber, a timer fiber for the deadlines, the connections' fibers. Everything
// it owns lives on this CPU; call its functions there.
// kb-anchor: runtime.http.server
class Server {
public:
    struct Impl;
private:
    std::unique_ptr<Impl> impl_;
    explicit Server(std::unique_ptr<Impl> impl) noexcept;
    friend class ServerGroup;

    // A server of a group: the group's QUIC router (connection IDs, the
    // other CPUs' endpoints).
    [[nodiscard]] static Expected<std::unique_ptr<Server>> start(ServerConfig config, Routes routes,
                                                                 std::shared_ptr<QuicRouter> router);
public:
    ~Server() noexcept;
    Server(const Server&) = delete;
    Server& operator=(const Server&) = delete;

    // Binds, listens and starts serving. ErrorCode::IO if the address can't
    // be bound.
    [[nodiscard]] static Expected<std::unique_ptr<Server>> start(ServerConfig config, Routes routes);

    uint16_t port() const noexcept;
    // The UDP port of HTTP/3; 0 without it.
    uint16_t h3_port() const noexcept;
    int cpu() const noexcept;
    bool running() const noexcept;
    ServerStats stats() const noexcept;

    // Graceful stop: the listener closes (a fiber in accept() wakes), idle
    // connections close, busy HTTP/1.1 ones finish their current request and
    // close ("Connection: close"), HTTP/2 and HTTP/3 ones get GOAWAY and
    // finish their open streams (HTTP/3 refuses new QUIC connections); after
    // `drain` the rest are closed. Returns when every
    // connection fiber has finished. The destructor stops with no drain time.
    [[nodiscard]] Expected<void> stop(std::chrono::milliseconds drain = std::chrono::milliseconds(5'000));
};

// A Server on each of the first `cpus` reactor CPUs (0: all), on one port
// with SO_REUSEPORT: the kernel spreads new connections over them, and a
// connection stays on the CPU that accepted it. Call it from any reactor
// fiber; it runs each server's start and stop on that server's CPU.
class ServerGroup {
    std::vector<std::unique_ptr<Server>> servers_;     // index: CPU
    uint16_t port_{};
    uint16_t h3_port_{};
    int caller_cpu_{};
    std::shared_ptr<QuicRouter> router_;

    ServerGroup() = default;
public:
    ~ServerGroup() noexcept;
    ServerGroup(const ServerGroup&) = delete;
    ServerGroup& operator=(const ServerGroup&) = delete;

    // Each CPU gets a copy of `routes`.
    [[nodiscard]] static Expected<std::unique_ptr<ServerGroup>> start(ServerConfig config, const Routes& routes, int cpus = 0);

    uint16_t port() const noexcept {return port_;}
    uint16_t h3_port() const noexcept {return h3_port_;}
    std::size_t size() const noexcept {return servers_.size();}

    // Per CPU, collected on each.
    std::vector<ServerStats> stats() const;
    ServerStats total() const;

    // Closes every listener first, then drains and stops each server.
    [[nodiscard]] Expected<void> stop(std::chrono::milliseconds drain = std::chrono::milliseconds(5'000));
};

}
