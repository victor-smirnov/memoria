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

// The HTTP/3 client on nghttp3 (docs/http-design.md, "HTTP/3"), an
// application on a QUIC connection of QuicLib (memoria/quic/client.hpp),
// whose reader fibers feed ngtcp2 and whose writer fiber sends what ngtcp2
// and nghttp3 have. As on the server, no library call switches fibers.

#include <memoria/http/h3_client.hpp>

#include "h3_common.hpp"
#include "out_queue.hpp"

#include <memoria/quic/client.hpp>

#include <memoria/fibers/condition_variable.hpp>
#include <memoria/fibers/fiber.hpp>
#include <memoria/fibers/mutex.hpp>

#include <algorithm>
#include <cctype>
#include <cstring>
#include <deque>
#include <optional>
#include <unordered_map>

namespace memoria::http {

namespace {

std::string lower(std::string_view name)
{
    std::string s(name);
    for (char& ch: s) {
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    return s;
}

}

struct Http3Stream::State {
    // The client: a stream may outlive it (M-R20, M-R7's open item: a raw
    // pointer, a use-after-free after the client was destroyed). Each
    // operation holds it while it runs.
    std::weak_ptr<Http3Client::Impl> c;
    int64_t id{-1};
    bool open{true};

    // The request body: chunks nghttp3 points into until they are acked.
    std::deque<OutChunk> out;
    std::size_t send_chunk{0};
    std::size_t acked_pos{0};
    uint64_t out_bytes{0};
    bool out_eof{false};
    bool blocked{false};
    bool stopped{false};            // STOP_SENDING from the server

    // The response.
    bool head_done{false};
    bool in_trailers{false};
    std::size_t head_bytes{0};      // of the head, then of the trailers
    bool head_too_large{false};
    ClientResponse head;
    std::string in_pending;
    std::string in_current;
    bool remote_closed{false};
    bool reset{false};
    uint64_t reset_code{0};
    std::string reason;

    fibers::condition_variable cv;
};

// HTTP/3 on one QUIC connection of QuicLib: the nghttp3 connection and the
// streams. The connection (its fibers, sockets, the handshake, migration)
// is quic's; its callbacks come here without a switch.
struct Http3Client::Impl final: quic::QuicApplication {
    Http3ClientConfig config;
    std::string authority;
    std::unique_ptr<quic::QuicClientConnection> quic;

    nghttp3_mem mem{};
    nghttp3_conn* h3{};
    bool goaway{false};
    int64_t goaway_id{-1};

    std::unordered_map<int64_t, std::shared_ptr<Http3Stream::State>> streams;

    Impl() = default;

    ~Impl() noexcept override
    {
        if (quic) {
            quic->shutdown();
        }
        // nghttp3 first: ngtcp2's connection goes with `quic`.
        if (h3) {
            nghttp3_conn_del(h3);
            h3 = nullptr;
        }
        quic.reset();
    }

    static Impl& self(void* ud) noexcept {return *static_cast<Impl*>(ud);}

    bool ended() const noexcept {return !quic || quic->ended();}
    ngtcp2_conn* conn() const noexcept {return quic->conn();}
    const std::string& peer_text() const noexcept {return quic->peer_text();}
    fibers::mutex& mutex() noexcept {return quic->mutex();}
    fibers::condition_variable& state_cv() noexcept {return quic->state_cv();}
    void kick() noexcept {quic->kick();}

    Unexpected closed_error(const Http3Stream::State& s) const {
        return make_error(s.head_too_large ? ErrorCode::OUT_OF_SPACE : ErrorCode::CLOSED,
                          "HTTP/3 stream {} to {}: {}", s.id, peer_text(), s.reason);
    }

    Unexpected connection_closed_error() const {
        return make_error(ErrorCode::CLOSED, "HTTP/3 connection to {} is closed: {}", peer_text(), quic->close_reason());
    }

    void consume(int64_t id, std::size_t bytes) noexcept
    {
        if (bytes > 0 && !ended()) {
            ngtcp2_conn_extend_max_stream_offset(conn(), id, bytes);
            ngtcp2_conn_extend_max_offset(conn(), bytes);
        }
    }

