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

// The TLS stream over reactor TCP connections, without HTTP: handshakes,
// ALPN, SNI, verification, close_notify, the per-thread error queue, and
// what OpenSSL allocates per record.

#include "http_test_support.hpp"

#include <memoria/http/tls.hpp>

#include <memoria/reactor/reactor.hpp>
#include <memoria/reactor/socket.hpp>

#include <openssl/err.h>

#include <optional>

using namespace memoria;
using namespace memoria::http;
using namespace memoria::http::tests;
using namespace std::chrono_literals;

namespace {

const reactor::IPAddress LOCALHOST(127, 0, 0, 1);

struct TlsPair {
    std::unique_ptr<TlsStream> server;
    std::unique_ptr<TlsStream> client;
};

// A connected pair of TLS streams; nothing is sent yet.
TlsPair make_pair(std::shared_ptr<TlsContext> server_ctx, std::shared_ptr<TlsContext> client_ctx, std::string_view name)
{
    auto listener = REQUIRE_OK(reactor::ServerSocket::create(LOCALHOST, 0));
    REQUIRE_OK(listener.listen());
    // The kernel completes the connection before accept().
    auto client_tcp = REQUIRE_OK(TcpStream::connect(LOCALHOST, listener.port()));
    auto conn = REQUIRE_OK(reactor::ServerSocketConnection::create(REQUIRE_OK(listener.accept())));
    REQUIRE_OK(listener.close());

    TlsPair pair;
    pair.server = REQUIRE_OK(TlsStream::server(std::move(server_ctx), TcpStream::accepted(std::move(conn))));
    pair.client = REQUIRE_OK(TlsStream::client(std::move(client_ctx), std::move(client_tcp), name));
    return pair;
}

struct Outcome {
    std::optional<Error> error;
    bool queue_empty_after{false};
    std::chrono::steady_clock::time_point start, end;
};

Outcome run_handshake(TlsStream& s)
{
    Outcome o;
    o.start = std::chrono::steady_clock::now();
    auto r = s.handshake();
    o.end = std::chrono::steady_clock::now();
    o.queue_empty_after = ERR_peek_error() == 0;
    if (!r) {
        o.error = std::move(r.error());
    }
    return o;
}

// Both handshakes at once, each in its fiber.
std::pair<Outcome, Outcome> handshake_both(TlsPair& p)
{
    Outcome server, client;
    fibers::fiber s([&] { server = run_handshake(*p.server); if (server.error) p.server->abort(); });
    fibers::fiber c([&] { client = run_handshake(*p.client); if (client.error) p.client->abort(); });
    (void)s.join();
    (void)c.join();
    return {std::move(server), std::move(client)};
}

std::string text(const std::optional<Error>& e) {
    return e ? to_string(*e) : std::string("no error");
}

std::shared_ptr<TlsContext> client_ctx(std::string ca_file, std::vector<std::string> alpn = {"http/1.1"})
{
    TlsClientConfig c;
    c.ca_file = std::move(ca_file);
    c.alpn = std::move(alpn);
    return REQUIRE_OK(TlsContext::client(c));
}

}

// A handshake, data both ways, ALPN, and close_notify: the reader of a
// stream whose peer shut down reads 0.
HTTP_TEST(tls_handshake_data_close_notify)
{
    for (std::string_view name: {std::string_view("localhost"), std::string_view("127.0.0.1")})
    {
        TlsPair p = make_pair(server_tls(), client_tls(), name);
        std::string got_by_server, got_by_client;
        std::optional<Error> server_error, client_error;

        fibers::fiber server([&]() -> Expected<void> {
            uint8_t buf[64];
            LOGOS_TRY(std::size_t n, p.server->read(buf, sizeof(buf)));
            got_by_server.assign(reinterpret_cast<char*>(buf), n);
            LOGOS_TRY_VOID(p.server->write(std::string_view("pong")));
            LOGOS_TRY_VOID(p.server->flush());
            return p.server->shutdown();
        });
        fibers::fiber client([&]() -> Expected<void> {
            LOGOS_TRY_VOID(p.client->write(std::string_view("ping")));
            LOGOS_TRY_VOID(p.client->flush());
            uint8_t buf[64];
            LOGOS_TRY(std::size_t n, p.client->read(buf, sizeof(buf)));
            got_by_client.assign(reinterpret_cast<char*>(buf), n);
            LOGOS_TRY(std::size_t end, p.client->read(buf, sizeof(buf)));
            if (end != 0) {
                return make_error(ErrorCode::INTERNAL, "read {} bytes after the server's close_notify", end);
            }
            return {};
        });
        if (auto r = server.join(); !r) server_error = std::move(r.error());
        if (auto r = client.join(); !r) client_error = std::move(r.error());

        CHECK(!server_error && !client_error, fmt::format("verify {}: no errors (server: {}; client: {})", name, text(server_error), text(client_error)));
        CHECK(got_by_server == "ping" && got_by_client == "pong", fmt::format("verify {}: data both ways", name));
        CHECK(p.server->alpn() == "http/1.1" && p.client->alpn() == "http/1.1", "ALPN selected http/1.1 on both sides");
        CHECK(p.client->stats().bytes_in > 0 && p.server->stats().bytes_in > 0, "ciphertext went both ways");
    }
}

