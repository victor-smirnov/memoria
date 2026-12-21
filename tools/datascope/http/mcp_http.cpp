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

#include <memoria/datascope/mcp_http.hpp>

#include <memoria/fibers/fiber.hpp>
#include <memoria/fibers/future.hpp>
#include <memoria/reactor/application.hpp>
#include <memoria/reactor/reactor.hpp>

#include <openssl/crypto.h>
#include <openssl/evp.h>

#include <arpa/inet.h>
#include <signal.h>
#include <sys/random.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <exception>
#include <functional>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace memoria::datascope {

using http::Headers;
using http::Method;
using http::Request;
using http::Response;
using Clock = std::chrono::steady_clock;

namespace {

// The thread that runs every datascope call, in the order the calls are posted.
// It is not a reactor thread, so the store and SQL code runs as it does in
// the stdio mode, and a slow call blocks only the fibers that wait for it.
class Worker {
    std::mutex mutex_;
    std::condition_variable cv_;
    std::deque<std::move_only_function<void()>> queue_;
    bool stopping_{false};
    std::thread thread_;

    void loop() {
        while (true) {
            std::move_only_function<void()> task;
            {
                std::unique_lock lock(mutex_);
                cv_.wait(lock, [&] { return stopping_ || !queue_.empty(); });
                if (queue_.empty()) return;     // stopping, and everything ran
                task = std::move(queue_.front());
                queue_.pop_front();
            }
            task();
        }
    }

public:
    Worker(): thread_([this] { loop(); }) {}

    // Runs the queued tasks, then ends the thread.
    ~Worker() noexcept {
        {
            std::lock_guard lock(mutex_);
            stopping_ = true;
        }
        cv_.notify_one();
        thread_.join();
    }

    void post(std::move_only_function<void()> task) {
        {
            std::lock_guard lock(mutex_);
            queue_.push_back(std::move(task));
        }
        cv_.notify_one();
    }
};

// One conversation's datascope state. `session` and `peer` belong to the
// worker: they are made, used and destroyed there. The rest is the reactor's.
struct ConvState {
    std::unique_ptr<Session> session;
    McpPeer peer;

    // notifications/cancelled (docs/sql-interrupt.md). The worker runs one
    // request at a time: `running` is its id and `interrupt` its session's;
    // `cancelled`, the ids cancelled before they ran. Shared by the reactor
    // and the worker, under `mutex`.
    std::mutex mutex;
    std::string running;
    std::shared_ptr<SqlDatabase::Interrupt> interrupt;
    std::unordered_set<std::string> cancelled;
    // The reactor's: the ids of the requests sent to the worker.
    std::unordered_multiset<std::string> pending;

    std::string id;                         // legacy sessions
    std::string version;                    // the legacy version initialize negotiated
    Clock::time_point last_used{Clock::now()};
    uint32_t in_flight{};
};

std::string lower(std::string_view s) {
    std::string out(s);
    for (auto& c: out)
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return out;
}

std::string_view trim(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) s.remove_suffix(1);
    return s;
}

// The media types of an Accept or Content-Type value, lowercase, without
// parameters.
std::vector<std::string> media_types(std::string_view value) {
    std::vector<std::string> out;
    while (!value.empty()) {
        auto comma = value.find(',');
        auto item = value.substr(0, comma);
        auto semi = item.find(';');
        auto type = trim(item.substr(0, semi));
        if (!type.empty()) out.push_back(lower(type));
        if (comma == std::string_view::npos) break;
        value.remove_prefix(comma + 1);
    }
    return out;
}

bool accepts(const std::vector<std::string>& types, std::string_view type) {
    auto slash = type.find('/');
    std::string any_sub = std::string(type.substr(0, slash)) + "/*";
    for (auto& t: types)
        if (t == type || t == any_sub || t == "*/*") return true;
    return false;
}