    void resume(Http3Stream::State& s) noexcept
    {
        if (s.blocked && !ended() && s.open) {
            s.blocked = false;
            nghttp3_conn_resume_stream(h3, s.id);
        }
        kick();
    }

    // QuicApplication
    int start() noexcept override;
    int recv_stream_data(uint32_t flags, int64_t stream_id, std::span<const uint8_t> data) noexcept override;
    int acked_stream_data(int64_t stream_id, uint64_t bytes) noexcept override;
    int stream_close(uint32_t flags, int64_t stream_id, uint64_t app_error_code) noexcept override;
    int stream_reset(int64_t stream_id, uint64_t final_size, uint64_t app_error_code) noexcept override;
    int stream_stop_sending(int64_t stream_id, uint64_t app_error_code) noexcept override;
    int extend_max_stream_data(int64_t stream_id, uint64_t max_data) noexcept override;
    ngtcp2_ssize next_data(int64_t& stream_id, bool& fin, ngtcp2_vec* vec, std::size_t veccnt) noexcept override;
    int data_written(int64_t stream_id, uint64_t bytes) noexcept override;
    int stream_blocked(int64_t stream_id) noexcept override;
    int stream_shut_wr(int64_t stream_id) noexcept override;
    // The connection is over: every stream and waiter learns it.
    void cancel_all(std::string_view reason) noexcept override;

    // The server reset the stream, or stopped reading what this side sends
    // and reset the rest.
    int cancelled(int64_t stream_id, uint64_t app_error_code) noexcept;

