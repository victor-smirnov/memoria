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

// What the QUIC layer's parts share over ngtcp2 (docs/hrpc-quic.md,
// "Refactor"): memory accounting, ngtcp2's clocks, randomness, the text of
// errors, a token bucket for the rate limits.

#include <memoria/core/error.hpp>

#include <memoria/fibers/scheduler.hpp>

#include <ngtcp2/ngtcp2.h>
#include <ngtcp2/ngtcp2_crypto.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace memoria::quic {

// The allocations of one connection, counted: ngtcp2's through `ngtcp2`, and
// an application's library (nghttp3) through allocate()/release() and their
// kin with this object as the user data, so that both count together. The
// blocks come from malloc, which the malloc replacement puts on the CPU heap.
struct QuicMemory {
    ngtcp2_mem ngtcp2{};
    uint64_t allocations{};
    uint64_t live_bytes{};
    uint64_t peak_bytes{};

    QuicMemory() noexcept;
    QuicMemory(const QuicMemory&) = delete;
    QuicMemory& operator=(const QuicMemory&) = delete;

    // ngtcp2_mem's and nghttp3_mem's signatures; `ud` is the QuicMemory.
    static void* allocate(std::size_t size, void* ud);
    static void release(void* ptr, void* ud);
    static void* allocate_zeroed(std::size_t n, std::size_t size, void* ud);
    static void* reallocate(void* ptr, std::size_t size, void* ud);
};

// ngtcp2's clock: the steady clock in nanoseconds.
inline ngtcp2_tstamp quic_now() noexcept
{
    return static_cast<ngtcp2_tstamp>(std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
}

inline std::chrono::steady_clock::time_point quic_time(ngtcp2_tstamp ts) noexcept
{
    if (ts == UINT64_MAX) {
        return std::chrono::steady_clock::time_point::max();
    }
    return std::chrono::steady_clock::time_point(std::chrono::nanoseconds(ts));
}

// The wall clock in nanoseconds, for tokens that another process (a
// restarted server) must read.
inline ngtcp2_tstamp quic_system_now() noexcept
{
    return static_cast<ngtcp2_tstamp>(std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count());
}

// Saturated: a negative time is 0; one past ngtcp2's range is UINT64_MAX
// (M-R7: milliseconds::max() wrapped to a near-UINT64_MAX value, which
// ngtcp2 adds to timestamps).
inline ngtcp2_duration to_quic_duration(std::chrono::milliseconds ms) noexcept {
    if (ms.count() <= 0) {
        return 0;
    }
    if (static_cast<uint64_t>(ms.count()) > UINT64_MAX / NGTCP2_MILLISECONDS / 4) {
        return UINT64_MAX;
    }
    return static_cast<ngtcp2_duration>(ms.count()) * NGTCP2_MILLISECONDS;
}

// The deadline for a fiber's wait_until(): a far one for "never".
std::chrono::steady_clock::time_point wait_limit(std::chrono::steady_clock::time_point t) noexcept;

// Fiber switches on this thread so far (fairness budgets, SslCall).
inline uint64_t switch_count() noexcept {
    return fibers::Scheduler::current().stats().switches;
}

// ngtcp2's log to stderr when MEMORIA_H3_LOG is set (debugging only).
void quic_log_printf(void* user_data, const char* format, ...);
bool quic_log_enabled() noexcept;

// Bytes from OpenSSL's generator; terminates if the system has none.
void quic_random(uint8_t* dest, std::size_t size) noexcept;

// ErrorCode::IO, "{protocol} with {peer}: ngtcp2 {what}: ..." with ngtcp2's
// text and the TLS errors, if any.
Unexpected quic_failure(int code, std::string_view what, std::string_view protocol, std::string_view peer,
                        std::string_view tls_errors = {});

// The name of an application's error code ("H3_REQUEST_CANCELLED"), or
// "unknown error code".
using ErrorNames = std::string_view (*)(uint64_t code) noexcept;

// QUIC's name of a transport error code.
std::string_view transport_error_name(uint64_t code) noexcept;

// The reason a connection closed (a CONNECTION_CLOSE either side sent);
// application codes are named by `names`.
std::string describe_ccerr(const ngtcp2_ccerr& error, ErrorNames names);

// A token bucket: `burst` tokens at once, `rate` more per second.
class TokenBucket {
    double tokens_{};
    double burst_{};
    double rate_{};
    std::chrono::steady_clock::time_point last_{};
public:
    TokenBucket() = default;
    TokenBucket(uint32_t burst, uint32_t rate) noexcept;
    // False when no token is left.
    bool take() noexcept;
};

}
