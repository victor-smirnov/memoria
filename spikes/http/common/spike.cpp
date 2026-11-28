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

#include "spike.hpp"

#include <openssl/crypto.h>
#include <openssl/err.h>
#include <openssl/x509v3.h>

#include <cstdlib>
#include <cstring>
#include <map>
#include <string_view>

#include <time.h>

namespace memoria::spike {

int& failures()
{
    static int count = 0;
    return count;
}

void check(bool condition, const std::string& what)
{
    std::printf("%s %s\n", condition ? "ok  " : "FAIL", what.c_str());
    std::fflush(stdout);
    if (!condition) {
        failures()++;
    }
}

void timing_check(bool condition, const std::string& what)
{
    const char* strict = std::getenv("MEMORIA_SPIKE_STRICT_TIMING");
    if (strict && std::string_view(strict) == "1") {
        check(condition, what);
        return;
    }
    std::printf("%s %s\n", condition ? "ok  " : "warn", what.c_str());
    std::fflush(stdout);
}

void report(const std::string& line)
{
    std::printf("     %s\n", line.c_str());
    std::fflush(stdout);
}


namespace {
std::map<std::string, std::chrono::steady_clock::duration>& call_times()
{
    static std::map<std::string, std::chrono::steady_clock::duration> times;
    return times;
}
}

void record_call(const char* what, std::chrono::steady_clock::duration took)
{
    auto& t = call_times()[what];
    if (took > t) {
        t = took;
    }
}

std::string longest_calls()
{
    std::string text;
    for (auto& [name, took]: call_times()) {
        text += fmt::format("{}{} {} us", text.empty() ? "" : ", ", name,
                            std::chrono::duration_cast<std::chrono::microseconds>(took).count());
    }
    return text;
}

NoSwitchScope::NoSwitchScope(const char* what):
    switches_(fibers::Scheduler::current().stats().switches), what_(what),
    start_(std::chrono::steady_clock::now())
{}

NoSwitchScope::~NoSwitchScope() noexcept
{
    record_call(what_, std::chrono::steady_clock::now() - start_);
    if (fibers::Scheduler::current().stats().switches != switches_) {
        panic("{}: the fiber was switched inside a library call", what_);
    }
}


Watchdog::Watchdog():
    fiber_([this]{
        using namespace std::chrono;
        auto thread_cpu = []{
            timespec ts{};
            clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
            return nanoseconds(ts.tv_sec * 1'000'000'000LL + ts.tv_nsec);
        };
        while (!stop_) {
            auto t0 = steady_clock::now();
            auto c0 = thread_cpu();
            fibers::this_fiber::sleep_for(milliseconds(1));
            auto late = steady_clock::now() - t0 - milliseconds(1);
            auto on_cpu = std::min<nanoseconds>(late, thread_cpu() - c0 - milliseconds(1));
            if (late > max_late_) {
                max_late_ = late;
            }
            if (on_cpu > max_late_on_cpu_) {
                max_late_on_cpu_ = on_cpu;
            }
            ticks_++;
            if (late > milliseconds(1)) {
                over_1ms_++;
            }
            if (late > milliseconds(5)) {
                over_5ms_++;
            }
        }
    })
{}

std::string Watchdog::summary() const
{
    return fmt::format("{} ticks of 1 ms, at most {} us late ({} us of it on the CPU); {} more than 1 ms late, {} more than 5 ms",
                       ticks_, max_late().count(), max_late_on_cpu().count(), over_1ms_, over_5ms_);
}

Watchdog::~Watchdog() {
    stop();
}

void Watchdog::stop()
{
    if (!stop_) {
        stop_ = true;
        (void)fiber_.join();
    }
}


void AllocCounters::on_alloc(std::size_t size, bool foreign) noexcept
{
    allocs++;
    bytes += size;
    int64_t live = live_bytes += static_cast<int64_t>(size);
    int64_t peak = peak_bytes.load();
    while (live > peak && !peak_bytes.compare_exchange_weak(peak, live)) {}
    if (foreign) {
        foreign_thread++;
    }
}

void AllocCounters::on_free(std::size_t size) noexcept
{
    frees++;
    live_bytes -= static_cast<int64_t>(size);
}

std::string AllocCounters::summary() const
{
    return fmt::format("{} allocations, {} frees, {} bytes, peak {} live bytes, {} on another thread",
                       allocs.load(), frees.load(), bytes.load(), peak_bytes.load(), foreign_thread.load());
}


void* CountingResource::do_allocate(std::size_t bytes, std::size_t align)
{
    counters.on_alloc(bytes, std::this_thread::get_id() != owner_);
    return upstream_->allocate(bytes, align);
}

void CountingResource::do_deallocate(void* p, std::size_t bytes, std::size_t align)
{
    counters.on_free(bytes);
    upstream_->deallocate(p, bytes, align);
}


namespace {
constexpr std::size_t HEADER = 16;
}

void* c_malloc(std::pmr::memory_resource* res, std::size_t size) noexcept
{
    auto* p = static_cast<std::byte*>(res->allocate(size + HEADER, alignof(std::max_align_t)));
    std::memcpy(p, &size, sizeof(size));
    return p + HEADER;
}

void c_free(std::pmr::memory_resource* res, void* ptr) noexcept
{
    if (!ptr) {
        return;
    }
    auto* p = static_cast<std::byte*>(ptr) - HEADER;
    std::size_t size;
    std::memcpy(&size, p, sizeof(size));
    res->deallocate(p, size + HEADER, alignof(std::max_align_t));
}

void* c_calloc(std::pmr::memory_resource* res, std::size_t n, std::size_t size) noexcept
{
    std::size_t total = n * size;
    void* p = c_malloc(res, total);
    std::memset(p, 0, total);
    return p;
}

void* c_realloc(std::pmr::memory_resource* res, void* ptr, std::size_t size) noexcept
{
    if (!ptr) {
        return c_malloc(res, size);
    }
    std::size_t old;
    std::memcpy(&old, static_cast<std::byte*>(ptr) - HEADER, sizeof(old));
    void* p = c_malloc(res, size);
    std::memcpy(p, ptr, std::min(old, size));
    c_free(res, ptr);
    return p;
}


namespace {

std::atomic<std::thread::id> reactor_thread_{};
thread_local AllocCounters* charge_to_ = nullptr;

// OpenSSL's hooks: malloc with a header that keeps the size and the counters
// the block was charged to, so the free is charged back to them.
struct OsslHeader {
    std::size_t size;
    AllocCounters* charged;
};
static_assert(sizeof(OsslHeader) <= HEADER);

void* ossl_malloc(std::size_t size, const char*, int)
{
    auto* p = static_cast<std::byte*>(std::malloc(size + HEADER));
    if (!p) {
        return nullptr;
    }
    OsslHeader h{size, charge_to_};
    std::memcpy(p, &h, sizeof(h));

    OpenSslAllocs& a = openssl_allocs();
    bool on_reactor = std::this_thread::get_id() == reactor_thread_.load();
    a.total.on_alloc(size, !on_reactor);
    (on_reactor ? a.on_reactor_thread : a.elsewhere)++;
    if (h.charged) {
        h.charged->on_alloc(size, !on_reactor);
    }
    return p + HEADER;
}

void ossl_free(void* ptr, const char*, int)
{
    if (!ptr) {
        return;
    }
    auto* p = static_cast<std::byte*>(ptr) - HEADER;
    OsslHeader h;
    std::memcpy(&h, p, sizeof(h));
    openssl_allocs().total.on_free(h.size);
    if (h.charged) {
        h.charged->on_free(h.size);
    }
    std::free(p);
}

void* ossl_realloc(void* ptr, std::size_t size, const char* file, int line)
{
    if (!ptr) {
        return ossl_malloc(size, file, line);
    }
    if (size == 0) {
        ossl_free(ptr, file, line);
        return nullptr;
    }
    OsslHeader h;
    std::memcpy(&h, static_cast<std::byte*>(ptr) - HEADER, sizeof(h));
    void* p = ossl_malloc(size, file, line);
    if (!p) {
        return nullptr;
    }
    std::memcpy(p, ptr, std::min(h.size, size));
    ossl_free(ptr, file, line);
    return p;
}

}

bool install_openssl_alloc_hooks() {
    return CRYPTO_set_mem_functions(ossl_malloc, ossl_realloc, ossl_free) == 1;
}

OpenSslAllocs& openssl_allocs()
{
    static OpenSslAllocs allocs;
    return allocs;
}

void set_reactor_thread(std::thread::id id) {
    reactor_thread_ = id;
}

AllocCounters*& openssl_charge_to() {
    return charge_to_;
}


Expected<CertAndKey> make_self_signed(const std::string& host)
{
    CertAndKey result;
    result.key.reset(EVP_EC_gen("P-256"));
    if (!result.key) {
        return make_error(ErrorCode::INTERNAL, "EVP_EC_gen failed");
    }

    result.cert.reset(X509_new());
    X509* x = result.cert.get();
    X509_set_version(x, X509_VERSION_3);
    ASN1_INTEGER_set(X509_get_serialNumber(x), 1);
    X509_gmtime_adj(X509_getm_notBefore(x), -3600);
    X509_gmtime_adj(X509_getm_notAfter(x), 3600 * 24);
    X509_set_pubkey(x, result.key.get());

    X509_NAME* name = X509_get_subject_name(x);
    X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC, reinterpret_cast<const unsigned char*>(host.c_str()), -1, -1, 0);
    X509_set_issuer_name(x, name);

    std::string san = "DNS:" + host;
    X509_EXTENSION* ext = X509V3_EXT_conf_nid(nullptr, nullptr, NID_subject_alt_name, san.c_str());
    if (!ext) {
        return make_error(ErrorCode::INTERNAL, "can't make the subjectAltName extension");
    }
    X509_add_ext(x, ext, -1);
    X509_EXTENSION_free(ext);

    if (X509_sign(x, result.key.get(), EVP_sha256()) == 0) {
        return make_error(ErrorCode::INTERNAL, "X509_sign failed");
    }
    ERR_clear_error();
    return result;
}

}
