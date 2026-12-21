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
//   msqld [--db FILE | --data DIR] [--store oltp|memory] [--locale C.UTF-8|C] [--listen HOST:PORT] [--passwords FILE]
//         [--tls-cert FILE --tls-key FILE] [--lock-timeout MS] [--checkpoint-interval S] [--temp-dir DIR]
//         [--tsearch-data DIR]
//   msqld --make-verifier        a password from stdin -> its SCRAM verifier
//
// It prints "msqld: listening on HOST:PORT" when it takes connections (PORT 0:
// a free port, the line says which). SIGHUP reads pg_hba.conf again (CL6).
// SIGINT and SIGTERM end it, the databases
// written to their files. --data DIR: the directory's databases
// (docs/msqld-databases-design.md), a client naming one at its connection.

#include "server.hpp"

#include <memoria/pgwire/scram.hpp>
#include <memoria/reactor/application.hpp>
#include <memoria/reactor/reactor.hpp>
#include <memoria/reactor/socket.hpp>
#include <memoria/fibers/fiber.hpp>

#include <atomic>
#include <csignal>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>

using namespace memoria;
using namespace memoria::reactor;

namespace {

// Server::check_clients when its interval has passed (0: never).
void check_clients_if_due(msqld::Server& server, std::chrono::steady_clock::time_point& last)
{
    const auto every = server.client_check();
    if (every.count() == 0) return;
    const auto now = std::chrono::steady_clock::now();
    if (now - last < every) return;
    last = now;
    server.check_clients();
}

// SIGINT and SIGTERM: blocked in the threads main() starts (the reactors'),
// so no system call of theirs is interrupted, and taken here. A thread
// started before main() may still get one: its handler sets the flag.
std::atomic<bool> the_stop_signal{false};

extern "C" void on_stop_signal(int)
{
    the_stop_signal.store(true);
}

// CL6: SIGHUP (pg_hba.conf read again), as the stop signals.
std::atomic<bool> the_reload_signal{false};

extern "C" void on_reload_signal(int)
{
    the_reload_signal.store(true);
}

bool reload_signal_pending()
{
    if (the_reload_signal.exchange(false)) return true;
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, SIGHUP);
    timespec zero{0, 0};
    return sigtimedwait(&set, nullptr, &zero) > 0;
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
    so.data = opts.count("data") ? opts["data"].as<std::string>() : std::string();
    if (!so.db.empty() && !so.data.empty()) {
        std::cerr << "msqld: --db FILE (one database) or --data DIR (a directory's), not both\n";
        return 2;
    }
    // B-R1: a negative or overflowing budget was taken (-5 wrapped; 2^44 MiB
    // shifted to 0, the default).
    if (const int64_t mib = opts["cache-budget"].as<int64_t>(); mib < 0 || mib > (int64_t(1) << 30)) {
        std::cerr << "msqld: --cache-budget is MiB from 0 (one database's caches) to 1073741824 (1 PiB), not " << mib << "\n";
        return 2;
    }
    else {
        so.cache_budget = uint64_t(mib) << 20;
    }
    so.lock_timeout = std::chrono::milliseconds(opts["lock-timeout"].as<int64_t>());
    so.superuser = opts["superuser"].as<std::string>();
    so.superuser_for_unknown = opts.count("superuser-for-unknown") > 0;
    so.checkpoint_interval = std::chrono::seconds(opts["checkpoint-interval"].as<int64_t>());

