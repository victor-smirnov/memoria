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

#include "server.hpp"
#include <memoria/sql/binary_codec.hpp>

#include <memoria/fibers/fiber.hpp>
#include <memoria/pgwire/messages.hpp>
#include <memoria/sql/parser.hpp>
#include <memoria/sql/types.hpp>

#include <openssl/rand.h>

#include <charconv>
#include <mutex>
#include <cmath>
#include <cstdio>
#include <format>

namespace memoria::msqld {

using sql::ast::SK;

namespace {

Unexpected sql_failure(std::string_view state, std::string message)
{
    return make_error(ErrorCode::INVALID_ARGUMENT, "{} (SQLSTATE {})", message, state);
}

// Text from a client in the server's encoding, UTF8, with no NUL: else
// PostgreSQL's 22021 (Q-R9: NULs in a value cut an error's fields, and
// invalid bytes reached the catalog).
Expected<void> check_text(std::string_view s)
{
    const auto bad = [&](size_t i, size_t len) -> Expected<void> {
        std::string hex;
        for (size_t k = i; k < std::min(s.size(), i + std::max<size_t>(len, 1)); k++) {
            hex += std::format("{}0x{:02x}", hex.empty() ? "" : " ", uint8_t(s[k]));
        }
        return sql_failure("22021", std::format("invalid byte sequence for encoding \"UTF8\": {}", hex));
    };
    for (size_t i = 0; i < s.size();) {
        const uint8_t c = uint8_t(s[i]);
        if (c == 0) return bad(i, 1);
        if (c < 0x80) { i++; continue; }
        size_t len = 0;
        uint32_t cp = 0;
        if ((c & 0xE0) == 0xC0) { len = 2; cp = c & 0x1F; }
        else if ((c & 0xF0) == 0xE0) { len = 3; cp = c & 0x0F; }
        else if ((c & 0xF8) == 0xF0) { len = 4; cp = c & 0x07; }
        else return bad(i, 1);
        if (i + len > s.size()) return bad(i, s.size() - i);
        for (size_t k = 1; k < len; k++) {
            const uint8_t d = uint8_t(s[i + k]);
            if ((d & 0xC0) != 0x80) return bad(i, k + 1);
            cp = (cp << 6) | (d & 0x3F);
        }
        const bool overlong = (len == 2 && cp < 0x80) || (len == 3 && cp < 0x800) || (len == 4 && cp < 0x10000);
        if (overlong || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) return bad(i, len);
        i += len;
    }
    return {};
}

// A statement that changes nothing a checkpoint writes.
bool reads_only(SK k)
{
    return k == SK::select || k == SK::show || k == SK::explain || k == SK::set || k == SK::begin || k == SK::rollback ||
           k == SK::checkpoint || k == SK::deallocate || k == SK::declare_cursor || k == SK::fetch || k == SK::close_cursor ||
           k == SK::prepare || k == SK::maintenance || k == SK::set_transaction;
}

bool ends_transaction(SK k) { return k == SK::commit || k == SK::rollback; }

// The session's settings only: run without the transaction lock, as
// PostgreSQL's SET and SHOW wait for no one's.
// LISTEN, UNLISTEN, NOTIFY write nothing to the store: outside a transaction
// block they run beside another session's transaction (docs/sql-notify-design.md).
bool lock_free(SK k)
{
    return k == SK::set || k == SK::show || k == SK::deallocate || k == SK::listen || k == SK::unlisten || k == SK::notify;
}

// lock_timeout's text: a number with an optional unit (ms by default), as
// PostgreSQL's (us, ms, s, min, h, d; a fraction rounded up to a
// millisecond; Q-R16: '0.3s' was the default, 'us' milliseconds).
std::chrono::milliseconds parse_ms(std::string_view t, std::chrono::milliseconds dflt)
{
    double n = 0;
    auto [p, ec] = std::from_chars(t.data(), t.data() + t.size(), n);
    if (ec != std::errc{} || !(n > 0)) return dflt;
    std::string_view unit(p, size_t(t.data() + t.size() - p));
    while (!unit.empty() && unit[0] == ' ') unit.remove_prefix(1);
    double ms = n;
    if (unit == "us") ms = n / 1000;
    else if (unit == "ms" || unit.empty()) ms = n;
    else if (unit == "s") ms = n * 1000;
    else if (unit == "min") ms = n * 60000;
    else if (unit == "h") ms = n * 3600000;
    else if (unit == "d") ms = n * 86400000;
    else return dflt;
    return std::chrono::milliseconds(int64_t(std::min(std::ceil(ms), 2147483647.0)));
}

int32_t random_key()
{
    int32_t k = 0;
    if (RAND_bytes(reinterpret_cast<unsigned char*>(&k), sizeof k) != 1) k = int32_t(std::chrono::steady_clock::now().time_since_epoch().count());
    return k;
}

// The startup's `options`: "-c name=value" and "--name=value", space-separated
// (a backslash escapes the next character).
std::vector<std::pair<std::string, std::string>> parse_options(std::string_view text)
{
    std::vector<std::string> words;
    std::string cur;
    bool any = false;
    for (size_t i = 0; i < text.size(); i++) {
        const char c = text[i];
        if (c == '\\' && i + 1 < text.size()) {
            cur += text[++i];
            any = true;
        }
        else if (c == ' ' || c == '\t') {
            if (any) words.push_back(std::exchange(cur, {}));
            any = false;
        }
        else {
            cur += c;
            any = true;
        }
    }
    if (any) words.push_back(cur);
    std::vector<std::pair<std::string, std::string>> r;
    auto add = [&](std::string_view kv) {
        const auto eq = kv.find('=');
        if (eq == std::string_view::npos) return;
        std::string k(kv.substr(0, eq));
        for (auto& ch: k) ch = ch == '-' ? '_' : ch;
        r.emplace_back(std::move(k), std::string(kv.substr(eq + 1)));
    };
    for (size_t i = 0; i < words.size(); i++) {
        const auto& w = words[i];
        if (w == "-c" && i + 1 < words.size()) add(words[++i]);
        else if (w.starts_with("-c")) add(std::string_view(w).substr(2));
        else if (w.starts_with("--")) add(std::string_view(w).substr(2));
    }
    return r;
}

}

// ---- a connection

class Session {
public:
    Session(Server& srv, std::unique_ptr<http::TcpStream> tcp): srv_(srv), db_(srv.db_), io_(std::move(tcp)) {}

    void run();
    void abort() noexcept
    {
        if (io_) io_->abort();
    }

    // The server stopping: PostgreSQL's FATAL to a session idle or waiting.
    void goodbye()
    {
        if (idle || waiting) fatal("57P01", "terminating connection due to administrator command");
    }

    int32_t pid{}, key{};
    bool cancel_requested{};
    bool waiting{};   // in acquire(): a cancel ends the wait; at another time it is dropped (Q-R9)
    bool idle{};      // reading the client's next bytes: nothing of ours being written
    sql::Database::Settings settings;   // installed in the database while this session holds the lock

private:
    struct Prep {
        std::string text;
        bool empty{};
        SK kind{};
        std::string target;               // DEALLOCATE's name (empty: ALL)
        std::optional<sql::Statement> st;
        std::vector<uint32_t> declared;   // Parse's parameter types (0: unspecified)
    };
    struct Portal {
        std::shared_ptr<Prep> prep;       // the statement it runs: its own when another portal ran origin's (Q-R9)
        std::vector<int16_t> formats;     // Bind's result formats
        bool started{}, done{};
        std::shared_ptr<Prep> origin;     // the session's statement it was bound of
    };

