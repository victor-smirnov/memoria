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

// HRPC over QUIC (docs/hrpc-quic.md, "Stream mapping", "The HRPC side").
//
// One object, the Core, is a session's transport: the QuicApplication of its
// connection forwards ngtcp2's callbacks to it, and the session's
// MessageProvider reads and writes through it. The Core outlives the
// connection (the application detaches it when the connection goes), so a
// session that lives longer sees a closed transport, not a dangling one.
//
// Receiving. ngtcp2 hands each stream's bytes in order; the Core cuts them
// into messages (a stream's preamble first, for a unidirectional one), checks
// each against its stream, and queues it, or holds it while it may not be
// delivered yet (before the peer's SESSION_START; a channel before its
// call). read_message() takes the queue in order. A FIN, a reset or a stop
// becomes a message or an event for the session (TransportEvents) in its
// place in the queue. Credit: the bytes of a call or control stream come
// back when read_message() hands their message over, a channel's when the
// session consumed() it; a message larger than its stream's window has its
// bytes credited as they arrive, and the debt is paid by the next credits.
//
// Sending. write_message() maps the message by its type to a stream
// (opening it if needed, waiting for stream IDs), appends it and waits while
// the stream has more unsent than its credit allows, so a pushing fiber
// stops at the peer's window. The connection's writer asks next_data() for
// the next stream in turn; bytes stay until they are acknowledged.
//
// Limits (docs/hrpc-quic.md, "Limits and attack surface"). A message's size
// field is checked against max_message_bytes before anything is allocated,
// and its buffer starts at most at the stream's window and grows with the
// bytes. Credit ahead of consumption (a message larger than its window)
// comes only within the partial-message budget. The timer (check_deadlines)
// stops a CALL that does not complete within the header timeout, a message
// that stops coming while the peer may send, and resets a stream the peer
// takes nothing of for the write timeout. A channel stream for a channel
// its call did not declare is a connection error once the session has
// declared the call's channels.
//
// No call into the Core from ngtcp2 switches fibers; errors found there
// close the connection through the callback's failure with the
// application's code set.

#include <memoria/reactor/hrpc/quic.hpp>
#include <memoria/reactor/hrpc/session.hpp>

#include <memoria/quic/server.hpp>

#include <memoria/reactor/reactor.hpp>

#include <memoria/fibers/condition_variable.hpp>
#include <memoria/fibers/fiber.hpp>
#include <memoria/fibers/mutex.hpp>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <deque>
#include <optional>
#include <set>
#include <unordered_map>
#include <unordered_set>

namespace memoria::reactor::hrpc {

namespace {

using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

constexpr std::size_t PREAMBLE_SIZE = 16;
constexpr uint8_t STREAM_CONTROL = 0;
constexpr uint8_t STREAM_CHANNEL = 1;
// Small messages are copied into chunks of this size.
constexpr std::size_t CHUNK_BYTES = 16 * 1024;
// A message's first buffer is at most its stream's window and this much:
// a message of a window's data and its header gets one allocation.
constexpr std::size_t FIRST_BUFFER_SLACK = 4 * 1024;

constexpr uint64_t code(QuicCode c) noexcept {
    return static_cast<uint64_t>(c);
}

// The reasons of the CONNECTION_CLOSEs this side sends: literals, they must
// live until the close is written.
constexpr std::string_view REASON_PROTOCOL = "HRPC protocol error";
constexpr std::string_view REASON_STREAM = "HRPC stream creation error";
constexpr std::string_view REASON_TOO_LARGE = "HRPC message too large";
constexpr std::string_view REASON_INTERNAL = "HRPC internal error";
constexpr std::string_view REASON_VERSION = "HRPC protocol version refused";
constexpr std::string_view REASON_LOAD = "HRPC excessive load";

std::string_view reason_of(QuicCode c) noexcept
{
    switch (c) {
        case QuicCode::STREAM_CREATION_ERROR: return REASON_STREAM;
        case QuicCode::MESSAGE_TOO_LARGE: return REASON_TOO_LARGE;
        case QuicCode::INTERNAL_ERROR: return REASON_INTERNAL;
        case QuicCode::VERSION_ERROR: return REASON_VERSION;
        case QuicCode::EXCESSIVE_LOAD: return REASON_LOAD;
        case QuicCode::NO_ERROR: return "";
        default: return REASON_PROTOCOL;
    }
}

bool is_bidi(int64_t id) noexcept {return (id & 0x2) == 0;}
bool client_initiated(int64_t id) noexcept {return (id & 0x1) == 0;}

struct ChannelKey {
    CallID call_id;
    ChannelCode code;
    bool operator==(const ChannelKey&) const noexcept = default;
};

struct ChannelKeyHash {
    std::size_t operator()(const ChannelKey& k) const noexcept {
        return std::hash<uint64_t>()(k.call_id * 65537 + k.code);
    }
};

RawMessagePtr header_only(MessageType type, CallID call_id, ChannelCode channel = 0)
{
    auto buffer = allocate_system_zeroed<uint8_t>(MessageHeader::basic_size());
    MessageHeader* header = new (buffer.get()) MessageHeader();
    header->set_message_size(MessageHeader::basic_size());
    header->set_message_type(type);
    header->set_call_id(call_id);
    header->set_channel_code(channel);
    return buffer;
}

void store_preamble(uint8_t* out, uint8_t type, ChannelCode channel, CallID call_id)
{
    std::memset(out, 0, PREAMBLE_SIZE);
    out[0] = type;
    wire::store_le<uint16_t>(out + 2, channel);
    wire::store_le<uint64_t>(out + 8, call_id);
}


// What a stream sends, in pieces that ngtcp2 points into until they are
// acknowledged: a message's own buffer, or a chunk of copied small ones.
struct Piece {
    std::optional<st::MessageBuffer> owner;
    std::unique_ptr<uint8_t[]> chunk;
    std::size_t capacity{0};
    const uint8_t* data{};
    std::size_t len{0};
};

struct SendStream {
    enum class Kind: uint8_t {CONTROL, CALL, CHANNEL};

    int64_t id{-1};
    Kind kind{Kind::CHANNEL};
    CallID call_id{};
    ChannelCode code{};
    std::deque<Piece> pieces;
    uint64_t front{0};          // offset of pieces.front()
    uint64_t sent{0};
    uint64_t end{0};
    uint64_t acked{0};
    bool fin{false};
    bool fin_sent{false};
    bool blocked{false};
    bool queued{false};
    // Reset by this side, or stopped by the peer (its bytes are dropped).
    bool shut{false};
    bool reset_here{false};
    bool stop_reported{false};
    // The write timeout: when bytes last went out or were acknowledged, or
    // when the stream had something to send again after it had none.
    Clock::time_point progress_at{};

    bool pending() const noexcept {return !shut && (sent < end || (fin && !fin_sent));}

    void append_copy(const uint8_t* data, std::size_t size)
    {
        if (size == 0) {
            return;
        }
        if (!pieces.empty())
        {
            Piece& tail = pieces.back();
            if (tail.chunk && tail.capacity - tail.len >= size) {
                std::memcpy(tail.chunk.get() + tail.len, data, size);
                tail.len += size;
                end += size;
                return;
            }
        }
        Piece p;
        p.capacity = std::max(CHUNK_BYTES, size);
        p.chunk = std::make_unique<uint8_t[]>(p.capacity);
        std::memcpy(p.chunk.get(), data, size);
        p.data = p.chunk.get();
        p.len = size;
        end += size;
        pieces.push_back(std::move(p));
    }

    void append_owned(st::MessageBuffer&& buffer, std::size_t size)
    {
        Piece p;
        p.data = buffer.data();
        p.len = size;
        p.owner.emplace(std::move(buffer));
        end += size;
        pieces.push_back(std::move(p));
    }

    std::size_t unsent(ngtcp2_vec* vec, std::size_t n) const noexcept
    {
        std::size_t count = 0;
        uint64_t offset = front;
        for (const Piece& p: pieces)
        {
            if (count == n) {
                break;
            }
            uint64_t p_end = offset + p.len;
            if (p_end > sent) {
                uint64_t skip = sent > offset ? sent - offset : 0;
                vec[count].base = const_cast<uint8_t*>(p.data) + skip;
                vec[count].len = static_cast<std::size_t>(p.len - skip);
                count++;
            }
            offset = p_end;
        }
        return count;
    }

    void ack(uint64_t bytes) noexcept
    {
        acked += bytes;
        // A chunk being filled stays until it is full and acknowledged.
        while (!pieces.empty() && front + pieces.front().len <= acked &&
               !(pieces.size() == 1 && pieces.front().chunk && pieces.front().len < pieces.front().capacity))
        {
            front += pieces.front().len;
            pieces.pop_front();
        }
    }

    void drop() noexcept
    {
        pieces.clear();
        front = end;
        sent = end;
    }
};

// What arrives on a stream the peer sends on.
struct RecvStream {
    enum class Kind: uint8_t {UNKNOWN, CONTROL, CALL, RETURN, CHANNEL};

    struct Item {
        enum class What: uint8_t {MESSAGE, CALL_FAILED, CHANNEL_FAILED};
        What what{What::MESSAGE};
        RawMessagePtr message{nullptr, ::free};
        int64_t stream{-1};
        // Credited when the message is handed over (call and control streams).
        uint64_t credit{0};
        // Its bytes in the partial-message budget, given back when it is
        // handed over.
        uint64_t budget{0};
        CallID call_id{};
        ChannelCode code{};
        ChannelSide side{};
        ErrorCode error{ErrorCode::CLOSED};
        std::string text;
    };

    int64_t id{-1};
    Kind kind{Kind::UNKNOWN};
    CallID call_id{};
    ChannelCode code{};
    // The peer opened the call of this channel (it is the call's output
    // channel); otherwise it is the context's output channel of our call.
    bool remote_call{false};

    uint8_t head[MessageHeader::basic_size()]{};
    std::size_t head_fill{0};
    RawMessagePtr message{nullptr, ::free};
    std::size_t message_size{0};
    std::size_t message_fill{0};
    // The buffer's size: the message's when it is in the partial budget,
    // at most the stream's window while it waits for the budget.
    std::size_t message_capacity{0};
    bool admitted{false};
    bool waiting_budget{false};
    // When the stream was opened by the peer, when its last byte came.
    Clock::time_point opened{};
    Clock::time_point last_byte{};
    // Bytes of the current message credited as they came (it is larger
    // than the window), and credit given ahead of consumption.
    bool precredit{false};
    uint64_t precredited{0};
    uint64_t debt{0};

    uint64_t delivered{0};      // bytes ngtcp2 gave
    uint64_t credited{0};       // bytes given back as credit
    uint64_t messages{0};
    bool fin{false};
    bool dead{false};           // reset, stopped or failed: nothing more is read
    bool settled{false};        // its credit is back: nothing more is credited
    bool closed{false};         // ngtcp2 closed it while it was held

    // Held: not deliverable yet. The items wait here.
    bool held{false};
    Clock::time_point since{};
    std::deque<Item> waiting;

    bool preamble_done() const noexcept {return kind != Kind::UNKNOWN;}
};

// A call this side made, or the peer's.
struct CallRecord {
    bool local{false};
    bool delivered{false};      // the peer's CALL is queued for the session
    bool cancel_queued{false};
    bool response{false};       // our call: the RETURN came
    bool handler_done{false};   // the peer's call: the RETURN was written
    bool stream_closed{false};
    bool cancelled{false};      // our call: cancelled here
    bool refused{false};        // the peer's call: refused (this side drains)
    // The peer's call: its side of the call stream is complete (FIN or
    // reset); its credit came back with the RETURN, before the stream
    // closed; a cancel on the control stream came before its CALL.
    bool peer_fin{false};
    bool credit_back{false};
    bool cancel_early{false};
    // The channel streams the peer may open for the call (the session's
    // declare_channels()); -1 until it is known.
    int32_t peer_channels{-1};
    std::vector<ChannelCode> send_channels;
};


class Core;
struct ServerSlot;

PoolSharedPtr<st::Session> make_server_session(const std::shared_ptr<Core>& core, ServerSlot& slot);

// The QuicApplication of one connection: forwards to the Core.
class App final: public quic::QuicApplication {
    std::shared_ptr<Core> core_;
public:
    explicit App(std::shared_ptr<Core> core) noexcept: core_(std::move(core)) {}
    ~App() noexcept override;

