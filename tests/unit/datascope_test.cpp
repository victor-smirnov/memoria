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

// The datascope tool: JSON reading (Writ text_parse) and writing, output formats, the
// shell, and the MCP server driven over streams.

#include <memoria/datascope/json.hpp>
#include <memoria/datascope/mcp.hpp>
#include <memoria/datascope/shell.hpp>

#include <catch2/catch_test_macros.hpp>

#include <cmath>
#include <limits>
#include <sstream>
#include <string>
#include <vector>

using namespace memoria::datascope;
using memoria::introspect::Bytes;
using memoria::introspect::Value;
using logos::writ::Object;

namespace {

Object parse_ok(const std::string& text, JsonDoc& keep) {
    std::string err;
    auto d = parse_json(text, &err);
    INFO(text << ": " << err);
    REQUIRE(d);
    keep = std::move(*d);
    return keep.root();
}

bool parses(const std::string& text) { return parse_json(text).has_value(); }

std::string roundtrip(const std::string& text) {
    JsonDoc d;
    auto o = parse_ok(text, d);
    JsonWriter w;
    w.value(o);
    return w.take();
}

Session demo_session(std::size_t nodes = 50) {
    SessionOptions so;
    so.demo = true;
    so.demo_params.nodes = nodes;
    so.stores = false;   // the synthetic relations alone (store_relations_test has the stores)
    return Session(so);
}

}

TEST_CASE("datascope.json_parse_reads_json", "[datascope]") {
    JsonDoc d;
    CHECK(parse_ok("null", d).is_null());
    CHECK(parse_ok("true", d).as_bool() == true);
    CHECK(parse_ok("false", d).as_bool() == false);
    CHECK(parse_ok("0", d).as_i64() == 0);
    CHECK(parse_ok("-17", d).as_i64() == -17);
    CHECK(parse_ok("9223372036854775807", d).as_i64() == std::numeric_limits<std::int64_t>::max());
    CHECK(parse_ok("-9223372036854775808", d).as_i64() == std::numeric_limits<std::int64_t>::min());
    CHECK(parse_ok("36028797018963968", d).as_i64() == 36028797018963968);   // beyond i56: boxed
    CHECK(parse_ok("1.5", d).as_f64() == 1.5);
    CHECK(parse_ok("1e3", d).as_f64() == 1000.0);
    CHECK(parse_ok("-1.25E-2", d).as_f64() == -0.0125);
    CHECK(parse_ok("1.0", d).is_float());
    CHECK(parse_ok("\"a\\\"b\\\\c\\/d\\n\\t\\r\\b\\f\"", d).as_str() == "a\"b\\c/d\n\t\r\b\f");
    CHECK(parse_ok("\"\\u00e9\\u0041\"", d).as_str() == "\xc3\xa9" "A");
    CHECK(parse_ok("\"\\u0000x\"", d).as_str() == std::string_view("\0x", 2));
    CHECK(parse_ok("\"\\ud83d\\ude00\"", d).as_str() == "\xf0\x9f\x98\x80");   // a surrogate pair
    CHECK(parse_ok("\"\xc3\xa9\"", d).as_str() == "\xc3\xa9");                  // raw UTF-8

    auto o = parse_ok(" {\"a\": 1, \"b\": [1, 2, {\"c\": null}], \"e\": {}} \n", d);
    REQUIRE(o.is_map());
    CHECK(o.get("a")->as_i64() == 1);
    CHECK(o.get("b")->size() == 3);
    CHECK(o.get("b")->at(2)->get("c")->is_null());   // a present null
    CHECK_FALSE(o.get("zz"));                         // an absent key
    CHECK(o.get("e")->is_map());
    CHECK(parse_ok("[]", d).is_array());

    // Malformed JSON is refused.
    for (auto bad: {"", "{", "[1,]", "{\"a\":1,}", "+1", ".5", "1.", "\"\\x41\"", "\"tab\there\"", "1 2", "\"\\ud83d\"", "{\"a\" 1}", "tru"})
        CHECK_FALSE(parses(bad));

    // Where text_parse differs from strict JSON (SDN is a superset): leading zeros,
    // unquoted keys and NaN are accepted, an overflowing exponent reads as infinity, and a
    // repeated key is an error. None of these occurs in a JSON-RPC message from a client.
    CHECK(parse_ok("01", d).as_i64() == 1);
    CHECK(parse_ok("{a: 1}", d).get("a")->as_i64() == 1);
    CHECK(std::isnan(*parse_ok("NaN", d).as_f64()));
    CHECK(std::isinf(*parse_ok("1e400", d).as_f64()));
    CHECK_FALSE(parses("{\"a\":1,\"a\":2}"));
}