// A JSON-RPC error with no id, for the answers the transport makes itself.
std::string transport_error(int code, std::string_view message) {
    JsonWriter w;
    w.begin_object().key("jsonrpc").value("2.0");
    w.key("error").begin_object().key("code").value(code).key("message").value(message).end_object();
    w.end_object();
    return w.take();
}

Response json_response(int status, std::string body) {
    Response r = Response::text(status, std::move(body), "application/json");
    r.header("Cache-Control", "no-store");
    return r;
}

Response empty_response(int status) {
    Response r;
    r.status = status;
    return r;
}

std::string random_hex(std::size_t bytes) {
    std::string raw(bytes, '\0');
    std::size_t got = 0;
    while (got < bytes) {
        auto n = ::getrandom(raw.data() + got, bytes - got, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            std::fprintf(stderr, "datascope: getrandom failed\n");
            std::terminate();
        }
        got += static_cast<std::size_t>(n);
    }
    static constexpr char digits[] = "0123456789abcdef";
    std::string out;
    out.reserve(bytes * 2);
    for (unsigned char c: raw) {
        out += digits[c >> 4];
        out += digits[c & 15];
    }
    return out;
}

// SHA-256, so that the token comparison takes the same time whatever the lengths.
std::array<unsigned char, 32> digest(std::string_view s) {
    std::array<unsigned char, 32> out{};
    unsigned int len = 0;
    if (EVP_Digest(s.data(), s.size(), out.data(), &len, EVP_sha256(), nullptr) != 1 || len != out.size()) {
        std::fprintf(stderr, "datascope: SHA-256 failed\n");
        std::terminate();
    }
    return out;
}

bool is_loopback(const reactor::IPAddress& a) {
    if (!a.is_v4()) return false;
    return (ntohl(a.to_in_addr().s_addr) >> 24) == 127;
}

std::string ip_text(const reactor::IPAddress& a) {
    char buf[INET_ADDRSTRLEN] = {};
    ::inet_ntop(AF_INET, &a.to_in_addr(), buf, sizeof(buf));
    return buf;
}

}

std::optional<std::string> decode_base64(std::string_view text) {
    auto value = [](char c) -> int {
        if (c >= 'A' && c <= 'Z') return c - 'A';
        if (c >= 'a' && c <= 'z') return c - 'a' + 26;
        if (c >= '0' && c <= '9') return c - '0' + 52;
        if (c == '+') return 62;
        if (c == '/') return 63;
        return -1;
    };
    if (text.size() % 4 != 0) return std::nullopt;
    std::string out;
    for (std::size_t i = 0; i < text.size(); i += 4) {
        int v[4];
        int pad = 0;
        for (int k = 0; k < 4; k++) {
            char c = text[i + k];
            if (c == '=') {
                // Padding only at the end, in the last two places.
                if (i + 4 != text.size() || k < 2) return std::nullopt;
                v[k] = 0;
                pad++;
            }
            else {
                if (pad) return std::nullopt;
                v[k] = value(c);
                if (v[k] < 0) return std::nullopt;
            }
        }
        uint32_t n = (uint32_t(v[0]) << 18) | (uint32_t(v[1]) << 12) | (uint32_t(v[2]) << 6) | uint32_t(v[3]);
        out += static_cast<char>((n >> 16) & 0xFF);
        if (pad < 2) out += static_cast<char>((n >> 8) & 0xFF);
        if (pad < 1) out += static_cast<char>(n & 0xFF);
    }
    return out;
}

struct McpHttpServer::Impl {
    McpHttpOptions options;
    std::unique_ptr<Worker> worker;
    std::shared_ptr<ConvState> modern;      // every modern request
    std::unordered_map<std::string, std::shared_ptr<ConvState>> sessions;
    std::unique_ptr<http::Server> server;
    std::vector<std::string> origins;       // lowercase
    std::vector<std::string> hosts;         // lowercase; empty: no Host check
    std::optional<std::array<unsigned char, 32>> token_digest;
    McpHttpStats stats;
    bool stopping{false};
    // stop() began: the worker answers what is queued without running it.
    std::atomic<bool> halted{false};
    fibers::fiber sweeper;