    // I/O
    Expected<bool> fill();
    Expected<void> flush();
    // The next message (the untyped first ones before startup), or nothing at
    // the connection's end.
    // `max_len`, `types`: FrameBuffer::next's (a state's bounds; Q-R9).
    Expected<std::optional<pgwire::Frame>> next(bool untyped = false, size_t max_len = pgwire::MaxMessage,
                                                std::string_view types = {});

    Expected<bool> startup();
    Expected<bool> authenticate(const std::string& user);
    void fatal(std::string_view state, std::string_view message);
    void error(const Error& e);
    void error(std::string_view state, std::string_view message);

    // The engine with this session's settings: the transaction lock first.
    Expected<void> enter();
    // ReadyForQuery; the lock released when no transaction is open.
    Expected<void> ready();
    template <typename Fn>
    auto with_settings(Fn&& fn);

    Expected<void> simple_query(std::string_view text);
    // COPY's protocol (docs/sql-copy-design.md): CopyIn/OutResponse and the
    // statement's streams over CopyData before its run; CopyDone after.
    Expected<void> copy_start(sql::Statement& st);
    void copy_end(const sql::Statement& st);
    Expected<void> parse(std::string_view body);
    Expected<void> bind(std::string_view body);
    Expected<void> describe(std::string_view body);
    Expected<void> execute(std::string_view body);
    Expected<void> close(std::string_view body);
    Expected<void> sync();
    // DEALLOCATE name | ALL: the session's named statements and their
    // portals dropped (ALL: not the unnamed one, PostgreSQL's); its tag.
    Expected<std::string> deallocate(const std::string& name);
    // The named statement: Parse's, or PREPARE's (the engine's, one namespace
    // with Parse's, PostgreSQL's); none: null.
    std::shared_ptr<Prep> find_statement(const std::string& name);
    // A statement and its portals dropped (Close's, DEALLOCATE's).
    std::map<std::string, std::shared_ptr<Prep>>::iterator drop_statement(std::map<std::string, std::shared_ptr<Prep>>::iterator it);
    // DISCARD ALL's part of the protocol's (Q-R26: kept): its named statements
    // and its portals, the running one (`keep`) apart.
    void discard_protocol(const Portal* keep);

    // An implicit transaction around a Query's statements and an extended
    // batch's (PostgreSQL's): opened before a statement when none is open.
    Expected<void> before_statement(SK kind, bool& skip);
    Expected<void> end_implicit(bool commit);
    void after_statement(SK kind, const std::vector<std::pair<std::string, std::string>>* before);

    void row_description(const sql::Statement& st, const std::vector<int16_t>& formats);
    // The statement's notices (S2 of docs/sql-session-messages-design.md), as
    // client_min_messages lets through.
    void send_notices(const sql::Statement& st);
    // Notifications for this session (another's commit): sent now when it is
    // idle outside a transaction, else before its next ReadyForQuery.
    void notify_idle();
    // The fiber that writes them (Q-R26: the notifier's fiber wrote them,
    // blocking its statement on a client that does not read, and the session
    // could end under that write): one at a time, the session's end waits for it.
    void notifier();
    bool notify_wanted_{}, notifier_running_{}, ending_{};
    // Its notifications received, as NotificationResponses into `out`.
    void put_notifications(std::string& out);
    fibers::mutex write_mutex_;   // the socket's writes: the session's and notify_idle's
    // A step of the statement; its notices sent before its error (PostgreSQL's:
    // a NOTICE raised before the ERROR reaches the client first).
    Expected<bool> step(sql::Statement& st);
    Expected<void> data_row(const sql::Statement& st, const std::vector<int16_t>& formats);
    bool returns_rows(const Prep& p) const { return !p.empty && p.st && p.st->column_count() > 0; }

