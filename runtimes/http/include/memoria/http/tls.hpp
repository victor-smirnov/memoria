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

// TLS over a reactor TCP stream with OpenSSL 3.5 (docs/http-design.md, "TLS").
//
// The TLS core (init_tls(), SslCall, TlsContext and their kin) is QuicLib's
// (memoria/quic/tls.hpp, which explains the rules that make OpenSSL safe on
// fibers); it is named here too. A TLS stream reads and writes two buffers of
// its own through a BIO; the socket I/O, which may block the fiber, happens
// between SSL calls. A BIO whose read callback blocks the fiber on the socket
// would be simpler and is wrong: the fiber would suspend inside SSL_read with
// its errors in the thread's shared queue.

#include <memoria/http/stream.hpp>
#include <memoria/quic/tls.hpp>

#include <memoria/fibers/mutex.hpp>

#include <openssl/ssl.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

namespace memoria::http {

using quic::TlsInitOptions;
using quic::init_tls;
using quic::tls_initialized;
using quic::TlsAllocStats;
using quic::tls_alloc_stats;
using quic::take_openssl_errors;
using quic::TlsStreamStats;
using quic::SslCall;
using quic::TlsVersion;
using quic::TlsCertificate;
using quic::TlsServerConfig;
using quic::TlsClientConfig;
using quic::TlsContext;


// TLS over a TCP stream, client or server. Made by server() or client(); the
// handshake runs on the first read() or write(), or explicitly in handshake().
//
// One fiber may read while another writes. With one fiber doing both
// (HTTP/1.1, the default), read() flushes the records its SSL calls produced
// (a session ticket, a key update) before it blocks on the socket; with a
// reader and a writer fiber (HTTP/2), set_flush_on_read(false) leaves that to
// the writer.
class TlsStream final: public Stream {
public:
    // Plaintext is encrypted into the output buffer; once this much
    // ciphertext is pending, write() flushes it.
    static constexpr std::size_t FLUSH_THRESHOLD = 32 * 1024;
    static constexpr std::size_t INPUT_BUFFER = 32 * 1024;
    static constexpr std::size_t OUTPUT_BUFFER = 64 * 1024;

private:
    // Ciphertext between the socket and OpenSSL: a byte range in a fixed
    // block. OpenSSL reads and writes it through the BIO.
    struct Buffer {
        std::unique_ptr<uint8_t[]> data;
        std::size_t capacity{};
        std::size_t begin{};
        std::size_t end{};

        std::size_t size() const noexcept {return end - begin;}
        std::size_t tail_room() const noexcept {return capacity - end;}
        void compact() noexcept;
    };

    std::shared_ptr<TlsContext> context_;
    std::unique_ptr<TcpStream> tcp_;
    SSL* ssl_{};
    Buffer in_;
    Buffer out_;
    fibers::mutex flush_mutex_;
    bool flushing_{false};          // a flush is sending from out_: don't move its bytes
    bool eof_{false};               // the socket ended
    bool handshake_done_{false};
    bool flush_on_read_{true};
    bool closed_by_peer_{false};    // close_notify received
    bool shut_down_{false};
    TlsStreamStats stats_{};
    std::string peer_;

    TlsStream(std::shared_ptr<TlsContext> context, std::unique_ptr<TcpStream> tcp);

    friend struct TlsBio;

public:
    ~TlsStream() noexcept override;

    // `tcp` is an accepted connection.
    [[nodiscard]] static Expected<std::unique_ptr<TlsStream>> server(std::shared_ptr<TlsContext> context, std::unique_ptr<TcpStream> tcp);

    // `server_name` is sent as SNI and verified against the certificate (a
    // DNS name or an IP address; an IP address is not sent as SNI).
    [[nodiscard]] static Expected<std::unique_ptr<TlsStream>> client(std::shared_ptr<TlsContext> context, std::unique_ptr<TcpStream> tcp,
                                                                     std::string_view server_name);

    // Runs the handshake to its end, blocking the fiber. ErrorCode::TLS if
    // either side rejects it (the alert is sent to the peer first);
    // ErrorCode::END_OF_FILE if the connection ends during it.
    [[nodiscard]] Expected<void> handshake();

    // Plaintext from the peer. 0 after the peer's close_notify;
    // ErrorCode::END_OF_FILE when the TCP connection ends without one
    // (a truncation attack or, more often, a peer that just closed).
    [[nodiscard]] Expected<std::size_t> read(uint8_t* data, std::size_t size) override;

    // Encrypts into the output buffer; flushes at FLUSH_THRESHOLD.
    [[nodiscard]] Expected<void> write(const uint8_t* data, std::size_t size) override;

    // Writes the pending records to the socket, blocking the fiber while its
    // send buffer is full. One flush at a time; a reader that finds the output
    // buffer full waits for it.
    [[nodiscard]] Expected<void> flush() override;

    // Sends close_notify, flushes, then ends the TCP output. Does not wait
    // for the peer's close_notify.
    [[nodiscard]] Expected<void> shutdown() override;

    void abort() noexcept override;

    TcpStream& tcp() noexcept override {return *tcp_;}
    std::string_view peer() const noexcept override {return peer_;}

    using Stream::write;

    // With two fibers (a reader and a writer), the reader must not block on
    // the socket's send buffer: set this to false and let the writer flush.
    void set_flush_on_read(bool value) noexcept {flush_on_read_ = value;}

    std::size_t pending_output() const noexcept {return out_.size();}

    // The protocol ALPN selected ("" if none), the server name the client
    // sent ("" if none).
    std::string_view alpn() const noexcept;
    std::string_view server_name() const noexcept;
    bool handshake_done() const noexcept {return handshake_done_;}
    const TlsStreamStats& stats() const noexcept {return stats_;}
    SSL* ssl() const noexcept {return ssl_;}

private:
    // Reads from the socket into the input buffer; false at the end of the stream.
    Expected<bool> fill();
    Expected<void> ensure_handshake();
};

}
