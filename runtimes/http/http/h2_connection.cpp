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

// One HTTP/2 connection on nghttp2 (docs/http-design.md, "HTTP/2").
//
// Fibers: the connection's own fiber is the reader (stream -> mem_recv2), a
// second fiber the writer (mem_send2 -> stream), woken by a condition
// variable; the reader never writes, so a client that does not read cannot
// stop the server from reading. Each request stream gets a handler fiber.
//
// nghttp2's callbacks run inside mem_recv2 and mem_send2. They only record
// (the request into its stream, body bytes into the stream's buffer), post
// handler fibers and notify; NoSwitch checks that none of them switched.
// Handler fibers call nghttp2's submit functions, which do not call back.
//
// Flow control: automatic WINDOW_UPDATE is off. A stream's body bytes stay
// unconsumed until its handler takes them in read(), so a slow handler holds
// at most the stream's window, and the client's sending follows its pace.
// Responses go through a buffer per stream that nghttp2's data source reads
// when the window allows; a handler's write() blocks while the buffer holds
// Http2Config::stream_output_bytes.

#include <memoria/fibers/scheduler.hpp>
#include "h2_connection.hpp"

#include <memoria/http/tls.hpp>

#include <memoria/fibers/fiber.hpp>

#include <algorithm>
#include <charconv>
#include <cstring>

namespace memoria::http {

namespace {

using namespace std::chrono_literals;

// A lingering close drops at most this much.
constexpr std::size_t MAX_LINGER_BYTES = 1024 * 1024;
// The writer gathers small frames up to this before a stream write.
constexpr std::size_t WRITE_GATHER = 16 * 1024;
// stop(): the GOAWAY with the last stream follows the shutdown notice after
// the client's PING acknowledgement, or after this (RFC 9113, 6.8).
constexpr auto DRAIN_PING_WAIT = 1000ms;
constexpr uint8_t DRAIN_PING[8] = {'g', 'o', 'a', 'w', 'a', 'y', '?', '!'};
// A connection with sessions and nothing received for a while
// (SessionConfig::keepalive).
constexpr uint8_t KEEPALIVE_PING[8] = {'s', 'e', 's', 's', 'i', 'o', 'n', '?'};

Method method_of_name(std::string_view name) noexcept
{
    static constexpr std::pair<std::string_view, Method> methods[] = {
        {"GET", Method::GET}, {"HEAD", Method::HEAD}, {"POST", Method::POST}, {"PUT", Method::PUT},
        {"DELETE", Method::DELETE}, {"CONNECT", Method::CONNECT}, {"OPTIONS", Method::OPTIONS},
        {"TRACE", Method::TRACE}, {"PATCH", Method::PATCH},
    };
    for (auto& [n, m]: methods) {
        if (n == name) {
            return m;
        }
    }
    return Method::OTHER;
}

// Fields HTTP/2 does not carry (RFC 9113, 8.2.2) and the server's own.
bool server_owned_header(std::string_view name) noexcept
{
    return iequals(name, "content-length") || iequals(name, "transfer-encoding") ||
           iequals(name, "connection") || iequals(name, "date") || iequals(name, "keep-alive") ||
           iequals(name, "proxy-connection") || iequals(name, "upgrade") || iequals(name, "te");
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

bool is_peer_gone(const Error& error) noexcept
{
    return has_error_code(error, ErrorCode::END_OF_FILE) || has_error_code(error, ErrorCode::CLOSED);
}

std::chrono::steady_clock::time_point after(std::chrono::milliseconds timeout) noexcept
{
    // Saturated (M-R7: milliseconds::max() overflowed into the past).
    return timeout.count() > 0 ? fibers::detail::deadline_after(timeout)
                               : std::chrono::steady_clock::time_point::max();
}

}


// ---------------------------------------------------------------- H2Stream

H2Stream::H2Stream(H2Connection& connection, int32_t id):
    c_(connection),
    id_(id),
    request_(std::pmr::get_default_resource())
{
    request_.version_major_ = 2;
    request_.version_minor_ = 0;
    body_limit_ = connection.config_.limits.max_body_bytes;
}

H2Stream::~H2Stream() noexcept = default;

Unexpected H2Stream::closed_error() const
{
    return make_error(ErrorCode::CLOSED, "HTTP/2 stream {} of {}: {}", id_, c_.stream_.peer(), reset_reason_);
}

Expected<std::span<const uint8_t>> H2Stream::read()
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
        return make_error(ErrorCode::OUT_OF_SPACE, "the request body on HTTP/2 stream {} is larger than {} bytes", id_, body_limit_);
    }
    if (!in_pending_.empty())
    {
        // What the handler takes opens the window for as much again.
        in_current_.swap(in_pending_);
        c_.consume(*this, in_current_.size());
        c_.kick();
        return std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(in_current_.data()), in_current_.size());
    }
    return std::span<const uint8_t>{};
}

Expected<void> H2Stream::submit_head(int status, const Headers& headers, std::optional<uint64_t> length)
{
    if (reset_) {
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

    std::vector<nghttp2_nv> nva;
    nva.reserve(headers.size() + 4);
    nva.push_back(make_nv(":status", std::string_view(status_text, static_cast<std::size_t>(st.ptr - status_text))));
    for (auto& [name, value]: headers) {
        if (!server_owned_header(name)) {
            nva.push_back(make_nv(name, value));    // nghttp2 copies and lower-cases the names
        }
    }
    if (length_size) {
        nva.push_back(make_nv("content-length", std::string_view(length_text, length_size)));
    }
    nva.push_back(make_nv("date", http_date()));
    if (!c_.server_.alt_svc.empty() && !has_alt_svc(headers)) {
        nva.push_back(make_nv("alt-svc", c_.server_.alt_svc));
    }

    no_body_ = body_less || request_.method() == Method::HEAD;
    nghttp2_data_provider2 provider{};
    provider.source.ptr = this;
    provider.read_callback = read_body;
    int rv = nghttp2_submit_response2(c_.session_, id_, nva.data(), nva.size(), no_body_ ? nullptr : &provider);
    if (rv != 0) {
        return nghttp2_failure(rv, "submit_response2", c_.stream_.peer());
    }
    response_started_ = true;
    length_ = body_less ? std::optional<uint64_t>(0) : length;
    written_ = 0;
    c_.server_.stats.requests++;
    if (no_body_) {
        out_eof_ = true;
    }
    c_.kick();
    return {};
}

Expected<void> H2Stream::respond(Response&& response)
{
    LOGOS_TRY_VOID(submit_head(response.status, response.headers, response.body.size()));
    response_finished_ = true;
    if (!no_body_) {
        out_.clear();
        out_.push(std::move(response.body));
        out_eof_ = true;
        stall_deadline_ = after(c_.config_.timeouts.write);
        c_.server_.stats.h2_max_stream_output = std::max<uint64_t>(c_.server_.stats.h2_max_stream_output, out_.size());
    }
    return {};
}

Expected<void> H2Stream::start(int status, const Headers& headers, std::optional<uint64_t> content_length) {
    return submit_head(status, headers, content_length);
}

Expected<bool> H2Stream::can_write(std::size_t size)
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
    if (out_size() == 0) {
        stall_deadline_ = after(c_.config_.timeouts.write);
    }
    return true;
}

