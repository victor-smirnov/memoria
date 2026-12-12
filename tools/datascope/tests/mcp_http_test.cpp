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

// The MCP Streamable HTTP transport of datascope (mcp_http.hpp), on the HTTP
// tests' harness (tests/http): each test is its own process,
// `datascope_http_tests NAME`, with a McpHttpServer on reactor CPU 0 and
// memoria::http clients. The store is the memory-store fixture of
// tests/unit/fixtures, built in the test's temporary directory.

#include "http_test_support.hpp"
#include "store_fixture.hpp"

#include <memoria/datascope/json.hpp>
#include <memoria/datascope/mcp_http.hpp>

#include <memoria/fibers/fiber.hpp>
#include <memoria/http/client.hpp>
#include <memoria/http/h2_client.hpp>
#include <memoria/reactor/reactor.hpp>

#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

extern char** environ;

using namespace memoria;
using namespace memoria::http;
using namespace memoria::http::tests;
using namespace memoria::datascope;
using logos::writ::Object;

namespace {

const reactor::IPAddress LOCALHOST(127, 0, 0, 1);

const std::string META =
    R"("_meta":{"io.modelcontextprotocol/protocolVersion":"2026-07-28",)"
    R"("io.modelcontextprotocol/clientInfo":{"name":"datascope_http_tests","version":"1"},)"
    R"("io.modelcontextprotocol/clientCapabilities":{}})";

// The memory-store fixture, built once per process on a thread that is not a
// reactor's (as datascope_make_test_store does).
const std::string& store_path()
{
    static std::string path = [] {
        auto dir = std::filesystem::temp_directory_path() / ("datascope_http_" + std::to_string(::getpid()));
        std::filesystem::create_directories(dir);
        std::string p = (dir / "fixture.mms").string();
        std::string error;
        std::thread t([&] {
            try {
                fixture::build(fixture::Kind::memory, p);
            }
            catch (const std::exception& e) {
                error = e.what();
            }
        });
        t.join();
        if (!error.empty()) {
            std::printf("FAIL the store fixture: %s\n", error.c_str());
            fail_now();
        }
        // A copy that outlives the static `path`: exit destroys `path` before it
        // runs the handlers registered while `path` was being made.
        static const std::string* to_remove = new std::string(dir.string());
        std::atexit([] {
            std::error_code ec;
            std::filesystem::remove_all(*to_remove, ec);
        });
        return p;
    }();
    return path;
}

McpHttpOptions test_options()
{
    McpHttpOptions o;
    o.port = 0;
    return o;
}

struct Parsed {
    JsonDoc doc;
    Object root() const {return doc.root();}
};

Parsed parse(const std::string& body)
{
    std::string error;
    auto d = parse_json(body, &error);
    if (!d) {
        std::printf("FAIL not JSON (%s): %s\n", error.c_str(), body.c_str());
        fail_now();
    }
    return Parsed{std::move(*d)};
}

std::string header(const ClientResponse& r, std::string_view name)
{
    return std::string(r.find_header(name).value_or(""));
}

int64_t error_code(const ClientResponse& r)
{
    auto p = parse(r.body);
    auto e = p.root().get("error");
    if (!e) return 0;
    return e->get("code")->as_i64().value_or(0);
}

// The text of a tools/call result.
std::string tool_text(const ClientResponse& r)
{
    auto p = parse(r.body);
    auto res = p.root().get("result");
    if (!res) return "";
    return std::string(res->get("content")->at(0)->get("text")->as_str().value_or(""));
}

bool contains_text(const ClientResponse& r, std::string_view part) {return contains(r.body, part);}

// An MCP client over one HTTP/1.1 connection.
class McpClient {
    std::unique_ptr<Client> c_;
public:
    std::string session;
    std::string token;
    std::string version{"2025-11-25"};      // legacy: the MCP-Protocol-Version header
    int next_id{1};

    explicit McpClient(uint16_t port, ClientConfig config = {}):
        c_(REQUIRE_OK(Client::connect(LOCALHOST, port, std::move(config))))
    {}

    ~McpClient() {(void)c_->close();}

    Headers base_headers() const
    {
        Headers h{{"Accept", "application/json, text/event-stream"}, {"Content-Type", "application/json"}};
        if (!token.empty()) h.emplace_back("Authorization", "Bearer " + token);
        if (!session.empty()) h.emplace_back("Mcp-Session-Id", session);
        return h;
    }

    ClientResponse send(std::string method, Headers headers, std::string body = "")
    {
        ClientRequest r;
        r.method = std::move(method);
        r.target = "/mcp";
        r.headers = std::move(headers);
        r.body = std::move(body);
        return REQUIRE_OK(c_->request(r));
    }

    ClientResponse post(std::string body, Headers extra = {})
    {
        auto h = base_headers();
        for (auto& e: extra) h.push_back(std::move(e));
        return send("POST", std::move(h), std::move(body));
    }