    // The sessions' stores (docs/session-store-design.md, SS-1): --temp-dir,
    // by default TMPDIR (not under --data DIR: its files are its databases);
    // the files a crashed server left there removed.
    {
        std::string tmp = opts.count("temp-dir") ? opts["temp-dir"].as<std::string>() : std::string();
        if (!tmp.empty()) {
            std::error_code ec;
            std::filesystem::create_directories(tmp, ec);
            if (ec || !std::filesystem::is_directory(tmp)) {
                std::cerr << "msqld: --temp-dir " << tmp << " is not a directory\n";
                return 2;
            }
            sql::Database::set_temp_dir(tmp);
        }
        (void)sql::Database::remove_dead_session_files(tmp.empty() ? sql::Database::temp_dir() : tmp);
    }
    // FTS3b: text search dictionaries' files (docs/sql-fts-extensions-design.md).
    if (opts.count("tsearch-data")) {
        const std::string dir = opts["tsearch-data"].as<std::string>();
        if (!std::filesystem::is_directory(dir)) {
            std::cerr << "msqld: --tsearch-data " << dir << " is not a directory\n";
            return 2;
        }
        sql::Database::set_tsearch_data(dir);
    }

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
    // CL6: pg_hba.conf (--hba FILE, else DIR/pg_hba.conf) decides who logs in how.
    if (opts.count("hba")) so.hba = opts["hba"].as<std::string>();
    const bool hba_file = !so.hba.empty() ||
        (!so.data.empty() && std::filesystem::exists(std::filesystem::path(so.data) / "pg_hba.conf"));
    if (!opts.count("passwords") && !hba_file && !loopback(host) && !opts.count("trust")) {
        std::cerr << "msqld: a non-loopback address needs --passwords FILE, a pg_hba.conf (--hba FILE) or --trust\n";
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

    // A new file's store (docs/msqld-parallelism-design.md, P0): the OLTP
    // store by default, each commit durable; an existing file is opened as
    // the kind it is.
    const std::string store = opts["store"].as<std::string>();
    if (store != "oltp" && store != "memory" && store != "swmr") {
        std::cerr << "msqld: --store oltp, swmr or memory, not " << store << "\n";
        return 2;
    }
    so.store = store == "oltp" ? sql::StoreKind::oltp : store == "swmr" ? sql::StoreKind::swmr : sql::StoreKind::memory;
    {
        std::string lc = opts["locale"].as<std::string>();
        std::string low = lc;
        for (char& c: low) c = char(std::tolower(static_cast<unsigned char>(c)));
        if (low == "c" || low == "posix") so.locale = "C";
        else if (low == "c.utf8" || low == "c.utf-8") so.locale = "C.UTF-8";
        else {
            std::cerr << "msqld: --locale C.UTF-8 or C, not " << lc << "\n";
            return 2;
        }
    }
    // A store of branches' history (docs/sql-branches-design.md, BR3).
    so.history_retention = std::chrono::seconds(opts["history-retention"].as<int64_t>());
    if (so.history_retention.count() < 0) {
        std::cerr << "msqld: --history-retention is seconds, 0 or more\n";
        return 2;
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

    const std::string domains = so.domains = opts["domains"].as<std::string>();
    so.max_active = opts["max-active"].as<int>();
    so.max_connections = opts["max-connections"].as<int>();
    if (so.max_connections < 1 || so.max_connections > 262143) {
        std::cerr << "msqld: --max-connections " << so.max_connections << ": 1 to 262143\n";
        return 1;
    }
    sql::Database::set_server_parameter("max_connections", std::to_string(so.max_connections));
    so.rebalance = opts["rebalance"].as<bool>();
    if (const int64_t ms = opts["client-check-interval"].as<int64_t>(); ms >= 0) {
        so.client_check = std::chrono::milliseconds(ms);
    }
    else {
        std::cerr << "msqld: --client-check-interval " << ms << ": 0 (never) or more milliseconds\n";
        return 2;
    }
    // P6: long statements let their thread's other sessions run.
    if (const int64_t us = opts["statement-slice"].as<int64_t>(); us >= 0) {
        sql::set_statement_slice(std::chrono::microseconds(us), [] {
            engine().poll_io_soon();
            fibers::this_fiber::yield();
        });
    }
    else {
        std::cerr << "msqld: --statement-slice " << us << ": 0 (never) or more microseconds\n";
        return 2;
    }
    if (so.max_active < 0) {
        std::cerr << "msqld: --max-active " << so.max_active << ": 0 (no cap) or more\n";
        return 2;
    }
    // --no-sync: with threads besides the databases' own, each commit a
    // consistency point (their readers open the points only).
    if (opts.count("no-sync")) sql::Database::set_no_sync(true, engine().cpu_num() > 1);
    msqld::Server server(std::move(so));
    if (auto o = server.open(); !o) {
        std::cerr << "msqld: " << to_string(o.error()) << "\n";
        return 1;
    }
    if (auto h = server.load_hba(); !h) {
        std::cerr << to_string(h.error()) << "\n";
        return 1;
    }
    // P3.4: the threads bound to their domains.
    if (auto d = server.set_domains(domains); !d) {
        std::cerr << "msqld: --domains " << domains << ": " << to_string(d.error()) << "\n";
        return 2;
    }
    bool closing = false;

    fibers::fiber acceptor([&] {
        auto reported = std::chrono::steady_clock::time_point{};
        while (true) {
            auto data = listener->accept();
            if (closing) {
                if (data) (void)ServerSocketConnection::create(std::move(*data));   // closed with it
                return;
            }
            // A connection not accepted (EMFILE at the process's limit of
            // descriptors, ENFILE, ENOBUFS, ...): reported, and accepting goes
            // on once the cause passes, as PostgreSQL's postmaster (X-R7: the
            // acceptor ended, the server took no connection again).
            if (!data) {
                const auto now = std::chrono::steady_clock::now();
                if (now - reported >= std::chrono::seconds(10)) {
                    std::fprintf(stderr, "msqld: could not accept a new connection: %s\n", to_string(data.error()).c_str());
                    reported = now;
                }
                fibers::this_fiber::sleep_for(std::chrono::milliseconds(100));
                continue;
            }
            // The connection's thread (P3.2): its socket made there.
            auto conn_data = std::make_shared<SocketConnectionData>(std::move(*data));
            const int cpu = server.place();
            engine().run_at_async(cpu, [&server, conn_data, cpu] {
                auto conn = ServerSocketConnection::create(std::move(*conn_data));
                if (!conn) {
                    server.unplace(cpu);
                    return;
                }
                auto tcp = http::TcpStream::accepted(std::move(*conn));
                // A connection's fiber: the engine's recursion (parser, binder,
                // planner) wants more than the default stack.
                fibers::fiber(fibers::attributes{"msqld session", 8u << 20}, [&server, t = std::move(tcp)]() mutable {
                    server.serve(std::move(t));
                }).detach();
            });
        }
    });

    // Each other thread's read contexts (P3.2): the heads its sessions no
    // longer read let go while it idles (the writer reuses their blocks),
    // the contexts closed at the stop.
    std::atomic<bool> workers_stop{false};
    std::atomic<int> workers{0};
    if (server.parallel()) {
        for (int cpu = 0; cpu < engine().cpu_num(); cpu++) {
            if (cpu == server.home()) continue;
            workers++;
            engine().run_at_async(cpu, [&workers_stop, &workers, &server] {
                fibers::fiber([&workers_stop, &workers, &server] {
                    int n = 0;
                    auto checked = std::chrono::steady_clock::now();
                    while (!workers_stop.load()) {
                        fibers::this_fiber::sleep_for(std::chrono::milliseconds(100));
                        server.tick_epoch();
                        if (++n % 10 == 0) sql::Database::release_thread_reads();
                        check_clients_if_due(server, checked);
                    }
                    sql::Database::close_thread_reads();
                    workers--;
                }).detach();
            });
        }
    }

    const std::string db_name = opts.count("data") ? "databases of " + opts["data"].as<std::string>()
                              : opts.count("db") ? "database " + opts["db"].as<std::string>() : std::string("database in memory");
    std::printf("msqld: listening on %s:%u, %s\n", host.c_str(), unsigned(bound), db_name.c_str());
    std::fflush(stdout);

    auto last = std::chrono::steady_clock::now();
    auto checked = last;
    while (!stop_signal_pending()) {
        fibers::this_fiber::sleep_for(std::chrono::milliseconds(100));
        server.tick_epoch();
        check_clients_if_due(server, checked);
        if (reload_signal_pending()) (void)server.reload_hba();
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
    // A statement cancelled ends with its FATAL; one that does not (a client
    // not reading its rows) is cut.
    const auto stopped = std::chrono::steady_clock::now();
    bool cut = false;
    while (server.sessions() > 0) {
        fibers::this_fiber::sleep_for(std::chrono::milliseconds(10));
        if (!cut && std::chrono::steady_clock::now() - stopped > std::chrono::seconds(2)) {
            server.abort_all();
            cut = true;
        }
    }
    workers_stop = true;
    while (workers.load() > 0) fibers::this_fiber::sleep_for(std::chrono::milliseconds(10));
    server.checkpoint_now();
    server.close_all();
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
    // A file past RLIMIT_FSIZE: its write fails with EFBIG, the statement's
    // error, as PostgreSQL's postmaster has it (X-R7: SIGXFSZ killed msqld).
    std::signal(SIGXFSZ, SIG_IGN);
    sigset_t stop_set;
    sigemptyset(&stop_set);
    sigaddset(&stop_set, SIGINT);
    sigaddset(&stop_set, SIGTERM);
    sigaddset(&stop_set, SIGHUP);
    struct sigaction sa{};
    sa.sa_handler = on_stop_signal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESTART;
    sigaction(SIGINT, &sa, nullptr);
    sigaction(SIGTERM, &sa, nullptr);
    struct sigaction hup{};
    hup.sa_handler = on_reload_signal;
    sigemptyset(&hup.sa_mask);
    hup.sa_flags = SA_RESTART;
    sigaction(SIGHUP, &hup, nullptr);
    pthread_sigmask(SIG_BLOCK, &stop_set, nullptr);

    boost::program_options::options_description options("msqld: a Memoria SQL database over PostgreSQL's protocol");
    options.add_options()
        ("db", boost::program_options::value<std::string>(), "the database file (made when missing); none: in memory")
        ("data", boost::program_options::value<std::string>(),
         "a directory of databases, NAME.mdb each (made when missing, with the database postgres); clients name one at their connection")
        ("store", boost::program_options::value<std::string>()->default_value("oltp"),
         "a new database file's store (CREATE DATABASE's too): oltp (each commit durable), swmr (oltp's and branches and history: "
         "docs/sql-branches-design.md) or memory (written at checkpoints)")
        ("locale", boost::program_options::value<std::string>()->default_value("C.UTF-8"),
         "a new database's locale (docs/sql-fts-extensions-design.md, L1): C.UTF-8 (Unicode's character classes and case) or C "
         "(ASCII's); the order is code points' either way")
        ("history-retention", boost::program_options::value<int64_t>()->default_value(7 * 24 * 3600),
         "seconds a swmr database keeps each commit as a point of its history (0: none)")
        ("listen", boost::program_options::value<std::string>()->default_value("127.0.0.1:5433"), "HOST:PORT (IPv4; port 0: a free one)")
        ("passwords", boost::program_options::value<std::string>(), "a file of user:SCRAM-SHA-256$... lines; none: trust")
        ("trust", "trust (no passwords) on a non-loopback address")
        ("hba", boost::program_options::value<std::string>(),
         "pg_hba.conf: who logs in from where and how (PostgreSQL's format; read again at SIGHUP and pg_reload_conf()); "
         "none: a --data directory's pg_hba.conf if there is one, else role passwords and --passwords (none: trust)")
        ("superuser", boost::program_options::value<std::string>()->default_value("postgres"),
         "the bootstrap superuser's name (a --data directory's cluster takes it when it is made: initdb's -U)")
        ("superuser-for-unknown",
         "a user that is no role logs in as the bootstrap superuser (the behaviour before the cluster; "
         "else such a login fails: role does not exist)")
        ("tls-cert", boost::program_options::value<std::string>(), "TLS: the certificate chain (PEM)")
        ("tls-key", boost::program_options::value<std::string>(), "TLS: the private key (PEM)")
        ("no-sync", "no fdatasync and FUA writes: a commit is not durable (PostgreSQL's fsync = off); for measurements")
        ("lock-timeout", boost::program_options::value<int64_t>()->default_value(30000), "ms a statement waits for another session's transaction (a session's lock_timeout overrides)")
        ("checkpoint-interval", boost::program_options::value<int64_t>()->default_value(60), "s between writes of a changed database file")
        ("tsearch-data", boost::program_options::value<std::string>(),
         "text search dictionaries' files (NAME.dict, .affix, .syn, .ths, .stop: PostgreSQL's share/tsearch_data), read before "
         "the built-in ones (Snowball's stop words, PostgreSQL's samples)")
        ("temp-dir", boost::program_options::value<std::string>(),
         "the sessions' stores' and spill files' directory (temporary tables, sorts past work_mem); none: TMPDIR, else /tmp")
        ("statement-slice", boost::program_options::value<int64_t>()->default_value(500),
         "us a statement runs before it lets the other sessions of its thread run (at its row polls); 0: never")
        ("client-check-interval", boost::program_options::value<int64_t>()->default_value(1000),
         "ms between looks whether the clients of running statements are still there (one gone: its statement cancelled); 0: never")
        ("cache-budget", boost::program_options::value<int64_t>()->default_value(0),
         "MiB the databases' caches share, divided by their reads from the device; 0: one database's caches (256 MiB, 512 MiB a domain, 32 MiB a thread)")
        ("rebalance", boost::program_options::value<bool>()->default_value(false),
         "a busy thread's sessions run their reads on the idlest thread (their sockets stay; a hop a message: measured slower for point reads)")
        ("max-connections", boost::program_options::value<int>()->default_value(100),
         "sessions at once (PostgreSQL's max_connections); one more is refused at its startup (53300)")
        ("max-active", boost::program_options::value<int>()->default_value(0),
         "statements a thread runs at once (the others wait for a place, in arrival order); 0: no cap")
        ("domains", boost::program_options::value<std::string>()->default_value("numa"),
         "the threads' domains: numa (a domain per memory node), l3 (a domain per L3 cache) or CORES@NODE; ... (e.g. 0-7,16-23@0; 8-15,24-31@0); thread i is on domain i mod their number"),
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