Expected<void> H2Stream::write(std::string_view data)
{
    LOGOS_TRY(bool any, can_write(data.size()));
    if (!any) {
        return {};
    }
    out_.append(data);
    return wrote();
}

Expected<void> H2Stream::write_owned(OwnedBytes bytes)
{
    LOGOS_TRY(bool any, can_write(bytes.size()));
    if (!any) {
        return {};
    }
    out_.push(std::move(bytes));
    return wrote();
}

Expected<void> H2Stream::wrote()
{
    c_.server_.stats.h2_max_stream_output = std::max<uint64_t>(c_.server_.stats.h2_max_stream_output, out_.size());
    if (deferred_) {
        deferred_ = false;
        nghttp2_session_resume_data(c_.session_, id_);
    }
    c_.kick();

    std::size_t limit = std::max<std::size_t>(c_.config_.http2.stream_output_bytes, 1);
    std::unique_lock<fibers::mutex> lock(c_.mutex_);
    while (out_size() >= limit && !reset_) {
        cv_.wait(lock);
    }
    if (reset_) {
        return closed_error();
    }
    return {};
}

Expected<void> H2Stream::flush()
{
    if (reset_) {
        return closed_error();
    }
    c_.kick();
    std::unique_lock<fibers::mutex> lock(c_.mutex_);
    while (out_size() > 0 && !reset_) {
        cv_.wait(lock);
    }
    if (reset_) {
        return closed_error();
    }
    return {};
}

Expected<void> H2Stream::finish(const Headers& trailers)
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
        c_.reset_stream(*this, NGHTTP2_INTERNAL_ERROR, "the response body is shorter than its Content-Length");
        return make_error(ErrorCode::INVALID_ARGUMENT, "the response body has {} of the {} bytes of its Content-Length",
                          written_, *length_);
    }
    LOGOS_TRY_VOID(check_headers(trailers));
    for (auto& t: trailers) {
        if (!server_owned_header(t.first)) {
            trailers_.push_back(t);
        }
    }
    out_eof_ = true;
    if (out_size() == 0) {
        stall_deadline_ = after(c_.config_.timeouts.write);
    }
    if (deferred_) {
        deferred_ = false;
        nghttp2_session_resume_data(c_.session_, id_);
    }
    c_.kick();
    return {};
}

nghttp2_ssize H2Stream::read_body(nghttp2_session* session, int32_t stream_id, uint8_t* buf, std::size_t length,
                                  uint32_t* data_flags, nghttp2_data_source* source, void*)
{
    H2Stream& s = *static_cast<H2Stream*>(source->ptr);
    std::size_t n = s.out_.take(buf, length);
    if (n > 0)
    {
        // Progress: a client that keeps its window shut runs out of time
        // only when nothing moves. A session's response waits for its next
        // message without a deadline.
        bool waiting = s.out_size() > 0 || (!s.out_eof_ && !s.session_);
        s.stall_deadline_ = waiting ? after(s.c_.config_.timeouts.write) : Clock::time_point::max();
        s.wake();
    }

    if (s.out_eof_ && s.out_size() == 0)
    {
        s.stall_deadline_ = Clock::time_point::max();
        *data_flags |= NGHTTP2_DATA_FLAG_EOF;
        if (!s.trailers_.empty())
        {
            *data_flags |= NGHTTP2_DATA_FLAG_NO_END_STREAM;
            std::vector<nghttp2_nv> nva;
            nva.reserve(s.trailers_.size());
            for (auto& [name, value]: s.trailers_) {
                nva.push_back(make_nv(name, value));
            }
            int rv = nghttp2_submit_trailer(session, stream_id, nva.data(), nva.size());
            if (rv != 0) {
                return NGHTTP2_ERR_TEMPORAL_CALLBACK_FAILURE;
            }
        }
        return static_cast<nghttp2_ssize>(n);
    }
    if (n == 0) {
        s.deferred_ = true;
        if (s.stall_deadline_ == Clock::time_point::max() && s.response_finished_) {
            s.stall_deadline_ = after(s.c_.config_.timeouts.write);
        }
        return NGHTTP2_ERR_DEFERRED;
    }
    return static_cast<nghttp2_ssize>(n);
}


std::string_view H2Stream::protocol() const noexcept {
    return c_.tls_ ? "h2" : "h2c";
}

std::string H2Stream::address() const
{
    // "tcp 127.0.0.1:41234" or "tls 127.0.0.1:41234"
    std::string_view peer = c_.stream_.peer();
    auto space = peer.find(' ');
    return std::string(space == std::string_view::npos ? peer : peer.substr(space + 1));
}

bool H2Stream::draining() const noexcept {
    return c_.draining_;
}

void H2Stream::close_now() noexcept
{
    if (reset_ || !open_) {
        if (!reset_) {
            reset_ = true;
            reset_reason_ = "the stream was closed by this side";
        }
        wake();
        return;
    }
    // NO_ERROR once the response is out: the client is told to stop
    // sending, and what it sent is not wanted (RFC 9113, 8.1).
    c_.reset_stream(*this, end_sent_ ? NGHTTP2_NO_ERROR : NGHTTP2_CANCEL, "the stream was closed by this side");
}


// ---------------------------------------------------------------- H2Connection

