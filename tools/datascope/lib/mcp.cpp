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

#include <memoria/datascope/json.hpp>
#include <memoria/datascope/mcp.hpp>

#include <memoria/core/tools/assert.hpp>

#include <array>
#include <atomic>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <exception>

#include <signal.h>
#include <unistd.h>

namespace memoria::datascope {

using logos::writ::MaybeObject;
using logos::writ::Object;

namespace {

using namespace mcp_error;

// Newest first. The modern revisions are stateless (per-request _meta); the
// legacy ones negotiate a version with initialize.
constexpr std::array<std::string_view, 5> all_versions = {"2026-07-28", "2025-11-25", "2025-06-18", "2025-03-26", "2024-11-05"};
constexpr std::span<const std::string_view> modern = std::span(all_versions).first(1);
constexpr std::span<const std::string_view> versions = std::span(all_versions).subspan(1);

// The one legacy revision with JSON-RPC batches.
constexpr std::string_view batch_version = "2025-03-26";

constexpr std::string_view meta_version_key = "io.modelcontextprotocol/protocolVersion";
constexpr std::string_view meta_capabilities_key = "io.modelcontextprotocol/clientCapabilities";

// How long a modern client may cache server/discover and tools/list: the tool
// set is fixed for the life of the process.
constexpr std::int64_t cache_ttl_ms = 3'600'000;

constexpr std::string_view server_version = "0.1.0";

#ifdef MEMORIA_DATASCOPE_ENGINE
#define DATASCOPE_DIALECT "PostgreSQL dialect, Memoria's SQL engine"
#else
#define DATASCOPE_DIALECT "SQLite dialect"
#endif

constexpr std::string_view instructions =
    "Datascope runs SQL (" DATASCOPE_DIALECT ") over introspection relations of Memoria stores. "
    "Open a store with open_store(name, path); the name is the store_id column of every store "
    "relation, and several stores can be open at once. Call schema first: it lists the relations, their columns with types and docs, and the access "
    "patterns, the column sets that make a lookup cheap. Bind those columns with = in joins and "
    "WITH RECURSIVE queries (each step then is a point lookup, not a scan). Every relation that is "
    "part of a hierarchy carries its parent's key. Query results are limited to `limit` rows "
    "(default 200); `truncated` says when there were more. Columns named error carry read "
    "errors as values, so a damaged object still shows as a row.";

std::string response(std::string_view id_json, std::string_view result_json) {
    JsonWriter w;
    w.begin_object().key("jsonrpc").value("2.0").key("id").raw(id_json).key("result").raw(result_json).end_object();
    return w.take();
}

std::string error_response(std::string_view id_json, int code, std::string_view message, std::string_view data_json = {}) {
    JsonWriter w;
    w.begin_object().key("jsonrpc").value("2.0").key("id").raw(id_json);
    w.key("error").begin_object().key("code").value(code).key("message").value(message);
    if (!data_json.empty()) w.key("data").raw(data_json);
    w.end_object();
    w.end_object();
    return w.take();
}

void write_versions(JsonWriter& w) {
    w.begin_array();
    for (auto v: all_versions) w.value(v);
    w.end_array();
}

// A result object as a modern request gets it: `resultType` first, the server's
// identity in `_meta` last. `result_json` is an object this file wrote.
std::string modern_result(std::string_view result_json) {
    std::string out = "{\"resultType\":\"complete\"";
    std::string_view inner = result_json.substr(1, result_json.size() - 2);
    if (!inner.empty()) {
        out += ',';
        out += inner;
    }
    JsonWriter w;
    w.begin_object().key("io.modelcontextprotocol/serverInfo").begin_object()
        .key("name").value("datascope")
        .key("title").value("Memoria Datascope")
        .key("version").value(server_version)
        .end_object().end_object();
    out += ",\"_meta\":";
    out += w.str();
    out += '}';
    return out;
}

std::string result_for(McpEra era, std::string_view id_json, std::string_view result_json) {
    return response(id_json, era == McpEra::modern ? modern_result(result_json) : std::string(result_json));
}

// The last gasp: what the terminate and fatal signal handlers write when the
// process dies in the middle of a request. handle() publishes the request's id
// (as JSON) here while it runs; the handlers read it. Ids longer than the buffer
// are given as null.
constexpr std::size_t inflight_id_capacity = 256;
char inflight_id[inflight_id_capacity];
std::atomic<std::size_t> inflight_id_len{0};   // 0: no request in flight
std::atomic<bool> last_gasp_written{false};
std::atomic<bool> last_gasp_on_stdout{true};
std::terminate_handler previous_terminate = nullptr;

class InFlight {
public:
    explicit InFlight(const std::string& id_json) noexcept {
        std::string_view id = id_json.size() < inflight_id_capacity ? std::string_view(id_json) : "null";
        std::memcpy(inflight_id, id.data(), id.size());
        inflight_id_len.store(id.size(), std::memory_order_release);
    }
    ~InFlight() noexcept { inflight_id_len.store(0, std::memory_order_release); }
    InFlight(const InFlight&) = delete;
    InFlight& operator=(const InFlight&) = delete;
};

void write_fd(int fd, std::string_view s) noexcept {
    while (!s.empty()) {
        auto n = ::write(fd, s.data(), s.size());
        if (n <= 0) return;
        s.remove_prefix(static_cast<std::size_t>(n));
    }
}

// Writes the error response to the request in flight, if there is one and no
// handler wrote it yet. `escaped_reason` must be valid inside a JSON string.
// Async-signal-safe: write(2) and atomics only.
void last_gasp(std::string_view escaped_reason) noexcept {
    if (last_gasp_written.exchange(true)) return;
    auto len = inflight_id_len.load(std::memory_order_acquire);
    if (len == 0) return;
    if (!last_gasp_on_stdout.load(std::memory_order_relaxed)) {
        write_fd(2, "datascope: the request in flight had id ");
        write_fd(2, std::string_view(inflight_id, len));
        write_fd(2, "\n");
        return;
    }
    write_fd(1, "{\"jsonrpc\":\"2.0\",\"id\":");
    write_fd(1, std::string_view(inflight_id, len));
    write_fd(1, ",\"error\":{\"code\":-32603,\"message\":\"datascope is terminating while handling this request: ");
    write_fd(1, escaped_reason);
    write_fd(1, "\"}}\n");
}

void fatal_signal_handler(int sig) {
    const char* name = sigabbrev_np(sig);
    write_fd(2, "datascope: fatal signal SIG");
    write_fd(2, name ? name : "?");
    write_fd(2, "\n");
    if (name) {
        char reason[32] = "signal SIG";
        std::strncat(reason, name, sizeof(reason) - std::strlen(reason) - 1);
        last_gasp(reason);
    }
    else last_gasp("fatal signal");
    ::signal(sig, SIG_DFL);
    ::raise(sig);
}

[[noreturn]] void terminate_handler() {
    std::string reason = "std::terminate()";
    if (auto ep = std::current_exception()) {
        try { std::rethrow_exception(ep); }
        catch (const std::exception& e) { reason += ", exception: "; reason += e.what(); }
        catch (...) { reason += ", unknown exception"; }
    }
    write_fd(2, "datascope: " + reason + "\n");
    JsonWriter w;
    w.value(reason);
    std::string quoted = w.take();   // "..." with the escapes
    last_gasp(std::string_view(quoted).substr(1, quoted.size() - 2));
    if (previous_terminate) previous_terminate();
    std::abort();
}

std::string tool_result(std::string_view text, bool is_error) {
    JsonWriter w;
    w.begin_object();
    w.key("content").begin_array().begin_object().key("type").value("text").key("text").value(text).end_object().end_array();
    w.key("isError").value(is_error);
    w.end_object();
    return w.take();
}

struct ToolDef {
    std::string_view name;
    std::string_view title;
    std::string_view description;
    std::string_view input_schema;   // JSON
    bool read_only;
};

constexpr ToolDef tools[] = {
    {"query", "Run SQL",
     "Run SQL (" DATASCOPE_DIALECT ", WITH RECURSIVE included) over the introspection relations. Returns "
     "JSON: {columns, rows (arrays in column order), row_count, truncated}. Several statements may "
     "be given; the result is the last one's.",
     R"({"type":"object","properties":{"sql":{"type":"string","description":"SQL text"},)"
     R"("limit":{"type":"integer","minimum":1,"maximum":10000,"default":200,"description":"At most this many rows are returned"}},)"
     R"("required":["sql"],"additionalProperties":false})",
     true},
    {"schema", "Relation schema",
     "The relations: name, description, columns (name, type, description) and access patterns "
     "(bound columns, cost, rows). Types: integer, real, text, bytes, identifier (text in SQL).",
     R"({"type":"object","properties":{"relation":{"type":"string","description":"Only this relation"}},"additionalProperties":false})",
     true},
    {"open_store", "Open a store",
     "Open a Memoria store file for inspection under a name, its store_id in every relation. The kind "
     "(swmr-cow, swmr-cowlite, oltp, lmdb, memory) is detected from the file. The store is read as it is on "
     "disk and never written. lock takes a shared lock on an SWMR store, which fails while a writer "
     "has it open; without it a live store can be inspected. Returns the store's name, path, kind and profile.",
     R"({"type":"object","properties":{"name":{"type":"string","description":"The store_id to use"},)"
     R"("path":{"type":"string","description":"The store file; for LMDB, the data file"},)"
     R"("lock":{"type":"boolean","default":false,"description":"Take a shared lock, SWMR only"}},)"
     R"("required":["name","path"],"additionalProperties":false})",
     false},
    {"close_store", "Close a store", "Close a store opened with open_store.",
     R"({"type":"object","properties":{"name":{"type":"string"}},"required":["name"],"additionalProperties":false})",
     false},
    {"list_stores", "List stores", "The stores opened for inspection: name, path, kind, profile, lock.",
     R"({"type":"object","properties":{},"additionalProperties":false})",
     true},
    {"dump_block", "Dump a node",
     "The text dump of one B-tree node of an open store (the node_dump relation): a first line naming the "
     "block, its snapshot and container, then the dump. Without snapshot_id the node is read in the first "
     "snapshot of the history that has it. block_id is a block id or a block UID as nodes.block_id and "
     "nodes.block_uid give them; on a memory store only the UID is the same in every load of the file.",
     R"({"type":"object","properties":{"store":{"type":"string","description":"The store_id"},)"
     R"("block_id":{"type":"string","description":"The block id or block UID, e.g. COW<{1|...}>"},)"
     R"("snapshot_id":{"type":"string","description":"Read the node in this snapshot"}},)"
     R"("required":["store","block_id"],"additionalProperties":false})",
     true},
    {"check", "Check a store",
     "Run the consistency checks of a store, one snapshot of it, or one container in a snapshot (the "
     "checks relation). Returns {store, snapshot_id, ctr_id, findings: [{snapshot_id, ctr_id, severity, "
     "message}], count, truncated}; no findings means the checks passed. A whole-store check reads every "
     "snapshot and can take a while on a large store.",
     R"({"type":"object","properties":{"store":{"type":"string","description":"The store_id"},)"
     R"("snapshot_id":{"type":"string","description":"Only this snapshot"},)"
     R"("ctr_id":{"type":"string","description":"Only this container; needs snapshot_id"}},)"
     R"("required":["store"],"additionalProperties":false})",
     true},
};

std::string tools_list_json(McpEra era) {
    JsonWriter w;
    w.begin_object();
    if (era == McpEra::modern) w.key("ttlMs").value(cache_ttl_ms).key("cacheScope").value("private");
    w.key("tools").begin_array();
    for (auto& t: tools) {
        w.begin_object();
        w.key("name").value(t.name);
        w.key("title").value(t.title);
        w.key("description").value(t.description);
        w.key("inputSchema").raw(t.input_schema);
        w.key("annotations").begin_object().key("readOnlyHint").value(t.read_only).end_object();
        w.end_object();
    }
    w.end_array().end_object();
    return w.take();
}

std::optional<std::string_view> str_field(const Object& o, std::string_view key) {
    if (auto v = o.get(key)) return v->as_str();
    return std::nullopt;
}

// A tool's failure the model can act on (isError), as opposed to a protocol error.
struct ToolError {
    std::string message;
};

std::string run_query(Session& s, const McpOptions& opts, const Object& args) {
    auto sql = str_field(args, "sql");
    if (!sql) throw ToolError{"query: the argument sql (a string) is required"};
    std::size_t limit = opts.default_limit;
    if (auto l = args.get("limit"); l && !l->is_null()) {
        auto i = l->as_i64();
        if (!i || *i < 1) throw ToolError{"query: limit must be a positive integer"};
        limit = std::min<std::size_t>(static_cast<std::size_t>(*i), opts.max_limit);
    }
    std::vector<ResultSet> results;
    try {
        results = s.db().run(*sql, limit);
    }
    catch (const std::exception& e) {
        throw ToolError{std::string("SQL error: ") + e.what()};
    }
    JsonWriter w;
    w.begin_object();
    w.key("columns").begin_array();
    if (!results.empty())
        for (auto& c: results.back().columns) w.value(c);
    w.end_array();
    w.key("rows").begin_array();
    if (!results.empty())
        for (auto& r: results.back().rows) {
            w.begin_array();
            for (auto& v: r) w.value(v);
            w.end_array();
        }
    w.end_array();
    w.key("row_count").value(static_cast<std::uint64_t>(results.empty() ? 0 : results.back().rows.size()));
    w.key("truncated").value(!results.empty() && results.back().truncated);
    w.end_object();
    return w.take();
}

std::string run_schema(Session& s, const Object& args) {
    auto only = str_field(args, "relation");
    if (args.get("relation") && !only) throw ToolError{"schema: relation must be a string"};
    if (only && !s.catalog().find(*only)) throw ToolError{"schema: no relation named " + std::string(*only)};
    JsonWriter w;
    w.begin_object().key("relations").begin_array();
    for (auto& r: s.catalog().relations()) {
        if (only && r->name() != *only) continue;
        w.begin_object();
        w.key("name").value(r->name());
        w.key("doc").value(r->doc());
        w.key("columns").begin_array();
        for (auto& c: r->columns()) {
            w.begin_object();
            w.key("name").value(c.name);
            w.key("type").value(introspect::to_string(c.type));
            w.key("doc").value(c.doc);
            w.end_object();
        }
        w.end_array();
        w.key("access_patterns").begin_array();
        for (auto& p: r->access_patterns()) {
            w.begin_object().key("bound").begin_array();
            for (auto i: p.bound.indices()) w.value(r->columns()[i].name);
            w.end_array();
            w.key("cost").value(p.cost).key("rows").value(p.rows);
            w.end_object();
        }
        w.end_array();
        w.end_object();
    }
    w.end_array().end_object();
    return w.take();
}


void write_store(JsonWriter& w, const StoreInfo& st) {
    w.begin_object();
    w.key("name").value(st.name);
    w.key("path").value(st.path);
    w.key("kind").value(st.kind);
    w.key("profile").value(st.profile);
    w.key("lock").value(st.shared_lock);
    w.end_object();
}

void require_stores(const Session& s, std::string_view tool) {
    if (!s.has_stores()) throw ToolError{std::string(tool) + ": " + std::string(stores_not_available())};
}

std::string run_open_store(Session& s, const Object& args) {
    require_stores(s, "open_store");
    auto n = str_field(args, "name");
    auto p = str_field(args, "path");
    if (!n || !p) throw ToolError{"open_store: the arguments name and path (strings) are required"};
    bool lock = false;
    if (auto l = args.get("lock"); l && !l->is_null()) {
        auto b = l->as_bool();
        if (!b) throw ToolError{"open_store: lock must be a boolean"};
        lock = *b;
    }
    StoreInfo info;
    try {
        info = s.open_store(*n, *p, lock);
    }
    catch (const std::exception& e) {
        throw ToolError{std::string("open_store: ") + e.what()};
    }
    JsonWriter w;
    write_store(w, info);
    return w.take();
}

std::string run_close_store(Session& s, const Object& args) {
    require_stores(s, "close_store");
    auto n = str_field(args, "name");
    if (!n) throw ToolError{"close_store: the argument name (a string) is required"};
    try {
        s.close_store(*n);
    }
    catch (const std::exception& e) {
        throw ToolError{std::string("close_store: ") + e.what()};
    }
    return "closed " + std::string(*n);
}

std::string run_list_stores(Session& s) {
    require_stores(s, "list_stores");
    JsonWriter w;
    w.begin_object().key("stores").begin_array();
    for (auto& st: s.stores()) write_store(w, st);
    w.end_array().end_object();
    return w.take();
}

std::string run_dump_block(Session& s, const Object& args) {
    require_stores(s, "dump_block");
    auto store = str_field(args, "store");
    if (!store) throw ToolError{"dump_block: the argument store (a string) is required"};
    auto block = str_field(args, "block_id");
    if (!block) throw ToolError{"dump_block: the argument block_id (a string) is required"};
    std::optional<std::string_view> snapshot;
    if (auto v = args.get("snapshot_id"); v && !v->is_null()) {
        auto t = v->as_str();
        if (!t) throw ToolError{"dump_block: snapshot_id must be a string"};
        snapshot = *t;
    }
    try {
        auto d = s.dump_block(*store, *block, snapshot);
        return "block " + d.block_id + " (uid " + d.block_uid + ") in snapshot " + d.snapshot_id + ", container " + d.ctr_id + "\n" + d.text;
    }
    catch (const std::exception& e) {
        std::string m = e.what();
        throw ToolError{m.starts_with("dump_block: ") ? m : "dump_block: " + m};
    }
}

// Reads the checks relation with the store, snapshot and container bound.
std::string run_check(Session& s, const McpOptions& opts, const Object& args) {
    require_stores(s, "check");
    auto store = str_field(args, "store");
    if (!store) throw ToolError{"check: the argument store (a string) is required"};
    auto field = [&](std::string_view key) -> std::optional<std::string_view> {
        auto v = args.get(key);
        if (!v || v->is_null()) return std::nullopt;
        auto t = v->as_str();
        if (!t) throw ToolError{"check: " + std::string(key) + " must be a string"};
        return *t;
    };
    auto snapshot = field("snapshot_id");
    auto ctr = field("ctr_id");
    if (ctr && !snapshot) throw ToolError{"check: ctr_id needs snapshot_id (a container is checked in one snapshot)"};

    bool open = false;
    for (auto& st: s.stores())
        if (st.name == *store) open = true;
    if (!open) throw ToolError{"check: no store named " + std::string(*store) + " is open (open_store first)"};

    auto rel = s.catalog().get("checks");
    if (!rel) throw ToolError{"check: the checks relation is missing"};
    introspect::Bindings b;
    b.bind(0, introspect::Value(std::string(*store)));
    if (snapshot) b.bind(1, introspect::Value::identifier(*snapshot));
    if (ctr) b.bind(2, introspect::Value::identifier(*ctr));

    JsonWriter w;
    w.begin_object();
    w.key("store").value(*store);
    w.key("snapshot_id");
    if (snapshot) w.value(*snapshot); else w.null();
    w.key("ctr_id");
    if (ctr) w.value(*ctr); else w.null();
    w.key("findings").begin_array();
    std::uint64_t count = 0;
    bool truncated = false;
    try {
        auto cur = rel->open_filtered(b);
        while (cur->next()) {
            if (count == opts.max_limit) {
                truncated = true;
                break;
            }
            count++;
            w.begin_object();
            w.key("snapshot_id").value(cur->column(1));
            w.key("ctr_id").value(cur->column(2));
            w.key("severity").value(cur->column(4));
            w.key("message").value(cur->column(5));
            w.end_object();
        }
    }
    catch (const std::exception& e) {
        throw ToolError{std::string("check: ") + e.what()};
    }
    w.end_array();
    w.key("count").value(count);
    w.key("truncated").value(truncated);
    w.end_object();
    return w.take();
}

McpMessage invalid(std::string error_json) {
    McpMessage m;
    m.kind = McpMessage::Kind::invalid;
    m.error_json = std::move(error_json);
    return m;
}

// One element of a body: an object that should be a JSON-RPC message.
McpMessage parse_message(const Object& root) {
    if (!root.is_map()) return invalid(error_response("null", invalid_request, "Invalid Request: not an object"));

    McpMessage m;
    MaybeObject id = root.get("id");
    if (id) {
        if (!id->as_str() && !id->as_i64())
            return invalid(error_response("null", invalid_request, "Invalid Request: id must be a string or an integer"));
        JsonWriter w;
        w.value(*id);
        m.id_json = w.take();
    }

    auto method = root.get("method");
    if (!method) {
        // A response from the client (to a request this server never sends).
        if (root.get("result") || root.get("error")) {
            m.kind = McpMessage::Kind::response;
            return m;
        }
        return invalid(error_response(m.id_json, invalid_request, "Invalid Request: no method"));
    }
    auto jsonrpc = str_field(root, "jsonrpc");
    if (!jsonrpc || *jsonrpc != "2.0") return invalid(error_response(m.id_json, invalid_request, "Invalid Request: jsonrpc must be \"2.0\""));
    auto name = method->as_str();
    if (!name) return invalid(error_response(m.id_json, invalid_request, "Invalid Request: method must be a string"));
    m.method = std::string(*name);

    if (auto p = root.get("params"); p && !p->is_null()) {
        if (!p->is_map()) return invalid(error_response(m.id_json, invalid_params, "Invalid params: params must be an object"));
        m.params = *p;
        if (auto meta = p->get("_meta"); meta && meta->is_map()) {
            if (auto v = meta->get(meta_version_key)) {
                m.meta_version_present = true;
                if (auto s = v->as_str()) m.meta_version = std::string(*s);
            }
        }
        if (auto n = str_field(*p, "name")) m.name = std::string(*n);
        if (auto rid = p->get("requestId"); rid && (rid->as_str() || rid->as_i64())) {
            JsonWriter w;
            w.value(*rid);
            m.cancel_id_json = w.take();
        }
    }
    m.kind = id ? McpMessage::Kind::request : McpMessage::Kind::notification;
    return m;
}

std::string_view negotiate(const Object& params) {
    if (auto v = str_field(params, "protocolVersion"))
        for (auto known: versions)
            if (*v == known) return known;
    return versions[0];
}

std::string initialize_result(std::string_view version) {
    JsonWriter w;
    w.begin_object();
    w.key("protocolVersion").value(version);
    w.key("capabilities").begin_object().key("tools").begin_object().key("listChanged").value(false).end_object().end_object();
    w.key("serverInfo").begin_object()
        .key("name").value("datascope")
        .key("title").value("Memoria Datascope")
        .key("version").value(server_version)
        .end_object();
    w.key("instructions").value(instructions);
    w.end_object();
    return w.take();
}

std::string discover_result() {
    JsonWriter w;
    w.begin_object();
    w.key("supportedVersions");
    write_versions(w);
    w.key("capabilities").begin_object().key("tools").begin_object().key("listChanged").value(false).end_object().end_object();
    w.key("instructions").value(instructions);
    w.key("ttlMs").value(cache_ttl_ms);
    w.key("cacheScope").value("private");
    w.end_object();
    return w.take();
}

std::string unsupported_version(std::string_view id_json, std::string_view requested) {
    JsonWriter w;
    w.begin_object().key("supported");
    write_versions(w);
    w.key("requested").value(requested);
    w.end_object();
    return error_response(id_json, unsupported_protocol_version, "Unsupported protocol version", w.str());
}

McpReply reply(std::string body, int status = 200) {
    McpReply r;
    r.body = std::move(body);
    r.http_status = status;
    return r;
}

McpReply no_reply() {
    McpReply r;
    r.http_status = 202;
    return r;
}

// A modern request's _meta, checked: the version (a modern one) and the client's
// capabilities (an object) are required. nullopt when it passes.
std::optional<McpReply> check_modern_meta(const McpMessage& m) {
    if (!m.meta_version_present)
        return reply(error_response(m.id_json, invalid_params, "Invalid params: _meta must have io.modelcontextprotocol/protocolVersion"), 400);
    if (!m.meta_version)
        return reply(error_response(m.id_json, invalid_params, "Invalid params: io.modelcontextprotocol/protocolVersion must be a string"), 400);
    if (!McpServer::is_modern_version(*m.meta_version))
        return reply(unsupported_version(m.id_json, *m.meta_version), 400);
    auto meta = m.params.get("_meta");
    auto caps = meta ? meta->get(meta_capabilities_key) : MaybeObject{};
    if (!caps || !caps->is_map())
        return reply(error_response(m.id_json, invalid_params, "Invalid params: _meta must have io.modelcontextprotocol/clientCapabilities (an object)"), 400);
    return std::nullopt;
}

McpReply call_tool(const McpMessage& m, McpEra era, Session& session, const McpOptions& opts) {
    const auto& id_json = m.id_json;
    if (!m.name) return reply(error_response(id_json, invalid_params, "Invalid params: name (a string) is required"));
    Object args;
    if (auto a = m.params.get("arguments"); a && !a->is_null()) {
        if (!a->is_map()) return reply(error_response(id_json, invalid_params, "Invalid params: arguments must be an object"));
        args = *a;
    }
    const ToolDef* def = nullptr;
    for (auto& t: tools)
        if (t.name == *m.name) def = &t;
    if (!def) return reply(error_response(id_json, invalid_params, "Unknown tool: " + *m.name));
    auto ok = [&](const std::string& text) { return reply(result_for(era, id_json, tool_result(text, false))); };
    try {
        const auto& tool = *m.name;
        if (tool == "query") return ok(run_query(session, opts, args));
        if (tool == "schema") return ok(run_schema(session, args));
        if (tool == "open_store") return ok(run_open_store(session, args));
        if (tool == "close_store") return ok(run_close_store(session, args));
        if (tool == "list_stores") return ok(run_list_stores(session));
        if (tool == "check") return ok(run_check(session, opts, args));
        if (tool == "dump_block") return ok(run_dump_block(session, args));
        throw ToolError{std::string(def->name) + ": not implemented"};
    }
    catch (const ToolError& e) {
        return reply(result_for(era, id_json, tool_result(e.message, true)));
    }
}

McpReply dispatch_request(const McpMessage& m, McpEra era, Session& session, McpPeer& peer, const McpOptions& opts) {
    const auto& id_json = m.id_json;
    const auto& name = m.method;
    if (era == McpEra::modern) {
        if (auto bad = check_modern_meta(m)) return std::move(*bad);
        if (name == "server/discover") return reply(result_for(era, id_json, discover_result()));
        if (name == "tools/list") return reply(result_for(era, id_json, tools_list_json(era)));
        if (name == "tools/call") return call_tool(m, era, session, opts);
        if (name == "initialize")
            return reply(error_response(id_json, method_not_found,
                                        "Method not found: initialize (a request with io.modelcontextprotocol/protocolVersion "
                                        "in _meta is stateless; send initialize without it for protocol 2025-11-25 or earlier)"),
                         404);
        return reply(error_response(id_json, method_not_found, "Method not found: " + name), 404);
    }
    if (name == "initialize") {
        auto version = negotiate(m.params);
        auto r = reply(response(id_json, initialize_result(version)));
        r.initialized = true;
        peer.legacy_version = std::string(version);
        return r;
    }
    if (name == "ping") return reply(response(id_json, "{}"));
    if (name == "tools/list") return reply(response(id_json, tools_list_json(era)));
    if (name == "tools/call") return call_tool(m, era, session, opts);
    return reply(error_response(id_json, method_not_found, "Method not found: " + name));
}

}

McpBody parse_mcp_body(std::string_view text) {
    McpBody body;
    std::string perr;
    auto doc = parse_json(text, &perr);
    if (!doc) {
        body.error_json = error_response("null", parse_error, "Parse error: " + perr);
        return body;
    }
    body.doc = std::make_unique<JsonDoc>(std::move(*doc));
    Object root = body.doc->root();
    if (root.is_array()) {
        body.batch = true;
        if (root.size() == 0) {
            body.error_json = error_response("null", invalid_request, "Invalid Request: an empty batch");
            return body;
        }
        for (std::uint64_t i = 0; i < root.size(); i++) body.messages.push_back(parse_message(*root.at(i)));
        return body;
    }
    body.messages.push_back(parse_message(root));
    return body;
}

McpEra era_of(const McpMessage& m) noexcept {
    if (!m.meta_version_present) return McpEra::legacy;
    if (m.meta_version && McpServer::is_legacy_version(*m.meta_version)) return McpEra::legacy;
    return McpEra::modern;
}

std::string McpServer::error_response(std::string_view id_json, int code, std::string_view message, std::string_view data_json) {
    return datascope::error_response(id_json, code, message, data_json);
}

std::span<const std::string_view> McpServer::protocol_versions() noexcept { return all_versions; }
std::span<const std::string_view> McpServer::modern_versions() noexcept { return modern; }
std::span<const std::string_view> McpServer::legacy_versions() noexcept { return versions; }

bool McpServer::is_modern_version(std::string_view v) noexcept {
    for (auto known: modern)
        if (v == known) return true;
    return false;
}

bool McpServer::is_legacy_version(std::string_view v) noexcept {
    for (auto known: versions)
        if (v == known) return true;
    return false;
}

void McpServer::install_last_gasp_handlers(LastGasp mode) {
    last_gasp_on_stdout.store(mode == LastGasp::response_on_stdout, std::memory_order_relaxed);
    previous_terminate = std::set_terminate(terminate_handler);
    struct sigaction sa{};
    sa.sa_handler = fatal_signal_handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESETHAND | SA_NODEFER;
    for (int sig: {SIGSEGV, SIGBUS, SIGFPE, SIGILL, SIGABRT}) ::sigaction(sig, &sa, nullptr);
}

McpServer::McpServer(Session& s, McpOptions opts): session_(s), opts_(opts) {}

McpReply McpServer::dispatch(const McpMessage& m, McpEra era, Session& session, McpPeer& peer, const McpOptions& opts) {
    switch (m.kind) {
    case McpMessage::Kind::invalid: return reply(m.error_json, 400);
    case McpMessage::Kind::response: return no_reply();
    case McpMessage::Kind::notification:
        // notifications/cancelled and the rest: nothing to do here. Over stdio a
        // request runs to its end before the next message is read (its budget
        // bounds it); the HTTP transport takes notifications/cancelled itself.
        if (era == McpEra::legacy && m.method == "notifications/initialized") peer.initialized = true;
        return no_reply();
    case McpMessage::Kind::request: break;
    }

    InFlight inflight(m.id_json);
    session.db().set_budget(opts.query_budget);
    // A container assertion on a corrupt store throws AssertionFailure here (the
    // relations make it an error value, or the catch below an error response)
    // instead of terminating the server.
    AssertionScope assertions;
    try {
        return dispatch_request(m, era, session, peer, opts);
    }
    catch (const std::exception& e) {
        return reply(datascope::error_response(m.id_json, internal_error, std::string("Internal error: ") + e.what()));
    }
}

McpReply McpServer::dispatch_batch(const McpBody& body, Session& session, McpPeer& peer, const McpOptions& opts) {
    std::string out = "[";
    bool any = false;
    for (auto& m: body.messages) {
        McpReply r;
        if (m.kind == McpMessage::Kind::request && m.method == "initialize")
            r = reply(datascope::error_response(m.id_json, invalid_request, "Invalid Request: initialize must not be part of a batch"));
        else
            r = dispatch(m, McpEra::legacy, session, peer, opts);
        if (!r.body) continue;
        if (any) out += ',';
        out += *r.body;
        any = true;
    }
    if (!any) return no_reply();
    out += ']';
    return reply(std::move(out));
}

std::optional<std::string> McpServer::handle(std::string_view message) {
    auto body = parse_mcp_body(message);
    if (body.error_json) return body.error_json;
    if (body.batch) {
        if (peer_.legacy_version != batch_version)
            return datascope::error_response("null", invalid_request, "Invalid Request: JSON-RPC batches are not supported");
        return dispatch_batch(body, session_, peer_, opts_).body;
    }
    const auto& m = body.messages.front();
    return dispatch(m, era_of(m), session_, peer_, opts_).body;
}

void McpServer::serve(std::istream& in, std::ostream& out) {
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.find_first_not_of(" \t") == std::string::npos) continue;
        if (auto r = handle(line)) {
            out << *r << '\n';
            out.flush();
        }
    }
}

}