TEST_CASE("datascope.json_writer", "[datascope]") {
    CHECK(json_quote("plain") == "\"plain\"");
    CHECK(json_quote("q\"b\\") == "\"q\\\"b\\\\\"");
    CHECK(json_quote("\n\r\t\b\f") == "\"\\n\\r\\t\\b\\f\"");
    CHECK(json_quote(std::string_view("\x01\x1f\0", 3)) == "\"\\u0001\\u001f\\u0000\"");
    CHECK(json_quote("\xc3\xa9\xf0\x9f\x98\x80") == "\"\xc3\xa9\xf0\x9f\x98\x80\"");   // valid UTF-8 kept
    CHECK(json_quote("a\xff" "b") == "\"a\xef\xbf\xbd" "b\"");                         // invalid byte: U+FFFD
    CHECK(json_quote("\xc3") == "\"\xef\xbf\xbd\"");                                    // truncated sequence
    CHECK(json_quote("\xed\xa0\x80") == "\"\xef\xbf\xbd\xef\xbf\xbd\xef\xbf\xbd\"");    // encoded surrogate
    CHECK(json_quote("\xc0\xaf") == "\"\xef\xbf\xbd\xef\xbf\xbd\"");                    // overlong

    JsonWriter w;
    w.begin_object()
        .key("a").value(1)
        .key("b").begin_array().value(true).null().value(2.5).value(std::nan("")).value(INFINITY).end_array()
        .key("c").begin_object().end_object()
        .key("d").value(Value(Bytes{0xde, 0xad}))
        .key("e").value(Value::identifier("n1"))
        .end_object();
    CHECK(w.str() == R"({"a":1,"b":[true,null,2.5,null,null],"c":{},"d":"dead","e":"n1"})");

    CHECK(roundtrip(R"({"x":[1,-2,0.5,"s\n",null,false,{}]})") == R"({"x":[1,-2,0.5,"s\n",null,false,{}]})");
    CHECK(roundtrip("9223372036854775808") == "9223372036854775808");   // u64
}

TEST_CASE("datascope.output_formats", "[datascope]") {
    std::vector<std::string> cols = {"id", "name", "x", "x"};
    std::vector<std::vector<Value>> rows = {
        {Value(1), Value("a,b"), Value(), Value(1.5)},
        {Value(22), Value("say \"hi\"\nnow"), Value(Bytes{1}), Value(-3)},
    };
    auto render = [&](Format f) {
        std::ostringstream out;
        auto p = make_printer(f, out);
        p->columns(cols);
        for (auto& r: rows) p->row(r);
        p->end();
        return out.str();
    };
    CHECK(render(Format::table) ==
          "id  name           x      x\n"
          "--  -------------  -----  ---\n"
          " 1  a,b            NULL   1.5\n"
          "22  say \"hi\"\\nnow  x'01'   -3\n"
          "(2 rows)\n");
    CHECK(render(Format::jsonl) ==
          "{\"id\":1,\"name\":\"a,b\",\"x\":null,\"x:2\":1.5}\n"
          "{\"id\":22,\"name\":\"say \\\"hi\\\"\\nnow\",\"x\":\"01\",\"x:2\":-3}\n");
    CHECK(render(Format::csv) ==
          "id,name,x,x\r\n"
          "1,\"a,b\",,1.5\r\n"
          "22,\"say \"\"hi\"\"\nnow\",x'01',-3\r\n");
}