H2Connection::H2Connection(ServerCore& server, Stream& stream, TlsStream* tls, std::span<const uint8_t> preread):
    server_(server),
    config_(server.config),
    stream_(stream),
    tls_(tls),
    preread_(preread.begin(), preread.end()),
    in_capacity_(std::max<std::size_t>(server.config.read_buffer_bytes, 16 * 1024)),
    control_(server.config.http2.control_burst, server.config.http2.control_rate),
    resets_(server.config.http2.reset_burst, server.config.http2.reset_rate)
{
    in_ = std::make_unique<uint8_t[]>(in_capacity_);
    budget_switches_ = switch_count();
}

H2Connection::~H2Connection() noexcept
{
    while (first_stream_) {
        H2Stream* s = first_stream_;
        unlink(s);
        delete s;
    }
    if (session_) {
        nghttp2_session_del(session_);
    }
}

Expected<void> H2Connection::init_session()
{
    const Http2Config& h2 = config_.http2;

    nghttp2_session_callbacks* callbacks;
    if (int rv = nghttp2_session_callbacks_new(&callbacks); rv != 0) {
        return nghttp2_failure(rv, "session_callbacks_new", stream_.peer());
    }
    nghttp2_session_callbacks_set_on_begin_frame_callback(callbacks, on_begin_frame);
    nghttp2_session_callbacks_set_on_begin_headers_callback(callbacks, on_begin_headers);
    nghttp2_session_callbacks_set_on_header_callback(callbacks, on_header);
    nghttp2_session_callbacks_set_on_frame_recv_callback(callbacks, on_frame_recv);
    nghttp2_session_callbacks_set_on_data_chunk_recv_callback(callbacks, on_data_chunk_recv);
    nghttp2_session_callbacks_set_on_frame_send_callback(callbacks, on_frame_send);
    nghttp2_session_callbacks_set_on_stream_close_callback(callbacks, on_stream_close);

    nghttp2_option* option;
    if (int rv = nghttp2_option_new(&option); rv != 0) {
        nghttp2_session_callbacks_del(callbacks);
        return nghttp2_failure(rv, "option_new", stream_.peer());
    }
    // The handlers' pace opens the windows.
    nghttp2_option_set_no_auto_window_update(option, 1);
    nghttp2_option_set_max_continuations(option, h2.max_continuations);
    // Ours counts first and answers ENHANCE_YOUR_CALM; nghttp2's, at twice
    // the rate, stays behind it (it answers INTERNAL_ERROR).
    nghttp2_option_set_stream_reset_rate_limit(option, 2 * uint64_t{h2.reset_burst}, 2 * uint64_t{h2.reset_rate});
    nghttp2_option_set_glitch_rate_limit(option, h2.glitch_burst, h2.glitch_rate);
    nghttp2_option_set_max_outbound_ack(option, h2.max_outbound_ack);

    int rv = nghttp2_session_server_new3(&session_, callbacks, this, option, &memory_.mem);
    nghttp2_option_del(option);
    nghttp2_session_callbacks_del(callbacks);
    if (rv != 0) {
        session_ = nullptr;
        return nghttp2_failure(rv, "session_server_new3", stream_.peer());
    }

    uint32_t frame = std::clamp<uint32_t>(h2.max_frame_bytes, 16384, 16777215);
    uint32_t window = std::min<uint32_t>(h2.stream_window_bytes, 0x7FFFFFFF);
    // Sessions count apart from requests: a client may open its sessions on
    // top of its requests.
    bool has_sessions = server_.routes.has_sessions();
    uint32_t streams = std::max<uint32_t>(h2.max_concurrent_streams, 1) +
                       (has_sessions ? config_.sessions.max_per_connection : 0);
    nghttp2_settings_entry settings[] = {
        {NGHTTP2_SETTINGS_MAX_CONCURRENT_STREAMS, streams},
        {NGHTTP2_SETTINGS_INITIAL_WINDOW_SIZE, window},
        {NGHTTP2_SETTINGS_MAX_FRAME_SIZE, frame},
        {NGHTTP2_SETTINGS_MAX_HEADER_LIST_SIZE, static_cast<uint32_t>(std::min<std::size_t>(config_.limits.max_head_bytes, UINT32_MAX))},
    };
    rv = nghttp2_submit_settings(session_, NGHTTP2_FLAG_NONE, settings, std::size(settings));
    if (rv != 0) {
        return nghttp2_failure(rv, "submit_settings", stream_.peer());
    }
    uint32_t connection_window = std::min<uint32_t>(h2.connection_window_bytes, 0x7FFFFFFF);
    if (connection_window > NGHTTP2_INITIAL_CONNECTION_WINDOW_SIZE) {
        rv = nghttp2_session_set_local_window_size(session_, NGHTTP2_FLAG_NONE, 0, static_cast<int32_t>(connection_window));
        if (rv != 0) {
            return nghttp2_failure(rv, "set_local_window_size", stream_.peer());
        }
    }
    return {};
}

void H2Connection::run()
{
    server_.stats.h2_connections++;
    if (auto init = init_session(); !init) {
        server_.stats.io_errors++;
        server_.report(init.error());
        stream_.abort();
        return;
    }
    if (tls_) {
        // The writer flushes; a reader blocked on a full send buffer would
        // stop reading.
        tls_->set_flush_on_read(false);
    }
    header_deadline_ = after(config_.timeouts.header);
    kick_ = true;       // the server's SETTINGS

    fibers::fiber writer(fibers::attributes{"http2 writer"}, [this] {
        auto written = writer_loop();
        if (!written)
        {
            if (!aborted_ && !timed_out_ && !is_peer_gone(written.error())) {
                server_.stats.io_errors++;
                server_.report(written.error());
            }
            abort();        // wakes the reader
        }
        writer_done_ = true;
    });

    auto read = reader_loop();
    if (!read && !aborted_ && !timed_out_ && !writer_done_ && !is_peer_gone(read.error())) {
        server_.stats.io_errors++;
        server_.report(read.error());
    }
    reader_done_ = true;
    kick();
    (void)writer.join();

    linger_deadline_ = write_deadline_ = Clock::time_point::max();
    abort();
    wait_handlers();

    ServerStats& stats = server_.stats;
    stats.h2_max_session_bytes = std::max(stats.h2_max_session_bytes, memory_.peak_bytes);
}

