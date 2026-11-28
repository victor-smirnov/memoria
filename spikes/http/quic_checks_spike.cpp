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

// Checks of ngtcp2 1.16 behaviour that HRPC over QUIC relies on
// (docs/hrpc-quic.md, "Order of work", step 2):
//
//   1. a peer's RESET_STREAM code arrives in `stream_reset`, with the final
//      size;
//   2. a stream whose two sides are done is closed, and `stream_close` gets
//      the application error code and NGTCP2_STREAM_CLOSE_FLAG_APP_ERROR_CODE_SET
//      (normal end, reset both ways, reset one way, two different codes);
//   3. when MAX_STREAM_DATA goes out after
//      ngtcp2_conn_extend_max_stream_offset(), with and without window
//      auto-tuning (settings.max_stream_window);
//   4. ngtcp2_conn_set_local_transport_params() called from the server's
//      ALPN select callback changes the stream limits the client sees;
//   5. what the sending application observes when the peer sends
//      STOP_SENDING.
//
// One client and one server ngtcp2 connection run in this process. Packets
// go through in-memory queues, and time is simulated: step() advances the
// clock by 1 ms, delivers the queued packets, runs expired timers and
// writes what each side has. No sockets, no reactor. TLS is OpenSSL 3.5's
// QUIC API through libngtcp2_crypto_ossl, set up as H3Connection does
// (runtimes/http/http/h3_connection.cpp), with a self-signed P-256
// certificate made in memory.
//
// Each check prints "ok <check>: <finding>" or "FAIL <check>: <what>"; the
// program exits with 1 if any check failed. Checks 3 and 5 are
// measurements and print what was observed.

#include <ngtcp2/ngtcp2.h>
#include <ngtcp2/ngtcp2_crypto.h>
#include <ngtcp2/ngtcp2_crypto_ossl.h>

#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/rand.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>

#include <arpa/inet.h>
#include <netinet/in.h>

#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <format>
#include <memory>
#include <optional>
#include <print>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace {

// HRPC's codes from docs/hrpc-quic.md, used as sample values.
constexpr uint64_t HRPC_CANCELLED = 0x04;
constexpr uint64_t HRPC_CHANNEL_CLOSED = 0x05;
constexpr uint64_t HRPC_REFUSED = 0x07;

constexpr ngtcp2_tstamp MS = NGTCP2_MILLISECONDS;

ngtcp2_tstamp now_ts = 1'000'000'000;
uint64_t step_no = 0;
int failures = 0;

void ok(std::string_view check, const std::string& finding)
{
    std::println("ok {}: {}", check, finding);
}

void fail(std::string_view check, const std::string& what)
{
    std::println("FAIL {}: {}", check, what);
    failures++;
}

[[noreturn]] void die(const std::string& what)
{
    std::println("FAIL setup: {}", what);
    ERR_print_errors_fp(stdout);
    std::fflush(stdout);
    std::exit(1);
}

void random_bytes(uint8_t* p, std::size_t n)
{
    if (RAND_bytes(p, static_cast<int>(n)) != 1) {
        die("RAND_bytes");
    }
}

// Stream data must stay valid until it is acknowledged: ngtcp2 keeps
// pointers to it for retransmission. These buffers live for the program.
uint8_t payload[1024 * 1024];
const uint8_t call_bytes[] = "CALL message";
const uint8_t return_bytes[] = "RETURN message";

struct Event {
    std::string kind;   // "open", "reset", "close", "stop_sending", "max_stream_data"
    int64_t stream_id;
    uint64_t a;         // reset: final size; close: flags; max_stream_data: max_data
    uint64_t code;      // application error code
    uint64_t step;
};

struct Options {
    // Server: auto-tuning of the stream window (0 disables it).
    uint64_t max_stream_window = 0;
    // Server: change the transport parameters in the ALPN callback.
    bool change_params_in_alpn = false;
};

struct Endpoint;

Endpoint& self(void* ud) {return *static_cast<Endpoint*>(ud);}

struct Endpoint {
    bool server;
    const char* name;
    Options opts;
    ngtcp2_conn* conn = nullptr;
    SSL* ssl = nullptr;
    ngtcp2_crypto_ossl_ctx* ossl = nullptr;
    ngtcp2_crypto_conn_ref conn_ref{};
    sockaddr_in local{}, remote{};
    std::deque<std::vector<uint8_t>> inbox;
    std::vector<Event> events;
    // Streams whose received data this side does not credit back; check 3
    // extends them by hand.
    std::set<int64_t> hold;
    std::vector<uint8_t> received;  // count per stream is enough here
    uint64_t received_bytes = 0;
    bool handshake_done = false;
    std::optional<int> alpn_set_params_rv;

    Endpoint(bool s, const char* n, Options o): server(s), name(n), opts(o)
    {
        conn_ref.get_conn = [](ngtcp2_crypto_conn_ref* ref) {return static_cast<Endpoint*>(ref->user_data)->conn;};
        conn_ref.user_data = this;
    }

    ~Endpoint()
    {
        if (conn) {
            ngtcp2_conn_del(conn);
        }
        if (ssl) {
            SSL_set_app_data(ssl, nullptr);
            SSL_free(ssl);
        }
        if (ossl) {
            ngtcp2_crypto_ossl_ctx_del(ossl);
        }
    }

    ngtcp2_path path()
    {
        ngtcp2_path p{};
        p.local.addr = reinterpret_cast<ngtcp2_sockaddr*>(&local);
        p.local.addrlen = sizeof(local);
        p.remote.addr = reinterpret_cast<ngtcp2_sockaddr*>(&remote);
        p.remote.addrlen = sizeof(remote);
        return p;
    }

    void record(std::string kind, int64_t sid, uint64_t a, uint64_t code)
    {
        events.push_back(Event{std::move(kind), sid, a, code, step_no});
    }

