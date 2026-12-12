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

// A small HTTP/1.1 client over plain TCP or TLS, for tests and tools: one
// connection, requests sent in order (pipelining allowed), responses read in
// order. It belongs to the reactor thread that made it.

#include <memoria/http/message.hpp>
#include <memoria/http/tls.hpp>

#include <memoria/reactor/socket.hpp>

#include <llhttp.h>

#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

namespace memoria::http {

struct ClientRequest {
    std::string method{"GET"};
    std::string target{"/"};
    Headers headers;        // Host, Content-Length and Transfer-Encoding are the client's
    std::string body;
    // Send the body chunked, in pieces of chunk_bytes.
    bool chunked{false};
    std::size_t chunk_bytes{16 * 1024};
    Headers trailers;       // with a chunked body
};

// A request's method, target and fields as a client sends them: the method a
// token, the target without spaces and controls, the fields valid and none of
// those the client writes itself or HTTP/2 and 3 forbid: pseudo-fields and
// the connection's (Connection, Keep-Alive, Upgrade, Proxy-Connection,
// Transfer-Encoding), and over HTTP/1.1 (`h1`) Host and Content-Length.
// INVALID_ARGUMENT otherwise (M-R7: CR LF in a value or the target wrote
// fields, or a second request, of the caller's).
[[nodiscard]] Expected<void> check_client_request(const ClientRequest& request, bool h1);

struct ClientResponse {
    int status{};
    int version_minor{1};
    std::string reason;
    Headers headers;
    Headers trailers;
    std::string body;
    std::size_t chunks{};           // chunk headers seen, the last (empty) chunk included
    bool keep_alive{true};

    std::optional<std::string_view> find_header(std::string_view name) const noexcept;
};

struct ClientConfig {
    std::shared_ptr<TlsContext> tls;    // nullptr: plain TCP
    // Sent as SNI and verified against the certificate; default: the address.
    std::string server_name;
    // The Host header; default: server_name, or address:port.
    std::string host;
    uint64_t max_body_bytes{64 * 1024 * 1024};
    // The bytes of a response's head (its fields, and again its trailers:
    // name and value plus 32 each, as HPACK counts them) this client keeps;
    // a larger one fails the response with OUT_OF_SPACE (M-R7: a server's
    // fields were kept without a limit, and HPACK and QPACK references made
    // a few bytes on the wire into megabytes).
    std::size_t max_head_bytes{64 * 1024};
    // Yield after this many bytes read without waiting (0: never).
    std::size_t yield_after_bytes{64 * 1024};
};

class Client {
    std::unique_ptr<Stream> stream_;
    TlsStream* tls_{};
    ClientConfig config_;
    std::string host_;

    llhttp_t parser_;
    std::unique_ptr<uint8_t[]> buffer_;
    std::deque<std::string> methods_;       // of the requests waiting for an answer
    std::deque<ClientResponse> complete_;
    ClientResponse current_;
    std::string field_;
    std::string value_;
    bool in_value_{false};
    bool headers_done_{false};
    bool too_large_{false};
    bool head_too_large_{false};
    std::size_t head_bytes_{0};

    bool count_head(std::size_t bytes) noexcept {
        head_bytes_ += bytes;
        if (head_bytes_ > config_.max_head_bytes) {
            head_too_large_ = true;
            return false;
        }
        return true;
    }
    bool closed_{false};
    std::size_t budget_bytes_{0};
    uint64_t budget_switches_{0};

    Client(std::unique_ptr<Stream> stream, TlsStream* tls, ClientConfig config, std::string host);

public:
    ~Client() noexcept;
    Client(const Client&) = delete;
    Client& operator=(const Client&) = delete;

    // Connects (and runs the TLS handshake), blocking the fiber.
    [[nodiscard]] static Expected<std::unique_ptr<Client>> connect(const reactor::IPAddress& address, uint16_t port,
                                                                   ClientConfig config = {});

    // Sends a request (flushed). Its response comes from receive().
    [[nodiscard]] Expected<void> send(const ClientRequest& request);

    // Sends bytes as they are (a malformed request, a slow one), flushed.
    // A raw HEAD request must say so in `method`: a response to HEAD has no
    // body whatever its headers say.
    [[nodiscard]] Expected<void> send_raw(std::string_view bytes, std::string_view method = "");

    // The next response, 1xx included; nullopt if the server closed the
    // connection first. ErrorCode::PARSE_ERROR for a malformed response,
    // ErrorCode::OUT_OF_SPACE over max_body_bytes.
    [[nodiscard]] Expected<std::optional<ClientResponse>> receive();

    // send() and the final response (1xx skipped). ErrorCode::CLOSED if the
    // server closes without one.
    [[nodiscard]] Expected<ClientResponse> request(const ClientRequest& request);
    [[nodiscard]] Expected<ClientResponse> get(std::string target);

    // Reads until the server closes the connection, parsing what comes (a
    // response may complete). True when it closed.
    [[nodiscard]] Expected<bool> wait_closed();
    bool server_closed() const noexcept {return closed_;}

    // TLS close_notify, the end of the TCP output, then the socket closes.
    [[nodiscard]] Expected<void> close();

    Stream& stream() noexcept {return *stream_;}
    TlsStream* tls() noexcept {return tls_;}

private:
    static Client& self(llhttp_t* p) noexcept {return *static_cast<Client*>(p->data);}
    static llhttp_settings_t make_settings() noexcept;
    static const llhttp_settings_t settings_;

    void end_field();
    Expected<void> read_some();
};

}
