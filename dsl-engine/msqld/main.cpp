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

// msqld: a Memoria SQL database served over PostgreSQL's protocol
// (docs/msql-design.md, M3).
//
//   msqld [--db FILE] [--listen HOST:PORT] [--passwords FILE]
//         [--tls-cert FILE --tls-key FILE] [--lock-timeout MS] [--checkpoint-interval S]
//   msqld --make-verifier        a password from stdin -> its SCRAM verifier
//
// It prints "msqld: listening on HOST:PORT" when it takes connections (PORT 0:
// a free port, the line says which). SIGINT and SIGTERM end it, the database
// written to its file.

#include "server.hpp"

#include <memoria/pgwire/scram.hpp>
#include <memoria/reactor/application.hpp>
#include <memoria/reactor/reactor.hpp>
#include <memoria/reactor/socket.hpp>
#include <memoria/fibers/fiber.hpp>

#include <atomic>
#include <csignal>
#include <cstdio>
#include <fstream>
#include <iostream>
#include <string>

using namespace memoria;
using namespace memoria::reactor;

namespace {

// SIGINT and SIGTERM: blocked in the threads main() starts (the reactors'),
// so no system call of theirs is interrupted, and taken here. A thread
// started before main() may still get one: its handler sets the flag.
std::atomic<bool> the_stop_signal{false};

extern "C" void on_stop_signal(int)
{
    the_stop_signal.store(true);
}

bool stop_signal_pending()
{
    if (the_stop_signal.load()) return true;
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, SIGINT);
    sigaddset(&set, SIGTERM);
    timespec zero{0, 0};
    return sigtimedwait(&set, nullptr, &zero) > 0;
}

// "user:SCRAM-SHA-256$..." lines; '#' comments.
Expected<std::map<std::string, pgwire::ScramVerifier>> read_passwords(const std::string& path)
{
    std::ifstream f(path);
    if (!f) return make_error(ErrorCode::IO, "msqld: cannot read the password file {}", path);
    std::map<std::string, pgwire::ScramVerifier> users;
    std::string line;
    int n = 0;
    while (std::getline(f, line)) {
        n++;
        if (line.empty() || line[0] == '#') continue;
        const auto colon = line.find(':');
        auto v = colon == std::string::npos ? std::nullopt : pgwire::ScramVerifier::parse(line.substr(colon + 1));
        if (!v) {
            return make_error(ErrorCode::INVALID_ARGUMENT, "msqld: {}:{}: not \"user:SCRAM-SHA-256$...\" (msqld --make-verifier makes one)",
                              path, n);
        }
        users[line.substr(0, colon)] = *v;
    }
    return users;
}

bool loopback(const std::string& host)
{
    return host.starts_with("127.") || host == "localhost";
}

