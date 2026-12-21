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

#include <memoria/http/message.hpp>

namespace memoria::http {

std::string_view to_string(Method method) noexcept
{
    switch (method) {
        case Method::DELETE:  return "DELETE";
        case Method::GET:     return "GET";
        case Method::HEAD:    return "HEAD";
        case Method::POST:    return "POST";
        case Method::PUT:     return "PUT";
        case Method::CONNECT: return "CONNECT";
        case Method::OPTIONS: return "OPTIONS";
        case Method::TRACE:   return "TRACE";
        case Method::PATCH:   return "PATCH";
        case Method::OTHER:   return "OTHER";
    }
    return "OTHER";
}

std::string_view reason_phrase(int status) noexcept
{
    switch (status) {
        case 100: return "Continue";
        case 101: return "Switching Protocols";
        case 200: return "OK";
        case 201: return "Created";
        case 202: return "Accepted";
        case 204: return "No Content";
        case 206: return "Partial Content";
        case 301: return "Moved Permanently";
        case 302: return "Found";
        case 303: return "See Other";
        case 304: return "Not Modified";
        case 307: return "Temporary Redirect";
        case 308: return "Permanent Redirect";
        case 400: return "Bad Request";
        case 401: return "Unauthorized";
        case 403: return "Forbidden";
        case 404: return "Not Found";
        case 405: return "Method Not Allowed";
        case 406: return "Not Acceptable";
        case 408: return "Request Timeout";
        case 409: return "Conflict";
        case 411: return "Length Required";
        case 412: return "Precondition Failed";
        case 413: return "Content Too Large";
        case 414: return "URI Too Long";
        case 415: return "Unsupported Media Type";
        case 417: return "Expectation Failed";
        case 421: return "Misdirected Request";
        case 422: return "Unprocessable Content";
        case 426: return "Upgrade Required";
        case 429: return "Too Many Requests";
        case 431: return "Request Header Fields Too Large";
        case 500: return "Internal Server Error";
        case 501: return "Not Implemented";
        case 502: return "Bad Gateway";
        case 503: return "Service Unavailable";
        case 504: return "Gateway Timeout";
        case 505: return "HTTP Version Not Supported";
        default:  return "";
    }
}

namespace {

constexpr bool is_tchar(unsigned char c) noexcept
{
    if ((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')) {
        return true;
    }
    switch (c) {
        case '!': case '#': case '$': case '%': case '&': case '\'': case '*':
        case '+': case '-': case '.': case '^': case '_': case '`': case '|': case '~':
            return true;
        default:
            return false;
    }
}

constexpr unsigned char lower(unsigned char c) noexcept {
    return (c >= 'A' && c <= 'Z') ? static_cast<unsigned char>(c + 32) : c;
}

}

bool valid_header_name(std::string_view name) noexcept
{
    if (name.empty()) {
        return false;
    }
    for (char c: name) {
        if (!is_tchar(static_cast<unsigned char>(c))) {
            return false;
        }
    }
    return true;
}

bool valid_header_value(std::string_view value) noexcept
{
    for (char c: value) {
        if (c == '\r' || c == '\n' || c == '\0') {
            return false;
        }
    }
    return true;
}

bool iequals(std::string_view a, std::string_view b) noexcept
{
    if (a.size() != b.size()) {
        return false;
    }
    for (std::size_t c = 0; c < a.size(); c++) {
        if (lower(static_cast<unsigned char>(a[c])) != lower(static_cast<unsigned char>(b[c]))) {
            return false;
        }
    }
    return true;
}


Request::Request(std::pmr::memory_resource* resource):
    resource_(resource),
    text_(resource),
    headers_(resource),
    trailers_(resource),
    body_(resource)
{}

void Request::clear() noexcept
{
    text_.clear();
    headers_.clear();
    trailers_.clear();
    body_.clear();
    method_ = {};
    target_ = {};
    method_id_ = Method::OTHER;
    version_major_ = 1;
    version_minor_ = 1;
    keep_alive_ = true;
    chunked_ = false;
    content_length_.reset();
}

std::string_view Request::path() const noexcept
{
    std::string_view t = target();
    if (t.empty() || t == "*") {
        return t;
    }
    if (t.front() != '/')
    {
        // Absolute form: scheme "://" authority path.
        std::size_t scheme = t.find("://");
        if (scheme == std::string_view::npos) {
            return {};      // authority form (CONNECT)
        }
        std::size_t slash = t.find_first_of("/?#", scheme + 3);
        if (slash == std::string_view::npos || t[slash] != '/') {
            return "/";
        }
        t = t.substr(slash);
    }
    return t.substr(0, t.find_first_of("?#"));
}

std::string_view Request::query() const noexcept
{
    std::string_view t = target();
    std::size_t q = t.find('?');
    if (q == std::string_view::npos) {
        return {};
    }
    t = t.substr(q + 1);
    return t.substr(0, t.find('#'));
}

std::optional<std::string_view> Request::find_header(std::string_view name) const noexcept
{
    for (const Field& f: headers_) {
        HeaderView h = field_view(f);
        if (iequals(h.name, name)) {
            return h.value;
        }
    }
    return std::nullopt;
}

std::size_t Request::count_headers(std::string_view name) const noexcept
{
    std::size_t count = 0;
    for (const Field& f: headers_) {
        if (iequals(field_view(f).name, name)) {
            count++;
        }
    }
    return count;
}


Response Response::text(int status, std::string body, std::string_view content_type)
{
    Response r(status, std::move(body));
    r.headers.emplace_back("Content-Type", std::string(content_type));
    return r;
}

}
