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

// One HTTP/1.1 connection, one fiber. The loop: read into a fixed buffer,
// let llhttp parse it, answer each request in order, write the answers to
// what one read brought in one write (one write per response meets Nagle's
// algorithm and the peer's delayed ACK even with TCP_NODELAY on a busy
// socket, and costs a system call per response).
//
// llhttp is paused at the end of the header fields and at the end of each
// message, so the connection handles one request at a time: a pipelined
// request stays unparsed in the buffer until the one before it is answered.
// The parser's callbacks only record (into the request, or as spans of the
// read buffer for a streamed body); they never block or switch fibers.

#include "h1_connection.hpp"

#include <memoria/http/tls.hpp>

#include <memoria/fibers/fiber.hpp>
#include <memoria/fibers/scheduler.hpp>

#include <algorithm>
#include <charconv>
#include <cstring>
#include <ctime>

namespace memoria::http {

namespace {

// Responses collect in the output buffer until a read would block or this
// much is pending.
constexpr std::size_t OUTPUT_FLUSH = 64 * 1024;
// A body piece this large goes to the stream directly instead of through the
// output buffer.
constexpr std::size_t DIRECT_WRITE = 16 * 1024;
// A lingering close drops at most this much.
constexpr std::size_t MAX_LINGER_BYTES = 1024 * 1024;

Method method_of(uint8_t m) noexcept
{
    switch (m) {
        case HTTP_DELETE:  return Method::DELETE;
        case HTTP_GET:     return Method::GET;
        case HTTP_HEAD:    return Method::HEAD;
        case HTTP_POST:    return Method::POST;
        case HTTP_PUT:     return Method::PUT;
        case HTTP_CONNECT: return Method::CONNECT;
        case HTTP_OPTIONS: return Method::OPTIONS;
        case HTTP_TRACE:   return Method::TRACE;
        case HTTP_PATCH:   return Method::PATCH;
        default:           return Method::OTHER;
    }
}

void append_decimal(std::string& out, uint64_t value)
{
    char buf[24];
    auto r = std::to_chars(buf, buf + sizeof(buf), value);
    out.append(buf, r.ptr);
}

void append_hex(std::string& out, uint64_t value)
{
    char buf[24];
    auto r = std::to_chars(buf, buf + sizeof(buf), value, 16);
    out.append(buf, r.ptr);
}

// A comma-separated header value has this token (case-insensitive).
bool has_token(std::string_view value, std::string_view token)
{
    while (!value.empty())
    {
        std::size_t comma = value.find(',');
        std::string_view item = value.substr(0, comma);
        while (!item.empty() && (item.front() == ' ' || item.front() == '\t')) {
            item.remove_prefix(1);
        }
        while (!item.empty() && (item.back() == ' ' || item.back() == '\t')) {
            item.remove_suffix(1);
        }
        if (iequals(item, token)) {
            return true;
        }
        if (comma == std::string_view::npos) {
            break;
        }
        value.remove_prefix(comma + 1);
    }
    return false;
}

bool server_owned_header(std::string_view name)
{
    return iequals(name, "content-length") || iequals(name, "transfer-encoding") ||
           iequals(name, "connection") || iequals(name, "date");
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

}


// ---------------------------------------------------------------- parser callbacks

llhttp_settings_t H1Connection::make_settings() noexcept
{
    llhttp_settings_t s;
    llhttp_settings_init(&s);
    s.on_message_begin         = on_message_begin;
    s.on_protocol              = on_protocol;
    s.on_method                = on_method;
    s.on_url                   = on_url;
    s.on_header_field          = on_header_field;
    s.on_header_value          = on_header_value;
    s.on_header_value_complete = on_header_value_complete;
    s.on_headers_complete      = on_headers_complete;
    s.on_body                  = on_body;
    s.on_message_complete      = on_message_complete;
    return s;
}

const llhttp_settings_t H1Connection::settings_ = H1Connection::make_settings();

int H1Connection::reject_in_parser(int status, const char* reason) noexcept
{
    reject_status_ = status;
    reject_reason_ = reason;
    llhttp_set_error_reason(&parser_, reason);
    return HPE_USER;
}

bool H1Connection::head_too_large() const noexcept
{
    if (headers_done_) {
        return trailer_bytes_ > config_.limits.max_head_bytes;
    }
    // The text, and ": " and CRLF per field.
    return request_.text_.size() + 4 * request_.headers_.size() > config_.limits.max_head_bytes;
}

int H1Connection::on_message_begin(llhttp_t* p)
{
    H1Connection& c = self(p);
    c.message_begun_ = true;
    c.waiting_for_request_ = false;
    if (c.phase_ == Phase::IDLE) {
        // A keep-alive connection's next request; the first request's
        // deadline runs from the connection's start.
        c.set_deadline(c.config_.timeouts.header);
    }
    c.phase_ = Phase::HEAD;
    return 0;
}

int H1Connection::on_protocol(llhttp_t* p, const char* at, std::size_t size)
{
    H1Connection& c = self(p);
    if (c.protocol_size_ + size > sizeof(c.protocol_)) {
        return c.reject_in_parser(400, "the protocol is not HTTP");
    }
    std::memcpy(c.protocol_ + c.protocol_size_, at, size);
    c.protocol_size_ += static_cast<uint8_t>(size);
    return 0;
}

int H1Connection::on_method(llhttp_t* p, const char* at, std::size_t size)
{
    H1Connection& c = self(p);
    std::pmr::string& text = c.request_.text_;
    if (!c.method_open_) {
        c.request_.method_.name_offset = static_cast<uint32_t>(text.size());
        c.method_open_ = true;
    }
    text.append(at, size);
    c.request_.method_.name_size += static_cast<uint32_t>(size);
    return c.head_too_large() ? c.reject_in_parser(431, "the request head is too large") : 0;
}

int H1Connection::on_url(llhttp_t* p, const char* at, std::size_t size)
{
    H1Connection& c = self(p);
    std::pmr::string& text = c.request_.text_;
    if (!c.target_open_) {
        c.request_.target_.name_offset = static_cast<uint32_t>(text.size());
        c.target_open_ = true;
    }
    text.append(at, size);
    c.request_.target_.name_size += static_cast<uint32_t>(size);
    if (c.request_.target_.name_size > c.config_.limits.max_target_bytes) {
        return c.reject_in_parser(414, "the request target is too long");
    }
    return c.head_too_large() ? c.reject_in_parser(431, "the request head is too large") : 0;
}

int H1Connection::on_header_field(llhttp_t* p, const char* at, std::size_t size)
{
    H1Connection& c = self(p);
    std::pmr::string& text = c.request_.text_;
    if (!c.field_open_) {
        c.field_ = {};
        c.field_.name_offset = static_cast<uint32_t>(text.size());
        c.field_open_ = true;
        c.value_open_ = false;
    }
    text.append(at, size);
    c.field_.name_size += static_cast<uint32_t>(size);
    if (c.headers_done_) {
        c.trailer_bytes_ += size;
    }
    return c.head_too_large() ? c.reject_in_parser(431, "the request head is too large") : 0;
}

int H1Connection::on_header_value(llhttp_t* p, const char* at, std::size_t size)
{
    H1Connection& c = self(p);
    std::pmr::string& text = c.request_.text_;
    if (!c.value_open_) {
        c.field_.value_offset = static_cast<uint32_t>(text.size());
        c.value_open_ = true;
    }
    text.append(at, size);
    c.field_.value_size += static_cast<uint32_t>(size);
    if (c.headers_done_) {
        c.trailer_bytes_ += size;
    }
    return c.head_too_large() ? c.reject_in_parser(431, "the request head is too large") : 0;
}

int H1Connection::on_header_value_complete(llhttp_t* p)
{
    H1Connection& c = self(p);
    std::pmr::string& text = c.request_.text_;
    if (!c.value_open_) {
        c.field_.value_offset = static_cast<uint32_t>(text.size());
    }
    // Trailing whitespace is not part of the value (RFC 9110, 5.5).
    while (c.field_.value_size > 0) {
        char last = text[c.field_.value_offset + c.field_.value_size - 1];
        if (last != ' ' && last != '\t') {
            break;
        }
        c.field_.value_size--;
    }
    auto& list = c.headers_done_ ? c.request_.trailers_ : c.request_.headers_;
    list.push_back(c.field_);
    c.field_open_ = false;
    c.value_open_ = false;
    if (c.headers_done_) {
        c.trailer_bytes_ += 4;
    }
    if (list.size() > c.config_.limits.max_headers) {
        return c.reject_in_parser(431, "too many header fields");
    }
    return c.head_too_large() ? c.reject_in_parser(431, "the request head is too large") : 0;
}

int H1Connection::on_headers_complete(llhttp_t* p)
{
    H1Connection& c = self(p);
    Request& r = c.request_;
    c.headers_done_ = true;
    r.method_id_ = method_of(llhttp_get_method(p));
    r.version_major_ = p->http_major;
    r.version_minor_ = p->http_minor;
    r.keep_alive_ = llhttp_should_keep_alive(p) != 0;
    r.chunked_ = (p->flags & F_CHUNKED) != 0;
    if (p->flags & F_CONTENT_LENGTH) {
        r.content_length_ = p->content_length;
    }
    c.upgrade_ = p->upgrade != 0;
    // The connection looks at the head before the body is parsed.
    return HPE_PAUSED;
}

int H1Connection::on_body(llhttp_t* p, const char* at, std::size_t size)
{
    H1Connection& c = self(p);
    c.body_bytes_ += size;
    if (c.body_bytes_ > c.body_limit_) {
        return c.reject_in_parser(413, "the request body is too large");
    }
    switch (c.body_mode_) {
        case BodyMode::BUFFER:
            c.request_.body_.append(at, size);
            break;
        case BodyMode::STREAM:
            c.chunks_.emplace_back(reinterpret_cast<const uint8_t*>(at), size);
            break;
        case BodyMode::DISCARD:
            break;
    }
    return 0;
}

int H1Connection::on_message_complete(llhttp_t* p)
{
    self(p).message_done_ = true;
    // A pipelined request after this one waits in the buffer.
    return HPE_PAUSED;
}


// ---------------------------------------------------------------- the connection

H1Connection::H1Connection(ServerCore& server, Stream& stream, TlsStream* tls, std::span<const uint8_t> preread):
    server_(server),
    config_(server.config),
    stream_(stream),
    tls_(tls),
    in_capacity_(std::max<std::size_t>(server.config.read_buffer_bytes, 1024)),
    request_(std::pmr::get_default_resource())
{
    in_ = std::make_unique<uint8_t[]>(in_capacity_);
    // The server read at most a connection preface's worth.
    std::size_t n = std::min(preread.size(), in_capacity_);
    std::memcpy(in_.get(), preread.data(), n);
    in_end_ = n;
    llhttp_init(&parser_, HTTP_REQUEST, &settings_);
    parser_.data = this;
    phase_ = Phase::HEAD;
    budget_switches_ = switch_count();
}

H1Connection::~H1Connection() noexcept = default;

void H1Connection::set_deadline(std::chrono::milliseconds timeout) noexcept
{
    deadline_ = timeout.count() > 0 ? fibers::detail::deadline_after(timeout) : Clock::time_point::max();
}

void H1Connection::expire() noexcept
{
    if (aborted_ || timed_out_) {
        return;
    }
    timed_out_ = true;
    if (phase_ != Phase::LINGER) {
        server_.stats.timeouts++;
    }
    stream_.abort();
}

void H1Connection::check_deadlines(Clock::time_point now) noexcept
{
    if (deadline_ <= now) {
        expire();
    }
}

void H1Connection::drain() noexcept
{
    // A busy connection sees ServerCore::draining after its request.
    if (waiting_for_request_) {
        abort();
    }
}

void H1Connection::abort() noexcept
{
    aborted_ = true;
    stream_.abort();
}

void H1Connection::run()
{
    auto result = serve();
    if (!result)
    {
        if (!aborted_ && !timed_out_ && !is_peer_gone(result.error())) {
            server_.stats.io_errors++;
            server_.report(result.error());
        }
        aborted_ = true;
    }
    close_connection();
}

Expected<void> H1Connection::serve()
{
    // The first request's header deadline runs from here.
    set_deadline(config_.timeouts.header);
    phase_ = Phase::HEAD;
    while (true)
    {
        LOGOS_TRY(bool more, serve_request());
        if (!more || server_.draining) {
            return {};
        }
    }
}

void H1Connection::reset_message() noexcept
{
    request_.clear();
    message_begun_ = false;
    headers_done_ = false;
    message_done_ = false;
    upgrade_ = false;
    target_open_ = false;
    method_open_ = false;
    field_open_ = false;
    value_open_ = false;
    protocol_size_ = 0;
    trailer_bytes_ = 0;
    reject_status_ = 0;
    reject_reason_ = "";
    parse_error_ = HPE_OK;
    body_mode_ = BodyMode::DISCARD;
    body_bytes_ = 0;
    body_limit_ = config_.limits.max_body_bytes;
    chunks_.clear();
    next_chunk_ = 0;
    body_failed_ = false;
    expect_continue_ = false;
    continue_sent_ = false;
    response_started_ = false;
    response_finished_ = false;
    response_no_body_ = false;
    framing_ = Framing::NONE;
    response_length_ = 0;
    response_written_ = 0;
}

Expected<H1Connection::Step> H1Connection::advance()
{
    // After a pause llhttp runs once more on what is left, even nothing: a
    // request without a body completes only then.
    if (in_pos_ == in_end_ && !paused_)
    {
        // About to wait for the client: what is answered goes out first.
        LOGOS_TRY_VOID(flush_output());

        if (phase_ == Phase::BODY) {
            set_deadline(config_.timeouts.body);
        }
        waiting_for_request_ = !message_begun_;
        if (waiting_for_request_ && server_.draining) {
            return Step::END;
        }

        auto result = stream_.read(in_.get(), in_capacity_);
        waiting_for_request_ = false;

        std::size_t n = 0;
        if (result) {
            n = *result;
        }
        else if (!aborted_ && !timed_out_ && !has_error_code(result.error(), ErrorCode::END_OF_FILE)) {
            return std::unexpected(std::move(result.error()));
        }
        if (n == 0) {
            // Between requests: the client closed a keep-alive connection.
            // Inside one: it went away. Neither gets an answer.
            return Step::END;
        }
        in_pos_ = 0;
        in_end_ = n;
        account(n, 0);
    }

    if (paused_) {
        llhttp_resume(&parser_);
        paused_ = false;
    }

    const char* base = reinterpret_cast<const char*>(in_.get());
    uint64_t switches = switch_count();
    llhttp_errno_t err = llhttp_execute(&parser_, base + in_pos_, in_end_ - in_pos_);
    if (switch_count() != switches) {
        panic("llhttp_execute: a callback switched fibers");
    }

    if (err == HPE_OK) {
        in_pos_ = in_end_;
        return Step::OK;
    }
    if (err == HPE_PAUSED || err == HPE_PAUSED_UPGRADE)
    {
        in_pos_ = static_cast<std::size_t>(llhttp_get_error_pos(&parser_) - base);
        paused_ = err == HPE_PAUSED;
        if (err == HPE_PAUSED_UPGRADE) {
            // The protocol is not switched; nothing after this message is
            // read as HTTP/1.1.
            close_after_ = true;
            message_done_ = true;
        }
        return Step::OK;
    }
    parse_error_ = err;
    return Step::ERROR;
}

int H1Connection::check_head()
{
    std::string_view protocol(protocol_, protocol_size_);
    if (protocol != "HTTP") {
        reject_reason_ = "the protocol is not HTTP";
        return 400;
    }
    if (request_.version_major() != 1) {
        reject_reason_ = "the server speaks HTTP/1.0 and HTTP/1.1";
        return 505;
    }
    std::size_t hosts = request_.count_headers("Host");
    if (hosts > 1 || (hosts == 0 && request_.version_minor() >= 1)) {
        reject_reason_ = "an HTTP/1.1 request has exactly one Host header field";
        return 400;
    }
    if (request_.chunked() && request_.version_minor() == 0) {
        // RFC 9112, 6.1: faulty framing.
        reject_reason_ = "Transfer-Encoding in an HTTP/1.0 request";
        return 400;
    }
    if (request_.method() == Method::CONNECT) {
        reject_reason_ = "CONNECT is not supported";
        return 501;
    }
    std::size_t expects = request_.count_headers("Expect");
    if (expects > 0)
    {
        auto expect = request_.find_header("Expect");
        if (expects > 1 || !iequals(*expect, "100-continue")) {
            reject_reason_ = "the only expectation the server meets is 100-continue";
            return 417;
        }
        expect_continue_ = request_.version_minor() >= 1;
    }
    if (upgrade_) {
        close_after_ = true;
    }
    return 0;
}

Expected<bool> H1Connection::serve_request()
{
    reset_message();

    while (!headers_done_)
    {
        LOGOS_TRY(Step step, advance());
        if (step == Step::END) {
            return false;
        }
        if (step == Step::ERROR) {
            LOGOS_TRY_VOID(reject(0, ""));
            return false;
        }
    }

    if (int status = check_head()) {
        LOGOS_TRY_VOID(reject(status, reject_reason_));
        return false;
    }

    Routes::Match match = server_.routes.find(request_.method(), request_.path());
    if (!match.route)
    {
        server_.stats.rejected++;
        Response r = match.path_known ? Response::text(405, "405 Method Not Allowed\n")
                                      : Response::text(404, "404 Not Found\n");
        if (match.path_known) {
            r.header("Allow", match.allow);
        }
        LOGOS_TRY_VOID(respond(r));
        LOGOS_TRY_VOID(finish_message());
        account(0, 1);
        return !close_after_;
    }

    const Routes::Route& route = *match.route;
    if (route.session_handler)
    {
        // A session is a stream that both sides keep open: HTTP/2 and
        // HTTP/3 only.
        server_.stats.rejected++;
        LOGOS_TRY_VOID(respond(Response::text(505, "505 HTTP Version Not Supported: sessions need HTTP/2 or HTTP/3\n")));
        LOGOS_TRY_VOID(finish_message());
        account(0, 1);
        return !close_after_;
    }
    body_limit_ = route.options.max_body_bytes.value_or(config_.limits.max_body_bytes);
    if (request_.content_length() && *request_.content_length() > body_limit_) {
        // Known before the body: answered without reading it.
        LOGOS_TRY_VOID(reject(413, "the request body is too large"));
        return false;
    }

    if (route.handler)
    {
        body_mode_ = BodyMode::BUFFER;
        LOGOS_TRY(Step step, read_whole_body());
        if (step == Step::END) {
            return false;
        }
        if (step == Step::ERROR) {
            LOGOS_TRY_VOID(reject(0, ""));
            return false;
        }

        phase_ = Phase::HANDLER;
        deadline_ = Clock::time_point::max();
        auto response = route.handler(request_);
        if (!response) {
            server_.stats.handler_errors++;
            server_.report(response.error());
            LOGOS_TRY_VOID(respond(Response::text(500, "500 Internal Server Error\n")));
        }
        else {
            auto sent = respond(*response);
            if (!sent)
            {
                if (response_started_ || !has_error_code(sent.error(), ErrorCode::INVALID_ARGUMENT)) {
                    return std::unexpected(std::move(sent.error()));
                }
                // A header the handler made is not valid.
                server_.stats.handler_errors++;
                server_.report(sent.error());
                LOGOS_TRY_VOID(respond(Response::text(500, "500 Internal Server Error\n")));
            }
        }
    }
    else
    {
        body_mode_ = BodyMode::STREAM;
        phase_ = Phase::HANDLER;
        deadline_ = Clock::time_point::max();
        auto result = route.stream_handler(request_, *this, *this);

        if (aborted_ || timed_out_) {
            return false;
        }
        if (body_failed_ && (reject_status_ || parse_error_ != HPE_OK))
        {
            // The body was malformed or too large.
            if (!response_started_) {
                LOGOS_TRY_VOID(reject(0, ""));
            }
            close_after_ = true;
            linger_ = true;
            return false;
        }
        if (!result)
        {
            if (!is_peer_gone(result.error())) {
                server_.stats.handler_errors++;
                server_.report(result.error());
            }
            if (!response_started_) {
                LOGOS_TRY_VOID(respond(Response::text(500, "500 Internal Server Error\n")));
            }
            else {
                // The client got part of a response and can't be told.
                close_after_ = true;
                return false;
            }
        }
        else if (!response_started_)
        {
            server_.stats.handler_errors++;
            server_.report(make_error(ErrorCode::INTERNAL, "the handler of {} {} returned without a response",
                                      request_.method_name(), request_.path()));
            LOGOS_TRY_VOID(respond(Response::text(500, "500 Internal Server Error\n")));
        }
        else if (!response_finished_) {
            auto finished = finish({});
            if (!finished) {
                if (!is_peer_gone(finished.error())) {
                    server_.stats.handler_errors++;
                    server_.report(finished.error());
                }
                close_after_ = true;
                return false;
            }
        }
    }

    LOGOS_TRY_VOID(finish_message());
    account(0, 1);
    return !close_after_;
}

Expected<H1Connection::Step> H1Connection::read_whole_body()
{
    if (message_done_) {
        return Step::OK;
    }
    if (auto length = request_.content_length()) {
        request_.body_.reserve(*length);    // at most the body limit
    }
    if (expect_continue_) {
        LOGOS_TRY_VOID(send_continue());
    }
    phase_ = Phase::BODY;
    while (!message_done_)
    {
        LOGOS_TRY(Step step, advance());
        if (step != Step::OK) {
            return step;
        }
    }
    return Step::OK;
}

Expected<void> H1Connection::send_continue()
{
    if (continue_sent_ || response_started_) {
        return {};
    }
    continue_sent_ = true;
    out_ += "HTTP/1.1 100 Continue\r\n\r\n";
    return flush_output();
}

Expected<void> H1Connection::finish_message()
{
    chunks_.clear();
    next_chunk_ = 0;

    if (!message_done_ && !close_after_)
    {
        if (expect_continue_ && !continue_sent_) {
            // The client waits for 100 or a final answer, and may not send
            // the body at all: its framing can't be trusted.
            close_after_ = true;
        }
        else {
            // Drop what the handler did not read, within a limit.
            body_mode_ = BodyMode::DISCARD;
            body_limit_ = body_bytes_ + config_.limits.max_discard_bytes;
            phase_ = Phase::BODY;
            while (!message_done_)
            {
                LOGOS_TRY(Step step, advance());
                if (step != Step::OK) {
                    close_after_ = true;
                    break;
                }
            }
        }
    }
    if (!message_done_) {
        linger_ = true;         // the client may still be sending the body
    }
    if (!close_after_) {
        phase_ = Phase::IDLE;
        set_deadline(config_.timeouts.idle);
    }
    return {};
}

Expected<void> H1Connection::reject(int status, std::string_view detail)
{
    if (status == 0) {
        status = reject_status_ ? reject_status_ : 400;
        detail = reject_status_ ? std::string_view(reject_reason_) : std::string_view(llhttp_get_error_reason(&parser_));
    }
    server_.stats.rejected++;
    close_after_ = true;
    linger_ = true;
    if (response_started_) {
        return {};      // too late to answer
    }
    std::string text = fmt::format("{} {}: {}\n", status, reason_phrase(status), detail);
    if (parse_error_ != HPE_OK && !reject_status_) {
        text = fmt::format("{} {}: {}: {}\n", status, reason_phrase(status), llhttp_errno_name(parse_error_), detail);
    }
    return respond(Response::text(status, std::move(text)));
}

void H1Connection::decide_close() noexcept
{
    if (!request_.keep_alive() || server_.draining || upgrade_) {
        close_after_ = true;
    }
    if (!message_done_)
    {
        if (expect_continue_ && !continue_sent_) {
            close_after_ = true;
        }
        else if (auto length = request_.content_length();
                 length && *length - std::min(*length, body_bytes_) > config_.limits.max_discard_bytes) {
            close_after_ = true;
        }
    }
}

Expected<void> H1Connection::append_head(int status, const Headers& headers, Framing framing, uint64_t length)
{
    if (status < 200 || status > 999) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "response status {} is not a final status", status);
    }
    LOGOS_TRY_VOID(check_headers(headers));

