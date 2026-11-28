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

// HRPC directly over QUIC (docs/hrpc-quic.md), library HRPCQuicLib over
// QuicLib. One session per QUIC connection, ALPN "hrpc/1": a control stream
// each way (SESSION_START), a bidirectional stream per call (the call ID is
// the stream ID), a unidirectional stream per channel with a 16-byte
// preamble, the channel's window the stream's credit.
//
//   // client
//   QuicClientOptions options;
//   options.port = port;
//   options.quic.tls = client_context;          // ALPN hrpc/1, TLS 1.3
//   LOGOS_TRY(auto session, open_quic_session(options, endpoints));
//   fibers::fiber loop([&] { return session->handle_messages(); });
//
//   // server, a port of its own, on one reactor CPU
//   QuicServerConfig config;
//   config.quic.tls = server_context;           // ALPN hrpc/1
//   LOGOS_TRY(auto server, make_quic_server(config, endpoints));
//   LOGOS_TRY_VOID(server->listen());
//   LOGOS_TRY(auto session, server->new_session());
//
//   // or on an HTTP server's UDP port (Decision 6): the port's entry goes
//   // into Http3Config::applications, and each CPU's server listens on it
//   auto port = QuicSharedPort::make(options);
//   http_config.http3.applications.push_back(port->application());
//   LOGOS_TRY(auto server, make_quic_server(config, endpoints, port));

#include <memoria/reactor/hrpc/hrpc.hpp>

#include <memoria/quic/application.hpp>
#include <memoria/quic/client.hpp>
#include <memoria/quic/endpoint.hpp>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string_view>
#include <vector>

