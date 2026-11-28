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

#include "h2_common.hpp"

#include <memoria/fibers/scheduler.hpp>

#include <algorithm>
#include <cstdlib>
#include <cstring>

namespace memoria::http {

namespace {

// A 16-byte header before each block keeps its size.
constexpr std::size_t HEADER = 16;

void* counted_malloc(std::size_t size, void* ud)
{
    auto* m = static_cast<H2Memory*>(ud);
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

void counted_free(void* ptr, void* ud)
{
    if (!ptr) {
        return;
    }
    auto* m = static_cast<H2Memory*>(ud);
    auto* p = static_cast<uint8_t*>(ptr) - HEADER;
    std::size_t size;
    std::memcpy(&size, p, sizeof(size));
    m->live_bytes -= size;
    std::free(p);
}

void* counted_calloc(std::size_t n, std::size_t size, void* ud)
{
    if (size != 0 && n > SIZE_MAX / size) {
        return nullptr;
    }
    void* p = counted_malloc(n * size, ud);
    if (p) {
        std::memset(p, 0, n * size);
    }
    return p;
}

void* counted_realloc(void* ptr, std::size_t size, void* ud)
{
    if (!ptr) {
        return counted_malloc(size, ud);
    }
    auto* m = static_cast<H2Memory*>(ud);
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

uint64_t switches() noexcept {
    return fibers::Scheduler::current().stats().switches;
}

}

H2Memory::H2Memory() noexcept
{
    mem.mem_user_data = this;
    mem.malloc = counted_malloc;
    mem.free = counted_free;
    mem.calloc = counted_calloc;
    mem.realloc = counted_realloc;
}

NoSwitch::NoSwitch(const char* what) noexcept: switches_(switches()), what_(what) {}

NoSwitch::~NoSwitch() noexcept
{
    if (switches() != switches_) {
        panic("{}: a callback switched fibers", what_);
    }
}

std::string_view h2_error_name(uint32_t code) noexcept
{
    switch (code) {
        case NGHTTP2_NO_ERROR:            return "NO_ERROR";
        case NGHTTP2_PROTOCOL_ERROR:      return "PROTOCOL_ERROR";
        case NGHTTP2_INTERNAL_ERROR:      return "INTERNAL_ERROR";
        case NGHTTP2_FLOW_CONTROL_ERROR:  return "FLOW_CONTROL_ERROR";
        case NGHTTP2_SETTINGS_TIMEOUT:    return "SETTINGS_TIMEOUT";
        case NGHTTP2_STREAM_CLOSED:       return "STREAM_CLOSED";
        case NGHTTP2_FRAME_SIZE_ERROR:    return "FRAME_SIZE_ERROR";
        case NGHTTP2_REFUSED_STREAM:      return "REFUSED_STREAM";
        case NGHTTP2_CANCEL:              return "CANCEL";
        case NGHTTP2_COMPRESSION_ERROR:   return "COMPRESSION_ERROR";
        case NGHTTP2_CONNECT_ERROR:       return "CONNECT_ERROR";
        case NGHTTP2_ENHANCE_YOUR_CALM:   return "ENHANCE_YOUR_CALM";
        case NGHTTP2_INADEQUATE_SECURITY: return "INADEQUATE_SECURITY";
        case NGHTTP2_HTTP_1_1_REQUIRED:   return "HTTP_1_1_REQUIRED";
        default:                          return "unknown error code";
    }
}

Unexpected nghttp2_failure(int code, std::string_view what, std::string_view peer)
{
    return make_error(ErrorCode::IO, "HTTP/2 with {}: nghttp2 {}: {}", peer, what, nghttp2_strerror(code));
}

}