    // Runs fn() on the worker and blocks this fiber until it returns.
    template <typename Fn>
    auto on_worker(Fn&& fn) -> std::invoke_result_t<Fn&> {
        using R = std::invoke_result_t<Fn&>;
        fibers::promise<R> promise;
        auto future = promise.get_future();
        stats.worker_tasks++;
        worker->post([promise = std::move(promise), fn = std::forward<Fn>(fn)]() mutable {
            promise.set_value(fn());
        });
        auto r = future.get();
        if (!r) {
            // Only a broken promise gets here, and the worker always sets it.
            std::fprintf(stderr, "datascope: %s\n", describe(r.error()).c_str());
            std::terminate();
        }
        return std::move(*r);
    }

    // Ends a conversation's datascope Session on the worker, after the calls
    // queued before.
    void retire(std::shared_ptr<ConvState> st) {
        worker->post([st = std::move(st)] { st->session.reset(); });
    }

    // Runs one dispatch on the worker against `st`; a Session that is not made
    // yet (a new legacy session) is made first.
    McpReply run(const std::shared_ptr<ConvState>& st, const McpMessage& m, McpEra era) {
        st->in_flight++;
        st->last_used = Clock::now();
        const bool request = m.kind == McpMessage::Kind::request;
        if (request) st->pending.insert(m.id_json);
        auto r = on_worker([&, st] {
            try {
                if (!st->session) st->session = std::make_unique<Session>(options.session);
                if (request) {
                    if (auto stopped = begin(*st, m.id_json)) return std::move(*stopped);
                }
                auto r = McpServer::dispatch(m, era, *st->session, st->peer, options.mcp);
                if (request) end(*st);
                return r;
            }
            catch (const std::exception& e) {
                if (request) end(*st);
                McpReply r;
                r.http_status = 500;
                r.body = McpServer::error_response(m.id_json, mcp_error::internal_error, std::string("Internal error: ") + e.what());
                return r;
            }
        });
        if (request) st->pending.erase(st->pending.find(m.id_json));
        st->in_flight--;
        st->last_used = Clock::now();
        return r;
    }

    // On the worker: the request `id` starts (its session's interrupt reset),
    // or is answered without running when it was cancelled or the server stops.
    std::optional<McpReply> begin(ConvState& st, const std::string& id) {
        std::lock_guard lock(st.mutex);
        const bool cancelled = st.cancelled.erase(id) > 0;
        if (cancelled || halted.load(std::memory_order_relaxed)) {
            McpReply r;
            r.body = McpServer::error_response(id, cancelled ? mcp_error::request_cancelled : mcp_error::internal_error,
                                               cancelled ? "Request cancelled" : "Service Unavailable: the server is stopping");
            return r;
        }
        st.running = id;
        st.interrupt = st.session->db().interrupt();
        st.interrupt->reset();
        return std::nullopt;
    }
    void end(ConvState& st) {
        std::lock_guard lock(st.mutex);
        st.running.clear();
    }

    // On the reactor: notifications/cancelled for the request `id` of `st`.
    void cancel(ConvState& st, const std::string& id) {
        stats.cancels++;
        std::lock_guard lock(st.mutex);
        if (st.running == id) {
            st.interrupt->request();
        }
        else if (st.pending.contains(id)) {
            st.cancelled.insert(id);
        }
    }
    // stop(): what runs is cancelled.
    void cancel_running(ConvState& st) {
        std::lock_guard lock(st.mutex);
        if (!st.running.empty() && st.interrupt) st.interrupt->request();
    }