    for (auto& [name, value]: headers) {
        if (iequals(name, "connection") && has_token(value, "close")) {
            close_after_ = true;
        }
    }
    if (framing == Framing::CHUNKED && request_.version_minor() == 0) {
        framing = Framing::UNTIL_CLOSE;
    }
    if (framing == Framing::UNTIL_CLOSE) {
        close_after_ = true;
    }
    decide_close();

    std::string_view reason = reason_phrase(status);
    out_ += "HTTP/1.1 ";
    append_decimal(out_, static_cast<uint64_t>(status));
    out_ += ' ';
    out_ += reason.empty() ? std::string_view("Unknown") : reason;
    out_ += "\r\nDate: ";
    out_ += http_date();
    out_ += "\r\n";
    if (!server_.alt_svc.empty() && !has_alt_svc(headers)) {
        out_ += "Alt-Svc: ";
        out_ += server_.alt_svc;
        out_ += "\r\n";
    }
    for (auto& [name, value]: headers)
    {
        if (server_owned_header(name)) {
            continue;
        }
        out_ += name;
        out_ += ": ";
        out_ += value;
        out_ += "\r\n";
    }
    if (framing == Framing::LENGTH) {
        out_ += "Content-Length: ";
        append_decimal(out_, length);
        out_ += "\r\n";
    }
    else if (framing == Framing::CHUNKED) {
        out_ += "Transfer-Encoding: chunked\r\n";
    }
    if (close_after_) {
        out_ += "Connection: close\r\n";
    }
    else if (request_.version_minor() == 0) {
        out_ += "Connection: keep-alive\r\n";
    }
    out_ += "\r\n";

