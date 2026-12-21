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

// The server side of the QUIC layer (docs/http-design.md, "HTTP/3";
// docs/hrpc-quic.md, "Refactor"): the UDP endpoint of one CPU, and one QUIC
// connection with the application its ALPN chose.

#include <memoria/quic/application.hpp>
#include <memoria/quic/connection.hpp>
#include <memoria/quic/faults.hpp>
#include <memoria/quic/router.hpp>
#include <memoria/quic/tls.hpp>

#include <memoria/reactor/socket.hpp>
#include <memoria/reactor/udp_socket.hpp>

#include <memoria/fibers/condition_variable.hpp>
#include <memoria/fibers/fiber.hpp>
#include <memoria/fibers/mutex.hpp>

#include <chrono>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

namespace memoria::quic {

// What a QUIC endpoint is, apart from its applications.
struct QuicConfig {
    // In messages: "HTTP/3 with quic 127.0.0.1:41234: ...".
    std::string protocol{"QUIC"};
    reactor::IPAddress address{127, 0, 0, 1};
    uint16_t port{0};                   // 0: a free port
    bool reuse_port{false};             // SO_REUSEPORT (an endpoint per CPU on one port)
    // A server context for QUIC (TLS 1.3) whose ALPN offers every
    // application's token.
    std::shared_ptr<TlsContext> tls;

