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

// Spike B (docs/http-design.md): HTTP/3 with ngtcp2 (OpenSSL 3.5's QUIC TLS
// API through libngtcp2_crypto_ossl) and nghttp3, over the reactor's
// UdpSocket, on one reactor thread.
//
// Server: a receiver fiber reads the UDP socket in batches and routes each
// packet by its destination connection ID to a connection fiber; a new
// Initial makes a new connection. A connection fiber feeds packets to
// ngtcp2, writes with ngtcp2_conn_write_aggregate_pkt (one GSO buffer per
// call) and waits on a condition variable until a packet comes, a handler
// has output, or ngtcp2_conn_get_expiry() passes; then
// ngtcp2_conn_handle_expiry(). A request has a handler fiber.
//
// Client: one connection and its own socket; one fiber that writes, then
// waits in UdpSocket::receive() until a datagram or the expiry.
//
// Every ngtcp2 call runs under SslCall: ngtcp2's crypto callbacks call
// OpenSSL inside it, so the per-thread error queue is cleared before and
// taken after, and OpenSSL's allocations are charged to the connection.
//
// Checks: (a) the reactor thread is not held (watchdog); (b) ngtcp2 and
// nghttp3 allocate through ngtcp2_mem / nghttp3_mem on the connection's
// thread, OpenSSL on the reactor thread; the responses; GSO and ECN use.

#include "common/spike.hpp"
#include "common/tls.hpp"

#include <memoria/reactor/application.hpp>
#include <memoria/reactor/reactor.hpp>
#include <memoria/reactor/udp_socket.hpp>

#include <memoria/fibers/condition_variable.hpp>
#include <memoria/fibers/fiber.hpp>
#include <memoria/fibers/mutex.hpp>

#include <ngtcp2/ngtcp2.h>
#include <ngtcp2/ngtcp2_crypto.h>
#include <ngtcp2/ngtcp2_crypto_ossl.h>
#include <nghttp3/nghttp3.h>

#include <openssl/rand.h>
#include <openssl/ssl.h>

#include <array>
#include <chrono>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <string>
#include <thread>
#include <vector>

using namespace memoria;
using namespace memoria::reactor;
using namespace memoria::spike;
using namespace std::chrono_literals;