    const Event* find(std::string_view kind, int64_t sid) const
    {
        for (auto& e: events) {
            if (e.kind == kind && e.stream_id == sid) {
                return &e;
            }
        }
        return nullptr;
    }

    int count(std::string_view kind, int64_t sid) const
    {
        int n = 0;
        for (auto& e: events) {
            n += e.kind == kind && e.stream_id == sid;
        }
        return n;
    }
};

void sockaddr_of(sockaddr_in& sa, const char* ip, uint16_t port)
{
    sa.sin_family = AF_INET;
    sa.sin_port = htons(port);
    inet_pton(AF_INET, ip, &sa.sin_addr);
}

// The callbacks both sides share: stream events are recorded; received
// data is credited back at once unless the stream is held.
void set_stream_callbacks(ngtcp2_callbacks& cb)
{
    cb.rand = [](uint8_t* dest, std::size_t len, const ngtcp2_rand_ctx*) {random_bytes(dest, len);};
    cb.get_new_connection_id = [](ngtcp2_conn*, ngtcp2_cid* cid, uint8_t* token, std::size_t cidlen, void*) -> int {
        random_bytes(cid->data, cidlen);
        cid->datalen = cidlen;
        random_bytes(token, NGTCP2_STATELESS_RESET_TOKENLEN);
        return 0;
    };
    cb.handshake_completed = [](ngtcp2_conn*, void* ud) -> int {
        self(ud).handshake_done = true;
        return 0;
    };
    cb.recv_stream_data = [](ngtcp2_conn* conn, uint32_t, int64_t sid, uint64_t, const uint8_t*, std::size_t len,
                             void* ud, void*) -> int {
        Endpoint& e = self(ud);
        e.received_bytes += len;
        ngtcp2_conn_extend_max_offset(conn, len);
        if (!e.hold.contains(sid)) {
            ngtcp2_conn_extend_max_stream_offset(conn, sid, len);
        }
        return 0;
    };
    cb.stream_open = [](ngtcp2_conn*, int64_t sid, void* ud) -> int {
        self(ud).record("open", sid, 0, 0);
        return 0;
    };
    cb.stream_close = [](ngtcp2_conn*, uint32_t flags, int64_t sid, uint64_t code, void* ud, void*) -> int {
        self(ud).record("close", sid, flags, code);
        return 0;
    };
    cb.stream_reset = [](ngtcp2_conn*, int64_t sid, uint64_t final_size, uint64_t code, void* ud, void*) -> int {
        self(ud).record("reset", sid, final_size, code);
        return 0;
    };
    cb.stream_stop_sending = [](ngtcp2_conn*, int64_t sid, uint64_t code, void* ud, void*) -> int {
        self(ud).record("stop_sending", sid, 0, code);
        return 0;
    };
    cb.extend_max_stream_data = [](ngtcp2_conn*, int64_t sid, uint64_t max_data, void* ud, void*) -> int {
        self(ud).record("max_stream_data", sid, max_data, 0);
        return 0;
    };
    cb.recv_crypto_data = ngtcp2_crypto_recv_crypto_data_cb;
    cb.encrypt = ngtcp2_crypto_encrypt_cb;
    cb.decrypt = ngtcp2_crypto_decrypt_cb;
    cb.hp_mask = ngtcp2_crypto_hp_mask_cb;
    cb.update_key = ngtcp2_crypto_update_key_cb;
    cb.delete_crypto_aead_ctx = ngtcp2_crypto_delete_crypto_aead_ctx_cb;
    cb.delete_crypto_cipher_ctx = ngtcp2_crypto_delete_crypto_cipher_ctx_cb;
    cb.get_path_challenge_data = ngtcp2_crypto_get_path_challenge_data_cb;
    cb.version_negotiation = ngtcp2_crypto_version_negotiation_cb;
}

const ngtcp2_callbacks& client_callbacks()
{
    static const ngtcp2_callbacks cb = [] {
        ngtcp2_callbacks c{};
        set_stream_callbacks(c);
        c.client_initial = ngtcp2_crypto_client_initial_cb;
        c.recv_retry = ngtcp2_crypto_recv_retry_cb;
        return c;
    }();
    return cb;
}

const ngtcp2_callbacks& server_callbacks()
{
    static const ngtcp2_callbacks cb = [] {
        ngtcp2_callbacks c{};
        set_stream_callbacks(c);
        c.recv_client_initial = ngtcp2_crypto_recv_client_initial_cb;
        return c;
    }();
    return cb;
}

// The parameters both sides start with. The server's uni window is 64 KiB
// for check 3.
void base_params(ngtcp2_transport_params& p)
{
    ngtcp2_transport_params_default(&p);
    p.initial_max_data = 16 * 1024 * 1024;
    p.initial_max_stream_data_bidi_local = 256 * 1024;
    p.initial_max_stream_data_bidi_remote = 256 * 1024;
    p.initial_max_stream_data_uni = 64 * 1024;
    p.initial_max_streams_bidi = 100;
    p.initial_max_streams_uni = 100;
    p.max_idle_timeout = 600 * NGTCP2_SECONDS;
    p.active_connection_id_limit = 8;
}

void log_printf(void*, const char* fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    std::vfprintf(stderr, fmt, ap);
    va_end(ap);
    std::fputc('\n', stderr);
}

void base_settings(ngtcp2_settings& s)
{
    ngtcp2_settings_default(&s);
    s.initial_ts = now_ts;
    if (std::getenv("QUIC_SPIKE_LOG")) {
        s.log_printf = log_printf;
    }
}

// TLS --------------------------------------------------------------------

constexpr std::string_view ALPN = "hrpc/1";