Expected<void> H2Connection::reader_loop()
{
    if (!preread_.empty())
    {
        LOGOS_TRY_VOID(feed(preread_.data(), preread_.size()));
        preread_.clear();
        preread_.shrink_to_fit();
    }

    std::size_t lingered = 0;
    while (true)
    {
        auto result = stream_.read(in_.get(), in_capacity_);
        if (!result) {
            if (aborted_ || timed_out_ || writer_done_) {
                return {};
            }
            return std::unexpected(std::move(result.error()));
        }
        std::size_t n = *result;
        if (n == 0) {
            return {};
        }
        if (live_sessions_ > 0) {
            last_read_ = Clock::now();
        }
        if (writer_done_ || session_failed_ || !nghttp2_session_want_read(session_))
        {
            // The session is over: what the client still sends is read and
            // dropped, so the close does not reset the last frames away.
            lingered += n;
            if (writer_done_ && lingered > MAX_LINGER_BYTES) {
                return {};
            }
            continue;
        }
        LOGOS_TRY_VOID(feed(in_.get(), n));
        account(n);
    }
}

void H2Connection::fatal(uint32_t code, std::string_view why) noexcept
{
    fatal_ = true;
    fatal_code_ = code;
    session_failed_ = true;
    cancel_all(fmt::format("the connection failed: {}", why));
    kick();
}

// The bytes go to nghttp2 as they come, cut only before a frame the scanner
// has to judge with nghttp2's state up to that frame: DATA on a stream
// nghttp2 no longer knows (it drops such DATA without a callback), and
// PRIORITY (it ignores those). The scanner only follows the frame headers.
Expected<void> H2Connection::feed(const uint8_t* data, std::size_t size)
{
    FrameScan& f = scan_;
    std::size_t start = 0;
    std::size_t i = 0;
    while (i < size && !session_failed_)
    {
        if (f.magic_left > 0) {
            std::size_t n = std::min(f.magic_left, size - i);
            f.magic_left -= n;
            i += n;
            continue;
        }
        if (f.skip > 0)
        {
            std::size_t n = std::min(f.skip, size - i);
            if (f.type == NGHTTP2_PRIORITY && f.payload_size < 4)
            {
                std::size_t take = std::min(n, 4 - f.payload_size);
                std::memcpy(f.payload + f.payload_size, data + i, take);
                f.payload_size += take;
                if (f.payload_size == 4)
                {
                    uint32_t depends = ((uint32_t{f.payload[0]} << 24) | (uint32_t{f.payload[1]} << 16) |
                                        (uint32_t{f.payload[2]} << 8) | f.payload[3]) & 0x7FFFFFFF;
                    if (depends == static_cast<uint32_t>(f.stream)) {
                        // A stream can't depend on itself (5.3.1).
                        LOGOS_TRY_VOID(recv(data + start, i - start));
                        fatal(NGHTTP2_PROTOCOL_ERROR, "a PRIORITY frame makes a stream depend on itself");
                        return {};
                    }
                }
            }
            f.skip -= n;
            i += n;
            continue;
        }

        std::size_t header_begin = i;
        std::size_t n = std::min<std::size_t>(9 - f.head_size, size - i);
        std::memcpy(f.head + f.head_size, data + i, n);
        if (f.head_size > 0) {
            header_begin = start;       // it began in an earlier read, fed already
        }
        f.head_size += n;
        i += n;
        if (f.head_size < 9) {
            continue;
        }
        f.head_size = 0;
        f.skip = (std::size_t{f.head[0]} << 16) | (std::size_t{f.head[1]} << 8) | f.head[2];
        f.type = f.head[3];
        f.stream = static_cast<int32_t>(((uint32_t{f.head[5]} << 24) | (uint32_t{f.head[6]} << 16) |
                                         (uint32_t{f.head[7]} << 8) | f.head[8]) & 0x7FFFFFFF);
        f.payload_size = 0;

        if (f.type == NGHTTP2_DATA && f.stream > 0 && (f.stream & 1) && f.stream <= max_client_stream_)
        {
            // nghttp2's state up to this frame decides.
            LOGOS_TRY_VOID(recv(data + start, header_begin - start));
            start = header_begin;
            if (session_failed_) {
                break;
            }
            if (!stream_of(f.stream) && ended(f.stream) == Ended::BY_CLIENT) {
                // After its own END_STREAM or RST_STREAM (5.1).
                fatal(NGHTTP2_STREAM_CLOSED, "DATA on a stream the client ended");
                return {};
            }
        }
    }
    if (!session_failed_ && start < size) {
        LOGOS_TRY_VOID(recv(data + start, size - start));
    }
    return {};
}

Expected<void> H2Connection::recv(const uint8_t* data, std::size_t size)
{
    if (size == 0) {
        return {};
    }
    nghttp2_ssize rv;
    {
        NoSwitch guard("nghttp2_session_mem_recv2");
        rv = nghttp2_session_mem_recv2(session_, data, size);
    }
    if (rv < 0)
    {
        // nghttp2 can't go on with the session (its errors from mem_recv2
        // are fatal ones): the writer sends a GOAWAY of its own and closes.
        // Protocol errors it can go on with are GOAWAYs it sends itself.
        uint32_t code = NGHTTP2_INTERNAL_ERROR;
        switch (rv) {
            case NGHTTP2_ERR_BAD_CLIENT_MAGIC:      code = NGHTTP2_PROTOCOL_ERROR; break;
            case NGHTTP2_ERR_FLOODED:               // its ACKs pile up: it does not read
            case NGHTTP2_ERR_TOO_MANY_CONTINUATIONS: code = NGHTTP2_ENHANCE_YOUR_CALM; break;
            default: break;
        }
        if (rv == NGHTTP2_ERR_CALLBACK_FAILURE && violation_) {
            // A callback found what nghttp2 lets through (see on_begin_frame).
            code = violation_;
        }
        else if (code == NGHTTP2_INTERNAL_ERROR) {
            server_.stats.io_errors++;
            server_.report(nghttp2_failure(static_cast<int>(rv), "mem_recv2", stream_.peer()).error());
        }
        fatal(code, nghttp2_strerror(static_cast<int>(rv)));
        return {};
    }
    kick();
    return {};
}

