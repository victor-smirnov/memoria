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

// The client side of the QUIC layer (docs/hrpc-quic.md, "Refactor"): one QUIC
// connection over its own UDP sockets, with one application (HTTP/3's
// Http3Client, a test protocol, HRPC later). A reader fiber per socket (the
// socket into ngtcp2) and a writer fiber (ngtcp2 into the socket, and its
// timers) run while it is connected. It belongs to the reactor thread that
// made it.

#include <memoria/quic/application.hpp>
#include <memoria/quic/connection.hpp>
#include <memoria/quic/faults.hpp>
#include <memoria/quic/resumption.hpp>
#include <memoria/quic/tls.hpp>

#include <memoria/reactor/socket.hpp>
#include <memoria/reactor/udp_socket.hpp>

#include <memoria/fibers/condition_variable.hpp>
#include <memoria/fibers/fiber.hpp>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace memoria::quic {

struct QuicClientConfig {
    // In messages: "HTTP/3 to quic 127.0.0.1:443: ...".
    std::string protocol{"QUIC"};
    // A client context whose ALPN offers the application's token.
    std::shared_ptr<TlsContext> tls;
    // Sent as SNI and verified against the certificate; default: the address.
    std::string server_name;
    // ngtcp2's window auto-tuning stops at these (the application's
    // transport parameters are the initial windows).
    uint64_t max_stream_window{1024 * 1024};
    uint64_t max_connection_window{16 * 1024 * 1024};
    std::chrono::milliseconds idle_timeout{30'000};
    std::chrono::milliseconds handshake_timeout{10'000};
    // The QUIC version of the first Initial: 1 (RFC 9000) or 0x6b3343cf (v2,
    // RFC 9369).
    uint32_t version{1};
    // A PING after this much quiet (0: none).
    std::chrono::milliseconds keep_alive{0};
    bool gro{true};
    bool gso{true};
    // Yield after this many bytes read or written without waiting (0: never).
    std::size_t yield_after_bytes{256 * 1024};
    // wait_connected() waits for the handshake to be confirmed (the server's
    // HANDSHAKE_DONE), not only completed on this side. A client with a
    // certificate learns then whether the server took it: a TLS 1.3 client
    // completes before the server has checked its certificate. One round
    // trip more before the first stream.
    bool wait_confirmed{false};
    // Tests: the datagrams of the connection pass this (faults.hpp).
    std::shared_ptr<FaultInjector> faults;
    // Resumption (docs/hrpc-quic.md, step 12): the connection resumes TLS
    // with a ticket of this store for its server and sends the server's
    // NEW_TOKEN token in its first Initial, and puts the tickets and the
    // token this server sends into it. nullptr: none are used or kept.
    std::shared_ptr<QuicResumptionStore> resumption;
    // The local address of the sockets; none: any of the address family.
    std::optional<reactor::IPAddress> bind_address;
};

struct QuicClientStats {
    uint64_t packets_sent{};
    uint64_t packets_received{};
    uint64_t bytes_sent{};          // UDP payload
    uint64_t bytes_received{};      // UDP payload, dropped ones included
    uint64_t dropped{};             // set_drop_incoming()
    uint64_t retries{};             // Retry packets taken
    uint64_t version_negotiations{};
    uint64_t migrations{};
    // Resumption: a ticket was offered and the server took it (TLS
    // resumed, SSL_session_reused()); a NEW_TOKEN token went in the first
    // Initial; what the server sent for the next connection.
    bool ticket_offered{};
    bool resumed{};
    bool token_sent{};
    uint64_t tickets_received{};
    uint64_t tokens_received{};
};

class QuicClientConnection final: public QuicConnection {
    QuicClientConfig config_;
    QuicApplicationInfo own_info_;
    reactor::IPAddress bind_address_;
    reactor::SocketAddress remote_;
    // A UDP socket with its reader fiber. The last is the current one; after
    // a migration the older ones stay open for a while, so that what the
    // server still sends to them (PATH_CHALLENGE, packets in flight) arrives.
    struct Endpoint {
        std::unique_ptr<reactor::UdpSocket> socket;
        reactor::SocketAddress local;
        fibers::fiber reader;
    };
    static constexpr std::size_t KEEP_ENDPOINTS = 3;
    std::vector<std::unique_ptr<Endpoint>> endpoints_;

    fibers::condition_variable state_cv_;      // the handshake, stream credit, the end
    fibers::fiber writer_;
    bool ended_{false};
    std::string close_reason_;
    uint64_t close_code_{0};
    bool close_app_{false};
    bool reset_received_{false};
    bool idle_{false};
    bool confirmed_{false};
    uint8_t tls_alert_{0};
    std::optional<Error> failure_;
    bool drop_incoming_{false};
    QuicClientStats stats_;
    std::unique_ptr<FaultLine> faults_;
    fibers::fiber path_fiber_;          // a path change the injector asked for
    bool path_changing_{false};
    // Resumption: the store's key of this server, the hook OpenSSL gives
    // the server's tickets to.
    std::string resumption_key_;
    TlsSessionHook session_hook_{};

    QuicClientConnection(QuicClientConfig config, QuicApplicationInfo info, QuicApplication& app);

public:
    ~QuicClientConnection() noexcept override;

    // Makes the connection and starts its fibers; the handshake runs (a
    // Retry is followed). `app` must outlive the connection. Then
    // wait_connected().
    [[nodiscard]] static Expected<std::unique_ptr<QuicClientConnection>> start(
        const reactor::IPAddress& address, uint16_t port, QuicClientConfig config, QuicApplicationInfo info,
        QuicApplication& app);

    // Waits until the handshake completed and the application started.
    // ErrorCode::TLS when TLS fails (or the server selected another ALPN),
    // ErrorCode::CLOSED when the server refuses or closes, ErrorCode::IO when
    // the handshake takes too long or the server offers other versions.
    [[nodiscard]] Expected<void> wait_connected();

    // QuicConnection
    bool is_server() const noexcept override {return false;}
    bool is_open() const noexcept override {return !ended_;}
    // CONNECTION_CLOSE with `code`, then the connection ends.
    void close(uint64_t code, std::string_view reason) noexcept override;

    // CONNECTION_CLOSE with the application's no-error code (unless an error
    // was set), then the sockets close and the fibers end.
    void shutdown() noexcept;

    // The connection ended: the server closed it, it timed out, a stateless
    // reset came, or it failed.
    bool ended() const noexcept {return ended_;}
    bool wait_ended(std::chrono::milliseconds timeout);
    // Why it ended ("" while open); the error code of the CONNECTION_CLOSE
    // the server sent (application or transport), if one came.
    const std::string& close_reason() const noexcept {return close_reason_;}
    uint64_t close_error_code() const noexcept {return close_code_;}
    bool closed_by_application() const noexcept {return close_app_;}
    bool stateless_reset() const noexcept {return reset_received_;}
    bool idle_closed() const noexcept {return idle_;}
    // The TLS alert of the server's CONNECTION_CLOSE when it refused the
    // handshake (CRYPTO_ERROR 0x100 + alert: certificate_required 116,
    // unknown_ca 48, certificate_expired 45); 0 otherwise.
    uint8_t tls_alert() const noexcept {return tls_alert_;}
    // The server confirmed the handshake (HANDSHAKE_DONE).
    bool handshake_confirmed() const noexcept {return confirmed_;}
    // The handshake resumed a TLS session (no certificate was sent or
    // verified).
    bool resumed() const noexcept {return stats_.resumed;}

    // For the application: waits for the handshake, stream credit
    // (extend_max_local_streams) and the end on this; notified after every
    // batch of packets read.
    fibers::mutex& mutex() noexcept {return mutex_;}
    fibers::condition_variable& state_cv() noexcept {return state_cv_;}

    // A new UDP socket on a new port, mid-connection. With `nat_rebinding`
    // the client keeps its connection ID (as a NAT that changed the port
    // does); otherwise it moves to a new one (an active migration,
    // RFC 9000, 9.2), waiting up to a second for a spare one.
    [[nodiscard]] Expected<void> migrate(bool nat_rebinding);

    // Tests: drop every datagram that arrives (as a lossy path would).
    void set_drop_incoming(bool drop) noexcept {drop_incoming_ = drop;}

    uint16_t local_port() const noexcept {return endpoints_.back()->local.port();}
    const QuicClientStats& stats() const noexcept {return stats_;}

private:
    Expected<void> init(const reactor::IPAddress& address, uint16_t port);
    Expected<void> init_tls(const std::string& name);
    static void on_session(void* arg, SSL_SESSION* session) noexcept;
    void end(std::string reason) noexcept;
    void send_close() noexcept;
    void read_packet(std::span<const uint8_t> data, const reactor::SocketAddress& local,
                     const reactor::SocketAddress& from, reactor::Ecn ecn) noexcept;
    Expected<void> write_all();
    Expected<void> send_datagrams(Endpoint& ep, const reactor::SendDatagram& dg);
    void deliver_fault(FaultDirection direction, std::span<const uint8_t> data, const reactor::SocketAddress& local,
                       const reactor::SocketAddress& peer, reactor::Ecn ecn);
    void change_path(FaultAction action);
    void reader_loop(Endpoint& ep);
    void writer_loop();
    reactor::UdpSocketOptions socket_options() const;
    Endpoint& current() noexcept {return *endpoints_.back();}
    Endpoint& endpoint_of(const ngtcp2_addr& addr) noexcept;
    Expected<void> add_endpoint();
    void start_reader(Endpoint& ep);
    void join() noexcept;

    static const ngtcp2_callbacks& callbacks() noexcept;
    static QuicClientConnection& client(void* ud) noexcept {
        return static_cast<QuicClientConnection&>(self(ud));
    }
};

}