// The server's ALPN callback. With change_params_in_alpn it also sets new
// transport parameters: this runs inside ngtcp2_conn_read_pkt, while
// OpenSSL processes the ClientHello, before the handshake keys exist.
int select_alpn(SSL* ssl, const unsigned char** out, unsigned char* outlen, const unsigned char* in, unsigned inlen,
                void*)
{
    for (unsigned i = 0; i < inlen; i += 1u + in[i]) {
        if (i + 1u + in[i] > inlen) {
            break;
        }
        if (std::string_view(reinterpret_cast<const char*>(in + i + 1), in[i]) != ALPN) {
            continue;
        }
        *out = in + i + 1;
        *outlen = in[i];
        auto* ref = static_cast<ngtcp2_crypto_conn_ref*>(SSL_get_app_data(ssl));
        Endpoint& e = *static_cast<Endpoint*>(ref->user_data);
        if (e.opts.change_params_in_alpn) {
            // Start from the current parameters: the call replaces all of
            // them, original_dcid and the reset token included.
            ngtcp2_transport_params p = *ngtcp2_conn_get_local_transport_params(e.conn);
            p.initial_max_streams_bidi = 7;
            p.initial_max_streams_uni = 5;
            p.initial_max_stream_data_bidi_local = 11111;
            p.initial_max_stream_data_bidi_remote = 22222;
            p.initial_max_stream_data_uni = 33333;
            p.initial_max_data = 444444;
            e.alpn_set_params_rv = ngtcp2_conn_set_local_transport_params(e.conn, &p);
        }
        return SSL_TLSEXT_ERR_OK;
    }
    return SSL_TLSEXT_ERR_ALERT_FATAL;
}

struct Tls {
    SSL_CTX* server = nullptr;
    SSL_CTX* client = nullptr;

    Tls()
    {
        if (ngtcp2_crypto_ossl_init() != 0) {
            die("ngtcp2_crypto_ossl_init");
        }
        EVP_PKEY* key = EVP_EC_gen("P-256");
        X509* cert = X509_new();
        if (!key || !cert) {
            die("key or certificate");
        }
        X509_set_version(cert, 2);
        ASN1_INTEGER_set(X509_get_serialNumber(cert), 1);
        X509_gmtime_adj(X509_getm_notBefore(cert), -3600);
        X509_gmtime_adj(X509_getm_notAfter(cert), 86400);
        X509_set_pubkey(cert, key);
        X509_NAME* name = X509_get_subject_name(cert);
        X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC, reinterpret_cast<const unsigned char*>("localhost"), -1,
                                   -1, 0);
        X509_set_issuer_name(cert, name);
        if (X509_sign(cert, key, EVP_sha256()) == 0) {
            die("X509_sign");
        }

        server = SSL_CTX_new(TLS_server_method());
        if (!server || SSL_CTX_use_certificate(server, cert) != 1 || SSL_CTX_use_PrivateKey(server, key) != 1) {
            die("server SSL_CTX");
        }
        SSL_CTX_set_alpn_select_cb(server, select_alpn, nullptr);

        client = SSL_CTX_new(TLS_client_method());
        if (!client) {
            die("client SSL_CTX");
        }
        SSL_CTX_set_verify(client, SSL_VERIFY_NONE, nullptr);
        X509_free(cert);
        EVP_PKEY_free(key);
    }

    ~Tls()
    {
        SSL_CTX_free(server);
        SSL_CTX_free(client);
    }
};

Tls* tls = nullptr;

void init_tls(Endpoint& e)
{
    if (ngtcp2_crypto_ossl_ctx_new(&e.ossl, nullptr) != 0) {
        die("ngtcp2_crypto_ossl_ctx_new");
    }
    e.ssl = SSL_new(e.server ? tls->server : tls->client);
    if (!e.ssl) {
        die("SSL_new");
    }
    ngtcp2_crypto_ossl_ctx_set_ssl(e.ossl, e.ssl);
    int rv = e.server ? ngtcp2_crypto_ossl_configure_server_session(e.ssl)
                      : ngtcp2_crypto_ossl_configure_client_session(e.ssl);
    if (rv != 0) {
        die("ngtcp2_crypto_ossl_configure_*_session");
    }
    SSL_set_app_data(e.ssl, &e.conn_ref);
    if (e.server) {
        SSL_set_accept_state(e.ssl);
    }
    else {
        SSL_set_connect_state(e.ssl);
        static const unsigned char protos[] = "\x06hrpc/1";
        SSL_set_alpn_protos(e.ssl, protos, sizeof(protos) - 1);
        SSL_set_tlsext_host_name(e.ssl, "localhost");
    }
    ngtcp2_conn_set_tls_native_handle(e.conn, e.ossl);
}

// The pair and its network --------------------------------------------------

struct Pair {
    Endpoint client;
    Endpoint server;

    explicit Pair(Options server_opts): client(false, "client", {}), server(true, "server", server_opts)
    {
        sockaddr_of(client.local, "10.0.0.2", 50000);
        sockaddr_of(client.remote, "10.0.0.1", 4433);
        sockaddr_of(server.local, "10.0.0.1", 4433);
        sockaddr_of(server.remote, "10.0.0.2", 50000);

        ngtcp2_cid dcid, scid;
        dcid.datalen = 18;
        scid.datalen = 18;
        random_bytes(dcid.data, dcid.datalen);
        random_bytes(scid.data, scid.datalen);
        ngtcp2_settings settings;
        base_settings(settings);
        ngtcp2_transport_params params;
        base_params(params);
        ngtcp2_path path = client.path();
        if (ngtcp2_conn_client_new(&client.conn, &dcid, &scid, &path, NGTCP2_PROTO_VER_V1, &client_callbacks(),
                                   &settings, &params, nullptr, &client) != 0)
        {
            die("ngtcp2_conn_client_new");
        }
        init_tls(client);
    }

    Endpoint& peer(Endpoint& e) {return &e == &client ? server : client;}

