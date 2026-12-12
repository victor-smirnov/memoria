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

// An HTTP/2 client (docs/http-design.md, "HTTP/2"): one connection, over TLS
// (ALPN "h2") or plain TCP with prior knowledge (h2c), many streams at once.
// For tests and tools, and the base of HRPC's HTTP/2 transport: a stream is
// a request and a response that both run as long as their sides want, read
// and written from different fibers.
//
//   auto client = Http2Client::connect(address, port, config);
//   auto response = (*client)->get("/hello");            // a whole exchange
//
//   auto stream = (*client)->open({.method = "POST", .target = "/rpc"});
//   (*stream)->write(message);                           // the request body, as long as it runs
//   auto head = (*stream)->response();                   // the status and the headers
//   auto piece = (*stream)->read();                      // the response body, piece by piece
//
// The client belongs to the reactor thread that made it; any fiber of that
// thread may use it. A reader and a writer fiber run while it is connected.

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
#include <utility>
#include <vector>

namespace memoria::http {

struct Http2ClientConfig {
    // Its ALPN must offer "h2". nullptr: h2c with prior knowledge.
    std::shared_ptr<TlsContext> tls;
    // Sent as SNI and verified against the certificate; default: the address.
    std::string server_name;
    // :authority; default: server_name, or address:port.
    std::string authority;
    // SETTINGS_INITIAL_WINDOW_SIZE for responses (0 is allowed: the server
    // can send no body until the window opens, which never happens).
    uint32_t stream_window_bytes{1024 * 1024};
    uint32_t connection_window_bytes{16 * 1024 * 1024};
    // The bytes of a response's head (its fields, and again its trailers:
    // name and value plus 32 each, as HPACK counts them) this client keeps;
    // a larger one fails the response with OUT_OF_SPACE (M-R7: a server's
    // fields were kept without a limit, and HPACK and QPACK references made
    // a few bytes on the wire into megabytes).
    std::size_t max_head_bytes{64 * 1024};

    // A stream's write() blocks while this much of its request body waits.
    std::size_t stream_output_bytes{64 * 1024};
    // The largest whole response body request() takes.
    uint64_t max_body_bytes{64 * 1024 * 1024};
    // Yield after this many bytes read or written without waiting (0: never).
    std::size_t yield_after_bytes{256 * 1024};
};

class Http2Client;

// One stream of an Http2Client. Destroying it resets the stream (CANCEL)
// unless both sides ended.
class Http2Stream {
public:
    struct State;
private:
    std::shared_ptr<State> state_;
    explicit Http2Stream(std::shared_ptr<State> state) noexcept;
    friend class Http2Client;
    Expected<void> wrote();
public:
    ~Http2Stream() noexcept;
    Http2Stream(const Http2Stream&) = delete;
    Http2Stream& operator=(const Http2Stream&) = delete;

    int32_t id() const noexcept;

    // A piece of the request body; blocks the fiber while the stream's
    // buffer holds Http2ClientConfig::stream_output_bytes. ErrorCode::CLOSED
    // once the stream or the connection is gone.
    [[nodiscard]] Expected<void> write(std::string_view data);
    // write() without the copy: the stream keeps `bytes` until nghttp2 has
    // copied them into DATA frames.
    [[nodiscard]] Expected<void> write_owned(OwnedBytes bytes);
    // Ends the request body, with trailer fields if any.
    [[nodiscard]] Expected<void> finish(const Headers& trailers = {});

    // Waits for the final response head (1xx are skipped); its body comes
    // from read(), its trailers after the body in trailers().
    [[nodiscard]] Expected<ClientResponse> response();
    // The next piece of the response body; empty at its end. Valid until
    // the next read(). Reading opens the server's window again.
    [[nodiscard]] Expected<std::span<const uint8_t>> read();
    const Headers& trailers() const noexcept;

    // Resets the stream (RST_STREAM with `code`).
    void reset(uint32_t code = 0x8 /* CANCEL */) noexcept;
    // The error code of the RST_STREAM that ended it, if one did (from the
    // server, or this side's); 0 otherwise.
    uint32_t reset_code() const noexcept;
    bool closed() const noexcept;
};

class Http2Client {
public:
    struct Impl;
private:
    // Shared with the streams, which may outlive the client (they hold it
    // weakly and fail with ErrorCode::CLOSED once it is gone).
    std::shared_ptr<Impl> impl_;
    explicit Http2Client(std::unique_ptr<Impl> impl) noexcept;
public:
    ~Http2Client() noexcept;
    Http2Client(const Http2Client&) = delete;
    Http2Client& operator=(const Http2Client&) = delete;

    // Connects, runs the TLS handshake (ErrorCode::UNSUPPORTED if ALPN did
    // not select h2) and starts the connection's fibers.
    [[nodiscard]] static Expected<std::unique_ptr<Http2Client>> connect(const reactor::IPAddress& address, uint16_t port,
                                                                        Http2ClientConfig config = {});

    // Opens a stream: its HEADERS go out with the request's headers; with
    // `end_stream` the request has no body, else the stream's write() and
    // finish() send it. `request.body` and `request.trailers` are not used.
    // A stream beyond the server's SETTINGS_MAX_CONCURRENT_STREAMS waits in
    // nghttp2 until another one closes.
    [[nodiscard]] Expected<std::unique_ptr<Http2Stream>> open(const ClientRequest& request, bool end_stream = false);

    // A whole exchange: the request with its body and trailers, the response
    // with its body (at most max_body_bytes) and trailers.
    [[nodiscard]] Expected<ClientResponse> request(const ClientRequest& request);
    [[nodiscard]] Expected<ClientResponse> get(std::string target);

    // GOAWAY from the server: whether one came, its error code, its last
    // stream ID.
    bool goaway_received() const noexcept;
    uint32_t goaway_error() const noexcept;
    int32_t goaway_last_stream() const noexcept;
    // The connection ended (the server closed it, or it failed).
    bool connection_closed() const noexcept;
    // Waits until the connection ends; true if it did before `timeout`.
    bool wait_closed(std::chrono::milliseconds timeout);

    // The streams the server allows at once (its SETTINGS).
    uint32_t peer_max_concurrent_streams() const noexcept;

    // GOAWAY (NO_ERROR), the end of the output, then the socket closes.
    [[nodiscard]] Expected<void> close();

    Stream& stream() noexcept;
    TlsStream* tls() noexcept;
};

}