    static nghttp3_ssize read_body(nghttp3_conn* conn, int64_t stream_id, nghttp3_vec* vec, std::size_t veccnt,
                                   uint32_t* pflags, void* conn_user_data, void* stream_user_data);
    static const nghttp3_callbacks& http_callbacks() noexcept;
};

int Http3Client::Impl::start() noexcept
{
    if (h3) {
        return 0;
    }
    mem = nghttp3_memory(quic->memory());
    nghttp3_settings settings;
    nghttp3_settings_default(&settings);
    settings.qpack_max_dtable_capacity = 4096;
    settings.qpack_encoder_max_dtable_capacity = 4096;
    settings.qpack_blocked_streams = 16;
    if (nghttp3_conn_client_new(&h3, &http_callbacks(), &settings, &mem, this) != 0) {
        h3 = nullptr;
        return -1;
    }
    int64_t control, encoder, decoder;
    if (ngtcp2_conn_open_uni_stream(conn(), &control, nullptr) != 0 ||
        nghttp3_conn_bind_control_stream(h3, control) != 0 ||
        ngtcp2_conn_open_uni_stream(conn(), &encoder, nullptr) != 0 ||
        ngtcp2_conn_open_uni_stream(conn(), &decoder, nullptr) != 0 ||
        nghttp3_conn_bind_qpack_streams(h3, encoder, decoder) != 0)
    {
        return -1;
    }
    return 0;
}

void Http3Client::Impl::cancel_all(std::string_view reason) noexcept
{
    for (auto& [id, s]: streams)
    {
        if (!s->reset && !(s->remote_closed && s->out_eof)) {
            s->reset = true;
            s->reason = reason;
        }
        s->open = false;
        s->cv.notify_all();
    }
    streams.clear();
}

ngtcp2_ssize Http3Client::Impl::next_data(int64_t& stream_id, bool& fin, ngtcp2_vec* vec, std::size_t veccnt) noexcept
{
    int f = 0;
    nghttp3_ssize count = nghttp3_conn_writev_stream(h3, &stream_id, &f, reinterpret_cast<nghttp3_vec*>(vec), veccnt);
    if (count < 0) {
        quic->set_app_error(nghttp3_err_infer_quic_app_error_code(static_cast<int>(count)));
        return -1;
    }
    fin = f != 0;
    return count;
}

int Http3Client::Impl::data_written(int64_t stream_id, uint64_t bytes) noexcept
{
    return nghttp3_conn_add_write_offset(h3, stream_id, bytes) != 0 ? -1 : 0;
}

int Http3Client::Impl::stream_blocked(int64_t stream_id) noexcept
{
    nghttp3_conn_block_stream(h3, stream_id);
    return 0;
}

int Http3Client::Impl::stream_shut_wr(int64_t stream_id) noexcept
{
    // The server's STOP_SENDING: it needs no more of the request, and what
    // it sends is the answer (RFC 9114, 4.1). Or this side's reset.
    if (auto it = streams.find(stream_id); it != streams.end() && !it->second->reset) {
        it->second->stopped = true;
        it->second->cv.notify_all();
    }
    nghttp3_conn_shutdown_stream_write(h3, stream_id);
    return 0;
}

int Http3Client::Impl::recv_stream_data(uint32_t flags, int64_t stream_id, std::span<const uint8_t> data) noexcept
{
    if (!h3) {
        return 0;
    }
    nghttp3_ssize n = nghttp3_conn_read_stream2(h3, stream_id, data.data(), data.size(), flags & NGTCP2_STREAM_DATA_FLAG_FIN,
                                                ngtcp2_conn_get_timestamp(conn()));
    if (n < 0) {
        quic->set_app_error(nghttp3_err_infer_quic_app_error_code(static_cast<int>(n)));
        return -1;
    }
    consume(stream_id, static_cast<std::size_t>(n));
    return 0;
}

int Http3Client::Impl::acked_stream_data(int64_t stream_id, uint64_t bytes) noexcept
{
    if (h3 && nghttp3_conn_add_ack_offset(h3, stream_id, bytes) != 0) {
        return -1;
    }
    return 0;
}

int Http3Client::Impl::stream_close(uint32_t flags, int64_t stream_id, uint64_t app_error_code) noexcept
{
    if (!(flags & NGTCP2_STREAM_CLOSE_FLAG_APP_ERROR_CODE_SET)) {
        app_error_code = H3_NO_ERROR;
    }
    if (!h3) {
        return 0;
    }
    int rv = nghttp3_conn_close_stream(h3, stream_id, app_error_code);
    if (rv != 0 && rv != NGHTTP3_ERR_STREAM_NOT_FOUND) {
        quic->set_app_error(nghttp3_err_infer_quic_app_error_code(rv));
        return -1;
    }
    return 0;
}

int Http3Client::Impl::cancelled(int64_t stream_id, uint64_t app_error_code) noexcept
{
    if (h3 && nghttp3_conn_shutdown_stream_read(h3, stream_id) != 0) {
        return -1;
    }
    auto it = streams.find(stream_id);
    if (it != streams.end()) {
        Http3Stream::State& s = *it->second;
        if (s.reset_code == 0) {
            s.reset_code = app_error_code;
        }
        if (!s.reset && !s.remote_closed) {
            s.reset = true;
            s.reason = fmt::format("the server reset the stream ({})", h3_error_name(app_error_code));
        }
        s.cv.notify_all();
    }
    return 0;
}

int Http3Client::Impl::stream_reset(int64_t stream_id, uint64_t, uint64_t app_error_code) noexcept {
    return cancelled(stream_id, app_error_code);
}

// This side stopped reading (ngtcp2 does not call it for the server's
// STOP_SENDING; stream_shut_wr() finds that).
int Http3Client::Impl::stream_stop_sending(int64_t stream_id, uint64_t) noexcept
{
    if (h3 && nghttp3_conn_shutdown_stream_read(h3, stream_id) != 0) {
        return -1;
    }
    return 0;
}

int Http3Client::Impl::extend_max_stream_data(int64_t stream_id, uint64_t) noexcept
{
    if (h3 && nghttp3_conn_unblock_stream(h3, stream_id) != 0) {
        return -1;
    }
    return 0;
}

nghttp3_ssize Http3Client::Impl::read_body(nghttp3_conn*, int64_t, nghttp3_vec* vec, std::size_t veccnt, uint32_t* pflags,
                                           void*, void* stream_user_data)
{
    auto* s = static_cast<Http3Stream::State*>(stream_user_data);
    if (!s) {
        return NGHTTP3_ERR_CALLBACK_FAILURE;
    }
    std::size_t n = 0;
    while (n < veccnt && s->send_chunk < s->out.size())
    {
        OutChunk& chunk = s->out[s->send_chunk++];
        vec[n].base = const_cast<uint8_t*>(chunk.data());
        vec[n].len = chunk.size();
        n++;
    }
    if (s->out_eof && s->send_chunk == s->out.size()) {
        *pflags |= NGHTTP3_DATA_FLAG_EOF;
        return static_cast<nghttp3_ssize>(n);
    }
    if (n == 0) {
        s->blocked = true;
        return NGHTTP3_ERR_WOULDBLOCK;
    }
    return static_cast<nghttp3_ssize>(n);
}

const nghttp3_callbacks& Http3Client::Impl::http_callbacks() noexcept
{
    static const nghttp3_callbacks callbacks = [] {
        nghttp3_callbacks cb{};
        cb.rand = quic_random;
        auto on_field = [](nghttp3_conn*, int64_t stream_id, int32_t, nghttp3_rcbuf* name, nghttp3_rcbuf* value, uint8_t,
                           void* ud, void* sud) -> int {
            auto* s = static_cast<Http3Stream::State*>(sud);
            if (!s || s->head_too_large) {
                return 0;
            }
            std::string_view n = rcbuf_view(name);
            std::string_view v = rcbuf_view(value);
            Impl& c = self(ud);
            s->head_bytes += n.size() + v.size() + 32;
            if (s->head_bytes > c.config.max_head_bytes) {
                // The rest is not kept and the stream is cancelled (M-R7).
                s->head_too_large = true;
                if (!s->reset) {
                    s->reset = true;
                    s->reason = fmt::format("the response's head is larger than {} bytes", c.config.max_head_bytes);
                }
                ngtcp2_conn_shutdown_stream(c.conn(), 0, stream_id, NGHTTP3_H3_REQUEST_CANCELLED);
                s->cv.notify_all();
                return 0;
            }
            if (s->in_trailers) {
                s->head.trailers.emplace_back(n, v);
            }
            else if (n == ":status") {
                int status = 0;
                for (char ch: v) {
                    status = status * 10 + (ch - '0');
                }
                s->head.status = status;
            }
            else {
                s->head.headers.emplace_back(n, v);
            }
            return 0;
        };
        cb.recv_header = on_field;
        cb.recv_trailer = on_field;
        cb.end_headers = [](nghttp3_conn*, int64_t, int fin, void*, void* sud) -> int {
            auto* s = static_cast<Http3Stream::State*>(sud);
            if (!s) {
                return 0;
            }
            if (s->head.status >= 200) {
                s->head_done = true;
            }
            else {
                s->head = ClientResponse{};     // 1xx: the final head follows
            }
            if (fin) {
                s->remote_closed = true;
            }
            s->cv.notify_all();
            return 0;
        };
        cb.begin_trailers = [](nghttp3_conn*, int64_t, void*, void* sud) -> int {
            if (auto* s = static_cast<Http3Stream::State*>(sud)) {
                s->in_trailers = true;
                s->head_bytes = 0;
            }
            return 0;
        };
        cb.end_trailers = [](nghttp3_conn*, int64_t, int fin, void*, void* sud) -> int {
            if (auto* s = static_cast<Http3Stream::State*>(sud)) {
                if (fin) {
                    s->remote_closed = true;
                }
                s->cv.notify_all();
            }
            return 0;
        };
        cb.recv_data = [](nghttp3_conn*, int64_t stream_id, const uint8_t* data, std::size_t len, void* ud, void* sud) -> int {
            auto* s = static_cast<Http3Stream::State*>(sud);
            if (!s || s->reset) {
                self(ud).consume(stream_id, len);
                return 0;
            }
            s->in_pending.append(reinterpret_cast<const char*>(data), len);
            s->cv.notify_all();
            return 0;
        };
        cb.deferred_consume = [](nghttp3_conn*, int64_t stream_id, std::size_t consumed, void* ud, void*) -> int {
            self(ud).consume(stream_id, consumed);
            return 0;
        };
        cb.end_stream = [](nghttp3_conn*, int64_t, void*, void* sud) -> int {
            if (auto* s = static_cast<Http3Stream::State*>(sud)) {
                s->remote_closed = true;
                s->cv.notify_all();
            }
            return 0;
        };
        cb.acked_stream_data = [](nghttp3_conn*, int64_t, uint64_t datalen, void*, void* sud) -> int {
            auto* s = static_cast<Http3Stream::State*>(sud);
            if (!s) {
                return 0;
            }
            while (datalen > 0 && !s->out.empty())
            {
                std::size_t left = s->out.front().size() - s->acked_pos;
                std::size_t take = static_cast<std::size_t>(std::min<uint64_t>(datalen, left));
                s->acked_pos += take;
                datalen -= take;
                s->out_bytes -= take;
                if (s->acked_pos == s->out.front().size()) {
                    s->out.pop_front();
                    s->acked_pos = 0;
                    if (s->send_chunk > 0) {
                        s->send_chunk--;
                    }
                }
            }
            s->cv.notify_all();
            return 0;
        };
        cb.stream_close = [](nghttp3_conn*, int64_t stream_id, uint64_t app_error_code, void* ud, void*) -> int {
            Impl& c = self(ud);
            auto it = c.streams.find(stream_id);
            if (it == c.streams.end()) {
                return 0;
            }
            Http3Stream::State& s = *it->second;
            s.open = false;
            if (app_error_code != H3_NO_ERROR || !s.remote_closed)
            {
                if (!s.reset) {
                    s.reset = true;
                    s.reason = fmt::format("the stream was reset ({})", h3_error_name(app_error_code));
                }
                if (s.reset_code == 0) {
                    s.reset_code = app_error_code;
                }
            }
            // As the h2 client's (M-R7).
            if (!s.in_pending.empty()) {
                ngtcp2_conn_extend_max_offset(c.conn(), s.in_pending.size());
            }
            s.blocked = false;
            s.cv.notify_all();
            c.streams.erase(it);
            return 0;
        };
        cb.stop_sending = [](nghttp3_conn*, int64_t stream_id, uint64_t app_error_code, void* ud, void*) -> int {
            ngtcp2_conn_shutdown_stream_read(self(ud).conn(), 0, stream_id, app_error_code);
            return 0;
        };
        cb.reset_stream = [](nghttp3_conn*, int64_t stream_id, uint64_t app_error_code, void* ud, void*) -> int {
            ngtcp2_conn_shutdown_stream_write(self(ud).conn(), 0, stream_id, app_error_code);
            return 0;
        };
        cb.shutdown = [](nghttp3_conn*, int64_t id, void* ud) -> int {
            Impl& c = self(ud);
            c.goaway = true;
            c.goaway_id = id;
            c.state_cv().notify_all();
            return 0;
        };
        return cb;
    }();
    return callbacks;
}


// ---------------------------------------------------------------- Http3Client

Http3Client::Http3Client(std::unique_ptr<Impl> impl) noexcept: impl_(std::move(impl)) {}

Http3Client::~Http3Client() noexcept
{
    impl_->quic->shutdown();
}

Expected<std::unique_ptr<Http3Client>> Http3Client::connect(const reactor::IPAddress& address, uint16_t port,
                                                            Http3ClientConfig config)
{
    auto impl = std::make_unique<Impl>();
    impl->config = std::move(config);
    const Http3ClientConfig& c = impl->config;
    if (!c.tls || c.tls->is_server()) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "Http3ClientConfig::tls must be a client TLS context (ALPN \"h3\")");
    }