    int start() noexcept override;
    void handshake_completed() noexcept override;
    int recv_stream_data(uint32_t flags, int64_t stream_id, std::span<const uint8_t> data) noexcept override;
    int acked_stream_data(int64_t stream_id, uint64_t bytes) noexcept override;
    int stream_open(int64_t stream_id) noexcept override;
    int stream_close(uint32_t flags, int64_t stream_id, uint64_t app_error_code) noexcept override;
    int stream_reset(int64_t stream_id, uint64_t final_size, uint64_t app_error_code) noexcept override;
    int extend_max_stream_data(int64_t stream_id, uint64_t max_data) noexcept override;
    int extend_max_local_streams(bool bidi, uint64_t max_streams) noexcept override;
    ngtcp2_ssize next_data(int64_t& stream_id, bool& fin, ngtcp2_vec* vec, std::size_t veccnt) noexcept override;
    int data_written(int64_t stream_id, uint64_t bytes) noexcept override;
    int stream_blocked(int64_t stream_id) noexcept override;
    int stream_shut_wr(int64_t stream_id) noexcept override;
    bool idle() const noexcept override;
    void check_deadlines(Clock::time_point now) noexcept override;
    bool drained() const noexcept override;
    void cancel_all(std::string_view reason) noexcept override;
};


// The server's side of one CPU: where new sessions wait for new_session().
struct ServerSlot {
    PoolSharedPtr<st::EndpointRepository> endpoints;
    QuicSessionOptions options;
    std::deque<PoolSharedPtr<st::Session>> queue;
    fibers::mutex mutex;
    fibers::condition_variable changed;
    bool stopping{false};
    // The transports and the sessions it made, for stop().
    std::vector<std::weak_ptr<Core>> cores;
    std::vector<pool::WeakPtr<st::Session>> sessions;
};


class Core: public std::enable_shared_from_this<Core> {
public:
    QuicSessionOptions options_;
    bool server_;
    quic::QuicConnection* conn_{};
    std::string peer_;
    // The peer's verified certificate, after the handshake.
    std::optional<st::PeerIdentity> identity_;
    // The server's TLS refused this client's handshake (its alert).
    uint8_t tls_alert_{0};
    // The server's: where the session goes after the handshake.
    ServerSlot* slot_{};

    std::unordered_map<int64_t, SendStream> send_;
    std::unordered_map<int64_t, RecvStream> recv_;
    std::unordered_map<CallID, CallRecord> calls_;
    std::unordered_map<ChannelKey, int64_t, ChannelKeyHash> send_channels_;
    std::unordered_map<ChannelKey, int64_t, ChannelKeyHash> recv_channels_;
    // Channels this side closed before their stream came: stopped on arrival.
    std::unordered_set<ChannelKey, ChannelKeyHash> stopped_channels_;
    std::deque<int64_t> write_queue_;
    std::set<int64_t> held_;
    std::deque<RecvStream::Item> ready_;

    int64_t control_out_{-1};
    int64_t control_in_{-1};
    bool peer_started_{false};
    // The largest ID of a peer's call stream seen, and the IDs below it
    // whose streams have not arrived yet (their first packet was lost or is
    // late; at most the call credit of them): a channel of such a call is
    // early, not late.
    int64_t max_remote_call_{-1};
    std::unordered_set<int64_t> missing_remote_calls_;
    // Call credit (docs/hrpc-quic.md, step 11). The calls the peer may have
    // opened in all (MAX_STREAMS bidi as this side gave it); credit given
    // back and not yet in a packet, which goes out with the next stream data
    // (the RETURN that returned it); calls whose credit came back with their
    // RETURN and whose streams have not closed (at most max_concurrent_calls,
    // so ngtcp2 keeps at most twice the credit of the peer's call streams).
    uint64_t remote_calls_granted_{0};
    uint64_t pending_call_credit_{0};
    uint64_t early_credited_{0};
    // Cancels on the control stream for calls whose streams have not come.
    std::unordered_set<int64_t> early_cancels_;

    st::TransportEvents* events_{};
    fibers::mutex mutex_;
    fibers::condition_variable changed_;

    bool closed_{false};            // the session closed this side
    bool ended_{false};             // the connection is gone or closing
    bool orderly_{false};           // ... by the peer's HRPC_NO_ERROR
    std::string end_reason_;
    std::optional<Error> failure_;  // this side found the peer at fault
    bool end_reported_{false};      // read() returned the end or the failure
    QuicSessionStats stats_;

    // The partial-message budget (QuicSessionOptions::partial_message_bytes):
    // the bytes allocated for messages the session has not taken, and the
    // streams whose message waits for it, in order.
    uint64_t partial_bytes_{0};
    std::deque<int64_t> budget_queue_;
    // The buffers of messages that have begun and are not complete.
    uint64_t allocated_bytes_{0};
    // Connection credit as this side gave it: bytes ngtcp2 delivered and the
    // extensions made, to tell whether the peer may send (message timeout).
    uint64_t conn_delivered_{0};
    uint64_t conn_extended_{0};
    // This side's CONNECTION_CLOSE code when the session closes
    // (set_close_reason()); the peer's, when it closed the connection.
    QuicCode close_code_{QuicCode::NO_ERROR};
    std::optional<uint64_t> peer_code_;
    // The server made a session of the connection.
    bool session_made_{false};

    Core(QuicSessionOptions options, bool server):
        options_(options), server_(server), remote_calls_granted_(options.max_concurrent_calls)
    {}

    // MEMORIA_HRPC_QUIC_LOG set: what the transport does, to stderr.
    template <typename... Args>
    void trace(fmt::format_string<Args...> format, Args&&... args)
    {
        static const bool on = std::getenv("MEMORIA_HRPC_QUIC_LOG") != nullptr;
        if (on) {
            std::fprintf(stderr, "hrpc-quic %s: %s\n", server_ ? "server" : "client",
                         fmt::format(format, std::forward<Args>(args)...).c_str());
        }
    }

    void notify() noexcept {changed_.notify_all();}

    void kick() noexcept {
        if (conn_ && !ended_) {
            conn_->kick();
        }
    }

    ngtcp2_conn* conn() const noexcept {return conn_ ? conn_->conn() : nullptr;}

    bool local_call(CallID id) const noexcept {return client_initiated(static_cast<int64_t>(id)) != server_;}
    bool local_stream(int64_t id) const noexcept {return client_initiated(id) != server_;}

    // ---------------------------------------------------------------- errors

    // The peer broke the protocol, in a callback: the connection closes with
    // `c` (the callback returns -1), and the session gets PARSE_ERROR.
    int violation(QuicCode c, std::string text, ErrorCode ec = ErrorCode::PARSE_ERROR)
    {
        if (!failure_) {
            failure_ = make_error(ec, "HRPC: {}: {} ({})", peer_, text, quic_code_name(code(c))).error();
        }
        if (conn_) {
            conn_->set_app_error(code(c), reason_of(c));
        }
        ended_ = true;
        notify();
        return -1;
    }

    // The same outside ngtcp2's callbacks (the session's calls, the timer):
    // the connection closes with `c`.
    void abort_connection(QuicCode c, std::string text, ErrorCode ec = ErrorCode::PARSE_ERROR)
    {
        if (!failure_) {
            failure_ = make_error(ec, "HRPC: {}: {} ({})", peer_, text, quic_code_name(code(c))).error();
        }
        if (conn_ && !ended_) {
            conn_->close(code(c), reason_of(c));
        }
        ended_ = true;
        notify();
    }

    // ---------------------------------------------------------------- credit

    // `bytes` of stream `rs` back to the peer, less the debt of bytes
    // credited ahead.
    void credit(RecvStream& rs, uint64_t bytes) noexcept
    {
        uint64_t pay = std::min(bytes, rs.debt);
        rs.debt -= pay;
        give(rs, bytes - pay);
    }

    void give(RecvStream& rs, uint64_t bytes) noexcept
    {
        if (bytes == 0 || rs.dead || rs.settled) {
            return;
        }
        // The window opens: the message timeout counts from now, not from
        // the last byte before the consumer stalled (check_slow_peer).
        if (options_.message_timeout.count() > 0 && !peer_may_send(rs)) {
            rs.last_byte = Clock::now();
        }
        rs.credited += bytes;
        conn_extended_ += bytes;
        if (ngtcp2_conn* c = conn(); c && !ended_) {
            ngtcp2_conn_extend_max_stream_offset(c, rs.id, bytes);
            ngtcp2_conn_extend_max_offset(c, bytes);
            kick();
        }
    }

    // The stream is done with: what it delivered and was not credited goes
    // back to the connection (ngtcp2 returns what it did not deliver).
    void settle(RecvStream& rs) noexcept
    {
        if (rs.settled) {
            return;
        }
        rs.settled = true;
        if (rs.delivered > rs.credited) {
            uint64_t rest = rs.delivered - rs.credited;
            rs.credited = rs.delivered;
            conn_extended_ += rest;
            if (ngtcp2_conn* c = conn(); c && !ended_) {
                ngtcp2_conn_extend_max_offset(c, rest);
                kick();
            }
        }
    }

    // ---------------------------------------------------------------- the partial-message budget

    // Room for a message of `size` bytes: within the budget, or the only one.
    bool take_budget(std::size_t size)
    {
        if (partial_bytes_ > 0 && partial_bytes_ + size > options_.partial_budget()) {
            return false;
        }
        partial_bytes_ += size;
        stats_.max_partial_bytes = std::max(stats_.max_partial_bytes, partial_bytes_);
        return true;
    }

    void release_budget(uint64_t bytes)
    {
        if (bytes == 0) {
            return;
        }
        partial_bytes_ -= std::min(bytes, partial_bytes_);
        admit_waiting();
    }

    // Messages that waited for the budget, in order: each gets its whole
    // buffer and, when it is larger than its window, the credit ahead that
    // it went without.
    void admit_waiting()
    {
        while (!budget_queue_.empty())
        {
            auto it = recv_.find(budget_queue_.front());
            if (it == recv_.end() || it->second.dead || !it->second.waiting_budget || !it->second.message) {
                if (it != recv_.end()) {
                    it->second.waiting_budget = false;
                }
                budget_queue_.pop_front();
                continue;
            }
            RecvStream& rs = it->second;
            if (!take_budget(rs.message_size)) {
                return;
            }
            budget_queue_.pop_front();
            rs.waiting_budget = false;
            rs.admitted = true;
            if (rs.message_size > window_of(rs)) {
                rs.precredit = true;
                rs.precredited += rs.message_fill;
                give(rs, rs.message_fill);
            }
        }
    }

    // A message's buffer: a size field alone gets at most the stream's
    // window and a little; the buffer grows with the bytes that come.
    void allocate(RecvStream& rs)
    {
        rs.message_capacity = std::min<std::size_t>(rs.message_size, window_of(rs) + FIRST_BUFFER_SLACK);
        rs.message = allocate_system<uint8_t>(rs.message_capacity);
        allocated_bytes_ += rs.message_capacity;
        stats_.max_allocated_bytes = std::max(stats_.max_allocated_bytes, allocated_bytes_);
    }

    void grow(RecvStream& rs)
    {
        std::size_t capacity = std::min(rs.message_size, 2 * rs.message_capacity);
        rs.message = reallocate_system<uint8_t>(rs.message.release(), capacity);
        allocated_bytes_ += capacity - rs.message_capacity;
        rs.message_capacity = capacity;
        stats_.max_allocated_bytes = std::max(stats_.max_allocated_bytes, allocated_bytes_);
    }

    // The message's buffer goes to the session, or is dropped.
    void unallocate(RecvStream& rs) noexcept
    {
        allocated_bytes_ -= std::min<uint64_t>(rs.message_capacity, allocated_bytes_);
        rs.message_capacity = 0;
    }

    // The message being read on `rs` is dropped: the stream ends.
    void drop_message(RecvStream& rs)
    {
        if (rs.message && rs.admitted) {
            release_budget(rs.message_size);
        }
        if (rs.message) {
            unallocate(rs);
        }
        rs.message.reset();
        rs.admitted = false;
        rs.waiting_budget = false;
        rs.precredit = false;
        rs.head_fill = rs.preamble_done() ? 0 : rs.head_fill;
    }

    // The peer surely may send more on `rs`: it has stream and connection
    // credit. ngtcp2 advertises an extension only once more than a quarter
    // of the window is not yet advertised (docs/hrpc-quic.md, "On QUIC"),
    // and has no getter for what it advertised, so the peer's limit is at
    // least this side's less a quarter window. A peer within a quarter
    // window of the limit is taken as blocked and not timed out.
    bool peer_may_send(const RecvStream& rs) const noexcept
    {
        uint64_t window = window_of(rs);
        uint64_t connection_window = options_.connection_window();
        bool stream = rs.delivered + window / 4 < window + rs.credited;
        bool connection = conn_delivered_ + connection_window / 4 < connection_window + conn_extended_;
        return stream && connection;
    }

    // ---------------------------------------------------------------- delivery

    bool deliverable(const RecvStream& rs) const noexcept
    {
        switch (rs.kind) {
            case RecvStream::Kind::CONTROL: return true;
            case RecvStream::Kind::UNKNOWN: return false;
            case RecvStream::Kind::CALL:
            case RecvStream::Kind::RETURN: return peer_started_;
            case RecvStream::Kind::CHANNEL: {
                if (!peer_started_) {
                    return false;
                }
                if (!rs.remote_call) {
                    return true;
                }
                auto it = calls_.find(rs.call_id);
                return it != calls_.end() && it->second.delivered;
            }
        }
        return false;
    }

    void push_item(RecvStream& rs, RecvStream::Item&& item)
    {
        if (rs.held) {
            rs.waiting.push_back(std::move(item));
        }
        else {
            ready_.push_back(std::move(item));
            notify();
        }
    }