    McpReply run_batch(const std::shared_ptr<ConvState>& st, const McpBody& body) {
        st->in_flight++;
        st->last_used = Clock::now();
        auto r = on_worker([&, st] {
            try {
                // A batch's requests are not cancelled one by one; stop() cancels it.
                if (auto stopped = begin(*st, "<batch>")) return std::move(*stopped);
                auto r = McpServer::dispatch_batch(body, *st->session, st->peer, options.mcp);
                end(*st);
                return r;
            }
            catch (const std::exception& e) {
                end(*st);
                McpReply r;
                r.http_status = 500;
                r.body = McpServer::error_response("null", mcp_error::internal_error, std::string("Internal error: ") + e.what());
                return r;
            }
        });
        st->in_flight--;
        st->last_used = Clock::now();
        return r;
    }

    static Response answer(const McpReply& r) {
        if (!r.body) return empty_response(r.http_status == 200 ? 202 : r.http_status);
        return json_response(r.http_status, *r.body);
    }

    // Origin, Host and the token. nullopt when the request may go on.
    std::optional<Response> admit(const Request& req) const {
        if (auto origin = req.find_header("Origin")) {
            auto o = lower(trim(*origin));
            if (std::find(origins.begin(), origins.end(), o) == origins.end())
                return json_response(403, transport_error(mcp_error::invalid_request, "Forbidden: Origin " + std::string(*origin) + " is not allowed"));
        }
        if (!hosts.empty()) {
            auto host = req.find_header("Host");
            auto h = host ? lower(trim(*host)) : std::string();
            if (std::find(hosts.begin(), hosts.end(), h) == hosts.end())
                return json_response(403, transport_error(mcp_error::invalid_request, "Forbidden: Host " + h + " is not allowed"));
        }
        if (token_digest) {
            auto auth = req.find_header("Authorization");
            bool ok = false;
            if (auth) {
                auto a = trim(*auth);
                if (a.size() > 7 && lower(a.substr(0, 7)) == "bearer ") {
                    auto d = digest(trim(a.substr(7)));
                    ok = CRYPTO_memcmp(d.data(), token_digest->data(), d.size()) == 0;
                }
            }
            if (!ok) {
                Response r = json_response(401, transport_error(mcp_error::invalid_request, "Unauthorized: a bearer token is required"));
                r.header("WWW-Authenticate", "Bearer realm=\"datascope\"");
                return r;
            }
        }
        return std::nullopt;
    }

    // The legacy session a request names: the state, or the answer (400 without
    // the header, 404 for an unknown or expired id).
    std::variant<std::shared_ptr<ConvState>, Response> find_session(const Request& req) const {
        auto id = req.find_header("Mcp-Session-Id");
        if (!id)
            return json_response(400, transport_error(mcp_error::invalid_request,
                                                      "Bad Request: Mcp-Session-Id is required; send initialize first"));
        auto it = sessions.find(std::string(trim(*id)));
        if (it == sessions.end())
            return json_response(404, transport_error(mcp_error::invalid_request,
                                                      "Not Found: no session " + std::string(*id) + " (it ended or expired)"));
        return it->second;
    }

    static Response header_mismatch(const McpMessage& m, std::string message) {
        return json_response(400, McpServer::error_response(m.id_json, mcp_error::header_mismatch, "Header mismatch: " + message));
    }

