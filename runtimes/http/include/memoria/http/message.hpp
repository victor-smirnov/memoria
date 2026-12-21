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

#pragma once

// HTTP requests and responses, independent of the protocol version that
// carries them (HTTP/1.1, HTTP/2 and HTTP/3).

#include <memoria/core/error.hpp>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <memory_resource>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace memoria::http {

// The methods a route can name. Values are llhttp's method numbers.
enum class Method: uint8_t {
    DELETE  = 0,
    GET     = 1,
    HEAD    = 2,
    POST    = 3,
    PUT     = 4,
    CONNECT = 5,
    OPTIONS = 6,
    TRACE   = 7,
    PATCH   = 28,
    OTHER   = 255,      // any other method llhttp knows; Request::method_name() has its name
};

std::string_view to_string(Method method) noexcept;

// The reason phrase of a status code ("Not Found"); "" for an unknown code.
std::string_view reason_phrase(int status) noexcept;

// True for a header name made of token characters (RFC 9110, 5.6.2) and a
// value without CR, LF or NUL: what a response may carry.
bool valid_header_name(std::string_view name) noexcept;
bool valid_header_value(std::string_view value) noexcept;

// ASCII case-insensitive equality, for header names and tokens.
bool iequals(std::string_view a, std::string_view b) noexcept;

struct HeaderView {
    std::string_view name;
    std::string_view value;
};

// Header fields of a response, or trailers, in order.
using Headers = std::vector<std::pair<std::string, std::string>>;


// A request as the server parsed it. Its text (method, target, header names
// and values) lives in one buffer of the request, the body in another; views
// stay valid until the handler returns.
//
// The memory comes from resource(): the per-request arena of
// docs/memory-design.md ("Pools") plugs in there. Today it is the default
// resource, and the connection reuses the request's buffers for the next one.
class Request {
public:
    struct Field {
        uint32_t name_offset{};
        uint32_t name_size{};
        uint32_t value_offset{};
        uint32_t value_size{};
    };

private:
    std::pmr::memory_resource* resource_;
    std::pmr::string text_;
    std::pmr::vector<Field> headers_;
    std::pmr::vector<Field> trailers_;
    std::pmr::string body_;
    Field method_{};            // name part only
    Field target_{};
    Method method_id_{Method::OTHER};
    uint8_t version_major_{1};
    uint8_t version_minor_{1};
    bool keep_alive_{true};
    bool chunked_{false};
    std::optional<uint64_t> content_length_;

    friend class H1Connection;
    friend class H2Stream;
    friend class H2Connection;
    friend class H3Stream;
    friend class Http3Application;

public:
    explicit Request(std::pmr::memory_resource* resource = std::pmr::get_default_resource());

    std::pmr::memory_resource* resource() const noexcept {return resource_;}

    Method method() const noexcept {return method_id_;}
    std::string_view method_name() const noexcept {return view(method_);}

    // The request target as sent: origin form ("/a/b?x=1"), absolute form
    // ("http://host/a"), "*" or authority form.
    std::string_view target() const noexcept {return view(target_);}

    // The path of the target ("/a/b"), without the query; for an absolute
    // target, the path after the authority ("/" if empty).
    std::string_view path() const noexcept;
    // The query without '?', "" if none.
    std::string_view query() const noexcept;

    // 1.0, 1.1, 2.0 or 3.0.
    int version_major() const noexcept {return version_major_;}
    int version_minor() const noexcept {return version_minor_;}

    // The client's wish as the version and Connection header say; the server
    // may still close.
    bool keep_alive() const noexcept {return keep_alive_;}

    bool chunked() const noexcept {return chunked_;}
    std::optional<uint64_t> content_length() const noexcept {return content_length_;}

    std::size_t header_count() const noexcept {return headers_.size();}
    HeaderView header(std::size_t index) const noexcept {return field_view(headers_[index]);}
    // The first header with this name (case-insensitive).
    std::optional<std::string_view> find_header(std::string_view name) const noexcept;
    std::size_t count_headers(std::string_view name) const noexcept;

