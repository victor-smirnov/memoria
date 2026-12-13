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

#include "remote.hpp"

#ifdef MSQL_REMOTE

#include "printer.hpp"

#include <memoria/pgwire/messages.hpp>
#include <memoria/pgwire/scram.hpp>

#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>

#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <termios.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <iostream>

namespace memoria::msql {

namespace {

// ---- conninfo

std::string env(const char* name)
{
    const char* v = std::getenv(name);
    return v ? std::string(v) : std::string();
}

// ---- the CancelRequest a SIGINT sends while a query runs (async-signal-safe:
// socket, connect, write, close)

struct CancelTarget {
    sockaddr_storage addr{};
    socklen_t len{};
    int32_t pid{}, key{};
};

std::atomic<CancelTarget*> the_cancel_target{nullptr};

extern "C" void on_sigint_cancel(int)
{
    CancelTarget* t = the_cancel_target.load();
    if (!t) return;
    const int fd = ::socket(t->addr.ss_family, SOCK_STREAM, 0);
    if (fd < 0) return;
    if (::connect(fd, reinterpret_cast<sockaddr*>(&t->addr), t->len) == 0) {
        unsigned char m[16];
        auto put = [&](int at, uint32_t v) {
            m[at] = uint8_t(v >> 24);
            m[at + 1] = uint8_t(v >> 16);
            m[at + 2] = uint8_t(v >> 8);
            m[at + 3] = uint8_t(v);
        };
        put(0, 16);
        put(4, uint32_t(pgwire::CancelRequestCode));
        put(8, uint32_t(t->pid));
        put(12, uint32_t(t->key));
        (void)!::write(fd, m, sizeof m);
    }
    ::close(fd);
}

std::string md5_hex(std::string_view data)
{
    unsigned char out[EVP_MAX_MD_SIZE];
    unsigned int len = 0;
    EVP_Digest(data.data(), data.size(), out, &len, EVP_md5(), nullptr);
    static constexpr char hex[] = "0123456789abcdef";
    std::string r;
    for (unsigned i = 0; i < len; i++) {
        r += hex[out[i] >> 4];
        r += hex[out[i] & 15];
    }
    return r;
}

// ~/.pgpass (or PGPASSFILE): host:port:database:user:password, '*' any.
std::string pgpass(const std::string& host, const std::string& port, const std::string& db, const std::string& user)
{
    std::string path = env("PGPASSFILE");
    if (path.empty()) {
        const auto home = env("HOME");
        if (home.empty()) return {};
        path = home + "/.pgpass";
    }
    std::ifstream f(path);
    std::string line;
    while (std::getline(f, line)) {
        if (line.empty() || line[0] == '#') continue;
        std::vector<std::string> fs;
        std::string cur;
        for (size_t i = 0; i < line.size(); i++) {
            if (line[i] == '\\' && i + 1 < line.size()) cur += line[++i];
            else if (line[i] == ':' && fs.size() < 4) fs.push_back(std::exchange(cur, {}));
            else cur += line[i];
        }
        fs.push_back(cur);
        if (fs.size() != 5) continue;
        auto match = [](const std::string& pat, const std::string& v) { return pat == "*" || pat == v; };
        const std::string h = host.starts_with("/") ? "localhost" : host;
        if (match(fs[0], h) && match(fs[1], port) && match(fs[2], db) && match(fs[3], user)) return fs[4];
    }
    return {};
}

// A password from the terminal, not echoed.
std::optional<std::string> ask_password(const std::string& user)
{
    const int fd = ::open("/dev/tty", O_RDWR);
    if (fd < 0) return std::nullopt;
    const std::string prompt = "Password for user " + user + ": ";
    // Echo off before the prompt, as psql's simple_prompt: what is typed after
    // the prompt is neither echoed nor flushed (a flush after the prompt lost a
    // quick answer, and the read waited).
    termios old{};
    const bool tty = tcgetattr(fd, &old) == 0;
    if (tty) {
        termios t = old;
        t.c_lflag &= ~tcflag_t(ECHO);
        tcsetattr(fd, TCSAFLUSH, &t);
    }
    (void)!::write(fd, prompt.data(), prompt.size());
    std::string pw;
    char c;
    while (::read(fd, &c, 1) == 1 && c != '\n' && c != '\r') pw += c;
    if (tty) tcsetattr(fd, TCSANOW, &old);
    (void)!::write(fd, "\n", 1);
    ::close(fd);
    return pw;
}

class Remote final: public Connection {
public:
    ~Remote() override
    {
        if (fd_ >= 0) {
            std::string out;
            pgwire::terminate(out);
            (void)send_all(out);
        }
        if (ssl_) SSL_free(ssl_);
        if (ctx_) SSL_CTX_free(ctx_);
        if (fd_ >= 0) ::close(fd_);
    }

