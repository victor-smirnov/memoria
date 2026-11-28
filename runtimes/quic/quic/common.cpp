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

#include <memoria/quic/common.hpp>

#include <openssl/rand.h>

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace memoria::quic {

namespace {

// A 16-byte header before each block keeps its size (as for nghttp2).
constexpr std::size_t HEADER = 16;

}

void* QuicMemory::allocate(std::size_t size, void* ud)
{
    auto* m = static_cast<QuicMemory*>(ud);
    auto* p = static_cast<uint8_t*>(std::malloc(size + HEADER));
    if (!p) {
        return nullptr;
    }
    std::memcpy(p, &size, sizeof(size));
    m->allocations++;
    m->live_bytes += size;
    m->peak_bytes = std::max(m->peak_bytes, m->live_bytes);
    return p + HEADER;
}

void QuicMemory::release(void* ptr, void* ud)
{
    if (!ptr) {
        return;
    }
    auto* m = static_cast<QuicMemory*>(ud);
    auto* p = static_cast<uint8_t*>(ptr) - HEADER;
    std::size_t size;
    std::memcpy(&size, p, sizeof(size));
    m->live_bytes -= size;
    std::free(p);
}

void* QuicMemory::allocate_zeroed(std::size_t n, std::size_t size, void* ud)
{
    if (size != 0 && n > SIZE_MAX / size) {
        return nullptr;
    }
    void* p = allocate(n * size, ud);
    if (p) {
        std::memset(p, 0, n * size);
    }
    return p;
}

void* QuicMemory::reallocate(void* ptr, std::size_t size, void* ud)
{
    if (!ptr) {
        return allocate(size, ud);
    }
    auto* m = static_cast<QuicMemory*>(ud);
    auto* old = static_cast<uint8_t*>(ptr) - HEADER;
    std::size_t old_size;
    std::memcpy(&old_size, old, sizeof(old_size));
    auto* p = static_cast<uint8_t*>(std::realloc(old, size + HEADER));
    if (!p) {
        return nullptr;
    }
    std::memcpy(p, &size, sizeof(size));
    m->allocations++;
    m->live_bytes = m->live_bytes - old_size + size;
    m->peak_bytes = std::max(m->peak_bytes, m->live_bytes);
    return p + HEADER;
}

QuicMemory::QuicMemory() noexcept
{
    ngtcp2.user_data = this;
    ngtcp2.malloc = allocate;
    ngtcp2.free = release;
    ngtcp2.calloc = allocate_zeroed;
    ngtcp2.realloc = reallocate;
}

std::chrono::steady_clock::time_point wait_limit(std::chrono::steady_clock::time_point t) noexcept
{
    auto far = std::chrono::steady_clock::now() + std::chrono::hours(1);
    return t < far ? t : far;
}

bool quic_log_enabled() noexcept
{
    static const bool enabled = std::getenv("MEMORIA_H3_LOG") != nullptr;
    return enabled;
}

void quic_log_printf(void* user_data, const char* format, ...)
{
    va_list args;
    va_start(args, format);
    std::fprintf(stderr, "[%p] ", user_data);
    std::vfprintf(stderr, format, args);
    std::fprintf(stderr, "\n");
    va_end(args);
}

void quic_random(uint8_t* dest, std::size_t size) noexcept
{
    if (RAND_bytes(dest, static_cast<int>(size)) != 1) {
        panic("RAND_bytes failed: the system has no randomness");
    }
}

std::string_view transport_error_name(uint64_t code) noexcept
{
    if (code >= NGTCP2_CRYPTO_ERROR && code <= NGTCP2_CRYPTO_ERROR + 0xFF) {
        return "CRYPTO_ERROR";
    }
    switch (code) {
        case NGTCP2_NO_ERROR:                   return "NO_ERROR";
        case NGTCP2_INTERNAL_ERROR:             return "INTERNAL_ERROR";
        case NGTCP2_CONNECTION_REFUSED:         return "CONNECTION_REFUSED";
        case NGTCP2_FLOW_CONTROL_ERROR:         return "FLOW_CONTROL_ERROR";
        case NGTCP2_STREAM_LIMIT_ERROR:         return "STREAM_LIMIT_ERROR";
        case NGTCP2_STREAM_STATE_ERROR:         return "STREAM_STATE_ERROR";
        case NGTCP2_FINAL_SIZE_ERROR:           return "FINAL_SIZE_ERROR";
        case NGTCP2_FRAME_ENCODING_ERROR:       return "FRAME_ENCODING_ERROR";
        case NGTCP2_TRANSPORT_PARAMETER_ERROR:  return "TRANSPORT_PARAMETER_ERROR";
        case NGTCP2_CONNECTION_ID_LIMIT_ERROR:  return "CONNECTION_ID_LIMIT_ERROR";
        case NGTCP2_PROTOCOL_VIOLATION:         return "PROTOCOL_VIOLATION";
        case NGTCP2_INVALID_TOKEN:              return "INVALID_TOKEN";
        case NGTCP2_APPLICATION_ERROR:          return "APPLICATION_ERROR";
        case NGTCP2_CRYPTO_BUFFER_EXCEEDED:     return "CRYPTO_BUFFER_EXCEEDED";
        case NGTCP2_KEY_UPDATE_ERROR:           return "KEY_UPDATE_ERROR";
        case NGTCP2_AEAD_LIMIT_REACHED:         return "AEAD_LIMIT_REACHED";
        case NGTCP2_NO_VIABLE_PATH:             return "NO_VIABLE_PATH";
        case NGTCP2_VERSION_NEGOTIATION_ERROR:  return "VERSION_NEGOTIATION_ERROR";
        default:                                return "unknown transport error";
    }
}

Unexpected quic_failure(int code, std::string_view what, std::string_view protocol, std::string_view peer,
                        std::string_view tls_errors)
{
    return make_error(ErrorCode::IO, "{} with {}: ngtcp2 {}: {}{}{}", protocol, peer, what, ngtcp2_strerror(code),
                      tls_errors.empty() ? "" : "; TLS: ", tls_errors);
}

std::string describe_ccerr(const ngtcp2_ccerr& error, ErrorNames names)
{
    std::string_view reason(reinterpret_cast<const char*>(error.reason), error.reasonlen);
    switch (error.type) {
        case NGTCP2_CCERR_TYPE_APPLICATION:
            return fmt::format("{} (0x{:x}){}{}", names ? names(error.error_code) : "application error", error.error_code,
                               reason.empty() ? "" : ": ", reason);
        case NGTCP2_CCERR_TYPE_VERSION_NEGOTIATION:
            return "version negotiation";
        case NGTCP2_CCERR_TYPE_IDLE_CLOSE:
            return "idle timeout";
        default:
            return fmt::format("{} (0x{:x}){}{}", transport_error_name(error.error_code), error.error_code,
                               reason.empty() ? "" : ": ", reason);
    }
}

TokenBucket::TokenBucket(uint32_t burst, uint32_t rate) noexcept:
    tokens_(burst), burst_(burst), rate_(rate), last_(std::chrono::steady_clock::now())
{}

bool TokenBucket::take() noexcept
{
    auto now = std::chrono::steady_clock::now();
    double seconds = std::chrono::duration<double>(now - last_).count();
    last_ = now;
    tokens_ = std::min(burst_, tokens_ + seconds * rate_);
    if (tokens_ < 1.0) {
        return false;
    }
    tokens_ -= 1.0;
    return true;
}

}