Expected<void> H2Connection::writer_loop()
{
    std::string gather;
    gather.reserve(2 * WRITE_GATHER);

    auto write_out = [&](const uint8_t* data, std::size_t size) -> Expected<void> {
        write_deadline_ = after(config_.timeouts.write);
        auto written = stream_.write(data, size);
        write_deadline_ = Clock::time_point::max();
        LOGOS_TRY_VOID(std::move(written));
        account(size);
        return {};
    };

    while (true)
    {
        {
            std::unique_lock<fibers::mutex> lock(mutex_);
            writer_cv_.wait(lock, [this] { return kick_ || reader_done_ || aborted_; });
            kick_ = false;
        }
        if (aborted_) {
            return {};
        }

        while (!fatal_)
        {
            const uint8_t* data{};
            nghttp2_ssize n;
            {
                NoSwitch guard("nghttp2_session_mem_send2");
                n = nghttp2_session_mem_send2(session_, &data);
            }
            if (n < 0) {
                return nghttp2_failure(static_cast<int>(n), "mem_send2", stream_.peer());
            }
            if (n == 0) {
                break;
            }
            // `data` stays valid until the next mem_send2, also while the
            // write waits and other fibers submit frames.
            std::size_t size = static_cast<std::size_t>(n);
            if (gather.empty() && size >= WRITE_GATHER) {
                LOGOS_TRY_VOID(write_out(data, size));
            }
            else {
                gather.append(reinterpret_cast<const char*>(data), size);
                if (gather.size() >= WRITE_GATHER) {
                    LOGOS_TRY_VOID(write_out(reinterpret_cast<const uint8_t*>(gather.data()), gather.size()));
                    gather.clear();
                }
            }
            if (aborted_) {
                return {};
            }
        }
        if (fatal_)
        {
            // Frames end where the chunks of mem_send2 end, so this one
            // starts at a frame boundary.
            uint8_t goaway[17] = {0, 0, 8, NGHTTP2_GOAWAY, 0, 0, 0, 0, 0};
            uint32_t last = static_cast<uint32_t>(nghttp2_session_get_last_proc_stream_id(session_));
            for (int i = 0; i < 4; i++) {
                goaway[9 + i] = static_cast<uint8_t>(last >> (24 - 8 * i));
                goaway[13 + i] = static_cast<uint8_t>(fatal_code_ >> (24 - 8 * i));
            }
            gather.append(reinterpret_cast<const char*>(goaway), sizeof(goaway));
            if (fatal_code_ != NGHTTP2_NO_ERROR) {
                server_.stats.h2_goaways++;
            }
        }
        if (!gather.empty()) {
            LOGOS_TRY_VOID(write_out(reinterpret_cast<const uint8_t*>(gather.data()), gather.size()));
            gather.clear();
        }
        write_deadline_ = after(config_.timeouts.write);
        auto flushed = stream_.flush();
        write_deadline_ = Clock::time_point::max();
        LOGOS_TRY_VOID(std::move(flushed));

        if (fatal_) {
            break;
        }
        bool done = !nghttp2_session_want_read(session_) && !nghttp2_session_want_write(session_);
        if (done || reader_done_ || (session_failed_ && !nghttp2_session_want_write(session_))) {
            break;
        }
    }

    // The output ends (TLS close_notify, then FIN); the reader reads and
    // drops what still comes until the client closes or the linger ends.
    if (!aborted_)
    {
        write_deadline_ = after(config_.timeouts.write);
        auto shut = stream_.shutdown();
        write_deadline_ = Clock::time_point::max();
        linger_deadline_ = after(config_.timeouts.linger.count() > 0 ? config_.timeouts.linger : 1ms);
        writer_done_ = true;
        if (reader_done_) {
            abort();
        }
        LOGOS_TRY_VOID(std::move(shut));
    }
    return {};
}

void H2Connection::kick() noexcept
{
    kick_ = true;
    writer_cv_.notify_one();
}

void H2Connection::account(std::size_t bytes)
{
    if (config_.yield_after_bytes == 0 && config_.yield_after_requests == 0) {
        return;
    }
    // Scheduling is cooperative: while one of the connection's fibers runs,
    // nothing else does, so a changed switch count means the others ran.
    uint64_t switches = switch_count();
    if (switches != budget_switches_) {
        budget_bytes_ = 0;
        budget_requests_ = 0;
    }
    budget_bytes_ += bytes;
    bool over = (config_.yield_after_bytes && budget_bytes_ >= config_.yield_after_bytes) ||
                (config_.yield_after_requests && budget_requests_ >= config_.yield_after_requests);
    if (over) {
        server_.stats.budget_yields++;
        fibers::this_fiber::yield();
        budget_bytes_ = 0;
        budget_requests_ = 0;
    }
    budget_switches_ = switch_count();
}

void H2Connection::submit_final_goaway() noexcept
{
    if (final_goaway_ || aborted_ || fatal_) {
        return;
    }
    final_goaway_ = true;
    drain_deadline_ = Clock::time_point::max();
    nghttp2_submit_goaway(session_, NGHTTP2_FLAG_NONE, nghttp2_session_get_last_proc_stream_id(session_),
                          NGHTTP2_NO_ERROR, nullptr, 0);
    kick();
}

void H2Connection::fail_session(uint32_t code) noexcept
{
    if (session_failed_ || fatal_) {
        return;
    }
    session_failed_ = true;
    nghttp2_session_terminate_session(session_, code);
    kick();
}

void H2Connection::reset_stream(H2Stream& s, uint32_t code, std::string reason) noexcept
{
    if (s.reset_ || !s.open_) {
        return;
    }
    s.reset_ = true;
    s.reset_reason_ = std::move(reason);
    s.discard_ = true;
    if (!aborted_ && !fatal_) {
        nghttp2_submit_rst_stream(session_, NGHTTP2_FLAG_NONE, s.id_, code);
        kick();
    }
    s.wake();
    s.signal();
}

void H2Connection::cancel_all(std::string_view reason) noexcept
{
    for (H2Stream* s = first_stream_; s; s = s->next_) {
        if (!s->reset_) {
            s->reset_ = true;
            s->reset_reason_ = reason;
        }
        s->wake();
        s->signal();
    }
}

void H2Connection::keepalive(Clock::time_point now) noexcept
{
    const SessionConfig& sc = config_.sessions;
    if (live_sessions_ == 0 || sc.keepalive.count() <= 0 || session_failed_ || fatal_) {
        ping_deadline_ = Clock::time_point::max();
        return;
    }
    if (ping_deadline_ != Clock::time_point::max()) {
        if (ping_deadline_ <= now) {
            // The client is gone without a word: its sessions end.
            server_.stats.keepalive_timeouts++;
            timed_out_ = true;
            abort();
        }
        return;
    }
    if (now - last_read_ >= sc.keepalive)
    {
        if (nghttp2_submit_ping(session_, NGHTTP2_FLAG_NONE, KEEPALIVE_PING) == 0) {
            server_.stats.keepalive_pings++;
            ping_deadline_ = fibers::detail::deadline_after(sc.keepalive_timeout.count() > 0 ? sc.keepalive_timeout : sc.keepalive);
            kick();
        }
    }
}