    // The server's connection is made from the client's first Initial, as
    // H3Endpoint does.
    void accept(const std::vector<uint8_t>& pkt)
    {
        ngtcp2_pkt_hd hd;
        if (ngtcp2_accept(&hd, pkt.data(), pkt.size()) != 0) {
            die("ngtcp2_accept");
        }
        ngtcp2_cid scid;
        scid.datalen = 18;
        random_bytes(scid.data, scid.datalen);
        ngtcp2_settings settings;
        base_settings(settings);
        settings.max_stream_window = server.opts.max_stream_window;
        ngtcp2_transport_params params;
        base_params(params);
        params.original_dcid = hd.dcid;
        params.original_dcid_present = 1;
        random_bytes(params.stateless_reset_token, sizeof(params.stateless_reset_token));
        params.stateless_reset_token_present = 1;
        ngtcp2_path path = server.path();
        if (ngtcp2_conn_server_new(&server.conn, &hd.scid, &scid, &path, hd.version, &server_callbacks(), &settings,
                                   &params, nullptr, &server) != 0)
        {
            die("ngtcp2_conn_server_new");
        }
        init_tls(server);
    }

    // Feeds e's queued packets to it.
    void deliver(Endpoint& e)
    {
        while (!e.inbox.empty()) {
            std::vector<uint8_t> pkt = std::move(e.inbox.front());
            e.inbox.pop_front();
            if (e.server && !e.conn) {
                accept(pkt);
            }
            ngtcp2_path path = e.path();
            ngtcp2_pkt_info pi{};
            int rv = ngtcp2_conn_read_pkt(e.conn, &path, &pi, pkt.data(), pkt.size(), now_ts);
            if (rv != 0) {
                die(std::format("{} ngtcp2_conn_read_pkt: {}", e.name, ngtcp2_strerror(rv)));
            }
        }
    }

    // Writes the packets e has without stream data (ACKs, control frames,
    // retransmissions); returns their number.
    int write(Endpoint& e)
    {
        if (!e.conn) {
            return 0;
        }
        int n = 0;
        for (;;) {
            uint8_t buf[1500];
            ngtcp2_path_storage ps;
            ngtcp2_path_storage_zero(&ps);
            ngtcp2_pkt_info pi{};
            ngtcp2_ssize len = ngtcp2_conn_write_pkt(e.conn, &ps.path, &pi, buf, sizeof(buf), now_ts);
            if (len < 0) {
                die(std::format("{} ngtcp2_conn_write_pkt: {}", e.name, ngtcp2_strerror(static_cast<int>(len))));
            }
            if (len == 0) {
                return n;
            }
            peer(e).inbox.emplace_back(buf, buf + len);
            n++;
        }
    }

    void expire(Endpoint& e)
    {
        if (e.conn && ngtcp2_conn_get_expiry(e.conn) <= now_ts) {
            int rv = ngtcp2_conn_handle_expiry(e.conn, now_ts);
            if (rv != 0) {
                die(std::format("{} ngtcp2_conn_handle_expiry: {}", e.name, ngtcp2_strerror(rv)));
            }
        }
    }

    // One millisecond of the network: packets written in the previous step
    // arrive now.
    void step()
    {
        now_ts += MS;
        step_no++;
        deliver(client);
        deliver(server);
        expire(client);
        expire(server);
        write(client);
        write(server);
    }

    void run(int ms)
    {
        for (int i = 0; i < ms; i++) {
            step();
        }
    }

    // Writes data on a stream, stepping the network while congestion
    // control holds it back. Returns the bytes accepted or a negative
    // ngtcp2 error (NGTCP2_ERR_STREAM_SHUT_WR, NGTCP2_ERR_STREAM_NOT_FOUND).
    // Stops at NGTCP2_ERR_STREAM_DATA_BLOCKED.
    int64_t send(Endpoint& e, int64_t sid, std::span<const uint8_t> data, bool fin)
    {
        std::size_t off = 0;
        for (int guard = 0; guard < 10000; guard++) {
            ngtcp2_vec v{const_cast<uint8_t*>(data.data()) + off, data.size() - off};
            uint8_t buf[1500];
            ngtcp2_path_storage ps;
            ngtcp2_path_storage_zero(&ps);
            ngtcp2_pkt_info pi{};
            ngtcp2_ssize accepted = -1;
            ngtcp2_ssize len =
                ngtcp2_conn_writev_stream(e.conn, &ps.path, &pi, buf, sizeof(buf), &accepted,
                                          fin ? NGTCP2_WRITE_STREAM_FLAG_FIN : 0, sid, &v, 1, now_ts);
            if (len == NGTCP2_ERR_STREAM_DATA_BLOCKED) {
                return static_cast<int64_t>(off);
            }
            if (len == NGTCP2_ERR_STREAM_SHUT_WR || len == NGTCP2_ERR_STREAM_NOT_FOUND) {
                return len;
            }
            if (len < 0) {
                die(std::format("{} ngtcp2_conn_writev_stream: {}", e.name, ngtcp2_strerror(static_cast<int>(len))));
            }
            if (len == 0) {
                // Congestion or pacing: let the network move.
                step();
                continue;
            }
            peer(e).inbox.emplace_back(buf, buf + len);
            if (accepted >= 0) {
                off += static_cast<std::size_t>(accepted);
                if (off == data.size()) {
                    return static_cast<int64_t>(off);
                }
            }
        }
        die("send did not finish");
    }

    void handshake()
    {
        for (int i = 0; i < 300 && !(client.handshake_done && server.handshake_done); i++) {
            step();
        }
        if (!client.handshake_done || !server.handshake_done) {
            die("handshake did not complete");
        }
        run(100);
    }

    int64_t open_bidi()
    {
        int64_t sid;
        if (ngtcp2_conn_open_bidi_stream(client.conn, &sid, nullptr) != 0) {
            die("ngtcp2_conn_open_bidi_stream");
        }
        return sid;
    }

    int64_t open_uni()
    {
        int64_t sid;
        if (ngtcp2_conn_open_uni_stream(client.conn, &sid, nullptr) != 0) {
            die("ngtcp2_conn_open_uni_stream");
        }
        return sid;
    }
};

