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

// HTTP/3 on nghttp3 (docs/http-design.md, "HTTP/3"), an application on a
// QUIC connection of QuicLib.
//
// The QUIC connection's callbacks come here without a fiber switch (in the
// endpoint's receiver, or the fiber of a packet another CPU forwarded):
// ngtcp2's stream callbacks and nghttp3's record the request into its stream,
// queue body bytes, post handler fibers and notify. The connection's fiber
// writes what nghttp3 has (next_data()).
//
// Flow control as for HTTP/2: a stream's body bytes stay unconsumed until
// its handler takes them in read(), so a slow handler holds at most the
// stream's window. A response goes through a list of chunks that nghttp3
// points into until the client acknowledges them; write() blocks while
// Http3Config::stream_output_bytes of it are unacknowledged.
//
// Handler fibers are bounded by the client's stream credit: MAX_STREAMS
// grows by one only when a stream has closed and its handler has returned.

#include <memoria/fibers/scheduler.hpp>
#include "h3_connection.hpp"

#include <memoria/reactor/reactor.hpp>

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstring>

namespace memoria::http {

namespace {

using namespace std::chrono_literals;

// stop(): the final GOAWAY follows the shutdown notice after this much.
constexpr auto DRAIN_NOTICE_WAIT = 100ms;

std::chrono::steady_clock::time_point after(std::chrono::milliseconds timeout) noexcept
{
    // Saturated (M-R7: milliseconds::max() overflowed into the past).
    return timeout.count() > 0 ? fibers::detail::deadline_after(timeout)
                               : std::chrono::steady_clock::time_point::max();
}

bool is_peer_gone(const Error& error) noexcept
{
    return has_error_code(error, ErrorCode::END_OF_FILE) || has_error_code(error, ErrorCode::CLOSED);
}

Expected<void> check_headers(const Headers& headers)
{
    for (auto& [name, value]: headers) {
        if (!valid_header_name(name)) {
            return make_error(ErrorCode::INVALID_ARGUMENT, "response header name '{}' is not a token", name);
        }
        if (!valid_header_value(value)) {
            return make_error(ErrorCode::INVALID_ARGUMENT, "the value of response header '{}' has CR, LF or NUL", name);
        }
    }
    return {};
}

std::string lower(std::string_view name)
{
    std::string s(name);
    for (char& ch: s) {
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    return s;
}


}


// ---------------------------------------------------------------- the QUIC port

quic::QuicConfig h3_quic_config(const ServerConfig& config, uint16_t port)
{
    const Http3Config& h3 = config.http3;
    quic::QuicConfig q;
    q.protocol = "HTTP/3";
    q.address = config.address;
    q.port = port;
    q.reuse_port = config.reuse_port;
    q.tls = h3.tls;
    auto idle = h3.idle_timeout.count() > 0 ? h3.idle_timeout : config.timeouts.idle;
    q.idle_timeout = idle.count() > 0 ? idle : std::chrono::milliseconds(0);
    q.handshake_timeout = config.timeouts.header.count() > 0 ? config.timeouts.header : std::chrono::milliseconds(0);
    switch (h3.retry) {
        case Http3Config::Retry::NEVER:      q.retry = quic::QuicConfig::Retry::NEVER; break;
        case Http3Config::Retry::UNDER_LOAD: q.retry = quic::QuicConfig::Retry::UNDER_LOAD; break;
        case Http3Config::Retry::ALWAYS:     q.retry = quic::QuicConfig::Retry::ALWAYS; break;
    }
    q.retry_above_handshakes = h3.retry_above_handshakes;
    q.max_connections = h3.max_connections;
    q.reset_burst = h3.reset_burst;
    q.reset_rate = h3.reset_rate;
    q.ping_burst = h3.ping_burst;
    q.ping_rate = h3.ping_rate;
    q.glitch_burst = h3.glitch_burst;
    q.glitch_rate = h3.glitch_rate;
    q.stateless_reset_burst = h3.stateless_reset_burst;
    q.stateless_reset_rate = h3.stateless_reset_rate;
    // HTTP/3's windows hold: ngtcp2's auto-tuning stops where they are.
    q.max_stream_window = h3.stream_window_bytes;
    q.max_connection_window = h3.connection_window_bytes;
    q.gso = h3.gso;
    q.gro = h3.gro;
    q.receive_buffer = h3.receive_buffer;
    q.send_buffer = h3.send_buffer;
    q.yield_after_bytes = config.yield_after_bytes;
    q.fiber_stack_bytes = config.fiber_stack_bytes;
    return q;
}

Expected<quic::QuicRegistry> h3_registry(ServerCore& core)
{
    const Http3Config& h3 = core.config.http3;
    quic::QuicTransportParams params;
    params.max_streams_bidi = std::max<uint32_t>(h3.max_concurrent_streams, 1);
    params.max_streams_uni = 3;
    params.max_stream_data_bidi_local = h3.stream_window_bytes;
    params.max_stream_data_bidi_remote = h3.stream_window_bytes;
    params.max_stream_data_uni = 256 * 1024;
    params.max_data = h3.connection_window_bytes;

    quic::QuicRegistry registry;
    ServerCore* c = &core;
    LOGOS_TRY_VOID(registry.add({h3_application_info(params), [c](quic::QuicConnection& connection) {
        return std::unique_ptr<quic::QuicApplication>(
            new Http3Application(static_cast<quic::QuicServerConnection&>(connection), *c));
    }}));
    for (auto& app: h3.applications) {
        LOGOS_TRY_VOID(registry.add(app));
    }
    return registry;
}


// ---------------------------------------------------------------- Http3Application

Http3Application::Http3Application(quic::QuicServerConnection& connection, ServerCore& server):
    q_(connection),
    server_(server),
    config_(server.config),
    h3config_(server.config.http3),
    mem_(nghttp3_memory(connection.memory()))
{}

Http3Application::~Http3Application() noexcept
{
    while (first_stream_) {
        H3Stream* s = first_stream_;
        unlink(s);
        delete s;
    }
    if (h3_) {
        nghttp3_conn_del(h3_);
    }
}

int Http3Application::start() noexcept
{
    if (h3_) {
        return 0;
    }
    ngtcp2_conn* conn = q_.conn();
    if (ngtcp2_conn_get_streams_uni_left(conn) < 3) {
        q_.set_app_error(NGHTTP3_H3_STREAM_CREATION_ERROR, "the client allows fewer than 3 unidirectional streams");
        return -1;
    }
    nghttp3_settings settings;
    nghttp3_settings_default(&settings);
    settings.max_field_section_size = config_.limits.max_head_bytes;
    settings.qpack_max_dtable_capacity = h3config_.qpack_table_bytes;
    settings.qpack_encoder_max_dtable_capacity = h3config_.qpack_table_bytes;
    settings.qpack_blocked_streams = h3config_.qpack_blocked_streams;
    settings.glitch_ratelim_burst = h3config_.glitch_burst;
    settings.glitch_ratelim_rate = h3config_.glitch_rate;
    if (nghttp3_conn_server_new(&h3_, &http_callbacks(), &settings, &mem_, this) != 0) {
        h3_ = nullptr;
        return -1;
    }
    const ngtcp2_transport_params* params = ngtcp2_conn_get_local_transport_params(conn);
    nghttp3_conn_set_max_client_streams_bidi(h3_, params->initial_max_streams_bidi);

    int64_t control, encoder, decoder;
    if (ngtcp2_conn_open_uni_stream(conn, &control, nullptr) != 0 ||
        nghttp3_conn_bind_control_stream(h3_, control) != 0 ||
        ngtcp2_conn_open_uni_stream(conn, &encoder, nullptr) != 0 ||
        ngtcp2_conn_open_uni_stream(conn, &decoder, nullptr) != 0 ||
        nghttp3_conn_bind_qpack_streams(h3_, encoder, decoder) != 0)
    {
        return -1;
    }
    return 0;
}

void Http3Application::drain() noexcept
{
    if (!h3_) {
        // Nothing was asked yet: no GOAWAY to give.
        q_.close(H3_NO_ERROR, "");
        return;
    }
    // A GOAWAY with the largest stream ID first: requests in flight still
    // count. The real one follows (RFC 9114, 5.2).
    nghttp3_conn_submit_shutdown_notice(h3_);
    if (open_streams_ == 0) {
        submit_final_goaway();
    }
    else {
        auto pto = std::chrono::nanoseconds(2 * ngtcp2_conn_get_pto(q_.conn()));
        drain_deadline_ = Clock::now() + std::max<Clock::duration>(DRAIN_NOTICE_WAIT, pto);
    }
    kick();
    // Sessions do not end by themselves: their handlers are told.
    for (H3Stream* s = first_stream_; s; s = s->next_) {
        if (s->session_) {
            s->signal();
        }
    }
}

bool Http3Application::drained() const noexcept
{
    return final_goaway_ && h3_ && open_streams_ == 0 && live_handlers_ == 0 && nghttp3_conn_is_drained(h3_);
}

void Http3Application::on_deadline(Clock::time_point now) noexcept
{
    if (drain_deadline_ <= now) {
        submit_final_goaway();
    }
}


// ---------------------------------------------------------------- the write loop

ngtcp2_ssize Http3Application::next_data(int64_t& stream_id, bool& fin, ngtcp2_vec* vec, std::size_t veccnt) noexcept
{
    int f = 0;
    nghttp3_ssize count = nghttp3_conn_writev_stream(h3_, &stream_id, &f, reinterpret_cast<nghttp3_vec*>(vec), veccnt);
    if (count < 0) {
        q_.set_app_error(nghttp3_err_infer_quic_app_error_code(static_cast<int>(count)));
        return -1;
    }
    fin = f != 0;
    return count;
}

int Http3Application::data_written(int64_t stream_id, uint64_t bytes) noexcept
{
    if (int rv = nghttp3_conn_add_write_offset(h3_, stream_id, bytes); rv != 0) {
        q_.set_app_error(nghttp3_err_infer_quic_app_error_code(rv));
        return -1;
    }
    return 0;
}

int Http3Application::stream_blocked(int64_t stream_id) noexcept
{
    nghttp3_conn_block_stream(h3_, stream_id);
    return 0;
}

int Http3Application::stream_shut_wr(int64_t stream_id) noexcept
{
    // The client's STOP_SENDING (ngtcp2 reset the stream's sending side), or
    // our own reset.
    if (H3Stream* s = stream_of(stream_id); s && !s->reset_) {
        if (!peer_cancelled(stream_id, "the client stopped reading the response")) {
            return -1;
        }
    }
    nghttp3_conn_shutdown_stream_write(h3_, stream_id);
    return 0;
}


// ---------------------------------------------------------------- ngtcp2's stream callbacks

int Http3Application::recv_stream_data(uint32_t flags, int64_t stream_id, std::span<const uint8_t> data) noexcept
{
    if (!h3_) {
        return 0;
    }
    nghttp3_ssize n = nghttp3_conn_read_stream2(h3_, stream_id, data.data(), data.size(), flags & NGTCP2_STREAM_DATA_FLAG_FIN,
                                                ngtcp2_conn_get_timestamp(q_.conn()));
    if (n < 0) {
        q_.set_app_error(nghttp3_err_infer_quic_app_error_code(static_cast<int>(n)), nghttp3_strerror(static_cast<int>(n)));
        return -1;
    }
    // Framing and QPACK bytes: consumed at once. Body bytes are the
    // handlers' (recv_data).
    consume(stream_id, static_cast<std::size_t>(n));
    return 0;
}

int Http3Application::acked_stream_data(int64_t stream_id, uint64_t bytes) noexcept
{
    if (h3_ && nghttp3_conn_add_ack_offset(h3_, stream_id, bytes) != 0) {
        return -1;
    }
    return 0;
}

int Http3Application::stream_close(uint32_t flags, int64_t stream_id, uint64_t app_error_code) noexcept
{
    if (!(flags & NGTCP2_STREAM_CLOSE_FLAG_APP_ERROR_CODE_SET)) {
        app_error_code = H3_NO_ERROR;
    }
    if (!h3_) {
        return 0;
    }
    int rv = nghttp3_conn_close_stream(h3_, stream_id, app_error_code);
    if (rv == NGHTTP3_ERR_STREAM_NOT_FOUND) {
        // nghttp3 never saw it: its credit comes back now.
        if (ngtcp2_is_bidi_stream(stream_id) && !ngtcp2_conn_is_local_stream(q_.conn(), stream_id)) {
            ngtcp2_conn_extend_max_streams_bidi(q_.conn(), 1);
        }
        return 0;
    }
    if (rv != 0) {
        q_.set_app_error(nghttp3_err_infer_quic_app_error_code(rv), nghttp3_strerror(rv));
        return -1;
    }
    return 0;
}

// RESET_STREAM from the client.
int Http3Application::stream_reset(int64_t stream_id, uint64_t, uint64_t app_error_code) noexcept
{
    if (!peer_cancelled(stream_id, fmt::format("the client reset the stream ({})", h3_error_name(app_error_code)))) {
        return -1;
    }
    if (h3_ && nghttp3_conn_shutdown_stream_read(h3_, stream_id) != 0) {
        return -1;
    }
    if (H3Stream* s = stream_of(stream_id); s && s->reset_ && s->open_) {
        // The request will not complete: neither will the response.
        ngtcp2_conn_shutdown_stream_write(q_.conn(), 0, stream_id, H3_REQUEST_CANCELLED);
    }
    return 0;
}

// This side stopped reading (ngtcp2 calls it for ours, not for the client's
// STOP_SENDING, which stream_shut_wr() finds).
int Http3Application::stream_stop_sending(int64_t stream_id, uint64_t) noexcept
{
    if (h3_ && nghttp3_conn_shutdown_stream_read(h3_, stream_id) != 0) {
        return -1;
    }
    return 0;
}

int Http3Application::extend_max_remote_streams(bool bidi, uint64_t max_streams) noexcept
{
    if (bidi && h3_) {
        nghttp3_conn_set_max_client_streams_bidi(h3_, max_streams);
    }
    return 0;
}

int Http3Application::extend_max_stream_data(int64_t stream_id, uint64_t) noexcept
{
    if (h3_ && nghttp3_conn_unblock_stream(h3_, stream_id) != 0) {
        return -1;
    }
    return 0;
}

void Http3Application::check_deadlines(Clock::time_point now) noexcept
{
    if (!q_.state_open() || q_.aborted()) {
        return;
    }
    for (H3Stream* s = first_stream_; s; s = s->next_)
    {
        if (s->header_deadline_ <= now) {
            s->header_deadline_ = Clock::time_point::max();
            server_.stats.timeouts++;
            reset_stream(*s, H3_REQUEST_INCOMPLETE, fmt::format("no complete header section for {} ms",
                                                                config_.timeouts.header.count()));
        }
        if (s->body_deadline_ <= now) {
            s->body_deadline_ = Clock::time_point::max();
            server_.stats.timeouts++;
            reset_stream(*s, H3_REQUEST_CANCELLED, fmt::format("no request body for {} ms", config_.timeouts.body.count()));
        }
        if (s->stall_deadline_ <= now) {
            s->stall_deadline_ = Clock::time_point::max();
            server_.stats.timeouts++;
            reset_stream(*s, H3_REQUEST_CANCELLED, fmt::format("the client took none of the response for {} ms",
                                                               config_.timeouts.write.count()));
        }
    }
}

void Http3Application::set_keepalive() noexcept
{
    if (!q_.conn() || !q_.state_open()) {
        return;
    }
    auto keepalive = config_.sessions.keepalive;
    bool on = live_sessions_ > 0 && keepalive.count() > 0;
    ngtcp2_conn_set_keep_alive_timeout(q_.conn(), on ? to_quic_duration(keepalive) : UINT64_MAX);
    kick();
}

void Http3Application::submit_final_goaway() noexcept
{
    drain_deadline_ = Clock::time_point::max();
    if (final_goaway_ || !q_.state_open() || !h3_) {
        return;
    }
    final_goaway_ = true;
    nghttp3_conn_shutdown(h3_);
    kick();
}

void Http3Application::cancel_all(std::string_view reason) noexcept
{
    for (H3Stream* s = first_stream_; s; s = s->next_) {
        if (!s->reset_) {
            s->reset_ = true;
            s->reset_reason_ = reason;
        }
        s->wake();
        s->signal();
    }
}

void Http3Application::wait_handlers()
{
    std::unique_lock<fibers::mutex> lock(mutex_);
    handlers_cv_.wait(lock, [this] { return live_handlers_ == 0; });
}

void Http3Application::reset_stream(H3Stream& s, uint64_t code, std::string reason) noexcept
{
    if (s.reset_ || !s.open_) {
        return;
    }
    s.reset_ = true;
    s.reset_reason_ = std::move(reason);
    s.discard_ = true;
    if (q_.state_open() && !q_.aborted())
    {
        if (!s.in_pending_.empty()) {
            ngtcp2_conn_extend_max_offset(q_.conn(), s.in_pending_.size());
            s.in_pending_.clear();
        }
        // ngtcp2 delivers nothing more; nghttp3 learns at the close (this
        // may run inside one of its callbacks, which must not call it).
        ngtcp2_conn_shutdown_stream(q_.conn(), 0, s.id_, code);
        if (code != H3_NO_ERROR) {
            server_.stats.h3_resets_sent++;
        }
        kick();
    }
    s.wake();
    s.signal();
}

bool Http3Application::peer_cancelled(int64_t id, std::string_view why) noexcept
{
    H3Stream* s = stream_of(id);
    if (s && s->cancel_counted_) {
        return true;
    }
    if (s) {
        s->cancel_counted_ = true;
    }
    // Rapid reset (CVE-2023-44487) in QUIC: streams opened and abandoned.
    if (!q_.take_reset()) {
        q_.set_app_error(H3_EXCESSIVE_LOAD, "too many streams reset");
        return false;
    }
    stream_cancelled(id, why);
    return true;
}

void Http3Application::stream_cancelled(int64_t id, std::string_view why) noexcept
{
    H3Stream* s = stream_of(id);
    if (!s) {
        return;
    }
    bool done = s->response_finished_ && s->eof_given_ && !s->handler_running_;
    if (!s->reset_ && !done) {
        s->reset_ = true;
        s->reset_reason_ = why;
        s->discard_ = true;
        if (!s->in_pending_.empty()) {
            ngtcp2_conn_extend_max_offset(q_.conn(), s->in_pending_.size());
            s->in_pending_.clear();
        }
    }
    s->wake();
    s->signal();
}


// ---------------------------------------------------------------- H3Stream

H3Stream::H3Stream(Http3Application& connection, int64_t id):
    c_(connection),
    id_(id),
    request_(std::pmr::get_default_resource())
{
    request_.version_major_ = 3;
    request_.version_minor_ = 0;
    body_limit_ = connection.config_.limits.max_body_bytes;
}

H3Stream::~H3Stream() noexcept = default;

Unexpected H3Stream::closed_error() const
{
    return make_error(ErrorCode::CLOSED, "HTTP/3 stream {} of {}: {}", id_, c_.q_.peer_text(), reset_reason_);
}

uint64_t H3Stream::unsent() const noexcept
{
    uint64_t n = 0;
    for (std::size_t i = send_chunk_; i < out_.size(); i++) {
        n += out_[i].size();
    }
    return n;
}

void H3Stream::resume() noexcept
{
    if (blocked_ && c_.q_.state_open() && c_.h3_ && !reset_) {
        blocked_ = false;
        nghttp3_conn_resume_stream(c_.h3_, id_);
    }
    c_.kick();
}

Expected<std::span<const uint8_t>> H3Stream::read()
{
    in_current_.clear();
    {
        std::unique_lock<fibers::mutex> lock(c_.mutex_);
        while (in_pending_.empty() && !remote_closed_ && !reset_ && !body_too_large_)
        {
            // A session waits for its peer as long as the session lasts.
            if (!session_) {
                body_deadline_ = after(c_.config_.timeouts.body);
            }
            cv_.wait(lock);
        }
        body_deadline_ = Clock::time_point::max();
    }
    if (reset_) {
        return closed_error();
    }
    if (body_too_large_) {
        return make_error(ErrorCode::OUT_OF_SPACE, "the request body on HTTP/3 stream {} is larger than {} bytes", id_, body_limit_);
    }
    if (!in_pending_.empty())
    {
        // What the handler takes opens the window for as much again.
        in_current_.swap(in_pending_);
        c_.consume(id_, in_current_.size());
        c_.kick();
        return std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(in_current_.data()), in_current_.size());
    }
    return std::span<const uint8_t>{};
}

Expected<void> H3Stream::submit_head(int status, const Headers& headers, std::optional<uint64_t> length)
{
    if (reset_ || !c_.q_.state_open()) {
        return closed_error();
    }
    if (response_started_) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "ResponseWriter::start(): the response is started already");
    }
    if (status < 200 || status > 999) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "response status {} is not a final status", status);
    }
    LOGOS_TRY_VOID(check_headers(headers));

    char status_text[8];
    auto st = std::to_chars(status_text, status_text + sizeof(status_text), status);
    char length_text[24];
    std::size_t length_size = 0;
    bool body_less = status_has_no_body(status);
    if (length && !body_less) {
        length_size = static_cast<std::size_t>(std::to_chars(length_text, length_text + sizeof(length_text), *length).ptr - length_text);
    }

    // HTTP/3 field names are lower case; nghttp3 copies the fields.
    std::vector<std::string> names;
    names.reserve(headers.size());
    std::vector<nghttp3_nv> nva;
    nva.reserve(headers.size() + 3);
    nva.push_back(make_nv3(":status", std::string_view(status_text, static_cast<std::size_t>(st.ptr - status_text))));
    for (auto& [name, value]: headers) {
        if (!h3_server_owned_header(name)) {
            names.push_back(lower(name));
        }
    }
    std::size_t k = 0;
    for (auto& [name, value]: headers) {
        if (!h3_server_owned_header(name)) {
            nva.push_back(make_nv3(names[k++], value));
        }
    }
    if (length_size) {
        nva.push_back(make_nv3("content-length", std::string_view(length_text, length_size)));
    }
    nva.push_back(make_nv3("date", http_date()));

    no_body_ = body_less || request_.method() == Method::HEAD;
    nghttp3_data_reader reader{read_data};
    int rv = nghttp3_conn_submit_response(c_.h3_, id_, nva.data(), nva.size(), no_body_ ? nullptr : &reader);
    if (rv != 0) {
        return make_error(ErrorCode::IO, "HTTP/3 with {}: nghttp3 submit_response: {}", c_.q_.peer_text(), nghttp3_strerror(rv));
    }
    response_started_ = true;
    length_ = body_less ? std::optional<uint64_t>(0) : length;
    written_ = 0;
    c_.server_.stats.requests++;
    if (no_body_) {
        out_eof_ = true;
        eof_given_ = true;
    }
    c_.kick();
    return {};
}