    // Revision 2026-07-28: the headers that mirror the body must match it.
    static std::optional<Response> check_modern_headers(const Request& req, const McpMessage& m) {
        auto version = req.find_header("MCP-Protocol-Version");
        if (!version) return header_mismatch(m, "MCP-Protocol-Version is required");
        if (m.meta_version && *m.meta_version != trim(*version))
            return header_mismatch(m, "MCP-Protocol-Version " + std::string(*version) + " does not match the body's " + *m.meta_version);
        auto method = req.find_header("Mcp-Method");
        if (!method) return header_mismatch(m, "Mcp-Method is required");
        if (*method != m.method) return header_mismatch(m, "Mcp-Method " + std::string(*method) + " does not match the body's " + m.method);
        if (m.method == "tools/call" || m.method == "prompts/get" || m.method == "resources/read") {
            std::optional<std::string> body_name = m.name;
            if (m.method == "resources/read") {
                body_name.reset();
                if (auto u = m.params.get("uri"); u && u->as_str()) body_name = std::string(*u->as_str());
            }
            auto name = req.find_header("Mcp-Name");
            if (!name) return header_mismatch(m, "Mcp-Name is required for " + m.method);
            std::string value(*name);
            if (value.starts_with("=?base64?") && value.ends_with("?=") && value.size() >= 11) {
                auto decoded = decode_base64(std::string_view(value).substr(9, value.size() - 11));
                if (!decoded) return header_mismatch(m, "Mcp-Name is not valid base64");
                value = std::move(*decoded);
            }
            if (!body_name || *body_name != value) return header_mismatch(m, "Mcp-Name " + std::string(*name) + " does not match the body");
        }
        return std::nullopt;
    }

    // Past max_sessions: the least recently used idle session goes.
    bool make_room() {
        if (sessions.size() < options.max_sessions) return true;
        auto victim = sessions.end();
        for (auto it = sessions.begin(); it != sessions.end(); ++it)
            if (it->second->in_flight == 0 && (victim == sessions.end() || it->second->last_used < victim->second->last_used))
                victim = it;
        if (victim == sessions.end()) return false;
        retire(victim->second);
        sessions.erase(victim);
        stats.sessions_expired++;
        return true;
    }

    Response initialize(const Request& req, const McpMessage& m) {
        if (req.find_header("Mcp-Session-Id"))
            return json_response(400, McpServer::error_response(m.id_json, mcp_error::invalid_request,
                                                                "Invalid Request: initialize starts a new session; send it without Mcp-Session-Id"));
        if (!make_room())
            return json_response(503, McpServer::error_response(m.id_json, mcp_error::internal_error,
                                                                "Service Unavailable: every session is busy"));
        auto st = std::make_shared<ConvState>();
        auto r = run(st, m, McpEra::legacy);
        Response out = answer(r);
        if (!r.initialized || stopping) {
            retire(st);
            return out;
        }
        // The id is minted on the reactor after the worker's answer, so the
        // session exists only once its initialize succeeded.
        if (!make_room()) {
            retire(st);
            return json_response(503, McpServer::error_response(m.id_json, mcp_error::internal_error,
                                                                "Service Unavailable: every session is busy"));
        }
        st->id = random_hex(16);
        st->version = st->peer.legacy_version.value_or("");
        sessions.emplace(st->id, st);
        stats.sessions_started++;
        out.header("Mcp-Session-Id", st->id);
        return out;
    }