std::string describe_close(const Event* e)
{
    if (!e) {
        return "no stream_close";
    }
    return std::format("stream_close flags={} (APP_ERROR_CODE_SET {}) code=0x{:x} at step {}", e->a,
                       (e->a & NGTCP2_STREAM_CLOSE_FLAG_APP_ERROR_CODE_SET) ? "set" : "not set", e->code, e->step);
}

bool close_is(const Event* e, bool flag, uint64_t code)
{
    return e && ((e->a & NGTCP2_STREAM_CLOSE_FLAG_APP_ERROR_CODE_SET) != 0) == flag && e->code == code;
}

// Checks 1 and 2 ------------------------------------------------------------

void check_reset_and_close(Pair& p)
{
    // 2a: normal end. The client sends a CALL with FIN, the server answers
    // with FIN; once both FINs are acknowledged both sides close the stream.
    {
        int64_t sid = p.open_bidi();
        p.send(p.client, sid, call_bytes, true);
        p.run(50);
        p.send(p.server, sid, return_bytes, true);
        p.run(100);
        const Event* cc = p.client.find("close", sid);
        const Event* sc = p.server.find("close", sid);
        if (close_is(cc, false, 0) && close_is(sc, false, 0)) {
            ok("2a normal end", std::format("both sides closed stream {}; client {}; server {}", sid,
                                            describe_close(cc), describe_close(sc)));
        }
        else {
            fail("2a normal end", std::format("client {}; server {}", describe_close(cc), describe_close(sc)));
        }
    }

    // 1 and 2b: the client cancels a call it has sent part of:
    // ngtcp2_conn_shutdown_stream(HRPC_CANCELLED) sends RESET_STREAM and
    // STOP_SENDING. The server's stream_reset gets the code and the final
    // size; the STOP_SENDING makes the server's ngtcp2 reset its own side
    // with the same code; both sides close with the code.
    {
        int64_t sid = p.open_bidi();
        p.send(p.client, sid, std::span(payload, 1000), false);
        p.run(50);
        ngtcp2_conn_shutdown_stream(p.client.conn, 0, sid, HRPC_CANCELLED);
        p.run(100);
        const Event* sr = p.server.find("reset", sid);
        const Event* cr = p.client.find("reset", sid);
        if (sr && sr->code == HRPC_CANCELLED && sr->a == 1000) {
            ok("1 stream_reset", std::format("server stream_reset(stream {}, final_size={}, code=0x{:x}) at step {}",
                                             sid, sr->a, sr->code, sr->step));
        }
        else {
            fail("1 stream_reset", sr ? std::format("final_size={} code=0x{:x}", sr->a, sr->code) : "no stream_reset");
        }
        const Event* cc = p.client.find("close", sid);
        const Event* sc = p.server.find("close", sid);
        if (cr && cr->code == HRPC_CANCELLED && close_is(cc, true, HRPC_CANCELLED) &&
            close_is(sc, true, HRPC_CANCELLED))
        {
            ok("2b reset both ways",
               std::format("server's ngtcp2 answered STOP_SENDING with RESET_STREAM 0x{:x} (client stream_reset "
                           "final_size={}); client {}; server {}",
                           cr->code, cr->a, describe_close(cc), describe_close(sc)));
        }
        else {
            fail("2b reset both ways",
                 std::format("client reset {}; client {}; server {}", cr ? "seen" : "missing", describe_close(cc),
                             describe_close(sc)));
        }
    }

    // 2c: one side ends normally, the other resets. The client sends CALL
    // with FIN; the server resets its side with HRPC_REFUSED.
    {
        int64_t sid = p.open_bidi();
        p.send(p.client, sid, call_bytes, true);
        p.run(50);
        ngtcp2_conn_shutdown_stream_write(p.server.conn, 0, sid, HRPC_REFUSED);
        p.run(100);
        const Event* cr = p.client.find("reset", sid);
        const Event* cc = p.client.find("close", sid);
        const Event* sc = p.server.find("close", sid);
        if (cr && cr->code == HRPC_REFUSED && close_is(cc, true, HRPC_REFUSED) && close_is(sc, true, HRPC_REFUSED)) {
            ok("2c FIN one way, reset the other",
               std::format("client stream_reset code=0x{:x}; client {}; server {}", cr->code, describe_close(cc),
                           describe_close(sc)));
        }
        else {
            fail("2c FIN one way, reset the other",
                 std::format("client reset {}; client {}; server {}", cr ? "seen" : "missing", describe_close(cc),
                             describe_close(sc)));
        }
    }

    // 2d: two different codes. The client resets its sending side with
    // HRPC_CANCELLED; the server, after seeing it, resets its side with
    // HRPC_CHANNEL_CLOSED. stream_close reports the first code each side
    // set or received (ngtcp2_strm_set_app_error_code keeps the first).
    {
        int64_t sid = p.open_bidi();
        p.send(p.client, sid, std::span(payload, 100), false);
        p.run(50);
        ngtcp2_conn_shutdown_stream_write(p.client.conn, 0, sid, HRPC_CANCELLED);
        p.run(50);
        ngtcp2_conn_shutdown_stream_write(p.server.conn, 0, sid, HRPC_CHANNEL_CLOSED);
        p.run(100);
        const Event* sr = p.server.find("reset", sid);
        const Event* cr = p.client.find("reset", sid);
        const Event* cc = p.client.find("close", sid);
        const Event* sc = p.server.find("close", sid);
        if (sr && cr && cc && sc) {
            ok("2d two codes",
               std::format("server stream_reset 0x{:x}, client stream_reset 0x{:x}; client {}; server {} "
                           "(the first code set on a side wins)",
                           sr->code, cr->code, describe_close(cc), describe_close(sc)));
        }
        else {
            fail("2d two codes", std::format("client {}; server {}", describe_close(cc), describe_close(sc)));
        }
    }

    // 1b: RESET_STREAM after the receiver has all the data and the FIN. The
    // client sends CALL with FIN and resets before the ACK comes back, so
    // ngtcp2 still sends the RESET_STREAM (it skips it once the FIN is
    // acknowledged). Does the server get stream_reset in "Data Recvd"?
    {
        int64_t sid = p.open_bidi();
        p.send(p.client, sid, call_bytes, true);
        int rv = ngtcp2_conn_shutdown_stream_write(p.client.conn, 0, sid, HRPC_CANCELLED);
        p.run(100);
        const Event* sr = p.server.find("reset", sid);
        if (sr && sr->code == HRPC_CANCELLED) {
            ok("1b reset after FIN", std::format("rv={}; server got all data and FIN, then stream_reset(final_size={}, "
                                                 "code=0x{:x}): ngtcp2 reports it in Data Recvd",
                                                 rv, sr->a, sr->code));
        }
        else {
            ok("1b reset after FIN", std::format("rv={}; no stream_reset on the server after FIN", rv));
        }
        // After the FIN is acknowledged, a reset of the sending side sends
        // nothing.
        int64_t sid2 = p.open_bidi();
        p.send(p.client, sid2, call_bytes, true);
        p.run(100);
        ngtcp2_conn_shutdown_stream_write(p.client.conn, 0, sid2, HRPC_CANCELLED);
        p.run(100);
        const Event* sr2 = p.server.find("reset", sid2);
        ok("1c reset after FIN acked", sr2 ? std::format("server stream_reset code=0x{:x}", sr2->code)
                                           : std::string("no RESET_STREAM is sent once the FIN is acknowledged; "
                                                         "the server sees nothing"));
        ngtcp2_conn_shutdown_stream(p.server.conn, 0, sid, 0);
        ngtcp2_conn_shutdown_stream(p.server.conn, 0, sid2, 0);
        p.run(100);
    }
}