Expected<void> H3Stream::respond(Response&& response)
{
    LOGOS_TRY_VOID(submit_head(response.status, response.headers, response.body.size()));
    response_finished_ = true;
    if (!no_body_)
    {
        if (!response.body.empty()) {
            out_bytes_ += response.body.size();
            out_.emplace_back(std::move(response.body));
            stall_deadline_ = after(c_.config_.timeouts.write);
        }
        out_eof_ = true;
        ServerStats& stats = c_.server_.stats;
        stats.h3_max_stream_output = std::max(stats.h3_max_stream_output, out_bytes_);
        resume();
    }
    return {};
}

Expected<void> H3Stream::start(int status, const Headers& headers, std::optional<uint64_t> content_length) {
    return submit_head(status, headers, content_length);
}

Expected<bool> H3Stream::can_write(std::size_t size)
{
    if (!response_started_ || response_finished_) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "ResponseWriter::write(): the response is {}",
                          response_started_ ? "finished" : "not started");
    }
    if (reset_) {
        return closed_error();
    }
    if (no_body_ || size == 0) {
        return false;
    }
    if (length_ && written_ + size > *length_) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "ResponseWriter::write(): {} bytes are more than the Content-Length {}",
                          written_ + size, *length_);
    }
    written_ += size;
    if (out_bytes_ == 0) {
        stall_deadline_ = after(c_.config_.timeouts.write);
    }
    out_bytes_ += size;
    return true;
}

