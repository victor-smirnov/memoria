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

// An HTTP/3 client (docs/http-design.md, "HTTP/3"): one QUIC connection over
// its own UDP socket, many streams at once. For tests and tools, and the
// base of HRPC's HTTP/3 transport; the API is Http2Client's.
//
//   auto client = Http3Client::connect(address, port, config);
//   auto response = (*client)->get("/hello");            // a whole exchange
//
//   auto stream = (*client)->open({.method = "POST", .target = "/rpc"});
//   (*stream)->write(message);                           // the request body
//   auto head = (*stream)->response();
//   auto piece = (*stream)->read();
//
// The client belongs to the reactor thread that made it. A reader fiber
// (the socket into ngtcp2) and a writer fiber (ngtcp2 into the socket, and
// its timers) run while it is connected.

#include <memoria/http/client.hpp>
#include <memoria/http/message.hpp>
#include <memoria/http/tls.hpp>

#include <memoria/reactor/socket.hpp>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace memoria::http {

struct Http3ClientConfig {
    // A client context whose ALPN offers "h3".
    std::shared_ptr<TlsContext> tls;
    // Sent as SNI and verified against the certificate; default: the address.
    std::string server_name;
    // :authority; default: server_name, or address:port.
    std::string authority;
    // What the server may send on a stream before read() takes it, and on
    // the connection.
    uint64_t stream_window_bytes{1024 * 1024};
    uint64_t connection_window_bytes{16 * 1024 * 1024};
    // The bytes of a response's head (its fields, and again its trailers:
    // name and value plus 32 each, as HPACK counts them) this client keeps;
    // a larger one fails the response with OUT_OF_SPACE (M-R7: a server's
    // fields were kept without a limit, and HPACK and QPACK references made
    // a few bytes on the wire into megabytes).
    std::size_t max_head_bytes{64 * 1024};

