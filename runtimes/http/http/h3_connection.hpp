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

// The server side of HTTP/3 (docs/http-design.md, "HTTP/3"): HTTP/3 as an
// application on a QUIC connection of QuicLib, with its request streams.
// Private to the library.

#include "h3_common.hpp"
#include "out_queue.hpp"
#include "server_core.hpp"

#include <memoria/quic/endpoint.hpp>

#include <memoria/fibers/condition_variable.hpp>
#include <memoria/fibers/fiber.hpp>
#include <memoria/fibers/mutex.hpp>

#include <chrono>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace memoria::http {

class Http3Application;

// The QUIC endpoint configuration and the application registry of a
// Server's HTTP/3 port: "h3" first (the default), then
// Http3Config::applications.
quic::QuicConfig h3_quic_config(const ServerConfig& config, uint16_t port);
Expected<quic::QuicRegistry> h3_registry(ServerCore& core);


// One request stream: the request as nghttp3 delivers it, the body between
// the connection and the handler, the response between the handler and
// nghttp3, which keeps pointers into it until the client acknowledges them.
// A session route's stream is a SessionStream.
class H3Stream final: public SessionStream {
    using Clock = std::chrono::steady_clock;

    Http3Application& c_;
    int64_t id_;
    H3Stream* prev_{};
    H3Stream* next_{};

    Request request_;
    std::size_t header_bytes_{0};
    uint32_t field_count_{0};
    bool in_trailers_{false};
    bool head_too_large_{false};
    bool headers_done_{false};
    uint32_t authority_offset_{0};
    uint32_t authority_size_{0};
    bool has_authority_{false};
    bool has_host_{false};
    Routes::Match match_;

    bool open_{true};                   // the QUIC stream is open
    bool handler_running_{false};
    bool credit_returned_{false};       // MAX_STREAMS was extended for it
    bool remote_closed_{false};         // the request ended (FIN)
    bool reset_{false};                 // cancelled before the exchange completed
    bool cancel_counted_{false};        // against the reset budget
    std::string reset_reason_;
    bool session_{false};               // of a session route
    std::function<void()> observer_;

    // The body: received and not taken (bounded by the stream's window), and
    // the piece the handler has.
    std::string in_pending_;
    std::string in_current_;
    uint64_t body_bytes_{0};
    uint64_t body_limit_{0};
    bool body_too_large_{false};
    bool discard_{false};               // what arrives is dropped (and its window given back)

    // The response: chunks nghttp3 reads from `send_chunk_`/`send_pos_` on
    // and that leave the front once acknowledged.
    bool response_started_{false};
    bool response_finished_{false};
    bool no_body_{false};
    std::optional<uint64_t> length_;
    uint64_t written_{0};
    std::deque<OutChunk> out_;
    std::size_t send_chunk_{0};
    std::size_t send_pos_{0};
    std::size_t acked_pos_{0};          // in out_.front()
    uint64_t out_bytes_{0};             // in out_, sent or not, until acknowledged
    bool out_eof_{false};
    bool blocked_{false};               // read_data said WOULDBLOCK
    bool eof_given_{false};
    Headers trailers_;

    Clock::time_point header_deadline_{Clock::time_point::max()};
    Clock::time_point body_deadline_{Clock::time_point::max()};
    Clock::time_point stall_deadline_{Clock::time_point::max()};
    fibers::condition_variable cv_;

    friend class Http3Application;

public:
    H3Stream(Http3Application& connection, int64_t id);
    ~H3Stream() noexcept override;

    H3Stream(const H3Stream&) = delete;
    H3Stream& operator=(const H3Stream&) = delete;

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
    std::string_view protocol() const noexcept override {return "h3";}
    std::string address() const override;
    int64_t stream_id() const noexcept override {return id_;}
    [[nodiscard]] Expected<void> write_owned(OwnedBytes bytes) override;
    void set_observer(std::function<void()> observer) override {observer_ = std::move(observer);}
    bool draining() const noexcept override;
    bool is_reset() const noexcept override {return reset_;}
    void close_now() noexcept override;

private:
    Unexpected closed_error() const;
    // The checks before a body write; false: nothing to write.
    Expected<bool> can_write(std::size_t size);
    // After a body write: blocks while too much is unacknowledged.
    Expected<void> wrote();
    void signal() noexcept {
        if (observer_) {
            observer_();
        }
    }
    Expected<void> respond(Response&& response);
    Expected<void> submit_head(int status, const Headers& headers, std::optional<uint64_t> length);
    void wake() noexcept {cv_.notify_all();}
    void resume() noexcept;
    uint64_t unsent() const noexcept;

