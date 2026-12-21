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

// PostgreSQL's frontend/backend protocol 3.0 (docs/msql-design.md, M2, M4):
// the messages of both sides, framing, encode and decode. No I/O here: the
// server (msqld) and the client (msql) move the bytes.
//
// A message is a type byte, a 32-bit big-endian length (itself included) and
// its body; the first message of a connection (StartupMessage, SSLRequest,
// CancelRequest, GSSENCRequest) has no type byte.

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace memoria::pgwire {

constexpr int32_t ProtocolV3 = 196608;          // 3.0
constexpr int32_t SslRequestCode = 80877103;
constexpr int32_t GssEncRequestCode = 80877104;
constexpr int32_t CancelRequestCode = 80877102;
// PostgreSQL's limits of a frontend's message (SocketBackend): PQ_LARGE_MESSAGE_LIMIT
// (MaxAllocSize - 1) for those that carry data (Q, P, B, F, d), and
// PQ_SMALL_MESSAGE_LIMIT for the others (S, H, D, C, E, X, c, f): a longer
// declared length closes the connection before its body is read (X-R6: a
// Sync of 1 GB was waited for).
constexpr size_t MaxMessage = (1u << 30) - 2;
constexpr size_t MaxSmallMessage = 10000;
constexpr bool is_large_message(char type) noexcept
{
    return type == 'Q' || type == 'P' || type == 'B' || type == 'F' || type == 'd' || type == 'p';
}

// A message built: the type, the length filled in at end().
class Writer {
public:
    explicit Writer(std::string& out): out_(out) {}

    Writer& begin(char type);          // a typed message
    Writer& begin_untyped();           // the first message of a connection
    Writer& i8(uint8_t v);
    Writer& i16(int16_t v);
    Writer& i32(int32_t v);
    Writer& str(std::string_view s);   // with its terminating zero
    Writer& bytes(std::string_view b);
    void end();

private:
    std::string& out_;
    size_t at_{};
};

// A message's body read: a read past its end is an error (`ok()` false), the
// reads after it give zeros.
class Reader {
public:
    explicit Reader(std::string_view body): b_(body) {}

    uint8_t i8();
    int16_t i16();
    int32_t i32();
    std::string_view str();
    std::string_view bytes(size_t n);
    size_t left() const noexcept { return b_.size() - at_; }
    bool ok() const noexcept { return ok_; }
    // Read whole, nothing past it.
    bool done() const noexcept { return ok_ && at_ == b_.size(); }

private:
    std::string_view b_;
    size_t at_{};
    bool ok_{true};
};

struct Frame {
    char type{};               // 0: the untyped first message
    std::string_view body;     // valid until the buffer is fed again
};

// Bytes in, whole messages out.
class FrameBuffer {
public:
    // Bytes read. With nothing left of the earlier ones the buffer starts over,
    // a large one released (Q-R32: one 100 MB message held 300 MB per idle
    // session). Frames taken before are invalid after.
    void feed(std::string_view bytes);

    // The next message, or nothing until its bytes are all here; an error
    // (`error()` set) for a length out of bounds (`max_len`: a state's own,
    // e.g. authentication's) or a type not in `types` (none: any).
    // `frontend`: a client's message read by the server, held to
    // MaxSmallMessage unless `is_large_message` (a backend's DataRow is 'D'
    // as a frontend's Describe is: X-R6).
    std::optional<Frame> next(size_t max_len = MaxMessage, std::string_view types = {}, bool frontend = false);
    std::optional<Frame> next_untyped();

    const std::string& error() const noexcept { return error_; }
    size_t buffered() const noexcept { return buf_.size() - at_; }

private:
    void compact();
    std::string buf_;
    size_t at_{};
    std::string error_;
};

// ---- the frontend's messages

struct Startup {
    int32_t code{};                                   // ProtocolV3, or a request's code
    std::vector<std::pair<std::string, std::string>> params;   // user, database, options, ...
    int32_t pid{}, key{};                             // CancelRequest's
    std::string param(std::string_view name) const;
};

struct Parse {
    std::string name;
    std::string query;
    std::vector<uint32_t> param_types;
};

struct Bind {
    std::string portal;
    std::string statement;
    std::vector<int16_t> param_formats;               // none: all text; one: all of it
    std::vector<std::optional<std::string>> params;   // NULL: none
    std::vector<int16_t> result_formats;
};

struct Describe {
    char kind{};                                      // 'S' a statement, 'P' a portal
    std::string name;
};

struct Execute {
    std::string portal;
    int32_t max_rows{};                               // 0: all
};

struct Close {
    char kind{};
    std::string name;
};

std::optional<Startup> decode_startup(std::string_view body);
std::optional<Parse> decode_parse(std::string_view body);
std::optional<Bind> decode_bind(std::string_view body);
std::optional<Describe> decode_describe(std::string_view body);
std::optional<Execute> decode_execute(std::string_view body);
std::optional<Close> decode_close(std::string_view body);

void startup(std::string& out, const std::vector<std::pair<std::string, std::string>>& params);
void ssl_request(std::string& out);
void cancel_request(std::string& out, int32_t pid, int32_t key);
void query(std::string& out, std::string_view sql);
void parse(std::string& out, const Parse& p);
void bind(std::string& out, const Bind& b);
void describe(std::string& out, char kind, std::string_view name);
void execute(std::string& out, std::string_view portal, int32_t max_rows);
void close(std::string& out, char kind, std::string_view name);
void sync(std::string& out);
void flush(std::string& out);
void terminate(std::string& out);
void password(std::string& out, std::string_view password);
void sasl_initial_response(std::string& out, std::string_view mechanism, std::string_view data);
void sasl_response(std::string& out, std::string_view data);

// ---- the backend's messages

enum class Auth: int32_t { ok = 0, cleartext = 3, md5 = 5, sasl = 10, sasl_continue = 11, sasl_final = 12 };

struct Field {
    std::string name;
    uint32_t table_oid{};
    int16_t column{};
    uint32_t type_oid{};
    int16_t type_len{};
    int32_t type_mod{-1};
    int16_t format{};                                 // 0 text, 1 binary
};

// ErrorResponse and NoticeResponse: fields by their codes (S, V, C, M, D, H, P,
// ...), in the order they are sent.
struct Notice {
    std::vector<std::pair<char, std::string>> fields;
    std::string get(char code) const;
    void set(char code, std::string_view value);
};

void auth_ok(std::string& out);
void auth_sasl(std::string& out, const std::vector<std::string>& mechanisms);
void auth_sasl_continue(std::string& out, std::string_view data);
void auth_sasl_final(std::string& out, std::string_view data);
void auth_cleartext(std::string& out);
void parameter_status(std::string& out, std::string_view name, std::string_view value);
void backend_key_data(std::string& out, int32_t pid, int32_t key);
void ready_for_query(std::string& out, char status);
// NotificationResponse: a NOTIFY's sender, channel and payload.
void notification_response(std::string& out, int32_t pid, std::string_view channel, std::string_view payload);
void row_description(std::string& out, const std::vector<Field>& fields);
void data_row(std::string& out, const std::vector<std::optional<std::string>>& values);
void command_complete(std::string& out, std::string_view tag);
// COPY (docs/sql-copy-design.md): CopyInResponse 'G', CopyOutResponse 'H' (the
// format, the columns' count, each column's format), CopyData 'd', CopyDone
// 'c' (both directions), CopyFail 'f' (a client's).
void copy_in_response(std::string& out, bool binary, size_t columns);
void copy_out_response(std::string& out, bool binary, size_t columns);
void copy_data(std::string& out, std::string_view bytes);
void copy_done(std::string& out);
void copy_fail(std::string& out, std::string_view message);
void empty_query_response(std::string& out);
void error_response(std::string& out, const Notice& n);
void notice_response(std::string& out, const Notice& n);
void parse_complete(std::string& out);
void bind_complete(std::string& out);
void close_complete(std::string& out);
void no_data(std::string& out);
void portal_suspended(std::string& out);
void parameter_description(std::string& out, const std::vector<uint32_t>& oids);
// The newest version the server speaks, whole ((major << 16) | minor: 0x30000
// for 3.0; Q-R32: a 0 told libpq "pre-3.0"), and the startup's protocol
// options (`_pq_.*`) it does not know.
void negotiate_protocol_version(std::string& out, int32_t version, const std::vector<std::string>& unknown_options);

// An error's fields as PostgreSQL's server sends them: severity (localized and
// not), the SQLSTATE, the message, the detail and hint when given.
Notice error_fields(std::string_view severity, std::string_view sqlstate, std::string_view message,
                    std::string_view detail = {}, std::string_view hint = {});

struct AuthRequest {
    Auth kind{};
    std::vector<std::string> mechanisms;              // sasl's
    std::string data;                                 // sasl_continue's, sasl_final's; md5's salt
};

std::optional<AuthRequest> decode_auth(std::string_view body);
std::optional<std::vector<Field>> decode_row_description(std::string_view body);
std::optional<std::vector<std::optional<std::string>>> decode_data_row(std::string_view body);
std::optional<Notice> decode_notice(std::string_view body);
std::optional<std::pair<std::string, std::string>> decode_parameter_status(std::string_view body);
std::optional<std::vector<uint32_t>> decode_parameter_description(std::string_view body);
std::optional<std::string> decode_command_complete(std::string_view body);

}