    void push_message(RecvStream& rs, RawMessagePtr&& message, uint64_t credit_bytes, uint64_t budget = 0)
    {
        RecvStream::Item item;
        item.message = std::move(message);
        item.stream = rs.id;
        item.credit = credit_bytes;
        item.budget = budget;
        push_item(rs, std::move(item));
    }

    void hold(RecvStream& rs)
    {
        if (rs.held) {
            return;
        }
        rs.held = true;
        rs.since = Clock::now();
        held_.insert(rs.id);
        stats_.max_held_streams = std::max<uint64_t>(stats_.max_held_streams, held_.size());
    }

    void release(RecvStream& rs)
    {
        if (!rs.held) {
            return;
        }
        rs.held = false;
        held_.erase(rs.id);
        while (!rs.waiting.empty()) {
            ready_.push_back(std::move(rs.waiting.front()));
            rs.waiting.pop_front();
        }
        notify();
    }

    // Releases the held streams that may now be delivered: calls first, so
    // that their channels follow them.
    void release_ready()
    {
        for (int pass = 0; pass < 2; pass++)
        {
            std::vector<int64_t> ids(held_.begin(), held_.end());
            for (int64_t id: ids)
            {
                auto it = recv_.find(id);
                if (it == recv_.end()) {
                    held_.erase(id);
                    continue;
                }
                RecvStream& rs = it->second;
                bool call = rs.kind == RecvStream::Kind::CALL || rs.kind == RecvStream::Kind::RETURN;
                if ((pass == 0) == call && deliverable(rs)) {
                    release(rs);
                    if (rs.closed) {
                        if (rs.kind == RecvStream::Kind::CHANNEL) {
                            recv_channels_.erase(ChannelKey{rs.call_id, rs.code});
                        }
                        recv_.erase(it);
                    }
                }
            }
        }
    }

    // Stops reading `rs` with `c`; its credit is settled.
    void stop_stream(RecvStream& rs, QuicCode c)
    {
        if (rs.dead) {
            return;
        }
        if (ngtcp2_conn* cn = conn(); cn && !ended_) {
            ngtcp2_conn_shutdown_stream_read(cn, 0, rs.id, code(c));
            if (is_bidi(rs.id) && !local_stream(rs.id)) {
                ngtcp2_conn_shutdown_stream_write(cn, 0, rs.id, code(c));
            }
            kick();
        }
        settle(rs);
        rs.dead = true;
        uint64_t held_budget = 0;
        for (auto& item: rs.waiting) {
            held_budget += item.budget;
        }
        rs.waiting.clear();
        if (rs.held) {
            rs.held = false;
            held_.erase(rs.id);
        }
        if (rs.kind == RecvStream::Kind::CHANNEL) {
            recv_channels_.erase(ChannelKey{rs.call_id, rs.code});
        }
        drop_message(rs);
        release_budget(held_budget);
    }

    // ---------------------------------------------------------------- receiving

    RecvStream& recv_stream(int64_t id)
    {
        auto [it, fresh] = recv_.try_emplace(id);
        RecvStream& rs = it->second;
        if (fresh)
        {
            rs.id = id;
            rs.opened = Clock::now();
            rs.last_byte = rs.opened;
            if (is_bidi(id)) {
                rs.kind = local_stream(id) ? RecvStream::Kind::RETURN : RecvStream::Kind::CALL;
                rs.call_id = static_cast<CallID>(id);
                if (!local_stream(id)) {
                    stats_.remote_streams++;
                    CallRecord& call = calls_[rs.call_id];
                    call.local = false;
                    call.cancel_early = early_cancels_.erase(id) > 0;
                    // The RETURN goes back on it.
                    new_send(id, SendStream::Kind::CALL, rs.call_id, 0);
                    note_remote_call(id);
                }
            }
            else {
                stats_.remote_streams++;
            }
            if (!deliverable(rs)) {
                hold(rs);
            }
        }
        return rs;
    }

    // A peer's call stream arrived: the IDs it skips are missing until their
    // streams come. Streams of one kind open in order of their IDs (RFC 9000,
    // 3.2), so the peer has opened those too, within the call credit.
    void note_remote_call(int64_t id)
    {
        if (id > max_remote_call_) {
            for (int64_t gap = max_remote_call_ < 0 ? (id & 3) : max_remote_call_ + 4; gap < id; gap += 4) {
                missing_remote_calls_.insert(gap);
            }
            max_remote_call_ = id;
        }
        else {
            missing_remote_calls_.erase(id);
        }
    }

    int check_held_limit(RecvStream& rs)
    {
        if (rs.held && held_.size() > options_.held_streams) {
            stats_.held_stopped++;
            stop_stream(rs, QuicCode::STREAM_CREATION_ERROR);
        }
        return 0;
    }

    int on_preamble(RecvStream& rs)
    {
        const uint8_t* p = rs.head;
        uint8_t type = p[0];
        ChannelCode channel = wire::load_le<uint16_t>(p + 2);
        CallID call_id = wire::load_le<uint64_t>(p + 8);
        if (p[1] != 0 || wire::load_le<uint32_t>(p + 4) != 0) {
            return violation(QuicCode::STREAM_CREATION_ERROR,
                fmt::format("stream {} has a preamble with reserved bits set", rs.id));
        }
        give(rs, PREAMBLE_SIZE);
        rs.head_fill = 0;
        if (type == STREAM_CONTROL)
        {
            if (channel != 0 || call_id != 0) {
                return violation(QuicCode::STREAM_CREATION_ERROR,
                    fmt::format("control stream {} has a channel or call in its preamble", rs.id));
            }
            if (control_in_ >= 0) {
                return violation(QuicCode::PROTOCOL_ERROR, fmt::format("a second control stream, {}", rs.id));
            }
            control_in_ = rs.id;
            rs.kind = RecvStream::Kind::CONTROL;
            release(rs);
            return 0;
        }
        if (type != STREAM_CHANNEL) {
            return violation(QuicCode::STREAM_CREATION_ERROR,
                fmt::format("stream {} has the unknown type {}", rs.id, type));
        }
        int64_t call_stream = static_cast<int64_t>(call_id);
        if (call_id > static_cast<CallID>(INT64_MAX / 2) || !is_bidi(call_stream)) {
            return violation(QuicCode::STREAM_CREATION_ERROR,
                fmt::format("channel stream {} names call {}, which is not a call stream", rs.id, call_id));
        }
        rs.kind = RecvStream::Kind::CHANNEL;
        rs.call_id = call_id;
        rs.code = channel;
        rs.remote_call = !local_call(call_id);
        ChannelKey key{call_id, channel};

        auto known = calls_.find(call_id);
        if (!rs.remote_call)
        {
            // A channel of our call: we opened it, or the peer lies.
            if (known == calls_.end() && !opened_call(call_stream)) {
                return violation(QuicCode::STREAM_CREATION_ERROR,
                    fmt::format("channel stream {} names call {}, which this side has not made", rs.id, call_id));
            }
        }
        else
        {
            if (known == calls_.end() && call_stream <= max_remote_call_ && !missing_remote_calls_.count(call_stream)) {
                // Its call has completed: the channel is not wanted.
                stats_.late_channels_stopped++;
                stop_stream(rs, QuicCode::CHANNEL_CLOSED);
                return 0;
            }
            if (known != calls_.end() && known->second.refused) {
                stop_stream(rs, QuicCode::REFUSED);
                return 0;
            }
        }
        if (known != calls_.end() && known->second.peer_channels >= 0 && channel >= known->second.peer_channels) {
            return violation(QuicCode::STREAM_CREATION_ERROR,
                fmt::format("channel stream {} is for channel {} of call {}, which declares {}",
                            rs.id, channel, call_id, known->second.peer_channels));
        }
        if (stopped_channels_.erase(key)) {
            stop_stream(rs, QuicCode::CHANNEL_CLOSED);
            return 0;
        }
        if (recv_channels_.count(key)) {
            return violation(QuicCode::STREAM_CREATION_ERROR,
                fmt::format("a second stream, {}, for channel {} of call {}", rs.id, channel, call_id));
        }
        recv_channels_[key] = rs.id;
        if (deliverable(rs)) {
            release(rs);
        }
        return 0;
    }

    // Our call streams are those below the next one ngtcp2 would open.
    int64_t next_local_bidi_{-1};
    bool opened_call(int64_t id) const noexcept {
        return next_local_bidi_ >= 0 && id < next_local_bidi_ && local_stream(id) && is_bidi(id);
    }

    int on_message(RecvStream& rs, RawMessagePtr&& message)
    {
        MessageHeader head;
        std::memcpy(&head, message.get(), sizeof(head));
        const MessageHeader* header = &head;
        uint32_t type_code = header->message_type_code();
        MessageType type = static_cast<MessageType>(type_code);
        uint64_t size = header->message_size();
        trace("message type {} call {} channel {} size {} on stream {} held {}", type_code, header->call_id(),
              header->channel_code(), size, rs.id, rs.held);
        rs.messages++;
        uint64_t precredited = rs.precredited;
        rs.precredited = 0;
        rs.precredit = false;
        // Its bytes stay in the budget until the session takes it.
        uint64_t budget = rs.admitted ? size : 0;
        rs.admitted = false;
        rs.waiting_budget = false;

        switch (rs.kind)
        {
            case RecvStream::Kind::CONTROL:
                if (rs.messages == 1 && type != MessageType::SESSION_START) {
                    return violation(QuicCode::PROTOCOL_ERROR,
                        fmt::format("the control stream begins with message type {}, not SESSION_START", type_code));
                }
                if (type == MessageType::CANCEL_CALL && rs.messages > 1) {
                    // Not for the session: the transport cancels the call.
                    credit(rs, size - precredited);
                    release_budget(budget);
                    return on_control_cancel(rs, header->call_id());
                }
                if (type != MessageType::SESSION_START && type != MessageType::SESSION_CLOSE &&
                    type != MessageType::SESSION_DRAIN) {
                    return violation(QuicCode::PROTOCOL_ERROR,
                        fmt::format("message type {} on the control stream", type_code));
                }
                push_message(rs, std::move(message), size - precredited, budget);
                if (!peer_started_) {
                    peer_started_ = true;
                    release_ready();
                }
                return 0;

            case RecvStream::Kind::CALL: {
                if (rs.messages > 1 || type != MessageType::CALL || header->call_id() != static_cast<CallID>(rs.id)) {
                    return violation(QuicCode::PROTOCOL_ERROR,
                        fmt::format("call stream {} carries message type {} for call {}", rs.id, type_code, header->call_id()));
                }
                CallRecord& call = calls_[rs.call_id];
                push_message(rs, std::move(message), size - precredited, budget);
                call.delivered = true;
                if (call.cancel_early) {
                    // Its cancel came first, on the control stream: it
                    // follows the CALL.
                    queue_cancel(rs, rs.call_id);
                }
                if (!rs.held) {
                    release_ready();
                }
                return 0;
            }

            case RecvStream::Kind::RETURN: {
                if (rs.messages > 1 || type != MessageType::RETURN || header->call_id() != static_cast<CallID>(rs.id)) {
                    return violation(QuicCode::PROTOCOL_ERROR,
                        fmt::format("call stream {} carries message type {} for call {} back", rs.id, type_code, header->call_id()));
                }
                push_message(rs, std::move(message), size - precredited, budget);
                response_arrived(rs.call_id);
                return 0;
            }

            case RecvStream::Kind::CHANNEL: {
                MessageType expected = rs.remote_call ? MessageType::CALL_CHANNEL_MESSAGE : MessageType::CONTEXT_CHANNEL_MESSAGE;
                if (type != expected || header->call_id() != rs.call_id || header->channel_code() != rs.code) {
                    return violation(QuicCode::PROTOCOL_ERROR,
                        fmt::format("channel stream {} of channel {} of call {} carries message type {} for channel {} of call {}",
                                    rs.id, rs.code, rs.call_id, type_code, header->channel_code(), header->call_id()));
                }
                // Credited when the session consumes it; what was credited
                // as it came is a debt.
                rs.debt += precredited;
                uint64_t unread = rs.delivered - rs.credited + rs.debt;
                stats_.max_unread_channel_bytes = std::max(stats_.max_unread_channel_bytes, unread);
                push_message(rs, std::move(message), 0, budget);
                return 0;
            }

            case RecvStream::Kind::UNKNOWN:
                break;
        }
        return violation(QuicCode::INTERNAL_ERROR, "a message on a stream without a kind");
    }

    // Our call's response came: our side of its stream ends, and so do the
    // call's output channels (the peer's context is gone).
    void response_arrived(CallID call_id)
    {
        CallRecord& call = calls_[call_id];
        call.response = true;
        finish_send(static_cast<int64_t>(call_id));
        for (ChannelCode code: call.send_channels) {
            auto it = send_channels_.find(ChannelKey{call_id, code});
            if (it != send_channels_.end()) {
                finish_send(it->second);
            }
        }
    }