// A peer that closes the TCP connection without close_notify: END_OF_FILE.
HTTP_TEST(tls_end_without_close_notify)
{
    TlsPair p = make_pair(server_tls(), client_tls(), "localhost");
    auto [server, client] = handshake_both(p);
    CHECK(!server.error && !client.error, "handshake");

    p.server->abort();
    uint8_t buf[16];
    auto r = p.client->read(buf, sizeof(buf));
    CHECK(!r && error_code(r.error()) == ErrorCode::END_OF_FILE,
          "the client reads END_OF_FILE: " + (r ? std::string("no error") : to_string(r.error())));
}

// The client does not trust the server's CA; the server gets its alert.
HTTP_TEST(tls_untrusted_certificate)
{
    TlsPair p = make_pair(server_tls(), client_ctx(pki().other_ca_file), "localhost");
    auto [server, client] = handshake_both(p);
    note("client: " + text(client.error));
    note("server: " + text(server.error));
    CHECK(client.error && error_code(*client.error) == ErrorCode::TLS && contains(text(client.error), "certificate verify failed"),
          "the client fails verification (ErrorCode::TLS)");
    CHECK(server.error && error_code(*server.error) == ErrorCode::TLS, "the server gets the client's alert (ErrorCode::TLS)");
}

// A trusted certificate for another name.
HTTP_TEST(tls_wrong_host_name)
{
    TlsPair p = make_pair(server_tls(), client_tls(), "b.test");
    auto [server, client] = handshake_both(p);
    note("client: " + text(client.error));
    CHECK(client.error && contains(text(client.error), "hostname mismatch"), "the client rejects a certificate for another name");
}

// The client offers only h2; the server speaks http/1.1.
HTTP_TEST(tls_alpn_mismatch)
{
    TlsPair p = make_pair(server_tls_h1(), client_ctx(pki().ca_file, {"h2"}), "localhost");
    auto [server, client] = handshake_both(p);
    note("client: " + text(client.error));
    note("server: " + text(server.error));
    CHECK(server.error && contains(text(server.error), "no application protocol"), "the server: no application protocol");
    CHECK(client.error && contains(text(client.error), "no application protocol"), "the client gets the no_application_protocol alert");
}

// SNI picks the certificate: an exact name, then a wildcard, else the default.
HTTP_TEST(tls_sni_selects_certificate)
{
    TlsServerConfig sc;
    sc.certificate = pki().localhost;
    sc.by_server_name["a.test"] = pki().a_test;
    sc.by_server_name["*.test"] = pki().b_test;
    auto server_ctx = REQUIRE_OK(TlsContext::server(sc));

    for (auto [name, ok]: {std::pair{"a.test", true}, std::pair{"b.test", true}, std::pair{"localhost", true}, std::pair{"c.test", false}})
    {
        TlsPair p = make_pair(server_ctx, client_tls(), name);
        auto [server, client] = handshake_both(p);
        if (ok) {
            CHECK(!client.error && !server.error && p.server->server_name() == name,
                  fmt::format("SNI {}: the certificate for it, verified ({})", name, text(client.error)));
        }
        else {
            CHECK(client.error && contains(text(client.error), "hostname mismatch"),
                  fmt::format("SNI {}: the wildcard's certificate, which does not cover it", name));
        }
    }
}