TEST_CASE("datascope.shell", "[datascope]") {
    auto s = demo_session(20);
    std::istringstream in(
        ".tables\n"
        "SELECT id, label\n"
        "  FROM tnodes WHERE id = 3;\n"
        ".mode csv\n"
        "SELECT count(*) AS n FROM tnodes; SELECT 'x' AS y;\n"
        ".mode jsonl\n"
        "SELECT id FROM tnodes WHERE parent_id IS NULL;\n"
        "SELECT * FROM nope;\n"
        "open a=/tmp/x.mma\n"
        "open broken\n"
        ".schema trange\n"
        ".bogus\n"
        "SELECT 1 AS last\n");   // no ';' at end of input: still run
    std::ostringstream out, err;
    int failures = run_shell(s, in, out, err);
    CHECK(failures == 4);
    CHECK(out.str() ==
          "tnodes\nedges\ntrange\n"
          "id  label\n--  --------\n 3  harbor-3\n(1 row)\n"
          "n\r\n20\r\n"
          "y\r\nx\r\n"
          "{\"id\":0}\n"
          "trange: Synthetic integer range: count rows from start; start and count must be bound.\n"
          "  start  integer     First value (bound).\n"
          "  count  integer     Number of rows, at most 1000000 (bound).\n"
          "  value  integer     start, start + 1, ...\n"
          "  access patterns:\n"
          "    {start, count}  cost 10, rows 10\n"
          "{\"last\":1}\n");
    auto e = err.str();
    CHECK((e.find("no such table: nope") != std::string::npos || e.find("relation \"nope\" does not exist") != std::string::npos));
    CHECK(e.find("not available") != std::string::npos);
    CHECK(e.find("expected <name>=<path>") != std::string::npos);
    CHECK(e.find("unknown command .bogus") != std::string::npos);
}

namespace {

struct Rpc {
    Session session = demo_session(50);
    McpServer server{session};
    JsonDoc doc;

    // The response to `msg`, parsed; REQUIREs a response.
    Object call(const std::string& msg) {
        auto r = server.handle(msg);
        INFO(msg);
        REQUIRE(r);
        CHECK(r->find('\n') == std::string::npos);
        return parse_ok(*r, doc);
    }

    // tools/call `name` with `args` (JSON); returns the result object.
    Object tool(const std::string& name, const std::string& args, int id = 9) {
        auto r = call(R"({"jsonrpc":"2.0","id":)" + std::to_string(id) + R"(,"method":"tools/call","params":{"name":")" + name +
                      R"(","arguments":)" + args + "}}");
        REQUIRE(r.get("result"));
        return *r.get("result");
    }

    // The text of a tool result, and whether it is an error.
    static std::string text(const Object& result) { return std::string(*result.get("content")->at(0)->get("text")->as_str()); }
    static bool is_error(const Object& result) { return *result.get("isError")->as_bool(); }
};

}

TEST_CASE("datascope.is_complete_lexes_postgresql_quotes", "[datascope]") {
    // M-R20 (M-R10's open item): a ';' inside $$..$$, after \' in E'..', or
    // in a nested comment does not end the statement.
    using memoria::datascope::is_complete;
    CHECK(is_complete("SELECT 1;"));
    CHECK_FALSE(is_complete("SELECT 1"));
    CHECK_FALSE(is_complete("SELECT $$a;"));
    CHECK(is_complete("SELECT $$a;b$$;"));
    CHECK_FALSE(is_complete("SELECT $f$ $$; $f$"));
    CHECK(is_complete("SELECT $f$ $$; $f$;"));
    CHECK(is_complete("SELECT $1;"));
    CHECK(is_complete("SELECT a$b, 1;"));
    CHECK_FALSE(is_complete("SELECT E'it\\';"));
    CHECK(is_complete("SELECT E'it\\'s';"));
    CHECK(is_complete("SELECT e'a\\\\';"));
    CHECK(is_complete("SELECT 'it''s';"));
    CHECK(is_complete("SELECT 'a\\';"));       // a plain string: no escapes
    CHECK_FALSE(is_complete("SELECT 1; /* a /* b */ ;"));
    CHECK(is_complete("SELECT 1 /* a /* b */ c */;"));
    CHECK(is_complete("SELECT 1; -- c;\n"));
}