    void finish_send(int64_t id)
    {
        auto it = send_.find(id);
        if (it == send_.end() || it->second.shut || it->second.fin) {
            return;
        }
        it->second.fin = true;
        enqueue(it->second);
    }

    int on_data(RecvStream& rs, uint32_t flags, std::span<const uint8_t> data)
    {
        rs.delivered += data.size();
        conn_delivered_ += data.size();
        if (!data.empty() && options_.message_timeout.count() > 0) {
            rs.last_byte = Clock::now();
        }
        const uint8_t* p = data.data();
        std::size_t left = data.size();
        while (left > 0 && !rs.dead && !failure_)
        {
            if (!rs.preamble_done())
            {
                std::size_t k = std::min(left, PREAMBLE_SIZE - rs.head_fill);
                std::memcpy(rs.head + rs.head_fill, p, k);
                rs.head_fill += k;
                p += k;
                left -= k;
                if (rs.head_fill == PREAMBLE_SIZE && on_preamble(rs) != 0) {
                    return -1;
                }
                continue;
            }
            if (!rs.message)
            {
                std::size_t k = std::min(left, MessageHeader::basic_size() - rs.head_fill);
                std::memcpy(rs.head + rs.head_fill, p, k);
                rs.head_fill += k;
                p += k;
                left -= k;
                if (rs.head_fill < MessageHeader::basic_size()) {
                    continue;
                }
                MessageHeader header;
                std::memcpy(&header, rs.head, sizeof(header));
                std::size_t size = header.message_size();
                if (size < MessageHeader::basic_size()) {
                    return violation(QuicCode::PROTOCOL_ERROR,
                        fmt::format("a message on stream {} has size {}, less than a header", rs.id, size));
                }
                uint64_t limit = std::min<uint64_t>(options_.max_message_bytes, MESSAGE_SIZE_LIMIT);
                if (size > limit) {
                    return violation(QuicCode::MESSAGE_TOO_LARGE,
                        fmt::format("a message on stream {} has size {}, above the limit of {}", rs.id, size, limit));
                }
                rs.message_size = size;
                rs.message_fill = MessageHeader::basic_size();
                rs.head_fill = 0;
                if (take_budget(size)) {
                    rs.admitted = true;
                }
                else {
                    // It waits for the budget: without credit ahead the peer
                    // can send no more than the stream's window of it.
                    rs.admitted = false;
                    rs.waiting_budget = true;
                    budget_queue_.push_back(rs.id);
                    stats_.budget_waits++;
                }
                allocate(rs);
                std::memcpy(rs.message.get(), rs.head, MessageHeader::basic_size());
                // A message larger than the window could never arrive whole
                // under it: its bytes are credited as they come, once it is
                // in the budget.
                rs.precredit = rs.admitted && size > window_of(rs);
                if (rs.precredit) {
                    rs.precredited += MessageHeader::basic_size();
                    give(rs, MessageHeader::basic_size());
                }
            }
            else
            {
                if (rs.message_fill == rs.message_capacity) {
                    grow(rs);
                }
                std::size_t k = std::min(left, rs.message_capacity - rs.message_fill);
                std::memcpy(rs.message.get() + rs.message_fill, p, k);
                rs.message_fill += k;
                p += k;
                left -= k;
                if (rs.precredit) {
                    rs.precredited += k;
                    give(rs, k);
                }
            }
            if (rs.message && rs.message_fill == rs.message_size)
            {
                unallocate(rs);
                RawMessagePtr message = std::move(rs.message);
                rs.message = RawMessagePtr{nullptr, ::free};
                if (on_message(rs, std::move(message)) != 0) {
                    return -1;
                }
            }
        }
        if ((flags & NGTCP2_STREAM_DATA_FLAG_FIN) && !rs.dead && !failure_) {
            return on_fin(rs);
        }
        return 0;
    }

    uint64_t window_of(const RecvStream& rs) const noexcept {
        return is_bidi(rs.id) ? options_.call_window_bytes : options_.channel_window_bytes;
    }

    int on_fin(RecvStream& rs)
    {
        rs.fin = true;
        if (!rs.preamble_done()) {
            return violation(QuicCode::STREAM_CREATION_ERROR,
                fmt::format("stream {} ends inside its preamble", rs.id));
        }
        if (rs.message || rs.head_fill > 0) {
            return violation(QuicCode::PROTOCOL_ERROR, fmt::format("stream {} ends inside a message", rs.id));
        }
        switch (rs.kind)
        {
            case RecvStream::Kind::CONTROL:
                return violation(QuicCode::PROTOCOL_ERROR, "the peer's control stream ended");
            case RecvStream::Kind::CHANNEL: {
                MessageType type = rs.remote_call ? MessageType::CALL_CLOSE_INPUT_CHANNEL : MessageType::CONTEXT_CLOSE_INPUT_CHANNEL;
                push_message(rs, header_only(type, rs.call_id, rs.code), 0);
                return 0;
            }
            case RecvStream::Kind::RETURN:
                if (rs.messages == 0) {
                    RecvStream::Item item;
                    item.what = RecvStream::Item::What::CALL_FAILED;
                    item.call_id = rs.call_id;
                    item.text = fmt::format("HRPC: {} ended call {} without a response", peer_, rs.call_id);
                    push_item(rs, std::move(item));
                }
                return 0;
            case RecvStream::Kind::CALL:
                if (rs.messages == 0) {
                    return violation(QuicCode::PROTOCOL_ERROR, fmt::format("call stream {} ends without a call", rs.id));
                }
                if (auto c = calls_.find(rs.call_id); c != calls_.end()) {
                    c->second.peer_fin = true;
                }
                return 0;
            case RecvStream::Kind::UNKNOWN:
                break;
        }
        return 0;
    }

    // The peer's call, cancelled (once).
    void queue_cancel(RecvStream& via, CallID call_id)
    {
        auto it = calls_.find(call_id);
        if (it == calls_.end() || it->second.cancel_queued) {
            return;
        }
        it->second.cancel_queued = true;
        push_message(via, header_only(MessageType::CANCEL_CALL, call_id), 0);
        notify();
    }

    int on_reset(int64_t id, uint64_t app_code)
    {
        auto it = recv_.find(id);
        if (it == recv_.end())
        {
            if (!(is_bidi(id) && local_stream(id))) {
                // Nothing of it came: a stream of the peer's that never was.
                return 0;
            }
            // Our call, reset before any of its answer came.
            recv_stream(id);
            it = recv_.find(id);
        }
        RecvStream& rs = it->second;
        if (rs.dead) {
            return 0;
        }
        std::string_view name = quic_code_name(app_code);
        switch (rs.kind)
        {
            case RecvStream::Kind::CONTROL:
                return violation(QuicCode::PROTOCOL_ERROR, "the peer reset its control stream");
            case RecvStream::Kind::UNKNOWN:
                break;
            case RecvStream::Kind::CALL: {
                // The caller cancels: its handler learns, and still answers.
                // (A caller of step 6 resets its side of the call stream; one
                // of step 11 ends it with the CALL and cancels on the
                // control stream.)
                auto c = calls_.find(rs.call_id);
                if (c != calls_.end()) {
                    c->second.peer_fin = true;
                }
                if (c != calls_.end() && c->second.delivered) {
                    queue_cancel(rs, rs.call_id);
                }
                if (conn_ && server_) {
                    // Counted against the reset budget (QuicConfig::reset_*).
                    auto* sc = static_cast<quic::QuicServerConnection*>(conn_);
                    if (!sc->take_reset()) {
                        return violation(QuicCode::EXCESSIVE_LOAD, "too many calls cancelled", ErrorCode::CLOSED);
                    }
                }
                break;
            }
            case RecvStream::Kind::RETURN: {
                if (rs.messages == 0) {
                    RecvStream::Item item;
                    item.what = RecvStream::Item::What::CALL_FAILED;
                    item.call_id = rs.call_id;
                    if (app_code == code(QuicCode::REFUSED)) {
                        // The callee drains: the call did not run.
                        item.error = ErrorCode::REFUSED;
                        item.text = fmt::format("HRPC: {} refused call {} ({}): it drains the session; the call did not run",
                                                peer_, rs.call_id, name);
                    }
                    else {
                        item.text = fmt::format("HRPC: {} reset call {} ({})", peer_, rs.call_id, name);
                    }
                    push_item(rs, std::move(item));
                }
                break;
            }
            case RecvStream::Kind::CHANNEL: {
                if (app_code == code(QuicCode::CANCELLED) && rs.remote_call) {
                    // The caller cancelled: the call first, then the
                    // channel ends as a cancel ends it on TCP.
                    queue_cancel(rs, rs.call_id);
                    push_message(rs, header_only(MessageType::CALL_CLOSE_INPUT_CHANNEL, rs.call_id, rs.code), 0);
                }
                else {
                    RecvStream::Item item;
                    item.what = RecvStream::Item::What::CHANNEL_FAILED;
                    item.call_id = rs.call_id;
                    item.code = rs.code;
                    item.side = rs.remote_call ? ChannelSide::CONTEXT : ChannelSide::CALL;
                    item.text = fmt::format("HRPC: {} reset channel {} of call {} ({})", peer_, rs.code, rs.call_id, name);
                    push_item(rs, std::move(item));
                }
                recv_channels_.erase(ChannelKey{rs.call_id, rs.code});
                break;
            }
        }
        // ngtcp2 returned the bytes it did not deliver; ours go back here.
        settle(rs);
        rs.dead = true;
        drop_message(rs);
        return 0;
    }

    // ---------------------------------------------------------------- sending

    void enqueue(SendStream& s)
    {
        if (!s.queued && s.pending()) {
            s.queued = true;
            write_queue_.push_back(s.id);
        }
        kick();
    }

    SendStream& new_send(int64_t id, SendStream::Kind kind, CallID call_id, ChannelCode channel)
    {
        SendStream& s = send_[id];
        s.id = id;
        s.kind = kind;
        s.call_id = call_id;
        s.code = channel;
        return s;
    }

    Unexpected closed_error(std::string_view what) const
    {
        if (failure_) {
            // The peer broke the protocol: that is the error, as TCP has it.
            return make_error(error_code(*failure_), "HRPC: {} with {}: {}", what, peer_, to_string(*failure_));
        }
        if (ended_) {
            return make_error(ErrorCode::CLOSED, "HRPC: {} with {}: the connection ended: {}", what, peer_, end_reason_);
        }
        return make_error(ErrorCode::CLOSED, "HRPC: {} with {}: the session is closed", what, peer_);
    }

    bool usable() const noexcept {return !closed_ && !ended_ && conn_;}

    // Opens a stream of this side, waiting for the peer's credit.
    Expected<int64_t> open_stream(bool bidi, std::string_view what)
    {
        bool waited = false;
        while (true)
        {
            if (!usable()) {
                return closed_error(what);
            }
            int64_t id = -1;
            int rv = bidi ? ngtcp2_conn_open_bidi_stream(conn(), &id, nullptr)
                          : ngtcp2_conn_open_uni_stream(conn(), &id, nullptr);
            if (rv == 0) {
                if (bidi) {
                    next_local_bidi_ = id + 4;
                }
                stats_.local_streams++;
                return id;
            }
            if (rv != NGTCP2_ERR_STREAM_ID_BLOCKED) {
                return make_error(ErrorCode::IO, "HRPC: {} with {}: ngtcp2 opens no stream: {}", what, peer_, ngtcp2_strerror(rv));
            }
            if (!waited) {
                waited = true;
                stats_.stream_id_waits++;
            }
            std::unique_lock<fibers::mutex> lock(mutex_);
            changed_.wait(lock);
        }
    }

    // Waits while stream `id` has more unsent than the peer's credit allows,
    // or too much not acknowledged.
    void wait_credit(int64_t id)
    {
        bool waited = false;
        while (usable())
        {
            auto it = send_.find(id);
            if (it == send_.end() || it->second.shut) {
                return;
            }
            SendStream& s = it->second;
            if (s.kind == SendStream::Kind::CHANNEL && peer_cancelled(s.call_id)) {
                // The caller cancelled: the handler's push need not wait
                // for a reader that has gone (its bytes still go out).
                return;
            }
            uint64_t unsent = s.end - s.sent;
            uint64_t left = ngtcp2_conn_get_max_stream_data_left(conn(), id);
            if (unsent <= left && s.end - s.acked <= options_.stream_output_bytes) {
                return;
            }
            if (!waited) {
                waited = true;
                stats_.credit_waits++;
            }
            std::unique_lock<fibers::mutex> lock(mutex_);
            changed_.wait(lock);
        }
    }

    // A stream that had nothing to send starts its write timeout now.
    static void touch_if_idle(SendStream& s) noexcept
    {
        if (s.acked >= s.end) {
            s.progress_at = Clock::now();
        }
    }

    void append(SendStream& s, const MessageHeader& header, st::MessageBuffer&& buffer)
    {
        touch_if_idle(s);
        std::size_t size = header.message_size();
        if (size >= options_.owned_write_bytes) {
            s.append_owned(std::move(buffer), size);
        }
        else {
            s.append_copy(buffer.data(), size);
        }
        enqueue(s);
    }