    quic::QuicClientConfig qc;
    qc.protocol = "HTTP/3";
    qc.tls = c.tls;
    qc.server_name = c.server_name;
    qc.max_stream_window = c.stream_window_bytes;
    qc.max_connection_window = c.connection_window_bytes;
    qc.idle_timeout = c.idle_timeout;
    qc.handshake_timeout = c.handshake_timeout;
    qc.version = c.version;
    qc.keep_alive = c.keep_alive;
    qc.gro = c.gro;
    qc.gso = c.gso;
    qc.yield_after_bytes = c.yield_after_bytes;

    quic::QuicTransportParams params;
    params.max_streams_uni = 3;
    params.max_stream_data_bidi_local = c.stream_window_bytes;
    params.max_stream_data_uni = 256 * 1024;
    params.max_data = c.connection_window_bytes;

    impl->authority = !c.authority.empty() ? c.authority
                    : !c.server_name.empty() ? c.server_name
                    : fmt::format("{}:{}", address, port);
    LOGOS_TRY(impl->quic, quic::QuicClientConnection::start(address, port, std::move(qc), h3_application_info(params), *impl));

    Impl* p = impl.get();
    std::unique_ptr<Http3Client> client(new Http3Client(std::move(impl)));
    LOGOS_TRY_VOID(p->quic->wait_connected());
    return client;
}

