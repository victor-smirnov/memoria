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

// `datascope mcp --http`: the MCP Streamable HTTP transport on Memoria's HTTP
// server (runtimes/http), over the protocol layer of mcp.hpp
// (docs/datascope-design.md, "MCP over HTTP").
//
// One endpoint (default /mcp). POST carries one JSON-RPC message (or, in a legacy
// 2025-03-26 session, a batch); the answer is application/json, or 202 Accepted
// with no body for a notification or a client's response. GET is 405: datascope
// sends nothing on its own. DELETE ends a legacy session.
//
// Modern requests (revision 2026-07-28) are stateless: the MCP-Protocol-Version,
// Mcp-Method and Mcp-Name headers must match the body, and every modern request
// works on one shared datascope Session, whose stores are named by the tools'
// arguments. A legacy initialize starts a session: Mcp-Session-Id comes back with
// the result, is required on every later request (missing: 400, unknown or
// expired: 404), and the session has a datascope Session of its own.
//
// Threads: the server runs on one reactor CPU; the datascope work (SQL,
// store reads, Session construction and destruction) runs on one worker thread
// that is not a reactor thread, in arrival order. A handler's fiber waits on a
// fibers::promise that the worker sets, so a long query blocks no fiber but its
// own and never stalls the reactor.

#include <memoria/datascope/mcp.hpp>
#include <memoria/datascope/session.hpp>

#include <memoria/http/server.hpp>
#include <memoria/http/tls.hpp>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace memoria::datascope {

struct McpHttpOptions {
    // IPv4 only. Loopback by default; anything else needs allow_remote and a token.
    reactor::IPAddress address{127, 0, 0, 1};
    uint16_t port{8765};                // 0: a free port (McpHttpServer::port())
    bool allow_remote{false};
    std::string path{"/mcp"};

    // Required as "Authorization: Bearer <token>" on every request when set;
    // a missing or wrong one is 401.
    std::optional<std::string> token;

    // TLS (HTTP/1.1 and HTTP/2 by ALPN); nullptr: plain TCP (HTTP/1.1, and h2c
    // with prior knowledge).
    std::shared_ptr<http::TlsContext> tls;
    // run_mcp_http() makes `tls` from these files after init_tls().
    std::optional<http::TlsCertificate> certificate;

    // Origins a browser may send besides the server's own (scheme://host:port of
    // the listener, with localhost and 127.0.0.1 for a loopback one). A request
    // with another Origin is 403; one without Origin (not a browser) passes.
    std::vector<std::string> allowed_origins;
    // Host header values besides the listener's own names; checked only on a
    // loopback listener (DNS rebinding), 403 otherwise.
    std::vector<std::string> allowed_hosts;

    // A larger request body is 413.
    uint64_t max_body_bytes{4 * 1024 * 1024};

    // Legacy sessions: at most this many (a new one past it replaces the least
    // recently used idle one, or is 503 when all are busy); one unused for
    // session_idle expires.
    std::size_t max_sessions{64};
    std::chrono::milliseconds session_idle{std::chrono::hours(1)};

    SessionOptions session;
    McpOptions mcp;
};

struct McpHttpStats {
    uint64_t requests{};            // POST, GET and DELETE that reached the endpoint
    uint64_t sessions_started{};
    uint64_t sessions_ended{};      // by DELETE
    uint64_t sessions_expired{};    // idle, or replaced past max_sessions
    uint64_t live_sessions{};
    uint64_t worker_tasks{};
    uint64_t cancels{};             // notifications/cancelled taken
};

class McpHttpServer {
public:
    struct Impl;
private:
    std::unique_ptr<Impl> impl_;
    explicit McpHttpServer(std::unique_ptr<Impl> impl) noexcept;
public:
    ~McpHttpServer() noexcept;
    McpHttpServer(const McpHttpServer&) = delete;
    McpHttpServer& operator=(const McpHttpServer&) = delete;

    // On a reactor fiber: starts the worker thread, makes the shared Session of
    // the modern requests there, binds and starts serving on this CPU.
    // INVALID_ARGUMENT for options that do not fit together, IO when the address
    // can't be bound.
    [[nodiscard]] static Expected<std::unique_ptr<McpHttpServer>> start(McpHttpOptions options);

    uint16_t port() const noexcept;
    McpHttpStats stats() const noexcept;

    // Stops the HTTP server (draining for `drain`), then ends every session and
    // the worker thread. The destructor stops with no drain time.
    [[nodiscard]] Expected<void> stop(std::chrono::milliseconds drain = std::chrono::milliseconds(2'000));
};

// `datascope mcp --http`: initializes TLS, runs a reactor with one CPU, serves
// until SIGINT or SIGTERM. Returns the process exit status.
int run_mcp_http(McpHttpOptions options, const char* argv0);

// Base64 (RFC 4648, with padding) decoding, for the =?base64?...?= header values
// of revision 2026-07-28; nullopt for invalid input.
std::optional<std::string> decode_base64(std::string_view text);

}