    // The send stream of a channel, opened on first use (with its preamble).
    // Null when its stream has gone (stopped by the peer, reset here).
    Expected<SendStream*> channel_stream(CallID call_id, ChannelCode channel)
    {
        ChannelKey key{call_id, channel};
        auto it = send_channels_.find(key);
        if (it != send_channels_.end()) {
            auto s = send_.find(it->second);
            return s == send_.end() ? nullptr : &s->second;
        }
        LOGOS_TRY(int64_t id, open_stream(false, "opening a channel stream"));
        SendStream& s = new_send(id, SendStream::Kind::CHANNEL, call_id, channel);
        send_channels_[key] = id;
        calls_[call_id].send_channels.push_back(channel);
        if (local_call(call_id)) {
            calls_[call_id].local = true;
        }
        uint8_t preamble[PREAMBLE_SIZE];
        store_preamble(preamble, STREAM_CHANNEL, channel, call_id);
        touch_if_idle(s);
        s.append_copy(preamble, PREAMBLE_SIZE);
        enqueue(s);
        return &s;
    }

    void reset_send(SendStream& s, QuicCode c)
    {
        if (s.shut) {
            return;
        }
        s.shut = true;
        s.reset_here = true;
        if (ngtcp2_conn* cn = conn(); cn && !ended_) {
            ngtcp2_conn_shutdown_stream_write(cn, 0, s.id, code(c));
            kick();
        }
        s.drop();
        notify();
    }

    Expected<void> write(const MessageHeader& header, st::MessageBuffer&& buffer)
    {
        MessageType type = header.message_type();
        CallID call_id = header.call_id();
        ChannelCode channel = header.channel_code();
        trace("write type {} call {} channel {} size {}", (int)type, call_id, channel, header.message_size());

        if (type == MessageType::SESSION_CLOSE) {
            // close() follows: CONNECTION_CLOSE with HRPC_NO_ERROR.
            return {};
        }
        if (!usable()) {
            return closed_error("writing a message");
        }

        switch (type)
        {
            case MessageType::SESSION_START:
            case MessageType::SESSION_DRAIN: {
                auto it = send_.find(control_out_);
                if (it == send_.end()) {
                    return closed_error(type == MessageType::SESSION_START ? "starting the session" : "draining the session");
                }
                append(it->second, header, std::move(buffer));
                return {};
            }
            case MessageType::CALL: {
                auto it = send_.find(static_cast<int64_t>(call_id));
                if (it == send_.end()) {
                    return make_error(ErrorCode::CLOSED, "HRPC: call {} to {} has no stream", call_id, peer_);
                }
                int64_t id = it->first;
                // The caller's side of the call stream ends with the CALL:
                // a cancel goes on the control stream (CANCEL_CALL below),
                // so nothing more is sent here, and the FIN rides with the
                // CALL instead of a packet of its own after the response.
                append(it->second, header, std::move(buffer));
                it->second.fin = true;
                enqueue(it->second);
                wait_credit(id);
                return {};
            }
            case MessageType::RETURN: {
                auto c = calls_.find(call_id);
                if (c != calls_.end()) {
                    c->second.handler_done = true;
                }
                auto it = send_.find(static_cast<int64_t>(call_id));
                bool sent = false;
                if (it != send_.end() && !it->second.shut && !it->second.fin) {
                    int64_t id = it->first;
                    append(it->second, header, std::move(buffer));
                    it->second.fin = true;
                    if (c != calls_.end()) {
                        return_credit_early(c->second);
                    }
                    enqueue(it->second);
                    sent = true;
                    wait_credit(id);
                }
                maybe_forget_call(call_id);
                if (!sent) {
                    return make_error(ErrorCode::CLOSED, "HRPC: the stream of call {} from {} is reset", call_id, peer_);
                }
                return {};
            }
            case MessageType::CALL_CHANNEL_MESSAGE:
            case MessageType::CONTEXT_CHANNEL_MESSAGE: {
                if (cancelled_call(call_id)) {
                    return make_error(ErrorCode::CLOSED, "HRPC: call {} to {} is cancelled", call_id, peer_);
                }
                LOGOS_TRY(SendStream* s, channel_stream(call_id, channel));
                if (!s || s->shut || s->fin) {
                    return make_error(ErrorCode::CLOSED, "HRPC: channel {} of call {} with {} is closed", channel, call_id, peer_);
                }
                int64_t id = s->id;
                append(*s, header, std::move(buffer));
                wait_credit(id);
                return {};
            }
            case MessageType::CALL_CLOSE_INPUT_CHANNEL:
            case MessageType::CONTEXT_CLOSE_INPUT_CHANNEL: {
                if (cancelled_call(call_id)) {
                    return {};
                }
                LOGOS_TRY(SendStream* s, channel_stream(call_id, channel));
                if (s && !s->shut && !s->fin) {
                    s->fin = true;
                    enqueue(*s);
                }
                return {};
            }
            case MessageType::CALL_CLOSE_OUTPUT_CHANNEL:
            case MessageType::CONTEXT_CLOSE_OUTPUT_CHANNEL: {
                ChannelKey key{call_id, channel};
                auto it = recv_channels_.find(key);
                if (it != recv_channels_.end()) {
                    auto rs = recv_.find(it->second);
                    if (rs != recv_.end()) {
                        stop_stream(rs->second, QuicCode::CHANNEL_CLOSED);
                    }
                    recv_channels_.erase(key);
                }
                else {
                    stopped_channels_.insert(key);
                }
                return {};
            }
            case MessageType::CANCEL_CALL: {
                auto rec = calls_.find(call_id);
                if (rec == calls_.end()) {
                    // Completed: nothing to cancel.
                    return {};
                }
                CallRecord& call = rec->second;
                if (call.response) {
                    // Answered already: nothing to cancel.
                    return {};
                }
                call.cancelled = true;
                // On the control stream: the call stream's sending side
                // ended with the CALL, and a reset would drop a CALL that is
                // not yet acknowledged. The callee holds a cancel that comes
                // before its call until the call comes.
                if (auto control = send_.find(control_out_); control != send_.end()) {
                    append(control->second, header, std::move(buffer));
                }
                for (ChannelCode code: call.send_channels) {
                    auto ch = send_channels_.find(ChannelKey{call_id, code});
                    if (ch != send_channels_.end()) {
                        if (auto s = send_.find(ch->second); s != send_.end()) {
                            reset_send(s->second, QuicCode::CANCELLED);
                        }
                    }
                }
                return {};
            }
            case MessageType::CALL_CHANNEL_CREDIT:
            case MessageType::CONTEXT_CHANNEL_CREDIT:
            case MessageType::SESSION_CLOSE:
                break;
        }
        return make_error(ErrorCode::INVALID_ARGUMENT, "HRPC: message type {} is not sent over QUIC", (int)type);
    }

    // The peer's call, cancelled by the peer.
    bool peer_cancelled(CallID call_id) const noexcept
    {
        auto it = calls_.find(call_id);
        return it != calls_.end() && !it->second.local && it->second.cancel_queued;
    }

    bool cancelled_call(CallID call_id) const noexcept
    {
        auto it = calls_.find(call_id);
        return it != calls_.end() && it->second.cancelled;
    }

    // The peer's call is done with: its stream closed and its handler returned.
    void maybe_forget_call(CallID call_id)
    {
        auto it = calls_.find(call_id);
        if (it == calls_.end()) {
            return;
        }
        CallRecord& call = it->second;
        if (!call.stream_closed) {
            return;
        }
        if (!call.local && !call.handler_done && call.delivered) {
            return;
        }
        forget_call(call_id);
    }

    void forget_call(CallID call_id)
    {
        auto it = calls_.find(call_id);
        if (it == calls_.end()) {
            return;
        }
        bool remote = !local_call(call_id);
        for (ChannelCode code: it->second.send_channels) {
            send_channels_.erase(ChannelKey{call_id, code});
        }
        for (auto s = stopped_channels_.begin(); s != stopped_channels_.end();) {
            if (s->call_id == call_id) {
                s = stopped_channels_.erase(s);
            }
            else {
                ++s;
            }
        }
        bool early = it->second.credit_back;
        calls_.erase(it);
        if (remote)
        {
            if (early) {
                // Its credit came back with its RETURN.
                early_credited_--;
            }
            else {
                // The credit for another call comes back.
                give_call_credit();
            }
            flush_call_credit();
        }
    }

    // A peer's call is done with: the credit for another call. It waits for
    // the next stream data (the RETURN of the call), so that MAX_STREAMS
    // rides in that packet: ngtcp2 sends MAX_STREAMS in the next packet for
    // any extension (docs/hrpc-quic.md, step 6), which without stream data
    // is a packet of its own.
    void give_call_credit() noexcept
    {
        remote_calls_granted_++;
        pending_call_credit_++;
    }

    void flush_call_credit() noexcept
    {
        if (pending_call_credit_ == 0) {
            return;
        }
        if (ngtcp2_conn* c = conn(); c && !ended_) {
            ngtcp2_conn_extend_max_streams_bidi(c, pending_call_credit_);
            kick();
        }
        pending_call_credit_ = 0;
    }

    // The handler of the peer's call returned and its RETURN is queued: when
    // the caller's side of the stream is complete, the call's credit goes
    // back with the RETURN, not after the RETURN's acknowledgement closes the
    // stream. ngtcp2 keeps the stream until then; at most
    // max_concurrent_calls such streams are open, past that the credit waits
    // for the close.
    void return_credit_early(CallRecord& call) noexcept
    {
        if (call.local || !call.peer_fin || call.credit_back || early_credited_ >= options_.max_concurrent_calls) {
            return;
        }
        call.credit_back = true;
        early_credited_++;
        give_call_credit();
    }

    // CANCEL_CALL on the peer's control stream: its call `call_id` is
    // cancelled. The call may not have come yet (its stream is late): the
    // cancel waits for it.
    int on_control_cancel(RecvStream& control, CallID call_id)
    {
        int64_t id = static_cast<int64_t>(call_id);
        if (call_id > static_cast<CallID>(INT64_MAX / 2) || !is_bidi(id) || local_stream(id)) {
            return violation(QuicCode::PROTOCOL_ERROR,
                fmt::format("a cancel on the control stream names call {}, which is not one of the peer's", call_id));
        }
        if (static_cast<uint64_t>(id >> 2) >= remote_calls_granted_) {
            return violation(QuicCode::PROTOCOL_ERROR,
                fmt::format("a cancel on the control stream names call {}, beyond the peer's call credit", call_id));
        }
        if (conn_ && server_) {
            // Counted against the reset budget, as a reset of a call stream is.
            auto* sc = static_cast<quic::QuicServerConnection*>(conn_);
            if (!sc->take_reset()) {
                return violation(QuicCode::EXCESSIVE_LOAD, "too many calls cancelled", ErrorCode::CLOSED);
            }
        }
        auto it = calls_.find(call_id);
        if (it != calls_.end())
        {
            if (it->second.delivered) {
                queue_cancel(control, call_id);
            }
            else {
                it->second.cancel_early = true;
            }
            return 0;
        }
        if (id > max_remote_call_ || missing_remote_calls_.count(id)) {
            early_cancels_.insert(id);
        }
        // Otherwise the call has completed: nothing to cancel.
        return 0;
    }

    // ---------------------------------------------------------------- callbacks

    int start()
    {
        int64_t id = -1;
        int rv = ngtcp2_conn_open_uni_stream(conn(), &id, nullptr);
        if (rv != 0) {
            if (conn_) {
                conn_->set_app_error(code(QuicCode::INTERNAL_ERROR), REASON_INTERNAL);
            }
            return -1;
        }
        control_out_ = id;
        SendStream& s = new_send(id, SendStream::Kind::CONTROL, 0, 0);
        uint8_t preamble[PREAMBLE_SIZE];
        store_preamble(preamble, STREAM_CONTROL, 0, 0);
        s.append_copy(preamble, PREAMBLE_SIZE);
        enqueue(s);
        return 0;
    }

    int on_recv(uint32_t flags, int64_t id, std::span<const uint8_t> data)
    {
        if (ended_ && failure_) {
            return 0;
        }
        if (!is_bidi(id) && local_stream(id)) {
            return 0;
        }
        bool fresh = recv_.find(id) == recv_.end();
        RecvStream& rs = recv_stream(id);
        if (rs.dead) {
            return 0;
        }
        if (fresh) {
            check_held_limit(rs);
            if (rs.dead) {
                return 0;
            }
        }
        return on_data(rs, flags, data);
    }

    int on_acked(int64_t id, uint64_t bytes)
    {
        auto it = send_.find(id);
        if (it != send_.end()) {
            it->second.ack(bytes);
            it->second.progress_at = Clock::now();
            notify();
        }
        return 0;
    }