Expected<void> H3Stream::write(std::string_view data)
{
    LOGOS_TRY(bool any, can_write(data.size()));
    if (!any) {
        return {};
    }
    out_.emplace_back(std::string(data));
    return wrote();
}

Expected<void> H3Stream::write_owned(OwnedBytes bytes)
{
    LOGOS_TRY(bool any, can_write(bytes.size()));
    if (!any) {
        return {};
    }
    // nghttp3 points into the bytes until the client acknowledges them.
    out_.emplace_back(std::move(bytes));
    return wrote();
}

Expected<void> H3Stream::wrote()
{
    ServerStats& stats = c_.server_.stats;
    stats.h3_max_stream_output = std::max(stats.h3_max_stream_output, out_bytes_);
    resume();

    std::size_t limit = std::max<std::size_t>(c_.h3config_.stream_output_bytes, 1);
    std::unique_lock<fibers::mutex> lock(c_.mutex_);
    while (out_bytes_ >= limit && !reset_) {
        cv_.wait(lock);
    }
    if (reset_) {
        return closed_error();
    }
    return {};
}

Expected<void> H3Stream::flush()
{
    if (reset_) {
        return closed_error();
    }
    c_.kick();
    std::unique_lock<fibers::mutex> lock(c_.mutex_);
    while (send_chunk_ < out_.size() && !reset_) {
        cv_.wait(lock);
    }
    if (reset_) {
        return closed_error();
    }
    return {};
}

