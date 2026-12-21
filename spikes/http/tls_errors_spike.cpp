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

// Spike A, check (c) (docs/http-design.md): OpenSSL's error queue is per
// thread, and all fibers of a reactor share it.
//
// 1. The hazard, shown with OpenSSL's real queue: a fiber that leaves its
//    error in the queue across a fiber switch reads another fiber's error.
// 2. The wrapper (common/tls.hpp, SslCall): two failing handshakes on one
//    reactor thread, interleaved (four fibers: two clients, two server
//    connections, each blocking on its socket between SSL calls). Each
//    connection gets its own error, and the queue is empty after each
//    wrapped call.
//      A: the client has no trust anchor -> "certificate verify failed";
//         the server gets the client's alert.
//      B: the client offers only http/1.1 to an h2 server -> the server's
//         "no application protocol"; the client gets the alert.

#include "common/spike.hpp"
#include "common/tls.hpp"

#include <memoria/reactor/application.hpp>
#include <memoria/reactor/reactor.hpp>
#include <memoria/reactor/socket.hpp>

#include <memoria/fibers/fiber.hpp>

#include <openssl/err.h>
#include <openssl/ssl.h>

#include <chrono>
#include <optional>
#include <string>
#include <vector>

using namespace memoria;
using namespace memoria::reactor;
using namespace memoria::spike;