    // The peer stopped a stream we send on (its STOP_SENDING shows here or
    // when the stream closes).
    void peer_stopped(SendStream& s)
    {
        if (s.reset_here || s.stop_reported) {
            s.shut = true;
            return;
        }
        s.shut = true;
        s.stop_reported = true;
        s.drop();
        if (s.kind == SendStream::Kind::CHANNEL)
        {
            // The receiver closed the channel: the session closes its side.
            MessageType type = local_call(s.call_id) ? MessageType::CONTEXT_CLOSE_OUTPUT_CHANNEL
                                                     : MessageType::CALL_CLOSE_OUTPUT_CHANNEL;
            RecvStream::Item item;
            item.message = header_only(type, s.call_id, s.code);
            ready_.push_back(std::move(item));
        }
        notify();
    }

    int on_close(uint32_t flags, int64_t id, uint64_t app_code)
    {
        bool code_set = flags & NGTCP2_STREAM_CLOSE_FLAG_APP_ERROR_CODE_SET;
        if (auto s = send_.find(id); s != send_.end())
        {
            if (code_set && app_code != code(QuicCode::NO_ERROR) && !s->second.fin_sent) {
                peer_stopped(s->second);
            }
            if (s->second.kind == SendStream::Kind::CONTROL && !ended_) {
                // Only the connection's end closes our control stream.
                send_.erase(s);
                return violation(QuicCode::PROTOCOL_ERROR, "the peer stopped this side's control stream");
            }
            send_.erase(s);
        }
        if (auto r = recv_.find(id); r != recv_.end())
        {
            RecvStream& rs = r->second;
            if (rs.kind == RecvStream::Kind::CONTROL && !ended_) {
                return violation(QuicCode::PROTOCOL_ERROR, "the peer's control stream closed");
            }
            // Its bytes not yet consumed go back to the connection now:
            // the stream's own credit no longer matters.
            settle(rs);
            drop_message(rs);
            if (rs.held) {
                held_.erase(id);
                // Items still held are delivered when they may be.
                if (!rs.waiting.empty()) {
                    return keep_held_closed(rs);
                }
            }
            if (rs.kind == RecvStream::Kind::CHANNEL) {
                recv_channels_.erase(ChannelKey{rs.call_id, rs.code});
            }
            recv_.erase(r);
        }
        if (is_bidi(id))
        {
            CallID call_id = static_cast<CallID>(id);
            auto c = calls_.find(call_id);
            if (c != calls_.end()) {
                c->second.stream_closed = true;
                maybe_forget_call(call_id);
            }
            else if (!local_stream(id)) {
                // A call stream that closed before anything of it arrived.
                give_call_credit();
                flush_call_credit();
            }
        }
        else if (!local_stream(id))
        {
            if (ngtcp2_conn* cn = conn(); cn && !ended_) {
                ngtcp2_conn_extend_max_streams_uni(cn, 1);
                kick();
            }
        }
        notify();
        return 0;
    }

    // A held stream that closed with its items waiting: it stays held
    // (without counting against the limit's ngtcp2 side) until released.
    int keep_held_closed(RecvStream& rs)
    {
        rs.closed = true;
        rs.held = true;
        held_.insert(rs.id);
        if (!is_bidi(rs.id) && !local_stream(rs.id)) {
            if (ngtcp2_conn* cn = conn(); cn && !ended_) {
                ngtcp2_conn_extend_max_streams_uni(cn, 1);
            }
        }
        return 0;
    }

    int on_shut_wr(int64_t id)
    {
        auto it = send_.find(id);
        if (it != send_.end()) {
            peer_stopped(it->second);
        }
        return 0;
    }

    void check_deadlines(Clock::time_point now)
    {
        if (ended_) {
            return;
        }
        std::vector<int64_t> late;
        for (int64_t id: held_) {
            auto it = recv_.find(id);
            if (it != recv_.end() && now - it->second.since >= options_.header_timeout) {
                late.push_back(id);
            }
        }
        for (int64_t id: late)
        {
            auto it = recv_.find(id);
            if (it == recv_.end()) {
                continue;
            }
            stats_.held_stopped++;
            // A held call never reaches a handler; its credit comes back
            // when its stream closes.
            stop_stream(it->second, QuicCode::STREAM_CREATION_ERROR);
        }
        check_slow_peer(now);
    }

    // Streams the peer is too slow on: a CALL not complete within the header
    // timeout, a message that stopped coming while the peer may send, bytes
    // of this side's that the peer takes nothing of.
    void check_slow_peer(Clock::time_point now)
    {
        std::vector<int64_t> slow_calls, slow_messages;
        for (auto& [id, rs]: recv_)
        {
            if (rs.dead) {
                continue;
            }
            if (rs.kind == RecvStream::Kind::CALL && rs.messages == 0 && !rs.fin &&
                now - rs.opened >= options_.header_timeout) {
                slow_calls.push_back(id);
            }
            else if (options_.message_timeout.count() > 0 && rs.preamble_done() && (rs.message || rs.head_fill > 0)) {
                // The message's clock runs only while the peer may send:
                // a window closed by a stalled consumer stops it, so the
                // peer has the whole timeout after the window opens.
                if (!peer_may_send(rs)) {
                    rs.last_byte = now;
                }
                else if (now - rs.last_byte >= options_.message_timeout) {
                    slow_messages.push_back(id);
                }
            }
        }
        for (int64_t id: slow_calls) {
            if (auto it = recv_.find(id); it != recv_.end() && !ended_) {
                stats_.slow_calls_stopped++;
                // Never delivered: no handler, its credit returns when the
                // stream closes.
                stop_stream(it->second, QuicCode::CANCELLED);
            }
        }
        for (int64_t id: slow_messages) {
            auto it = recv_.find(id);
            if (it == recv_.end() || ended_) {
                continue;
            }
            stats_.slow_messages_stopped++;
            slow_message(it->second);
        }
        if (options_.write_timeout.count() == 0 || ended_) {
            return;
        }
        std::vector<int64_t> stuck;
        for (auto& [id, ss]: send_) {
            if (ss.kind != SendStream::Kind::CONTROL && !ss.shut && ss.acked < ss.end &&
                now - ss.progress_at >= options_.write_timeout) {
                stuck.push_back(id);
            }
        }
        for (int64_t id: stuck) {
            if (auto it = send_.find(id); it != send_.end() && !ended_) {
                stats_.write_timeouts++;
                write_timed_out(it->second);
            }
        }
    }

    // A message on `rs` stopped coming: the stream is stopped, and the
    // session learns what that ends.
    void slow_message(RecvStream& rs)
    {
        std::string text = fmt::format("HRPC: {} sent no byte of a message on stream {} for {} ms",
                                       peer_, rs.id, options_.message_timeout.count());
        trace("slow message on stream {}: delivered {} credited {} window {}, connection delivered {} extended {}",
              rs.id, rs.delivered, rs.credited, window_of(rs), conn_delivered_, conn_extended_);
        switch (rs.kind)
        {
            case RecvStream::Kind::CONTROL:
            case RecvStream::Kind::UNKNOWN:
                abort_connection(QuicCode::PROTOCOL_ERROR, text);
                return;
            case RecvStream::Kind::CALL:
                // Not delivered: no handler runs for it.
                stop_stream(rs, QuicCode::CANCELLED);
                return;
            case RecvStream::Kind::RETURN: {
                CallID call_id = rs.call_id;
                shut_call_stream(rs.id, QuicCode::CANCELLED);
                RecvStream::Item item;
                item.what = RecvStream::Item::What::CALL_FAILED;
                item.call_id = call_id;
                item.text = std::move(text);
                ready_.push_back(std::move(item));
                notify();
                return;
            }
            case RecvStream::Kind::CHANNEL: {
                RecvStream::Item item;
                item.what = RecvStream::Item::What::CHANNEL_FAILED;
                item.call_id = rs.call_id;
                item.code = rs.code;
                item.side = rs.remote_call ? ChannelSide::CONTEXT : ChannelSide::CALL;
                item.text = std::move(text);
                stop_stream(rs, QuicCode::CANCELLED);
                ready_.push_back(std::move(item));
                notify();
                return;
            }
        }
    }

    // A stream of this side that the peer takes nothing of for the write
    // timeout: reset; a call fails, a channel closes for the session.
    void write_timed_out(SendStream& s)
    {
        std::string text = fmt::format("HRPC: {} took no byte of stream {} for {} ms",
                                       peer_, s.id, options_.write_timeout.count());
        trace("write timeout on stream {}: sent {} acked {} end {}", s.id, s.sent, s.acked, s.end);
        if (s.kind == SendStream::Kind::CHANNEL)
        {
            CallID call_id = s.call_id;
            ChannelCode channel = s.code;
            reset_send(s, QuicCode::CANCELLED);
            MessageType type = local_call(call_id) ? MessageType::CONTEXT_CLOSE_OUTPUT_CHANNEL
                                                   : MessageType::CALL_CLOSE_OUTPUT_CHANNEL;
            RecvStream::Item item;
            item.message = header_only(type, call_id, channel);
            ready_.push_back(std::move(item));
            notify();
            return;
        }
        CallID call_id = s.call_id;
        bool ours = local_stream(s.id);
        shut_call_stream(s.id, QuicCode::CANCELLED);
        if (ours) {
            // Our CALL did not go: the call fails.
            RecvStream::Item item;
            item.what = RecvStream::Item::What::CALL_FAILED;
            item.call_id = call_id;
            item.text = std::move(text);
            ready_.push_back(std::move(item));
        }
        notify();
    }

    // Ends a call stream both ways with `c`: RESET_STREAM and STOP_SENDING,
    // which the peer answers with its own reset, so the stream closes.
    void shut_call_stream(int64_t id, QuicCode c)
    {
        if (ngtcp2_conn* cn = conn(); cn && !ended_) {
            ngtcp2_conn_shutdown_stream(cn, 0, id, code(c));
            kick();
        }
        if (auto s = send_.find(id); s != send_.end()) {
            s->second.shut = true;
            s->second.reset_here = true;
            s->second.drop();
        }
        if (auto r = recv_.find(id); r != recv_.end() && !r->second.dead) {
            RecvStream& rs = r->second;
            settle(rs);
            rs.dead = true;
            uint64_t held_budget = 0;
            for (auto& item: rs.waiting) {
                held_budget += item.budget;
            }
            rs.waiting.clear();
            if (rs.held) {
                rs.held = false;
                held_.erase(rs.id);
            }
            drop_message(rs);
            release_budget(held_budget);
        }
        notify();
    }

    // ---------------------------------------------------------------- the session's hooks

    // The session knows how many channel streams the peer may open for the
    // call: one that is open already for another channel is the peer's error.
    void declare_channels(CallID call_id, ChannelCode peer_channels)
    {
        auto it = calls_.find(call_id);
        if (it == calls_.end()) {
            return;
        }
        it->second.peer_channels = peer_channels;
        for (auto& [key, id]: recv_channels_) {
            if (key.call_id == call_id && key.code >= peer_channels) {
                abort_connection(QuicCode::STREAM_CREATION_ERROR,
                    fmt::format("channel stream {} is for channel {} of call {}, which declares {}",
                                id, key.code, call_id, peer_channels));
                return;
            }
        }
    }

    // The peer's call is not run (this side drains): its stream is reset
    // and stopped with HRPC_REFUSED, and so are its channel streams.
    bool refuse_call(CallID call_id)
    {
        auto it = calls_.find(call_id);
        if (it == calls_.end() || it->second.local) {
            return false;
        }
        CallRecord& call = it->second;
        call.refused = true;
        call.handler_done = true;
        stats_.refused_calls++;
        std::vector<int64_t> channels;
        for (auto& [key, id]: recv_channels_) {
            if (key.call_id == call_id) {
                channels.push_back(id);
            }
        }
        for (int64_t id: channels) {
            if (auto rs = recv_.find(id); rs != recv_.end()) {
                stop_stream(rs->second, QuicCode::REFUSED);
            }
        }
        shut_call_stream(static_cast<int64_t>(call_id), QuicCode::REFUSED);
        return true;
    }

    // The session ends for `reason`: the CONNECTION_CLOSE says so.
    void set_close_reason(ErrorCode reason)
    {
        switch (reason) {
            case ErrorCode::UNSUPPORTED: close_code_ = QuicCode::VERSION_ERROR; break;
            case ErrorCode::PARSE_ERROR: close_code_ = QuicCode::PROTOCOL_ERROR; break;
            case ErrorCode::CLOSED:
            case ErrorCode::IO:
            case ErrorCode::END_OF_FILE:
            case ErrorCode::REFUSED: break;
            default: close_code_ = QuicCode::INTERNAL_ERROR; break;
        }
    }

    void cancel_all(std::string_view reason)
    {
        if (ended_ && !end_reason_.empty()) {
            return;
        }
        ended_ = true;
        end_reason_ = std::string(reason);
        if (conn_)
        {
            ngtcp2_conn* c = conn_->conn();
            if (auto* client = dynamic_cast<quic::QuicClientConnection*>(conn_)) {
                tls_alert_ = client->tls_alert();
                orderly_ = client->closed_by_application() && client->close_error_code() == code(QuicCode::NO_ERROR);
                if (client->closed_by_application()) {
                    peer_code_ = client->close_error_code();
                }
            }
            else if (c && ngtcp2_conn_in_draining_period(c)) {
                const ngtcp2_ccerr* e = ngtcp2_conn_get_ccerr(c);
                orderly_ = e->type == NGTCP2_CCERR_TYPE_APPLICATION && e->error_code == code(QuicCode::NO_ERROR);
                if (e->type == NGTCP2_CCERR_TYPE_APPLICATION) {
                    peer_code_ = e->error_code;
                }
            }
        }
        notify();
    }

