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

// What a server's and a client's QUIC connection share, and what an
// application sees of either (docs/hrpc-quic.md, "Refactor").

#include <memoria/quic/application.hpp>
#include <memoria/quic/common.hpp>
#include <memoria/quic/tls.hpp>

#include <memoria/fibers/condition_variable.hpp>
#include <memoria/fibers/mutex.hpp>

#include <ngtcp2/ngtcp2.h>
#include <ngtcp2/ngtcp2_crypto.h>
#include <ngtcp2/ngtcp2_crypto_ossl.h>

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace memoria::quic {

// One QUIC connection on ngtcp2 with libngtcp2_crypto_ossl. No library call
// switches fibers: callbacks record, post and notify, and every ngtcp2 call
// that may run OpenSSL runs under SslCall.
class QuicConnection {
public:
    using Clock = std::chrono::steady_clock;

    virtual ~QuicConnection() noexcept;
    QuicConnection(const QuicConnection&) = delete;
    QuicConnection& operator=(const QuicConnection&) = delete;

    virtual bool is_server() const noexcept = 0;
    // No close has begun: the application may write.
    virtual bool is_open() const noexcept = 0;
    // Closes with CONNECTION_CLOSE of the application type, `code` and
    // `reason` (a literal: it must live until the close is written), unless
    // an error was set before.
    virtual void close(uint64_t code, std::string_view reason) noexcept = 0;

    ngtcp2_conn* conn() const noexcept {return conn_;}
    SSL* ssl() const noexcept {return ssl_;}
    bool handshake_done() const noexcept {return handshake_done_;}
    // The ALPN the handshake selected; "" before.
    std::string_view alpn() const noexcept {return alpn_;}
    // "HTTP/3", "QUIC": the protocol in messages.
    const std::string& protocol() const noexcept {return protocol_;}
    // "quic 127.0.0.1:4433": the peer in messages; follows a migration.
    const std::string& peer_text() const noexcept {return peer_text_;}
    QuicMemory& memory() noexcept {return memory_;}
    TlsStreamStats& tls_stats() noexcept {return tls_stats_;}
    const QuicApplicationInfo& info() const noexcept {return *info_;}

    // Wakes the connection's writer: there is something to send.
    void kick() noexcept
    {
        kick_ = true;
        cv_.notify_one();
    }

    // The error of the CONNECTION_CLOSE to send; the first one set wins.
    // `reason` must live until the close is written (a literal).
    void set_app_error(uint64_t code, std::string_view reason = {}) noexcept;
    void set_liberr(int rv) noexcept;
    bool error_set() const noexcept {return error_set_;}

protected:
    ngtcp2_conn* conn_{};
    SSL* ssl_{};
    ngtcp2_crypto_ossl_ctx* ossl_{};
    ngtcp2_crypto_conn_ref conn_ref_{};
    ngtcp2_ccerr last_error_{};
    bool error_set_{false};
    TlsStreamStats tls_stats_{};
    QuicMemory memory_;

    QuicApplication* app_{};
    // The application's codes: the selected one's, the default's before.
    const QuicApplicationInfo* info_{};
    bool app_started_{false};
    bool handshake_done_{false};
    std::string protocol_;
    std::string peer_text_;
    std::string alpn_;
    std::vector<uint8_t> tx_;

    fibers::mutex mutex_;
    fibers::condition_variable cv_;     // the writer waits here
    bool kick_{false};

    std::size_t budget_bytes_{0};
    uint64_t budget_switches_{0};

    QuicConnection(std::string protocol, std::string peer_text, const QuicApplicationInfo* info);

    // The SSL object of the connection (after conn_ is made).
    Expected<void> init_ssl(const TlsContext& context);

    // The CONNECTION_CLOSE is no error (the application's no-error code, or
    // the transport's NO_ERROR).
    bool closes_without_error() const noexcept;
    std::string describe(const ngtcp2_ccerr& error) const {
        return describe_ccerr(error, info_ ? info_->error_names : nullptr);
    }

    // The fairness budget of the writer: yields after `limit` bytes without
    // a switch (0: never); counts the yields in `yields` if not null.
    void account(std::size_t bytes, std::size_t limit, uint64_t* yields);

    // The writer was woken (packets read, the application wrote): with an
    // application that asks for it (QuicApplicationInfo::settle_writes) it
    // yields once, so that the fibers those packets woke (a handler, a caller
    // waiting for its response) run first and their stream data goes out in
    // the packet that carries the ACK. ngtcp2 delays an ACK by at most an
    // eighth of the smoothed RTT (conn_compute_ack_delay(), a few
    // microseconds on loopback), so a writer that ran at once sent the ACK
    // alone and the data in a second packet (docs/hrpc-quic.md, step 11).
    void settle_before_write();

    // The stream callbacks, which forward to the application.
    static void stream_callbacks(ngtcp2_callbacks& cb) noexcept;
    // ngtcp2_conn_write_aggregate_pkt's: one packet of the application's
    // stream data.
    static ngtcp2_ssize write_pkt(ngtcp2_conn* conn, ngtcp2_path* path, ngtcp2_pkt_info* pi, uint8_t* dest,
                                  std::size_t destlen, ngtcp2_tstamp ts, void* user_data);
    static QuicConnection& self(void* ud) noexcept {return *static_cast<QuicConnection*>(ud);}
};

}
