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

// `datascope mcp`: a Model Context Protocol server. This header is the protocol
// layer, which knows no transport: it parses JSON-RPC 2.0 messages and answers
// them against a datascope Session. The stdio transport (serve() here) and the
// Streamable HTTP transport (mcp_http.hpp) both use it.
//
// Two eras of MCP (docs/datascope-design.md, "MCP over HTTP"):
//
//  - modern, revision 2026-07-28: stateless. Every request carries its protocol
//    version and client capabilities in params._meta; there is no initialize.
//    Methods: server/discover, tools/list, tools/call. Results carry resultType
//    and the server's identity in _meta.
//  - legacy, revisions 2025-11-25 back to 2024-11-05: an initialize handshake
//    negotiates the version for the rest of the conversation (the stdio
//    process, or an HTTP session). Methods: initialize, ping, tools/list,
//    tools/call; notifications/initialized and the other notifications get no
//    answer.
//
// A request whose _meta names a protocol version that is not a legacy one is
// modern; every other message is legacy. Tools: query(sql, limit),
// schema(relation?), open_store(name, path, lock?), close_store(name),
// list_stores(), check(store, snapshot_id?, ctr_id?) over the checks relation,
// and dump_block(store, block_id, snapshot_id?) over node_dump.

#include <memoria/datascope/json.hpp>
#include <memoria/datascope/session.hpp>

#include <chrono>
#include <cstddef>
#include <istream>
#include <memory>
#include <optional>
#include <ostream>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace memoria::datascope {

struct McpOptions {
    std::size_t default_limit = 200;
    std::size_t max_limit = 10000;
    // Each request's SQL statements stop after this (57014; docs/sql-interrupt.md);
    // 0: no bound.
    std::chrono::milliseconds query_budget{60000};
};

enum class McpEra { legacy, modern };

// JSON-RPC 2.0 and MCP error codes.
namespace mcp_error {
constexpr int parse_error = -32700;
constexpr int invalid_request = -32600;
constexpr int method_not_found = -32601;
constexpr int invalid_params = -32602;
constexpr int internal_error = -32603;
// A request cancelled (notifications/cancelled) before it ran; LSP's code,
// MCP defines none.
constexpr int request_cancelled = -32800;
// Revision 2026-07-28.
constexpr int header_mismatch = -32020;
constexpr int unsupported_protocol_version = -32022;
}

// One JSON-RPC message of a parsed body. `params` and the other views point into
// the McpBody's document.
struct McpMessage {
    enum class Kind { request, notification, response, invalid };
    Kind kind = Kind::invalid;
    std::string id_json = "null";      // a request's id as JSON
    std::string method;
    logos::writ::Object params;        // a map, or a null object when absent
    // params._meta["io.modelcontextprotocol/protocolVersion"]: present, and its
    // value when it is a string.
    bool meta_version_present = false;
    std::optional<std::string> meta_version;
    // params.name when it is a string (tools/call).
    std::optional<std::string> name;
    // notifications/cancelled: params.requestId as JSON, when it is a string or
    // an integer (the request to cancel).
    std::optional<std::string> cancel_id_json;
    // Kind::invalid: the error response to send.
    std::string error_json;
};

// A request or notification body: one message, or a JSON-RPC batch (an array).
// `error_json` is set when the text is not JSON-RPC at all (not JSON, not an
// object or array, an empty batch); the messages are then empty.
struct McpBody {
    std::unique_ptr<JsonDoc> doc;
    bool batch = false;
    std::vector<McpMessage> messages;
    std::optional<std::string> error_json;
};

McpBody parse_mcp_body(std::string_view text);

// The era a message belongs to when nothing but the message says it (stdio).
McpEra era_of(const McpMessage& m) noexcept;

// What a legacy conversation keeps between messages: the version initialize
// negotiated. A modern request uses none of it.
struct McpPeer {
    std::optional<std::string> legacy_version;
    bool initialized = false;
};

// The answer to one message. `body` is the JSON-RPC response, nullopt for a
// notification or a client's response. `http_status` is what the HTTP transport
// sends with it (stdio ignores it): 200 with a body, 202 without one, 400 for a
// malformed message, an unsupported version or missing _meta, 404 for an unknown
// method of a modern request.
struct McpReply {
    std::optional<std::string> body;
    int http_status = 200;
    // A legacy initialize that succeeded (the HTTP transport then starts a session).
    bool initialized = false;
};

class McpServer {
public:
    explicit McpServer(Session& s, McpOptions opts = {});

    // stdio: handles one line against this server's session and peer state;
    // returns the response line (no newline), or nullopt for a notification or a
    // client's response. A batch is answered only in a legacy conversation that
    // negotiated 2025-03-26, the one revision that has batches.
    std::optional<std::string> handle(std::string_view message);

    // Reads messages from `in` until end of input, writes each response and a
    // newline to `out`, flushing after each.
    void serve(std::istream& in, std::ostream& out);

    // The transport-neutral core: one message in `era`, against `session` and,
    // for a legacy message, `peer`. Runs the request inside an AssertionScope
    // and with the last-gasp handlers knowing its id.
    static McpReply dispatch(const McpMessage& m, McpEra era, Session& session, McpPeer& peer,
                             const McpOptions& opts);

    // A batch of legacy messages (2025-03-26): each element dispatched in order;
    // the body is the array of the responses, nullopt when there are none.
    static McpReply dispatch_batch(const McpBody& body, Session& session, McpPeer& peer, const McpOptions& opts);

    // A JSON-RPC error response; `data_json`, when given, is the error's data.
    static std::string error_response(std::string_view id_json, int code, std::string_view message,
                                      std::string_view data_json = {});

    // The protocol versions, newest first: all, the modern ones and the legacy ones.
    static std::span<const std::string_view> protocol_versions() noexcept;
    static std::span<const std::string_view> modern_versions() noexcept;
    static std::span<const std::string_view> legacy_versions() noexcept;
    static bool is_modern_version(std::string_view v) noexcept;
    static bool is_legacy_version(std::string_view v) noexcept;

    // How the last-gasp handlers report a process that dies inside a request.
    enum class LastGasp {
        // A JSON-RPC error response to the request in flight on file descriptor
        // 1, and a line to stderr (stdio: stdout carries the messages).
        response_on_stdout,
        // A line to stderr only, naming the request's id (HTTP: stdout is not
        // a message channel, and the connection's fiber cannot be reached).
        stderr_only,
    };

    // Installs a std::terminate handler and handlers of the fatal signals (SEGV,
    // BUS, FPE, ILL, ABRT). When the process dies while a request runs, they
    // report it as `mode` says, then let the process die as it would have.
    // Container assertions do not get here: dispatch() runs inside an
    // AssertionScope, so they fail the request and the server goes on. Requests
    // must run one at a time (the in-flight id is one slot).
    static void install_last_gasp_handlers(LastGasp mode = LastGasp::response_on_stdout);

private:
    Session& session_;
    McpOptions opts_;
    McpPeer peer_;
};

}