Expected<std::unique_ptr<Http3Stream>> Http3Client::open(const ClientRequest& request, bool end_stream)
{
    Impl& c = *impl_;
    LOGOS_TRY_VOID(check_client_request(request, false));
    if (c.ended()) {
        return c.connection_closed_error();
    }
    if (c.goaway) {
        return make_error(ErrorCode::CLOSED, "HTTP/3 connection to {}: the server sent GOAWAY", c.peer_text());
    }
    int64_t id = -1;
    while (true)
    {
        int rv = ngtcp2_conn_open_bidi_stream(c.conn(), &id, nullptr);
        if (rv == 0) {
            break;
        }
        if (rv != NGTCP2_ERR_STREAM_ID_BLOCKED) {
            return quic::quic_failure(rv, "open_bidi_stream", "HTTP/3", c.peer_text());
        }
        // No stream credit: wait for MAX_STREAMS.
        std::unique_lock<fibers::mutex> lock(c.mutex());
        c.state_cv().wait(lock);
        if (c.ended()) {
            return c.connection_closed_error();
        }
        if (c.goaway) {
            return make_error(ErrorCode::CLOSED, "HTTP/3 connection to {}: the server sent GOAWAY", c.peer_text());
        }
    }

    std::vector<std::string> names;
    names.reserve(request.headers.size());
    for (auto& [name, value]: request.headers) {
        names.push_back(lower(name));
    }
    std::vector<nghttp3_nv> nva;
    nva.reserve(request.headers.size() + 4);
    nva.push_back(make_nv3(":method", request.method));
    nva.push_back(make_nv3(":scheme", "https"));
    nva.push_back(make_nv3(":authority", c.authority));
    nva.push_back(make_nv3(":path", request.target));
    for (std::size_t i = 0; i < request.headers.size(); i++) {
        nva.push_back(make_nv3(names[i], request.headers[i].second));
        if (c.config.qpack_index_all) {
            nva.back().flags |= NGHTTP3_NV_FLAG_TRY_INDEX;
        }
    }

    auto state = std::make_shared<Http3Stream::State>();
    state->c = impl_;
    state->id = id;
    state->out_eof = end_stream;
    nghttp3_data_reader reader{Impl::read_body};
    int rv = nghttp3_conn_submit_request(c.h3, id, nva.data(), nva.size(), end_stream ? nullptr : &reader, state.get());
    if (rv != 0) {
        return make_error(ErrorCode::IO, "HTTP/3 to {}: nghttp3 submit_request: {}", c.peer_text(), nghttp3_strerror(rv));
    }
    c.streams.emplace(id, state);
    c.kick();
    return std::unique_ptr<Http3Stream>(new Http3Stream(std::move(state)));
}