    void detach() noexcept
    {
        if (!ended_) {
            cancel_all("the connection closed");
        }
        conn_ = nullptr;
        notify();
    }

    // ---------------------------------------------------------------- the session's side

    Expected<RawMessagePtr> read()
    {
        while (true)
        {
            if (!ready_.empty())
            {
                RecvStream::Item item = std::move(ready_.front());
                ready_.pop_front();
                release_budget(item.budget);
                if (item.credit > 0) {
                    if (auto it = recv_.find(item.stream); it != recv_.end()) {
                        credit(it->second, item.credit);
                    }
                    else {
                        // The stream closed (its credit was settled then).
                    }
                }
                switch (item.what)
                {
                    case RecvStream::Item::What::MESSAGE:
                        trace("read type {} call {}", item.message.get()[4] & 0x3F,
                              wire::load_le<uint64_t>(item.message.get() + 8));
                        return std::move(item.message);
                    case RecvStream::Item::What::CALL_FAILED:
                        if (events_) {
                            events_->transport_call_failed(item.call_id, make_error(item.error, "{}", item.text).error());
                        }
                        continue;
                    case RecvStream::Item::What::CHANNEL_FAILED:
                        if (events_) {
                            events_->transport_channel_failed(item.call_id, item.code, item.side,
                                                              make_error(ErrorCode::CLOSED, "{}", item.text).error());
                        }
                        continue;
                }
            }
            if (failure_) {
                end_reported_ = true;
                return std::unexpected(st::error_copy(*failure_));
            }
            if (closed_) {
                return make_error(ErrorCode::CLOSED, "HRPC: the session with {} is closed", peer_);
            }
            if (ended_) {
                if (orderly_) {
                    end_reported_ = true;
                    return RawMessagePtr{nullptr, ::free};
                }
                end_reported_ = true;
                if (tls_alert_) {
                    return make_error(ErrorCode::TLS, "HRPC: {} refused the TLS handshake: alert {} ({})",
                                      peer_, tls_alert_, SSL_alert_desc_string_long(tls_alert_));
                }
                if (peer_code_ && *peer_code_ == code(QuicCode::VERSION_ERROR)) {
                    return make_error(ErrorCode::UNSUPPORTED,
                        "HRPC: {} refused this side's HRPC protocol version {} (HRPC_VERSION_ERROR)", peer_, PROTOCOL_VERSION.value());
                }
                return make_error(ErrorCode::CLOSED, "HRPC: the connection with {} ended: {}", peer_, end_reason_);
            }
            std::unique_lock<fibers::mutex> lock(mutex_);
            changed_.wait(lock);
        }
    }

    void consumed(CallID call_id, ChannelCode channel, uint64_t bytes)
    {
        auto key = recv_channels_.find(ChannelKey{call_id, channel});
        if (key == recv_channels_.end()) {
            return;
        }
        auto it = recv_.find(key->second);
        if (it != recv_.end()) {
            credit(it->second, bytes);
        }
    }

    // Everything sent has been acknowledged.
    bool flushed() const noexcept
    {
        for (auto& [id, s]: send_) {
            if (!s.shut && s.acked < s.end) {
                return false;
            }
        }
        return true;
    }

    void close_connection()
    {
        if (conn_ && !ended_) {
            conn_->close(code(close_code_), reason_of(close_code_));
        }
    }

    // The handshake completed: the peer's certificate, if this side's TLS
    // verified one, becomes the session's identity and names the peer in
    // messages ("quic 127.0.0.1:4433 node-3.cluster").
    void note_identity()
    {
        if (!conn_ || !conn_->ssl()) {
            return;
        }
        stats_.tls_resumed = SSL_session_reused(conn_->ssl()) == 1;
        if (auto* client = dynamic_cast<quic::QuicClientConnection*>(conn_)) {
            stats_.retries = client->stats().retries;
            stats_.ticket_offered = client->stats().ticket_offered;
            stats_.token_sent = client->stats().token_sent;
        }
        std::optional<quic::TlsPeerIdentity> id;
        {
            quic::SslCall call(&conn_->tls_stats());
            id = quic::tls_peer_identity(conn_->ssl());
        }
        if (!id) {
            return;
        }
        st::PeerIdentity identity;
        identity.subject = std::move(id->subject);
        identity.issuer = std::move(id->issuer);
        identity.names = std::move(id->names);
        identity.fingerprint = std::move(id->fingerprint);
        peer_ = conn_->peer_text() + " " + identity.display_name();
        identity_ = std::move(identity);
    }
};


App::~App() noexcept {
    core_->detach();
}

int App::start() noexcept {return core_->start();}

void App::handshake_completed() noexcept
{
    Core& c = *core_;
    c.note_identity();
    if (!c.slot_) {
        return;
    }
    ServerSlot& slot = *c.slot_;
    if (slot.stopping) {
        // The factory refuses connections from then on; this one ends with
        // the server's stop.
        return;
    }
    // The session of this connection, for new_session().
    auto session = make_server_session(core_, slot);
    c.session_made_ = true;
    slot.queue.push_back(session);
    std::erase_if(slot.cores, [](const std::weak_ptr<Core>& w) { return w.expired(); });
    slot.cores.push_back(core_);
    std::erase_if(slot.sessions, [](pool::WeakPtr<st::Session>& w) { return w.lock().is_null(); });
    slot.sessions.emplace_back(session);
    slot.changed.notify_all();
}

int App::recv_stream_data(uint32_t flags, int64_t stream_id, std::span<const uint8_t> data) noexcept {
    return core_->on_recv(flags, stream_id, data);
}
int App::acked_stream_data(int64_t stream_id, uint64_t bytes) noexcept {return core_->on_acked(stream_id, bytes);}
int App::stream_open(int64_t) noexcept {return 0;}
int App::stream_close(uint32_t flags, int64_t stream_id, uint64_t app_error_code) noexcept {
    return core_->on_close(flags, stream_id, app_error_code);
}
int App::stream_reset(int64_t stream_id, uint64_t, uint64_t app_error_code) noexcept {
    return core_->on_reset(stream_id, app_error_code);
}
int App::extend_max_stream_data(int64_t stream_id, uint64_t) noexcept
{
    Core& c = *core_;
    if (auto it = c.send_.find(stream_id); it != c.send_.end()) {
        it->second.blocked = false;
        c.enqueue(it->second);
    }
    c.notify();
    return 0;
}
int App::extend_max_local_streams(bool, uint64_t) noexcept {
    core_->notify();
    return 0;
}

ngtcp2_ssize App::next_data(int64_t& stream_id, bool& fin, ngtcp2_vec* vec, std::size_t veccnt) noexcept
{
    Core& c = *core_;
    stream_id = -1;
    fin = false;
    std::size_t scanned = 0, limit = c.write_queue_.size();
    while (!c.write_queue_.empty() && scanned++ < limit)
    {
        int64_t id = c.write_queue_.front();
        auto it = c.send_.find(id);
        if (it == c.send_.end()) {
            c.write_queue_.pop_front();
            continue;
        }
        SendStream& s = it->second;
        if (!s.pending() || s.blocked) {
            c.write_queue_.pop_front();
            s.queued = false;
            continue;
        }
        std::size_t n = s.unsent(vec, veccnt);
        uint64_t given = 0;
        for (std::size_t i = 0; i < n; i++) {
            given += vec[i].len;
        }
        stream_id = id;
        fin = s.fin && s.sent + given == s.end;
        // Call credit given back rides in this packet.
        c.flush_call_credit();
        return static_cast<ngtcp2_ssize>(n);
    }
    return 0;
}

int App::data_written(int64_t stream_id, uint64_t bytes) noexcept
{
    Core& c = *core_;
    auto it = c.send_.find(stream_id);
    if (it == c.send_.end()) {
        return 0;
    }
    SendStream& s = it->second;
    s.sent += bytes;
    if (bytes > 0) {
        s.progress_at = Clock::now();
    }
    if (s.fin && s.sent == s.end) {
        s.fin_sent = true;
    }
    // Round robin: a stream with more goes behind the others.
    if (!c.write_queue_.empty() && c.write_queue_.front() == stream_id) {
        c.write_queue_.pop_front();
        if (s.pending() && !s.blocked) {
            c.write_queue_.push_back(stream_id);
        }
        else {
            s.queued = false;
        }
    }
    c.notify();
    return 0;
}

int App::stream_blocked(int64_t stream_id) noexcept
{
    Core& c = *core_;
    if (auto it = c.send_.find(stream_id); it != c.send_.end()) {
        it->second.blocked = true;
    }
    return 0;
}

int App::stream_shut_wr(int64_t stream_id) noexcept {return core_->on_shut_wr(stream_id);}

bool App::idle() const noexcept
{
    const Core& c = *core_;
    return c.calls_.empty() && c.send_.size() <= 1 && c.recv_.size() <= 1;
}

void App::check_deadlines(Clock::time_point now) noexcept {core_->check_deadlines(now);}

// The server's stop drains the sessions itself (QuicServerImpl::stop()): a
// connection is done when its session has closed and what it sent is
// acknowledged, or when it never got a session.
bool App::drained() const noexcept
{
    const Core& c = *core_;
    return !c.session_made_ || c.ended_ || (c.closed_ && c.flushed());
}

void App::cancel_all(std::string_view reason) noexcept {core_->cancel_all(reason);}


// The client's connection and what keeps it: the application before the
// connection (the connection uses it until it is gone).
struct ClientLink {
    std::shared_ptr<Core> core;
    std::unique_ptr<App> app;
    std::unique_ptr<quic::QuicClientConnection> connection;

    ~ClientLink() noexcept {
        connection.reset();
        app.reset();
    }
};


class QuicMessageProvider final: public st::MessageProvider {
    std::shared_ptr<Core> core_;
    std::shared_ptr<ClientLink> link_;      // the client's

public:
    QuicMessageProvider(std::shared_ptr<Core> core, std::shared_ptr<ClientLink> link) noexcept:
        core_(std::move(core)), link_(std::move(link))
    {}

    ~QuicMessageProvider() noexcept override
    {
        if (!core_->closed_) {
            (void)close();
        }
    }

    const Core& core() const noexcept {return *core_;}

    bool needs_session_id() override {return false;}
    U8String peer() override {return U8String(core_->peer_);}
    // Closed here, or ended with nothing left for read_message() to give:
    // the session's loop reads what is queued, then the end or the failure.
    bool is_closed() override {
        const Core& c = *core_;
        return c.closed_ || (c.ended_ && c.ready_.empty() && c.end_reported_);
    }
    bool has_channel_flow_control() override {return true;}
    void set_events(st::TransportEvents* events) override {core_->events_ = events;}
    Optional<st::PeerIdentity> peer_identity() override {
        return core_->identity_ ? Optional<st::PeerIdentity>(*core_->identity_) : Optional<st::PeerIdentity>{};
    }

    Expected<RawMessagePtr> read_message() override {return core_->read();}

    Expected<void> write_message(const MessageHeader& header, const uint8_t* data) override
    {
        // A copy into a buffer of its own: write() keeps what it sends.
        auto buffer = allocate_system<uint8_t>(header.message_size());
        std::memcpy(buffer.get(), data, header.message_size());
        return core_->write(header, st::MessageBuffer(std::move(buffer)));
    }

    Expected<void> write_message(const MessageHeader& header, st::MessageBuffer&& buffer) override {
        return core_->write(header, std::move(buffer));
    }

    Expected<Optional<CallID>> new_call_id() override
    {
        LOGOS_TRY(int64_t id, core_->open_stream(true, "opening a call"));
        core_->new_send(id, SendStream::Kind::CALL, static_cast<CallID>(id), 0);
        core_->calls_[static_cast<CallID>(id)].local = true;
        return Optional<CallID>(static_cast<CallID>(id));
    }

    void consumed(CallID call_id, ChannelCode code, ChannelSide, uint64_t bytes) override {
        core_->consumed(call_id, code, bytes);
    }

    void declare_channels(CallID call_id, ChannelSide, ChannelCode peer_channels) override {
        core_->declare_channels(call_id, peer_channels);
    }

    bool refuse_call(CallID call_id) override {
        return core_->refuse_call(call_id);
    }

    void set_close_reason(ErrorCode reason) override {
        core_->set_close_reason(reason);
    }