    // A legacy request (with the session and the version header once there is
    // a session).
    ClientResponse legacy(std::string method, std::string params = "{}")
    {
        Headers extra;
        if (!session.empty()) extra.emplace_back("MCP-Protocol-Version", version);
        return post(R"({"jsonrpc":"2.0","id":)" + std::to_string(next_id++) + R"(,"method":")" + method +
                    R"(","params":)" + params + "}", std::move(extra));
    }

    ClientResponse initialize(std::string v = "2025-11-25")
    {
        auto r = post(R"({"jsonrpc":"2.0","id":0,"method":"initialize","params":{"protocolVersion":")" + v +
                      R"(","capabilities":{},"clientInfo":{"name":"datascope_http_tests","version":"1"}}})");
        session = header(r, "Mcp-Session-Id");
        version = v;
        return r;
    }

    ClientResponse legacy_tool(const std::string& name, const std::string& args)
    {
        return legacy("tools/call", R"({"name":")" + name + R"(","arguments":)" + args + "}");
    }

    // A modern request: _meta in the body, the mirrored headers.
    ClientResponse modern(std::string method, std::string params_inner = "", std::optional<std::string> name = std::nullopt,
                          Headers extra = {})
    {
        Headers h{{"MCP-Protocol-Version", "2026-07-28"}, {"Mcp-Method", method}};
        if (name) h.emplace_back("Mcp-Name", *name);
        for (auto& e: extra) h.push_back(std::move(e));
        std::string params = "{" + params_inner + (params_inner.empty() ? "" : ",") + META + "}";
        return post(R"({"jsonrpc":"2.0","id":)" + std::to_string(next_id++) + R"(,"method":")" + method +
                    R"(","params":)" + params + "}", std::move(h));
    }

    ClientResponse modern_tool(const std::string& name, const std::string& args)
    {
        return modern("tools/call", R"("name":")" + name + R"(","arguments":)" + args, name);
    }

    ClientResponse del()
    {
        return send("DELETE", base_headers());
    }
};

std::string open_args(const std::string& name)
{
    return R"({"name":")" + name + R"(","path":")" + store_path() + R"("})";
}

const std::string BRANCH_QUERY =
    R"({"sql":"SELECT b.name, c.size FROM branches b JOIN containers c ON c.store_id = b.store_id AND c.snapshot_id = b.head_snapshot_id )"
    R"(WHERE b.store_id = 's' AND b.name = 'feature' AND c.system_kind IS NULL ORDER BY c.size"})";

}


// A legacy client: initialize mints the session, every later request needs it,
// DELETE ends it; a tools/call queries the memory-store fixture.
HTTP_TEST(mcp_http_legacy_session)
{
    auto server = REQUIRE_OK(McpHttpServer::start(test_options()));
    McpClient c(server->port());

    auto init = c.initialize();
    CHECK(init.status == 200, "initialize: 200");
    CHECK(header(init, "Content-Type") == "application/json", "initialize: application/json");
    CHECK(c.session.size() == 32, "initialize: a 128-bit Mcp-Session-Id");
    CHECK(contains_text(init, R"("protocolVersion":"2025-11-25")"), "initialize: the version negotiated");
    CHECK(!contains_text(init, "resultType"), "initialize: a legacy result has no resultType");

    auto note = c.post(R"({"jsonrpc":"2.0","method":"notifications/initialized"})", {{"MCP-Protocol-Version", "2025-11-25"}});
    CHECK(note.status == 202 && note.body.empty(), "a notification: 202 Accepted with no body");
    auto resp = c.post(R"({"jsonrpc":"2.0","id":77,"result":{}})", {{"MCP-Protocol-Version", "2025-11-25"}});
    CHECK(resp.status == 202 && resp.body.empty(), "a client's response: 202 Accepted");

    auto list = c.legacy("tools/list");
    CHECK(list.status == 200, "tools/list: 200");
    {
        auto p = parse(list.body);
        CHECK(p.root().get("result")->get("tools")->size() == 7, "tools/list: seven tools");
    }
    // The call first: the operands of == are unsequenced, and GCC evaluates
    // the right one (which reads next_id) before the left.
    auto ping = c.legacy("ping");
    CHECK(ping.body == R"({"jsonrpc":"2.0","id":)" + std::to_string(c.next_id - 1) + R"(,"result":{}})", "ping");

    auto open = c.legacy_tool("open_store", open_args("s"));
    CHECK(contains(tool_text(open), R"("kind":"memory")"), "open_store: the memory-store fixture");
    auto q = c.legacy_tool("query", BRANCH_QUERY);
    CHECK(q.status == 200, "tools/call query: 200");
    CHECK(contains(tool_text(q), R"("rows":[["feature",110],["feature",300],["feature",3000]])"), "tools/call query: the feature branch's containers");
    auto stores = c.legacy_tool("list_stores", "{}");
    CHECK(contains(tool_text(stores), R"("name":"s")"), "list_stores: the session's store");

    auto bad_version = c.post(R"({"jsonrpc":"2.0","id":5,"method":"ping"})", {{"MCP-Protocol-Version", "1999-01-01"}});
    CHECK(bad_version.status == 400, "an unsupported MCP-Protocol-Version: 400");

    // Without a session, and with one the server does not know.
    std::string id = c.session;
    c.session.clear();
    auto none = c.legacy("tools/list");
    CHECK(none.status == 400, "no Mcp-Session-Id: 400");
    c.session = "0123456789abcdef0123456789abcdef";
    CHECK(c.legacy("tools/list").status == 404, "an unknown session: 404");
    c.session = id;

    // initialize names no session.
    CHECK(c.initialize().status == 400 && c.session.empty(), "initialize with Mcp-Session-Id: 400");
    c.session = id;

    auto get = c.send("GET", {{"Accept", "text/event-stream"}, {"Mcp-Session-Id", id}});
    CHECK(get.status == 405, "GET: 405, no SSE stream");
    CHECK(header(get, "Allow") == "POST, DELETE", "GET: Allow lists POST and DELETE");

    auto del = c.del();
    CHECK(del.status == 204, "DELETE: 204");
    CHECK(c.legacy("tools/list").status == 404, "after DELETE the session is 404");
    CHECK(c.del().status == 404, "DELETE again: 404");

    auto s = server->stats();
    CHECK(s.sessions_started == 1 && s.sessions_ended == 1 && s.live_sessions == 0, "stats: one session started and ended");
    REQUIRE_OK(server->stop());
}