    framing_ = framing;
    response_length_ = length;
    response_written_ = 0;
    response_no_body_ = framing == Framing::NONE || request_.method() == Method::HEAD;
    response_started_ = true;
    server_.stats.requests++;
    return {};
}

Expected<void> H1Connection::respond(const Response& response)
{
    if (response.close) {
        close_after_ = true;
    }
    bool no_body = status_has_no_body(response.status);
    LOGOS_TRY_VOID(append_head(response.status, response.headers, no_body ? Framing::NONE : Framing::LENGTH, response.body.size()));
    response_finished_ = true;
    if (!response_no_body_) {
        LOGOS_TRY_VOID(write_body(response.body));
    }
    return {};
}

Expected<void> H1Connection::write_body(std::string_view data)
{
    if (data.size() >= DIRECT_WRITE)
    {
        LOGOS_TRY_VOID(flush_output());
        auto saved = deadline_;
        set_deadline(config_.timeouts.write);
        auto written = stream_.write(data);
        deadline_ = saved;
        LOGOS_TRY_VOID(std::move(written));
        account(data.size(), 0);
        return {};
    }
    out_.append(data);
    if (out_.size() >= OUTPUT_FLUSH) {
        return flush_output();
    }
    return {};
}

Expected<void> H1Connection::flush_output()
{
    if (out_.empty()) {
        return {};
    }
    auto saved = deadline_;
    set_deadline(config_.timeouts.write);
    auto written = stream_.write(out_);
    if (written) {
        written = stream_.flush();
    }
    deadline_ = saved;

    std::size_t n = out_.size();
    out_.clear();
    if (out_.capacity() > 4 * OUTPUT_FLUSH) {
        std::string().swap(out_);
    }
    LOGOS_TRY_VOID(std::move(written));
    account(n, 0);
    return {};
}