// Check 3 ---------------------------------------------------------------------

// The client fills a uni stream's 64 KiB window; the server holds the data
// back, then extends by n and writes once. Returns whether the client saw
// MAX_STREAM_DATA in that first write, and the client's credit after.
struct Grant {
    bool at_once;
    bool later;
    uint64_t credit;
};

Grant measure_extend(Pair& p, uint64_t n)
{
    int64_t sid = p.open_uni();
    p.server.hold.insert(sid);
    int64_t sent = p.send(p.client, sid, std::span(payload, 64 * 1024), false);
    if (sent != 64 * 1024 || ngtcp2_conn_get_max_stream_data_left(p.client.conn, sid) != 0) {
        die(std::format("check 3: sent {} of 64 KiB", sent));
    }
    p.run(100);
    int before = p.client.count("max_stream_data", sid);
    ngtcp2_conn_extend_max_stream_offset(p.server.conn, sid, n);
    // The next write, and nothing else.
    p.write(p.server);
    p.deliver(p.client);
    Grant g{};
    g.at_once = p.client.count("max_stream_data", sid) > before;
    p.run(200);
    g.later = !g.at_once && p.client.count("max_stream_data", sid) > before;
    g.credit = ngtcp2_conn_get_max_stream_data_left(p.client.conn, sid);
    ngtcp2_conn_shutdown_stream_write(p.client.conn, 0, sid, 0);
    p.run(50);
    return g;
}

void check_max_stream_data(Pair& p)
{
    std::string line;
    bool as_expected = true;
    for (uint64_t n: {uint64_t{1}, uint64_t{1024}, uint64_t{16 * 1024}, uint64_t{16 * 1024 + 1}, uint64_t{32 * 1024},
                      uint64_t{64 * 1024}})
    {
        Grant g = measure_extend(p, n);
        line += std::format("{}{}B: {}", line.empty() ? "" : "; ", n,
                            g.at_once ? std::format("sent in the next packet, credit {}", g.credit)
                                      : (g.later ? "sent later" : "not sent within 200 ms"));
        // ngtcp2 1.16 sends when window < 4 * (unsent_max_offset - max_offset).
        as_expected = as_expected && g.at_once == (n * 4 > 64 * 1024);
    }
    if (as_expected) {
        ok("3 MAX_STREAM_DATA threshold", "window 64 KiB, one extension each, no auto-tuning: " + line);
    }
    else {
        fail("3 MAX_STREAM_DATA threshold", line);
    }

    // Extensions add up: 4 KiB at a time, the frame goes out when the
    // unsent sum passes a quarter of the window.
    {
        int64_t sid = p.open_uni();
        p.server.hold.insert(sid);
        p.send(p.client, sid, std::span(payload, 64 * 1024), false);
        p.run(100);
        int before = p.client.count("max_stream_data", sid);
        uint64_t total = 0;
        int rounds = 0;
        while (p.client.count("max_stream_data", sid) == before && rounds < 16) {
            ngtcp2_conn_extend_max_stream_offset(p.server.conn, sid, 4096);
            total += 4096;
            rounds++;
            p.write(p.server);
            p.deliver(p.client);
        }
        uint64_t credit = ngtcp2_conn_get_max_stream_data_left(p.client.conn, sid);
        if (total == 20 * 1024 && credit == total) {
            ok("3 cumulative", std::format("4 KiB extensions: no frame until the {}th, at {} bytes unsent; then "
                                           "one MAX_STREAM_DATA carries all of it (client credit {})",
                                           rounds, total, credit));
        }
        else {
            fail("3 cumulative", std::format("frame after {} rounds, {} bytes, credit {}", rounds, total, credit));
        }
        ngtcp2_conn_shutdown_stream_write(p.client.conn, 0, sid, 0);
        p.run(50);
    }
}