// Revision 2026-07-28: stateless requests with _meta and the mirrored headers.
HTTP_TEST(mcp_http_modern)
{
    auto server = REQUIRE_OK(McpHttpServer::start(test_options()));
    McpClient c(server->port());

    auto disc = c.modern("server/discover");
    CHECK(disc.status == 200, "server/discover: 200");
    CHECK(header(disc, "Mcp-Session-Id").empty(), "no session id is minted");
    {
        auto p = parse(disc.body);
        auto r = *p.root().get("result");
        CHECK(r.get("resultType")->as_str() == "complete", "server/discover: resultType");
        CHECK(r.get("supportedVersions")->at(0)->as_str() == "2026-07-28", "server/discover: 2026-07-28 first");
    }
    auto list = c.modern("tools/list");
    CHECK(list.status == 200 && contains_text(list, R"("cacheScope":"private")"), "tools/list: 200, cacheable");

    // The store opened by one request is there for the next: the store name is
    // the handle the requests pass.
    auto open = c.modern_tool("open_store", open_args("s"));
    CHECK(open.status == 200 && contains(tool_text(open), R"("kind":"memory")"), "open_store");
    auto q = c.modern_tool("query", BRANCH_QUERY);
    CHECK(contains(tool_text(q), R"("rows":[["feature",110],["feature",300],["feature",3000]])"), "query on the store opened before");
    CHECK(contains_text(q, R"("resultType":"complete")"), "a modern tools/call result has resultType");

    // An Mcp-Session-Id on a modern request is ignored.
    c.session = "0123456789abcdef0123456789abcdef";
    CHECK(c.modern("tools/list").status == 200, "a modern request ignores Mcp-Session-Id");
    c.session.clear();

    // The Mcp-Name header may be base64 ("query").
    auto b64 = c.modern("tools/call", R"("name":"list_stores","arguments":{})", std::string("=?base64?bGlzdF9zdG9yZXM=?="));
    CHECK(b64.status == 200 && contains(tool_text(b64), R"("name":"s")"), "Mcp-Name in base64");

    // Header mismatches: 400 with -32020.
    auto body = R"({"jsonrpc":"2.0","id":50,"method":"tools/list","params":{)" + META + "}}";
    auto no_version = c.post(body, {{"Mcp-Method", "tools/list"}});
    // Without MCP-Protocol-Version the body's _meta still makes it modern.
    CHECK(no_version.status == 400 && error_code(no_version) == -32020, "no MCP-Protocol-Version: 400 HeaderMismatch");
    auto wrong_version = c.post(body, {{"MCP-Protocol-Version", "2025-11-25"}, {"Mcp-Method", "tools/list"}});
    CHECK(wrong_version.status == 400 && error_code(wrong_version) == -32020, "MCP-Protocol-Version unlike _meta: 400");
    auto no_method = c.post(body, {{"MCP-Protocol-Version", "2026-07-28"}});
    CHECK(no_method.status == 400 && error_code(no_method) == -32020, "no Mcp-Method: 400");
    auto wrong_method = c.post(body, {{"MCP-Protocol-Version", "2026-07-28"}, {"Mcp-Method", "tools/call"}});
    CHECK(wrong_method.status == 400 && error_code(wrong_method) == -32020, "Mcp-Method unlike the body: 400");
    auto no_name = c.modern("tools/call", R"("name":"list_stores","arguments":{})");
    CHECK(no_name.status == 400 && error_code(no_name) == -32020, "tools/call without Mcp-Name: 400");
    auto wrong_name = c.modern("tools/call", R"("name":"list_stores","arguments":{})", std::string("query"));
    CHECK(wrong_name.status == 400 && error_code(wrong_name) == -32020, "Mcp-Name unlike the body: 400");

    // Version and method errors.
    auto old = c.post(R"({"jsonrpc":"2.0","id":51,"method":"tools/list","params":{"_meta":{"io.modelcontextprotocol/protocolVersion":"2099-01-01","io.modelcontextprotocol/clientCapabilities":{}}}})",
                      {{"MCP-Protocol-Version", "2099-01-01"}, {"Mcp-Method", "tools/list"}});
    CHECK(old.status == 400 && error_code(old) == -32022, "an unsupported version: 400 UnsupportedProtocolVersion");
    CHECK(contains_text(old, R"("supported":["2026-07-28")"), "the error lists the supported versions");
    auto nocaps = c.post(R"({"jsonrpc":"2.0","id":52,"method":"tools/list","params":{"_meta":{"io.modelcontextprotocol/protocolVersion":"2026-07-28"}}})",
                         {{"MCP-Protocol-Version", "2026-07-28"}, {"Mcp-Method", "tools/list"}});
    CHECK(nocaps.status == 400 && error_code(nocaps) == -32602, "no clientCapabilities: 400 Invalid params");
    auto header_only = c.post(R"({"jsonrpc":"2.0","id":53,"method":"tools/list"})", {{"MCP-Protocol-Version", "2026-07-28"}, {"Mcp-Method", "tools/list"}});
    CHECK(header_only.status == 400 && error_code(header_only) == -32602, "a modern header without _meta: 400 Invalid params");
    auto unknown = c.modern("resources/list");
    CHECK(unknown.status == 404 && error_code(unknown) == -32601, "an unknown method: 404 with -32601");
    auto ping = c.modern("ping");
    CHECK(ping.status == 404, "ping is not a modern method: 404");

    // A notification is accepted and needs no session.
    auto note = c.post(R"({"jsonrpc":"2.0","method":"notifications/cancelled","params":{"requestId":1,)" + META + "}}",
                       {{"MCP-Protocol-Version", "2026-07-28"}});
    CHECK(note.status == 202 && note.body.empty(), "a modern notification: 202");

    // Legacy requests without a session are 400 next to the modern ones.
    CHECK(c.post(R"({"jsonrpc":"2.0","id":54,"method":"tools/list"})").status == 400, "a legacy request without a session: 400");
    REQUIRE_OK(server->stop());
}