void H1Connection::account(std::size_t bytes, uint32_t requests)
{
    if (config_.yield_after_bytes == 0 && config_.yield_after_requests == 0) {
        return;
    }
    // Scheduling is cooperative: while this fiber runs, nothing else does,
    // so a changed switch count means it waited, and the others ran.
    uint64_t switches = switch_count();
    if (switches != budget_switches_) {
        budget_bytes_ = 0;
        budget_requests_ = 0;
    }
    budget_bytes_ += bytes;
    budget_requests_ += requests;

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

void H1Connection::close_connection()
{
    if (aborted_ || timed_out_) {
        deadline_ = Clock::time_point::max();
        stream_.abort();
        return;
    }

    auto flushed = flush_output();
    if (!flushed) {
        stream_.abort();
        return;
    }
    set_deadline(config_.timeouts.write);
    if (!stream_.shutdown()) {
        stream_.abort();
        return;
    }

    // What the client sent after the last answer (a pipelined request, the
    // rest of a body) would make the close a reset, and a reset can destroy
    // the answer before the client reads it: read and drop it first.
    if (linger_ || in_pos_ < in_end_)
    {
        phase_ = Phase::LINGER;
        set_deadline(config_.timeouts.linger);
        std::size_t total = 0;
        while (total < MAX_LINGER_BYTES && !timed_out_ && !aborted_)
        {
            auto n = stream_.tcp().read(in_.get(), in_capacity_);
            if (!n || *n == 0) {
                break;
            }
            total += *n;
        }
    }
    deadline_ = Clock::time_point::max();
    stream_.abort();
}


// ---------------------------------------------------------------- BodyReader

Expected<std::span<const uint8_t>> H1Connection::read()
{
    if (next_chunk_ < chunks_.size()) {
        return chunks_[next_chunk_++];
    }
    chunks_.clear();
    next_chunk_ = 0;

    if (message_done_) {
        return std::span<const uint8_t>{};
    }
    if (body_failed_) {
        return make_error(ErrorCode::CLOSED, "the request body of {} failed already", stream_.peer());
    }
    if (body_mode_ != BodyMode::STREAM) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "BodyReader::read() outside a streaming handler");
    }
    if (expect_continue_) {
        LOGOS_TRY_VOID(send_continue());
    }

    phase_ = Phase::BODY;
    while (true)
    {
        auto step = advance();
        if (!step) {
            body_failed_ = true;
            return std::unexpected(std::move(step.error()));
        }
        if (*step == Step::ERROR)
        {
            body_failed_ = true;
            if (reject_status_ == 413) {
                return make_error(ErrorCode::OUT_OF_SPACE, "the request body is larger than {} bytes", body_limit_);
            }
            return make_error(ErrorCode::PARSE_ERROR, "malformed request body: {}: {}",
                              llhttp_errno_name(parse_error_), llhttp_get_error_reason(&parser_));
        }
        if (*step == Step::END) {
            body_failed_ = true;
            close_after_ = true;
            return make_error(ErrorCode::END_OF_FILE, "{} closed the connection inside the request body", stream_.peer());
        }
        if (next_chunk_ < chunks_.size() || message_done_)
        {
            // Back to the handler, which may take its time.
            phase_ = Phase::HANDLER;
            deadline_ = Clock::time_point::max();
            if (next_chunk_ < chunks_.size()) {
                return chunks_[next_chunk_++];
            }
            return std::span<const uint8_t>{};
        }
    }
}