    Response post(Request& req) {
        stats.requests++;
        if (auto denied = admit(req)) return std::move(*denied);

        auto accept = media_types(req.find_header("Accept").value_or(""));
        if (!accepts(accept, "application/json") || !accepts(accept, "text/event-stream"))
            return json_response(406, transport_error(mcp_error::invalid_request,
                                                      "Not Acceptable: Accept must list application/json and text/event-stream"));
        auto ctype = media_types(req.find_header("Content-Type").value_or(""));
        if (ctype.size() != 1 || ctype[0] != "application/json")
            return json_response(415, transport_error(mcp_error::invalid_request, "Unsupported Media Type: the body must be application/json"));

        auto body = parse_mcp_body(req.body());
        if (body.error_json) return json_response(400, *body.error_json);

        auto header_version = req.find_header("MCP-Protocol-Version");
        if (body.batch) {
            // Only the legacy revision 2025-03-26 has batches.
            if (header_version && McpServer::is_modern_version(trim(*header_version)))
                return json_response(400, transport_error(mcp_error::invalid_request, "Invalid Request: protocol " + std::string(*header_version) +
                                                                                      " has no JSON-RPC batches"));
            auto found = find_session(req);
            if (auto* r = std::get_if<Response>(&found)) return std::move(*r);
            auto st = std::get<std::shared_ptr<ConvState>>(found);
            if (st->version != "2025-03-26")
                return json_response(400, transport_error(mcp_error::invalid_request, "Invalid Request: protocol " + st->version +
                                                                                      " has no JSON-RPC batches"));
            return answer(run_batch(st, body));
        }

        const McpMessage& m = body.messages.front();
        if (m.kind == McpMessage::Kind::invalid) return json_response(400, m.error_json);

        McpEra era = era_of(m);
        if (era == McpEra::legacy && !m.meta_version_present && header_version && McpServer::is_modern_version(trim(*header_version)))
            era = McpEra::modern;

        if (era == McpEra::modern) {
            if (m.kind == McpMessage::Kind::request) {
                if (auto bad = check_modern_headers(req, m)) return std::move(*bad);
                return answer(run(modern, m, era));
            }
            // A notification or a response, which a modern client does not send.
            if (m.kind == McpMessage::Kind::response)
                return json_response(400, transport_error(mcp_error::invalid_request, "Invalid Request: a modern client sends no responses"));
            if (m.method == "notifications/cancelled" && m.cancel_id_json) cancel(*modern, *m.cancel_id_json);
            return empty_response(202);
        }

        // Legacy. Without the header the version is 2025-03-26's (its rule).
        if (header_version && !McpServer::is_legacy_version(trim(*header_version)))
            return json_response(400, transport_error(mcp_error::invalid_request,
                                                      "Bad Request: unsupported MCP-Protocol-Version " + std::string(*header_version)));
        if (m.kind == McpMessage::Kind::request && m.method == "initialize") return initialize(req, m);

        auto found = find_session(req);
        if (auto* r = std::get_if<Response>(&found)) return std::move(*r);
        auto& st = std::get<std::shared_ptr<ConvState>>(found);
        // Taken here, not on the worker, which may be running the request.
        if (m.kind == McpMessage::Kind::notification && m.method == "notifications/cancelled") {
            if (m.cancel_id_json) cancel(*st, *m.cancel_id_json);
            return empty_response(202);
        }
        return answer(run(st, m, McpEra::legacy));
    }

    Response del(Request& req) {
        stats.requests++;
        if (auto denied = admit(req)) return std::move(*denied);
        auto found = find_session(req);
        if (auto* r = std::get_if<Response>(&found)) return std::move(*r);
        auto st = std::get<std::shared_ptr<ConvState>>(found);
        sessions.erase(st->id);
        retire(st);
        stats.sessions_ended++;
        return empty_response(204);
    }

    Response get(Request& req) {
        stats.requests++;
        if (auto denied = admit(req)) return std::move(*denied);
        // Datascope sends nothing that is not an answer to a request.
        Response r = json_response(405, transport_error(mcp_error::invalid_request,
                                                        "Method Not Allowed: this server opens no SSE stream; POST requests"));
        r.header("Allow", "POST, DELETE");
        return r;
    }

    void sweep() {
        auto now = Clock::now();
        for (auto it = sessions.begin(); it != sessions.end();) {
            if (it->second->in_flight == 0 && now - it->second->last_used > options.session_idle) {
                retire(it->second);
                it = sessions.erase(it);
                stats.sessions_expired++;
            }
            else ++it;
        }
    }
};

McpHttpServer::McpHttpServer(std::unique_ptr<Impl> impl) noexcept: impl_(std::move(impl)) {}

McpHttpServer::~McpHttpServer() noexcept {
    if (impl_ && impl_->server) (void)stop(std::chrono::milliseconds(0));
}

uint16_t McpHttpServer::port() const noexcept { return impl_->server ? impl_->server->port() : 0; }

McpHttpStats McpHttpServer::stats() const noexcept {
    auto s = impl_->stats;
    s.live_sessions = impl_->sessions.size();
    return s;
}

