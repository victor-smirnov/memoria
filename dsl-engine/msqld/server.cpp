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
#include "binary.hpp"

#include <memoria/pgwire/messages.hpp>
#include <memoria/sql/parser.hpp>
#include <memoria/sql/types.hpp>

#include <openssl/rand.h>

#include <charconv>
#include <cstdio>
#include <format>

namespace memoria::msqld {

using sql::ast::SK;

namespace {

Unexpected sql_failure(std::string_view state, std::string message)
{
    return make_error(ErrorCode::INVALID_ARGUMENT, "{} (SQLSTATE {})", message, state);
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
bool lock_free(SK k) { return k == SK::set || k == SK::show || k == SK::deallocate; }

// lock_timeout's text: an integer with an optional unit (ms by default).
std::chrono::milliseconds parse_ms(std::string_view t, std::chrono::milliseconds dflt)
{
    int64_t n = 0;
    auto [p, ec] = std::from_chars(t.data(), t.data() + t.size(), n);
    if (ec != std::errc{} || n <= 0) return dflt;
    std::string_view unit(p, size_t(t.data() + t.size() - p));
    while (!unit.empty() && unit[0] == ' ') unit.remove_prefix(1);
    if (unit == "s") return std::chrono::seconds(n);
    if (unit == "min") return std::chrono::minutes(n);
    if (unit == "h") return std::chrono::hours(n);
    return std::chrono::milliseconds(n);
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

    int32_t pid{}, key{};
    bool cancel_requested{};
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
        std::shared_ptr<Prep> prep;
        std::vector<int16_t> formats;     // Bind's result formats
        bool started{}, done{};
    };

    // I/O
    Expected<bool> fill();
    Expected<void> flush();
    // The next message (the untyped first ones before startup), or nothing at
    // the connection's end.
    Expected<std::optional<pgwire::Frame>> next(bool untyped = false);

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

    // An implicit transaction around a Query's statements and an extended
    // batch's (PostgreSQL's): opened before a statement when none is open.
    Expected<void> before_statement(SK kind, bool& skip);
    Expected<void> end_implicit(bool commit);
    void after_statement(SK kind, const std::vector<std::pair<std::string, std::string>>* before);

    void row_description(const sql::Statement& st, const std::vector<int16_t>& formats);
    // The statement's notices (S2 of docs/sql-session-messages-design.md), as
    // client_min_messages lets through.
    void send_notices(const sql::Statement& st);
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
    std::string user_;
    std::map<std::string, std::shared_ptr<Prep>> preps_;
    std::map<std::string, Portal> portals_;
    bool implicit_{};          // the open transaction is an implicit one
    bool ignore_till_sync_{};  // an extended batch failed: its messages to Sync dropped
    bool extended_{};          // an extended batch since the last Sync
};

Expected<bool> Session::fill()
{
    uint8_t buf[16384];
    LOGOS_TRY(size_t n, io_->read(buf, sizeof buf));
    if (n == 0) return false;
    in_.feed(std::string_view(reinterpret_cast<const char*>(buf), n));
    return true;
}

Expected<void> Session::flush()
{
    if (out_.empty()) return {};
    LOGOS_TRY_VOID(io_->write(reinterpret_cast<const uint8_t*>(out_.data()), out_.size()));
    out_.clear();
    return io_->flush();
}

Expected<std::optional<pgwire::Frame>> Session::next(bool untyped)
{
    while (true) {
        auto f = untyped ? in_.next_untyped() : in_.next();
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
    pgwire::error_response(out_, pgwire::error_fields("FATAL", state, message));
    (void)flush();
}

void Session::error(std::string_view state, std::string_view message)
{
    pgwire::error_response(out_, pgwire::error_fields("ERROR", state, message));
}

void Session::error(const Error& e)
{
    auto n = pgwire::error_fields("ERROR", sql::sqlstate(e), sql::sql_message(e));
    if (auto d = sql::sql_detail(e); !d.empty()) n.set('D', std::move(d));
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
    auto r = fn();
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
            LOGOS_TRY(auto f, next());
            if (!f) return {};
            const char type = f->type;
            if (ignore_till_sync_ && type != 'S' && type != 'X') continue;
            switch (type) {
                case 'Q': {
                    pgwire::Reader rd(f->body);
                    auto text = std::string(rd.str());
                    if (!rd.done()) {
                        fatal("08P01", "invalid Query message");
                        return {};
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
    // A transaction left open is rolled back.
    if (srv_.owner_ == this) {
        if (db_.in_transaction()) (void)db_.exec("ROLLBACK");
        srv_.release(*this);
    }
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
                auto r = db_.set(k, v);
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
    LOGOS_TRY(auto f1, next());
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

    LOGOS_TRY(auto f2, next());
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
    char status = 'I';
    if (srv_.owner_ == this) {
        status = db_.transaction_status();
        if (status == 'I') {
            portals_.clear();   // a transaction's portals end with it
            srv_.release(*this);
        }
    }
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
    if (before) {
        // A SET of a reported parameter: its new value to the client.
        const auto now = db_.reported();
        for (const auto& [k, v]: now) {
            bool same = false;
            for (const auto& [bk, bv]: *before) {
                if (bk == k) {
                    same = bv == v;
                    break;
                }
            }
            if (!same) pgwire::parameter_status(out_, k, v);
        }
    }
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
        pgwire::notice_response(out_, pgwire::error_fields(n.severity, n.sqlstate, n.message, n.detail));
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
        f.type_oid = result_oid(t);
        f.type_len = t.id == sql::TypeId::unknown ? int16_t(-1) : sql::pg_type_len(t.id);
        f.type_mod = t.id == sql::TypeId::record ? -1 : t.mod;   // a record's mod is its shape's id
        if ((t.id == sql::TypeId::varchar || t.id == sql::TypeId::bpchar) && t.mod >= 0) f.type_mod = t.mod + 4;   // VARHDRSZ
        else if (t.id == sql::TypeId::numeric && t.mod >= 0) f.type_mod = t.mod + 4;
        else if (t.id != sql::TypeId::varchar && t.id != sql::TypeId::bpchar && t.id != sql::TypeId::numeric) f.type_mod = -1;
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
        std::optional<std::string> bytes = fmt == 1 ? to_binary(v) : sql::format(v);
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

Expected<void> Session::simple_query(std::string_view text)
{
    // A Query ends the extended batch's unnamed statement and portal.
    preps_.erase("");
    portals_.erase("");
    err_text_ = text;
    err_offset_ = 0;
    auto run = [&]() -> Expected<void> {
        LOGOS_TRY(auto stmts, sql::parse_sql(text));
        if (stmts.empty()) {
            pgwire::empty_query_response(out_);
            return {};
        }
        bool settings_only = true;
        for (const auto& s: stmts) settings_only &= lock_free(s->kind);
        if (settings_only && srv_.owner_ != this) {
            return with_settings([&]() -> Expected<void> {
                for (const auto& s: stmts) {
                    if (s->kind == SK::deallocate) {
                        LOGOS_TRY(auto tag, deallocate(s->name));
                        pgwire::command_complete(out_, tag);
                        continue;
                    }
                    auto before = db_.reported();
                    err_offset_ = s->pos;
                    LOGOS_TRY(auto st, db_.prepare(s->text));
                    if (st.column_count() > 0) row_description(st, {});
                    while (true) {
                        LOGOS_TRY(bool more, st.step());
                        if (!more) break;
                        LOGOS_TRY_VOID(data_row(st, {}));
                    }
                    send_notices(st);
                    pgwire::command_complete(out_, st.tag());
                    after_statement(s->kind, &before);
                }
                return {};
            });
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
            auto before = kind == SK::set ? std::optional(db_.reported()) : std::nullopt;
            err_offset_ = s->pos;
            LOGOS_TRY(auto st, db_.prepare(s->text));
            const bool rows = st.column_count() > 0;
            if (rows) row_description(st, {});
            while (true) {
                LOGOS_TRY(bool more, st.step());
                if (!more) break;
                LOGOS_TRY_VOID(data_row(st, {}));
                if (out_.size() > 65536) {
                    LOGOS_TRY_VOID(flush());
                }
            }
            send_notices(st);
            pgwire::command_complete(out_, st.tag());
            after_statement(kind, before ? &*before : nullptr);
        }
        return end_implicit(true);
    };
    if (auto r = run(); !r) {
        error(r.error());
        if (srv_.owner_ == this) (void)end_implicit(false);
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
    if (np < needed || (p.empty && np > 0)) {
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
    if (!p.empty) {
        auto& st = *p.st;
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
                x = sql::Value::of_text(sql::TypeId::unknown, *v);
            }
            else if (fmt == 1) {
                uint32_t oid = i < p.declared.size() ? p.declared[i] : 0;
                if (oid == 0) oid = sql::pg_type_oid(st.param_type(i));
                LOGOS_TRY(x, from_binary(oid, *v, keep));
            }
            else {
                return sql_failure("22023", std::format("unsupported format code: {}", fmt));
            }
            LOGOS_TRY_VOID(st.bind(int(i + 1), x));
        }
    }
    portals_[m->portal] = Portal{prep, m->result_formats, false, false};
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
            if (o == 0) o = p.empty ? 25 : result_oid(p.st->param_type(i));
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
    if (lock_free(p.kind) && srv_.owner_ != this) {
        return with_settings([&]() -> Expected<void> {
            auto& st = *p.st;
            auto before = db_.reported();
            while (true) {
                LOGOS_TRY(bool more, st.step());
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
        if (p.kind == SK::set) before = db_.reported();
    }
    const bool rows = st.column_count() > 0;
    int32_t sent = 0;
    while (true) {
        if (rows && m->max_rows > 0 && sent == m->max_rows) {
            pgwire::portal_suspended(out_);
            return {};
        }
        LOGOS_TRY(bool more, st.step());
        if (!more) break;
        LOGOS_TRY_VOID(data_row(st, portal.formats));
        sent++;
        if (out_.size() > 65536) {
            LOGOS_TRY_VOID(flush());
        }
    }
    portal.done = true;
    send_notices(st);
    pgwire::command_complete(out_, st.tag());
    after_statement(p.kind, before ? &*before : nullptr);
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
        pi = pi->second.prep == it->second ? portals_.erase(pi) : std::next(pi);
    }
    if (!it->first.empty()) with_settings([&] { return db_.drop_prepared(it->first); });
    return preps_.erase(it);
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
        timeout = parse_ms(it->second, options_.lock_timeout);
    }
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (owner_ && owner_ != &s) {
        if (s.cancel_requested) {
            s.cancel_requested = false;
            return sql_failure("57014", "canceling statement due to user request");
        }
        if (stopping_) return sql_failure("57P01", "terminating connection due to administrator command");
        if (cv_.wait_until(lk, deadline) == fibers::cv_status::timeout && owner_ && owner_ != &s) {
            // PostgreSQL's message; why, in the DETAIL: one transaction at a time.
            return sql::sql_error_detail("55P03", "canceling statement due to lock timeout",
                                         "Another session's transaction holds the database (one writer at a time).");
        }
    }
    s.cancel_requested = false;
    owner_ = &s;
    db_.set_settings(s.settings);
    return {};
}

void Server::release(Session& s)
{
    if (owner_ != &s) return;
    s.settings = db_.settings();
    owner_ = nullptr;
    cv_.notify_all();
}

void Server::cancel(int32_t pid, int32_t key)
{
    auto it = sessions_.find(pid);
    if (it == sessions_.end() || it->second->key != key) return;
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
    for (auto& [pid, s]: sessions_) s->abort();
    cv_.notify_all();
}

}