// Auto-tuning on: the server's settings.max_stream_window is 1 MiB. Each
// round the client fills its credit and the server extends by what it got.
// When two MAX_STREAM_DATA frames go out less than 2 * smoothed RTT apart,
// ngtcp2 doubles the window and adds the difference to the grant.
void check_auto_tuning()
{
    Options opts;
    opts.max_stream_window = 1024 * 1024;
    Pair p(opts);
    p.handshake();
    int64_t sid = p.open_uni();
    p.server.hold.insert(sid);

    // Each round: the client sends all its credit, the network runs until
    // the server has it, the server extends by what it got and writes
    // once. Records the client's credit after the grant and the time since
    // the previous grant.
    uint64_t last_grant = 0;
    auto rounds = [&](int count, int gap_ms) {
        std::string out;
        uint64_t prev_rx = p.server.received_bytes;
        for (int i = 0; i < count; i++) {
            uint64_t credit = ngtcp2_conn_get_max_stream_data_left(p.client.conn, sid);
            uint64_t chunk = std::min<uint64_t>(credit, sizeof(payload));
            p.send(p.client, sid, std::span(payload, chunk), false);
            for (int k = 0; k < 50 && p.server.received_bytes - prev_rx < chunk; k++) {
                p.step();
            }
            uint64_t got = p.server.received_bytes - prev_rx;
            prev_rx = p.server.received_bytes;
            ngtcp2_conn_extend_max_stream_offset(p.server.conn, sid, got);
            p.write(p.server);
            p.deliver(p.client);
            uint64_t after = ngtcp2_conn_get_max_stream_data_left(p.client.conn, sid);
            out += std::format("{}{} KiB after {} ms", out.empty() ? "" : ", ", after / 1024,
                               last_grant ? (now_ts - last_grant) / MS : 0);
            last_grant = now_ts;
            p.run(gap_ms);
        }
        return out;
    };
    ngtcp2_conn_info info;
    std::string fast = rounds(8, 0);
    ngtcp2_conn_get_conn_info(p.server.conn, &info);
    uint64_t srtt_us = info.smoothed_rtt / 1000;
    std::string slow = rounds(3, 1000);
    ok("3 auto-tuning",
       std::format("window 64 KiB, max_stream_window 1 MiB, server smoothed RTT {} us; client credit after each grant, "
                   "grants back to back: {}; then grants 1 s apart: {}",
                   srtt_us, fast, slow));
}

// Check 4 ---------------------------------------------------------------------

void check_params_after_alpn()
{
    Options opts;
    opts.change_params_in_alpn = true;
    Pair p(opts);
    p.handshake();
    if (!p.server.alpn_set_params_rv) {
        fail("4 transport params in ALPN", "the ALPN callback did not run");
        return;
    }
    const ngtcp2_transport_params* rp = ngtcp2_conn_get_remote_transport_params(p.client.conn);
    uint64_t bidi_left = ngtcp2_conn_get_streams_bidi_left(p.client.conn);
    uint64_t uni_left = ngtcp2_conn_get_streams_uni_left(p.client.conn);
    int64_t sid = p.open_bidi();
    uint64_t bidi_credit = ngtcp2_conn_get_max_stream_data_left(p.client.conn, sid);
    int64_t usid = p.open_uni();
    uint64_t uni_credit = ngtcp2_conn_get_max_stream_data_left(p.client.conn, usid);
    std::string seen = std::format(
        "ALPN callback rv={}; client sees initial_max_streams_bidi={} uni={}, initial_max_stream_data_bidi_local={} "
        "bidi_remote={} uni={}, initial_max_data={}; streams_bidi_left={} uni_left={}; credit on a new bidi stream "
        "{}, uni {}",
        *p.server.alpn_set_params_rv, rp->initial_max_streams_bidi, rp->initial_max_streams_uni,
        rp->initial_max_stream_data_bidi_local, rp->initial_max_stream_data_bidi_remote,
        rp->initial_max_stream_data_uni, rp->initial_max_data, bidi_left, uni_left, bidi_credit, uni_credit);
    if (*p.server.alpn_set_params_rv == 0 && rp->initial_max_streams_bidi == 7 && rp->initial_max_streams_uni == 5 &&
        rp->initial_max_stream_data_bidi_local == 11111 && rp->initial_max_stream_data_bidi_remote == 22222 &&
        rp->initial_max_stream_data_uni == 33333 && rp->initial_max_data == 444444 && bidi_left == 7 &&
        uni_left == 5 && bidi_credit == 22222 && uni_credit == 33333)
    {
        ok("4 transport params in ALPN", seen);
    }
    else {
        fail("4 transport params in ALPN", seen);
    }

    // The server enforces the new limits too: the client may send only
    // 22222 bytes on its bidi stream, and the server's stream window is that.
    p.server.hold.insert(sid);
    int64_t sent = p.send(p.client, sid, std::span(payload, 64 * 1024), false);
    p.run(50);
    if (sent == 22222 && p.server.received_bytes == 22222) {
        ok("4 server window", "the client could send 22222 bytes on the bidi stream and the server took them");
    }
    else {
        fail("4 server window", std::format("sent {}, server received {}", sent, p.server.received_bytes));
    }

    // Too late: after the handshake the call fails.
    ngtcp2_transport_params tp = *ngtcp2_conn_get_local_transport_params(p.server.conn);
    int late = ngtcp2_conn_set_local_transport_params(p.server.conn, &tp);
    if (late == NGTCP2_ERR_INVALID_STATE) {
        ok("4 after the handshake", std::format("rv={} ({})", late, ngtcp2_strerror(late)));
    }
    else {
        fail("4 after the handshake", std::format("rv={}", late));
    }
}

// Check 5 ---------------------------------------------------------------------

std::string events_between(const Endpoint& e, int64_t sid, uint64_t from_step, uint64_t to_step)
{
    std::string out;
    for (auto& ev: e.events) {
        if (ev.stream_id == sid && ev.step >= from_step && ev.step <= to_step) {
            out += std::format("{}{}(code=0x{:x})", out.empty() ? "" : ", ", ev.kind, ev.code);
        }
    }
    return out.empty() ? "none" : out;
}