// Origin, Host, the token, Accept, Content-Type, the body limit, bad JSON.
HTTP_TEST(mcp_http_security)
{
    auto o = test_options();
    o.token = "s3cret-token";
    o.max_body_bytes = 4096;
    o.allowed_origins = {"https://app.example"};
    auto server = REQUIRE_OK(McpHttpServer::start(o));
    std::string port = std::to_string(server->port());
    McpClient c(server->port());
    c.token = "s3cret-token";

    CHECK(c.modern("tools/list").status == 200, "the right token: 200");

    // Origin: absent passes (not a browser), the listener's own and the allowed
    // ones pass, any other is 403.
    auto own = c.modern("tools/list", "", std::nullopt, {{"Origin", "http://localhost:" + port}});
    CHECK(own.status == 200, "Origin http://localhost:<port>: 200");
    auto own_ip = c.modern("tools/list", "", std::nullopt, {{"Origin", "http://127.0.0.1:" + port}});
    CHECK(own_ip.status == 200, "Origin http://127.0.0.1:<port>: 200");
    auto allowed = c.modern("tools/list", "", std::nullopt, {{"Origin", "https://app.example"}});
    CHECK(allowed.status == 200, "an --allow-origin Origin: 200");
    auto evil = c.modern("tools/list", "", std::nullopt, {{"Origin", "http://evil.example"}});
    CHECK(evil.status == 403, "a foreign Origin: 403");
    CHECK(contains_text(evil, R"("error")") && !contains_text(evil, R"("id")"), "403: a JSON-RPC error without id");
    auto other_port = c.modern("tools/list", "", std::nullopt, {{"Origin", "http://localhost:1"}});
    CHECK(other_port.status == 403, "localhost on another port: 403");
    auto null_origin = c.modern("tools/list", "", std::nullopt, {{"Origin", "null"}});
    CHECK(null_origin.status == 403, "Origin null: 403");
    auto evil_get = c.send("GET", {{"Origin", "http://evil.example"}, {"Authorization", "Bearer s3cret-token"}});
    CHECK(evil_get.status == 403, "a foreign Origin on GET: 403");

    // Host (DNS rebinding on a loopback listener).
    {
        ClientConfig cc;
        cc.host = "evil.example:" + port;
        McpClient rebound(server->port(), cc);
        rebound.token = "s3cret-token";
        CHECK(rebound.modern("tools/list").status == 403, "a foreign Host: 403");
        ClientConfig lc;
        lc.host = "localhost:" + port;
        McpClient local(server->port(), lc);
        local.token = "s3cret-token";
        CHECK(local.modern("tools/list").status == 200, "Host localhost:<port>: 200");
    }

    // The token.
    c.token.clear();
    auto none = c.modern("tools/list");
    CHECK(none.status == 401, "no token: 401");
    CHECK(header(none, "WWW-Authenticate") == "Bearer realm=\"datascope\"", "401: WWW-Authenticate Bearer");
    c.token = "s3cret-tokeN";
    CHECK(c.modern("tools/list").status == 401, "a wrong token: 401");
    c.token = "s3cret-token-longer";
    CHECK(c.modern("tools/list").status == 401, "a longer token: 401");
    c.token = "s3cret-token";
    CHECK(c.send("DELETE", {{"Mcp-Session-Id", "x"}}).status == 401, "DELETE without the token: 401");

    // Accept and Content-Type.
    std::string body = R"({"jsonrpc":"2.0","id":1,"method":"tools/list","params":{)" + META + "}}";
    Headers modern_h{{"Authorization", "Bearer s3cret-token"}, {"MCP-Protocol-Version", "2026-07-28"}, {"Mcp-Method", "tools/list"}};
    auto h = modern_h;
    h.emplace_back("Accept", "application/json");
    h.emplace_back("Content-Type", "application/json");
    CHECK(c.send("POST", h, body).status == 406, "Accept without text/event-stream: 406");
    h = modern_h;
    h.emplace_back("Accept", "*/*");
    h.emplace_back("Content-Type", "application/json; charset=utf-8");
    CHECK(c.send("POST", h, body).status == 200, "Accept */* and a charset parameter: 200");
    h = modern_h;
    h.emplace_back("Accept", "application/json, text/event-stream");
    h.emplace_back("Content-Type", "text/plain");
    CHECK(c.send("POST", h, body).status == 415, "Content-Type text/plain: 415");

    // The body limit and bad JSON.
    CHECK(c.modern("tools/list", R"("pad":")" + std::string(8000, 'x') + R"(")").status == 413, "a body over the limit: 413");
    McpClient c2(server->port());
    c2.token = "s3cret-token";
    auto garbage = c2.post("{not json", modern_h);
    CHECK(garbage.status == 400 && error_code(garbage) == -32700, "not JSON: 400 Parse error");
    auto not_rpc = c2.post(R"({"jsonrpc":"1.0","id":1,"method":"x"})");
    CHECK(not_rpc.status == 400 && error_code(not_rpc) == -32600, "not JSON-RPC 2.0: 400 Invalid Request");
    REQUIRE_OK(server->stop());
}