Expected<void> H3Stream::finish(const Headers& trailers)
{
    if (!response_started_) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "ResponseWriter::finish(): the response is not started");
    }
    if (response_finished_) {
        return {};
    }
    response_finished_ = true;
    if (no_body_) {
        return {};
    }
    if (reset_) {
        return closed_error();
    }
    if (length_ && written_ < *length_) {
        c_.reset_stream(*this, H3_INTERNAL_ERROR, "the response body is shorter than its Content-Length");
        return make_error(ErrorCode::INVALID_ARGUMENT, "the response body has {} of the {} bytes of its Content-Length",
                          written_, *length_);
    }
    LOGOS_TRY_VOID(check_headers(trailers));
    for (auto& t: trailers) {
        if (!h3_server_owned_header(t.first)) {
            trailers_.emplace_back(lower(t.first), t.second);
        }
    }
    if (!trailers_.empty())
    {
        // Sent after the body, whatever read_data's flags say.
        std::vector<nghttp3_nv> nva;
        nva.reserve(trailers_.size());
        for (auto& [name, value]: trailers_) {
            nva.push_back(make_nv3(name, value));
        }
        int rv = nghttp3_conn_submit_trailers(c_.h3_, id_, nva.data(), nva.size());
        if (rv != 0) {
            return make_error(ErrorCode::IO, "HTTP/3 with {}: nghttp3 submit_trailers: {}", c_.q_.peer_text(), nghttp3_strerror(rv));
        }
    }
    out_eof_ = true;
    resume();
    return {};
}