Expected<ClientResponse> Http3Client::request(const ClientRequest& request)
{
    bool has_body = !request.body.empty() || !request.trailers.empty();
    LOGOS_TRY(auto stream, open(request, !has_body));
    if (has_body)
    {
        std::size_t step = std::max<std::size_t>(request.chunk_bytes, 1);
        Expected<void> sent;
        for (std::size_t pos = 0; pos < request.body.size() && sent; pos += step) {
            sent = stream->write(std::string_view(request.body).substr(pos, step));
        }
        if (sent) {
            sent = stream->finish(request.trailers);
        }
        if (!sent && !has_error_code(sent.error(), ErrorCode::CLOSED)) {
            return std::unexpected(std::move(sent.error()));
        }
    }
    LOGOS_TRY(ClientResponse response, stream->response());
    while (true)
    {
        LOGOS_TRY(auto piece, stream->read());
        if (piece.empty()) {
            break;
        }
        if (response.body.size() + piece.size() > impl_->config.max_body_bytes) {
            return make_error(ErrorCode::OUT_OF_SPACE, "a response from {} is larger than {} bytes",
                              impl_->peer_text(), impl_->config.max_body_bytes);
        }
        response.body.append(reinterpret_cast<const char*>(piece.data()), piece.size());
    }
    response.trailers = stream->trailers();
    response.version_minor = 0;
    return response;
}