TEST_CASE("datascope.mcp_protocol", "[datascope]") {
    Rpc rpc;

    auto init = rpc.call(R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2025-06-18","capabilities":{},"clientInfo":{"name":"t","version":"1"}}})");
    CHECK(init.get("jsonrpc")->as_str() == "2.0");
    CHECK(init.get("id")->as_i64() == 1);
    auto res = *init.get("result");
    CHECK(res.get("protocolVersion")->as_str() == "2025-06-18");
    CHECK(res.get("capabilities")->get("tools")->is_map());
    CHECK(res.get("serverInfo")->get("name")->as_str() == "datascope");
    CHECK(res.get("serverInfo")->get("version")->is_string());
    CHECK(res.get("instructions")->is_string());

    // An unknown version gets the newest legacy one (initialize is legacy).
    auto init2 = rpc.call(R"({"jsonrpc":"2.0","id":"s1","method":"initialize","params":{"protocolVersion":"1999-01-01"}})");
    CHECK(init2.get("id")->as_str() == "s1");
    CHECK(init2.get("result")->get("protocolVersion")->as_str() == McpServer::legacy_versions()[0]);
    CHECK(McpServer::legacy_versions()[0] == "2025-11-25");

    // Notifications and client responses get no response.
    CHECK_FALSE(rpc.server.handle(R"({"jsonrpc":"2.0","method":"notifications/initialized"})"));
    CHECK_FALSE(rpc.server.handle(R"({"jsonrpc":"2.0","method":"notifications/cancelled","params":{"requestId":3}})"));
    CHECK_FALSE(rpc.server.handle(R"({"jsonrpc":"2.0","method":"some/unknown"})"));
    CHECK_FALSE(rpc.server.handle(R"({"jsonrpc":"2.0","id":5,"result":{}})"));

    auto ping = rpc.call(R"({"jsonrpc":"2.0","id":2,"method":"ping"})");
    CHECK(ping.get("result")->is_map());
    CHECK(ping.get("result")->size() == 0);

    auto list = rpc.call(R"({"jsonrpc":"2.0","id":3,"method":"tools/list"})");
    auto tools = *list.get("result")->get("tools");
    std::vector<std::string> names;
    for (std::uint64_t i = 0; i < tools.size(); i++) {
        auto t = *tools.at(i);
        names.emplace_back(*t.get("name")->as_str());
        CHECK(t.get("description")->is_string());
        auto schema = *t.get("inputSchema");
        CHECK(schema.get("type")->as_str() == "object");
        CHECK(schema.get("properties")->is_map());
    }
    CHECK(names == std::vector<std::string>{"query", "schema", "open_store", "close_store", "list_stores", "dump_block", "check"});

    auto code = [&](const std::string& msg) { return *rpc.call(msg).get("error")->get("code")->as_i64(); };
    CHECK(code("{not json") == -32700);
    CHECK(rpc.call("{not json").get("id")->is_null());
    CHECK(code(R"([{"jsonrpc":"2.0","id":1,"method":"ping"}])") == -32600);
    CHECK(code(R"("hello")") == -32600);
    CHECK(code(R"({"id":4,"method":"ping"})") == -32600);                          // no jsonrpc
    CHECK(code(R"({"jsonrpc":"1.0","id":4,"method":"ping"})") == -32600);
    CHECK(code(R"({"jsonrpc":"2.0","id":4})") == -32600);                          // no method
    CHECK(code(R"({"jsonrpc":"2.0","id":4,"method":7})") == -32600);
    CHECK(code(R"({"jsonrpc":"2.0","id":{"x":1},"method":"ping"})") == -32600);
    CHECK(code(R"({"jsonrpc":"2.0","id":4,"method":"resources/list"})") == -32601);
    CHECK(code(R"({"jsonrpc":"2.0","id":4,"method":"ping","params":[1]})") == -32602);
    CHECK(code(R"({"jsonrpc":"2.0","id":4,"method":"tools/call","params":{}})") == -32602);
    CHECK(code(R"({"jsonrpc":"2.0","id":4,"method":"tools/call","params":{"name":"nope"}})") == -32602);
    CHECK(code(R"({"jsonrpc":"2.0","id":4,"method":"tools/call","params":{"name":"query","arguments":[1]}})") == -32602);
    CHECK(rpc.call(R"({"jsonrpc":"2.0","id":4,"method":"resources/list"})").get("id")->as_i64() == 4);
}