// Batches: only a legacy 2025-03-26 session has them.
HTTP_TEST(mcp_http_batch)
{
    auto server = REQUIRE_OK(McpHttpServer::start(test_options()));
    const std::string batch = R"([{"jsonrpc":"2.0","id":1,"method":"ping"},{"jsonrpc":"2.0","method":"notifications/initialized"},)"
                              R"({"jsonrpc":"2.0","id":2,"method":"tools/call","params":{"name":"query","arguments":{"sql":"SELECT 1 AS one"}}}])";

    McpClient old(server->port());
    CHECK(old.initialize("2025-03-26").status == 200, "a 2025-03-26 session");
    auto r = old.post(batch, {{"MCP-Protocol-Version", "2025-03-26"}});
    CHECK(r.status == 200, "a batch in 2025-03-26: 200");
    {
        auto p = parse(r.body);
        CHECK(p.root().is_array() && p.root().size() == 2, "two responses for two requests");
        CHECK(p.root().at(0)->get("id")->as_i64() == 1 && p.root().at(1)->get("id")->as_i64() == 2, "in order");
    }
    auto notes = old.post(R"([{"jsonrpc":"2.0","method":"notifications/initialized"}])", {{"MCP-Protocol-Version", "2025-03-26"}});
    CHECK(notes.status == 202 && notes.body.empty(), "a batch of notifications: 202");
    auto empty = old.post("[]", {{"MCP-Protocol-Version", "2025-03-26"}});
    CHECK(empty.status == 400 && error_code(empty) == -32600, "an empty batch: 400");

    McpClient current(server->port());
    CHECK(current.initialize("2025-06-18").status == 200, "a 2025-06-18 session");
    auto no = current.post(batch, {{"MCP-Protocol-Version", "2025-06-18"}});
    CHECK(no.status == 400 && error_code(no) == -32600, "a batch in 2025-06-18: 400");

    McpClient anon(server->port());
    CHECK(anon.post(batch).status == 400, "a batch without a session: 400");
    CHECK(anon.post(batch, {{"MCP-Protocol-Version", "2026-07-28"}}).status == 400, "a batch with the modern version: 400");
    REQUIRE_OK(server->stop());
}

