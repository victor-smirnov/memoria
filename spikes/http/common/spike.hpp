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

// What the HTTP spikes share (docs/http-design.md): checks that count
// failures, a watchdog that measures how long the reactor thread was kept
// from running its fibers, allocation accounting for the libraries' hooks,
// and a self-signed certificate made in memory.

#include <memoria/core/error.hpp>
#include <memoria/fibers/fiber.hpp>
#include <memoria/fibers/scheduler.hpp>

#include <openssl/evp.h>
#include <openssl/x509.h>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <memory_resource>
#include <string>
#include <thread>

namespace memoria::spike {

// ---------------------------------------------------------------- checks

int& failures();

void check(bool condition, const std::string& what);

// A check on time (the watchdog's lateness). It fails the run only when
// MEMORIA_SPIKE_STRICT_TIMING=1; otherwise a miss is printed as "warn", because
// load from other processes (a parallel ctest, a build) delays the reactor
// thread without anything in it blocking.
void timing_check(bool condition, const std::string& what);

template <typename T>
T check_ok(Expected<T>&& result, const std::string& what)
{
    if (!result) {
        std::printf("FAIL %s: %s\n", what.c_str(), to_string(result.error()).c_str());
        std::fflush(stdout);
        failures()++;
        std::exit(1);
    }
    if constexpr (!std::is_void_v<T>) {
        return std::move(*result);
    }
}

void report(const std::string& line);


// A library call that must not suspend the fiber (its callbacks run inside
// it with the library's state half updated). Terminates if one did.
// Also records the longest call per name (longest_calls()).
class NoSwitchScope {
    uint64_t switches_;
    const char* what_;
    std::chrono::steady_clock::time_point start_;
public:
    explicit NoSwitchScope(const char* what);
    ~NoSwitchScope() noexcept;
    NoSwitchScope(const NoSwitchScope&) = delete;
    NoSwitchScope& operator=(const NoSwitchScope&) = delete;
};


// The longest time a call took, by name; and a line per name.
void record_call(const char* what, std::chrono::steady_clock::duration took);
std::string longest_calls();


// ---------------------------------------------------------------- watchdog

// A fiber on the reactor that sleeps 1 ms in a loop and records how late it
// wakes. Anything that holds the reactor thread (a blocking system call, a
// long computation in a callback) shows as lateness.
//
// Lateness on a loaded machine is also preemption. The reactor polls without
// sleeping, so its thread runs all the time it is not preempted: the thread's
// CPU time over a tick, less the 1 ms, is the lateness spent running
// (max_late_on_cpu), which is what the thread itself held.
class Watchdog {
    std::chrono::steady_clock::duration max_late_{};
    std::chrono::nanoseconds max_late_on_cpu_{};
    uint64_t ticks_{};
    uint64_t over_1ms_{};
    uint64_t over_5ms_{};
    bool stop_{false};
    fibers::fiber fiber_;

public:
    Watchdog();
    ~Watchdog();

    void stop();

    std::chrono::microseconds max_late() const {
        return std::chrono::duration_cast<std::chrono::microseconds>(max_late_);
    }
    std::chrono::microseconds max_late_on_cpu() const {
        return std::chrono::duration_cast<std::chrono::microseconds>(max_late_on_cpu_);
    }
    uint64_t ticks() const {return ticks_;}
    uint64_t over_1ms() const {return over_1ms_;}
    uint64_t over_5ms() const {return over_5ms_;}
    std::string summary() const;
};


// ---------------------------------------------------------------- allocations

// Counts allocations, and the ones made on a thread other than the owner's.
struct AllocCounters {
    std::atomic<uint64_t> allocs{};
    std::atomic<uint64_t> frees{};
    std::atomic<uint64_t> bytes{};
    std::atomic<int64_t>  live_bytes{};
    std::atomic<int64_t>  peak_bytes{};
    std::atomic<uint64_t> foreign_thread{};

    void on_alloc(std::size_t size, bool foreign) noexcept;
    void on_free(std::size_t size) noexcept;
    std::string summary() const;
};

// A memory resource that counts and checks the thread: where a per-CPU heap
// or a connection's arena would go (docs/memory-design.md). Here it forwards
// to the global new/delete.
class CountingResource final: public std::pmr::memory_resource {
    std::pmr::memory_resource* upstream_;
    std::thread::id owner_;
public:
    AllocCounters counters;

    explicit CountingResource(std::pmr::memory_resource* upstream = std::pmr::new_delete_resource()):
        upstream_(upstream), owner_(std::this_thread::get_id())
    {}

    std::thread::id owner() const noexcept {return owner_;}

private:
    void* do_allocate(std::size_t bytes, std::size_t align) override;
    void do_deallocate(void* p, std::size_t bytes, std::size_t align) override;
    bool do_is_equal(const std::pmr::memory_resource& other) const noexcept override {return this == &other;}
};

// C-style malloc/free/calloc/realloc over a memory_resource, for libraries
// whose free() gets no size: a 16-byte header keeps the size.
void* c_malloc(std::pmr::memory_resource* res, std::size_t size) noexcept;
void  c_free(std::pmr::memory_resource* res, void* ptr) noexcept;
void* c_calloc(std::pmr::memory_resource* res, std::size_t n, std::size_t size) noexcept;
void* c_realloc(std::pmr::memory_resource* res, void* ptr, std::size_t size) noexcept;


// ---------------------------------------------------------------- OpenSSL

// Installs counting allocation hooks with CRYPTO_set_mem_functions. They are
// process-wide and must be set before OpenSSL allocates anything, so this
// runs first in main(). Returns false if OpenSSL refused (it had allocated).
bool install_openssl_alloc_hooks();

// Process-wide OpenSSL counters: on the reactor thread, on other threads.
struct OpenSslAllocs {
    AllocCounters total;
    std::atomic<uint64_t> on_reactor_thread{};
    std::atomic<uint64_t> elsewhere{};
};
OpenSslAllocs& openssl_allocs();

// The reactor thread, for the hooks' thread check.
void set_reactor_thread(std::thread::id id);

// The connection OpenSSL's allocations are charged to while the calling
// thread runs an SSL call (see TlsStream: an SSL call never suspends the
// fiber, so a thread-local is exact).
AllocCounters*& openssl_charge_to();

struct CertAndKey {
    std::unique_ptr<X509, decltype(&X509_free)> cert{nullptr, X509_free};
    std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> key{nullptr, EVP_PKEY_free};
};

// A P-256 key and a self-signed certificate for `host` (CN and DNS SAN).
Expected<CertAndKey> make_self_signed(const std::string& host);

}