Expected<ClientResponse> Http3Client::get(std::string target)
{
    ClientRequest r;
    r.target = std::move(target);
    return request(r);
}

bool Http3Client::goaway_received() const noexcept {return impl_->goaway;}
int64_t Http3Client::goaway_id() const noexcept {return impl_->goaway_id;}
bool Http3Client::connection_closed() const noexcept {return impl_->quic->ended();}
std::string Http3Client::close_reason() const {return impl_->quic->close_reason();}
uint64_t Http3Client::close_error_code() const noexcept {return impl_->quic->close_error_code();}
bool Http3Client::closed_by_application() const noexcept {return impl_->quic->closed_by_application();}
bool Http3Client::stateless_reset() const noexcept {return impl_->quic->stateless_reset();}
bool Http3Client::idle_closed() const noexcept {return impl_->quic->idle_closed();}
void Http3Client::set_drop_incoming(bool drop) noexcept {impl_->quic->set_drop_incoming(drop);}
uint16_t Http3Client::local_port() const noexcept {return impl_->quic->local_port();}

Http3ClientStats Http3Client::stats() const noexcept
{
    const quic::QuicClientStats& q = impl_->quic->stats();
    Http3ClientStats s;
    s.packets_sent = q.packets_sent;
    s.packets_received = q.packets_received;
    s.bytes_sent = q.bytes_sent;
    s.bytes_received = q.bytes_received;
    s.dropped = q.dropped;
    s.retries = q.retries;
    s.version_negotiations = q.version_negotiations;
    s.migrations = q.migrations;
    return s;
}

bool Http3Client::wait_closed(std::chrono::milliseconds timeout) {
    return impl_->quic->wait_ended(timeout);
}

Expected<void> Http3Client::close()
{
    impl_->quic->shutdown();
    return {};
}

Expected<void> Http3Client::migrate(bool nat_rebinding) {
    return impl_->quic->migrate(nat_rebinding);
}


// ---------------------------------------------------------------- Http3Stream

Http3Stream::Http3Stream(std::shared_ptr<State> state) noexcept: state_(std::move(state)) {}

Http3Stream::~Http3Stream() noexcept
{
    State& s = *state_;
    auto c = s.c.lock();
    if (c && s.open && !c->ended() && !(s.remote_closed && (s.out_eof || s.stopped))) {
        reset();
    }
}

namespace {

Unexpected client_gone(int64_t id) {
    return make_error(ErrorCode::CLOSED, "HTTP/3 stream {}: its client is destroyed", id);
}

}

int64_t Http3Stream::id() const noexcept {return state_->id;}

Expected<void> Http3Stream::write(std::string_view data)
{
    State& s = *state_;
    auto client = s.c.lock();
    if (!client) {
        return client_gone(s.id);
    }
    Http3Client::Impl& c = *client;
    if (s.reset || !s.open) {
        return c.closed_error(s);
    }
    if (s.stopped) {
        return make_error(ErrorCode::CLOSED, "HTTP/3 stream {} to {}: the server stopped reading the request", s.id, c.peer_text());
    }
    if (s.out_eof) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "Http3Stream::write(): the request body is finished");
    }
    if (data.empty()) {
        return {};
    }
    s.out.emplace_back(std::string(data));
    s.out_bytes += data.size();
    return wrote();
}

Expected<void> Http3Stream::write_owned(OwnedBytes bytes)
{
    State& s = *state_;
    auto client = s.c.lock();
    if (!client) {
        return client_gone(s.id);
    }
    Http3Client::Impl& c = *client;
    if (s.reset || !s.open) {
        return c.closed_error(s);
    }
    if (s.stopped) {
        return make_error(ErrorCode::CLOSED, "HTTP/3 stream {} to {}: the server stopped reading the request", s.id, c.peer_text());
    }
    if (s.out_eof) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "Http3Stream::write_owned(): the request body is finished");
    }
    if (bytes.empty()) {
        return {};
    }
    s.out_bytes += bytes.size();
    s.out.emplace_back(std::move(bytes));
    return wrote();
}