Expected<std::unique_ptr<McpHttpServer>> McpHttpServer::start(McpHttpOptions options) {
    if (!options.address.is_v4()) return make_error(ErrorCode::INVALID_ARGUMENT, "datascope mcp --http: only IPv4 addresses are supported");
    bool loopback = is_loopback(options.address);
    if (!loopback && !options.allow_remote)
        return make_error(ErrorCode::INVALID_ARGUMENT, "datascope mcp --http: {} is not a loopback address; --allow-remote is needed to listen on it",
                          ip_text(options.address));
    if (!loopback && !options.token)
        return make_error(ErrorCode::INVALID_ARGUMENT, "datascope mcp --http: a non-loopback listener needs a token (--token-file or DATASCOPE_MCP_TOKEN)");
    if (options.token && options.token->empty()) return make_error(ErrorCode::INVALID_ARGUMENT, "datascope mcp --http: the token is empty");
    if (options.path.empty() || options.path.front() != '/') return make_error(ErrorCode::INVALID_ARGUMENT, "datascope mcp --http: the path must start with /");
    if (options.max_sessions == 0) return make_error(ErrorCode::INVALID_ARGUMENT, "datascope mcp --http: max_sessions must be positive");

    auto impl = std::make_unique<Impl>();
    impl->options = std::move(options);
    auto& o = impl->options;
    if (o.token) impl->token_digest = digest(*o.token);
    impl->worker = std::make_unique<Worker>();
    impl->modern = std::make_shared<ConvState>();

    // The modern requests' Session, made on the worker like every other.
    auto* self = impl.get();
    auto made = self->on_worker([self]() -> std::optional<std::string> {
        try {
            self->modern->session = std::make_unique<Session>(self->options.session);
            return std::nullopt;
        }
        catch (const std::exception& e) {
            return std::string(e.what());
        }
    });
    if (made) return make_error(ErrorCode::INTERNAL, "datascope mcp --http: the session failed: {}", *made);

    http::Routes routes;
    http::RouteOptions ro;
    ro.max_body_bytes = o.max_body_bytes;
    routes.add(Method::POST, o.path, [self](Request& r) -> Expected<Response> { return self->post(r); }, ro);
    routes.add(Method::GET, o.path, [self](Request& r) -> Expected<Response> { return self->get(r); });
    routes.add(Method::DELETE, o.path, [self](Request& r) -> Expected<Response> { return self->del(r); });

    http::ServerConfig config;
    config.address = o.address;
    config.port = o.port;
    config.tls = o.tls;
    config.limits.max_body_bytes = o.max_body_bytes;
    // The handlers wait on the worker; the default handler stack is for small ones.
    config.http2.handler_stack_bytes = 256 * 1024;
    config.on_error = [](const Error& e) { std::fprintf(stderr, "datascope: http: %s\n", to_string(e).c_str()); };
    auto server = http::Server::start(config, std::move(routes));
    if (!server) {
        impl->modern->session.reset();
        return Unexpected(std::move(server.error()));
    }
    impl->server = std::move(*server);

    // The names this listener answers to, for the Origin and Host checks.
    std::string scheme = o.tls ? "https" : "http";
    auto port = std::to_string(impl->server->port());
    std::vector<std::string> names{ip_text(o.address)};
    if (loopback) {
        names.push_back("localhost");
        names.push_back("127.0.0.1");
        names.push_back("[::1]");
    }
    bool default_port = (scheme == "http" && port == "80") || (scheme == "https" && port == "443");
    for (auto& n: names) {
        impl->origins.push_back(scheme + "://" + n + ":" + port);
        if (default_port) impl->origins.push_back(scheme + "://" + n);
        if (loopback) {
            impl->hosts.push_back(n + ":" + port);
            if (default_port) impl->hosts.push_back(n);
        }
    }
    for (auto& x: o.allowed_origins) impl->origins.push_back(lower(x));
    if (loopback)
        for (auto& x: o.allowed_hosts) impl->hosts.push_back(lower(x));

    impl->sweeper = fibers::fiber([self] {
        auto step = std::min<std::chrono::milliseconds>(std::chrono::milliseconds(1000), self->options.session_idle);
        while (!self->stopping) {
            reactor::engine().sleep_for(step);
            if (!self->stopping) self->sweep();
        }
    });

    return std::unique_ptr<McpHttpServer>(new McpHttpServer(std::move(impl)));
}