    std::optional<RunError> open(const std::map<std::string, std::string>& kv);

    std::optional<RunError> run(std::string_view sql, const std::function<void (ResultSet&&)>& out) override;
    char status() const override { return status_; }
    std::string name() const override { return db_; }
    std::string info() const override;
    std::optional<RunError> checkpoint() override
    {
        return run("CHECKPOINT", [](ResultSet&&) {});
    }
    std::vector<Notice> notices() override { return std::exchange(notices_, {}); }
    std::vector<Notification> notifications() override { return std::exchange(notifications_, {}); }

private:
    // A NotificationResponse kept for notifications().
    void keep_notification(std::string_view body)
    {
        pgwire::Reader r(body);
        Notification n;
        n.pid = r.i32();
        n.channel = std::string(r.str());
        n.payload = std::string(r.str());
        notifications_.push_back(std::move(n));
    }
    bool send_all(std::string_view bytes);
    // Bytes in; false at the end of the connection.
    bool fill();
    std::optional<pgwire::Frame> next();
    std::optional<RunError> connect_socket(const std::string& host, const std::string& port);
    std::optional<RunError> start_tls(const std::string& mode, const std::string& host, const std::string& rootcert);
    std::optional<RunError> authenticate(const std::string& password_given);
    RunError lost() const { return RunError{"FATAL", "08006", "server closed the connection unexpectedly" + (io_error_.empty() ? std::string() : ": " + io_error_), {}, {}}; }
    static RunError error_of(const pgwire::Notice& n);