namespace memoria::reactor::hrpc {

using namespace memoria::hrpc;

// The ALPN token: the version of the stream mapping, not of the messages
// (docs/hrpc-quic.md, "Security").
inline constexpr std::string_view HRPC_QUIC_ALPN = "hrpc/1";

// The application error codes of HRPC over QUIC (docs/hrpc-quic.md,
// "Cancellation and error codes"), on streams and on the connection.
enum class QuicCode: uint64_t {
    NO_ERROR                = 0x00,
    INTERNAL_ERROR          = 0x01,
    PROTOCOL_ERROR          = 0x02,
    VERSION_ERROR           = 0x03,
    CANCELLED               = 0x04,
    CHANNEL_CLOSED          = 0x05,
    STREAM_CREATION_ERROR   = 0x06,
    REFUSED                 = 0x07,
    EXCESSIVE_LOAD          = 0x08,
    MESSAGE_TOO_LARGE       = 0x09,
};

// "HRPC_CANCELLED"; "unknown error code" for another.
std::string_view quic_code_name(uint64_t code) noexcept;

// What a session over QUIC allows the peer, on either side (docs/hrpc-quic.md,
// "Connection credit and a starvation it could cause").
struct QuicSessionOptions {
    // A channel stream's window (initial_max_stream_data_uni), which is the
    // channel's flow-control window; also the buffer size in SESSION_START.
    uint64_t channel_window_bytes{64 * 1024};
    // Unidirectional streams the peer may have open, its control stream
    // included (MAX_STREAMS uni).
    uint64_t max_channel_streams{32};
    // A call stream's window, each way.
    uint64_t call_window_bytes{64 * 1024};
    // Calls the peer may have open (MAX_STREAMS bidi): credit for another
    // comes back when a call stream has closed and its handler returned.
    uint64_t max_concurrent_calls{100};
    // The connection's window; 0: max_channel_streams * channel_window_bytes
    // plus 1 MiB for the calls.
    uint64_t connection_window_bytes{0};
    // Streams held before they can be delivered (a channel before its call,
    // anything before the peer's SESSION_START, a preamble not yet read);
    // past the count or `header_timeout` a stream is stopped with
    // HRPC_STREAM_CREATION_ERROR.
    uint32_t held_streams{64};
    // Also the time a peer's call stream has to bring its whole CALL; past
    // it the stream is stopped and reset with HRPC_CANCELLED.
    std::chrono::milliseconds header_timeout{10'000};
    // The channels a peer's call may declare each way; a call that declares
    // more is answered with HrpcErrors::LIMIT and not run. A channel stream
    // for a channel the call did not declare is HRPC_STREAM_CREATION_ERROR.
    uint32_t max_channels_per_call{16};
    // The largest message, header included (at most MESSAGE_SIZE_LIMIT); a
    // larger size field is HRPC_MESSAGE_TOO_LARGE before anything is
    // allocated. A message's buffer starts at most at its stream's window
    // (and 4 KiB) and grows with the bytes that arrive.
    uint64_t max_message_bytes{64 * 1024 * 1024};
    // The sizes of messages that have begun and that the session has not
    // taken yet, over all streams; 0: the connection window plus 1 MiB. A
    // message larger than its window gets credit ahead of consumption only
    // within this budget; one whose size would pass it waits, at most a
    // window of it received, until others are taken (one message is always
    // let in).
    uint64_t partial_message_bytes{0};
    // A message that has begun and gets no byte for this long while the
    // peer has credit to send: its stream is stopped with HRPC_CANCELLED
    // (a channel then fails, a call is not run). 0: off.
    std::chrono::milliseconds message_timeout{10'000};
    // A stream with bytes to send that neither go out nor are acknowledged
    // for this long (the peer's window stays shut) is reset with
    // HRPC_CANCELLED: a call fails, a channel closes. 0: off.
    std::chrono::milliseconds write_timeout{30'000};
    // A writer waits while this much of a stream is not acknowledged.
    std::size_t stream_output_bytes{1024 * 1024};
    // After this side closed the session, how long it waits for its data to
    // be acknowledged before the CONNECTION_CLOSE.
    std::chrono::milliseconds linger{2'000};
    // Messages of this many bytes or more go out of their own buffer; smaller
    // ones are copied into the stream's.
    std::size_t owned_write_bytes{16 * 1024};
    // How long this side may delay an ACK (the max_ack_delay transport
    // parameter). 0: an ACK goes with the next packet this side writes,
    // which is the packet of a response or of the next call; with ngtcp2's
    // default (25 ms, at most an eighth of the RTT) an ACK that is not yet
    // due stays out of the data packet and follows in one of its own.
    std::chrono::microseconds max_ack_delay{0};

    uint64_t connection_window() const noexcept {
        return connection_window_bytes ? connection_window_bytes
                                       : max_channel_streams * channel_window_bytes + 1024 * 1024;
    }

    uint64_t partial_budget() const noexcept {
        return partial_message_bytes ? partial_message_bytes : connection_window() + 1024 * 1024;
    }
};

// The ALPN entry's half without the factory: the token, the transport
// parameters, the codes and the auto-tuning ceilings that hold the windows.
quic::QuicApplicationInfo quic_application_info(const QuicSessionOptions& options);


// What a session's transport has counted (tests, diagnostics).
struct QuicSessionStats {
    // The most bytes one channel stream had received and not consumed.
    uint64_t max_unread_channel_bytes{};
    // Streams held at once, most; held streams stopped (limit, timeout).
    uint64_t max_held_streams{};
    uint64_t held_stopped{};
    // Channel streams stopped because their call had completed.
    uint64_t late_channels_stopped{};
    // Writers that waited for stream credit, and for stream IDs.
    uint64_t credit_waits{};
    uint64_t stream_id_waits{};
    // Streams opened by this side and by the peer.
    uint64_t local_streams{};
    uint64_t remote_streams{};
    // The most bytes at once in the partial-message budget (the sizes of
    // messages begun and not yet taken by the session), and the messages
    // that waited for it.
    uint64_t max_partial_bytes{};
    uint64_t budget_waits{};
    // The most bytes at once in the buffers of messages not yet complete.
    uint64_t max_allocated_bytes{};
    // Streams stopped for a CALL that did not complete within the header
    // timeout, and for a message that stopped coming (message_timeout).
    uint64_t slow_calls_stopped{};
    uint64_t slow_messages_stopped{};
    // Streams reset because the peer took nothing for write_timeout.
    uint64_t write_timeouts{};
    // The peer's calls refused while this side drains.
    uint64_t refused_calls{};
    // The handshake resumed a TLS session (SSL_session_reused()); a
    // client's: it offered a ticket, Retry packets it took, it sent a
    // NEW_TOKEN token.
    bool tls_resumed{};
    bool ticket_offered{};
    uint64_t retries{};
    bool token_sent{};
};

// The stats of a session over QUIC; nullopt for another transport.
std::optional<QuicSessionStats> quic_session_stats(const PoolSharedPtr<st::Session>& session);


// The UDP port of an HTTP server shared with HTTP/3 (Decision 6). Its
// application() goes into Http3Config::applications; each CPU's HRPC server
// made with make_quic_server(..., port) takes the connections of its CPU.
// A connection on a CPU without one is refused (no_application_protocol).
class QuicSharedPort {
public:
    virtual ~QuicSharedPort() noexcept = default;
    virtual quic::QuicApplicationEntry application() = 0;

    // `options` on every CPU; make it before the HTTP server, on any CPU.
    static std::shared_ptr<QuicSharedPort> make(const QuicSessionOptions& options = {});
};

struct QuicServerConfig {
    // A port of its own: the endpoint (address, port, TLS with ALPN hrpc/1,
    // the QUIC limits). Not used on a shared port.
    quic::QuicConfig quic;
    QuicSessionOptions session;
    // The port's secret, 32 bytes or more (quic::QuicRouter::make()): its
    // connection IDs, Retry and NEW_TOKEN tokens and TLS session tickets
    // are keyed from it, so a server restarted with it, or another process
    // with it, takes the tokens and tickets this one gave. Empty: random.
    std::string secret;
};

class QuicServer: public st::Server {
public:
    // The UDP port after listen(); 0 on a shared port.
    virtual uint16_t port() const = 0;
    // The endpoint's counters; empty on a shared port.
    virtual quic::QuicStats stats() const = 0;
    // Refuses new sessions and drains the open ones (SESSION_DRAIN on the
    // control stream; calls that arrive later are reset with HRPC_REFUSED;
    // a session closes with HRPC_NO_ERROR when its calls have ended); after
    // `drain` closes the rest, then waits at most the session's linger for
    // the connections to end. new_session() returns ErrorCode::CLOSED from
    // then on.
    [[nodiscard]] Expected<void> stop(std::chrono::milliseconds drain = std::chrono::milliseconds(5'000)) override = 0;
};

// An HRPC server on the calling reactor CPU: a QUIC endpoint of its own on
// config.quic's port, or, with `shared`, the sessions of this CPU's
// connections on a shared port (config.quic is not used; config.session
// must be the port's).
[[nodiscard]] Expected<PoolSharedPtr<QuicServer>> make_quic_server(
    QuicServerConfig config,
    const PoolSharedPtr<st::EndpointRepository>& endpoints,
    std::shared_ptr<QuicSharedPort> shared = nullptr
);


struct QuicClientOptions {
    reactor::IPAddress address{127, 0, 0, 1};
    uint16_t port{0};
    // tls: a client context that offers ALPN hrpc/1 (TLS 1.3); server_name,
    // the timeouts. Without keep_alive the connection PINGs after half its
    // idle timeout, so that an idle session keeps it. With `resumption` a
    // new session resumes TLS with a ticket of an earlier one and skips a
    // Retry with its NEW_TOKEN token (docs/hrpc-quic.md, step 12).
    quic::QuicClientConfig quic;
    QuicSessionOptions session;
};

// Connects and returns the session after the handshake; the caller runs
// its handle_messages(). ErrorCode::TLS, CLOSED or IO as
// QuicClientConnection::wait_connected() says.
[[nodiscard]] Expected<PoolSharedPtr<st::Session>> open_quic_session(
    QuicClientOptions options,
    const PoolSharedPtr<st::EndpointRepository>& endpoints
);

}