Expected<void> McpHttpServer::stop(std::chrono::milliseconds drain) {
    auto& i = *impl_;
    if (!i.server) return {};
    i.stopping = true;
    // What runs and what is queued ends now (docs/sql-interrupt.md).
    i.halted.store(true, std::memory_order_relaxed);
    for (auto& [id, st]: i.sessions) i.cancel_running(*st);
    i.cancel_running(*i.modern);
    auto r = i.server->stop(drain);
    i.server.reset();
    if (i.sweeper.joinable()) (void)i.sweeper.join();
    for (auto& [id, st]: i.sessions) i.retire(st);
    i.sessions.clear();
    i.retire(i.modern);
    i.worker.reset();       // runs what is queued, the retirements included
    return r;
}

int run_mcp_http(McpHttpOptions options, const char* argv0) {
    // SIGINT and SIGTERM end the server; blocked in every thread (the reactor's
    // and the worker inherit the mask), taken by a fiber with sigtimedwait.
    sigset_t stop_signals;
    sigemptyset(&stop_signals);
    sigaddset(&stop_signals, SIGINT);
    sigaddset(&stop_signals, SIGTERM);
    pthread_sigmask(SIG_BLOCK, &stop_signals, nullptr);

    if (auto r = http::init_tls(); !r) {
        std::fprintf(stderr, "datascope: %s\n", to_string(r.error()).c_str());
        return 1;
    }
    if (options.certificate) {
        http::TlsServerConfig tc;
        tc.certificate = *options.certificate;
        auto ctx = http::TlsContext::server(tc);
        if (!ctx) {
            std::fprintf(stderr, "datascope: %s\n", to_string(ctx.error()).c_str());
            return 1;
        }
        options.tls = std::move(*ctx);
    }
    McpServer::install_last_gasp_handlers(McpServer::LastGasp::stderr_only);

    std::string name = argv0;
    std::vector<char*> args{name.data(), const_cast<char*>("--threads"), const_cast<char*>("1"), nullptr};
    return reactor::Application::run(static_cast<int>(args.size() - 1), args.data(), [&options, stop_signals] {
        reactor::ShutdownOnScopeExit shutdown;
        bool tls = options.tls != nullptr;
        std::string where = ip_text(options.address);
        std::string path = options.path;
        auto server = McpHttpServer::start(std::move(options));
        if (!server) {
            std::fprintf(stderr, "datascope: %s\n", to_string(server.error()).c_str());
            return 1;
        }
        std::fprintf(stderr, "datascope: MCP over Streamable HTTP at %s://%s:%u%s (protocol 2026-07-28, and 2025-11-25 to 2024-11-05 with sessions)\n",
                     tls ? "https" : "http", where.c_str(), (*server)->port(), path.c_str());
        std::fflush(stderr);
        while (true) {
            timespec zero{};
            int sig = sigtimedwait(&stop_signals, nullptr, &zero);
            if (sig == SIGINT || sig == SIGTERM) break;
            reactor::engine().sleep_for(std::chrono::milliseconds(100));
        }
        std::fprintf(stderr, "datascope: stopping\n");
        if (auto r = (*server)->stop(); !r) {
            std::fprintf(stderr, "datascope: %s\n", to_string(r.error()).c_str());
            return 1;
        }
        return 0;
    });
}

}
