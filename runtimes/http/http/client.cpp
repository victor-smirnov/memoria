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

#include <memoria/http/client.hpp>

#include <memoria/fibers/fiber.hpp>
#include <memoria/fibers/scheduler.hpp>

#include <charconv>

namespace memoria::http {

namespace {

constexpr std::size_t BUFFER = 16 * 1024;

uint64_t switch_count() noexcept {
    return fibers::Scheduler::current().stats().switches;
}

}

std::optional<std::string_view> ClientResponse::find_header(std::string_view name) const noexcept
{
    for (auto& [n, v]: headers) {
        if (iequals(n, name)) {
            return std::string_view(v);
        }
    }
    return std::nullopt;
}


llhttp_settings_t Client::make_settings() noexcept
{
    llhttp_settings_t s;
    llhttp_settings_init(&s);
    // The head's bytes, reason and fields (and again the trailers'), are
    // limited (M-R7: they grew without one).
    s.on_status = [](llhttp_t* p, const char* at, std::size_t size) {
        Client& c = self(p);
        if (!c.count_head(size)) {
            return static_cast<int>(HPE_USER);
        }
        c.current_.reason.append(at, size);
        return 0;
    };
    s.on_header_field = [](llhttp_t* p, const char* at, std::size_t size) {
        Client& c = self(p);
        if (c.in_value_) {
            c.end_field();
        }
        if (!c.count_head(size + 32)) {
            return static_cast<int>(HPE_USER);
        }
        c.field_.append(at, size);
        return 0;
    };
    s.on_header_value = [](llhttp_t* p, const char* at, std::size_t size) {
        Client& c = self(p);
        c.in_value_ = true;
        if (!c.count_head(size)) {
            return static_cast<int>(HPE_USER);
        }
        c.value_.append(at, size);
        return 0;
    };
    s.on_header_value_complete = [](llhttp_t* p) {
        self(p).end_field();
        return 0;
    };
    s.on_headers_complete = [](llhttp_t* p) {
        Client& c = self(p);
        c.headers_done_ = true;
        c.head_bytes_ = 0;      // the trailers count anew
        c.current_.status = llhttp_get_status_code(p);
        c.current_.version_minor = p->http_minor;
        // A response to HEAD has no body whatever its headers say.
        bool head = c.current_.status >= 200 && !c.methods_.empty() && c.methods_.front() == "HEAD";
        return head ? 1 : 0;
    };
    s.on_body = [](llhttp_t* p, const char* at, std::size_t size) {
        Client& c = self(p);
        if (c.current_.body.size() + size > c.config_.max_body_bytes) {
            c.too_large_ = true;
            return static_cast<int>(HPE_USER);
        }
        c.current_.body.append(at, size);
        return 0;
    };
    s.on_chunk_header = [](llhttp_t* p) {
        self(p).current_.chunks++;
        return 0;
    };
    s.on_message_complete = [](llhttp_t* p) {
        Client& c = self(p);
        c.current_.keep_alive = llhttp_should_keep_alive(p) != 0;
        if (c.current_.status >= 200 && !c.methods_.empty()) {
            c.methods_.pop_front();
        }
        c.complete_.push_back(std::move(c.current_));
        c.current_ = ClientResponse{};
        c.headers_done_ = false;
        c.head_bytes_ = 0;
        return 0;
    };
    return s;
}

const llhttp_settings_t Client::settings_ = Client::make_settings();

void Client::end_field()
{
    if (field_.empty() && !in_value_) {
        return;
    }
    auto& list = headers_done_ ? current_.trailers : current_.headers;
    list.emplace_back(std::move(field_), std::move(value_));
    field_.clear();
    value_.clear();
    in_value_ = false;
}

Client::Client(std::unique_ptr<Stream> stream, TlsStream* tls, ClientConfig config, std::string host):
    stream_(std::move(stream)),
    tls_(tls),
    config_(std::move(config)),
    host_(std::move(host)),
    buffer_(std::make_unique<uint8_t[]>(BUFFER))
{
    llhttp_init(&parser_, HTTP_RESPONSE, &settings_);
    parser_.data = this;
    budget_switches_ = switch_count();
}

Client::~Client() noexcept {
    stream_->abort();
}

Expected<std::unique_ptr<Client>> Client::connect(const reactor::IPAddress& address, uint16_t port, ClientConfig config)
{
    LOGOS_TRY(auto tcp, TcpStream::connect(address, port));

    std::string name = config.server_name.empty() ? address.to_string() : config.server_name;
    std::string host = !config.host.empty() ? config.host
                     : !config.server_name.empty() ? config.server_name
                     : fmt::format("{}:{}", address, port);

    std::unique_ptr<Stream> stream;
    TlsStream* tls = nullptr;
    if (config.tls)
    {
        LOGOS_TRY(auto t, TlsStream::client(config.tls, std::move(tcp), name));
        LOGOS_TRY_VOID(t->handshake());
        tls = t.get();
        stream = std::move(t);
    }
    else {
        stream = std::move(tcp);
    }
    return std::unique_ptr<Client>(new Client(std::move(stream), tls, std::move(config), std::move(host)));
}

Expected<void> check_client_request(const ClientRequest& request, bool h1)
{
    if (request.method.empty() || !valid_header_name(request.method)) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "a request's method '{}' is not a token", request.method);
    }
    if (request.target.empty()) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "a request's target is empty");
    }
    for (char ch: request.target) {
        auto u = static_cast<unsigned char>(ch);
        if (u <= 0x20 || u == 0x7f) {
            return make_error(ErrorCode::INVALID_ARGUMENT, "a request's target has a space or a control character");
        }
    }
    for (auto& [name, value]: request.headers) {
        if (!valid_header_name(name)) {
            return make_error(ErrorCode::INVALID_ARGUMENT, "request header name '{}' is not a token", name);
        }
        if (!valid_header_value(value)) {
            return make_error(ErrorCode::INVALID_ARGUMENT, "the value of request header '{}' has CR, LF or NUL", name);
        }
        if ((h1 && (iequals(name, "host") || iequals(name, "content-length"))) ||
            iequals(name, "transfer-encoding") || iequals(name, "connection") || iequals(name, "keep-alive") ||
            iequals(name, "upgrade") || iequals(name, "proxy-connection"))
        {
            return make_error(ErrorCode::INVALID_ARGUMENT, "request header '{}' is the client's own", name);
        }
    }
    return {};
}