namespace {

// Blocking shows as tens of milliseconds; on a quiet machine the spikes stay
// under 3 ms, and under a parallel ctest run slowed execution counts too.
constexpr auto WATCHDOG_LIMIT = 10ms;
constexpr std::size_t SERVER_CIDLEN = 16;
constexpr std::size_t BIG_RESPONSE = 32 * 1024 * 1024;
constexpr std::size_t ECHO_BODY = 300 * 1000;
constexpr std::size_t TX_BUFFER = 64 * 1024;

// Packets a connection fiber reads before it yields: a fiber whose socket
// always has data never blocks, and would hold the thread.
constexpr std::size_t PACKET_BUDGET = 64;

uint8_t pattern(std::size_t i) {
    return static_cast<uint8_t>((i * 7 + 3) & 0xFF);
}

// pattern() has period 256, so any offset of a response made of it can point
// into this buffer, which lives until the process ends (nghttp3 keeps the
// pointer until the data is acknowledged).
const std::array<uint8_t, 256 + 16384>& pattern_buffer()
{
    static const auto buffer = []{
        std::array<uint8_t, 256 + 16384> b{};
        for (std::size_t c = 0; c < b.size(); c++) {
            b[c] = pattern(c);
        }
        return b;
    }();
    return buffer;
}

ngtcp2_tstamp now_ns() {
    return static_cast<ngtcp2_tstamp>(std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
}

std::chrono::steady_clock::time_point to_time_point(ngtcp2_tstamp ts) {
    return std::chrono::steady_clock::time_point(std::chrono::nanoseconds(ts));
}

std::string cid_key(const uint8_t* data, std::size_t len) {
    return std::string(reinterpret_cast<const char*>(data), len);
}

std::string make_body(std::size_t size, std::size_t seed)
{
    std::string body(size, '\0');
    for (std::size_t c = 0; c < size; c++) {
        body[c] = static_cast<char>(pattern(c + seed));
    }
    return body;
}

nghttp3_nv make_nv(const std::string& name, const std::string& value)
{
    return nghttp3_nv{
        reinterpret_cast<const uint8_t*>(name.data()),
        reinterpret_cast<const uint8_t*>(value.data()),
        name.size(), value.size(), NGHTTP3_NV_FLAG_NONE
    };
}

void rand_bytes(uint8_t* dest, std::size_t len) {
    // Fails only when the system has no randomness, which ends the process.
    if (RAND_bytes(dest, static_cast<int>(len)) != 1) {
        panic("RAND_bytes failed");
    }
}

template <typename Mem>
Mem make_mem(std::pmr::memory_resource* res)
{
    return Mem{
        res,
        [](size_t size, void* ud) -> void* { return c_malloc(static_cast<std::pmr::memory_resource*>(ud), size); },
        [](void* ptr, void* ud) { c_free(static_cast<std::pmr::memory_resource*>(ud), ptr); },
        [](size_t n, size_t size, void* ud) -> void* { return c_calloc(static_cast<std::pmr::memory_resource*>(ud), n, size); },
        [](void* ptr, size_t size, void* ud) -> void* { return c_realloc(static_cast<std::pmr::memory_resource*>(ud), ptr, size); },
    };
}

std::array<uint8_t, 32> static_secret()
{
    static std::array<uint8_t, 32> secret = []{
        std::array<uint8_t, 32> s{};
        rand_bytes(s.data(), s.size());
        return s;
    }();
    return secret;
}

Unexpected quic_error(int code, const char* what, const std::string& tls_errors) {
    return make_error(ErrorCode::IO, "ngtcp2 {}: {}{}{}", what, ngtcp2_strerror(code),
                      tls_errors.empty() ? "" : "; TLS: ", tls_errors);
}


// What both sides of the spike share: the ngtcp2 and nghttp3 objects, the
// TLS session, the allocation accounting, and the write path.
class QuicConnection {
protected:
    ngtcp2_conn* conn_{};
    nghttp3_conn* http_{};
    SSL* ssl_{};
    ngtcp2_crypto_ossl_ctx* ossl_{};
    ngtcp2_crypto_conn_ref conn_ref_{};
    ngtcp2_ccerr last_error_{};

    UdpSocket& socket_;
    SocketAddress local_;
    SocketAddress peer_;

    CountingResource ngtcp2_resource_;
    CountingResource nghttp3_resource_;
    ngtcp2_mem ngtcp2_mem_;
    nghttp3_mem nghttp3_mem_;

    std::vector<uint8_t> tx_;
    bool is_server_;

public:
    // Static: OpenSSL may free blocks charged here after the connection.
    AllocCounters* openssl_allocs;

    uint64_t gso_buffers{};
    uint64_t packets_sent{};
    uint64_t packets_received{};
    uint64_t ecn_marked_received{};
    uint64_t expiries{};

    QuicConnection(UdpSocket& socket, const SocketAddress& peer, bool is_server, AllocCounters* ossl_allocs):
        socket_(socket), local_(socket.local_address()), peer_(peer),
        ngtcp2_mem_(make_mem<ngtcp2_mem>(&ngtcp2_resource_)),
        nghttp3_mem_(make_mem<nghttp3_mem>(&nghttp3_resource_)),
        tx_(TX_BUFFER), is_server_(is_server), openssl_allocs(ossl_allocs)
    {
        ngtcp2_ccerr_default(&last_error_);
        conn_ref_.get_conn = [](ngtcp2_crypto_conn_ref* ref) {
            return static_cast<QuicConnection*>(ref->user_data)->conn_;
        };
        conn_ref_.user_data = this;
    }

    virtual ~QuicConnection()
    {
        if (http_) {
            nghttp3_conn_del(http_);
        }
        if (conn_) {
            ngtcp2_conn_del(conn_);
        }
        SslCall call(openssl_allocs);
        if (ssl_) {
            SSL_set_app_data(ssl_, nullptr);
            SSL_free(ssl_);
        }
        if (ossl_) {
            ngtcp2_crypto_ossl_ctx_del(ossl_);
        }
    }

    const AllocCounters& ngtcp2_allocs() const {return ngtcp2_resource_.counters;}
    const AllocCounters& nghttp3_allocs() const {return nghttp3_resource_.counters;}

    ngtcp2_path path_to(const SocketAddress& remote)
    {
        ngtcp2_path path{};
        path.local.addr = const_cast<sockaddr*>(local_.sockaddr_ptr());
        path.local.addrlen = local_.length();
        path.remote.addr = const_cast<sockaddr*>(remote.sockaddr_ptr());
        path.remote.addrlen = remote.length();
        return path;
    }

    // ngtcp2_conn_read_pkt for one received datagram. `closing` is set when
    // the peer closed the connection (draining).
    Expected<void> read_packet(std::span<const uint8_t> data, const SocketAddress& from, Ecn ecn, bool& closing)
    {
        ngtcp2_path path = path_to(from);
        ngtcp2_pkt_info pi{};
        pi.ecn = static_cast<uint8_t>(ecn);
        packets_received++;
        if (ecn != Ecn::NOT_ECT) {
            ecn_marked_received++;
        }

        int rv;
        std::string tls_errors;
        {
            SslCall call(openssl_allocs, "ngtcp2_conn_read_pkt");
            rv = ngtcp2_conn_read_pkt(conn_, &path, &pi, data.data(), data.size(), now_ns());
            tls_errors = call.errors();
        }
        if (rv == 0) {
            return {};
        }
        if (rv == NGTCP2_ERR_DRAINING || rv == NGTCP2_ERR_CLOSING) {
            closing = true;
            return {};
        }
        if (rv == NGTCP2_ERR_CRYPTO) {
            ngtcp2_ccerr_set_tls_alert(&last_error_, ngtcp2_conn_get_tls_alert(conn_), nullptr, 0);
        }
        else {
            ngtcp2_ccerr_set_liberr(&last_error_, rv, nullptr, 0);
        }
        return quic_error(rv, "read_pkt", tls_errors);
    }

    // Sends what ngtcp2 and nghttp3 have, in GSO buffers.
    Expected<void> write_all()
    {
        ngtcp2_tstamp ts = now_ns();
        while (true)
        {
            ngtcp2_path_storage ps;
            ngtcp2_path_storage_zero(&ps);
            ngtcp2_pkt_info pi{};
            std::size_t gso_size = 0;

            std::size_t limit = std::min<std::size_t>(tx_.size(), 64 * ngtcp2_conn_get_path_max_tx_udp_payload_size(conn_));
            ngtcp2_ssize n;
            std::string tls_errors;
            {
                SslCall call(openssl_allocs, "ngtcp2_conn_write_aggregate_pkt");
                n = ngtcp2_conn_write_aggregate_pkt(conn_, &ps.path, &pi, tx_.data(), limit, &gso_size, write_pkt, ts);
                tls_errors = call.errors();
            }
            if (n < 0) {
                ngtcp2_ccerr_set_liberr(&last_error_, static_cast<int>(n), nullptr, 0);
                return quic_error(static_cast<int>(n), "write_aggregate_pkt", tls_errors);
            }
            if (n == 0) {
                return {};
            }

            LOGOS_TRY(SocketAddress to, SocketAddress::of(ps.path.remote.addr, ps.path.remote.addrlen));
            std::size_t size = static_cast<std::size_t>(n);
            SendDatagram dg{
                .data = std::span<const uint8_t>(tx_.data(), size),
                .peer = &to,
                .ecn = static_cast<Ecn>(pi.ecn & 0x3),
                .segment_size = static_cast<uint16_t>(size > gso_size ? gso_size : 0),
            };
            LOGOS_TRY_VOID(socket_.send_all(std::span(&dg, 1)));
            gso_buffers++;
            packets_sent += gso_size ? (size + gso_size - 1) / gso_size : 1;
            ngtcp2_conn_update_pkt_tx_time(conn_, ts);

            // Between GSO buffers: other fibers run (the watchdog among them).
            fibers::this_fiber::yield();
            ts = now_ns();
        }
    }

    // CONNECTION_CLOSE with last_error_.
    Expected<void> close_connection()
    {
        if (ngtcp2_conn_in_closing_period(conn_) || ngtcp2_conn_in_draining_period(conn_)) {
            return {};
        }
        ngtcp2_path_storage ps;
        ngtcp2_path_storage_zero(&ps);
        ngtcp2_pkt_info pi{};
        ngtcp2_ssize n;
        {
            SslCall call(openssl_allocs, "ngtcp2_conn_write_connection_close");
            n = ngtcp2_conn_write_connection_close(conn_, &ps.path, &pi, tx_.data(), 1500, &last_error_, now_ns());
        }
        if (n <= 0) {
            return {};
        }
        SendDatagram dg{.data = std::span<const uint8_t>(tx_.data(), static_cast<std::size_t>(n)), .peer = &peer_};
        return socket_.send_all(std::span(&dg, 1));
    }

    // ngtcp2_conn_handle_expiry(); false when the connection is over.
    Expected<bool> handle_expiry()
    {
        expiries++;
        int rv;
        {
            SslCall call(openssl_allocs, "ngtcp2_conn_handle_expiry");
            rv = ngtcp2_conn_handle_expiry(conn_, now_ns());
        }
        if (rv == NGTCP2_ERR_IDLE_CLOSE) {
            return false;
        }
        if (rv != 0) {
            ngtcp2_ccerr_set_liberr(&last_error_, rv, nullptr, 0);
            return quic_error(rv, "handle_expiry", "");
        }
        return true;
    }

    std::chrono::steady_clock::time_point expiry() const {
        ngtcp2_tstamp e = ngtcp2_conn_get_expiry(conn_);
        if (e == UINT64_MAX) {
            return std::chrono::steady_clock::now() + 1h;
        }
        return to_time_point(e);
    }

protected:
    // The TLS session: OpenSSL's QUIC TLS API through ngtcp2_crypto_ossl.
    Expected<void> init_tls(const TlsContext& ctx, const char* sni)
    {
        SslCall call(openssl_allocs);
        if (ngtcp2_crypto_ossl_ctx_new(&ossl_, nullptr) != 0) {
            return make_error(ErrorCode::INTERNAL, "ngtcp2_crypto_ossl_ctx_new failed");
        }
        ssl_ = SSL_new(ctx.get());
        if (!ssl_) {
            return make_error(ErrorCode::INTERNAL, "SSL_new: {}", call.errors());
        }
        ngtcp2_crypto_ossl_ctx_set_ssl(ossl_, ssl_);
        int rv = is_server_ ? ngtcp2_crypto_ossl_configure_server_session(ssl_) : ngtcp2_crypto_ossl_configure_client_session(ssl_);
        if (rv != 0) {
            return make_error(ErrorCode::INTERNAL, "ngtcp2_crypto_ossl_configure_session failed: {}", call.errors());
        }
        SSL_set_app_data(ssl_, &conn_ref_);
        if (is_server_) {
            SSL_set_accept_state(ssl_);
        }
        else {
            SSL_set_connect_state(ssl_);
            SSL_set_tlsext_host_name(ssl_, sni);
            SSL_set1_host(ssl_, sni);
        }
        ngtcp2_conn_set_tls_native_handle(conn_, ossl_);
        return {};
    }

    void fill_callbacks(ngtcp2_callbacks& cb)
    {
        cb.recv_crypto_data = ngtcp2_crypto_recv_crypto_data_cb;
        cb.encrypt = ngtcp2_crypto_encrypt_cb;
        cb.decrypt = ngtcp2_crypto_decrypt_cb;
        cb.hp_mask = ngtcp2_crypto_hp_mask_cb;
        cb.update_key = ngtcp2_crypto_update_key_cb;
        cb.delete_crypto_aead_ctx = ngtcp2_crypto_delete_crypto_aead_ctx_cb;
        cb.delete_crypto_cipher_ctx = ngtcp2_crypto_delete_crypto_cipher_ctx_cb;
        cb.get_path_challenge_data = ngtcp2_crypto_get_path_challenge_data_cb;
        cb.version_negotiation = ngtcp2_crypto_version_negotiation_cb;
        cb.rand = [](uint8_t* dest, size_t len, const ngtcp2_rand_ctx*) { rand_bytes(dest, len); };
        cb.get_new_connection_id = [](ngtcp2_conn*, ngtcp2_cid* cid, uint8_t* token, size_t cidlen, void* ud) -> int {
            rand_bytes(cid->data, cidlen);
            cid->datalen = cidlen;
            auto secret = static_secret();
            if (ngtcp2_crypto_generate_stateless_reset_token(token, secret.data(), secret.size(), cid) != 0) {
                return NGTCP2_ERR_CALLBACK_FAILURE;
            }
            static_cast<QuicConnection*>(ud)->on_new_cid(*cid);
            return 0;
        };
        cb.recv_stream_data = [](ngtcp2_conn*, uint32_t flags, int64_t stream_id, uint64_t, const uint8_t* data,
                                 size_t datalen, void* ud, void*) -> int {
            return static_cast<QuicConnection*>(ud)->recv_stream_data(flags, stream_id, data, datalen);
        };
        cb.acked_stream_data_offset = [](ngtcp2_conn*, int64_t stream_id, uint64_t, uint64_t datalen, void* ud, void*) -> int {
            auto* self = static_cast<QuicConnection*>(ud);
            if (self->http_ && nghttp3_conn_add_ack_offset(self->http_, stream_id, datalen) != 0) {
                return NGTCP2_ERR_CALLBACK_FAILURE;
            }
            return 0;
        };
        cb.stream_close = [](ngtcp2_conn*, uint32_t flags, int64_t stream_id, uint64_t app_error_code, void* ud, void*) -> int {
            auto* self = static_cast<QuicConnection*>(ud);
            if (!(flags & NGTCP2_STREAM_CLOSE_FLAG_APP_ERROR_CODE_SET)) {
                app_error_code = NGHTTP3_H3_NO_ERROR;
            }
            if (self->http_) {
                int rv = nghttp3_conn_close_stream(self->http_, stream_id, app_error_code);
                if (rv == NGHTTP3_ERR_STREAM_NOT_FOUND) {
                    if (self->is_server_ && ngtcp2_is_bidi_stream(stream_id)) {
                        ngtcp2_conn_extend_max_streams_bidi(self->conn_, 1);
                    }
                }
                else if (rv != 0) {
                    return NGTCP2_ERR_CALLBACK_FAILURE;
                }
            }
            return 0;
        };
        cb.stream_reset = [](ngtcp2_conn*, int64_t stream_id, uint64_t, uint64_t, void* ud, void*) -> int {
            auto* self = static_cast<QuicConnection*>(ud);
            if (self->http_ && nghttp3_conn_shutdown_stream_read(self->http_, stream_id) != 0) {
                return NGTCP2_ERR_CALLBACK_FAILURE;
            }
            return 0;
        };
        cb.stream_stop_sending = [](ngtcp2_conn*, int64_t stream_id, uint64_t, void* ud, void*) -> int {
            auto* self = static_cast<QuicConnection*>(ud);
            if (self->http_ && nghttp3_conn_shutdown_stream_read(self->http_, stream_id) != 0) {
                return NGTCP2_ERR_CALLBACK_FAILURE;
            }
            return 0;
        };
        cb.extend_max_stream_data = [](ngtcp2_conn*, int64_t stream_id, uint64_t, void* ud, void*) -> int {
            auto* self = static_cast<QuicConnection*>(ud);
            if (self->http_ && nghttp3_conn_unblock_stream(self->http_, stream_id) != 0) {
                return NGTCP2_ERR_CALLBACK_FAILURE;
            }
            return 0;
        };
    }

    virtual void on_new_cid(const ngtcp2_cid&) {}

    // The HTTP/3 connection and its three unidirectional streams.
    int setup_http(const nghttp3_callbacks& callbacks)
    {
        if (http_) {
            return 0;
        }
        nghttp3_settings settings;
        nghttp3_settings_default(&settings);
        settings.qpack_max_dtable_capacity = 4096;
        settings.qpack_blocked_streams = 100;

        int rv = is_server_ ? nghttp3_conn_server_new(&http_, &callbacks, &settings, &nghttp3_mem_, this)
                            : nghttp3_conn_client_new(&http_, &callbacks, &settings, &nghttp3_mem_, this);
        if (rv != 0) {
            return -1;
        }
        if (is_server_) {
            const ngtcp2_transport_params* params = ngtcp2_conn_get_local_transport_params(conn_);
            nghttp3_conn_set_max_client_streams_bidi(http_, params->initial_max_streams_bidi);
        }

        int64_t ctrl, enc, dec;
        if (ngtcp2_conn_open_uni_stream(conn_, &ctrl, nullptr) != 0 ||
            nghttp3_conn_bind_control_stream(http_, ctrl) != 0 ||
            ngtcp2_conn_open_uni_stream(conn_, &enc, nullptr) != 0 ||
            ngtcp2_conn_open_uni_stream(conn_, &dec, nullptr) != 0 ||
            nghttp3_conn_bind_qpack_streams(http_, enc, dec) != 0) {
            return -1;
        }
        return 0;
    }

    // Body bytes the application has taken: the peer may send as many more.
    void consume(int64_t stream_id, std::size_t n)
    {
        ngtcp2_conn_extend_max_stream_offset(conn_, stream_id, n);
        ngtcp2_conn_extend_max_offset(conn_, n);
    }

private:
    int recv_stream_data(uint32_t flags, int64_t stream_id, const uint8_t* data, std::size_t datalen)
    {
        if (!http_) {
            return 0;
        }
        nghttp3_ssize consumed = nghttp3_conn_read_stream2(http_, stream_id, data, datalen,
                                                           flags & NGTCP2_STREAM_DATA_FLAG_FIN, ngtcp2_conn_get_timestamp(conn_));
        if (consumed < 0) {
            ngtcp2_ccerr_set_application_error(&last_error_, nghttp3_err_infer_quic_app_error_code(static_cast<int>(consumed)), nullptr, 0);
            return NGTCP2_ERR_CALLBACK_FAILURE;
        }
        consume(stream_id, static_cast<std::size_t>(consumed));
        return 0;
    }

    static ngtcp2_ssize write_pkt(ngtcp2_conn*, ngtcp2_path* path, ngtcp2_pkt_info* pi, uint8_t* dest,
                                  size_t destlen, ngtcp2_tstamp ts, void* ud)
    {
        auto* self = static_cast<QuicConnection*>(ud);
        std::array<nghttp3_vec, 16> vec;
        while (true)
        {
            int64_t stream_id = -1;
            int fin = 0;
            nghttp3_ssize count = 0;
            if (self->http_ && ngtcp2_conn_get_max_data_left(self->conn_)) {
                count = nghttp3_conn_writev_stream(self->http_, &stream_id, &fin, vec.data(), vec.size());
                if (count < 0) {
                    return NGTCP2_ERR_CALLBACK_FAILURE;
                }
            }

            ngtcp2_ssize written = -1;
            uint32_t flags = NGTCP2_WRITE_STREAM_FLAG_MORE;
            if (fin) {
                flags |= NGTCP2_WRITE_STREAM_FLAG_FIN;
            }
            ngtcp2_ssize n = ngtcp2_conn_writev_stream(self->conn_, path, pi, dest, destlen, &written, flags, stream_id,
                                                       reinterpret_cast<const ngtcp2_vec*>(vec.data()), static_cast<size_t>(count), ts);
            if (n < 0) {
                switch (n) {
                    case NGTCP2_ERR_STREAM_DATA_BLOCKED:
                        nghttp3_conn_block_stream(self->http_, stream_id);
                        continue;
                    case NGTCP2_ERR_STREAM_SHUT_WR:
                        nghttp3_conn_shutdown_stream_write(self->http_, stream_id);
                        continue;
                    case NGTCP2_ERR_WRITE_MORE:
                        if (nghttp3_conn_add_write_offset(self->http_, stream_id, static_cast<uint64_t>(written)) != 0) {
                            return NGTCP2_ERR_CALLBACK_FAILURE;
                        }
                        continue;
                    default:
                        return NGTCP2_ERR_CALLBACK_FAILURE;
                }
            }
            if (written >= 0 && nghttp3_conn_add_write_offset(self->http_, stream_id, static_cast<uint64_t>(written)) != 0) {
                return NGTCP2_ERR_CALLBACK_FAILURE;
            }
            return n;
        }
    }
};


// ---------------------------------------------------------------- server

class H3ServerConnection;

class H3Server {
public:
    UdpSocket& socket;
    const TlsContext& tls;
    std::map<std::string, std::shared_ptr<H3ServerConnection>> by_cid;
    int live{0};
    fibers::condition_variable live_cv;
    fibers::mutex live_mutex;
    std::size_t connections{};

    // Filled from the connections when they end.
    std::string ngtcp2_summary, nghttp3_summary;
    uint64_t ngtcp2_foreign{}, nghttp3_foreign{}, ngtcp2_count{}, nghttp3_count{};
    uint64_t gso_buffers{}, packets_sent{}, packets_received{}, ecn_received{}, expiries{};
    std::size_t requests{};
    std::optional<Error> failure;

    H3Server(UdpSocket& s, const TlsContext& t): socket(s), tls(t) {}

    Expected<void> receive_loop();
};

class H3ServerConnection final: public QuicConnection, public std::enable_shared_from_this<H3ServerConnection> {
public:
    struct Packet {
        std::vector<uint8_t> data;
        SocketAddress from;
        Ecn ecn;
    };

    struct Stream {
        int64_t id;
        std::string method, path;
        std::string body;
        std::string response;
        std::size_t generate{};
        std::size_t offset{};
        bool request_done{false};
        bool closed{false};
    };

private:
    H3Server& server_;
    ngtcp2_cid scid_{};
    std::vector<std::string> cids_;
    std::deque<Packet> inbox_;
    bool kick_{false};
    fibers::mutex mutex_;
    fibers::condition_variable cv_;
    std::map<int64_t, std::shared_ptr<Stream>> streams_;

public:
    std::size_t requests{};

    H3ServerConnection(H3Server& server, const SocketAddress& peer, AllocCounters* ossl):
        QuicConnection(server.socket, peer, true, ossl), server_(server)
    {}

    // Takes the connection's IDs out of the server's map, which holds a
    // reference to the connection under each of them.
    void unregister()
    {
        for (auto& cid: cids_) {
            server_.by_cid.erase(cid);
        }
        cids_.clear();
    }

    Expected<void> init(const ngtcp2_pkt_hd& hd)
    {
        ngtcp2_callbacks cb{};
        fill_callbacks(cb);
        cb.recv_client_initial = ngtcp2_crypto_recv_client_initial_cb;
        cb.recv_tx_key = [](ngtcp2_conn*, ngtcp2_encryption_level level, void* ud) -> int {
            if (level != NGTCP2_ENCRYPTION_LEVEL_1RTT) {
                return 0;
            }
            return static_cast<H3ServerConnection*>(ud)->setup_http(http_callbacks()) == 0 ? 0 : NGTCP2_ERR_CALLBACK_FAILURE;
        };
        cb.extend_max_remote_streams_bidi = [](ngtcp2_conn*, uint64_t max_streams, void* ud) -> int {
            auto* self = static_cast<H3ServerConnection*>(ud);
            if (self->http_) {
                nghttp3_conn_set_max_client_streams_bidi(self->http_, max_streams);
            }
            return 0;
        };

        scid_.datalen = SERVER_CIDLEN;
        rand_bytes(scid_.data, scid_.datalen);

        ngtcp2_settings settings;
        ngtcp2_settings_default(&settings);
        settings.initial_ts = now_ns();

        ngtcp2_transport_params params;
        ngtcp2_transport_params_default(&params);
        params.initial_max_stream_data_bidi_local = 1024 * 1024;
        params.initial_max_stream_data_bidi_remote = 256 * 1024;
        params.initial_max_stream_data_uni = 256 * 1024;
        params.initial_max_data = 4 * 1024 * 1024;
        params.initial_max_streams_bidi = 100;
        params.initial_max_streams_uni = 3;
        params.max_idle_timeout = 30 * NGTCP2_SECONDS;
        params.active_connection_id_limit = 7;
        params.original_dcid = hd.dcid;
        params.original_dcid_present = 1;
        params.stateless_reset_token_present = 1;
        auto secret = static_secret();
        if (ngtcp2_crypto_generate_stateless_reset_token(params.stateless_reset_token, secret.data(), secret.size(), &scid_) != 0) {
            return make_error(ErrorCode::INTERNAL, "stateless reset token");
        }

        ngtcp2_path path = path_to(peer_);
        int rv;
        {
            SslCall call(openssl_allocs, "ngtcp2_conn_server_new");
            rv = ngtcp2_conn_server_new(&conn_, &hd.scid, &scid_, &path, hd.version, &cb, &settings, &params, &ngtcp2_mem_, this);
        }
        if (rv != 0) {
            return quic_error(rv, "conn_server_new", "");
        }
        LOGOS_TRY_VOID(init_tls(server_.tls, nullptr));

        register_cid(cid_key(scid_.data, scid_.datalen));
        register_cid(cid_key(hd.dcid.data, hd.dcid.datalen));
        return {};
    }

    void deliver(Packet&& packet)
    {
        inbox_.push_back(std::move(packet));
        cv_.notify_one();
    }

    void kick()
    {
        kick_ = true;
        cv_.notify_one();
    }

    // The connection fiber.
    Expected<void> run()
    {
        bool closing = false;
        while (!closing)
        {
            std::size_t budget = PACKET_BUDGET;
            while (!inbox_.empty() && !closing) {
                Packet p = std::move(inbox_.front());
                inbox_.pop_front();
                auto read = read_packet(p.data, p.from, p.ecn, closing);
                if (!read) {
                    (void)close_connection();
                    return read;
                }
                if (--budget == 0) {
                    budget = PACKET_BUDGET;
                    fibers::this_fiber::yield();
                }
            }
            if (closing) {
                break;
            }
            LOGOS_TRY_VOID(write_all());

            std::unique_lock<fibers::mutex> lock(mutex_);
            auto deadline = expiry();
            bool woke = cv_.wait_until(lock, deadline, [this]{ return !inbox_.empty() || kick_; });
            kick_ = false;
            lock.unlock();
            if (!woke) {
                LOGOS_TRY(bool alive, handle_expiry());
                if (!alive) {
                    break;
                }
            }
        }
        // The draining period (three PTOs) is skipped: the spike ends here.
        return {};
    }

private:
    void register_cid(std::string key)
    {
        server_.by_cid[key] = shared_from_this();
        cids_.push_back(std::move(key));
    }

    void on_new_cid(const ngtcp2_cid& cid) override {
        register_cid(cid_key(cid.data, cid.datalen));
    }

    static H3ServerConnection* self(void* ud) {return static_cast<H3ServerConnection*>(ud);}

    static const nghttp3_callbacks& http_callbacks()
    {
        static const nghttp3_callbacks callbacks = []{
            nghttp3_callbacks cb{};
            cb.begin_headers = [](nghttp3_conn* h, int64_t stream_id, void* ud, void*) -> int {
                auto stream = std::make_shared<Stream>();
                stream->id = stream_id;
                self(ud)->streams_[stream_id] = stream;
                nghttp3_conn_set_stream_user_data(h, stream_id, stream.get());
                return 0;
            };
            cb.recv_header = [](nghttp3_conn*, int64_t, int32_t, nghttp3_rcbuf* name, nghttp3_rcbuf* value, uint8_t, void*, void* sud) -> int {
                if (!sud) {
                    return 0;
                }
                auto* st = static_cast<Stream*>(sud);
                nghttp3_vec n = nghttp3_rcbuf_get_buf(name);
                nghttp3_vec v = nghttp3_rcbuf_get_buf(value);
                std::string_view nm(reinterpret_cast<const char*>(n.base), n.len);
                std::string val(reinterpret_cast<const char*>(v.base), v.len);
                if (nm == ":method") {
                    st->method = val;
                }
                else if (nm == ":path") {
                    st->path = val;
                }
                return 0;
            };
            cb.recv_data = [](nghttp3_conn*, int64_t stream_id, const uint8_t* data, size_t len, void* ud, void* sud) -> int {
                if (sud) {
                    static_cast<Stream*>(sud)->body.append(reinterpret_cast<const char*>(data), len);
                }
                self(ud)->consume(stream_id, len);
                return 0;
            };
            cb.deferred_consume = [](nghttp3_conn*, int64_t stream_id, size_t consumed, void* ud, void*) -> int {
                self(ud)->consume(stream_id, consumed);
                return 0;
            };
            cb.end_stream = [](nghttp3_conn*, int64_t stream_id, void* ud, void*) -> int {
                self(ud)->start_handler(stream_id);
                return 0;
            };
            cb.stream_close = [](nghttp3_conn*, int64_t stream_id, uint64_t, void* ud, void*) -> int {
                auto* s = self(ud);
                auto it = s->streams_.find(stream_id);
                if (it != s->streams_.end()) {
                    it->second->closed = true;
                    s->streams_.erase(it);
                }
                if (!ngtcp2_conn_is_local_stream(s->conn_, stream_id) && ngtcp2_is_bidi_stream(stream_id)) {
                    ngtcp2_conn_extend_max_streams_bidi(s->conn_, 1);
                }
                return 0;
            };
            cb.rand = rand_bytes;
            return cb;
        }();
        return callbacks;
    }

    // Posted from a callback: it runs after ngtcp2_conn_read_pkt returns.
    void start_handler(int64_t stream_id)
    {
        auto it = streams_.find(stream_id);
        if (it == streams_.end()) {
            return;
        }
        auto stream = it->second;
        stream->request_done = true;
        auto self_ptr = shared_from_this();
        fibers::fiber([self_ptr, stream]{
            self_ptr->handle(*stream);
        }).detach();
    }

    static nghttp3_ssize read_data(nghttp3_conn*, int64_t, nghttp3_vec* vec, size_t, uint32_t* pflags, void*, void* sud)
    {
        auto* st = static_cast<Stream*>(sud);
        if (st->generate) {
            std::size_t n = std::min<std::size_t>(16384, st->generate - st->offset);
            vec[0].base = const_cast<uint8_t*>(pattern_buffer().data() + (st->offset % 256));
            vec[0].len = n;
            st->offset += n;
            if (st->offset == st->generate) {
                *pflags |= NGHTTP3_DATA_FLAG_EOF;
            }
            return 1;
        }
        vec[0].base = reinterpret_cast<uint8_t*>(st->response.data());
        vec[0].len = st->response.size();
        *pflags |= NGHTTP3_DATA_FLAG_EOF;
        return 1;
    }

    void handle(Stream& st)
    {
        if (st.closed || !http_) {
            return;
        }
        if (st.path == "/hello") {
            st.response = "hello over h3";
        }
        else if (st.path == "/echo") {
            st.response = st.body;
        }
        else if (st.path == "/big") {
            st.generate = BIG_RESPONSE;
        }
        else {
            st.response = "not found";
        }

        std::string status = "200", status_name = ":status";
        std::array<nghttp3_nv, 1> nva{make_nv(status_name, status)};
        nghttp3_data_reader dr{read_data};
        if (nghttp3_conn_submit_response(http_, st.id, nva.data(), nva.size(), &dr) == 0) {
            requests++;
        }
        kick();
    }
};

Expected<void> H3Server::receive_loop()
{
    std::vector<std::vector<uint8_t>> storage(16, std::vector<uint8_t>(65536));
    std::vector<RecvDatagram> datagrams(storage.size());
    for (std::size_t c = 0; c < storage.size(); c++) {
        datagrams[c].buffer = storage[c];
    }

    while (true)
    {
        LOGOS_TRY(std::size_t n, socket.receive(datagrams));
        if (n == 0) {
            return {};     // closed
        }
        for (std::size_t c = 0; c < n; c++)
        {
            const RecvDatagram& dg = datagrams[c];
            for_each_segment(dg, [&](std::span<const uint8_t> pkt) {
                ngtcp2_version_cid vc;
                if (ngtcp2_pkt_decode_version_cid(&vc, pkt.data(), pkt.size(), SERVER_CIDLEN) != 0) {
                    return;     // version negotiation is not done in the spike
                }
                auto it = by_cid.find(cid_key(vc.dcid, vc.dcidlen));
                std::shared_ptr<H3ServerConnection> conn;
                if (it != by_cid.end()) {
                    conn = it->second;
                }
                else {
                    ngtcp2_pkt_hd hd;
                    if (ngtcp2_accept(&hd, pkt.data(), pkt.size()) != 0) {
                        return;
                    }
                    static AllocCounters ossl_allocs;    // see QuicConnection::openssl_allocs
                    conn = std::make_shared<H3ServerConnection>(*this, dg.peer, &ossl_allocs);
                    if (auto r = conn->init(hd); !r) {
                        failure = std::move(r.error());
                        return;
                    }
                    connections++;
                    live++;
                    fibers::fiber([this, conn]() mutable {
                        auto r = conn->run();
                        if (!r && !failure) {
                            failure = std::move(r.error());
                        }
                        ngtcp2_summary = conn->ngtcp2_allocs().summary();
                        nghttp3_summary = conn->nghttp3_allocs().summary();
                        ngtcp2_foreign = conn->ngtcp2_allocs().foreign_thread;
                        nghttp3_foreign = conn->nghttp3_allocs().foreign_thread;
                        ngtcp2_count = conn->ngtcp2_allocs().allocs;
                        nghttp3_count = conn->nghttp3_allocs().allocs;
                        gso_buffers += conn->gso_buffers;
                        packets_sent += conn->packets_sent;
                        packets_received += conn->packets_received;
                        ecn_received += conn->ecn_marked_received;
                        expiries += conn->expiries;
                        requests += conn->requests;
                        conn->unregister();
                        conn.reset();
                        if (--live == 0) {
                            live_cv.notify_all();
                        }
                    }).detach();
                }
                conn->deliver(H3ServerConnection::Packet{std::vector<uint8_t>(pkt.begin(), pkt.end()), dg.peer, dg.ecn});
            });
        }
    }
}


// ---------------------------------------------------------------- client

class H3Client final: public QuicConnection {
public:
    struct Request {
        std::string method, path, body;
        int64_t stream_id{-1};
        std::string status;
        std::string response;
        bool done{false};
    };
    std::vector<Request> requests;
    std::size_t completed{};
    bool handshake_done{false};
    std::optional<Error> failure;

    H3Client(UdpSocket& socket, const SocketAddress& server, AllocCounters* ossl):
        QuicConnection(socket, server, false, ossl)
    {}

    Expected<void> init(const TlsContext& tls)
    {
        ngtcp2_callbacks cb{};
        fill_callbacks(cb);
        cb.client_initial = ngtcp2_crypto_client_initial_cb;
        cb.recv_retry = ngtcp2_crypto_recv_retry_cb;
        cb.recv_rx_key = [](ngtcp2_conn*, ngtcp2_encryption_level level, void* ud) -> int {
            if (level != NGTCP2_ENCRYPTION_LEVEL_1RTT) {
                return 0;
            }
            return static_cast<H3Client*>(ud)->setup_http(http_callbacks()) == 0 ? 0 : NGTCP2_ERR_CALLBACK_FAILURE;
        };
        cb.handshake_completed = [](ngtcp2_conn*, void* ud) -> int {
            auto* self = static_cast<H3Client*>(ud);
            self->handshake_done = true;
            return self->submit_requests() ? 0 : NGTCP2_ERR_CALLBACK_FAILURE;
        };

        ngtcp2_cid dcid, scid;
        dcid.datalen = NGTCP2_MIN_INITIAL_DCIDLEN;
        rand_bytes(dcid.data, dcid.datalen);
        scid.datalen = 8;
        rand_bytes(scid.data, scid.datalen);

        ngtcp2_settings settings;
        ngtcp2_settings_default(&settings);
        settings.initial_ts = now_ns();

        ngtcp2_transport_params params;
        ngtcp2_transport_params_default(&params);
        params.initial_max_streams_uni = 3;
        params.initial_max_stream_data_bidi_local = 1024 * 1024;
        params.initial_max_stream_data_uni = 256 * 1024;
        params.initial_max_data = 8 * 1024 * 1024;
        params.max_idle_timeout = 30 * NGTCP2_SECONDS;

        ngtcp2_path path = path_to(peer_);
        int rv;
        {
            SslCall call(openssl_allocs, "ngtcp2_conn_client_new");
            rv = ngtcp2_conn_client_new(&conn_, &dcid, &scid, &path, NGTCP2_PROTO_VER_V1, &cb, &settings, &params, &ngtcp2_mem_, this);
        }
        if (rv != 0) {
            return quic_error(rv, "conn_client_new", "");
        }
        return init_tls(tls, "localhost");
    }

    // The client's fiber: write, then wait for a datagram or the expiry.
    Expected<void> run()
    {
        std::vector<std::vector<uint8_t>> storage(16, std::vector<uint8_t>(65536));
        std::vector<RecvDatagram> datagrams(storage.size());
        for (std::size_t c = 0; c < storage.size(); c++) {
            datagrams[c].buffer = storage[c];
        }

        while (true)
        {
            LOGOS_TRY_VOID(write_all());
            if (completed == requests.size() && handshake_done) {
                ngtcp2_ccerr_set_application_error(&last_error_, NGHTTP3_H3_NO_ERROR, nullptr, 0);
                return close_connection();
            }

            auto deadline = expiry();
            LOGOS_TRY(std::size_t n, socket_.receive(datagrams, deadline));
            if (n == 0) {
                if (std::chrono::steady_clock::now() >= deadline) {
                    LOGOS_TRY(bool alive, handle_expiry());
                    if (!alive) {
                        return make_error(ErrorCode::IO, "the client's connection timed out");
                    }
                }
                continue;
            }
            for (std::size_t c = 0; c < n; c++)
            {
                bool closing = false;
                Expected<void> result;
                for_each_segment(datagrams[c], [&](std::span<const uint8_t> pkt) {
                    if (result && !closing) {
                        result = read_packet(pkt, datagrams[c].peer, datagrams[c].ecn, closing);
                    }
                });
                LOGOS_TRY_VOID(std::move(result));
                if (closing) {
                    return make_error(ErrorCode::IO, "the server closed the connection");
                }
                // A GRO datagram is up to 64 packets.
                fibers::this_fiber::yield();
            }
        }
    }

private:
    static H3Client* self(void* ud) {return static_cast<H3Client*>(ud);}

    static nghttp3_ssize read_body(nghttp3_conn*, int64_t, nghttp3_vec* vec, size_t, uint32_t* pflags, void*, void* sud)
    {
        auto* r = static_cast<Request*>(sud);
        vec[0].base = reinterpret_cast<uint8_t*>(r->body.data());
        vec[0].len = r->body.size();
        *pflags |= NGHTTP3_DATA_FLAG_EOF;
        return 1;
    }

    bool submit_requests()
    {
        std::string m = ":method", p = ":path", s = ":scheme", a = ":authority", https = "https", auth = "localhost";
        for (Request& r: requests)
        {
            if (ngtcp2_conn_open_bidi_stream(conn_, &r.stream_id, nullptr) != 0) {
                return false;
            }
            std::array<nghttp3_nv, 4> nva{make_nv(m, r.method), make_nv(s, https), make_nv(a, auth), make_nv(p, r.path)};
            nghttp3_data_reader dr{read_body};
            if (nghttp3_conn_submit_request(http_, r.stream_id, nva.data(), nva.size(), r.body.empty() ? nullptr : &dr, &r) != 0) {
                return false;
            }
        }
        return true;
    }

    static const nghttp3_callbacks& http_callbacks()
    {
        static const nghttp3_callbacks callbacks = []{
            nghttp3_callbacks cb{};
            cb.recv_header = [](nghttp3_conn*, int64_t, int32_t, nghttp3_rcbuf* name, nghttp3_rcbuf* value, uint8_t, void*, void* sud) -> int {
                if (!sud) {
                    return 0;
                }
                nghttp3_vec n = nghttp3_rcbuf_get_buf(name);
                nghttp3_vec v = nghttp3_rcbuf_get_buf(value);
                if (std::string_view(reinterpret_cast<const char*>(n.base), n.len) == ":status") {
                    static_cast<Request*>(sud)->status.assign(reinterpret_cast<const char*>(v.base), v.len);
                }
                return 0;
            };
            cb.recv_data = [](nghttp3_conn*, int64_t stream_id, const uint8_t* data, size_t len, void* ud, void* sud) -> int {
                if (sud) {
                    static_cast<Request*>(sud)->response.append(reinterpret_cast<const char*>(data), len);
                }
                self(ud)->consume(stream_id, len);
                return 0;
            };
            cb.deferred_consume = [](nghttp3_conn*, int64_t stream_id, size_t consumed, void* ud, void*) -> int {
                self(ud)->consume(stream_id, consumed);
                return 0;
            };
            cb.end_stream = [](nghttp3_conn*, int64_t, void* ud, void* sud) -> int {
                if (sud && !static_cast<Request*>(sud)->done) {
                    static_cast<Request*>(sud)->done = true;
                    self(ud)->completed++;
                }
                return 0;
            };
            cb.rand = rand_bytes;
            return cb;
        }();
        return callbacks;
    }
};


int spike_main()
{
    ShutdownOnScopeExit shutdown;
    set_reactor_thread(std::this_thread::get_id());
    const uint64_t openssl_init_allocs = openssl_allocs().elsewhere.load();

    CertAndKey cert = check_ok(make_self_signed("localhost"), "self-signed certificate");
    TlsContext server_tls = check_ok(TlsContext::server(cert, {"h3"}), "server TLS context");
    TlsContext client_tls = check_ok(TlsContext::client(cert.cert.get(), {"h3"}), "client TLS context");

    UdpSocket server_socket = check_ok(UdpSocket::create(IPAddress(127, 0, 0, 1), 0, {.gro = true, .ecn = true, .receive_buffer = 4 << 20}), "server UDP socket");
    UdpSocket client_socket = check_ok(UdpSocket::create(IPAddress(127, 0, 0, 1), 0, {.gro = true, .ecn = true, .receive_buffer = 4 << 20}), "client UDP socket");
    report(fmt::format("GSO supported: {}, GRO enabled: {}", server_socket.gso_supported(), server_socket.gro_enabled()));

    Watchdog watchdog;
    auto t0 = std::chrono::steady_clock::now();

    H3Server server(server_socket, server_tls);
    fibers::fiber receiver([&]() -> Expected<void> { return server.receive_loop(); });

    static AllocCounters client_ossl;
    auto client = std::make_unique<H3Client>(client_socket, server_socket.local_address(), &client_ossl);
    check_ok(client->init(client_tls), "client connection");
    client->requests = {
        {.method = "GET", .path = "/hello"},
        {.method = "POST", .path = "/echo", .body = make_body(ECHO_BODY, 9)},
        {.method = "GET", .path = "/big"},
    };

    // A 32 MiB string that grows by doubling copies and faults in tens of MiB
    // inside a recv_data callback: milliseconds that would be charged to
    // ngtcp2_conn_read_pkt.
    client->requests[2].response.reserve(BIG_RESPONSE);

    auto ran = client->run();
    auto elapsed = std::chrono::steady_clock::now() - t0;
    check_ok(std::move(ran), "client run");

    // The server's connection ends when the client's CONNECTION_CLOSE comes.
    {
        std::unique_lock<fibers::mutex> lock(server.live_mutex);
        server.live_cv.wait_until(lock, std::chrono::steady_clock::now() + 5s, [&]{ return server.live == 0 && server.connections > 0; });
    }
    check_ok(server_socket.close(), "close the server socket");
    check_ok(receiver.join(), "server receiver");
    watchdog.stop();

    auto& rq = client->requests;
    check(client->completed == rq.size(), fmt::format("all {} requests completed", rq.size()));
    check(rq[0].status == "200" && rq[0].response == "hello over h3", "GET /hello");
    check(rq[1].response == rq[1].body, fmt::format("POST /echo, {} bytes", ECHO_BODY));
    bool big_ok = rq[2].response.size() == BIG_RESPONSE;
    for (std::size_t c = 0; big_ok && c < BIG_RESPONSE; c += 4093) {
        big_ok = static_cast<uint8_t>(rq[2].response[c]) == pattern(c);
    }
    check(big_ok, fmt::format("GET /big, {} bytes", BIG_RESPONSE));
    check(!server.failure, "server connection: " + (server.failure ? to_string(*server.failure) : std::string("no error")));
    check(server.connections == 1 && server.live == 0, "one server connection, ended by the client's close");
    check(server.requests == rq.size(), fmt::format("server handler fibers answered {} requests", server.requests));

    timing_check(watchdog.max_late_on_cpu() < WATCHDOG_LIMIT,
          fmt::format("(a) reactor thread not held over {} ms: {}",
                      std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count(), watchdog.summary()));

    check(server.ngtcp2_count > 0 && server.ngtcp2_foreign == 0, "(b) server ngtcp2 allocations through ngtcp2_mem, on the connection's thread");
    check(server.nghttp3_count > 0 && server.nghttp3_foreign == 0, "(b) server nghttp3 allocations through nghttp3_mem, on the connection's thread");
    check(client->ngtcp2_allocs().foreign_thread == 0 && client->nghttp3_allocs().foreign_thread == 0, "(b) client ngtcp2 and nghttp3 allocations on the connection's thread");
    report("server ngtcp2:  " + server.ngtcp2_summary);
    report("server nghttp3: " + server.nghttp3_summary);
    report("client ngtcp2:  " + client->ngtcp2_allocs().summary());
    report("client nghttp3: " + client->nghttp3_allocs().summary());
    const OpenSslAllocs& ossl = openssl_allocs();
    check(ossl.elsewhere == openssl_init_allocs, fmt::format("(b) OpenSSL allocations: {} on the reactor thread, {} on other threads (initialization in main(): {})",
                                                             ossl.on_reactor_thread.load(), ossl.elsewhere.load() - openssl_init_allocs, openssl_init_allocs));
    report("client OpenSSL (charged during ngtcp2 calls): " + client_ossl.summary());

    report(fmt::format("server: {} packets in {} GSO buffers, {} received ({} with ECN), {} expiries",
                       server.packets_sent, server.gso_buffers, server.packets_received, server.ecn_received, server.expiries));
    report(fmt::format("client: {} packets in {} GSO buffers, {} received ({} with ECN), {} expiries",
                       client->packets_sent, client->gso_buffers, client->packets_received, client->ecn_marked_received, client->expiries));
    auto ss = server_socket.stats();
    auto cs = client_socket.stats();
    report(fmt::format("server socket: {} datagrams in {} sendmmsg calls; client socket: {} datagrams in {} recvmmsg calls",
                       ss.datagrams_sent, ss.send_calls, cs.datagrams_received, cs.receive_calls));
    check(server.packets_sent > server.gso_buffers, "the server sent GSO buffers of several packets");
    report("longest calls: " + longest_calls());
    report(fmt::format("total: {} ms for {} bytes of responses",
                       std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count(), BIG_RESPONSE + ECHO_BODY));

    client.reset();
    std::printf("%s\n", failures() == 0 ? "PASSED" : "FAILED");
    return failures() == 0 ? 0 : 1;
}

}

int main(int argc, char** argv)
{
    if (!install_openssl_alloc_hooks()) {
        std::printf("FAIL CRYPTO_set_mem_functions was refused\n");
        return 1;
    }
    OPENSSL_init_ssl(OPENSSL_INIT_LOAD_CONFIG, nullptr);
    if (ngtcp2_crypto_ossl_init() != 0) {
        std::printf("FAIL ngtcp2_crypto_ossl_init\n");
        return 1;
    }

    return Application::run(argc, argv, [] {
        return spike_main();
    });
}
