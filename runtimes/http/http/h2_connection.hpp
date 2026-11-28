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

// The server side of one HTTP/2 connection (docs/http-design.md, "HTTP/2").
// Private to the library.

#include "h2_common.hpp"
#include "out_queue.hpp"
#include "server_core.hpp"

#include <memoria/http/stream.hpp>

#include <memoria/fibers/condition_variable.hpp>
#include <memoria/fibers/mutex.hpp>

#include <nghttp2/nghttp2.h>

#include <array>
#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace memoria::http {

class H2Connection;

// One request stream: its request as nghttp2 delivers it, the body between
// the reader fiber and the handler, the response between the handler and the
// writer fiber. It lives while nghttp2 has the stream open or its handler
// runs, whichever is longer. A session route's stream is a SessionStream.
class H2Stream final: public SessionStream {
    using Clock = std::chrono::steady_clock;

    H2Connection& c_;
    int32_t id_;
    H2Stream* prev_{};
    H2Stream* next_{};

    Request request_;
    std::size_t header_bytes_{0};       // RFC 9113 6.5.2: name + value + 32 per field
    uint32_t field_count_{0};
    bool in_trailers_{false};
    bool head_too_large_{false};
    bool headers_done_{false};
    uint32_t authority_offset_{0};
    uint32_t authority_size_{0};
    bool has_authority_{false};
    bool has_host_{false};
    Routes::Match match_;

    bool open_{true};                   // nghttp2 has it
    bool handler_running_{false};
    bool remote_closed_{false};         // END_STREAM from the client
    bool reset_by_client_{false};
    bool reset_{false};                 // closed before the exchange completed
    std::string reset_reason_;
    bool session_{false};               // of a session route
    std::function<void()> observer_;

    // The body: received, not consumed (bounded by the stream's window), and
    // the piece the handler has.
    std::string in_pending_;
    std::string in_current_;
    uint64_t body_bytes_{0};
    uint64_t body_limit_{0};
    bool body_too_large_{false};
    bool discard_{false};               // drop what arrives (consumed at once)

    // The response.
    bool response_started_{false};
    bool response_finished_{false};
    bool no_body_{false};
    std::optional<uint64_t> length_;
    uint64_t written_{0};
    OutQueue out_;
    bool out_eof_{false};
    bool deferred_{false};
    bool end_sent_{false};
    Headers trailers_;

    Clock::time_point body_deadline_{Clock::time_point::max()};
    Clock::time_point stall_deadline_{Clock::time_point::max()};
    fibers::condition_variable cv_;

    friend class H2Connection;

public:
    H2Stream(H2Connection& connection, int32_t id);
    ~H2Stream() noexcept override;

    H2Stream(const H2Stream&) = delete;
    H2Stream& operator=(const H2Stream&) = delete;

    // BodyReader
    [[nodiscard]] Expected<std::span<const uint8_t>> read() override;

    // ResponseWriter
    [[nodiscard]] Expected<void> start(int status, const Headers& headers, std::optional<uint64_t> content_length) override;
    [[nodiscard]] Expected<void> write(std::string_view data) override;
    [[nodiscard]] Expected<void> flush() override;
    [[nodiscard]] Expected<void> finish(const Headers& trailers) override;
    bool started() const noexcept override {return response_started_;}
    bool finished() const noexcept override {return response_finished_;}

    // SessionStream
    std::string_view protocol() const noexcept override;
    std::string address() const override;
    int64_t stream_id() const noexcept override {return id_;}
    [[nodiscard]] Expected<void> write_owned(OwnedBytes bytes) override;
    void set_observer(std::function<void()> observer) override {observer_ = std::move(observer);}
    bool draining() const noexcept override;
    bool is_reset() const noexcept override {return reset_;}
    void close_now() noexcept override;

private:
    std::size_t out_size() const noexcept {return out_.size();}
    // The checks before a body write; false: nothing to write.
    Expected<bool> can_write(std::size_t size);
    // After a body write: wakes the writer, then blocks while the buffer is full.
    Expected<void> wrote();
    void signal() noexcept {
        if (observer_) {
            observer_();
        }
    }
    Unexpected closed_error() const;
    // A response with its whole body; the body is moved.
    Expected<void> respond(Response&& response);
    Expected<void> submit_head(int status, const Headers& headers, std::optional<uint64_t> length);
    void wake() noexcept {cv_.notify_all();}

    // nghttp2's data source for the response body (the writer fiber).
    static nghttp2_ssize read_body(nghttp2_session* session, int32_t stream_id, uint8_t* buf, std::size_t length,
                                   uint32_t* data_flags, nghttp2_data_source* source, void* user_data);
};


class H2Connection final: public Connection {
    using Clock = std::chrono::steady_clock;

    ServerCore& server_;
    const ServerConfig& config_;
    Stream& stream_;
    TlsStream* tls_;
    std::vector<uint8_t> preread_;

    H2Memory memory_;
    nghttp2_session* session_{};
    std::unique_ptr<uint8_t[]> in_;
    std::size_t in_capacity_;

    fibers::mutex mutex_;
    fibers::condition_variable writer_cv_;
    fibers::condition_variable handlers_cv_;
    bool kick_{false};