int serve()
{
    ShutdownOnScopeExit shutdown;
    auto& opts = app().options();

    msqld::ServerOptions so;
    so.db = opts.count("db") ? opts["db"].as<std::string>() : std::string();
    so.lock_timeout = std::chrono::milliseconds(opts["lock-timeout"].as<int64_t>());
    so.checkpoint_interval = std::chrono::seconds(opts["checkpoint-interval"].as<int64_t>());

    std::string listen = opts["listen"].as<std::string>();
    const auto colon = listen.rfind(':');
    if (colon == std::string::npos) {
        std::cerr << "msqld: --listen HOST:PORT, not " << listen << "\n";
        return 2;
    }
    std::string host = listen.substr(0, colon);
    if (host == "localhost") host = "127.0.0.1";
    const int port = std::atoi(listen.c_str() + colon + 1);

    if (opts.count("passwords")) {
        auto users = read_passwords(opts["passwords"].as<std::string>());
        if (!users) {
            std::cerr << to_string(users.error()) << "\n";
            return 2;
        }
        so.users = std::move(*users);
    }
    else if (!loopback(host) && !opts.count("trust")) {
        std::cerr << "msqld: a non-loopback address needs --passwords FILE (or --trust)\n";
        return 2;
    }
    if (opts.count("tls-cert") || opts.count("tls-key")) {
        if (!opts.count("tls-cert") || !opts.count("tls-key")) {
            std::cerr << "msqld: --tls-cert and --tls-key go together\n";
            return 2;
        }
        http::TlsServerConfig tc;
        tc.certificate.chain_file = opts["tls-cert"].as<std::string>();
        tc.certificate.key_file = opts["tls-key"].as<std::string>();
        tc.alpn = {"postgresql"};
        auto ctx = http::TlsContext::server(tc);
        if (!ctx) {
            std::cerr << "msqld: " << to_string(ctx.error()) << "\n";
            return 2;
        }
        so.tls = std::move(*ctx);
    }

    auto db = so.db.empty() ? sql::Database::open() : sql::Database::open(so.db);
    if (!db) {
        std::cerr << "msqld: " << to_string(db.error()) << "\n";
        return 1;
    }
    auto ip = parse_ipv4(U8StringView(host));
    if (!ip) {
        std::cerr << "msqld: not an IPv4 address: " << host << "\n";
        return 2;
    }
    auto listener = ServerSocket::create(*ip, uint16_t(port));
    if (!listener) {
        std::cerr << "msqld: " << listen << ": " << to_string(listener.error()) << "\n";
        return 1;
    }
    if (auto l = listener->listen(); !l) {
        std::cerr << "msqld: " << listen << ": " << to_string(l.error()) << "\n";
        return 1;
    }
    const uint16_t bound = listener->port();

    msqld::Server server(std::move(*db), std::move(so));
    bool closing = false;

    fibers::fiber acceptor([&] {
        while (true) {
            auto data = listener->accept();
            if (!data || closing) {
                if (data) (void)ServerSocketConnection::create(std::move(*data));   // closed with it
                return;
            }
            auto conn = ServerSocketConnection::create(std::move(*data));
            if (!conn) continue;
            auto tcp = http::TcpStream::accepted(std::move(*conn));
            // A connection's fiber: the engine's recursion (parser, binder,
            // planner) wants more than the default stack.
            fibers::fiber(fibers::attributes{"msqld session", 8u << 20}, [&server, t = std::move(tcp)]() mutable {
                server.serve(std::move(t));
            }).detach();
        }
    });

    const std::string db_name = opts.count("db") ? opts["db"].as<std::string>() : std::string("in memory");
    std::printf("msqld: listening on %s:%u, database %s\n", host.c_str(), unsigned(bound), db_name.c_str());
    std::fflush(stdout);

    auto last = std::chrono::steady_clock::now();
    while (!stop_signal_pending()) {
        fibers::this_fiber::sleep_for(std::chrono::milliseconds(100));
        if (std::chrono::steady_clock::now() - last >= std::chrono::seconds(1)) {
            server.tick();
            last = std::chrono::steady_clock::now();
        }
    }

    // Stop: no new connections, the open ones closed (their transactions
    // rolled back), the database written.
    closing = true;
    (void)listener->close();
    if (auto wake = ClientSocket::create(IPAddress(127, 0, 0, 1), bound); wake) (void)wake->close();
    acceptor.join();
    server.stop();
    while (server.sessions() > 0) fibers::this_fiber::sleep_for(std::chrono::milliseconds(10));
    server.checkpoint_now();
    return 0;
}

}

int main(int argc, char** argv)
{
    for (int i = 1; i < argc; i++) {
        if (std::string(argv[i]) == "--make-verifier") {
            std::string pw;
            std::getline(std::cin, pw);
            std::printf("%s\n", pgwire::scram_verifier(pw).text().c_str());
            return 0;
        }
    }
    std::signal(SIGPIPE, SIG_IGN);
    sigset_t stop_set;
    sigemptyset(&stop_set);
    sigaddset(&stop_set, SIGINT);
    sigaddset(&stop_set, SIGTERM);
    struct sigaction sa{};
    sa.sa_handler = on_stop_signal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESTART;
    sigaction(SIGINT, &sa, nullptr);
    sigaction(SIGTERM, &sa, nullptr);
    pthread_sigmask(SIG_BLOCK, &stop_set, nullptr);

    boost::program_options::options_description options("msqld: a Memoria SQL database over PostgreSQL's protocol");
    options.add_options()
        ("db", boost::program_options::value<std::string>(), "the database file (made when missing); none: in memory")
        ("listen", boost::program_options::value<std::string>()->default_value("127.0.0.1:5433"), "HOST:PORT (IPv4; port 0: a free one)")
        ("passwords", boost::program_options::value<std::string>(), "a file of user:SCRAM-SHA-256$... lines; none: trust")
        ("trust", "trust (no passwords) on a non-loopback address")
        ("tls-cert", boost::program_options::value<std::string>(), "TLS: the certificate chain (PEM)")
        ("tls-key", boost::program_options::value<std::string>(), "TLS: the private key (PEM)")
        ("lock-timeout", boost::program_options::value<int64_t>()->default_value(30000), "ms a statement waits for another session's transaction (a session's lock_timeout overrides)")
        ("checkpoint-interval", boost::program_options::value<int64_t>()->default_value(60), "s between writes of a changed database file")
        ("make-verifier", "read a password from stdin, print its SCRAM verifier for --passwords");

    bool tls = false;
    for (int i = 1; i < argc; i++) tls |= std::string(argv[i]).starts_with("--tls");
    if (tls) {
        if (auto r = http::init_tls(); !r) {
            std::cerr << "msqld: " << to_string(r.error()) << "\n";
            return 1;
        }
    }
    return Application::run(options, argc, argv, [] { return serve(); });
}