    static nghttp3_ssize read_data(nghttp3_conn* conn, int64_t stream_id, nghttp3_vec* vec, std::size_t veccnt,
                                   uint32_t* pflags, void* conn_user_data, void* stream_user_data);
    void acked(uint64_t bytes) noexcept;
};


// HTTP/3 on one QUIC connection (QuicLib's QuicServerConnection, which
// owns it): the nghttp3 connection, its request streams and their handler
// fibers. The connection's callbacks come here without a fiber switch, and
// its write loop takes nghttp3's stream data through next_data(). Each
// request stream has a handler fiber, bounded by the client's stream credit.
class Http3Application final: public quic::QuicApplication {
    using Clock = std::chrono::steady_clock;

    quic::QuicServerConnection& q_;
    ServerCore& server_;
    const ServerConfig& config_;
    const Http3Config& h3config_;

    nghttp3_mem mem_;
    nghttp3_conn* h3_{};

    bool final_goaway_{false};
    fibers::mutex mutex_;
    fibers::condition_variable handlers_cv_;

    H3Stream* first_stream_{};
    uint32_t open_streams_{0};
    uint32_t live_handlers_{0};         // of requests and sessions
    uint32_t live_sessions_{0};

    Clock::time_point drain_deadline_{Clock::time_point::max()};

    friend class H3Stream;

public:
    Http3Application(quic::QuicServerConnection& connection, ServerCore& server);
    ~Http3Application() noexcept override;

    Http3Application(const Http3Application&) = delete;
    Http3Application& operator=(const Http3Application&) = delete;

    // QuicApplication
    int start() noexcept override;
    int recv_stream_data(uint32_t flags, int64_t stream_id, std::span<const uint8_t> data) noexcept override;
    int acked_stream_data(int64_t stream_id, uint64_t bytes) noexcept override;
    int stream_close(uint32_t flags, int64_t stream_id, uint64_t app_error_code) noexcept override;
    int stream_reset(int64_t stream_id, uint64_t final_size, uint64_t app_error_code) noexcept override;
    int stream_stop_sending(int64_t stream_id, uint64_t app_error_code) noexcept override;
    int extend_max_stream_data(int64_t stream_id, uint64_t max_data) noexcept override;
    int extend_max_remote_streams(bool bidi, uint64_t max_streams) noexcept override;
    ngtcp2_ssize next_data(int64_t& stream_id, bool& fin, ngtcp2_vec* vec, std::size_t veccnt) noexcept override;
    int data_written(int64_t stream_id, uint64_t bytes) noexcept override;
    int stream_blocked(int64_t stream_id) noexcept override;
    int stream_shut_wr(int64_t stream_id) noexcept override;
    bool idle() const noexcept override {return open_streams_ == 0 && live_handlers_ == 0;}
    void check_deadlines(Clock::time_point now) noexcept override;
    void drain() noexcept override;
    bool drained() const noexcept override;
    Clock::time_point deadline() const noexcept override {return drain_deadline_;}
    void on_deadline(Clock::time_point now) noexcept override;
    void cancel_all(std::string_view reason) noexcept override;
    void wait_handlers() override;

private:
    void kick() noexcept {q_.kick();}

    void submit_final_goaway() noexcept;
    void reset_stream(H3Stream& s, uint64_t code, std::string reason) noexcept;
    // ngtcp2's keep-alive PINGs while sessions run (SessionConfig::keepalive).
    void set_keepalive() noexcept;

    H3Stream* stream_of(int64_t id) noexcept;
    void link(H3Stream* s) noexcept;
    void unlink(H3Stream* s) noexcept;
    void release(H3Stream* s) noexcept;     // deletes it once the QUIC stream and the handler are done
    void return_credit(H3Stream& s) noexcept;
    void dispatch(H3Stream& s) noexcept;
    void serve_stream(H3Stream& s);
    void finish_stream(H3Stream& s, Expected<void> result);
    void consume(int64_t id, std::size_t bytes) noexcept;
    void stream_cancelled(int64_t id, std::string_view why) noexcept;
    // The client abandoned a stream: counted against Http3Config::reset_*;
    // false when the budget is spent (the connection closes).
    bool peer_cancelled(int64_t id, std::string_view why) noexcept;

    static Http3Application& self(void* ud) noexcept {return *static_cast<Http3Application*>(ud);}
    static const nghttp3_callbacks& http_callbacks() noexcept;
};

}