void H2Connection::wait_handlers()
{
    std::unique_lock<fibers::mutex> lock(mutex_);
    handlers_cv_.wait(lock, [this] { return live_handlers_ == 0; });
}

void H2Connection::check_deadlines(Clock::time_point now) noexcept
{
    if (aborted_) {
        return;
    }
    if (fatal_) {
        if (write_deadline_ <= now || linger_deadline_ <= now) {
            abort();
        }
        return;
    }
    if (header_deadline_ <= now || block_deadline_ <= now || write_deadline_ <= now) {
        timed_out_ = true;
        server_.stats.timeouts++;
        abort();
        return;
    }
    if (linger_deadline_ <= now) {
        abort();
        return;
    }
    if (idle_deadline_ <= now)
    {
        // GOAWAY, then the close.
        idle_deadline_ = Clock::time_point::max();
        server_.stats.timeouts++;
        if (!session_failed_) {
            session_failed_ = true;
            nghttp2_session_terminate_session(session_, NGHTTP2_NO_ERROR);
            kick();
        }
    }
    if (drain_deadline_ <= now) {
        submit_final_goaway();
    }
    keepalive(now);
    if (aborted_) {
        return;
    }
    for (H2Stream* s = first_stream_; s; s = s->next_)
    {
        if (s->body_deadline_ <= now) {
            s->body_deadline_ = Clock::time_point::max();
            server_.stats.timeouts++;
            reset_stream(*s, NGHTTP2_CANCEL, fmt::format("no request body for {} ms", config_.timeouts.body.count()));
        }
        if (s->stall_deadline_ <= now) {
            s->stall_deadline_ = Clock::time_point::max();
            server_.stats.timeouts++;
            reset_stream(*s, NGHTTP2_CANCEL, fmt::format("the client took none of the response for {} ms",
                                                         config_.timeouts.write.count()));
        }
    }
}

void H2Connection::drain() noexcept
{
    if (fatal_) {
        abort();
        return;
    }
    if (aborted_ || draining_) {
        return;
    }
    draining_ = true;
    if (open_streams_ == 0) {
        submit_final_goaway();
        return;
    }
    // A GOAWAY with the largest stream ID first: requests in flight still
    // arrive. The real one follows a round trip later.
    nghttp2_submit_shutdown_notice(session_);
    nghttp2_submit_ping(session_, NGHTTP2_FLAG_NONE, DRAIN_PING);
    drain_deadline_ = Clock::now() + DRAIN_PING_WAIT;
    kick();
    // Sessions do not end by themselves: their handlers are told.
    for (H2Stream* s = first_stream_; s; s = s->next_) {
        if (s->session_) {
            s->signal();
        }
    }
}

void H2Connection::abort() noexcept
{
    if (aborted_) {
        return;
    }
    aborted_ = true;
    stream_.abort();
    writer_cv_.notify_one();
    cancel_all("the connection closed");
}


// ---------------------------------------------------------------- streams

H2Stream* H2Connection::stream_of(int32_t id) noexcept {
    return static_cast<H2Stream*>(nghttp2_session_get_stream_user_data(session_, id));
}

void H2Connection::link(H2Stream* s) noexcept
{
    s->prev_ = nullptr;
    s->next_ = first_stream_;
    if (first_stream_) {
        first_stream_->prev_ = s;
    }
    first_stream_ = s;
}

void H2Connection::unlink(H2Stream* s) noexcept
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

void H2Connection::release(H2Stream* s) noexcept
{
    if (s->open_ || s->handler_running_) {
        return;
    }
    unlink(s);
    delete s;
}

void H2Connection::consume(H2Stream& s, std::size_t bytes) noexcept
{
    if (bytes > 0 && s.open_ && !aborted_ && !fatal_) {
        nghttp2_session_consume(session_, s.id_, bytes);
    }
}

void H2Connection::dispatch(H2Stream& s) noexcept
{
    Request& r = s.request_;
    if (s.has_authority_ && !s.has_host_)
    {
        // The handlers look for Host, which HTTP/2 carries as :authority.
        Request::Field host{};
        host.name_offset = static_cast<uint32_t>(r.text_.size());
        r.text_.append("host");
        host.name_size = 4;
        host.value_offset = s.authority_offset_;
        host.value_size = s.authority_size_;
        r.headers_.push_back(host);
    }
    // Routed here: the body's limit holds from its first byte.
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
        nghttp2_nv nv = make_nv(":status", status);
        nghttp2_submit_response2(session_, s.id_, &nv, 1, nullptr);
        s.response_started_ = s.response_finished_ = true;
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
        last_read_ = Clock::now();
        s.handler_running_ = true;
        fibers::fiber(fibers::attributes{"http2 session", config_.http2.handler_stack_bytes}, [this, &s] {
            serve_stream(s);
        }).detach();
        return;
    }
    if (live_handlers_ - live_sessions_ >= std::max<uint32_t>(config_.http2.max_concurrent_streams, 1))
    {
        // Streams the client reset may still have their handlers running:
        // the fibers stay bounded however fast it opens and resets.
        server_.stats.h2_refused_streams++;
        nghttp2_submit_rst_stream(session_, NGHTTP2_FLAG_NONE, s.id_, NGHTTP2_REFUSED_STREAM);
        s.reset_ = true;
        s.reset_reason_ = "refused";
        s.discard_ = true;
        kick();
        return;
    }

    live_handlers_++;
    server_.stats.h2_max_handlers = std::max<uint64_t>(server_.stats.h2_max_handlers, live_handlers_);
    server_.stats.h2_streams++;
    budget_requests_++;
    s.handler_running_ = true;
    // Posted, not run: a callback must not switch fibers.
    fibers::fiber(fibers::attributes{"http2 stream", config_.http2.handler_stack_bytes}, [this, &s] {
        serve_stream(s);
    }).detach();
}

void H2Connection::serve_stream(H2Stream& s)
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
                        // A header the handler made is not valid.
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
                    // The client got part of a response and is told by the reset.
                    reset_stream(s, NGHTTP2_INTERNAL_ERROR, "the handler failed");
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