nghttp3_ssize H3Stream::read_data(nghttp3_conn*, int64_t, nghttp3_vec* vec, std::size_t veccnt, uint32_t* pflags,
                                  void*, void* stream_user_data)
{
    auto* s = static_cast<H3Stream*>(stream_user_data);
    if (!s) {
        return NGHTTP3_ERR_CALLBACK_FAILURE;
    }
    std::size_t n = 0;
    // Whole chunks; nghttp3 keeps the pointers until acked() releases them.
    while (n < veccnt && s->send_chunk_ < s->out_.size())
    {
        OutChunk& chunk = s->out_[s->send_chunk_++];
        vec[n].base = const_cast<uint8_t*>(chunk.data());
        vec[n].len = chunk.size();
        n++;
    }
    if (n > 0) {
        s->wake();      // flush() waits for this
    }
    if (s->out_eof_ && s->send_chunk_ == s->out_.size()) {
        *pflags |= NGHTTP3_DATA_FLAG_EOF;
        s->eof_given_ = true;
        return static_cast<nghttp3_ssize>(n);
    }
    if (n == 0) {
        s->blocked_ = true;
        return NGHTTP3_ERR_WOULDBLOCK;
    }
    return static_cast<nghttp3_ssize>(n);
}

void H3Stream::acked(uint64_t bytes) noexcept
{
    while (bytes > 0 && !out_.empty())
    {
        std::size_t left = out_.front().size() - acked_pos_;
        std::size_t take = static_cast<std::size_t>(std::min<uint64_t>(bytes, left));
        acked_pos_ += take;
        bytes -= take;
        out_bytes_ -= take;
        if (acked_pos_ == out_.front().size()) {
            out_.pop_front();
            acked_pos_ = 0;
            if (send_chunk_ > 0) {
                send_chunk_--;
            }
        }
    }
    // Progress: a client that stops acknowledging runs out of time only
    // when nothing moves.
    stall_deadline_ = out_bytes_ > 0 ? after(c_.config_.timeouts.write) : Clock::time_point::max();
    wake();
}

std::string H3Stream::address() const {
    return c_.q_.peer().to_string();
}

bool H3Stream::draining() const noexcept {
    return c_.q_.draining();
}

void H3Stream::close_now() noexcept
{
    if (reset_ || !open_ || !c_.q_.state_open() || c_.q_.aborted()) {
        if (!reset_) {
            reset_ = true;
            reset_reason_ = "the stream was closed by this side";
        }
        wake();
        return;
    }
    if (!(response_finished_ && eof_given_)) {
        cancel_counted_ = true;
        c_.reset_stream(*this, H3_REQUEST_CANCELLED, "the stream was closed by this side");
        return;
    }
    // The response is out: stop reading what the client still sends
    // (STOP_SENDING H3_NO_ERROR, RFC 9114, 4.1).
    reset_ = true;
    reset_reason_ = "the stream was closed by this side";
    discard_ = true;
    cancel_counted_ = true;     // the client's answer to it is not a reset of its own
    if (!in_pending_.empty()) {
        c_.consume(id_, in_pending_.size());
        in_pending_.clear();
    }
    if (!remote_closed_) {
        ngtcp2_conn_shutdown_stream_read(c_.q_.conn(), 0, id_, H3_NO_ERROR);
    }
    c_.kick();
    wake();
}


