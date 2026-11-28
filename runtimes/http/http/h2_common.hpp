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

// What the HTTP/2 server and client share over nghttp2. Private to the
// library.

#include <memoria/core/error.hpp>
#include <memoria/quic/common.hpp>

#include <nghttp2/nghttp2.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <string_view>

namespace memoria::http {

// nghttp2's allocations of one session, counted (docs/http-design.md,
// "Memory": the per-connection accounting the hooks are for). The blocks
// come from malloc, which the malloc replacement puts on the CPU heap.
struct H2Memory {
    nghttp2_mem mem{};
    uint64_t allocations{};
    uint64_t live_bytes{};
    uint64_t peak_bytes{};

    H2Memory() noexcept;
    H2Memory(const H2Memory&) = delete;
    H2Memory& operator=(const H2Memory&) = delete;
};

// Terminates if a library call switched fibers (its callbacks must only
// record and notify).
class NoSwitch {
    uint64_t switches_;
    const char* what_;
public:
    explicit NoSwitch(const char* what) noexcept;
    ~NoSwitch() noexcept;
};

inline nghttp2_nv make_nv(std::string_view name, std::string_view value) noexcept
{
    return nghttp2_nv{
        reinterpret_cast<uint8_t*>(const_cast<char*>(name.data())),
        reinterpret_cast<uint8_t*>(const_cast<char*>(value.data())),
        name.size(), value.size(), NGHTTP2_NV_FLAG_NONE
    };
}

inline std::string_view as_view(const uint8_t* data, std::size_t size) noexcept {
    return std::string_view(reinterpret_cast<const char*>(data), size);
}

// "PROTOCOL_ERROR" for an HTTP/2 error code.
std::string_view h2_error_name(uint32_t code) noexcept;

// ErrorCode::IO with nghttp2's text.
Unexpected nghttp2_failure(int code, std::string_view what, std::string_view peer);

// The client's connection preface (RFC 9113, 3.4).
inline constexpr std::string_view H2_PREFACE{"PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n"};

// A token bucket: `burst` tokens at once, `rate` more per second.
using quic::TokenBucket;

}