    int fd_{-1};
    SSL_CTX* ctx_{};
    SSL* ssl_{};
    pgwire::FrameBuffer in_;
    char status_{'I'};
    std::string host_, port_, user_, db_, password_;
    bool unix_{};
    std::map<std::string, std::string> params_;   // ParameterStatus
    std::vector<Notice> notices_;
    std::vector<Notification> notifications_;
    CancelTarget cancel_{};
    std::string io_error_;
};

RunError Remote::error_of(const pgwire::Notice& n)
{
    RunError e;
    e.severity = n.get('S');
    e.sqlstate = n.get('C');
    e.message = n.get('M');
    e.detail = n.get('D');
    e.context = n.get('W');
    e.hint = n.get('H');
    if (auto p = n.get('P'); !p.empty()) e.position = std::atoi(p.c_str());
    return e;
}

bool Remote::send_all(std::string_view b)
{
    while (!b.empty()) {
        ssize_t n;
        if (ssl_) {
            size_t w = 0;
            n = SSL_write_ex(ssl_, b.data(), b.size(), &w) == 1 ? ssize_t(w) : -1;
        }
        else {
            n = ::send(fd_, b.data(), b.size(), MSG_NOSIGNAL);
            if (n < 0 && errno == EINTR) continue;
        }
        if (n <= 0) {
            io_error_ = std::strerror(errno);
            return false;
        }
        b.remove_prefix(size_t(n));
    }
    return true;
}

bool Remote::fill()
{
    char buf[65536];
    while (true) {
        ssize_t n;
        if (ssl_) {
            size_t r = 0;
            const int ok = SSL_read_ex(ssl_, buf, sizeof buf, &r);
            if (ok != 1) {
                const int e = SSL_get_error(ssl_, ok);
                if (e == SSL_ERROR_SYSCALL && errno == EINTR) continue;
                return false;
            }
            n = ssize_t(r);
        }
        else {
            n = ::recv(fd_, buf, sizeof buf, 0);
            if (n < 0 && errno == EINTR) continue;
        }
        if (n <= 0) {
            if (n < 0) io_error_ = std::strerror(errno);
            return false;
        }
        in_.feed(std::string_view(buf, size_t(n)));
        return true;
    }
}

std::optional<pgwire::Frame> Remote::next()
{
    while (true) {
        if (auto f = in_.next()) return f;
        if (!in_.error().empty()) {
            io_error_ = in_.error();
            return std::nullopt;
        }
        if (!fill()) return std::nullopt;
    }
}

std::optional<RunError> Remote::connect_socket(const std::string& host, const std::string& port)
{
    auto fail = [&](std::string m) { return RunError{"FATAL", "08001", std::move(m), {}, {}}; };
    if (host.starts_with("/")) {
        // A Unix socket: DIR/.s.PGSQL.PORT, as libpq's.
        unix_ = true;
        sockaddr_un a{};
        a.sun_family = AF_UNIX;
        const std::string path = host + "/.s.PGSQL." + port;
        if (path.size() >= sizeof a.sun_path) return fail("the socket path is too long: " + path);
        std::strcpy(a.sun_path, path.c_str());
        fd_ = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (fd_ < 0 || ::connect(fd_, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0) {
            return fail(std::format("connection to server on socket \"{}\" failed: {}", path, std::strerror(errno)));
        }
        std::memcpy(&cancel_.addr, &a, sizeof a);
        cancel_.len = sizeof a;
        return std::nullopt;
    }
    addrinfo hints{};
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* res = nullptr;
    if (int rc = getaddrinfo(host.c_str(), port.c_str(), &hints, &res); rc != 0) {
        return fail(std::format("could not translate host name \"{}\" to address: {}", host, gai_strerror(rc)));
    }
    std::string why;
    for (addrinfo* a = res; a; a = a->ai_next) {
        fd_ = ::socket(a->ai_family, a->ai_socktype | SOCK_CLOEXEC, a->ai_protocol);
        if (fd_ < 0) continue;
        if (::connect(fd_, a->ai_addr, a->ai_addrlen) == 0) {
            std::memcpy(&cancel_.addr, a->ai_addr, a->ai_addrlen);
            cancel_.len = socklen_t(a->ai_addrlen);
            int one = 1;
            setsockopt(fd_, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
            freeaddrinfo(res);
            return std::nullopt;
        }
        why = std::strerror(errno);
        ::close(fd_);
        fd_ = -1;
    }
    freeaddrinfo(res);
    return fail(std::format("connection to server at \"{}\", port {} failed: {}", host, port, why));
}

std::optional<RunError> Remote::start_tls(const std::string& mode, const std::string& host, const std::string& rootcert)
{
    auto fail = [&](std::string m) { return RunError{"FATAL", "08001", std::move(m), {}, {}}; };
    if (mode == "disable" || mode == "allow" || unix_) {
        if (mode != "disable" && mode != "allow" && mode != "prefer") {
            return fail(std::format("sslmode {}: no SSL over a Unix socket", mode));
        }
        return std::nullopt;
    }
    std::string out;
    pgwire::ssl_request(out);
    if (!send_all(out)) return lost();
    char answer = 0;
    ssize_t n;
    do n = ::recv(fd_, &answer, 1, 0);
    while (n < 0 && errno == EINTR);
    if (n != 1) return lost();
    if (answer == 'E') {
        // An old server's error for the request: its message follows.
        if (!fill()) return lost();
        if (auto f = next(); f && f->type == 'E') return error_of(*pgwire::decode_notice(f->body));
        return lost();
    }
    if (answer != 'S') {
        if (mode == "prefer") return std::nullopt;
        return fail("server does not support SSL, but SSL was required");
    }
    ctx_ = SSL_CTX_new(TLS_client_method());
    SSL_CTX_set_min_proto_version(ctx_, TLS1_2_VERSION);
    const bool verify = mode == "verify-ca" || mode == "verify-full";
    if (verify) {
        std::string root = rootcert;
        if (root.empty() && !env("HOME").empty()) root = env("HOME") + "/.postgresql/root.crt";
        if (root == "system" || !std::filesystem::exists(root)) {
            if (root != "system") return fail(std::format("root certificate file \"{}\" does not exist", root));
            SSL_CTX_set_default_verify_paths(ctx_);
        }
        else if (SSL_CTX_load_verify_locations(ctx_, root.c_str(), nullptr) != 1) {
            return fail(std::format("could not read root certificate file \"{}\"", root));
        }
        SSL_CTX_set_verify(ctx_, SSL_VERIFY_PEER, nullptr);
    }
    ssl_ = SSL_new(ctx_);
    SSL_set_fd(ssl_, fd_);
    static const unsigned char alpn[] = {10, 'p', 'o', 's', 't', 'g', 'r', 'e', 's', 'q', 'l'};
    SSL_set_alpn_protos(ssl_, alpn, sizeof alpn);
    in_addr a4{};
    in6_addr a6{};
    const bool ip = inet_pton(AF_INET, host.c_str(), &a4) == 1 || inet_pton(AF_INET6, host.c_str(), &a6) == 1;
    if (!ip) SSL_set_tlsext_host_name(ssl_, host.c_str());
    if (mode == "verify-full") {
        if (ip) X509_VERIFY_PARAM_set1_ip_asc(SSL_get0_param(ssl_), host.c_str());
        else SSL_set1_host(ssl_, host.c_str());
    }
    if (SSL_connect(ssl_) != 1) {
        char buf[256];
        ERR_error_string_n(ERR_get_error(), buf, sizeof buf);
        return fail(std::format("SSL error: {}", buf));
    }
    return std::nullopt;
}

std::optional<RunError> Remote::authenticate(const std::string& password_given)
{
    auto password = [&]() -> std::optional<std::string> {
        if (!password_given.empty()) return password_given;
        if (auto p = env("PGPASSWORD"); !p.empty()) return p;
        if (auto p = pgpass(host_, port_, db_, user_); !p.empty()) return p;
        return ask_password(user_);
    };
    auto no_password = RunError{"FATAL", "08004", "fe_sendauth: no password supplied", {}, {}};
    std::optional<pgwire::ScramClient> scram;
    while (true) {
        auto f = next();
        if (!f) return lost();
        if (f->type == 'E') return error_of(*pgwire::decode_notice(f->body));
        if (f->type == 'v') continue;   // NegotiateProtocolVersion: 3.0 is all we ask for
        if (f->type != 'R') return RunError{"FATAL", "08P01", std::format("unexpected message type {} during authentication", f->type), {}, {}};
        auto a = pgwire::decode_auth(f->body);
        if (!a) return RunError{"FATAL", "08P01", "invalid authentication request", {}, {}};
        std::string out;
        switch (a->kind) {
            case pgwire::Auth::ok: return std::nullopt;
            case pgwire::Auth::cleartext: {
                auto pw = password();
                if (!pw) return no_password;
                pgwire::password(out, *pw);
                break;
            }
            case pgwire::Auth::md5: {
                auto pw = password();
                if (!pw) return no_password;
                pgwire::password(out, "md5" + md5_hex(md5_hex(*pw + user_) + a->data));
                break;
            }
            case pgwire::Auth::sasl: {
                bool has = false;
                for (const auto& m: a->mechanisms) has |= m == "SCRAM-SHA-256";
                if (!has) return RunError{"FATAL", "08004", "none of the server's SASL authentication mechanisms are supported", {}, {}};
                auto pw = password();
                if (!pw) return no_password;
                scram.emplace(*pw);
                pgwire::sasl_initial_response(out, "SCRAM-SHA-256", scram->first());
                break;
            }
            case pgwire::Auth::sasl_continue: {
                if (!scram) return RunError{"FATAL", "08P01", "unexpected SASL continue", {}, {}};
                auto fin = scram->final(a->data);
                if (!fin) return RunError{"FATAL", "08P01", "malformed SCRAM message from the server", {}, {}};
                pgwire::sasl_response(out, *fin);
                break;
            }
            case pgwire::Auth::sasl_final:
                if (!scram || !scram->verify(a->data)) return RunError{"FATAL", "08P01", "the server's SCRAM signature is invalid", {}, {}};
                continue;
        }
        if (!send_all(out)) return lost();
    }
}

std::optional<RunError> Remote::open(const std::map<std::string, std::string>& kv)
{
    auto get = [&](const char* k, const char* env_name, std::string dflt) {
        if (auto it = kv.find(k); it != kv.end() && !it->second.empty()) return it->second;
        if (env_name) {
            if (auto e = env(env_name); !e.empty()) return e;
        }
        return dflt;
    };
    const std::string default_host = std::filesystem::exists("/var/run/postgresql") ? "/var/run/postgresql" : "localhost";
    host_ = get("host", "PGHOST", default_host);
    port_ = get("port", "PGPORT", "5432");
    user_ = get("user", "PGUSER", env("USER").empty() ? std::string("postgres") : env("USER"));
    db_ = get("dbname", "PGDATABASE", user_);
    password_ = get("password", nullptr, "");
    const std::string sslmode = get("sslmode", "PGSSLMODE", "prefer");
    if (sslmode != "disable" && sslmode != "allow" && sslmode != "prefer" && sslmode != "require" && sslmode != "verify-ca" &&
        sslmode != "verify-full") {
        return RunError{"FATAL", "08001", std::format("invalid sslmode value: \"{}\"", sslmode), {}, {}};
    }
    if (auto e = connect_socket(host_, port_)) return e;
    // An error after the socket connects: psql's (libpq's) form.
    auto failed = [&](RunError e) {
        const std::string where = unix_ ? std::format("connection to server on socket \"{}/.s.PGSQL.{}\" failed", host_, port_)
                                        : std::format("connection to server at \"{}\", port {} failed", host_, port_);
        e.message = where + ": " + (e.severity == "FATAL" || e.severity == "ERROR" ? e.severity + ":  " : std::string()) + e.message;
        return std::optional<RunError>(std::move(e));
    };
    if (auto e = start_tls(sslmode, host_, get("sslrootcert", "PGSSLROOTCERT", ""))) return failed(std::move(*e));

    std::vector<std::pair<std::string, std::string>> sp{{"user", user_}, {"database", db_}};
    sp.emplace_back("application_name", get("application_name", "PGAPPNAME", "msql"));
    sp.emplace_back("client_encoding", "UTF8");
    if (auto o = get("options", "PGOPTIONS", ""); !o.empty()) sp.emplace_back("options", o);
    std::string out;
    pgwire::startup(out, sp);
    if (!send_all(out)) return failed(lost());
    if (auto e = authenticate(password_)) return failed(std::move(*e));
    while (true) {
        auto f = next();
        if (!f) return failed(lost());
        if (f->type == 'S') {
            if (auto p = pgwire::decode_parameter_status(f->body)) params_[p->first] = p->second;
        }
        else if (f->type == 'K') {
            pgwire::Reader r(f->body);
            cancel_.pid = r.i32();
            cancel_.key = r.i32();
        }
        else if (f->type == 'N') {
            auto n = pgwire::decode_notice(f->body);
            if (n) notices_.push_back(Notice{n->get('S'), n->get('M'), n->get('D')});
        }
        else if (f->type == 'A') {
            keep_notification(f->body);
        }
        else if (f->type == 'E') {
            return failed(error_of(*pgwire::decode_notice(f->body)));
        }
        else if (f->type == 'Z') {
            status_ = f->body.empty() ? 'I' : f->body[0];
            return std::nullopt;
        }
    }
}

std::string Remote::info() const
{
    std::string s;
    if (unix_) {
        s = std::format("You are connected to database \"{}\" as user \"{}\" via socket in \"{}\" at port \"{}\".", db_, user_, host_, port_);
    }
    else {
        s = std::format("You are connected to database \"{}\" as user \"{}\" on host \"{}\" at port \"{}\".", db_, user_, host_, port_);
    }
    if (ssl_) {
        const unsigned char* alpn = nullptr;
        unsigned alpn_len = 0;
        SSL_get0_alpn_selected(ssl_, &alpn, &alpn_len);
        s += std::format("\nSSL connection (protocol: {}, cipher: {}, compression: off, ALPN: {})", SSL_get_version(ssl_),
                         SSL_get_cipher(ssl_), alpn_len ? std::string(reinterpret_cast<const char*>(alpn), alpn_len) : std::string("none"));
    }
    if (auto it = params_.find("server_version"); it != params_.end()) s += "\nServer: " + it->second;
    return s;
}

std::optional<RunError> Remote::run(std::string_view sql, const std::function<void (ResultSet&&)>& out)
{
    std::string msg;
    pgwire::query(msg, sql);
    if (!send_all(msg)) return lost();

    // Ctrl-C while it runs: a CancelRequest.
    struct sigaction sa{}, old{};
    sa.sa_handler = on_sigint_cancel;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESTART;
    the_cancel_target.store(&cancel_);
    sigaction(SIGINT, &sa, &old);
    struct Restore {
        struct sigaction old;
        ~Restore()
        {
            sigaction(SIGINT, &old, nullptr);
            the_cancel_target.store(nullptr);
        }
    } restore{old};

    std::optional<RunError> err;
    ResultSet cur;
    while (true) {
        auto f = next();
        if (!f) {
            status_ = 'I';
            return lost();
        }
        switch (f->type) {
            case 'T': {
                auto fs = pgwire::decode_row_description(f->body);
                cur = ResultSet{};
                cur.has_rows = true;
                if (fs) {
                    for (auto& x: *fs) {
                        cur.names.push_back(x.name);
                        cur.types.push_back(x.type_oid);
                    }
                }
                break;
            }
            case 'D': {
                auto vs = pgwire::decode_data_row(f->body);
                if (vs) cur.rows.push_back(std::move(*vs));
                break;
            }
            case 'C': {
                cur.tag = pgwire::decode_command_complete(f->body).value_or("");
                out(std::move(cur));
                cur = ResultSet{};
                break;
            }
            case 'I': cur = ResultSet{}; break;
            case 'E': {
                err = error_of(*pgwire::decode_notice(f->body));
                err->query = std::string(sql);
                break;
            }
            case 'N': {
                auto n = pgwire::decode_notice(f->body);
                if (n) notices_.push_back(Notice{n->get('S'), n->get('M'), n->get('D')});
                break;
            }
            case 'A': keep_notification(f->body); break;
            case 'S': {
                if (auto p = pgwire::decode_parameter_status(f->body)) params_[p->first] = p->second;
                break;
            }
            case 'H': cur.copy_out = true; break;   // COPY TO STDOUT: its data in CopyData
            case 'G': {
                // COPY FROM STDIN: the shell's chunks as CopyData, then CopyDone.
                std::string msg;
                if (!copy_io.in) {
                    pgwire::Writer(msg).begin('f').str("no data source for COPY FROM STDIN").end();
                    if (!send_all(msg)) return lost();
                    break;
                }
                while (auto c = copy_io.in()) {
                    pgwire::Writer(msg).begin('d').bytes(*c).end();
                    if (msg.size() >= 65536) {
                        if (!send_all(msg)) return lost();
                        msg.clear();
                    }
                }
                pgwire::Writer(msg).begin('c').end();
                if (!send_all(msg)) return lost();
                break;
            }
            case 'W': {
                std::string fail;
                pgwire::Writer(fail).begin('f').str("COPY BOTH is not supported by msql").end();
                if (!send_all(fail)) return lost();
                break;
            }
            case 'd':
                if (copy_io.out) copy_io.out(f->body);
                break;
            case 'c': break;
            case 'Z':
                status_ = f->body.empty() ? 'I' : f->body[0];
                return err;
            default: break;
        }
    }
}

}

std::unique_ptr<Connection> open_remote(const std::string& target, std::optional<RunError>& err)
{
    std::string why;
    auto kv = parse_conninfo(target, why);
    if (!kv) {
        err = RunError{"FATAL", "08001", why, {}, {}};
        return nullptr;
    }
    auto c = std::make_unique<Remote>();
    if (auto e = c->open(*kv)) {
        err = std::move(e);
        return nullptr;
    }
    return c;
}

}

#endif   // MSQL_REMOTE