// Sessions in parallel, each with its own stores; a slow query on the worker
// does not stall the reactor.
HTTP_TEST(mcp_http_concurrent_sessions)
{
    auto server = REQUIRE_OK(McpHttpServer::start(test_options()));
    uint16_t port = server->port();
    constexpr int N = 6;
    std::vector<fibers::fiber> fs;
    std::vector<int> ok(N, 0);
    for (int k = 0; k < N; k++) {
        fs.emplace_back([&, k] {
            McpClient c(port);
            if (c.initialize().status != 200) return;
            std::string name = "s" + std::to_string(k);
            auto open = c.legacy_tool("open_store", open_args(name));
            auto list = c.legacy_tool("list_stores", "{}");
            auto q = c.legacy_tool("query", R"({"sql":"SELECT count(*) > 0 FROM nodes WHERE store_id = ')" + name + R"('"})");
            bool own = contains(tool_text(list), "\"name\":\"" + name + "\"");
            bool alone = !contains(tool_text(list), k ? "\"name\":\"s0\"" : "\"name\":\"s1\"");
            bool rows = contains(tool_text(q), R"("rows":[[1]])");
            bool deleted = c.del().status == 204;
            ok[k] = contains(tool_text(open), "memory") && own && alone && rows && deleted;
        });
    }
    for (auto& f: fs) REQUIRE_OK(f.join());
    int good = 0;
    for (int v: ok) good += v;
    CHECK(good == N, "every session saw only its own store and ended");
    auto s = server->stats();
    CHECK(s.sessions_started == N && s.sessions_ended == N && s.live_sessions == 0, "stats: N sessions started and ended");

    // A query that takes a while on the worker; the reactor answers what needs no
    // worker (GET 405) meanwhile, and its timers stay on time.
    McpClient slow(port);
    McpClient quick(port);
    std::chrono::steady_clock::duration slow_took{}, get_took{};
    bool slow_ok = false;
    Watchdog watchdog;
    fibers::fiber f([&] {
        auto t0 = std::chrono::steady_clock::now();
        auto r = slow.modern_tool("query", R"({"sql":"WITH RECURSIVE c(x) AS (SELECT 1 UNION ALL SELECT x + 1 FROM c WHERE x < 3000000) SELECT count(*) FROM c"})");
        slow_took = std::chrono::steady_clock::now() - t0;
        slow_ok = contains(tool_text(r), "3000000");
    });
    reactor::engine().sleep_for(std::chrono::milliseconds(20));
    auto t0 = std::chrono::steady_clock::now();
    auto g = quick.send("GET", {});
    get_took = std::chrono::steady_clock::now() - t0;
    REQUIRE_OK(f.join());
    watchdog.stop();
    CHECK(slow_ok, "the slow query's answer");
    CHECK(g.status == 405, "GET during the slow query: 405");
    auto ms = [](auto d) {return std::chrono::duration_cast<std::chrono::milliseconds>(d).count();};
    note("slow query " + std::to_string(ms(slow_took)) + " ms, GET meanwhile " + std::to_string(ms(get_took)) +
         " ms, reactor timer late by at most " + std::to_string(watchdog.max_late().count()) + " us");
    TIMING_CHECK(get_took < slow_took, "GET answered before the slow query ended");
    TIMING_CHECK(watchdog.max_late() < std::chrono::milliseconds(50), "the reactor's timers stay on time");
    REQUIRE_OK(server->stop());
}

// max_sessions and the idle expiry.
HTTP_TEST(mcp_http_session_limits)
{
    auto o = test_options();
    o.max_sessions = 2;
    o.session_idle = std::chrono::milliseconds(300);
    auto server = REQUIRE_OK(McpHttpServer::start(o));
    McpClient a(server->port()), b(server->port()), c(server->port());
    a.initialize();
    reactor::engine().sleep_for(std::chrono::milliseconds(5));
    b.initialize();
    CHECK(a.legacy("ping").status == 200, "a: 200 (now the most recently used)");
    c.initialize();
    CHECK(!c.session.empty(), "a third session past max_sessions");
    CHECK(b.legacy("ping").status == 404, "the least recently used one (b) is gone: 404");
    CHECK(a.legacy("ping").status == 200, "a stays");
    reactor::engine().sleep_for(std::chrono::milliseconds(1600));
    CHECK(a.legacy("ping").status == 404 && c.legacy("ping").status == 404, "idle sessions expire: 404");
    auto s = server->stats();
    CHECK(s.sessions_expired == 3 && s.live_sessions == 0, "stats: three expired");
    REQUIRE_OK(server->stop());
}