// Certificates and keys OpenSSL can't use are ErrorCode::TLS with the file.
HTTP_TEST(tls_certificate_files)
{
    TlsServerConfig missing;
    missing.certificate = {pki().dir + "/none.pem", pki().localhost.key_file};
    auto r1 = TlsContext::server(missing);
    CHECK(!r1 && error_code(r1.error()) == ErrorCode::TLS && contains(to_string(r1.error()), "none.pem"),
          "a missing certificate file: " + (r1 ? std::string("no error") : to_string(r1.error())));

    TlsServerConfig mismatched;
    mismatched.certificate = pki().mismatched;
    auto r2 = TlsContext::server(mismatched);
    CHECK(!r2 && error_code(r2.error()) == ErrorCode::TLS && contains(to_string(r2.error()), "mismatch"),
          "a key that does not match the certificate: " + (r2 ? std::string("no error") : to_string(r2.error())));

    TlsClientConfig cc;
    cc.ca_file = pki().dir + "/no-ca.pem";
    auto r3 = TlsContext::client(cc);
    CHECK(!r3 && error_code(r3.error()) == ErrorCode::TLS, "missing trust anchors");

    TlsServerConfig bad_alpn;
    bad_alpn.certificate = pki().localhost;
    bad_alpn.alpn = {""};
    auto r4 = TlsContext::server(bad_alpn);
    CHECK(!r4 && error_code(r4.error()) == ErrorCode::INVALID_ARGUMENT, "an empty ALPN name");
}

// OpenSSL's error queue is per thread, and every fiber of a reactor shares
// it. First the hazard with the real queue: a fiber that leaves its error in
// the queue across a switch reads the other's. Then two failing handshakes
// at once on one thread (four fibers): each connection gets its own error,
// and the queue is empty after every guarded call.
HTTP_TEST(tls_error_queue_interleaving)
{
    {
        std::string read_by_a, read_by_b;
        fibers::fiber a([&] {
            ERR_clear_error();
            ERR_raise_data(ERR_LIB_SSL, SSL_R_CERTIFICATE_VERIFY_FAILED, "connection A");
            fibers::this_fiber::yield();
            read_by_a = take_openssl_errors();
        });
        fibers::fiber b([&] {
            ERR_clear_error();
            ERR_raise_data(ERR_LIB_SSL, SSL_R_NO_APPLICATION_PROTOCOL, "connection B");
            fibers::this_fiber::yield();
            read_by_b = take_openssl_errors();
        });
        (void)a.join();
        (void)b.join();
        CHECK(contains(read_by_a, "connection B") && !contains(read_by_a, "connection A"),
              "hazard: a fiber reading the queue after a switch gets the other fiber's error");
        CHECK(read_by_b.empty(), "hazard: and the other finds its own error gone");
    }

    TlsPair a = make_pair(server_tls(), client_ctx(pki().other_ca_file), "localhost");
    TlsPair b = make_pair(server_tls_h1(), client_ctx(pki().ca_file, {"h2"}), "localhost");

    uint64_t switches = fibers::Scheduler::current().stats().switches;
    Outcome client_a, client_b, server_a, server_b;
    std::vector<fibers::fiber> fs;
    fs.emplace_back([&] { client_a = run_handshake(*a.client); a.client->abort(); });
    fs.emplace_back([&] { client_b = run_handshake(*b.client); b.client->abort(); });
    fs.emplace_back([&] { server_a = run_handshake(*a.server); a.server->abort(); });
    fs.emplace_back([&] { server_b = run_handshake(*b.server); b.server->abort(); });
    for (auto& f: fs) {
        (void)f.join();
    }
    switches = fibers::Scheduler::current().stats().switches - switches;

    auto latest_start = std::max({client_a.start, client_b.start, server_a.start, server_b.start});
    auto earliest_end = std::min({client_a.end, client_b.end, server_a.end, server_b.end});
    CHECK(latest_start < earliest_end, fmt::format("the four handshakes overlapped on one thread ({} fiber switches)", switches));

    note("client A: " + text(client_a.error));
    note("client B: " + text(client_b.error));
    note("server A: " + text(server_a.error));
    note("server B: " + text(server_b.error));
    CHECK(client_a.error && contains(text(client_a.error), "certificate verify failed") && !contains(text(client_a.error), "no application protocol"),
          "client A has its own error: certificate verify failed");
    CHECK(client_b.error && contains(text(client_b.error), "no application protocol") && !contains(text(client_b.error), "certificate verify"),
          "client B has its own error: the no_application_protocol alert");
    CHECK(server_a.error && !contains(text(server_a.error), "no application protocol"), "server A has its own error: the client's alert");
    CHECK(server_b.error && contains(text(server_b.error), "no application protocol") && !contains(text(server_b.error), "certificate"),
          "server B has its own error: no application protocol");
    CHECK(client_a.queue_empty_after && client_b.queue_empty_after && server_a.queue_empty_after && server_b.queue_empty_after,
          "the thread's error queue is empty after every guarded call");
}