    Server& srv_;
    sql::Database& db_;
    std::unique_ptr<http::Stream> io_;
    pgwire::FrameBuffer in_;
    // The text of the statement an error is reported for and its offset there
    // (ErrorResponse's P, docs/sql-session-messages-design.md S1); empty: none.
    std::string_view err_text_;
    size_t err_offset_ = 0;
    std::string parse_text_;   // the last Parse's query (err_text_ while its errors are reported)
    std::string out_;
    std::string copy_chunk_;   // a COPY FROM STDIN's CopyData, until the next
    std::string user_;
    std::map<std::string, std::shared_ptr<Prep>> preps_;
    std::map<std::string, Portal> portals_;
    bool implicit_{};          // the open transaction is an implicit one
    bool ignore_till_sync_{};  // an extended batch failed: its messages to Sync dropped
    // A FATAL sent: nothing more goes out, the session ends (Q-R21: an ERROR
    // and ReadyForQuery followed it).
    bool closing_{};
    bool extended_{};          // an extended batch since the last Sync
    // The parameters the client was told (ParameterStatus): any change sent
    // before the next ReadyForQuery (Q-R27: only a SET's and a DISCARD's were,
    // not a ROLLBACK's, a set_config's, a SET LOCAL's end).
    std::vector<std::pair<std::string, std::string>> reported_;
    void report_changes();
    // An extended batch's settings-only statements run beside another's
    // transaction: their implicit block opened, the settings before it (put
    // back when the batch fails, Q-R27).
    struct SettingsSnapshot {
        std::map<std::string, std::string> values;
        std::vector<std::string> search_path;
    };
    std::optional<SettingsSnapshot> batch_snapshot_;
    SettingsSnapshot snapshot() const { return {settings.values, settings.search_path}; }
    void restore(const SettingsSnapshot& s);
};

Expected<bool> Session::fill()
{
    uint8_t buf[16384];
    idle = true;
    struct Idle {
        bool& f;
        ~Idle() { f = false; }
    } idle_guard{idle};
    LOGOS_TRY(size_t n, io_->read(buf, sizeof buf));
    if (n == 0) return false;
    in_.feed(std::string_view(reinterpret_cast<const char*>(buf), n));
    return true;
}

void Session::put_notifications(std::string& out)
{
    for (const auto& n: settings.take_notifications()) pgwire::notification_response(out, n.pid, n.channel, n.payload);
}

void Session::notify_idle()
{
    // In a transaction (holding the database): at its end, PostgreSQL's.
    if (!idle || srv_.owner_ == this || !io_ || ending_) return;
    notify_wanted_ = true;
    if (notifier_running_) return;
    notifier_running_ = true;
    // Posted: the notifying statement goes on, no fiber switch inside it.
    fibers::fiber(fibers::launch::post, [this] { notifier(); }).detach();
}

void Session::notifier()
{
    while (notify_wanted_ && !ending_) {
        notify_wanted_ = false;
        // Busy again: its ReadyForQuery sends them.
        if (!idle || srv_.owner_ == this) break;
        std::string out;
        put_notifications(out);
        if (out.empty()) continue;
        std::lock_guard lk(write_mutex_);
        if (!io_->write(reinterpret_cast<const uint8_t*>(out.data()), out.size()) || !io_->flush()) break;
    }
    notifier_running_ = false;
}

Expected<void> Session::flush()
{
    if (out_.empty()) return {};
    std::lock_guard lk(write_mutex_);
    LOGOS_TRY_VOID(io_->write(reinterpret_cast<const uint8_t*>(out_.data()), out_.size()));
    out_.clear();
    return io_->flush();
}

constexpr size_t AuthMessageMax = 65535;

Expected<std::optional<pgwire::Frame>> Session::next(bool untyped, size_t max_len, std::string_view types)
{
    while (true) {
        auto f = untyped ? in_.next_untyped() : in_.next(max_len, types);
        if (f) return f;
        if (!in_.error().empty()) {
            fatal("08P01", in_.error());
            return std::optional<pgwire::Frame>();
        }
        LOGOS_TRY(bool more, fill());
        if (!more) return std::optional<pgwire::Frame>();
    }
}

void Session::fatal(std::string_view state, std::string_view message)
{
    if (closing_) return;
    pgwire::error_response(out_, pgwire::error_fields("FATAL", state, message));
    (void)flush();
    closing_ = true;
}

void Session::error(std::string_view state, std::string_view message)
{
    if (closing_) return;
    pgwire::error_response(out_, pgwire::error_fields("ERROR", state, message));
}

void Session::error(const Error& e)
{
    if (closing_) return;
    auto n = pgwire::error_fields("ERROR", sql::sqlstate(e), sql::sql_message(e));
    if (auto d = sql::sql_detail(e); !d.empty()) n.set('D', std::move(d));
    if (auto h = sql::sql_hint(e); !h.empty()) n.set('H', std::move(h));
    if (auto c = sql::sql_context(e); !c.empty()) n.set('W', std::move(c));
    // PostgreSQL's routine of a re-planned statement whose result changed:
    // the drivers (pgjdbc, asyncpg) prepare their cached statement again on
    // it (Q-R19: without it every later run failed).
    if (sql::sqlstate(e) == "0A000" && sql::sql_message(e) == "cached plan must not change result type") {
        n.set('R', "RevalidateCachedQuery");
    }
    if (const int p = sql::pg_error_position(e, err_text_, err_offset_); p > 0 && !err_text_.empty()) {
        n.set('P', std::to_string(p));
    }
    err_text_ = {};
    pgwire::error_response(out_, n);
}

template <typename Fn>
auto Session::with_settings(Fn&& fn)
{
    if (srv_.owner_ == this) {
        auto r = fn();
        settings = db_.settings();
        return r;
    }
    // Not holding the lock (startup): the settings swapped in and out with no
    // fiber switch between, so the holder never sees them.
    auto theirs = db_.settings();
    db_.set_settings(settings);
    db_.set_detached(true);
    auto r = fn();
    db_.set_detached(false);
    settings = db_.settings();
    db_.set_settings(std::move(theirs));
    return r;
}

void Session::run()
{
    auto r = [&]() -> Expected<void> {
        LOGOS_TRY(bool go, startup());
        if (!go) return {};
        while (true) {
            // The other sessions' turn between two messages: a client's
            // pipelined batch already buffered ran without a switch, every
            // other session (a lock wait's timeout, SHOW, a new connection)
            // stalled until it ended (Q-R16).
            fibers::this_fiber::yield();
            // The types a session takes: another is refused from its first
            // byte, its body not read (Q-R9).
            if (closing_) return {};
            LOGOS_TRY(auto f, next(false, pgwire::MaxMessage, "QPBDECSHXFdcf"));
            if (!f) return {};
            const char type = f->type;
            if (ignore_till_sync_ && type != 'S' && type != 'X') continue;
            switch (type) {
                case 'Q': {
                    pgwire::Reader rd(f->body);
                    auto text = std::string(rd.str());
                    if (!rd.done()) {
                        // PostgreSQL's: an ERROR, the session goes on (Q-R9).
                        error("08P01", "invalid message format");
                        if (srv_.owner_ == this) db_.fail_transaction();
                        LOGOS_TRY_VOID(ready());
                        break;
                    }
                    LOGOS_TRY_VOID(simple_query(text));
                    break;
                }
                case 'P': case 'B': case 'D': case 'E': case 'C': {
                    extended_ = true;
                    const std::string body(f->body);
                    Expected<void> step = type == 'P' ? parse(body)
                                        : type == 'B' ? bind(body)
                                        : type == 'D' ? describe(body)
                                        : type == 'E' ? execute(body)
                                                      : close(body);
                    if (!step) {
                        error(step.error());
                        ignore_till_sync_ = true;
                        // Any error in a transaction aborts it (Q-R5).
                        if (srv_.owner_ == this) db_.fail_transaction();
                        // PostgreSQL's: the error goes out at once; a Flush after
                        // it is dropped with the batch's other messages, and a
                        // client waiting on that Flush (asyncpg's prepare) waits
                        // for this.
                        LOGOS_TRY_VOID(flush());
                    }
                    if (out_.size() > 65536) {
                        LOGOS_TRY_VOID(flush());
                    }
                    break;
                }
                case 'S': {
                    LOGOS_TRY_VOID(sync());
                    break;
                }
                case 'H': {
                    LOGOS_TRY_VOID(flush());
                    break;
                }
                case 'X': return {};
                case 'F': {
                    error("0A000", "function calls of the protocol are not supported");
                    LOGOS_TRY_VOID(ready());
                    break;
                }
                case 'd': case 'c': case 'f':
                    break;   // COPY data outside a COPY: dropped, as PostgreSQL's
                default:
                    fatal("08P01", std::format("invalid frontend message type {}", int(uint8_t(type))));
                    return {};
            }
        }
    }();
    (void)r;
    // No more notifications for it (its wake refers to this session); a write
    // of them in progress ended (the socket closed under it) and waited for.
    settings.end_session();
    ending_ = true;
    if (notifier_running_) {
        if (io_) io_->abort();
        while (notifier_running_) fibers::this_fiber::yield();
    }
    // A transaction left open is rolled back.
    if (srv_.owner_ == this && db_.in_transaction()) (void)db_.exec("ROLLBACK");
    // The session's temporary relations go with it (docs/sql-temp-tables-design.md):
    // the lock waited for as long as it takes. A server stopping leaves them to
    // the next open of its file.
    // (Holding the lock, the session's settings are the database's.)
    if (srv_.owner_ == this ? db_.settings().has_temp() : settings.has_temp()) {
        while (srv_.owner_ != this && !srv_.stopping_) {
            if (srv_.acquire(*this)) break;
        }
        if (srv_.owner_ == this) {
            if (auto r = db_.exec("DISCARD TEMP"); !r) {
                std::fprintf(stderr, "msqld: a session's temporary relations not dropped: %s\n", to_string(r.error()).c_str());
            }
            srv_.dirty_ = true;
        }
    }
    if (srv_.owner_ == this) srv_.release(*this);
    portals_.clear();
    preps_.clear();
    if (io_) {
        (void)io_->shutdown();
        io_->abort();
    }
}

// ---- startup

Expected<bool> Session::startup()
{
    while (true) {
        LOGOS_TRY(auto f, next(true));
        if (!f) return false;
        auto st = pgwire::decode_startup(f->body);
        if (!st) {
            fatal("08P01", "invalid startup packet layout");
            return false;
        }
        if (st->code == pgwire::SslRequestCode) {
            if (in_.buffered() != 0) {
                fatal("08P01", "received unencrypted data after SSL request");
                return false;
            }
            if (!srv_.options_.tls) {
                out_ += 'N';
                LOGOS_TRY_VOID(flush());
                continue;
            }
            out_ += 'S';
            LOGOS_TRY_VOID(flush());
            std::unique_ptr<http::TcpStream> tcp(static_cast<http::TcpStream*>(io_.release()));
            LOGOS_TRY(auto tls, http::TlsStream::server(srv_.options_.tls, std::move(tcp)));
            LOGOS_TRY_VOID(tls->handshake());
            io_ = std::move(tls);
            continue;
        }
        if (st->code == pgwire::GssEncRequestCode) {
            out_ += 'N';
            LOGOS_TRY_VOID(flush());
            continue;
        }
        if (st->code == pgwire::CancelRequestCode) {
            srv_.cancel(st->pid, st->key);
            return false;
        }
        if ((st->code >> 16) != 3) {
            fatal("0A000", std::format("unsupported frontend protocol {}.{}: server supports 3.0 to 3.0", st->code >> 16, st->code & 0xFFFF));
            return false;
        }

        std::vector<std::string> unknown_options;
        for (const auto& [k, v]: st->params) {
            if (k.starts_with("_pq_.")) unknown_options.push_back(k);
        }
        if ((st->code & 0xFFFF) != 0 || !unknown_options.empty()) {
            pgwire::negotiate_protocol_version(out_, 0, unknown_options);
        }
        user_ = st->param("user");
        if (user_.empty()) {
            fatal("28000", "no PostgreSQL user name specified in startup packet");
            return false;
        }
        if (auto rep = st->param("replication"); !rep.empty() && rep != "false" && rep != "0" && rep != "off") {
            fatal("08P01", "replication connections are not supported");
            return false;
        }
        LOGOS_TRY(bool ok, authenticate(user_));
        if (!ok) return false;

        // The session's settings: the defaults, the user, the startup's
        // parameters (unknown ones ignored), `options`' -c pairs.
        settings = sql::Database::Settings{};
        // Its entry in the engine's registry of sessions: NOTIFY's sender ID, and
        // the wake that sends an idle session its notifications (docs/sql-notify-design.md).
        with_settings([&] { db_.set_session(pid, [this] { notify_idle(); }); return true; });
        std::vector<std::pair<std::string, std::string>> given;
        given.emplace_back("session_authorization", user_);
        for (const auto& [k, v]: st->params) {
            if (k == "user" || k == "database" || k == "replication" || k.starts_with("_pq_.")) continue;
            if (k == "options") {
                for (auto& kv: parse_options(v)) given.push_back(std::move(kv));
                continue;
            }
            given.emplace_back(k, v);
        }
        std::optional<Error> bad;
        auto reported = with_settings([&] {
            for (const auto& [k, v]: given) {
                auto r = db_.set_startup(k, v);
                if (!r && sql::sqlstate(r.error()) != "42704" && !bad) bad = std::move(r.error());
            }
            return db_.reported();
        });
        if (bad) {
            fatal(sql::sqlstate(*bad), sql::sql_message(*bad));
            return false;
        }
        pgwire::auth_ok(out_);
        for (const auto& [k, v]: reported) pgwire::parameter_status(out_, k, v);
        reported_ = std::move(reported);
        pgwire::backend_key_data(out_, pid, key);
        LOGOS_TRY_VOID(ready());
        return true;
    }
}

Expected<bool> Session::authenticate(const std::string& user)
{
    const auto& users = srv_.options_.users;
    if (users.empty()) return true;   // trust
    pgwire::auth_sasl(out_, {"SCRAM-SHA-256"});
    LOGOS_TRY_VOID(flush());

    auto failed = [&] {
        fatal("28P01", std::format("password authentication failed for user \"{}\"", user));
        return false;
    };
    // PostgreSQL's PG_MAX_AUTH_TOKEN_LENGTH: an unauthenticated client's
    // message is small (Q-R9: one of 1 GB was buffered whole).
    LOGOS_TRY(auto f1, next(false, AuthMessageMax, "p"));
    if (!f1) return false;
    if (f1->type != 'p') {
        fatal("08P01", std::format("expected SASL response, got message type {}", int(uint8_t(f1->type))));
        return false;
    }
    pgwire::Reader r(f1->body);
    const auto mech = std::string(r.str());
    const auto len = r.i32();
    const auto first = std::string(r.bytes(size_t(len < 0 ? 0 : len)));
    if (!r.done() || mech != "SCRAM-SHA-256") {
        fatal("28000", "client selected an invalid SASL authentication mechanism");
        return false;
    }
    // An unknown user goes through the exchange with a verifier of no
    // password: its proof fails as a wrong password's (no user enumeration).
    auto it = users.find(user);
    pgwire::ScramServer scram(it != users.end() ? it->second : pgwire::scram_verifier(std::to_string(random_key()), 4096));
    auto server_first = scram.first(first);
    if (!server_first) {
        fatal("08P01", "malformed SCRAM message");
        return false;
    }
    pgwire::auth_sasl_continue(out_, *server_first);
    LOGOS_TRY_VOID(flush());

    LOGOS_TRY(auto f2, next(false, AuthMessageMax, "p"));
    if (!f2) return false;
    if (f2->type != 'p') return failed();
    auto server_final = scram.final(f2->body);
    if (!server_final || it == users.end()) return failed();
    pgwire::auth_sasl_final(out_, *server_final);
    return true;
}

// ---- the lock

Expected<void> Session::enter()
{
    if (srv_.owner_ == this) return {};
    LOGOS_TRY_VOID(flush());
    return srv_.acquire(*this);
}

Expected<void> Session::ready()
{
    if (closing_) return {};
    char status = 'I';
    if (srv_.owner_ == this) {
        status = db_.transaction_status();
        if (status == 'I') {
            portals_.clear();   // a transaction's portals end with it
            srv_.release(*this);
        }
    }
    report_changes();
    // Notifications at a transaction's end (and an idle session's not sent yet).
    if (status == 'I') put_notifications(out_);
    pgwire::ready_for_query(out_, status);
    return flush();
}

// ---- statements

Expected<void> Session::before_statement(SK kind, bool& skip)
{
    skip = false;
    if (implicit_) {
        if (kind == SK::begin) {
            // BEGIN in an implicit transaction makes it the explicit one.
            implicit_ = false;
            skip = true;
            return {};
        }
        if (ends_transaction(kind)) {
            implicit_ = false;
            return {};
        }
        if (kind == SK::checkpoint) {
            LOGOS_TRY_VOID(end_implicit(true));
        }
        // PostgreSQL's: an implicit transaction is not a block (Q-R5).
        if (kind == SK::savepoint || kind == SK::release || kind == SK::rollback_to) {
            const char* what = kind == SK::savepoint ? "SAVEPOINT" : kind == SK::release ? "RELEASE SAVEPOINT" : "ROLLBACK TO SAVEPOINT";
            return sql_failure("25P01", std::format("{} can only be used in transaction blocks", what));
        }
        return {};
    }
    if (db_.transaction_status() == 'I' && kind != SK::begin && !ends_transaction(kind) && kind != SK::checkpoint &&
        kind != SK::savepoint && kind != SK::release && kind != SK::rollback_to) {
        LOGOS_TRY_VOID(db_.exec("BEGIN"));
        implicit_ = true;
    }
    return {};
}

Expected<void> Session::end_implicit(bool commit)
{
    if (!implicit_) return {};
    implicit_ = false;
    if (!db_.in_transaction()) return {};
    if (commit && db_.transaction_status() == 'T') {
        auto r = db_.exec("COMMIT");
        if (!r) {
            if (db_.in_transaction()) (void)db_.exec("ROLLBACK");
            return r;
        }
        return {};
    }
    return db_.exec("ROLLBACK");
}

void Session::after_statement(SK kind, const std::vector<std::pair<std::string, std::string>>* before)
{
    if (!reads_only(kind)) srv_.dirty_ = true;
    settings = db_.settings();
    // A SET of a reported parameter: its new value to the client now (others
    // before the ReadyForQuery).
    if (before) report_changes();
}

void Session::report_changes()
{
    // The session's settings: the database's while it holds it, else its own
    // (no swap). The told values are replaced only when one changed.
    size_t i = 0;
    auto each = [&](std::string_view k, std::string_view v) {
        if (i < reported_.size() && reported_[i].first == k) {
            if (reported_[i].second != v) {
                reported_[i].second = v;
                pgwire::parameter_status(out_, k, v);
            }
        }
        else {
            pgwire::parameter_status(out_, k, v);
            auto it = std::ranges::find(reported_, k, &std::pair<std::string, std::string>::first);
            if (it != reported_.end()) it->second = v;
            else reported_.emplace_back(k, v);
        }
        i++;
    };
    if (srv_.owner_ == this) db_.each_reported(each);
    else sql::Database::each_reported(settings, each);
}

void Session::restore(const SettingsSnapshot& snap)
{
    with_settings([&] {
        auto s = db_.settings();
        s.values = snap.values;
        s.search_path = snap.search_path;
        s.local_saved.clear();
        s.local_search_path.reset();
        db_.set_settings(std::move(s));
        return true;
    });
}

Expected<bool> Session::step(sql::Statement& st)
{
    auto r = st.step();
    if (!r) send_notices(st);
    return r;
}

void Session::send_notices(const sql::Statement& st)
{
    if (st.notices().empty()) return;
    // PostgreSQL's levels: debug5..debug1, log, notice, warning, error.
    std::string level = "notice";
    if (auto it = settings.values.find("client_min_messages"); it != settings.values.end()) level = it->second;
    if (srv_.owner_ == this) {
        auto v = db_.show("client_min_messages");
        if (v) level = *v;
    }
    for (auto& c: level) c = char(std::tolower(uint8_t(c)));
    for (const auto& n: st.notices()) {
        const bool warning = n.severity == "WARNING";
        if (level == "error" || (level == "warning" && !warning)) continue;
        auto f = pgwire::error_fields(n.severity, n.sqlstate, n.message, n.detail);
        if (!n.context.empty()) f.set('W', n.context);
        pgwire::notice_response(out_, f);
    }
}

void Session::row_description(const sql::Statement& st, const std::vector<int16_t>& formats)
{
    std::vector<pgwire::Field> fs;
    const size_t n = st.column_count();
    for (size_t i = 0; i < n; i++) {
        pgwire::Field f;
        f.name = st.column_name(i);
        const auto origin = st.column_origin(i);
        f.table_oid = origin.table_oid;
        f.column = origin.column;
        const auto t = st.column_type(i);
        f.type_oid = sql::result_oid(t);
        f.type_len = t.id == sql::TypeId::unknown ? int16_t(-1) : sql::pg_type_len(t.id);
        // The catalog's typmod (Q-R19: a timestamp(p)'s, an interval's, an
        // array's were -1; a record's mod is its shape's id, not one).
        f.type_mod = t.id == sql::TypeId::record ? -1 : sql::pg_typmod(t);
        f.format = formats.empty() ? 0 : formats.size() == 1 ? formats[0] : formats[i];
        fs.push_back(std::move(f));
    }
    pgwire::row_description(out_, fs);
}

Expected<void> Session::data_row(const sql::Statement& st, const std::vector<int16_t>& formats)
{
    const size_t n = st.column_count();
    const size_t start = out_.size();
    pgwire::Writer w(out_);
    w.begin('D').i16(int16_t(n));
    for (size_t i = 0; i < n; i++) {
        const auto& v = st.column(i);
        if (v.null) {
            w.i32(-1);
            continue;
        }
        const int16_t fmt = formats.empty() ? 0 : formats.size() == 1 ? formats[0] : formats[i];
        std::optional<std::string> bytes = fmt == 1 ? sql::to_binary(v) : sql::format(v);
        if (!bytes) {
            out_.resize(start);   // the row unsent
            return sql_failure("0A000", std::format("no {} format for the type of column \"{}\"", fmt == 1 ? "binary" : "text",
                                                    st.column_name(i)));
        }
        w.i32(int32_t(bytes->size())).bytes(*bytes);
    }
    w.end();
    return {};
}

Expected<void> Session::copy_start(sql::Statement& st)
{
    const auto dir = st.copy_direction();
    if (dir == sql::CopyDir::none) return {};
    if (dir == sql::CopyDir::out) {
        pgwire::copy_out_response(out_, st.copy_binary(), st.copy_column_count());
        st.copy_streams({.in = {}, .out = [this](std::string_view b) -> Expected<void> {
            pgwire::copy_data(out_, b);
            if (out_.size() > 65536) return flush();
            return {};
        }});
        return {};
    }
    // COPY FROM STDIN: CopyData until CopyDone or CopyFail (copyfromparse.c's
    // CopyGetData); Flush and Sync ignored, another message an error.
    pgwire::copy_in_response(out_, st.copy_binary(), st.copy_column_count());
    LOGOS_TRY_VOID(flush());
    st.copy_streams({.in = [this]() -> Expected<std::optional<std::string_view>> {
        while (true) {
            LOGOS_TRY(auto f, next(false, pgwire::MaxMessage, "QPBDECSHXFdcf"));
            if (!f) return sql_failure("08P01", "unexpected EOF on client connection with an open transaction");
            switch (f->type) {
                case 'd':
                    copy_chunk_.assign(f->body);
                    return std::optional<std::string_view>(copy_chunk_);
                case 'c': return std::optional<std::string_view>();
                case 'f': {
                    pgwire::Reader rd(f->body);
                    return sql_failure("57014", std::format("COPY from stdin failed: {}", rd.str()));
                }
                case 'H': case 'S': continue;
                default: {
                    // CopyGetData's ERROR, raised with the message unread: the
                    // error recovery's FATAL ends the connection.
                    error("08P01", std::format("unexpected message type 0x{:02X} during COPY from stdin", int(uint8_t(f->type))));
                    fatal("08P01", "terminating connection because protocol synchronization was lost");
                    return sql_failure("08P01", "protocol synchronization was lost");
                }
            }
        }
    }, .out = {}});
    return {};
}

void Session::copy_end(const sql::Statement& st)
{
    if (st.copy_direction() == sql::CopyDir::out) pgwire::copy_done(out_);
}

Expected<void> Session::simple_query(std::string_view text)
{
    if (auto c = check_text(text); !c) {
        error(c.error());
        if (srv_.owner_ == this) db_.fail_transaction();
        return ready();
    }
    // A Query ends the extended batch's unnamed statement and portal.
    preps_.erase("");
    portals_.erase("");
    err_text_ = text;
    err_offset_ = 0;
    settings.set_client_query(std::string(text));   // pg_stat_activity's (Q-R26)
    auto run = [&]() -> Expected<void> {
        LOGOS_TRY(auto stmts, sql::parse_sql(text));
        if (stmts.empty()) {
            pgwire::empty_query_response(out_);
            return {};
        }
        bool settings_only = true;
        for (const auto& s: stmts) settings_only &= lock_free(s->kind);
        // More than one statement with a LISTEN, UNLISTEN or NOTIFY: the
        // Query's implicit transaction's, its NOTIFYs folded (Q-R26).
        if (stmts.size() > 1) {
            for (const auto& s: stmts) {
                if (s->kind == SK::listen || s->kind == SK::unlisten || s->kind == SK::notify) settings_only = false;
            }
        }
        if (settings_only && srv_.owner_ != this) {
            // More than one: PostgreSQL's implicit block (SET LOCAL lasts to its
            // end; a failure undoes its SETs).
            const bool block = stmts.size() > 1;
            const auto snap = snapshot();
            auto r = with_settings([&]() -> Expected<void> {
                if (block) db_.set_implicit_block(true);
                struct End {
                    sql::Database& db;
                    bool on;
                    ~End() { if (on) db.end_implicit_block(); }
                } end{db_, block};
                for (const auto& s: stmts) {
                    if (s->kind == SK::deallocate) {
                        LOGOS_TRY(auto tag, deallocate(s->name));
                        pgwire::command_complete(out_, tag);
                        continue;
                    }
                    auto before = db_.reported();
                    err_offset_ = s->pos;
                    LOGOS_TRY(auto st, db_.prepare(s->text));
                    LOGOS_TRY_VOID(st.require_no_params());
                    if (st.column_count() > 0) row_description(st, {});
                    while (true) {
                        LOGOS_TRY(bool more, step(st));
                        if (!more) break;
                        LOGOS_TRY_VOID(data_row(st, {}));
                    }
                    send_notices(st);
                    pgwire::command_complete(out_, st.tag());
                    after_statement(s->kind, &before);
                }
                return {};
            });
            if (!r && block) restore(snap);
            return r;
        }
        LOGOS_TRY_VOID(enter());
        const bool many = stmts.size() > 1;
        for (const auto& s: stmts) {
            const SK kind = s->kind;
            if (kind == SK::deallocate) {
                if (db_.transaction_status() == 'E') {
                    return sql_failure("25P02", "current transaction is aborted, commands ignored until end of transaction block");
                }
                LOGOS_TRY(auto tag, deallocate(s->name));
                pgwire::command_complete(out_, tag);
                continue;
            }
            bool skip = false;
            if (many && db_.transaction_status() != 'E') {
                LOGOS_TRY_VOID(before_statement(kind, skip));
            }
            if (skip) {
                pgwire::command_complete(out_, "BEGIN");
                continue;
            }
            auto before = kind == SK::set || kind == SK::discard ? std::optional(db_.reported()) : std::nullopt;
            err_offset_ = s->pos;
            LOGOS_TRY(auto st, db_.prepare(s->text));
            LOGOS_TRY_VOID(st.require_no_params());
            LOGOS_TRY_VOID(copy_start(st));
            const bool rows = st.column_count() > 0;
            if (rows) row_description(st, {});
            while (true) {
                LOGOS_TRY(bool more, step(st));
                if (!more) break;
                LOGOS_TRY_VOID(data_row(st, {}));
                if (out_.size() > 65536) {
                    LOGOS_TRY_VOID(flush());
                }
            }
            send_notices(st);
            copy_end(st);
            pgwire::command_complete(out_, st.tag());
            after_statement(kind, before ? &*before : nullptr);
            if (kind == SK::discard && st.tag() == "DISCARD ALL") discard_protocol(nullptr);
        }
        return end_implicit(true);
    };
    if (auto r = run(); !r) {
        error(r.error());
        if (srv_.owner_ == this) {
            // Any error in a transaction aborts it, a parse's too (Q-R5).
            if (!implicit_) db_.fail_transaction();
            (void)end_implicit(false);
        }
    }
    return ready();
}

Expected<void> Session::parse(std::string_view body)
{
    auto m = pgwire::decode_parse(body);
    if (!m) return sql_failure("08P01", "invalid Parse message");
    if (!m->name.empty() && (preps_.contains(m->name) || with_settings([&] { return db_.find_prepared(m->name).has_value(); }))) {
        return sql_failure("42P05", std::format("prepared statement \"{}\" already exists", m->name));
    }
    LOGOS_TRY_VOID(check_text(m->query));
    parse_text_ = std::move(m->query);
    err_text_ = parse_text_;
    err_offset_ = 0;
    LOGOS_TRY(auto stmts, sql::parse_sql(parse_text_));
    if (stmts.size() > 1) return sql_failure("42601", "cannot insert multiple commands into a prepared statement");
    auto p = std::make_shared<Prep>();
    p->text = parse_text_;
    p->declared = m->param_types;
    p->empty = stmts.empty();
    if (!p->empty) {
        p->kind = stmts[0]->kind;
        p->target = stmts[0]->name;
        if (!lock_free(p->kind)) {
            LOGOS_TRY_VOID(enter());
        }
        // Parse's parameter types, PostgreSQL's: a value is cast to its
        // declared type. A type the engine does not have is inferred, as 0.
        std::vector<sql::SqlType> declared;
        for (uint32_t o: p->declared) declared.push_back(sql::type_of_oid(o).value_or(sql::SqlType{sql::TypeId::unknown}));
        LOGOS_TRY(auto st, with_settings([&] { return db_.prepare(parse_text_, declared); }));
        st.fix_result_shape();   // its client holds its description (Q-R16)
        p->st = std::move(st);
        // A named one is EXECUTE's too.
        if (!m->name.empty()) {
            LOGOS_TRY_VOID(with_settings([&] { return db_.add_prepared(m->name, *p->st); }));
        }
    }
    preps_[m->name] = std::move(p);
    pgwire::parse_complete(out_);
    return {};
}

Expected<void> Session::bind(std::string_view body)
{
    auto m = pgwire::decode_bind(body);
    if (!m) return sql_failure("08P01", "invalid Bind message");
    auto prep = find_statement(m->statement);
    if (!prep) {
        return sql_failure("26000", std::format("prepared statement \"{}\" does not exist", m->statement));
    }
    if (!m->portal.empty() && portals_.contains(m->portal)) {
        return sql_failure("42P03", std::format("cursor \"{}\" already exists", m->portal));
    }
    auto& p = *prep;
    const size_t np = m->params.size();
    if (m->param_formats.size() > 1 && m->param_formats.size() != np) {
        return sql_failure("08P01", std::format("bind message has {} parameter formats but {} parameters", m->param_formats.size(), np));
    }
    const size_t needed = p.empty ? 0 : std::max(p.st->param_count(), p.declared.size());
    if (np != needed) {
        return sql_failure("08P01", std::format("bind message supplies {} parameters, but prepared statement \"{}\" requires {}", np,
                                                m->statement, needed));
    }
    const size_t ncols = p.empty ? 0 : p.st->column_count();
    if (m->result_formats.size() > 1 && m->result_formats.size() != ncols) {
        return sql_failure("08P01", std::format("bind message has {} result formats but query has {} columns", m->result_formats.size(), ncols));
    }
    for (auto f: m->result_formats) {
        if (f != 0 && f != 1) return sql_failure("22023", std::format("unsupported format code: {}", f));
    }
    if (!p.empty && !lock_free(p.kind)) {
        LOGOS_TRY_VOID(enter());
    }
    // Another open portal of the statement keeps its run in the statement:
    // this one runs a statement of its own (Q-R9: two portals shared one
    // cursor, and a Bind reset the other's).
    std::shared_ptr<Prep> run = prep;
    if (!p.empty) {
        for (const auto& [name, q]: portals_) {
            if (name != m->portal && q.prep == prep && !q.done) {
                auto own = std::make_shared<Prep>(p);
                std::vector<sql::SqlType> declared;
                for (uint32_t o: p.declared) declared.push_back(sql::type_of_oid(o).value_or(sql::SqlType{sql::TypeId::unknown}));
                LOGOS_TRY(auto st, with_settings([&] { return db_.prepare(p.text, declared); }));
                st.fix_result_shape();   // its client holds its description (Q-R16)
                own->st = std::move(st);
                run = own;
                break;
            }
        }
    }
    if (!p.empty) {
        auto& st = *run->st;
        st.reset();
        st.clear_bindings();
        std::string keep;
        for (size_t i = 0; i < np; i++) {
            const auto& v = m->params[i];
            const int16_t fmt = m->param_formats.empty() ? 0 : m->param_formats.size() == 1 ? m->param_formats[0] : m->param_formats[i];
            sql::Value x;
            if (!v) {
                x = sql::Value::null_of(sql::TypeId::unknown);
            }
            else if (fmt == 0) {
                LOGOS_TRY_VOID(check_text(*v));
                x = sql::Value::of_text(sql::TypeId::unknown, *v);
            }
            else if (fmt == 1) {
                uint32_t oid = i < p.declared.size() ? p.declared[i] : 0;
                if (oid == 0) oid = sql::pg_type_oid(st.param_type(i));
                LOGOS_TRY(x, sql::from_binary(oid, *v, keep, int(i + 1)));
                if (!x.null && (sql::is_string(x.type) || x.type == sql::TypeId::unknown)) {
                    LOGOS_TRY_VOID(check_text(x.s));
                }
            }
            else {
                return sql_failure("22023", std::format("unsupported format code: {}", fmt));
            }
            LOGOS_TRY_VOID(st.bind(int(i + 1), x));
        }
    }
    portals_[m->portal] = Portal{run, m->result_formats, false, false, prep};
    pgwire::bind_complete(out_);
    return {};
}

Expected<void> Session::describe(std::string_view body)
{
    auto m = pgwire::decode_describe(body);
    if (!m) return sql_failure("08P01", "invalid Describe message");
    if (m->kind == 'S') {
        auto prep = find_statement(m->name);
        if (!prep) return sql_failure("26000", std::format("prepared statement \"{}\" does not exist", m->name));
        const auto& p = *prep;
        std::vector<uint32_t> oids;
        const size_t n = p.empty ? p.declared.size() : std::max(p.st->param_count(), p.declared.size());
        for (size_t i = 0; i < n; i++) {
            uint32_t o = i < p.declared.size() ? p.declared[i] : 0;
            if (o == 0) o = p.empty ? 25 : sql::result_oid(p.st->param_type(i));
            oids.push_back(o);
        }
        pgwire::parameter_description(out_, oids);
        if (returns_rows(p)) row_description(*p.st, {});
        else pgwire::no_data(out_);
        return {};
    }
    auto it = portals_.find(m->name);
    if (it == portals_.end()) {
        // An SQL cursor is a portal too (PostgreSQL's; psycopg's named cursors
        // describe theirs so): its columns, as a FETCH of it gives them.
        if (!m->name.empty()) {
            // The session's cursors only: no lock needed, as SET's.
            auto st = with_settings([&] { return db_.prepare("FETCH FORWARD 0 FROM " + sql::sql_ident(m->name)); });
            if (st) {
                row_description(*st, {});
                return {};
            }
        }
        return sql_failure("34000", std::format("portal \"{}\" does not exist", m->name));
    }
    if (returns_rows(*it->second.prep)) row_description(*it->second.prep->st, it->second.formats);
    else pgwire::no_data(out_);
    return {};
}

Expected<void> Session::execute(std::string_view body)
{
    auto m = pgwire::decode_execute(body);
    if (!m) return sql_failure("08P01", "invalid Execute message");
    auto it = portals_.find(m->portal);
    if (it == portals_.end()) return sql_failure("34000", std::format("portal \"{}\" does not exist", m->portal));
    auto& portal = it->second;
    auto& p = *portal.prep;
    if (p.empty) {
        pgwire::empty_query_response(out_);
        return {};
    }
    err_text_ = p.text;
    err_offset_ = 0;
    settings.set_client_query(p.text);   // pg_stat_activity's: the Parse's text (Q-R26)
    if (p.kind == SK::deallocate) {
        if (db_.transaction_status() == 'E' && srv_.owner_ == this) {
            return sql_failure("25P02", "current transaction is aborted, commands ignored until end of transaction block");
        }
        // The portal and its statement may go with the rest: not used after.
        const auto keep = portal.prep;
        LOGOS_TRY(auto tag, deallocate(keep->target));
        pgwire::command_complete(out_, tag);
        return {};
    }
    // LISTEN, UNLISTEN, NOTIFY in an extended batch are its implicit
    // transaction's: delivered at its end, none if it fails (Q-R26: they were
    // delivered at once, a failing batch's too, duplicates not folded).
    const bool batch_txn = p.kind == SK::listen || p.kind == SK::unlisten || p.kind == SK::notify;
    if (lock_free(p.kind) && !batch_txn && srv_.owner_ != this) {
        // The batch's implicit block: SET LOCAL lasts to its Sync, a failure
        // undoes its SETs (Q-R27).
        if (!batch_snapshot_) batch_snapshot_ = snapshot();
        return with_settings([&]() -> Expected<void> {
            db_.set_implicit_block(true, true);
            struct Off {
                sql::Database& db;
                ~Off() { db.set_implicit_block(false); }
            } off{db_};
            auto& st = *p.st;
            auto before = db_.reported();
            while (true) {
                LOGOS_TRY(bool more, step(st));
                if (!more) break;
                LOGOS_TRY_VOID(data_row(st, portal.formats));
            }
            portal.done = true;
            send_notices(st);
            pgwire::command_complete(out_, st.tag());
            after_statement(p.kind, &before);
            return {};
        });
    }
    LOGOS_TRY_VOID(enter());
    auto& st = *p.st;
    if (portal.done) {
        pgwire::command_complete(out_, st.tag());
        return {};
    }
    std::optional<std::vector<std::pair<std::string, std::string>>> before;
    if (!portal.started) {
        if (db_.transaction_status() == 'E' && p.kind != SK::rollback && p.kind != SK::commit && p.kind != SK::rollback_to) {
            return sql_failure("25P02", "current transaction is aborted, commands ignored until end of transaction block");
        }
        bool skip = false;
        LOGOS_TRY_VOID(before_statement(p.kind, skip));
        if (skip) {
            portal.done = true;
            pgwire::command_complete(out_, "BEGIN");
            return {};
        }
        portal.started = true;
        if (p.kind == SK::set || p.kind == SK::discard) before = db_.reported();   // DISCARD ALL: RESET ALL's
        LOGOS_TRY_VOID(copy_start(st));
    }
    const bool rows = st.column_count() > 0;
    int32_t sent = 0;
    while (true) {
        if (rows && m->max_rows > 0 && sent == m->max_rows) {
            pgwire::portal_suspended(out_);
            return {};
        }
        LOGOS_TRY(bool more, step(st));
        if (!more) break;
        LOGOS_TRY_VOID(data_row(st, portal.formats));
        sent++;
        if (out_.size() > 65536) {
            LOGOS_TRY_VOID(flush());
        }
    }
    portal.done = true;
    send_notices(st);
    copy_end(st);
    pgwire::command_complete(out_, st.tag());
    after_statement(p.kind, before ? &*before : nullptr);
    if (p.kind == SK::discard && st.tag() == "DISCARD ALL") {
        discard_protocol(&portal);   // this portal and its statement kept to the return
        return {};
    }
    // A transaction's end ends its portals (PostgreSQL's), a batch's COMMIT
    // too, not only its Sync (Q-R9).
    if ((p.kind == SK::commit || p.kind == SK::rollback) && !db_.in_transaction()) {
        const auto keep = portal.prep;
        portals_.clear();
    }
    return {};
}

Expected<void> Session::close(std::string_view body)
{
    auto m = pgwire::decode_close(body);
    if (!m) return sql_failure("08P01", "invalid Close message");
    if (m->kind == 'S') {
        // The statement's portals go with it (PostgreSQL's).
        if (auto it = preps_.find(m->name); it != preps_.end()) drop_statement(it);
    }
    else {
        portals_.erase(m->name);
    }
    pgwire::close_complete(out_);
    return {};
}

std::shared_ptr<Session::Prep> Session::find_statement(const std::string& name)
{
    if (auto it = preps_.find(name); it != preps_.end()) return it->second;
    if (name.empty()) return nullptr;
    auto st = with_settings([&] { return db_.find_prepared(name); });
    if (!st) return nullptr;
    // PREPARE's: its statement's kind from its text (PREPARE name AS statement).
    auto p = std::make_shared<Prep>();
    p->text = st->text();
    if (auto stmts = sql::parse_sql(p->text); stmts && stmts->size() == 1 && (*stmts)[0]->inner) {
        p->kind = (*stmts)[0]->inner->kind;
    }
    for (size_t i = 0; i < st->param_count(); i++) p->declared.push_back(0);
    p->st = std::move(*st);
    preps_[name] = p;
    return p;
}

std::map<std::string, std::shared_ptr<Session::Prep>>::iterator Session::drop_statement(
    std::map<std::string, std::shared_ptr<Prep>>::iterator it)
{
    for (auto pi = portals_.begin(); pi != portals_.end();) {
        pi = pi->second.origin == it->second ? portals_.erase(pi) : std::next(pi);
    }
    if (!it->first.empty()) with_settings([&] { return db_.drop_prepared(it->first); });
    return preps_.erase(it);
}

void Session::discard_protocol(const Portal* keep)
{
    // (The running portal holds its statements: they go with it.)
    std::erase_if(portals_, [&](const auto& kv) { return &kv.second != keep; });
    std::erase_if(preps_, [](const auto& kv) { return !kv.first.empty(); });
}

Expected<std::string> Session::deallocate(const std::string& name)
{
    if (name.empty()) {
        for (auto it = preps_.begin(); it != preps_.end();) it = it->first.empty() ? std::next(it) : drop_statement(it);
        with_settings([&] { return db_.drop_prepared(""); });
        return std::string("DEALLOCATE ALL");
    }
    auto it = preps_.find(name);
    if (it != preps_.end()) {
        drop_statement(it);
        return std::string("DEALLOCATE");
    }
    // PREPARE's, not used by the protocol yet.
    if (with_settings([&] { return db_.drop_prepared(name); })) return std::string("DEALLOCATE");
    return sql_failure("26000", std::format("prepared statement \"{}\" does not exist", name));
}

Expected<void> Session::sync()
{
    if (srv_.owner_ == this) {
        if (auto r = end_implicit(!ignore_till_sync_); !r) error(r.error());
    }
    if (auto snap = std::exchange(batch_snapshot_, std::nullopt)) {
        if (ignore_till_sync_) restore(*snap);
        else with_settings([&] { db_.end_implicit_block(); return true; });
    }
    ignore_till_sync_ = false;
    extended_ = false;
    portals_.erase("");
    return ready();
}

// ---- the server

Server::Server(sql::Database db, ServerOptions options): db_(std::move(db)), options_(std::move(options)) {}

void Server::serve(std::unique_ptr<http::TcpStream> tcp)
{
    Session s(*this, std::move(tcp));
    s.pid = next_pid_++;
    s.key = random_key();
    sessions_[s.pid] = &s;
    if (stopping_) s.abort();
    s.run();
    sessions_.erase(s.pid);
}

Expected<void> Server::acquire(Session& s)
{
    std::unique_lock lk(mutex_);
    std::chrono::milliseconds timeout = options_.lock_timeout;
    if (auto it = s.settings.values.find("lock_timeout"); it != s.settings.values.end()) {
        // 0 set: no limit, PostgreSQL's (Q-R27: the server's default).
        timeout = it->second == "0" ? std::chrono::milliseconds(std::chrono::hours(24 * 365)) : parse_ms(it->second, options_.lock_timeout);
    }
    // statement_timeout bounds the wait too (Q-R26: only lock_timeout did).
    std::optional<std::chrono::milliseconds> stmt_timeout;
    if (auto it = s.settings.values.find("statement_timeout"); it != s.settings.values.end()) {
        const auto t = parse_ms(it->second, std::chrono::milliseconds(0));
        if (t.count() > 0 && t < timeout) stmt_timeout = t;
    }
    const auto deadline = std::chrono::steady_clock::now() + (stmt_timeout ? *stmt_timeout : timeout);
    s.waiting = true;
    const bool blocked = owner_ && owner_ != &s;
    if (blocked) s.settings.set_waiting(true);
    struct Waiting {
        Session& s;
        bool blocked, acquired = false;
        ~Waiting()
        {
            s.waiting = false;
            if (blocked) s.settings.set_waiting(false, acquired);
        }
    } waiting{s, blocked};
    while (owner_ && owner_ != &s) {
        if (s.cancel_requested) {
            s.cancel_requested = false;
            return sql_failure("57014", "canceling statement due to user request");
        }
        if (stopping_) return sql_failure("57P01", "terminating connection due to administrator command");
        if (cv_.wait_until(lk, deadline) == fibers::cv_status::timeout && owner_ && owner_ != &s) {
            if (stmt_timeout) return sql_failure("57014", "canceling statement due to statement timeout");
            // PostgreSQL's message; why, in the DETAIL: one transaction at a time.
            return sql::sql_error_detail("55P03", "canceling statement due to lock timeout",
                                         "Another session's transaction holds the database (one writer at a time).");
        }
    }
    // A server stopping does not run a statement that waited (Q-R16: it ran
    // and was written after its connection was closed).
    if (stopping_) return sql_failure("57P01", "terminating connection due to administrator command");
    s.cancel_requested = false;
    owner_ = &s;
    waiting.acquired = true;
    db_.set_settings(s.settings);
    return {};
}

void Server::release(Session& s)
{
    if (owner_ != &s) return;
    s.settings = db_.settings();
    owner_ = nullptr;
    // A checkpoint due is written between two transactions: under steady
    // load the timer's tick rarely finds the database free (Q-R16: a file
    // not written for the whole of a load).
    checkpoint_if_due(false);
    cv_.notify_all();
}

void Server::cancel(int32_t pid, int32_t key)
{
    auto it = sessions_.find(pid);
    if (it == sessions_.end() || it->second->key != key) return;
    // PostgreSQL ignores a cancel when nothing runs: one sent while the
    // session was idle cancelled its next wait.
    if (!it->second->waiting) return;
    it->second->cancel_requested = true;
    cv_.notify_all();
}

void Server::checkpoint_if_due(bool force)
{
    if (options_.db.empty() || !dirty_ || owner_) return;
    if (!force && std::chrono::steady_clock::now() - last_checkpoint_ < options_.checkpoint_interval) return;
    if (auto r = db_.checkpoint(); !r) {
        std::fprintf(stderr, "msqld: %s not written: %s\n", options_.db.c_str(), to_string(r.error()).c_str());
        return;
    }
    dirty_ = false;
    last_checkpoint_ = std::chrono::steady_clock::now();
}

void Server::tick()
{
    checkpoint_if_due(false);
}

void Server::checkpoint_now()
{
    checkpoint_if_due(true);
}

void Server::stop()
{
    stopping_ = true;
    // PostgreSQL's goodbye to a session idle or waiting (Q-R16: a bare EOF);
    // one running a statement is cut.
    for (auto& [pid, s]: sessions_) {
        s->goodbye();
    }
    for (auto& [pid, s]: sessions_) s->abort();
    cv_.notify_all();
}

}