// Revision 2026-07-28: no initialize; each request carries its version and the
// client's capabilities in _meta, and results carry resultType and serverInfo.
TEST_CASE("datascope.mcp_modern", "[datascope]") {
    Rpc rpc;
    const std::string meta = R"("_meta":{"io.modelcontextprotocol/protocolVersion":"2026-07-28","io.modelcontextprotocol/clientCapabilities":{}})";

    auto disc = rpc.call(R"({"jsonrpc":"2.0","id":1,"method":"server/discover","params":{)" + meta + "}}");
    auto res = *disc.get("result");
    CHECK(res.get("resultType")->as_str() == "complete");
    CHECK(res.get("supportedVersions")->at(0)->as_str() == "2026-07-28");
    CHECK(res.get("supportedVersions")->size() == McpServer::protocol_versions().size());
    CHECK(res.get("capabilities")->get("tools")->is_map());
    CHECK(res.get("_meta")->get("io.modelcontextprotocol/serverInfo")->get("name")->as_str() == "datascope");
    CHECK(res.get("ttlMs")->as_i64() > 0);
    CHECK(res.get("cacheScope")->as_str() == "private");

    auto list = rpc.call(R"({"jsonrpc":"2.0","id":2,"method":"tools/list","params":{)" + meta + "}}");
    CHECK(list.get("result")->get("resultType")->as_str() == "complete");
    CHECK(list.get("result")->get("tools")->size() == 7);
    CHECK(list.get("result")->get("cacheScope")->as_str() == "private");

    auto call = rpc.call(R"({"jsonrpc":"2.0","id":3,"method":"tools/call","params":{"name":"query","arguments":{"sql":"SELECT 6 * 7 AS x"},)" + meta + "}}");
    auto cr = *call.get("result");
    CHECK(cr.get("resultType")->as_str() == "complete");
    CHECK(*cr.get("isError")->as_bool() == false);
    CHECK(cr.get("content")->at(0)->get("text")->as_str() == R"({"columns":["x"],"rows":[[42]],"row_count":1,"truncated":false})");
    CHECK(cr.get("_meta")->get("io.modelcontextprotocol/serverInfo")->is_map());

    // Errors: an unknown version lists the supported ones; missing capabilities
    // are invalid params; initialize and ping are not modern methods.
    auto bad = rpc.call(R"({"jsonrpc":"2.0","id":4,"method":"tools/list","params":{"_meta":{"io.modelcontextprotocol/protocolVersion":"1900-01-01","io.modelcontextprotocol/clientCapabilities":{}}}})");
    CHECK(bad.get("error")->get("code")->as_i64() == -32022);
    CHECK(bad.get("error")->get("data")->get("requested")->as_str() == "1900-01-01");
    CHECK(bad.get("error")->get("data")->get("supported")->at(0)->as_str() == "2026-07-28");
    auto nocaps = rpc.call(R"({"jsonrpc":"2.0","id":5,"method":"tools/list","params":{"_meta":{"io.modelcontextprotocol/protocolVersion":"2026-07-28"}}})");
    CHECK(nocaps.get("error")->get("code")->as_i64() == -32602);
    CHECK(rpc.call(R"({"jsonrpc":"2.0","id":6,"method":"ping","params":{)" + meta + "}}").get("error")->get("code")->as_i64() == -32601);
    CHECK(rpc.call(R"({"jsonrpc":"2.0","id":7,"method":"initialize","params":{)" + meta + "}}").get("error")->get("code")->as_i64() == -32601);

    // A legacy version in _meta is a legacy request: no resultType.
    auto legacy = rpc.call(R"({"jsonrpc":"2.0","id":8,"method":"ping","params":{"_meta":{"io.modelcontextprotocol/protocolVersion":"2025-11-25"}}})");
    CHECK(legacy.get("result")->size() == 0);

    // The era rules and the HTTP statuses the protocol layer gives.
    auto body = parse_mcp_body(R"({"jsonrpc":"2.0","id":9,"method":"nope","params":{)" + meta + "}}");
    REQUIRE(body.messages.size() == 1);
    CHECK(era_of(body.messages[0]) == McpEra::modern);
    McpPeer peer;
    auto r = McpServer::dispatch(body.messages[0], McpEra::modern, rpc.session, peer, {});
    CHECK(r.http_status == 404);
    auto nometa = parse_mcp_body(R"({"jsonrpc":"2.0","id":10,"method":"tools/list"})");
    CHECK(era_of(nometa.messages[0]) == McpEra::legacy);
    CHECK(McpServer::dispatch(nometa.messages[0], McpEra::modern, rpc.session, peer, {}).http_status == 400);
    auto note = parse_mcp_body(R"({"jsonrpc":"2.0","method":"notifications/initialized"})");
    auto nr = McpServer::dispatch(note.messages[0], McpEra::legacy, rpc.session, peer, {});
    CHECK_FALSE(nr.body);
    CHECK(nr.http_status == 202);
    CHECK(peer.initialized);
}

