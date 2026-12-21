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

// HRPC over HTTP/2 (TLS or h2c) and HTTP/3 (docs/hrpc-transport.md, "HTTP/2
// and HTTP/3"). A session is one request stream: the client sends
//
//   POST /hrpc
//   content-type: application/x-memoria-hrpc
//   x-hrpc-version: 1
//
// and the server answers 200 with the same two fields; both bodies then stay
// open for the session's life and carry the HRPC messages as they are on TCP,
// framed by their size field. Several sessions may share one connection, a
// stream each. The library is HRPCHttpLib (with HttpLib); its types belong to
// the reactor thread that made them.
//
//   // client
//   LOGOS_TRY(auto connection, HttpConnection::connect_h2(address, port, h2_config));
//   LOGOS_TRY(auto session, open_http_session(connection, endpoints));
//   fibers::fiber loop([&] { return session->handle_messages(); });
//
//   // server, on one reactor CPU
//   LOGOS_TRY(auto server, make_http_server(config, endpoints));
//   LOGOS_TRY_VOID(server->listen());
//   LOGOS_TRY(auto session, server->new_session());     // a session per stream

#include <memoria/reactor/hrpc/hrpc.hpp>

#include <memoria/http/h2_client.hpp>
#include <memoria/http/h3_client.hpp>
#include <memoria/http/server.hpp>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

namespace memoria::reactor::hrpc {

using namespace memoria::hrpc;

inline constexpr std::string_view HRPC_CONTENT_TYPE = "application/x-memoria-hrpc";
inline constexpr std::string_view HRPC_VERSION_HEADER = "x-hrpc-version";

// What both sides of a session over HTTP take.
struct HttpSessionOptions {
    // The request target of the session route.
    std::string path{"/hrpc"};
    // HRPC's own channel window (ProtocolConfig::channel_buffer_size).
    uint64_t channel_buffer_size{ProtocolConfig::CHANNEL_BUFFER_SIZE_DEFAULT};
    // After this side closed the session (END_STREAM or FIN sent), how long
    // it waits for the peer's end of the stream before it resets the stream.
    std::chrono::milliseconds linger{2'000};
    // Messages of this many bytes or more go to the stream with their buffer
    // (http::OwnedBytes), smaller ones are copied into it. SIZE_MAX: all are
    // copied.
    std::size_t owned_write_bytes{16 * 1024};
    // The peer's calls this side runs at once (ProtocolConfig::
    // max_concurrent_calls(); 0: no limit). The session is one ordered
    // stream, as on TCP: the peer waits in call() at the limit.
    uint64_t max_concurrent_calls{ProtocolConfigDefaults::MAX_CONCURRENT_CALLS};
    // The largest message this side reads, header included (at most
    // MESSAGE_SIZE_LIMIT); a larger one ends the session with PARSE_ERROR
    // before its body is read, as on TCP (docs/hrpc-transport.md).
    uint64_t max_message_bytes{ProtocolConfigDefaults::MAX_MESSAGE_BYTES};
};


// An HTTP/2 or HTTP/3 connection to an HRPC server; the sessions opened on
// it share it, one stream each, and keep it alive. Its own requests
// (h2()->get(), h3()->request()) go beside the sessions.
class HttpConnection {
    std::unique_ptr<http::Http2Client> h2_;
    std::unique_ptr<http::Http3Client> h3_;
    std::string protocol_;
    std::string address_;

    struct Key {
        explicit Key() = default;
    };

public:
    HttpConnection(Key, std::unique_ptr<http::Http2Client> h2, std::unique_ptr<http::Http3Client> h3,
                   std::string protocol, std::string address) noexcept;
    ~HttpConnection() noexcept;

    HttpConnection(const HttpConnection&) = delete;
    HttpConnection& operator=(const HttpConnection&) = delete;

    // HTTP/2 over TLS when config.tls is set (ALPN h2), h2c with prior
    // knowledge otherwise.
    [[nodiscard]] static Expected<std::shared_ptr<HttpConnection>> connect_h2(
        const reactor::IPAddress& address, uint16_t port, http::Http2ClientConfig config = {});
    // HTTP/3; config.tls must offer ALPN h3. Without config.keep_alive the
    // connection PINGs after half its idle timeout, so that an idle session
    // keeps it.
    [[nodiscard]] static Expected<std::shared_ptr<HttpConnection>> connect_h3(
        const reactor::IPAddress& address, uint16_t port, http::Http3ClientConfig config);

    http::Http2Client* h2() noexcept {return h2_.get();}
    http::Http3Client* h3() noexcept {return h3_.get();}

    // "h2" (TLS), "h2c" or "h3".
    std::string_view protocol() const noexcept {return protocol_;}
    // The server: "127.0.0.1:443".
    const std::string& address() const noexcept {return address_;}

    // Closes the connection: GOAWAY or CONNECTION_CLOSE; the sessions on it
    // end with ErrorCode::CLOSED.
    [[nodiscard]] Expected<void> close();
};

// Opens a session on `connection`: the request stream, then the server's
// answer. ErrorCode::NOT_FOUND when the server has no session route at
// options.path (404, 405), ErrorCode::UNSUPPORTED when it answers with
// another HRPC version or content type (400, 415, 505), ErrorCode::CLOSED
// when it takes no more sessions (503) or the connection is gone,
// ErrorCode::IO for any other answer.
[[nodiscard]] Expected<PoolSharedPtr<st::Session>> open_http_session(
    std::shared_ptr<HttpConnection> connection,
    const PoolSharedPtr<st::EndpointRepository>& endpoints,
    const HttpSessionOptions& options = {}
);


struct HttpServerConfig {
    // Address, port, TLS (ALPN h2 for HTTP/2 over TLS), HTTP/3, the limits;
    // http.sessions has the limits of sessions.
    http::ServerConfig http;
    HttpSessionOptions session;
};

// An HRPC server over HTTP/2 and HTTP/3 on the calling reactor CPU: an
// http::Server with a session route at session.path beside the routes the
// caller gave. new_session() hands out a session per stream.
class HttpServer: public st::Server {
public:
    // TCP (HTTP/2, h2c) and UDP (HTTP/3, 0 without it), after listen().
    virtual uint16_t port() const = 0;
    virtual uint16_t h3_port() const = 0;
    virtual http::ServerStats stats() const = 0;

    // Drains the sessions (SESSION_DRAIN: new calls are refused, running
    // ones finish, each session closes when it has none) for at most `drain`,
    // closes those still open, then stops the HTTP server: GOAWAY on every
    // connection, what is left after `drain` is reset. new_session() returns
    // ErrorCode::CLOSED from then on.
    [[nodiscard]] Expected<void> stop(std::chrono::milliseconds drain = std::chrono::milliseconds(5'000)) override = 0;
};

[[nodiscard]] Expected<PoolSharedPtr<HttpServer>> make_http_server(
    HttpServerConfig config,
    const PoolSharedPtr<st::EndpointRepository>& endpoints,
    http::Routes routes = {}
);

}