    // Trailer fields of a chunked body; kept apart from the headers.
    std::size_t trailer_count() const noexcept {return trailers_.size();}
    HeaderView trailer(std::size_t index) const noexcept {return field_view(trailers_[index]);}

    // The body, for a handler that took it whole (Routes::add()).
    std::string_view body() const noexcept {return body_;}

    void clear() noexcept;

private:
    std::string_view view(const Field& f) const noexcept {
        return std::string_view(text_.data() + f.name_offset, f.name_size);
    }
    HeaderView field_view(const Field& f) const noexcept {
        return {std::string_view(text_.data() + f.name_offset, f.name_size),
                std::string_view(text_.data() + f.value_offset, f.value_size)};
    }
};


// A response with its whole body.
struct Response {
    int status{200};
    Headers headers;
    std::string body;
    // Close the connection after this response.
    bool close{false};

    Response() = default;
    Response(int status, std::string body): status(status), body(std::move(body)) {}

    // A text response with a Content-Type.
    static Response text(int status, std::string body, std::string_view content_type = "text/plain; charset=utf-8");

    Response& header(std::string name, std::string value) {
        headers.emplace_back(std::move(name), std::move(value));
        return *this;
    }
};

// True for statuses whose responses have no body (1xx, 204, 304).
constexpr bool status_has_no_body(int status) noexcept {
    return (status >= 100 && status < 200) || status == 204 || status == 304;
}


// Bytes handed to a stream with their owner, for a write without a copy
// (SessionStream::write_owned(), Http2Stream::write_owned(),
// Http3Stream::write_owned()): the stream keeps them until it has sent them
// (HTTP/2: copied into DATA frames) or the peer has acknowledged them
// (HTTP/3), then releases the owner. Move-only.
class OwnedBytes {
    const uint8_t* data_{};
    std::size_t size_{};
    void* owner_{};
    void (*release_)(void*) noexcept {};

public:
    OwnedBytes() noexcept = default;

    // `release(owner)` runs when the stream is done with `data`.
    OwnedBytes(const uint8_t* data, std::size_t size, void* owner, void (*release)(void*) noexcept) noexcept:
        data_(data), size_(size), owner_(owner), release_(release)
    {}

    // Owned by a heap object; `data` points into it.
    template <typename T>
    static OwnedBytes of(std::unique_ptr<T> owner, const uint8_t* data, std::size_t size) noexcept {
        return OwnedBytes(data, size, owner.release(), [](void* p) noexcept { delete static_cast<T*>(p); });
    }

    OwnedBytes(OwnedBytes&& other) noexcept:
        data_(other.data_), size_(other.size_), owner_(other.owner_), release_(other.release_)
    {
        other.data_ = nullptr;
        other.size_ = 0;
        other.owner_ = nullptr;
        other.release_ = nullptr;
    }

    OwnedBytes& operator=(OwnedBytes&& other) noexcept
    {
        if (this != &other) {
            reset();
            data_ = other.data_;
            size_ = other.size_;
            owner_ = other.owner_;
            release_ = other.release_;
            other.data_ = nullptr;
            other.size_ = 0;
            other.owner_ = nullptr;
            other.release_ = nullptr;
        }
        return *this;
    }

    OwnedBytes(const OwnedBytes&) = delete;
    OwnedBytes& operator=(const OwnedBytes&) = delete;

    ~OwnedBytes() noexcept {reset();}

    void reset() noexcept
    {
        if (release_) {
            release_(owner_);
        }
        data_ = nullptr;
        size_ = 0;
        owner_ = nullptr;
        release_ = nullptr;
    }

    const uint8_t* data() const noexcept {return data_;}
    std::size_t size() const noexcept {return size_;}
    bool empty() const noexcept {return size_ == 0;}
};

}