    // QUIC's max_idle_timeout (0: none), and the time a handshake may take
    // (0: ngtcp2's default).
    std::chrono::milliseconds idle_timeout{60'000};
    std::chrono::milliseconds handshake_timeout{10'000};

    // Address validation by Retry (RFC 9000, 8.1.2): never, for every new
    // connection, or once `retry_above_handshakes` handshakes run on one CPU.
    enum class Retry: uint8_t {NEVER, UNDER_LOAD, ALWAYS};
    Retry retry{Retry::UNDER_LOAD};
    uint32_t retry_above_handshakes{64};
    // After a handshake the server sends a NEW_TOKEN token (RFC 9000,
    // 8.1.3) that validates the client's address (not its port) for this
    // long: a client that returns with it gets no Retry. A token that
    // fails (expired, another address, forged) counts as none. 0, or retry
    // NEVER: none is sent.
    std::chrono::milliseconds new_token_lifetime{std::chrono::hours(1)};
    // QUIC connections on one CPU; a new one past this is refused
    // (CONNECTION_CLOSE with CONNECTION_REFUSED, no state kept).
    uint32_t max_connections{4096};

    // Against floods, token buckets: `burst` at once, `rate` per second; a
    // connection over one is closed with its application's
    // excessive_load_code. Streams the peer abandoned (counted by the
    // application, take_reset()); PINGs of an idle connection; ngtcp2's
    // "glitches" (frames that are allowed but useless); stateless resets one
    // CPU sends.
    uint32_t reset_burst{1000};
    uint32_t reset_rate{33};
    uint32_t ping_burst{1000};
    uint32_t ping_rate{100};
    uint32_t glitch_burst{1000};
    uint32_t glitch_rate{33};
    uint32_t stateless_reset_burst{100};
    uint32_t stateless_reset_rate{100};

    // ngtcp2's window auto-tuning stops at these. They are fixed when a
    // connection is made, before its ALPN is known, so they are the
    // endpoint's: equal to an application's windows they hold them. The
    // endpoint lowers them to its applications' ceilings
    // (QuicApplicationInfo::max_stream_window).
    uint64_t max_stream_window{256 * 1024};
    uint64_t max_connection_window{1024 * 1024};

    // UDP segmentation offloads and the socket's buffers.
    bool gso{true};
    bool gro{true};
    int receive_buffer{4 << 20};
    int send_buffer{4 << 20};

    // Cooperative scheduling: the receiver yields after 64 packets, a
    // connection's fiber after this many bytes written, without waiting (0:
    // never).
    std::size_t yield_after_bytes{64 * 1024};
    // The stack of a connection's fiber (0: the reactor's default).
    std::size_t fiber_stack_bytes{0};

    // Tests: every datagram the endpoint sends and receives passes this
    // (faults.hpp; path changes are a client's and do nothing here).
    std::shared_ptr<FaultInjector> faults;
};

// Counters of one endpoint (one CPU).
struct QuicStats {
    uint64_t connections{};         // QUIC connections taken (handshakes begun)
    uint64_t live_connections{};
    uint64_t tls_failures{};        // handshakes that failed
    uint64_t io_errors{};
    uint64_t timeouts{};            // handshakes that took too long
    uint64_t budget_yields{};       // yields by the fairness budgets
    uint64_t resets_received{};     // streams the peer abandoned (take_reset())
    uint64_t error_closes{};        // CONNECTION_CLOSE with an error code (protocol errors, floods)
    uint64_t idle_closes{};         // ended by QUIC's idle timeout
    uint64_t retries{};             // Retry packets sent
    uint64_t invalid_tokens{};      // Initials with a token that failed (Retry or NEW_TOKEN)
    uint64_t new_tokens_sent{};     // NEW_TOKEN frames
    uint64_t new_tokens_taken{};    // Initials whose NEW_TOKEN token validated the address
    uint64_t resumed_handshakes{};  // handshakes that resumed a TLS session
    uint64_t refused{};             // Initials refused (max_connections, stopping)
    uint64_t version_negotiations{};
    uint64_t stateless_resets{};
    uint64_t forwarded{};           // packets sent on to the CPU that owns their connection
    uint64_t forwarded_in{};        // packets other CPUs sent on to this one
    uint64_t dropped{};             // packets for nothing (undecodable, unknown, late)
    uint64_t migrations{};          // a connection's client moved to another address
    uint64_t packets_received{};
    uint64_t packets_sent{};
    uint64_t gso_buffers{};         // buffers of one or more packets, one send each
    uint64_t unknown_alpn{};        // handshakes refused for their ALPN
    // Peaks: a connection's counted memory (ngtcp2's and its application's
    // library's), handshakes at once.
    uint64_t max_session_bytes{};
    uint64_t max_handshakes{};

    QuicStats& operator+=(const QuicStats& other) noexcept;
};

// What an endpoint needs of its owner (an HTTP Server, a QuicServer).
class QuicHost {
public:
    virtual ~QuicHost() noexcept = default;
    // Failures that are not the peer's: I/O errors, failed handshakes.
    virtual void report(const Error& error) = 0;
    // A connection ended (the owner may wait for that in its stop()).
    virtual void connection_ended() noexcept = 0;
};

class QuicServerConnection;

// The UDP socket of one CPU and what arrives on it: a receiver fiber reads
// batches and hands each packet to its connection by the destination
// connection ID. A packet for a connection of another CPU is forwarded
// there as a reactor message; an Initial for no connection may make one;
// what is left gets a Version Negotiation, a Retry, a stateless
// CONNECTION_CLOSE or a stateless reset. The applications of the registry
// share the port; the ALPN chooses.
class QuicEndpoint {
    using Clock = std::chrono::steady_clock;

    QuicHost& host_;
    QuicConfig config_;
    QuicRegistry registry_;
    std::shared_ptr<QuicRouter> router_;
    std::unique_ptr<CidCipher> cipher_;
    reactor::UdpSocket socket_;
    reactor::SocketAddress local_;
    int cpu_;
    QuicStats stats_;

    std::unordered_map<CidKey, QuicServerConnection*, CidKeyHash> by_cid_;
    QuicServerConnection* first_{};     // live connections, an intrusive list
    uint32_t connections_{0};
    uint32_t handshakes_{0};
    bool accepting_{true};
    bool closed_{false};

    fibers::fiber receiver_;
    // Fibers running forwarded packets; close() waits for them.
    uint32_t forwarded_running_{0};
    fibers::mutex mutex_;
    fibers::condition_variable forwarded_done_;

    TokenBucket resets_;
    std::unique_ptr<FaultLine> faults_;

    QuicEndpoint(QuicHost& host, QuicConfig config, QuicRegistry registry, std::shared_ptr<QuicRouter> router,
                 std::unique_ptr<CidCipher> cipher, reactor::UdpSocket socket);
public:
    ~QuicEndpoint() noexcept;
    QuicEndpoint(const QuicEndpoint&) = delete;
    QuicEndpoint& operator=(const QuicEndpoint&) = delete;

    // A UDP socket on config.address and config.port, and the receiver
    // fiber, on the calling CPU. ErrorCode::INVALID_ARGUMENT for a registry
    // without applications, a token the TLS context does not offer, a client
    // context, a router without a slot for this CPU (or another endpoint in
    // it); ErrorCode::IO if the port can't be bound.
    [[nodiscard]] static Expected<std::unique_ptr<QuicEndpoint>> start(QuicHost& host, QuicConfig config, QuicRegistry registry,
                                                                       std::shared_ptr<QuicRouter> router);

    uint16_t port() const noexcept {return local_.port();}
    const QuicStats& stats() const noexcept {return stats_;}
    uint32_t live_connections() const noexcept {return connections_;}

    // stop() began: new connections are refused.
    void stop_accepting() noexcept {accepting_ = false;}
    // The owner's timer: the applications' deadlines. Does not switch.
    void check_deadlines(Clock::time_point now) noexcept;
    // Every connection begins its graceful end; or closes at once. Neither
    // switches.
    void drain_connections() noexcept;
    void abort_connections() noexcept;
    // After the connections ended: closes the socket and waits for the
    // receiver and the forwarded packets.
    void close() noexcept;

    // For connections.
    QuicHost& host() noexcept {return host_;}
    QuicStats& mutable_stats() noexcept {return stats_;}
    const QuicConfig& config() const noexcept {return config_;}
    const QuicRegistry& registry() const noexcept {return registry_;}
    reactor::UdpSocket& socket() noexcept {return socket_;}
    const reactor::SocketAddress& local() const noexcept {return local_;}
    const QuicRouter& router() const noexcept {return *router_;}
    int cpu() const noexcept {return cpu_;}

    // A connection ID of this CPU and its stateless reset token.
    bool new_cid(ngtcp2_cid& cid, uint8_t* reset_token) noexcept;
    bool reset_token(const ngtcp2_cid& cid, uint8_t* token) noexcept;
    void add_cid(const CidKey& key, QuicServerConnection* connection);
    void remove_cid(const CidKey& key) noexcept;
    void handshake_done() noexcept;
    void connection_ended(QuicServerConnection* connection, bool handshake_pending) noexcept;

    // Sends one datagram, or a GSO buffer of several.
    Expected<void> send(std::span<const uint8_t> data, const reactor::SocketAddress& peer, reactor::Ecn ecn,
                        std::size_t segment_size);

    // A packet another CPU's socket received for a connection of this CPU
    // (on this CPU, in a fiber of the reactor message).
    void receive_forwarded(std::span<const uint8_t> data, const reactor::SocketAddress& peer, reactor::Ecn ecn);

private:
    void receive_loop();
    void on_packet(std::span<const uint8_t> data, const reactor::SocketAddress& peer, reactor::Ecn ecn, bool forwarded);
    void on_unknown(std::span<const uint8_t> data, const reactor::SocketAddress& peer, reactor::Ecn ecn,
                    const ngtcp2_version_cid& vc);
    void forward(int cpu, std::span<const uint8_t> data, const reactor::SocketAddress& peer, reactor::Ecn ecn);
    void send_version_negotiation(const ngtcp2_version_cid& vc, const reactor::SocketAddress& peer);
    void send_retry(const ngtcp2_pkt_hd& hd, const reactor::SocketAddress& peer, std::size_t max_size);
    void send_stateless_close(const ngtcp2_pkt_hd& hd, const reactor::SocketAddress& peer, uint64_t code);
    void send_stateless_reset(std::size_t size, const uint8_t* dcid, std::size_t dcid_size,
                              const reactor::SocketAddress& peer);
    void link(QuicServerConnection* c) noexcept;
    void unlink(QuicServerConnection* c) noexcept;
};


// One QUIC connection of a server. The endpoint's receiver hands it packets
// (on_packet(), which calls ngtcp2_conn_read_pkt); its own fiber writes what
// ngtcp2 and the application have, in GSO buffers, and waits on a condition
// variable with ngtcp2's expiry as the deadline. The TLS handshake selects
// the application by ALPN from the endpoint's registry; before that the
// connection has none.
class QuicServerConnection final: public QuicConnection {
    enum class State: uint8_t {
        OPEN,
        CLOSING,        // our CONNECTION_CLOSE went out; answer packets with it (RFC 9000, 10.2.1)
        DRAINING,       // the client's CONNECTION_CLOSE came; send nothing (10.2.2)
        ENDED,          // drop everything (idle timeout, a dropped connection)
    };

    QuicEndpoint& ep_;
    const QuicConfig& config_;
    QuicServerConnection* prev_{};
    QuicServerConnection* next_{};

    std::unique_ptr<QuicApplication> owned_app_;
    const QuicApplicationEntry* entry_{};
    TlsAlpnSelector selector_{};

    reactor::SocketAddress peer_;
    std::vector<CidKey> cids_;          // registered with the endpoint
    std::vector<uint8_t> close_packet_;
    uint32_t close_received_{0};        // packets in the closing period
    uint32_t close_next_{1};            // answer the packet with this number
    bool close_to_send_{false};

    State state_{State::OPEN};
    bool aborted_{false};
    bool draining_{false};              // stop(): the application's drain, then the close
    bool wants_retry_{false};

    Clock::time_point close_deadline_{Clock::time_point::max()};

    TokenBucket resets_;
    TokenBucket pings_;
    uint64_t pings_seen_{0};

    friend class QuicEndpoint;

public:
    QuicServerConnection(QuicEndpoint& endpoint, const reactor::SocketAddress& peer);
    ~QuicServerConnection() noexcept override;

    // The ngtcp2 connection for a client's first Initial: `odcid` is the
    // DCID of its first Initial before a Retry (nullptr without one), and
    // `token_type` the kind of token it sent with this one.
    [[nodiscard]] Expected<void> init(const ngtcp2_pkt_hd& hd, const ngtcp2_cid* odcid, ngtcp2_token_type token_type);

    // A packet from the client (the endpoint's receiver, or a forwarded
    // packet's fiber); no switch.
    void on_packet(std::span<const uint8_t> data, const reactor::SocketAddress& from, reactor::Ecn ecn) noexcept;
    // ngtcp2 asked for a Retry on the first packet.
    bool wants_retry() const noexcept {return wants_retry_;}
    bool ended() const noexcept {return state_ == State::ENDED;}

    // The connection's fiber: writes, timers, the closing and draining
    // periods; returns when the connection is over and its application's
    // handlers ended.
    void run();

    // The endpoint's (from its owner's timer and stop()); no switch.
    void check_deadlines(Clock::time_point now) noexcept;
    void drain() noexcept;
    void abort() noexcept;

    // QuicConnection
    bool is_server() const noexcept override {return true;}
    bool is_open() const noexcept override {return state_ == State::OPEN && !aborted_;}
    void close(uint64_t code, std::string_view reason) noexcept override;

    // For the application.
    QuicEndpoint& endpoint() noexcept {return ep_;}
    const reactor::SocketAddress& peer() const noexcept {return peer_;}
    // The connection is OPEN (it may be aborted: aborted()).
    bool state_open() const noexcept {return state_ == State::OPEN;}
    bool aborted() const noexcept {return aborted_;}
    // stop() began (the application's drain() ran).
    bool draining() const noexcept {return draining_;}
    // The peer abandoned a stream: counted against QuicConfig::reset_*;
    // false when the budget is spent (the application closes the
    // connection, with its excessive_load_code).
    bool take_reset() noexcept;
    // The peak of the connection's counted memory, into the endpoint's stats.
    void note_memory() noexcept;

private:
    void start_closing() noexcept;
    void start_draining() noexcept;
    Expected<void> send_close_packet();
    Expected<void> write_all();
    void after_read() noexcept;
    void cancel_all(std::string_view reason) noexcept;
    // After the handshake: a NEW_TOKEN token for the client's next
    // connection (QuicConfig::new_token_lifetime).
    void send_new_token() noexcept;

    static bool select_alpn(void* arg, std::string_view protocol) noexcept;
    static const ngtcp2_callbacks& callbacks() noexcept;
    static QuicServerConnection& server(void* ud) noexcept {
        return static_cast<QuicServerConnection&>(self(ud));
    }
};

}