// JSON-RPC batches exist only in 2025-03-26: a conversation that negotiated it
// gets an array of the responses, any other a single error.
TEST_CASE("datascope.mcp_batch", "[datascope]") {
    Rpc rpc;
    const std::string batch = R"([{"jsonrpc":"2.0","id":1,"method":"ping"},{"jsonrpc":"2.0","method":"notifications/initialized"},)"
                              R"({"jsonrpc":"2.0","id":2,"method":"tools/call","params":{"name":"query","arguments":{"sql":"SELECT 1 AS one"}}},)"
                              R"(42,{"jsonrpc":"2.0","id":3,"method":"initialize","params":{}}])";
    CHECK(rpc.call(batch).get("error")->get("code")->as_i64() == -32600);

    rpc.call(R"({"jsonrpc":"2.0","id":0,"method":"initialize","params":{"protocolVersion":"2025-03-26"}})");
    auto out = rpc.call(batch);
    REQUIRE(out.is_array());
    REQUIRE(out.size() == 4);
    CHECK(out.at(0)->get("id")->as_i64() == 1);
    CHECK(out.at(0)->get("result")->is_map());
    CHECK(out.at(1)->get("id")->as_i64() == 2);
    CHECK(out.at(1)->get("result")->get("content")->at(0)->get("text")->as_str() ==
          R"({"columns":["one"],"rows":[[1]],"row_count":1,"truncated":false})");
    CHECK(out.at(2)->get("error")->get("code")->as_i64() == -32600);      // 42
    CHECK(out.at(3)->get("id")->as_i64() == 3);                           // initialize
    CHECK(out.at(3)->get("error")->get("code")->as_i64() == -32600);

    // Only notifications: no response at all; an empty batch is invalid.
    CHECK_FALSE(rpc.server.handle(R"([{"jsonrpc":"2.0","method":"notifications/initialized"}])"));
    CHECK(rpc.call("[]").get("error")->get("code")->as_i64() == -32600);
}

