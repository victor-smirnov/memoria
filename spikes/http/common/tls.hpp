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

// TLS over a reactor byte stream with OpenSSL memory BIOs.
//
// The rule that makes OpenSSL safe on fibers: an SSL call never suspends the
// fiber. OpenSSL reads from and writes to two memory BIOs only; the socket
// I/O, which may block the fiber, happens between SSL calls. Two things
// follow:
//
//  - OpenSSL's error queue is per thread, and every fiber of the reactor
//    shares it. SslCall clears it before each SSL call and takes what the
//    call left right after it, before anything can switch fibers, so one
//    connection never sees another's errors. SslCall checks that no switch
//    happened (the scheduler's switch count) and terminates if one did.
//  - A thread-local "current connection" set around the call is exact, so
//    OpenSSL's allocations (made through process-wide hooks) can be charged
//    to the connection.
//
// A BIO whose read callback blocks the fiber on the socket would be simpler
// and is wrong: the fiber would suspend inside SSL_read with its errors in
// the shared queue, and another connection's SSL call would clear or extend
// them.

#include "spike.hpp"

#include <memoria/core/tools/iostreams.hpp>
#include <memoria/fibers/mutex.hpp>

#include <openssl/ssl.h>

#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace memoria::spike {

// The text of every entry in the calling thread's OpenSSL error queue,
// oldest first, joined by "; ". Empties the queue.
std::string take_openssl_errors();

// Guards one SSL call (see above).
class SslCall {
    uint64_t switches_;
    std::chrono::steady_clock::time_point start_;
    AllocCounters* previous_;
    const char* name_;
public:
    // `name` is the call's name in longest_calls().
    explicit SslCall(AllocCounters* charge, const char* name = "SSL call");
    ~SslCall() noexcept;

    SslCall(const SslCall&) = delete;
    SslCall& operator=(const SslCall&) = delete;

    // The error of a failed call: SSL_get_error()'s kind and the queue's
    // entries. Must be called before the guard ends.
    Unexpected failure(SSL* ssl, int result, std::string_view what);

    // The queue's entries ("" if none), for a library that made SSL calls
    // inside its own call (ngtcp2's crypto callbacks). Empties the queue.
    std::string errors();

    // Terminates if the fiber was switched since the guard was made.
    void assert_no_switch() const;
};

class TlsContext {
    std::unique_ptr<SSL_CTX, decltype(&SSL_CTX_free)> ctx_{nullptr, SSL_CTX_free};
    // On the heap: the ALPN callback keeps a pointer to it across moves.
    std::unique_ptr<std::vector<uint8_t>> alpn_wire_;

    TlsContext() = default;
public:
    TlsContext(TlsContext&&) = default;
    TlsContext& operator=(TlsContext&&) = default;

    // A TLS 1.3 server with the certificate; ALPN picks the first protocol of
    // `alpn` the client offers, and a client that offers none of them gets
    // the no_application_protocol alert.
    static Expected<TlsContext> server(const CertAndKey& cert, const std::vector<std::string>& alpn);

    // A client that verifies the server against `trusted` (nullptr: no trust
    // anchor, so verification fails) and offers `alpn`.
    static Expected<TlsContext> client(X509* trusted, const std::vector<std::string>& alpn);

    SSL_CTX* get() const noexcept {return ctx_.get();}
    const std::vector<uint8_t>& alpn_wire() const noexcept {return *alpn_wire_;}
};

struct TlsStats {
    uint64_t socket_reads{};
    uint64_t socket_writes{};
    uint64_t bytes_in{};
    uint64_t bytes_out{};
    std::chrono::steady_clock::duration longest_flush{};
};

class TlsStream {
    std::unique_ptr<SSL, decltype(&SSL_free)> ssl_{nullptr, SSL_free};
    BIO* in_bio_{};     // network to SSL; owned by ssl_
    BIO* out_bio_{};    // SSL to network; owned by ssl_
    BinaryInputStream in_;
    BinaryOutputStream out_;
    std::vector<uint8_t> read_buffer_;
    std::vector<uint8_t> write_buffer_;
    fibers::mutex flush_mutex_;
    AllocCounters* charge_;
    std::string name_;
    TlsStats stats_{};
    bool eof_{false};

    TlsStream(BinaryInputStream in, BinaryOutputStream out, AllocCounters* charge, std::string name);

public:
    // Records are flushed to the socket once this many bytes are pending.
    static constexpr std::size_t FLUSH_THRESHOLD = 64 * 1024;

    // `sni` is the server name a client sends and verifies; empty for a server.
    static Expected<std::unique_ptr<TlsStream>> create(const TlsContext& ctx, bool server,
            BinaryInputStream in, BinaryOutputStream out, const std::string& sni,
            AllocCounters* charge, std::string name);

    Expected<void> handshake();

    // Plaintext from the peer, blocking the fiber; 0 after the peer's
    // close_notify, ErrorCode::END_OF_FILE when the socket ends without one.
    // Does not write to the socket: pending_output() says whether the read
    // made records to send (a key update, an alert), and the caller's writer
    // flushes them, so a reader never blocks on a full send buffer.
    Expected<std::size_t> read(uint8_t* data, std::size_t size);

    // Encrypts into the output BIO; flushes when FLUSH_THRESHOLD is reached.
    Expected<void> write(const uint8_t* data, std::size_t size);

    // Writes the pending records to the socket, blocking the fiber while the
    // socket's send buffer is full. One flush at a time.
    Expected<void> flush();

    std::size_t pending_output() const;

    // Sends close_notify and flushes.
    Expected<void> shutdown();

    std::string alpn() const;
    const TlsStats& stats() const noexcept {return stats_;}
    SSL* ssl() const noexcept {return ssl_.get();}

private:
    // Reads from the socket into the input BIO; false at the end of the stream.
    Expected<bool> fill();
};

}