// HTTPS: HTTP/2 by ALPN and HTTP/1.1.
HTTP_TEST(mcp_http_tls)
{
    auto o = test_options();
    o.tls = server_tls();
    auto server = REQUIRE_OK(McpHttpServer::start(o));
    std::string port = std::to_string(server->port());

    Http2ClientConfig hc;
    hc.tls = client_tls_h2();
    hc.server_name = "localhost";
    hc.authority = "localhost:" + port;
    auto h2 = REQUIRE_OK(Http2Client::connect(LOCALHOST, server->port(), hc));
    CHECK(h2->tls() && h2->tls()->alpn() == "h2", "ALPN h2");
    auto post = [&](std::string body, Headers extra) {
        ClientRequest r;
        r.method = "POST";
        r.target = "/mcp";
        r.headers = {{"Accept", "application/json, text/event-stream"}, {"Content-Type", "application/json"},
                     {"Origin", "https://localhost:" + port}};
        for (auto& e: extra) r.headers.push_back(std::move(e));
        r.body = std::move(body);
        return REQUIRE_OK(h2->request(r));
    };
    auto init = post(R"({"jsonrpc":"2.0","id":0,"method":"initialize","params":{"protocolVersion":"2025-11-25","capabilities":{}}})", {});
    std::string id = header(init, "mcp-session-id");
    CHECK(init.status == 200 && id.size() == 32, "initialize over HTTP/2 and TLS");
    auto open = post(R"({"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"open_store","arguments":)" + open_args("s") + "}}",
                     {{"Mcp-Session-Id", id}, {"MCP-Protocol-Version", "2025-11-25"}});
    CHECK(contains(tool_text(open), "memory"), "open_store over HTTP/2");
    auto q = post(R"({"jsonrpc":"2.0","id":2,"method":"tools/call","params":{"name":"query","arguments":)" + BRANCH_QUERY + "}}",
                  {{"Mcp-Session-Id", id}, {"MCP-Protocol-Version", "2025-11-25"}});
    CHECK(contains(tool_text(q), R"(["feature",3000])"), "query over HTTP/2");
    auto modern = post(R"({"jsonrpc":"2.0","id":3,"method":"server/discover","params":{)" + META + "}}",
                       {{"MCP-Protocol-Version", "2026-07-28"}, {"Mcp-Method", "server/discover"}});
    CHECK(modern.status == 200, "a modern request over HTTP/2");
    REQUIRE_OK(h2->close());

    ClientConfig cc;
    cc.tls = client_tls();
    cc.server_name = "localhost";
    cc.host = "localhost:" + port;
    McpClient h1(server->port(), cc);
    CHECK(h1.modern("tools/list").status == 200, "HTTP/1.1 over TLS");
    auto http_origin = h1.modern("tools/list", "", std::nullopt, {{"Origin", "http://localhost:" + port}});
    CHECK(http_origin.status == 403, "an http:// Origin on an https listener: 403");
    REQUIRE_OK(server->stop());
}

// Options that do not fit together.
HTTP_TEST(mcp_http_options)
{
    auto o = test_options();
    o.address = reactor::IPAddress(0, 0, 0, 0);
    CHECK(!McpHttpServer::start(o), "a non-loopback address without allow_remote fails");
    o.allow_remote = true;
    CHECK(!McpHttpServer::start(o), "a non-loopback address without a token fails");
    o = test_options();
    o.token = "";
    CHECK(!McpHttpServer::start(o), "an empty token fails");
    o = test_options();
    o.path = "mcp";
    CHECK(!McpHttpServer::start(o), "a path without / fails");
    CHECK(decode_base64("bGlzdF9zdG9yZXM=") == "list_stores", "base64");
    CHECK(decode_base64("SGVsbG8sIOS4lueVjA==") == "Hello, \xe4\xb8\x96\xe7\x95\x8c", "base64 of UTF-8");
    CHECK(!decode_base64("abc") && !decode_base64("a=bc") && !decode_base64("ab!c"), "invalid base64");
}

// docs/sql-interrupt.md (M-R20; M-R10's open item): an endless query is bounded
// by the request budget, cancelled by notifications/cancelled, and by stop();
// another session answers after it.
HTTP_TEST(mcp_http_interrupt)
{
    using namespace std::chrono_literals;
    const std::string ENDLESS = R"({"sql":"WITH RECURSIVE t(n) AS (SELECT 1 UNION ALL SELECT n + 1 FROM t) SELECT count(*) FROM t"})";
    auto secs = [](auto d) {return std::chrono::duration_cast<std::chrono::milliseconds>(d).count() / 1000.0;};

    {
        auto o = test_options();
        o.mcp.query_budget = 200ms;
        auto server = REQUIRE_OK(McpHttpServer::start(o));
        McpClient c(server->port());
        auto t0 = std::chrono::steady_clock::now();
        auto r = c.modern_tool("query", ENDLESS);
        auto took = std::chrono::steady_clock::now() - t0;
        CHECK(contains_text(r, "57014") && contains_text(r, "statement timeout"), "the budget stops an endless query: " + r.body);
        CHECK(took < 10s, "within the budget and a poll (" + std::to_string(secs(took)) + " s)");
        auto q = c.modern_tool("query", R"({"sql":"SELECT 40 + 2"})");
        CHECK(contains(tool_text(q), "42"), "the next query answers");
        REQUIRE_OK(server->stop());
    }

    auto o = test_options();
    o.mcp.query_budget = 0ms;
    auto server = REQUIRE_OK(McpHttpServer::start(o));
    const uint16_t port = server->port();

    // Legacy sessions: A runs an endless query; B's request waits behind it on
    // the worker and is cancelled there; then A's is cancelled; C answers.
    McpClient a(port), b(port), c(port);
    CHECK(a.initialize().status == 200, "initialize a");
    CHECK(b.initialize().status == 200, "initialize b");
    CHECK(c.initialize().status == 200, "initialize c");
    auto cancel = [&](McpClient& owner, int id) {
        McpClient side(port);
        side.session = owner.session;
        auto r = side.post(R"({"jsonrpc":"2.0","method":"notifications/cancelled","params":{"requestId":)" + std::to_string(id) +
                           R"(,"reason":"test"}})", {{"MCP-Protocol-Version", owner.version}});
        return r.status;
    };

    ClientResponse ra, rb;
    const int a_id = a.next_id, b_id = b.next_id;
    fibers::fiber fa([&] {ra = a.legacy_tool("query", ENDLESS);});
    reactor::engine().sleep_for(100ms);
    fibers::fiber fb([&] {rb = b.legacy_tool("query", R"({"sql":"SELECT 1"})");});
    reactor::engine().sleep_for(50ms);
    CHECK(cancel(b, b_id) == 202, "a cancel of the queued request: 202");
    auto t0 = std::chrono::steady_clock::now();
    CHECK(cancel(a, a_id) == 202, "a cancel of the running request: 202");
    REQUIRE_OK(fa.join());
    REQUIRE_OK(fb.join());
    auto took = std::chrono::steady_clock::now() - t0;
    CHECK(contains_text(ra, "57014") && contains_text(ra, "user request"), "the running request is cancelled: " + ra.body);
    CHECK(took < 10s, "promptly (" + std::to_string(secs(took)) + " s)");
    CHECK(error_code(rb) == mcp_error::request_cancelled, "the queued request is answered without running: " + rb.body);
    CHECK(cancel(a, 9999) == 202, "a cancel of an unknown request: 202, nothing happens");
    auto q = c.legacy_tool("query", R"({"sql":"SELECT 40 + 2"})");
    CHECK(contains(tool_text(q), "42"), "another session answers");
    auto again = a.legacy_tool("query", R"({"sql":"SELECT 7"})");
    CHECK(contains(tool_text(again), "7") && !contains_text(again, "57014"), "the cancelled session's next query runs");
    CHECK(server->stats().cancels == 3, "stats: 3 cancels");

    // stop() cancels what runs.
    ClientResponse rs;
    bool answered = false;
    fibers::fiber fs([&] {
        McpClient d(port);
        rs = d.modern_tool("query", ENDLESS);
        answered = true;
    });
    reactor::engine().sleep_for(100ms);
    t0 = std::chrono::steady_clock::now();
    REQUIRE_OK(server->stop(std::chrono::milliseconds(5000)));
    took = std::chrono::steady_clock::now() - t0;
    REQUIRE_OK(fs.join());
    CHECK(took < 5s, "stop() does not wait for the endless query (" + std::to_string(secs(took)) + " s)");
    CHECK(answered && contains_text(rs, "57014"), "the query is answered, cancelled: " + rs.body);
}