// ---------------------------------------------------------------- streams

H3Stream* Http3Application::stream_of(int64_t id) noexcept
{
    for (H3Stream* s = first_stream_; s; s = s->next_) {
        if (s->id_ == id) {
            return s;
        }
    }
    return nullptr;
}

void Http3Application::link(H3Stream* s) noexcept
{
    s->prev_ = nullptr;
    s->next_ = first_stream_;
    if (first_stream_) {
        first_stream_->prev_ = s;
    }
    first_stream_ = s;
}

void Http3Application::unlink(H3Stream* s) noexcept
{
    if (s->prev_) {
        s->prev_->next_ = s->next_;
    }
    else {
        first_stream_ = s->next_;
    }
    if (s->next_) {
        s->next_->prev_ = s->prev_;
    }
    s->prev_ = s->next_ = nullptr;
}

void Http3Application::return_credit(H3Stream& s) noexcept
{
    if (s.credit_returned_) {
        return;
    }
    s.credit_returned_ = true;
    if (q_.state_open() && !q_.aborted()) {
        ngtcp2_conn_extend_max_streams_bidi(q_.conn(), 1);
        kick();
    }
}

void Http3Application::release(H3Stream* s) noexcept
{
    if (s->open_ || s->handler_running_) {
        return;
    }
    return_credit(*s);
    unlink(s);
    delete s;
}

void Http3Application::consume(int64_t id, std::size_t bytes) noexcept
{
    if (bytes > 0 && q_.state_open() && !q_.aborted()) {
        ngtcp2_conn_extend_max_stream_offset(q_.conn(), id, bytes);
        ngtcp2_conn_extend_max_offset(q_.conn(), bytes);
    }
}

void Http3Application::dispatch(H3Stream& s) noexcept
{
    Request& r = s.request_;
    if (s.has_authority_ && !s.has_host_)
    {
        // The handlers look for Host, which HTTP/3 carries as :authority.
        Request::Field host{};
        host.name_offset = static_cast<uint32_t>(r.text_.size());
        r.text_.append("host");
        host.name_size = 4;
        host.value_offset = s.authority_offset_;
        host.value_size = s.authority_size_;
        r.headers_.push_back(host);
    }
    s.match_ = server_.routes.find(r.method(), r.path());
    if (s.match_.route) {
        s.body_limit_ = s.match_.route->options.max_body_bytes.value_or(config_.limits.max_body_bytes);
        if (s.match_.route->session_handler) {
            // A session has no body limit: it lasts as long as both sides want.
            s.session_ = true;
            s.body_limit_ = UINT64_MAX;
        }
    }

    auto answer_only = [&](std::string_view status) {
        server_.stats.rejected++;
        nghttp3_nv nv = make_nv3(":status", status);
        nghttp3_conn_submit_response(h3_, s.id_, &nv, 1, nullptr);
        s.response_started_ = s.response_finished_ = true;
        s.eof_given_ = true;
        s.discard_ = true;
        kick();
    };
    if (s.head_too_large_) {
        answer_only("431");
        return;
    }
    if (s.session_)
    {
        const SessionConfig& sc = config_.sessions;
        if (live_sessions_ >= sc.max_per_connection || server_.stats.live_sessions >= sc.max_per_server) {
            server_.stats.sessions_refused++;
            answer_only("503");
            return;
        }
        live_sessions_++;
        live_handlers_++;
        server_.stats.sessions++;
        server_.stats.live_sessions++;
        // Counted apart from requests: its stream credit comes back now.
        return_credit(s);
        set_keepalive();
        s.handler_running_ = true;
        fibers::fiber(fibers::attributes{"http3 session", h3config_.handler_stack_bytes}, [this, &s] {
            serve_stream(s);
        }).detach();
        return;
    }
    if (live_handlers_ - live_sessions_ >= std::max<uint32_t>(h3config_.max_concurrent_streams, 1))
    {
        // The stream credit keeps this from happening; a second bound costs
        // nothing.
        reset_stream(s, H3_REQUEST_REJECTED, "refused");
        return;
    }

    live_handlers_++;
    server_.stats.h3_max_handlers = std::max<uint64_t>(server_.stats.h3_max_handlers, live_handlers_);
    server_.stats.h3_streams++;
    s.handler_running_ = true;
    // Posted, not run: a callback must not switch fibers.
    fibers::fiber(fibers::attributes{"http3 stream", h3config_.handler_stack_bytes}, [this, &s] {
        serve_stream(s);
    }).detach();
}