Expected<void> Http3Stream::wrote()
{
    State& s = *state_;
    auto client = s.c.lock();
    if (!client) {
        return client_gone(s.id);
    }
    Http3Client::Impl& c = *client;
    c.resume(s);
    std::size_t limit = std::max<std::size_t>(c.config.stream_output_bytes, 1);
    std::unique_lock<fibers::mutex> lock(c.mutex());
    while (s.out_bytes >= limit && !s.reset && s.open && !s.stopped) {
        s.cv.wait(lock);
    }
    if (s.reset || !s.open) {
        return c.closed_error(s);
    }
    return {};
}

Expected<void> Http3Stream::finish(const Headers& trailers)
{
    State& s = *state_;
    auto client = s.c.lock();
    if (!client) {
        return client_gone(s.id);
    }
    Http3Client::Impl& c = *client;
    if (s.out_eof || s.stopped) {
        return {};
    }
    if (s.reset || !s.open) {
        return c.closed_error(s);
    }
    if (!trailers.empty())
    {
        std::vector<std::string> names;
        names.reserve(trailers.size());
        for (auto& t: trailers) {
            names.push_back(lower(t.first));
        }
        std::vector<nghttp3_nv> nva;
        for (std::size_t i = 0; i < trailers.size(); i++) {
            nva.push_back(make_nv3(names[i], trailers[i].second));
        }
        int rv = nghttp3_conn_submit_trailers(c.h3, s.id, nva.data(), nva.size());
        if (rv != 0) {
            return make_error(ErrorCode::IO, "HTTP/3 to {}: nghttp3 submit_trailers: {}", c.peer_text(), nghttp3_strerror(rv));
        }
    }
    s.out_eof = true;
    c.resume(s);
    return {};
}

Expected<ClientResponse> Http3Stream::response()
{
    State& s = *state_;
    auto client = s.c.lock();
    if (!client) {
        return client_gone(s.id);
    }
    {
        std::unique_lock<fibers::mutex> lock(client->mutex());
        while (!s.head_done && !s.reset && s.open) {
            s.cv.wait(lock);
        }
    }
    if (!s.head_done) {
        return client->closed_error(s);
    }
    ClientResponse head;
    head.status = s.head.status;
    head.headers = s.head.headers;
    head.version_minor = 0;
    return head;
}

Expected<std::span<const uint8_t>> Http3Stream::read()
{
    State& s = *state_;
    auto client = s.c.lock();
    if (!client) {
        return client_gone(s.id);
    }
    Http3Client::Impl& c = *client;
    s.in_current.clear();
    {
        std::unique_lock<fibers::mutex> lock(c.mutex());
        while (s.in_pending.empty() && !s.remote_closed && !s.reset && s.open) {
            s.cv.wait(lock);
        }
    }
    if (!s.in_pending.empty())
    {
        s.in_current.swap(s.in_pending);
        if (s.open) {
            c.consume(s.id, s.in_current.size());
            c.kick();
        }
        return std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(s.in_current.data()), s.in_current.size());
    }
    if (s.remote_closed) {
        return std::span<const uint8_t>{};
    }
    return c.closed_error(s);
}

const Headers& Http3Stream::trailers() const noexcept {return state_->head.trailers;}

void Http3Stream::reset(uint64_t code) noexcept
{
    State& s = *state_;
    auto client = s.c.lock();
    if (!client) {
        s.reset = true;
        s.open = false;
        return;
    }
    Http3Client::Impl& c = *client;
    if (!s.open || s.reset) {
        return;
    }
    s.reset = true;
    s.reset_code = code;
    s.reason = fmt::format("reset by this side ({})", h3_error_name(code));
    if (!c.ended())
    {
        if (c.h3) {
            nghttp3_conn_shutdown_stream_read(c.h3, s.id);
        }
        ngtcp2_conn_shutdown_stream(c.conn(), 0, s.id, code);
        if (!s.in_pending.empty()) {
            ngtcp2_conn_extend_max_offset(c.conn(), s.in_pending.size());
            s.in_pending.clear();
        }
        c.kick();
    }
    s.cv.notify_all();
}

uint64_t Http3Stream::reset_code() const noexcept {return state_->reset_code;}
bool Http3Stream::closed() const noexcept {return !state_->open;}

}