namespace {

bool contains(const std::string& text, const std::string& part) {
    return text.find(part) != std::string::npos;
}

void hazard()
{
    std::string read_by_a, read_by_b;

    fibers::fiber a([&]{
        ERR_clear_error();
        ERR_raise_data(ERR_LIB_SSL, SSL_R_CERTIFICATE_VERIFY_FAILED, "connection A");
        // A naive wrapper reads the queue after a socket wait.
        fibers::this_fiber::yield();
        read_by_a = take_openssl_errors();
    });
    fibers::fiber b([&]{
        ERR_clear_error();      // what any well-behaved SSL caller does first
        ERR_raise_data(ERR_LIB_SSL, SSL_R_NO_APPLICATION_PROTOCOL, "connection B");
        fibers::this_fiber::yield();
        read_by_b = take_openssl_errors();
    });
    (void)a.join();
    (void)b.join();

    check(contains(read_by_a, "connection B") && !contains(read_by_a, "connection A"),
          "hazard: a fiber that reads the queue after a switch gets the other fiber's error: \"" + read_by_a + "\"");
    check(read_by_b.empty(), "hazard: and the other fiber finds its own error gone");
}

struct Side {
    std::string name;
    std::optional<Error> error;
    std::chrono::steady_clock::time_point start, end;
    bool queue_empty_after{false};
};

int spike_main()
{
    ShutdownOnScopeExit shutdown;
    set_reactor_thread(std::this_thread::get_id());

    hazard();

    CertAndKey cert = check_ok(make_self_signed("localhost"), "self-signed certificate");
    TlsContext server_ctx = check_ok(TlsContext::server(cert, {"h2"}), "server context");
    TlsContext untrusting = check_ok(TlsContext::client(nullptr, {"h2"}), "client context without trust anchors");
    TlsContext h1_only = check_ok(TlsContext::client(cert.cert.get(), {"http/1.1"}), "client context offering http/1.1");

    ServerSocket listener = check_ok(ServerSocket::create(IPAddress(127, 0, 0, 1), 0), "server socket");
    check_ok(listener.listen(), "listen");
    uint16_t port = listener.port();

    std::vector<Side> sides(4);
    sides[0].name = "client A";
    sides[1].name = "client B";
    sides[2].name = "server A";
    sides[3].name = "server B";

    auto run_handshake = [](Side& side, TlsStream& tls) {
        side.start = std::chrono::steady_clock::now();
        auto r = tls.handshake();
        side.end = std::chrono::steady_clock::now();
        side.queue_empty_after = ERR_peek_error() == 0;
        if (!r) {
            side.error = std::move(r.error());
        }
    };

    // Accept both connections first, then run the four handshakes at once.
    ClientSocket sock_a = check_ok(ClientSocket::create(IPAddress(127, 0, 0, 1), port), "connect A");
    ServerSocketConnection conn_a = check_ok(ServerSocketConnection::create(check_ok(listener.accept(), "accept A")), "connection A");
    ClientSocket sock_b = check_ok(ClientSocket::create(IPAddress(127, 0, 0, 1), port), "connect B");
    ServerSocketConnection conn_b = check_ok(ServerSocketConnection::create(check_ok(listener.accept(), "accept B")), "connection B");

    auto client_a = check_ok(TlsStream::create(untrusting, false, sock_a.input(), sock_a.output(), "localhost", nullptr, "client A"), "TLS client A");
    auto client_b = check_ok(TlsStream::create(h1_only, false, sock_b.input(), sock_b.output(), "localhost", nullptr, "client B"), "TLS client B");
    auto server_a = check_ok(TlsStream::create(server_ctx, true, conn_a.input(), conn_a.output(), "", nullptr, "server A"), "TLS server A");
    auto server_b = check_ok(TlsStream::create(server_ctx, true, conn_b.input(), conn_b.output(), "", nullptr, "server B"), "TLS server B");

    uint64_t switches_before = fibers::Scheduler::current().stats().switches;

    std::vector<fibers::fiber> fibers;
    fibers.emplace_back([&]{ run_handshake(sides[0], *client_a); (void)sock_a.close(); });
    fibers.emplace_back([&]{ run_handshake(sides[1], *client_b); (void)sock_b.close(); });
    fibers.emplace_back([&]{ run_handshake(sides[2], *server_a); (void)conn_a.close(); });
    fibers.emplace_back([&]{ run_handshake(sides[3], *server_b); (void)conn_b.close(); });
    for (auto& f: fibers) {
        (void)f.join();
    }
    uint64_t switches = fibers::Scheduler::current().stats().switches - switches_before;

    for (auto& s: sides) {
        report(fmt::format("{}: {}", s.name, s.error ? to_string(*s.error) : std::string("no error")));
    }

    // The four handshakes overlapped in time: they were interleaved on one
    // thread, not run one after another.
    auto latest_start = std::max({sides[0].start, sides[1].start, sides[2].start, sides[3].start});
    auto earliest_end = std::min({sides[0].end, sides[1].end, sides[2].end, sides[3].end});
    check(latest_start < earliest_end, fmt::format("the four handshakes were interleaved on one thread ({} fiber switches)", switches));

    auto text = [&](int i) { return sides[i].error ? to_string(*sides[i].error) : std::string(); };

    check(sides[0].error && contains(text(0), "certificate verify failed") && !contains(text(0), "no application protocol"),
          "client A has its own error: certificate verify failed");
    check(sides[1].error && contains(text(1), "no application protocol") && !contains(text(1), "certificate verify"),
          "client B has its own error: the no_application_protocol alert");
    check(sides[2].error && !contains(text(2), "no application protocol"),
          "server A has its own error: the client's alert");
    check(sides[3].error && contains(text(3), "no application protocol") && !contains(text(3), "certificate"),
          "server B has its own error: no application protocol");
    check(sides[0].queue_empty_after && sides[1].queue_empty_after && sides[2].queue_empty_after && sides[3].queue_empty_after,
          "the thread's error queue is empty after every wrapped call");

    check_ok(listener.close(), "close listener");
    std::printf("%s\n", failures() == 0 ? "PASSED" : "FAILED");
    return failures() == 0 ? 0 : 1;
}

}

int main(int argc, char** argv)
{
    OPENSSL_init_ssl(OPENSSL_INIT_LOAD_CONFIG, nullptr);
    return Application::run(argc, argv, [] {
        return spike_main();
    });
}