// 16 MiB through the stream's own BIO, then 16 MiB echoed back while the
// client writes and reads in two fibers. A memory BIO reallocates as it
// grows and shrinks (the spike: 14289 allocations for 33 MB, about seven
// per record); the buffers here are fixed. What is left is libssl's own:
// 40-byte zeroed blocks, one per record read and three per record written
// (WPACKET bookkeeping, e.g. the TLS 1.3 record header built as AEAD
// additional data), which no BIO can remove.
HTTP_TEST(tls_bulk_transfer_allocations)
{
    TlsPair p = make_pair(server_tls(), client_tls(), "localhost");
    auto [server, client] = handshake_both(p);
    CHECK(!server.error && !client.error, "handshake");

    constexpr std::size_t TOTAL = 16 * 1024 * 1024;
    constexpr std::size_t RECORDS = TOTAL / 16384;
    std::string block(64 * 1024, 'x');

    // One way: the client writes, the server reads.
    uint64_t server_before = p.server->stats().ssl_allocations;
    uint64_t client_before = p.client->stats().ssl_allocations;
    TlsAllocStats process_before = tls_alloc_stats();
    std::size_t received = 0;
    fibers::fiber sink([&]() -> Expected<void> {
        std::vector<uint8_t> buf(32 * 1024);
        while (received < TOTAL) {
            LOGOS_TRY(std::size_t n, p.server->read(buf.data(), buf.size()));
            if (n == 0) {
                break;
            }
            received += n;
        }
        return {};
    });
    for (std::size_t sent = 0; sent < TOTAL; sent += block.size()) {
        REQUIRE_OK(p.client->write(block));
    }
    REQUIRE_OK(p.client->flush());
    REQUIRE_OK(sink.join());
    uint64_t read_allocs = p.server->stats().ssl_allocations - server_before;
    uint64_t write_allocs = p.client->stats().ssl_allocations - client_before;
    note(fmt::format("16 MiB one way ({} records): the reader made {} OpenSSL allocations ({:.1f} per record), the writer {} ({:.1f})",
                     RECORDS, read_allocs, static_cast<double>(read_allocs) / RECORDS,
                     write_allocs, static_cast<double>(write_allocs) / RECORDS));
    CHECK(received == TOTAL, "16 MiB arrived");
    CHECK(read_allocs <= RECORDS + 16, "reading: libssl's one block per record, nothing from the BIO");
    CHECK(write_allocs <= 3 * RECORDS + 16, "writing: libssl's three blocks per record, nothing from the BIO");

    // Both ways at once: the client's reader and writer are two fibers.
    std::size_t echoed = 0;
    fibers::fiber echo([&]() -> Expected<void> {
        std::vector<uint8_t> buf(32 * 1024);
        std::size_t total = 0;
        while (total < TOTAL) {
            LOGOS_TRY(std::size_t n, p.server->read(buf.data(), buf.size()));
            if (n == 0) {
                break;
            }
            LOGOS_TRY_VOID(p.server->write(buf.data(), n));
            total += n;
        }
        return p.server->flush();
    });
    fibers::fiber reader([&]() -> Expected<void> {
        std::vector<uint8_t> buf(32 * 1024);
        while (echoed < TOTAL) {
            LOGOS_TRY(std::size_t n, p.client->read(buf.data(), buf.size()));
            if (n == 0) {
                break;
            }
            echoed += n;
        }
        return {};
    });
    p.client->set_flush_on_read(false);
    for (std::size_t sent = 0; sent < TOTAL; sent += block.size()) {
        REQUIRE_OK(p.client->write(block));
    }
    REQUIRE_OK(p.client->flush());
    REQUIRE_OK(echo.join());
    REQUIRE_OK(reader.join());
    CHECK(echoed == TOTAL, "16 MiB echoed, the client reading and writing in two fibers");

    TlsAllocStats process_after = tls_alloc_stats();
    CHECK(process_after.foreign_thread == process_before.foreign_thread, "no OpenSSL allocation off the reactor thread");
}