TEST_CASE("datascope.mcp_tools", "[datascope]") {
    Rpc rpc;
    JsonDoc d;

    auto r = rpc.tool("query", R"({"sql":"SELECT id, label, parent_id FROM tnodes WHERE id IN (0, 3) ORDER BY id"})");
    REQUIRE_FALSE(Rpc::is_error(r));
    auto q = parse_ok(Rpc::text(r), d);
    CHECK(Rpc::text(r) == R"({"columns":["id","label","parent_id"],"rows":[[0,"juniper-0",null],[3,"harbor-3",1]],"row_count":2,"truncated":false})");
    CHECK(q.get("row_count")->as_i64() == 2);

    // The default limit and an explicit one.
    auto big = parse_ok(Rpc::text(rpc.tool("query", R"({"sql":"SELECT value FROM trange WHERE start = 0 AND count = 1000"})")), d);
    CHECK(big.get("row_count")->as_i64() == 200);
    CHECK(big.get("truncated")->as_bool() == true);
    auto small = parse_ok(Rpc::text(rpc.tool("query", R"({"sql":"SELECT id FROM tnodes","limit":5})")), d);
    CHECK(small.get("rows")->size() == 5);
    CHECK(small.get("truncated")->as_bool() == true);
    auto exact = parse_ok(Rpc::text(rpc.tool("query", R"({"sql":"SELECT id FROM tnodes","limit":50})")), d);
    CHECK(exact.get("truncated")->as_bool() == false);

    // A recursive query.
    auto rec = parse_ok(Rpc::text(rpc.tool("query",
        R"({"sql":"WITH RECURSIVE sub(id) AS (SELECT 0 UNION ALL SELECT t.id FROM tnodes t JOIN sub ON t.parent_id = sub.id) SELECT count(*) FROM sub"})")), d);
    CHECK(rec.get("rows")->at(0)->at(0)->as_i64() == 50);

    // Statements without rows, and the last statement's result.
    auto multi = parse_ok(Rpc::text(rpc.tool("query", R"({"sql":"CREATE TEMP TABLE k(x integer); INSERT INTO k VALUES (1), (2); SELECT sum(x) AS s FROM k"})")), d);
    CHECK(multi.get("columns")->at(0)->as_str() == "s");
    CHECK(multi.get("rows")->at(0)->at(0)->as_i64() == 3);

    // Tool errors are results with isError, so the model can correct itself.
    auto bad_sql = rpc.tool("query", R"({"sql":"SELEC 1"})");
    CHECK(Rpc::is_error(bad_sql));
    CHECK(Rpc::text(bad_sql).find("SQL error") != std::string::npos);
    CHECK(Rpc::is_error(rpc.tool("query", R"({})")));
    CHECK(Rpc::is_error(rpc.tool("query", R"({"sql":"SELECT 1","limit":0})")));
    CHECK(Rpc::is_error(rpc.tool("query", R"({"sql":"SELECT * FROM trange"})")));   // columns must be bound

    auto schema = parse_ok(Rpc::text(rpc.tool("schema", "{}")), d);
    auto rels = *schema.get("relations");
    REQUIRE(rels.size() == 3);
    auto tn = *rels.at(0);
    CHECK(tn.get("name")->as_str() == "tnodes");
    CHECK(tn.get("columns")->at(1)->get("name")->as_str() == "parent_id");
    CHECK(tn.get("columns")->at(1)->get("type")->as_str() == "integer");
    CHECK(tn.get("columns")->at(1)->get("doc")->is_string());
    CHECK(tn.get("access_patterns")->at(1)->get("bound")->at(0)->as_str() == "parent_id");
    CHECK(rels.at(1)->get("columns")->at(1)->get("type")->as_str() == "identifier");
    auto one = parse_ok(Rpc::text(rpc.tool("schema", R"({"relation":"edges"})")), d);
    CHECK(one.get("relations")->size() == 1);
    CHECK(Rpc::is_error(rpc.tool("schema", R"({"relation":"nope"})")));

    for (auto name: {"open_store", "close_store", "list_stores", "dump_block", "check"}) {
        auto p = rpc.tool(name, R"({"name":"a","path":"/tmp/x","store":"a","block_id":"1"})");
        CHECK(Rpc::is_error(p));
        CHECK(Rpc::text(p).find("not available") != std::string::npos);
    }
}

TEST_CASE("datascope.mcp_serve_streams", "[datascope]") {
    auto s = demo_session(10);
    McpServer server(s);
    std::istringstream in(
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"protocolVersion\":\"2025-11-25\"}}\r\n"
        "\n"
        "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"}\n"
        "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/call\",\"params\":{\"name\":\"query\",\"arguments\":{\"sql\":\"SELECT count(*) AS n FROM tnodes\"}}}\n"
        "{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"ping\"}");
    std::ostringstream out;
    server.serve(in, out);
    std::vector<std::string> lines;
    std::istringstream res(out.str());
    for (std::string l; std::getline(res, l);) lines.push_back(l);
    REQUIRE(lines.size() == 3);
    CHECK(lines[0].find("\"protocolVersion\":\"2025-11-25\"") != std::string::npos);
    CHECK(lines[1] == R"({"jsonrpc":"2.0","id":2,"result":{"content":[{"type":"text","text":"{\"columns\":[\"n\"],\"rows\":[[10]],\"row_count\":1,\"truncated\":false}"}],"isError":false}})");
    CHECK(lines[2] == R"({"jsonrpc":"2.0","id":3,"result":{}})");
}
