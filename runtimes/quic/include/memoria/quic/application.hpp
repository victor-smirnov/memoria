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

// An application on a QUIC connection, and the registry an endpoint chooses
// applications from by ALPN (docs/hrpc-quic.md, "Refactor"). HTTP/3 is one
// ("h3", HttpLib), HRPC another ("hrpc/1").
//
// The QUIC layer owns the connection: packets in and out, the handshake, the
// connection IDs, the timers, the closing and draining periods, the limits.
// The application owns the streams. It sees ngtcp2's stream callbacks as
// they come (in the fiber that reads a packet, without a switch), gives the
// write loop the next stream data, and drives its streams through ngtcp2
// itself (QuicConnection::conn()). No call into an application may switch
// fibers but cancel_all() and wait_handlers(), which run in the connection's
// fiber at its end.

#include <memoria/quic/common.hpp>

#include <memoria/core/error.hpp>

#include <ngtcp2/ngtcp2.h>

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace memoria::quic {

class QuicConnection;

// The transport parameters an application sends (RFC 9000, 18.2): what the
// peer may open and send. Applied over ngtcp2's defaults; the rest
// (idle timeout, connection IDs, the original and Retry IDs) is the
// endpoint's.
struct QuicTransportParams {
    uint64_t max_streams_bidi{0};               // initial_max_streams_bidi
    uint64_t max_streams_uni{0};                // initial_max_streams_uni
    uint64_t max_stream_data_bidi_local{0};     // a stream this side opened
    uint64_t max_stream_data_bidi_remote{0};    // a stream the peer opened
    uint64_t max_stream_data_uni{0};
    uint64_t max_data{0};                       // the connection
    // How long this side may delay an ACK (ngtcp2_duration, nanoseconds).
    // ngtcp2 delays one by at most an eighth of the smoothed RTT under this,
    // and puts an ACK into a packet of data only once its delay has passed;
    // 0 makes every ACK go out with the next packet this side writes.
    ngtcp2_duration max_ack_delay{NGTCP2_DEFAULT_MAX_ACK_DELAY};

    void apply(ngtcp2_transport_params& params) const noexcept
    {
        params.initial_max_streams_bidi = max_streams_bidi;
        params.initial_max_streams_uni = max_streams_uni;
        params.initial_max_stream_data_bidi_local = max_stream_data_bidi_local;
        params.initial_max_stream_data_bidi_remote = max_stream_data_bidi_remote;
        params.initial_max_stream_data_uni = max_stream_data_uni;
        params.initial_max_data = max_data;
        params.max_ack_delay = max_ack_delay;
    }
};

// What an endpoint or a client knows of an application before it has one.
struct QuicApplicationInfo {
    // The ALPN token; the endpoint's TLS context must offer it.
    std::string alpn;
    QuicTransportParams params;
    // The application's codes for an orderly close, and for a peer past a
    // budget of the QUIC layer (PINGs, streams reset); they close the
    // connection with CONNECTION_CLOSE of the application type.
    uint64_t no_error_code{0};
    uint64_t excessive_load_code{0};
    // The names of its codes, for messages; nullptr: none.
    ErrorNames error_names{};
    // Bounds on ngtcp2's window auto-tuning for this application (0: none
    // of its own). ngtcp2 grows a window only while it is below the ceiling
    // (ngtcp2_settings::max_stream_window, max_window), and the ceilings are
    // fixed when a connection is made, before its ALPN is known. So an
    // endpoint takes the smallest ceiling of its configuration and its
    // applications, and a client the smaller of its configuration's and its
    // application's: an application whose windows must hold (HRPC's channel
    // windows, docs/hrpc-quic.md, "Channel flow control on stream credit")
    // sets them to its windows, and the other applications of its port keep
    // their initial windows, which their ceilings never exceeded.
    uint64_t max_stream_window{0};
    uint64_t max_connection_window{0};
    // The connection's writer yields once after it was woken, before it
    // writes (QuicConnection::settle_before_write()): the fibers the packets
    // just read woke run first, so that their stream data and the pending
    // ACK share a packet. HRPC sets it (a call costs one packet each way);
    // HTTP/3 does not (on one CPU with 64 connections `http_bench` lost
    // about a fifth of its requests per second with it; docs/hrpc-quic.md,
    // step 11).
    bool settle_writes{false};
};

// The ceiling of auto-tuning under a configured one and an application's
// (0: none of its own).
inline uint64_t window_ceiling(uint64_t configured, uint64_t application) noexcept
{
    if (application == 0) {
        return configured;
    }
    return configured < application ? configured : application;
}

// One application on one connection. A server makes it when TLS selects its
// ALPN, inside the handshake; a client brings its own.
class QuicApplication {
public:
    using Clock = std::chrono::steady_clock;

    virtual ~QuicApplication() noexcept = default;

    // The 1-RTT keys are there (the server's send key, the client's receive
    // key): open the control streams. 0, or -1 with the error set
    // (QuicConnection::set_app_error()).
    virtual int start() noexcept = 0;
    // The handshake completed (after start()).
    virtual void handshake_completed() noexcept {}

    // ngtcp2's callbacks. 0, or -1 to fail the connection (with the error
    // set, or ngtcp2's CALLBACK_FAILURE as the reason).
    virtual int recv_stream_data(uint32_t /*flags*/, int64_t /*stream_id*/, std::span<const uint8_t> /*data*/) noexcept {return 0;}
    virtual int acked_stream_data(int64_t /*stream_id*/, uint64_t /*bytes*/) noexcept {return 0;}
    // The peer opened a stream.
    virtual int stream_open(int64_t /*stream_id*/) noexcept {return 0;}
    // `app_error_code` is set (flags & NGTCP2_STREAM_CLOSE_FLAG_APP_ERROR_CODE_SET) when the stream was reset.
    virtual int stream_close(uint32_t /*flags*/, int64_t /*stream_id*/, uint64_t /*app_error_code*/) noexcept {return 0;}
    // RESET_STREAM from the peer.
    virtual int stream_reset(int64_t /*stream_id*/, uint64_t /*final_size*/, uint64_t /*app_error_code*/) noexcept {return 0;}
    // This side stopped reading (ngtcp2 1.16 has no callback for the peer's
    // STOP_SENDING; stream_shut_wr() is where it shows).
    virtual int stream_stop_sending(int64_t /*stream_id*/, uint64_t /*app_error_code*/) noexcept {return 0;}
    virtual int extend_max_stream_data(int64_t /*stream_id*/, uint64_t /*max_data*/) noexcept {return 0;}
    virtual int extend_max_remote_streams(bool /*bidi*/, uint64_t /*max_streams*/) noexcept {return 0;}
    virtual int extend_max_local_streams(bool /*bidi*/, uint64_t /*max_streams*/) noexcept {return 0;}

    // The write loop. next_data(): the next stream data to put into a
    // packet, at most `veccnt` pieces of stream `stream_id` (and `fin`);
    // returns the count, 0 with stream_id -1 for nothing, or -1 with the
    // error set. Called only while the connection has credit
    // (ngtcp2_conn_get_max_data_left()). data_written(): ngtcp2 took `bytes`
    // of what next_data() gave. stream_blocked(): the stream has no credit.
    // stream_shut_wr(): the stream's sending side is gone (the peer's
    // STOP_SENDING, or this side's reset).
    virtual ngtcp2_ssize next_data(int64_t& stream_id, bool& fin, ngtcp2_vec* vec, std::size_t veccnt) noexcept = 0;
    virtual int data_written(int64_t stream_id, uint64_t bytes) noexcept = 0;
    virtual int stream_blocked(int64_t stream_id) noexcept = 0;
    virtual int stream_shut_wr(int64_t stream_id) noexcept = 0;

    // No stream open and no handler running: a server counts the peer's
    // PINGs against its budget only then.
    virtual bool idle() const noexcept {return true;}

    // The server's timer: deadlines of streams.
    virtual void check_deadlines(Clock::time_point /*now*/) noexcept {}

    // A server's graceful stop. drain(): begin it (HTTP/3: GOAWAY). Until
    // drained() the connection stays open, its fiber calling on_deadline()
    // when deadline() passes; then it closes with no_error_code.
    virtual void drain() noexcept {}
    virtual bool drained() const noexcept {return true;}
    virtual Clock::time_point deadline() const noexcept {return Clock::time_point::max();}
    virtual void on_deadline(Clock::time_point /*now*/) noexcept {}

    // The connection is closing or gone: every stream and waiter learns it,
    // with `reason`. Does not switch; may run more than once.
    virtual void cancel_all(std::string_view /*reason*/) noexcept {}
    // In the connection's fiber at its end: waits until the application's
    // fibers (handlers) have returned.
    virtual void wait_handlers() {}
};

// Makes the application of a connection whose ALPN selected it. Runs on the
// connection's CPU inside the TLS handshake: it must not switch fibers.
// nullptr refuses the protocol.
using QuicApplicationFactory = std::function<std::unique_ptr<QuicApplication>(QuicConnection&)>;

struct QuicApplicationEntry {
    QuicApplicationInfo info;
    QuicApplicationFactory make;
};

// The applications of an endpoint, by ALPN. The first one added is the
// endpoint's default: a connection starts with its transport parameters, and
// its codes close a connection whose ALPN is not chosen yet.
class QuicRegistry {
    std::vector<QuicApplicationEntry> entries_;
public:
    // ErrorCode::INVALID_ARGUMENT for an empty or duplicate token, or no factory.
    [[nodiscard]] Expected<void> add(QuicApplicationEntry entry);

    const QuicApplicationEntry* find(std::string_view alpn) const noexcept
    {
        for (auto& e: entries_) {
            if (e.info.alpn == alpn) {
                return &e;
            }
        }
        return nullptr;
    }

    const QuicApplicationEntry* first() const noexcept {return entries_.empty() ? nullptr : &entries_.front();}
    bool empty() const noexcept {return entries_.empty();}
    const std::vector<QuicApplicationEntry>& entries() const noexcept {return entries_;}
};

}