    // A stream's write() blocks while this much of its request body is not
    // yet acknowledged.
    std::size_t stream_output_bytes{64 * 1024};
    // The largest whole response body request() takes.
    uint64_t max_body_bytes{64 * 1024 * 1024};
    std::chrono::milliseconds idle_timeout{30'000};
    std::chrono::milliseconds handshake_timeout{10'000};
    // The QUIC version of the first Initial: 1 (RFC 9000) or 0x6b3343cf (v2,
    // RFC 9369).
    uint32_t version{1};
    // A PING after this much quiet (0: none). Tests make floods with it.
    std::chrono::milliseconds keep_alive{0};
    bool gro{true};
    bool gso{true};
    // QPACK: put every request field the dynamic table can hold into it, not
    // only the ones nghttp3 picks (tests make QPACK bombs with it).
    bool qpack_index_all{false};
    // Yield after this many bytes read or written without waiting (0: never).
    std::size_t yield_after_bytes{256 * 1024};
};

struct Http3ClientStats {
    uint64_t packets_sent{};
    uint64_t packets_received{};
    uint64_t bytes_sent{};          // UDP payload
    uint64_t bytes_received{};      // UDP payload, dropped ones included
    uint64_t dropped{};             // set_drop_incoming()
    uint64_t retries{};             // Retry packets taken
    uint64_t version_negotiations{};
    uint64_t migrations{};
};

class Http3Client;

// One request stream of an Http3Client. Destroying it resets the stream
// (H3_REQUEST_CANCELLED) unless both sides ended.
class Http3Stream {
public:
    struct State;
private:
    std::shared_ptr<State> state_;
    explicit Http3Stream(std::shared_ptr<State> state) noexcept;
    friend class Http3Client;
    Expected<void> wrote();
public:
    ~Http3Stream() noexcept;
    Http3Stream(const Http3Stream&) = delete;
    Http3Stream& operator=(const Http3Stream&) = delete;

    int64_t id() const noexcept;

    // A piece of the request body; blocks the fiber while
    // Http3ClientConfig::stream_output_bytes are unacknowledged.
    // ErrorCode::CLOSED once the stream or the connection is gone.
    [[nodiscard]] Expected<void> write(std::string_view data);
    // write() without the copy: nghttp3 points into `bytes` until the
    // server has acknowledged them, then the stream releases them.
    [[nodiscard]] Expected<void> write_owned(OwnedBytes bytes);
    // Ends the request body, with trailer fields if any.
    [[nodiscard]] Expected<void> finish(const Headers& trailers = {});

    // The final response head (1xx are skipped); the body comes from read(),
    // the trailers after it from trailers().
    [[nodiscard]] Expected<ClientResponse> response();
    // The next piece of the response body; empty at its end. Valid until the
    // next read(). Reading opens the server's window again.
    [[nodiscard]] Expected<std::span<const uint8_t>> read();
    const Headers& trailers() const noexcept;

    // RESET_STREAM and STOP_SENDING with `code`.
    void reset(uint64_t code = 0x10c /* H3_REQUEST_CANCELLED */) noexcept;
    // The application error code that ended the stream if it was reset
    // (by the server or by this side), 0 otherwise.
    uint64_t reset_code() const noexcept;
    bool closed() const noexcept;
};

class Http3Client {
public:
    struct Impl;
private:
    // Shared with the streams, which may outlive the client (they hold it
    // weakly and fail with ErrorCode::CLOSED once it is gone).
    std::shared_ptr<Impl> impl_;
    explicit Http3Client(std::unique_ptr<Impl> impl) noexcept;
public:
    ~Http3Client() noexcept;
    Http3Client(const Http3Client&) = delete;
    Http3Client& operator=(const Http3Client&) = delete;

    // Runs the handshake (a Retry included). ErrorCode::TLS when TLS fails,
    // ErrorCode::CLOSED when the server refuses or closes, ErrorCode::IO when
    // the handshake takes too long or the server offers other versions.
    [[nodiscard]] static Expected<std::unique_ptr<Http3Client>> connect(const reactor::IPAddress& address, uint16_t port,
                                                                        Http3ClientConfig config = {});

    // Opens a stream; with `end_stream` the request has no body. A stream
    // beyond the server's stream credit waits until the server gives more.
    [[nodiscard]] Expected<std::unique_ptr<Http3Stream>> open(const ClientRequest& request, bool end_stream = false);

    // A whole exchange.
    [[nodiscard]] Expected<ClientResponse> request(const ClientRequest& request);
    [[nodiscard]] Expected<ClientResponse> get(std::string target);

    // GOAWAY from the server, with the first stream ID it will not serve.
    bool goaway_received() const noexcept;
    int64_t goaway_id() const noexcept;

    // The connection ended: the server closed it, it timed out, a stateless
    // reset came, or it failed.
    bool connection_closed() const noexcept;
    bool wait_closed(std::chrono::milliseconds timeout);
    // Why it ended ("" while open); the error code of the CONNECTION_CLOSE
    // the server sent (application or transport), if one came.
    std::string close_reason() const;
    uint64_t close_error_code() const noexcept;
    bool closed_by_application() const noexcept;
    bool stateless_reset() const noexcept;
    bool idle_closed() const noexcept;

    // CONNECTION_CLOSE (H3_NO_ERROR), then the socket closes.
    [[nodiscard]] Expected<void> close();

    // A new UDP socket on a new port, mid-connection. With `nat_rebinding`
    // the client keeps its connection ID (as a NAT that changed the port
    // does); otherwise it moves to a new one (an active migration,
    // RFC 9000, 9.2), waiting up to a second for a spare one.
    [[nodiscard]] Expected<void> migrate(bool nat_rebinding);

    // Tests: drop every datagram that arrives (as a lossy path would).
    void set_drop_incoming(bool drop) noexcept;

    uint16_t local_port() const noexcept;
    Http3ClientStats stats() const noexcept;
};

}