void check_stop_sending(Pair& p)
{
    // 5a: a channel stream (client uni). The server, the reader, stops it
    // with HRPC_CHANNEL_CLOSED. Record what the client sees: while it reads
    // the STOP_SENDING, on its next write, and when its RESET_STREAM is
    // acknowledged.
    {
        int64_t sid = p.open_uni();
        p.send(p.client, sid, std::span(payload, 1000), false);
        p.run(50);
        ngtcp2_conn_shutdown_stream_read(p.server.conn, 0, sid, HRPC_CHANNEL_CLOSED);
        p.write(p.server);   // STOP_SENDING goes out
        const Event* ss = p.server.find("stop_sending", sid);
        now_ts += MS;
        uint64_t s1 = ++step_no;
        p.deliver(p.client);
        std::string on_read = events_between(p.client, sid, s1, s1);
        uint64_t left = ngtcp2_conn_get_max_stream_data_left(p.client.conn, sid);
        int64_t wr = p.send(p.client, sid, std::span(payload, 10), false);
        int resets_out = p.write(p.client);  // ngtcp2's own RESET_STREAM
        p.run(100);
        const Event* cc = p.client.find("close", sid);
        const Event* sr = p.server.find("reset", sid);
        std::string what = std::format(
            "server stream_stop_sending(code=0x{:x}) fired when its STOP_SENDING was written (local side only); "
            "client callbacks while reading the STOP_SENDING: {}; max_stream_data_left then {}; next "
            "writev_stream on the stream: {}; the client's next write_pkt sent {} packet(s) with ngtcp2's own "
            "RESET_STREAM, server stream_reset(final_size={}, code=0x{:x}); client {}, {} ms after the STOP_SENDING "
            "arrived",
            ss ? ss->code : 0, on_read, left, wr < 0 ? ngtcp2_strerror(static_cast<int>(wr)) : std::to_string(wr),
            resets_out, sr ? sr->a : 0, sr ? sr->code : 0, describe_close(cc), cc ? cc->step - s1 : 0);
        if (on_read == "none" && wr == NGTCP2_ERR_STREAM_SHUT_WR && sr && sr->code == HRPC_CHANNEL_CLOSED &&
            close_is(cc, true, HRPC_CHANNEL_CLOSED))
        {
            ok("5a STOP_SENDING on a uni stream", what);
        }
        else {
            fail("5a STOP_SENDING on a uni stream", what);
        }
    }

    // 5b: a bidi stream whose other direction is still open. The client
    // opens it and sends CALL without FIN; the server writes part of a
    // RETURN; the client stops reading it. The server is the sender that
    // gets STOP_SENDING, and its read side is still open, so the stream
    // stays.
    {
        int64_t sid = p.open_bidi();
        p.send(p.client, sid, call_bytes, false);
        p.run(50);
        p.send(p.server, sid, std::span(payload, 1000), false);
        p.run(50);
        ngtcp2_conn_shutdown_stream_read(p.client.conn, 0, sid, HRPC_CANCELLED);
        uint64_t s0 = step_no;
        p.run(100);
        std::string seen = events_between(p.server, sid, s0, step_no);
        int64_t wr = p.send(p.server, sid, std::span(payload, 10), false);
        const Event* sc = p.server.find("close", sid);
        ok("5b STOP_SENDING, read side open",
           std::format("server callbacks in the 100 ms after the client's STOP_SENDING: {}; server writev_stream: {}; "
                       "server stream_close: {}",
                       seen, wr < 0 ? ngtcp2_strerror(static_cast<int>(wr)) : std::to_string(wr),
                       sc ? describe_close(sc) : "not yet (its read side is open)"));
        ngtcp2_conn_shutdown_stream(p.client.conn, 0, sid, HRPC_CANCELLED);
        p.run(100);
    }

    // 5c: the call-stream case of docs/hrpc-quic.md, "Cancellation": the
    // caller sent CALL with FIN (acknowledged), the callee has not written
    // its RETURN. The caller cancels with STOP_SENDING only. The callee's
    // read side is done, so once ngtcp2's automatic RESET_STREAM is
    // acknowledged the stream is closed on the callee with the code: the
    // callee learns of the cancel without writing.
    {
        int64_t sid = p.open_bidi();
        p.send(p.client, sid, call_bytes, true);
        p.run(100);
        ngtcp2_conn_shutdown_stream_read(p.client.conn, 0, sid, HRPC_CANCELLED);
        p.write(p.client);
        uint64_t s0 = step_no;
        p.run(100);
        const Event* sc = p.server.find("close", sid);
        const Event* cr = p.client.find("reset", sid);
        int64_t wr = p.send(p.server, sid, return_bytes, true);
        std::string what =
            std::format("callee {} ({} ms after the caller sent STOP_SENDING); caller stream_reset code=0x{:x}; "
                        "callee writev_stream after: {}",
                        describe_close(sc), sc ? sc->step - s0 : 0, cr ? cr->code : 0,
                        wr < 0 ? ngtcp2_strerror(static_cast<int>(wr)) : std::to_string(wr));
        if (close_is(sc, true, HRPC_CANCELLED)) {
            ok("5c STOP_SENDING on a call stream after FIN", what);
        }
        else {
            fail("5c STOP_SENDING on a call stream after FIN", what);
        }
    }
}

}

int main()
{
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    std::println("ngtcp2 {}, {}", ngtcp2_version(0)->version_str, OpenSSL_version(OPENSSL_VERSION));
    for (std::size_t i = 0; i < sizeof(payload); i++) {
        payload[i] = static_cast<uint8_t>(i * 131);
    }
    Tls t;
    tls = &t;
    {
        Pair p(Options{});
        p.handshake();
        check_reset_and_close(p);
        check_max_stream_data(p);
        check_stop_sending(p);
    }
    check_auto_tuning();
    check_params_after_alpn();
    std::println("{}", failures ? std::format("{} check(s) failed", failures) : std::string("all checks passed"));
    return failures ? 1 : 0;
}