Expected<void> Client::send(const ClientRequest& request)
{
    LOGOS_TRY_VOID(check_client_request(request, true));
    std::string text;
    text.reserve(256 + (request.chunked ? 0 : request.body.size()));
    text += request.method;
    text += ' ';
    text += request.target;
    text += " HTTP/1.1\r\nHost: ";
    text += host_;
    text += "\r\n";
    for (auto& [name, value]: request.headers) {
        text += name;
        text += ": ";
        text += value;
        text += "\r\n";
    }
    if (request.chunked) {
        text += "Transfer-Encoding: chunked\r\n\r\n";
    }
    else if (!request.body.empty() || request.method == "POST" || request.method == "PUT") {
        text += fmt::format("Content-Length: {}\r\n\r\n", request.body.size());
        text += request.body;
    }
    else {
        text += "\r\n";
    }
    methods_.push_back(request.method);
    LOGOS_TRY_VOID(stream_->write(text));

    if (request.chunked)
    {
        std::size_t step = std::max<std::size_t>(request.chunk_bytes, 1);
        for (std::size_t pos = 0; pos < request.body.size(); pos += step)
        {
            std::string_view piece = std::string_view(request.body).substr(pos, step);
            LOGOS_TRY_VOID(stream_->write(fmt::format("{:x}\r\n", piece.size())));
            LOGOS_TRY_VOID(stream_->write(piece));
            LOGOS_TRY_VOID(stream_->write(std::string_view("\r\n")));
        }
        std::string end = "0\r\n";
        for (auto& [name, value]: request.trailers) {
            end += name;
            end += ": ";
            end += value;
            end += "\r\n";
        }
        end += "\r\n";
        LOGOS_TRY_VOID(stream_->write(end));
    }
    return stream_->flush();
}

Expected<void> Client::send_raw(std::string_view bytes, std::string_view method)
{
    if (!method.empty()) {
        methods_.emplace_back(method);
    }
    LOGOS_TRY_VOID(stream_->write(bytes));
    return stream_->flush();
}

Expected<void> Client::read_some()
{
    auto result = stream_->read(buffer_.get(), BUFFER);
    std::size_t n = 0;
    if (result) {
        n = *result;
    }
    else if (!has_error_code(result.error(), ErrorCode::END_OF_FILE)) {
        return std::unexpected(std::move(result.error()));
    }

    if (n == 0)
    {
        closed_ = true;
        // Completes a body that runs until the close.
        llhttp_errno_t err = llhttp_finish(&parser_);
        if (err != HPE_OK) {
            return make_error(ErrorCode::PARSE_ERROR, "{} closed the connection inside a response: {}",
                              stream_->peer(), llhttp_errno_name(err));
        }
        return {};
    }

    llhttp_errno_t err = llhttp_execute(&parser_, reinterpret_cast<const char*>(buffer_.get()), n);
    if (err != HPE_OK)
    {
        if (too_large_) {
            return make_error(ErrorCode::OUT_OF_SPACE, "a response from {} is larger than {} bytes", stream_->peer(), config_.max_body_bytes);
        }
        if (head_too_large_) {
            return make_error(ErrorCode::OUT_OF_SPACE, "a response's head from {} is larger than {} bytes", stream_->peer(), config_.max_head_bytes);
        }
        return make_error(ErrorCode::PARSE_ERROR, "malformed response from {}: {}: {}", stream_->peer(),
                          llhttp_errno_name(err), llhttp_get_error_reason(&parser_));
    }

    if (config_.yield_after_bytes)
    {
        uint64_t switches = switch_count();
        if (switches != budget_switches_) {
            budget_bytes_ = 0;
        }
        budget_bytes_ += n;
        if (budget_bytes_ >= config_.yield_after_bytes) {
            budget_bytes_ = 0;
            fibers::this_fiber::yield();
        }
        budget_switches_ = switch_count();
    }
    return {};
}

Expected<std::optional<ClientResponse>> Client::receive()
{
    while (complete_.empty())
    {
        if (closed_) {
            return std::optional<ClientResponse>{};
        }
        LOGOS_TRY_VOID(read_some());
    }
    ClientResponse r = std::move(complete_.front());
    complete_.pop_front();
    return std::optional<ClientResponse>(std::move(r));
}

Expected<ClientResponse> Client::request(const ClientRequest& request)
{
    LOGOS_TRY_VOID(send(request));
    while (true)
    {
        LOGOS_TRY(auto response, receive());
        if (!response) {
            return make_error(ErrorCode::CLOSED, "{} closed the connection without answering {} {}",
                              stream_->peer(), request.method, request.target);
        }
        if (response->status >= 200) {
            return std::move(*response);
        }
    }
}

Expected<ClientResponse> Client::get(std::string target)
{
    ClientRequest r;
    r.target = std::move(target);
    return request(r);
}

Expected<bool> Client::wait_closed()
{
    while (!closed_) {
        LOGOS_TRY_VOID(read_some());
    }
    return true;
}

Expected<void> Client::close()
{
    auto shut = stream_->shutdown();
    stream_->abort();
    return shut;
}

}