void Http3Application::serve_stream(H3Stream& s)
{
    Request& r = s.request_;
    Expected<void> result;

    const Routes::Match& match = s.match_;
    if (r.method() == Method::CONNECT) {
        server_.stats.rejected++;
        result = s.respond(Response::text(501, "501 Not Implemented: CONNECT is not supported\n"));
    }
    else if (!match.route)
    {
        server_.stats.rejected++;
        Response response = match.path_known ? Response::text(405, "405 Method Not Allowed\n")
                                             : Response::text(404, "404 Not Found\n");
        if (match.path_known) {
            response.header("Allow", match.allow);
        }
        result = s.respond(std::move(response));
    }
    else
    {
        const Routes::Route& route = *match.route;
        if ((r.content_length() && *r.content_length() > s.body_limit_) || s.body_too_large_)
        {
            server_.stats.rejected++;
            s.body_too_large_ = true;
            result = s.respond(Response::text(413, "413 Content Too Large: the request body is too large\n"));
        }
        else if (route.handler)
        {
            if (auto length = r.content_length()) {
                r.body_.reserve(*length);       // at most the body limit
            }
            Expected<void> body;
            while (true)
            {
                auto piece = s.read();
                if (!piece) {
                    body = std::unexpected(std::move(piece.error()));
                    break;
                }
                if (piece->empty()) {
                    break;
                }
                r.body_.append(reinterpret_cast<const char*>(piece->data()), piece->size());
            }
            if (!body)
            {
                if (s.body_too_large_) {
                    server_.stats.rejected++;
                    result = s.respond(Response::text(413, "413 Content Too Large: the request body is too large\n"));
                }
            }
            else
            {
                auto response = route.handler(r);
                if (!response) {
                    server_.stats.handler_errors++;
                    server_.report(response.error());
                    result = s.respond(Response::text(500, "500 Internal Server Error\n"));
                }
                else
                {
                    result = s.respond(std::move(*response));
                    if (!result && !s.response_started_ && has_error_code(result.error(), ErrorCode::INVALID_ARGUMENT)) {
                        server_.stats.handler_errors++;
                        server_.report(result.error());
                        result = s.respond(Response::text(500, "500 Internal Server Error\n"));
                    }
                }
            }
        }
        else
        {
            auto handled = route.session_handler ? route.session_handler(r, s) : route.stream_handler(r, s, s);
            s.observer_ = nullptr;
            if (s.reset_) {
                // The client can't be answered.
            }
            else if (s.body_too_large_ && !s.response_started_) {
                server_.stats.rejected++;
                result = s.respond(Response::text(413, "413 Content Too Large: the request body is too large\n"));
            }
            else if (!handled)
            {
                if (!is_peer_gone(handled.error())) {
                    server_.stats.handler_errors++;
                    server_.report(handled.error());
                }
                if (!s.response_started_) {
                    result = s.respond(Response::text(500, "500 Internal Server Error\n"));
                }
                else {
                    reset_stream(s, H3_INTERNAL_ERROR, "the handler failed");
                }
            }
            else if (!s.response_started_)
            {
                server_.stats.handler_errors++;
                server_.report(make_error(ErrorCode::INTERNAL, "the handler of {} {} returned without a response",
                                          r.method_name(), r.path()));
                result = s.respond(Response::text(500, "500 Internal Server Error\n"));
            }
            else if (!s.response_finished_)
            {
                auto finished = s.finish({});
                if (!finished && !is_peer_gone(finished.error())) {
                    server_.stats.handler_errors++;
                    server_.report(finished.error());
                }
            }
        }
    }
    finish_stream(s, std::move(result));
}

void Http3Application::finish_stream(H3Stream& s, Expected<void> result)
{
    if (!result && !s.reset_ && !q_.aborted())
    {
        if (!is_peer_gone(result.error())) {
            server_.stats.handler_errors++;
            server_.report(result.error());
        }
        reset_stream(s, H3_INTERNAL_ERROR, "the response failed");
    }
    if (!s.remote_closed_ && s.open_ && !s.reset_ && q_.state_open() && !q_.aborted())
    {
        // Answered before the request ended: the rest is not wanted
        // (RFC 9114, 4.1), and its window goes back.
        s.discard_ = true;
        if (!s.in_pending_.empty()) {
            consume(s.id_, s.in_pending_.size());
            s.in_pending_.clear();
        }
        ngtcp2_conn_shutdown_stream_read(q_.conn(), 0, s.id_, H3_NO_ERROR);
    }
    s.in_current_.clear();
    s.body_deadline_ = Clock::time_point::max();
    s.handler_running_ = false;
    s.observer_ = nullptr;
    live_handlers_--;
    if (s.session_) {
        live_sessions_--;
        server_.stats.live_sessions--;
        set_keepalive();
    }
    handlers_cv_.notify_all();
    kick();
    release(&s);
}


// ---------------------------------------------------------------- nghttp3 callbacks