void H2Connection::finish_stream(H2Stream& s, Expected<void> result)
{
    if (!result && !s.reset_ && !aborted_)
    {
        if (!is_peer_gone(result.error())) {
            server_.stats.handler_errors++;
            server_.report(result.error());
        }
        reset_stream(s, NGHTTP2_INTERNAL_ERROR, "the response failed");
    }
    // What the client still sends is dropped, and its window given back.
    if (!s.remote_closed_ && s.open_) {
        s.discard_ = true;
        consume(s, s.in_pending_.size());
        s.in_pending_.clear();
    }
    s.in_current_.clear();
    s.body_deadline_ = Clock::time_point::max();
    s.handler_running_ = false;
    s.observer_ = nullptr;
    live_handlers_--;
    if (s.session_) {
        live_sessions_--;
        server_.stats.live_sessions--;
    }
    handlers_cv_.notify_all();
    kick();
    release(&s);
}


// ---------------------------------------------------------------- nghttp2 callbacks

H2Connection::Ended H2Connection::ended(int32_t id) const noexcept
{
    for (auto& e: ended_) {
        if (e.id == id) {
            return e.by_client ? Ended::BY_CLIENT : Ended::BY_SERVER;
        }
    }
    // Below the oldest one kept, nothing is known.
    return ended_count_ >= ended_.size() && id <= ended_floor_ ? Ended::UNKNOWN : Ended::NEVER_OPENED;
}

void H2Connection::remember_ended(int32_t id, bool by_client) noexcept
{
    EndedStream& slot = ended_[ended_count_ % ended_.size()];
    if (ended_count_ >= ended_.size()) {
        ended_floor_ = std::max(ended_floor_, slot.id);
    }
    slot = {id, by_client};
    ended_count_++;
}

int H2Connection::on_begin_frame(nghttp2_session*, const nghttp2_frame_hd* hd, void* ud)
{
    H2Connection& c = self(ud);
    // Any frame but CONTINUATION means the header block before it ended,
    // also one nghttp2 rejected or ignored.
    if (hd->type != NGHTTP2_CONTINUATION) {
        c.block_deadline_ = Clock::time_point::max();
    }

    // nghttp2 keeps no closed streams, so it ignores what comes on one,
    // and PRIORITY altogether. What RFC 9113 makes errors there is checked
    // here, from the frame header, before nghttp2 sees the frame; the
    // failure ends the session and the writer sends the GOAWAY.
    int32_t id = hd->stream_id;
    if (hd->type == NGHTTP2_PRIORITY && id == 0) {
        c.violation_ = NGHTTP2_PROTOCOL_ERROR;          // 6.3
        return NGHTTP2_ERR_CALLBACK_FAILURE;
    }
    if ((hd->type != NGHTTP2_DATA && hd->type != NGHTTP2_HEADERS) || id <= 0 || (id & 1) == 0) {
        return 0;
    }
    if (id > c.max_client_stream_) {
        if (hd->type == NGHTTP2_HEADERS) {
            c.max_client_stream_ = id;
        }
        return 0;
    }
    if (c.stream_of(id)) {
        return 0;       // open
    }
    switch (c.ended(id))
    {
        case Ended::BY_CLIENT:
            // After its own END_STREAM or RST_STREAM (5.1).
            c.violation_ = NGHTTP2_STREAM_CLOSED;
            return NGHTTP2_ERR_CALLBACK_FAILURE;
        case Ended::NEVER_OPENED:
            if (hd->type == NGHTTP2_HEADERS) {
                // A lower stream ID than one it used (5.1.1).
                c.violation_ = NGHTTP2_PROTOCOL_ERROR;
                return NGHTTP2_ERR_CALLBACK_FAILURE;
            }
            return 0;
        case Ended::BY_SERVER:      // frames it sent before it saw the reset: ignored
        case Ended::UNKNOWN:
            return 0;
    }
    return 0;
}

int H2Connection::on_begin_headers(nghttp2_session* session, const nghttp2_frame* frame, void* ud)
{
    H2Connection& c = self(ud);
    if (frame->hd.type != NGHTTP2_HEADERS) {
        return 0;
    }
    if (c.block_deadline_ == Clock::time_point::max()) {
        // A header block in pieces holds the whole connection (nothing
        // may come between its frames).
        c.block_deadline_ = after(c.config_.timeouts.header);
    }
    if (frame->headers.cat == NGHTTP2_HCAT_REQUEST)
    {
        auto* s = new H2Stream(c, frame->hd.stream_id);
        c.link(s);
        c.open_streams_++;
        c.idle_deadline_ = Clock::time_point::max();
        nghttp2_session_set_stream_user_data(session, frame->hd.stream_id, s);
    }
    else if (H2Stream* s = c.stream_of(frame->hd.stream_id))
    {
        // Trailer fields, with their own size limit.
        s->in_trailers_ = true;
        s->header_bytes_ = 0;
        s->field_count_ = 0;
    }
    return 0;
}

int H2Connection::on_header(nghttp2_session*, const nghttp2_frame* frame, const uint8_t* name, std::size_t namelen,
                            const uint8_t* value, std::size_t valuelen, uint8_t, void* ud)
{
    H2Connection& c = self(ud);
    if (frame->hd.type != NGHTTP2_HEADERS) {
        return 0;
    }
    H2Stream* s = c.stream_of(frame->hd.stream_id);
    if (!s || s->head_too_large_) {
        // Past the limit the block is still decoded (HPACK's state must
        // stay in step) but nothing is kept: an HPACK bomb costs no memory.
        return 0;
    }
    std::string_view n = as_view(name, namelen);
    std::string_view v = as_view(value, valuelen);

    s->header_bytes_ += namelen + valuelen + 32;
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
        // nghttp2 checked the pseudo-header fields (RFC 9113, 8.3.1).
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
        // nghttp2 checked that it is a number and holds the DATA to it.
        uint64_t length = 0;
        auto [ptr, ec] = std::from_chars(v.data(), v.data() + v.size(), length);
        if (ec == std::errc() && ptr == v.data() + v.size()) {
            r.content_length_ = length;
        }
    }
    return 0;
}

