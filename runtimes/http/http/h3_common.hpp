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

// What the HTTP/3 server and client share over nghttp3 (docs/http-design.md,
// "HTTP/3"). The QUIC under it is QuicLib's (memoria/quic). Private to the
// library.

#include "h2_common.hpp"

#include <memoria/http/message.hpp>

#include <memoria/quic/application.hpp>
#include <memoria/quic/common.hpp>

#include <memoria/core/error.hpp>

#include <ngtcp2/ngtcp2.h>
#include <nghttp3/nghttp3.h>

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace memoria::http {

using quic::QuicMemory;
using quic::quic_now;
using quic::quic_random;
using quic::to_quic_duration;

// nghttp3's allocations, counted with ngtcp2's in the connection's memory.
inline nghttp3_mem nghttp3_memory(QuicMemory& memory) noexcept
{
    nghttp3_mem mem{};
    mem.user_data = &memory;
    mem.malloc = QuicMemory::allocate;
    mem.free = QuicMemory::release;
    mem.calloc = QuicMemory::allocate_zeroed;
    mem.realloc = QuicMemory::reallocate;
    return mem;
}

// "H3_REQUEST_CANCELLED" for an HTTP/3 error code.
std::string_view h3_error_name(uint64_t code) noexcept;

// The HTTP/3 error codes (RFC 9114, 8.1), by value.
inline constexpr uint64_t H3_NO_ERROR               = 0x100;
inline constexpr uint64_t H3_GENERAL_PROTOCOL_ERROR = 0x101;
inline constexpr uint64_t H3_INTERNAL_ERROR         = 0x102;
inline constexpr uint64_t H3_EXCESSIVE_LOAD         = 0x107;
inline constexpr uint64_t H3_REQUEST_REJECTED       = 0x10b;
inline constexpr uint64_t H3_REQUEST_CANCELLED      = 0x10c;
inline constexpr uint64_t H3_REQUEST_INCOMPLETE     = 0x10d;

// HTTP/3 as a QUIC application, before its transport parameters: ALPN "h3"
// and its codes.
quic::QuicApplicationInfo h3_application_info(quic::QuicTransportParams params);

inline nghttp3_nv make_nv3(std::string_view name, std::string_view value) noexcept
{
    return nghttp3_nv{
        reinterpret_cast<const uint8_t*>(name.data()),
        reinterpret_cast<const uint8_t*>(value.data()),
        name.size(), value.size(), NGHTTP3_NV_FLAG_NONE
    };
}

inline std::string_view rcbuf_view(nghttp3_rcbuf* buf) noexcept
{
    nghttp3_vec v = nghttp3_rcbuf_get_buf(buf);
    return std::string_view(reinterpret_cast<const char*>(v.base), v.len);
}

// The method of a request's :method.
Method method_of_name(std::string_view name) noexcept;

// Fields HTTP/3 does not carry (RFC 9114, 4.2) and the server's own.
bool h3_server_owned_header(std::string_view name) noexcept;

}
