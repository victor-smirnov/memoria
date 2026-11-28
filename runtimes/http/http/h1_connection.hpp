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

// The server side of one HTTP/1.1 connection (docs/http-design.md,
// "HTTP/1.1"). Private to the library.

#include "server_core.hpp"

#include <memoria/http/stream.hpp>

#include <llhttp.h>

#include <chrono>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace memoria::http {

class H1Connection final: public Connection, public BodyReader, public ResponseWriter {
private:
    enum class Phase: uint8_t {IDLE, HEAD, BODY, HANDLER, WRITE, LINGER};
    enum class Step: uint8_t {OK, END, ERROR};
    enum class BodyMode: uint8_t {DISCARD, BUFFER, STREAM};
    enum class Framing: uint8_t {NONE, LENGTH, CHUNKED, UNTIL_CLOSE};

    ServerCore& server_;
    const ServerConfig& config_;
    Stream& stream_;
    TlsStream* tls_;

    llhttp_t parser_;
    std::unique_ptr<uint8_t[]> in_;
    std::size_t in_capacity_;
    std::size_t in_pos_{0};
    std::size_t in_end_{0};
    std::string out_;
    Request request_;

    // The message being parsed.
    Phase phase_{Phase::IDLE};
    bool message_begun_{false};
    bool headers_done_{false};
    bool message_done_{false};
    bool paused_{false};
    bool upgrade_{false};
    bool target_open_{false};
    bool method_open_{false};
    bool field_open_{false};
    bool value_open_{false};
    Request::Field field_{};
    char protocol_[8]{};
    uint8_t protocol_size_{0};
    std::size_t trailer_bytes_{0};
    int reject_status_{0};
    const char* reject_reason_{""};
    llhttp_errno_t parse_error_{HPE_OK};
    BodyMode body_mode_{BodyMode::DISCARD};
    uint64_t body_bytes_{0};
    uint64_t body_limit_{0};
    std::vector<std::span<const uint8_t>> chunks_;
    std::size_t next_chunk_{0};
    bool body_failed_{false};
    bool expect_continue_{false};
    bool continue_sent_{false};

    // The response.
    bool response_started_{false};
    bool response_finished_{false};
    bool response_no_body_{false};
    Framing framing_{Framing::NONE};
    uint64_t response_length_{0};
    uint64_t response_written_{0};
    bool close_after_{false};

    // The connection.
    Clock::time_point deadline_{Clock::time_point::max()};
    bool waiting_for_request_{false};
    bool timed_out_{false};
    bool aborted_{false};
    bool linger_{false};
    std::size_t budget_bytes_{0};
    uint32_t budget_requests_{0};
    uint64_t budget_switches_{0};

public:
    // `tls` is the stream if it is TLS (after the handshake); `preread`, the
    // first bytes the server read to tell HTTP/1.1 from HTTP/2.
    H1Connection(ServerCore& server, Stream& stream, TlsStream* tls, std::span<const uint8_t> preread = {});
    ~H1Connection() noexcept override;

    H1Connection(const H1Connection&) = delete;
    H1Connection& operator=(const H1Connection&) = delete;

    // Serves requests until the connection ends, then closes it. What fails
    // goes to the server's counters and on_error.
    void run();

    // Connection
    void check_deadlines(Clock::time_point now) noexcept override;
    // An idle connection closes now; a busy one after its current request.
    void drain() noexcept override;
    void abort() noexcept override;

    // Blocked reading, with no byte of the next request yet.
    bool waiting_for_request() const noexcept {return waiting_for_request_;}
    // The deadline passed: close at once.
    void expire() noexcept;

    // BodyReader
    [[nodiscard]] Expected<std::span<const uint8_t>> read() override;

    // ResponseWriter
    [[nodiscard]] Expected<void> start(int status, const Headers& headers, std::optional<uint64_t> content_length) override;
    [[nodiscard]] Expected<void> write(std::string_view data) override;
    [[nodiscard]] Expected<void> flush() override;
    [[nodiscard]] Expected<void> finish(const Headers& trailers) override;
    bool started() const noexcept override {return response_started_;}
    bool finished() const noexcept override {return response_finished_;}

private:
    static const llhttp_settings_t settings_;
    static H1Connection& self(llhttp_t* p) noexcept {return *static_cast<H1Connection*>(p->data);}

    static int on_message_begin(llhttp_t* p);
    static int on_protocol(llhttp_t* p, const char* at, std::size_t size);
    static int on_method(llhttp_t* p, const char* at, std::size_t size);
    static int on_url(llhttp_t* p, const char* at, std::size_t size);
    static int on_header_field(llhttp_t* p, const char* at, std::size_t size);
    static int on_header_value(llhttp_t* p, const char* at, std::size_t size);
    static int on_header_value_complete(llhttp_t* p);
    static int on_headers_complete(llhttp_t* p);
    static int on_body(llhttp_t* p, const char* at, std::size_t size);
    static int on_message_complete(llhttp_t* p);
    static llhttp_settings_t make_settings() noexcept;

    int reject_in_parser(int status, const char* reason) noexcept;
    bool head_too_large() const noexcept;

    Expected<void> serve();
    Expected<bool> serve_request();
    void reset_message() noexcept;
    Expected<Step> advance();
    int check_head();
    Expected<Step> read_whole_body();
    Expected<void> send_continue();
    Expected<void> finish_message();
    Expected<void> reject(int status, std::string_view detail);
    Expected<void> respond(const Response& response);
    Expected<void> write_body(std::string_view data);

    Expected<void> append_head(int status, const Headers& headers, Framing framing, uint64_t length);
    void decide_close() noexcept;
    Expected<void> flush_output();
    void account(std::size_t bytes, uint32_t requests);
    void set_deadline(std::chrono::milliseconds timeout) noexcept;
    void close_connection();
};

}