    Expected<void> close() override
    {
        Core& c = *core_;
        if (c.closed_) {
            return {};
        }
        c.closed_ = true;
        c.notify();
        if (c.ended_ || !c.conn_) {
            return {};
        }
        if (c.flushed() || c.options_.linger.count() == 0) {
            c.close_connection();
            return {};
        }
        // The data in flight is acknowledged first, for at most the linger.
        fibers::fiber([core = core_, link = link_]() mutable {
            auto until = fibers::detail::deadline_after(core->options_.linger);
            std::unique_lock<fibers::mutex> lock(core->mutex_);
            while (core->conn_ && !core->ended_ && !core->flushed() && Clock::now() < until) {
                core->changed_.wait_until(lock, until);
            }
            lock.unlock();
            core->close_connection();
            // Here, not with the lambda: a finished fiber's lambda is
            // destroyed by the next fiber to run, which may be one of the
            // connection's own, and the connection joins those.
            link.reset();
        }).detach();
        return {};
    }
};


ProtocolConfig protocol_config(const QuicSessionOptions& options)
{
    ProtocolConfig config(memoria::hrpc::detail::make_root_record(3));
    config.set_channel_buffer_size(options.channel_window_bytes);
    config.set_max_channels_per_call(options.max_channels_per_call);
    config.set_max_message_bytes(options.max_message_bytes);
    return config;
}

PoolSharedPtr<st::Session> make_session(const std::shared_ptr<Core>& core, std::shared_ptr<ClientLink> link,
                                        const PoolSharedPtr<st::EndpointRepository>& endpoints, SessionSide side)
{
    auto provider = make_pooled<QuicMessageProvider>(core, std::move(link));
    return PoolSharedPtr<st::Session>(make_pooled<ReactorHRPCSession>(
        endpoints, PoolSharedPtr<st::MessageProvider>(provider), protocol_config(core->options_), side));
}

PoolSharedPtr<st::Session> make_server_session(const std::shared_ptr<Core>& core, ServerSlot& slot)
{
    return make_session(core, nullptr, slot.endpoints, SessionSide::SERVER);
}

quic::QuicApplicationEntry server_entry(const QuicSessionOptions& options, std::function<ServerSlot*()> slot)
{
    return {quic_application_info(options), [options, slot](quic::QuicConnection& c) -> std::unique_ptr<quic::QuicApplication> {
        ServerSlot* s = slot();
        if (!s || s->stopping) {
            return nullptr;
        }
        auto core = std::make_shared<Core>(options, true);
        core->conn_ = &c;
        core->peer_ = c.peer_text();
        core->slot_ = s;
        return std::make_unique<App>(std::move(core));
    }};
}


class SharedPortImpl final: public QuicSharedPort {
public:
    QuicSessionOptions options;
    // One slot per CPU, each written and read on its own CPU.
    std::vector<ServerSlot*> slots;

    explicit SharedPortImpl(const QuicSessionOptions& o): options(o), slots(engine().cpu_num(), nullptr) {}

    quic::QuicApplicationEntry application() override
    {
        return server_entry(options, [this]() -> ServerSlot* {
            int cpu = engine().cpu();
            return cpu < static_cast<int>(slots.size()) ? slots[cpu] : nullptr;
        });
    }
};


class QuicServerImpl final: public QuicServer {
    QuicServerConfig config_;
    ServerSlot slot_;
    std::shared_ptr<SharedPortImpl> shared_;
    std::unique_ptr<quic::QuicServer> server_;
    bool listening_{false};
    int cpu_{-1};

public:
    QuicServerImpl(QuicServerConfig config, const PoolSharedPtr<st::EndpointRepository>& endpoints,
                   std::shared_ptr<SharedPortImpl> shared):
        config_(std::move(config)), shared_(std::move(shared))
    {
        slot_.endpoints = endpoints;
        slot_.options = shared_ ? shared_->options : config_.session;
    }

    ~QuicServerImpl() noexcept override {
        (void)stop(std::chrono::milliseconds(0));
    }

    Expected<void> listen() override
    {
        if (listening_) {
            return make_error(ErrorCode::INVALID_ARGUMENT, "HRPC: the QUIC server listens already");
        }
        cpu_ = engine().cpu();
        if (shared_)
        {
            if (shared_->slots[cpu_]) {
                return make_error(ErrorCode::INVALID_ARGUMENT, "HRPC: the shared QUIC port has a server on CPU {} already", cpu_);
            }
            shared_->slots[cpu_] = &slot_;
            listening_ = true;
            return {};
        }
        quic::QuicRegistry registry;
        ServerSlot* slot = &slot_;
        LOGOS_TRY_VOID(registry.add(server_entry(slot_.options, [slot] { return slot; })));
        quic::QuicConfig qc = config_.quic;
        if (qc.protocol == "QUIC") {
            qc.protocol = "HRPC over QUIC";
        }
        std::shared_ptr<quic::QuicRouter> router;
        if (!config_.secret.empty()) {
            MEMORIA_TRY_CONTEXT(router, quic::QuicRouter::make(config_.secret, engine().cpu_num()),
                "HRPC: starting a QUIC server on {}:{}", config_.quic.address, config_.quic.port);
        }
        MEMORIA_TRY_CONTEXT(server_, quic::QuicServer::start(std::move(qc), std::move(registry), {}, std::move(router)),
            "HRPC: starting a QUIC server on {}:{}", config_.quic.address, config_.quic.port);
        listening_ = true;
        return {};
    }

    Expected<PoolSharedPtr<st::Session>> new_session() override
    {
        std::unique_lock<fibers::mutex> lock(slot_.mutex);
        while (slot_.queue.empty() && !slot_.stopping) {
            slot_.changed.wait(lock);
        }
        if (slot_.queue.empty()) {
            return make_error(ErrorCode::CLOSED, "HRPC: the QUIC server is stopping");
        }
        auto session = std::move(slot_.queue.front());
        slot_.queue.pop_front();
        return session;
    }

    uint16_t port() const override {return server_ ? server_->port() : 0;}

    quic::QuicStats stats() const override {return server_ ? server_->stats() : quic::QuicStats{};}

    Expected<void> stop(std::chrono::milliseconds drain) override
    {
        if (slot_.stopping) {
            return {};
        }
        slot_.stopping = true;
        slot_.changed.notify_all();
        // Sessions nobody took: nothing of theirs runs.
        auto queued = std::move(slot_.queue);
        slot_.queue.clear();
        for (auto& session: queued) {
            (void)session->close();
        }
        // The others drain: SESSION_DRAIN, new calls refused, running ones
        // finish; after `drain` they are closed.
        std::vector<PoolSharedPtr<st::Session>> live;
        for (auto& weak: slot_.sessions) {
            if (auto session = weak.lock(); !session.is_null()) {
                live.push_back(session);
            }
        }
        slot_.sessions.clear();
        drain_sessions(live, drain);
        if (shared_ && cpu_ >= 0 && shared_->slots[cpu_] == &slot_)
        {
            shared_->slots[cpu_] = nullptr;
            // The connections of this CPU's sessions close, once what they
            // sent is acknowledged (the linger of each session's close).
            for (auto& weak: slot_.cores) {
                if (auto core = weak.lock()) {
                    if (!core->closed_) {
                        core->close_connection();
                    }
                    core->slot_ = nullptr;
                }
            }
        }
        for (auto& weak: slot_.cores) {
            if (auto core = weak.lock()) {
                core->slot_ = nullptr;
            }
        }
        slot_.cores.clear();
        if (!server_) {
            return {};
        }
        // The closed sessions' data is acknowledged within their linger.
        auto stopped = server_->stop(std::min(drain, slot_.options.linger));
        server_.reset();
        return stopped;
    }
};

}


std::string_view quic_code_name(uint64_t c) noexcept
{
    switch (static_cast<QuicCode>(c)) {
        case QuicCode::NO_ERROR:                return "HRPC_NO_ERROR";
        case QuicCode::INTERNAL_ERROR:          return "HRPC_INTERNAL_ERROR";
        case QuicCode::PROTOCOL_ERROR:          return "HRPC_PROTOCOL_ERROR";
        case QuicCode::VERSION_ERROR:           return "HRPC_VERSION_ERROR";
        case QuicCode::CANCELLED:               return "HRPC_CANCELLED";
        case QuicCode::CHANNEL_CLOSED:          return "HRPC_CHANNEL_CLOSED";
        case QuicCode::STREAM_CREATION_ERROR:   return "HRPC_STREAM_CREATION_ERROR";
        case QuicCode::REFUSED:                 return "HRPC_REFUSED";
        case QuicCode::EXCESSIVE_LOAD:          return "HRPC_EXCESSIVE_LOAD";
        case QuicCode::MESSAGE_TOO_LARGE:       return "HRPC_MESSAGE_TOO_LARGE";
    }
    return "unknown error code";
}

quic::QuicApplicationInfo quic_application_info(const QuicSessionOptions& options)
{
    quic::QuicApplicationInfo info;
    info.alpn = std::string(HRPC_QUIC_ALPN);
    info.params.max_streams_bidi = options.max_concurrent_calls;
    info.params.max_streams_uni = options.max_channel_streams;
    info.params.max_stream_data_bidi_local = options.call_window_bytes;
    info.params.max_stream_data_bidi_remote = options.call_window_bytes;
    info.params.max_stream_data_uni = options.channel_window_bytes;
    info.params.max_data = options.connection_window();
    // An ACK goes with the next packet written: after the writer's yield
    // (QuicConnection::settle_before_write()) that is the packet of the
    // response or of the next call, so a call costs one packet each way
    // (docs/hrpc-quic.md, step 11).
    info.params.max_ack_delay = options.max_ack_delay.count() * NGTCP2_MICROSECONDS;
    info.settle_writes = true;
    info.no_error_code = code(QuicCode::NO_ERROR);
    info.excessive_load_code = code(QuicCode::EXCESSIVE_LOAD);
    info.error_names = quic_code_name;
    // The windows hold: auto-tuning never grows a window past its initial
    // size (docs/hrpc-quic.md, "Channel flow control on stream credit").
    info.max_stream_window = std::min(options.channel_window_bytes, options.call_window_bytes);
    info.max_connection_window = options.connection_window();
    return info;
}

std::optional<QuicSessionStats> quic_session_stats(const PoolSharedPtr<st::Session>& session)
{
    auto* impl = dynamic_cast<st::HRPCSessionImpl*>(session.get());
    if (!impl) {
        return std::nullopt;
    }
    auto* provider = dynamic_cast<QuicMessageProvider*>(impl->provider().get());
    if (!provider) {
        return std::nullopt;
    }
    return provider->core().stats_;
}

std::shared_ptr<QuicSharedPort> QuicSharedPort::make(const QuicSessionOptions& options) {
    return std::make_shared<SharedPortImpl>(options);
}

Expected<PoolSharedPtr<QuicServer>> make_quic_server(
    QuicServerConfig config,
    const PoolSharedPtr<st::EndpointRepository>& endpoints,
    std::shared_ptr<QuicSharedPort> shared
)
{
    std::shared_ptr<SharedPortImpl> port;
    if (shared) {
        port = std::dynamic_pointer_cast<SharedPortImpl>(shared);
        if (!port) {
            return make_error(ErrorCode::INVALID_ARGUMENT, "HRPC: a shared QUIC port of another kind");
        }
    }
    return PoolSharedPtr<QuicServer>(make_pooled<QuicServerImpl>(std::move(config), endpoints, std::move(port)));
}

Expected<PoolSharedPtr<st::Session>> open_quic_session(
    QuicClientOptions options,
    const PoolSharedPtr<st::EndpointRepository>& endpoints
)
{
    if (options.quic.keep_alive.count() == 0 && options.quic.idle_timeout.count() > 0) {
        options.quic.keep_alive = options.quic.idle_timeout / 2;
    }
    if (options.quic.protocol == "QUIC") {
        options.quic.protocol = "HRPC over QUIC";
    }
    // A cluster peer with a certificate learns at once whether the server
    // took it (a TLS 1.3 client completes before the server has checked).
    if (options.quic.tls && options.quic.tls->has_certificate()) {
        options.quic.wait_confirmed = true;
    }
    auto link = std::make_shared<ClientLink>();
    link->core = std::make_shared<Core>(options.session, false);
    link->app = std::make_unique<App>(link->core);
    MEMORIA_TRY_CONTEXT(link->connection,
        quic::QuicClientConnection::start(options.address, options.port, std::move(options.quic),
                                          quic_application_info(options.session), *link->app),
        "HRPC: connecting to quic {}:{}", options.address, options.port);
    Core& core = *link->core;
    core.conn_ = link->connection.get();
    if (core.peer_.empty()) {
        core.peer_ = link->connection->peer_text();
    }
    MEMORIA_TRY_VOID_CONTEXT(link->connection->wait_connected(), "HRPC: connecting to {}", core.peer_);

    // The held streams' deadlines: the client has no server timer.
    fibers::fiber([core = link->core] {
        while (!core->ended_) {
            std::unique_lock<fibers::mutex> lock(core->mutex_);
            core->changed_.wait_for(lock, 100ms);
            lock.unlock();
            core->check_deadlines(Clock::now());
        }
    }).detach();

    std::shared_ptr<Core> c = link->core;
    return make_session(c, std::move(link), endpoints, SessionSide::CLIENT);
}

}