const nghttp3_callbacks& Http3Application::http_callbacks() noexcept
{
    static const nghttp3_callbacks callbacks = [] {
        nghttp3_callbacks cb{};
        cb.rand = quic_random;

        cb.begin_headers = [](nghttp3_conn* h3, int64_t stream_id, void* ud, void* sud) -> int {
            Http3Application& c = self(ud);
            if (sud) {
                return 0;
            }
            auto* s = new H3Stream(c, stream_id);
            c.link(s);
            c.open_streams_++;
            s->header_deadline_ = after(c.config_.timeouts.header);
            nghttp3_conn_set_stream_user_data(h3, stream_id, s);
            return 0;
        };
        auto on_field = [](nghttp3_conn*, int64_t, int32_t, nghttp3_rcbuf* name, nghttp3_rcbuf* value, uint8_t,
                           void* ud, void* sud) -> int {
            Http3Application& c = self(ud);
            auto* s = static_cast<H3Stream*>(sud);
            if (!s || s->head_too_large_) {
                // Past the limit the section is still decoded (QPACK's state
                // must stay in step) but nothing is kept: a bomb costs no
                // memory.
                return 0;
            }
            std::string_view n = rcbuf_view(name);
            std::string_view v = rcbuf_view(value);
            s->header_bytes_ += n.size() + v.size() + 32;
            if (n.empty() || n[0] != ':') {
                s->field_count_++;
            }
            if (s->header_bytes_ > c.config_.limits.max_head_bytes || s->field_count_ > c.config_.limits.max_headers) {
                s->head_too_large_ = true;
                return 0;
            }

            Request& r = s->request_;
            std::pmr::string& text = r.text_;
            if (!s->in_trailers_ && !n.empty() && n[0] == ':')
            {
                // nghttp3 checked the pseudo-header fields (RFC 9114, 4.3.1).
                auto offset = static_cast<uint32_t>(text.size());
                text.append(v);
                auto size = static_cast<uint32_t>(v.size());
                if (n == ":method") {
                    r.method_ = {offset, size, 0, 0};
                    r.method_id_ = method_of_name(v);
                }
                else if (n == ":path") {
                    r.target_ = {offset, size, 0, 0};
                }
                else if (n == ":authority") {
                    s->authority_offset_ = offset;
                    s->authority_size_ = size;
                    s->has_authority_ = true;
                }
                return 0;
            }

            Request::Field f{};
            f.name_offset = static_cast<uint32_t>(text.size());
            text.append(n);
            f.name_size = static_cast<uint32_t>(n.size());
            f.value_offset = static_cast<uint32_t>(text.size());
            text.append(v);
            f.value_size = static_cast<uint32_t>(v.size());
            if (s->in_trailers_) {
                r.trailers_.push_back(f);
                return 0;
            }
            r.headers_.push_back(f);
            if (n == "host") {
                s->has_host_ = true;
            }
            else if (n == "content-length") {
                // nghttp3 checked that it is a number and holds the DATA to it.
                uint64_t length = 0;
                auto [ptr, ec] = std::from_chars(v.data(), v.data() + v.size(), length);
                if (ec == std::errc() && ptr == v.data() + v.size()) {
                    r.content_length_ = length;
                }
            }
            return 0;
        };
        cb.recv_header = on_field;
        cb.recv_trailer = on_field;
        cb.end_headers = [](nghttp3_conn*, int64_t, int fin, void* ud, void* sud) -> int {
            Http3Application& c = self(ud);
            auto* s = static_cast<H3Stream*>(sud);
            if (!s || s->headers_done_) {
                return 0;
            }
            s->headers_done_ = true;
            s->header_deadline_ = Clock::time_point::max();
            if (fin) {
                s->remote_closed_ = true;
            }
            if (c.q_.draining() && c.final_goaway_) {
                // nghttp3 lets streams below the GOAWAY through; they run.
            }
            c.dispatch(*s);
            return 0;
        };
        cb.begin_trailers = [](nghttp3_conn*, int64_t, void*, void* sud) -> int {
            if (auto* s = static_cast<H3Stream*>(sud)) {
                s->in_trailers_ = true;
                s->header_bytes_ = 0;
                s->field_count_ = 0;
                s->head_too_large_ = false;
            }
            return 0;
        };
        cb.end_trailers = [](nghttp3_conn*, int64_t, int fin, void* ud, void* sud) -> int {
            Http3Application& c = self(ud);
            auto* s = static_cast<H3Stream*>(sud);
            if (!s) {
                return 0;
            }
            if (fin) {
                s->remote_closed_ = true;
            }
            if (s->head_too_large_) {
                c.reset_stream(*s, H3_REQUEST_CANCELLED, "the trailer fields are too large");
            }
            s->wake();
            return 0;
        };
        cb.recv_data = [](nghttp3_conn*, int64_t stream_id, const uint8_t* data, std::size_t len, void* ud, void* sud) -> int {
            Http3Application& c = self(ud);
            auto* s = static_cast<H3Stream*>(sud);
            if (!s || s->discard_ || s->reset_) {
                c.consume(stream_id, len);
                return 0;
            }
            s->body_bytes_ += len;
            if (s->body_bytes_ > s->body_limit_)
            {
                s->body_too_large_ = true;
                s->discard_ = true;
                c.consume(stream_id, s->in_pending_.size() + len);
                s->in_pending_.clear();
                s->wake();
                return 0;
            }
            s->in_pending_.append(reinterpret_cast<const char*>(data), len);
            c.server_.stats.h3_max_stream_input = std::max<uint64_t>(c.server_.stats.h3_max_stream_input, s->in_pending_.size());
            s->wake();
            return 0;
        };
        cb.deferred_consume = [](nghttp3_conn*, int64_t stream_id, std::size_t consumed, void* ud, void*) -> int {
            self(ud).consume(stream_id, consumed);
            return 0;
        };
        cb.end_stream = [](nghttp3_conn*, int64_t, void*, void* sud) -> int {
            if (auto* s = static_cast<H3Stream*>(sud)) {
                s->remote_closed_ = true;
                s->wake();
            }
            return 0;
        };
        cb.acked_stream_data = [](nghttp3_conn*, int64_t, uint64_t datalen, void*, void* sud) -> int {
            if (auto* s = static_cast<H3Stream*>(sud)) {
                s->acked(datalen);
            }
            return 0;
        };
        cb.stream_close = [](nghttp3_conn*, int64_t stream_id, uint64_t app_error_code, void* ud, void* sud) -> int {
            Http3Application& c = self(ud);
            auto* s = static_cast<H3Stream*>(sud);
            if (!s)
            {
                if (ngtcp2_is_bidi_stream(stream_id) && !ngtcp2_conn_is_local_stream(c.q_.conn(), stream_id)) {
                    ngtcp2_conn_extend_max_streams_bidi(c.q_.conn(), 1);
                }
                return 0;
            }
            if (!s->in_pending_.empty()) {
                // Received and never taken: the connection's window gets it back.
                ngtcp2_conn_extend_max_offset(c.q_.conn(), s->in_pending_.size());
                s->in_pending_.clear();
            }
            bool complete = s->response_finished_ && s->eof_given_ && app_error_code == H3_NO_ERROR;
            if (!complete && !s->reset_)
            {
                // Abandoned by the client in a way no callback told (a
                // STOP_SENDING that reached nothing to write).
                if (!c.peer_cancelled(stream_id, fmt::format("the stream was reset ({})", h3_error_name(app_error_code)))) {
                    return NGHTTP3_ERR_CALLBACK_FAILURE;
                }
                s->reset_ = true;
            }
            s->open_ = false;
            s->blocked_ = false;
            s->header_deadline_ = s->body_deadline_ = s->stall_deadline_ = Clock::time_point::max();
            s->wake();
            s->signal();
            c.open_streams_--;
            c.release(s);
            c.q_.note_memory();
            return 0;
        };
        cb.stop_sending = [](nghttp3_conn*, int64_t stream_id, uint64_t app_error_code, void* ud, void*) -> int {
            // nghttp3 asks for it (a malformed request, a rejected stream).
            Http3Application& c = self(ud);
            ngtcp2_conn_shutdown_stream_read(c.q_.conn(), 0, stream_id, app_error_code);
            return 0;
        };
        cb.reset_stream = [](nghttp3_conn*, int64_t stream_id, uint64_t app_error_code, void* ud, void*) -> int {
            Http3Application& c = self(ud);
            if (app_error_code != H3_NO_ERROR) {
                c.server_.stats.h3_resets_sent++;
            }
            ngtcp2_conn_shutdown_stream_write(c.q_.conn(), 0, stream_id, app_error_code);
            return 0;
        };
        return cb;
    }();
    return callbacks;
}

}