// The datascope binary: `mcp --http` with the token from the environment,
// stopped by SIGTERM.
HTTP_TEST(mcp_http_cli)
{
    int err[2];
    if (::pipe(err) != 0) {
        CHECK(false, "pipe");
        return;
    }
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_addopen(&fa, 0, "/dev/null", O_RDONLY, 0);
    posix_spawn_file_actions_adddup2(&fa, err[1], 2);
    posix_spawn_file_actions_addclose(&fa, err[0]);
    posix_spawn_file_actions_addclose(&fa, err[1]);
    std::vector<std::string> env_s;
    for (char** e = environ; *e; e++)
        if (!std::string_view(*e).starts_with("DATASCOPE_MCP_TOKEN=")) env_s.emplace_back(*e);
    env_s.emplace_back("DATASCOPE_MCP_TOKEN=from-env");
    std::vector<char*> envp;
    for (auto& s: env_s) envp.push_back(s.data());
    envp.push_back(nullptr);
    std::vector<std::string> argv_s{DATASCOPE_BINARY, "mcp", "--http", "--listen", "127.0.0.1:0"};
    std::vector<char*> argv;
    for (auto& s: argv_s) argv.push_back(s.data());
    argv.push_back(nullptr);
    pid_t pid{};
    int rc = posix_spawn(&pid, DATASCOPE_BINARY, &fa, nullptr, argv.data(), envp.data());
    posix_spawn_file_actions_destroy(&fa);
    ::close(err[1]);
    CHECK(rc == 0, "datascope mcp --http started");
    if (rc != 0) return;

    // Its first stderr line names the port; read on a thread (it blocks).
    std::string line;
    std::thread reader([&] {
        char ch;
        while (::read(err[0], &ch, 1) == 1 && ch != '\n') line += ch;
    });
    reader.join();
    note("the child said: " + line);
    auto at = line.find("http://127.0.0.1:");
    CHECK(at != std::string::npos, "the listener is announced");
    uint16_t port = 0;
    if (at != std::string::npos) port = static_cast<uint16_t>(std::atoi(line.c_str() + at + 17));
    if (port) {
        McpClient c(port);
        CHECK(c.modern("tools/list").status == 401, "the token from DATASCOPE_MCP_TOKEN is required");
        c.token = "from-env";
        CHECK(c.modern("tools/list").status == 200, "with the token: 200");
        CHECK(c.initialize().status == 200 && !c.session.empty(), "initialize");
        auto q = c.legacy_tool("query", R"({"sql":"SELECT 40 + 2"})");
        CHECK(contains(tool_text(q), "42"), "a query");
    }
    ::kill(pid, SIGTERM);
    int status = 0;
    std::thread waiter([&] {::waitpid(pid, &status, 0);});
    waiter.join();
    ::close(err[0]);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0, "SIGTERM stops it with status 0");
}