Expected<void> BodyReader::read_all(std::string& out)
{
    while (true)
    {
        LOGOS_TRY(auto piece, read());
        if (piece.empty()) {
            return {};
        }
        out.append(reinterpret_cast<const char*>(piece.data()), piece.size());
    }
}


// ---------------------------------------------------------------- ResponseWriter

Expected<void> H1Connection::start(int status, const Headers& headers, std::optional<uint64_t> content_length)
{
    if (response_started_) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "ResponseWriter::start(): the response is started already");
    }
    Framing framing = status_has_no_body(status) ? Framing::NONE
                    : content_length ? Framing::LENGTH : Framing::CHUNKED;
    return append_head(status, headers, framing, content_length.value_or(0));
}

Expected<void> H1Connection::write(std::string_view data)
{
    if (!response_started_ || response_finished_) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "ResponseWriter::write(): the response is {}",
                          response_started_ ? "finished" : "not started");
    }
    if (response_no_body_ || data.empty()) {
        return {};
    }
    switch (framing_)
    {
        case Framing::LENGTH:
            if (response_written_ + data.size() > response_length_) {
                return make_error(ErrorCode::INVALID_ARGUMENT, "ResponseWriter::write(): {} bytes are more than the Content-Length {}",
                                  response_written_ + data.size(), response_length_);
            }
            response_written_ += data.size();
            return write_body(data);

        case Framing::CHUNKED: {
            append_hex(out_, data.size());
            out_ += "\r\n";
            response_written_ += data.size();
            LOGOS_TRY_VOID(write_body(data));
            out_ += "\r\n";
            return {};
        }

        case Framing::UNTIL_CLOSE:
            response_written_ += data.size();
            return write_body(data);

        case Framing::NONE:
            return {};
    }
    return {};
}

Expected<void> H1Connection::flush() {
    return flush_output();
}

Expected<void> H1Connection::finish(const Headers& trailers)
{
    if (!response_started_) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "ResponseWriter::finish(): the response is not started");
    }
    if (response_finished_) {
        return {};
    }
    response_finished_ = true;
    if (response_no_body_) {
        return {};
    }
    if (framing_ == Framing::CHUNKED)
    {
        LOGOS_TRY_VOID(check_headers(trailers));
        out_ += "0\r\n";
        for (auto& [name, value]: trailers) {
            out_ += name;
            out_ += ": ";
            out_ += value;
            out_ += "\r\n";
        }
        out_ += "\r\n";
    }
    else if (framing_ == Framing::LENGTH && response_written_ < response_length_) {
        close_after_ = true;
        return make_error(ErrorCode::INVALID_ARGUMENT, "the response body has {} of the {} bytes of its Content-Length",
                          response_written_, response_length_);
    }
    return {};
}

}