    H2Stream* first_stream_{};
    uint32_t open_streams_{0};
    uint32_t live_handlers_{0};         // of requests and sessions
    uint32_t live_sessions_{0};
    bool had_request_{false};

    bool reader_done_{false};
    bool writer_done_{false};           // the output ended; the reader lingers
    bool session_failed_{false};        // the session ends: drop what arrives
    bool fatal_{false};                 // nghttp2 failed: no call but nghttp2_session_del
    uint32_t fatal_code_{0};
    bool aborted_{false};
    bool timed_out_{false};
    bool draining_{false};
    bool final_goaway_{false};

    Clock::time_point header_deadline_{Clock::time_point::max()};
    Clock::time_point block_deadline_{Clock::time_point::max()};     // a header block in pieces
    Clock::time_point idle_deadline_{Clock::time_point::max()};
    Clock::time_point write_deadline_{Clock::time_point::max()};
    Clock::time_point linger_deadline_{Clock::time_point::max()};
    Clock::time_point drain_deadline_{Clock::time_point::max()};
    // Sessions' keep-alive: when bytes last came, and the ACK a PING waits for.
    Clock::time_point last_read_{};
    Clock::time_point ping_deadline_{Clock::time_point::max()};

    // Streams that ended lately, for what comes on them after (nghttp2
    // keeps none).
    enum class Ended: uint8_t {BY_CLIENT, BY_SERVER, NEVER_OPENED, UNKNOWN};
    struct EndedStream {
        int32_t id{0};
        bool by_client{false};
    };
    std::array<EndedStream, 128> ended_{};
    std::size_t ended_count_{0};
    int32_t ended_floor_{0};
    int32_t max_client_stream_{0};
    uint32_t violation_{0};

    // Where the incoming bytes are in the frame sequence (feed()).
    struct FrameScan {
        std::size_t magic_left{24};
        uint8_t head[9]{};
        std::size_t head_size{0};
        std::size_t skip{0};
        uint8_t type{0};
        int32_t stream{0};
        uint8_t payload[4]{};
        std::size_t payload_size{0};
    };
    FrameScan scan_;

    TokenBucket control_;           // PING and SETTINGS
    TokenBucket resets_;            // RST_STREAM
    std::size_t budget_bytes_{0};
    uint32_t budget_requests_{0};
    uint64_t budget_switches_{0};

    friend class H2Stream;

public:
    // `tls` is the stream if it is TLS (after the handshake); `preread`, the
    // bytes the server read to tell HTTP/1.1 from HTTP/2 (the preface).
    H2Connection(ServerCore& server, Stream& stream, TlsStream* tls, std::span<const uint8_t> preread);
    ~H2Connection() noexcept override;

    H2Connection(const H2Connection&) = delete;
    H2Connection& operator=(const H2Connection&) = delete;

    // Serves streams until the connection ends, then closes it.
    void run();

    // Connection
    void check_deadlines(Clock::time_point now) noexcept override;
    void drain() noexcept override;
    void abort() noexcept override;

private:
    Expected<void> init_session();
    Expected<void> reader_loop();
    Expected<void> writer_loop();
    Expected<void> feed(const uint8_t* data, std::size_t size);
    Expected<void> recv(const uint8_t* data, std::size_t size);
    void fatal(uint32_t code, std::string_view why) noexcept;
    void kick() noexcept;
    void account(std::size_t bytes);
    void submit_final_goaway() noexcept;
    void fail_session(uint32_t code) noexcept;
    void reset_stream(H2Stream& s, uint32_t code, std::string reason) noexcept;
    void cancel_all(std::string_view reason) noexcept;
    void wait_handlers();
    void keepalive(Clock::time_point now) noexcept;

    H2Stream* stream_of(int32_t id) noexcept;
    void link(H2Stream* s) noexcept;
    void unlink(H2Stream* s) noexcept;
    void release(H2Stream* s) noexcept;     // deletes it if nghttp2 and the handler are done with it
    void dispatch(H2Stream& s) noexcept;
    void serve_stream(H2Stream& s);
    void finish_stream(H2Stream& s, Expected<void> result);
    void consume(H2Stream& s, std::size_t bytes) noexcept;
    Ended ended(int32_t id) const noexcept;
    void remember_ended(int32_t id, bool by_client) noexcept;

    static H2Connection& self(void* ud) noexcept {return *static_cast<H2Connection*>(ud);}
    static int on_begin_frame(nghttp2_session* session, const nghttp2_frame_hd* hd, void* ud);
    static int on_begin_headers(nghttp2_session* session, const nghttp2_frame* frame, void* ud);
    static int on_header(nghttp2_session* session, const nghttp2_frame* frame, const uint8_t* name, std::size_t namelen,
                         const uint8_t* value, std::size_t valuelen, uint8_t flags, void* ud);
    static int on_frame_recv(nghttp2_session* session, const nghttp2_frame* frame, void* ud);
    static int on_data_chunk_recv(nghttp2_session* session, uint8_t flags, int32_t stream_id, const uint8_t* data,
                                  std::size_t len, void* ud);
    static int on_frame_send(nghttp2_session* session, const nghttp2_frame* frame, void* ud);
    static int on_stream_close(nghttp2_session* session, int32_t stream_id, uint32_t error_code, void* ud);
};

}