int H2Connection::on_frame_recv(nghttp2_session*, const nghttp2_frame* frame, void* ud)
{
    H2Connection& c = self(ud);
    switch (frame->hd.type)
    {
        case NGHTTP2_HEADERS:
        {
            c.block_deadline_ = Clock::time_point::max();
            H2Stream* s = c.stream_of(frame->hd.stream_id);
            if (!s) {
                break;
            }
            if (frame->hd.flags & NGHTTP2_FLAG_END_STREAM) {
                s->remote_closed_ = true;
            }
            if (frame->headers.cat == NGHTTP2_HCAT_REQUEST && !s->headers_done_)
            {
                s->headers_done_ = true;
                if (!c.had_request_) {
                    c.had_request_ = true;
                    c.header_deadline_ = Clock::time_point::max();
                }
                c.dispatch(*s);
            }
            else
            {
                if (s->head_too_large_) {
                    c.reset_stream(*s, NGHTTP2_CANCEL, "the trailer fields are too large");
                }
                s->wake();
            }
            break;
        }
        case NGHTTP2_DATA:
            if (frame->hd.flags & NGHTTP2_FLAG_END_STREAM) {
                if (H2Stream* s = c.stream_of(frame->hd.stream_id)) {
                    s->remote_closed_ = true;
                    s->wake();
                }
            }
            break;

        case NGHTTP2_RST_STREAM:
            c.server_.stats.h2_resets_received++;
            if (H2Stream* s = c.stream_of(frame->hd.stream_id)) {
                s->reset_by_client_ = true;
            }
            if (!c.resets_.take()) {
                c.fail_session(NGHTTP2_ENHANCE_YOUR_CALM);
            }
            break;

        case NGHTTP2_PRIORITY:
            // A stream can't depend on itself (5.3.1); nghttp2 ignores
            // priorities.
            if (frame->priority.pri_spec.stream_id == frame->hd.stream_id) {
                c.fail_session(NGHTTP2_PROTOCOL_ERROR);
            }
            break;

        case NGHTTP2_PING:
            if (frame->hd.flags & NGHTTP2_FLAG_ACK) {
                if (c.draining_ && std::memcmp(frame->ping.opaque_data, DRAIN_PING, sizeof(DRAIN_PING)) == 0) {
                    c.submit_final_goaway();
                }
                if (std::memcmp(frame->ping.opaque_data, KEEPALIVE_PING, sizeof(KEEPALIVE_PING)) == 0) {
                    c.ping_deadline_ = Clock::time_point::max();
                }
            }
            else if (!c.control_.take()) {
                c.fail_session(NGHTTP2_ENHANCE_YOUR_CALM);
            }
            break;

        case NGHTTP2_SETTINGS:
            if (!(frame->hd.flags & NGHTTP2_FLAG_ACK) && !c.control_.take()) {
                c.fail_session(NGHTTP2_ENHANCE_YOUR_CALM);
            }
            break;

        default:
            break;
    }
    return 0;
}

int H2Connection::on_data_chunk_recv(nghttp2_session* session, uint8_t, int32_t stream_id, const uint8_t* data,
                                     std::size_t len, void* ud)
{
    H2Connection& c = self(ud);
    H2Stream* s = c.stream_of(stream_id);
    if (!s) {
        nghttp2_session_consume_connection(session, len);
        return 0;
    }
    if (s->discard_ || s->reset_) {
        nghttp2_session_consume(session, stream_id, len);
        return 0;
    }
    s->body_bytes_ += len;
    if (s->body_bytes_ > s->body_limit_)
    {
        s->body_too_large_ = true;
        s->discard_ = true;
        nghttp2_session_consume(session, stream_id, s->in_pending_.size() + len);
        s->in_pending_.clear();
        s->wake();
        return 0;
    }
    s->in_pending_.append(reinterpret_cast<const char*>(data), len);
    c.server_.stats.h2_max_stream_input = std::max<uint64_t>(c.server_.stats.h2_max_stream_input, s->in_pending_.size());
    s->wake();
    return 0;
}

int H2Connection::on_frame_send(nghttp2_session* session, const nghttp2_frame* frame, void* ud)
{
    H2Connection& c = self(ud);
    switch (frame->hd.type)
    {
        case NGHTTP2_GOAWAY:
            if (frame->goaway.error_code != NGHTTP2_NO_ERROR) {
                c.server_.stats.h2_goaways++;
            }
            break;
        case NGHTTP2_RST_STREAM:
            if (frame->rst_stream.error_code != NGHTTP2_NO_ERROR) {
                c.server_.stats.h2_resets_sent++;
            }
            break;
        case NGHTTP2_DATA:
        case NGHTTP2_HEADERS:
            if (frame->hd.flags & NGHTTP2_FLAG_END_STREAM)
            {
                if (H2Stream* s = c.stream_of(frame->hd.stream_id))
                {
                    s->end_sent_ = true;
                    if (!s->remote_closed_ && !s->reset_)
                    {
                        // Answered before the request ended (RFC 9113,
                        // 8.1): the rest of the body is not wanted.
                        nghttp2_submit_rst_stream(session, NGHTTP2_FLAG_NONE, s->id_, NGHTTP2_NO_ERROR);
                        s->discard_ = true;
                        nghttp2_session_consume(session, s->id_, s->in_pending_.size());
                        s->in_pending_.clear();
                    }
                }
            }
            break;
        default:
            break;
    }
    return 0;
}

int H2Connection::on_stream_close(nghttp2_session* session, int32_t stream_id, uint32_t error_code, void* ud)
{
    H2Connection& c = self(ud);
    H2Stream* s = c.stream_of(stream_id);
    if (!s) {
        return 0;
    }
    if (!s->in_pending_.empty()) {
        // Received and never consumed: the connection's window gets it back.
        nghttp2_session_consume_connection(session, s->in_pending_.size());
        s->in_pending_.clear();
    }
    if ((!s->end_sent_ || !s->remote_closed_) && !s->reset_) {
        s->reset_ = true;
        s->reset_reason_ = fmt::format("the stream was reset ({})", h2_error_name(error_code));
    }
    c.remember_ended(stream_id, s->remote_closed_ || s->reset_by_client_);
    s->open_ = false;
    s->deferred_ = false;
    s->body_deadline_ = s->stall_deadline_ = Clock::time_point::max();
    s->wake();
    s->signal();
    c.open_streams_--;
    if (c.open_streams_ == 0 && c.had_request_ && !c.draining_) {
        c.idle_deadline_ = after(c.config_.timeouts.idle);
    }
    nghttp2_session_set_stream_user_data(session, stream_id, nullptr);
    c.release(s);
    c.server_.stats.h2_max_session_bytes = std::max(c.server_.stats.h2_max_session_bytes, c.memory_.peak_bytes);
    return 0;
}

}
