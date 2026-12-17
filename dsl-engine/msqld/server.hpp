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

// msqld (docs/msql-design.md, M3, M4): databases served over PostgreSQL's
// protocol: one (--db, or in memory), or a data directory's
// (docs/msqld-databases-design.md: a client names one at its startup). A
// fiber per connection; the engine is called between socket reads. With an
// OLTP store the connections are spread over the reactor's threads (P3.2,
// docs/msqld-parallelism-design.md): a session reads on its own thread and
// writes on its database's (home); with the memory store they are all the
// home thread's. Connections share a database as SQLite's do: a
// connection takes the transaction lock at its first statement and keeps it
// until it is idle at a Sync (or the end of a simple query); a transaction
// keeps it to its end. Others wait, or fail with 55P03 after lock_timeout.

#include <memoria/http/stream.hpp>
#include <memoria/http/tls.hpp>
#include <memoria/pgwire/hba.hpp>
#include <memoria/pgwire/scram.hpp>
#include <memoria/sql/database.hpp>
#include <memoria/fibers/condition_variable.hpp>
#include <memoria/fibers/mutex.hpp>
#include <memoria/reactor/domains.hpp>
#include <memoria/store/device/domain_cache.hpp>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <map>
#include <set>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace memoria::msqld {

class Session;

struct ServerOptions {
    std::string db;                                    // a file; empty: in memory
    // A data directory (docs/msqld-databases-design.md, D1): its NAME.mdb
    // files the databases; `db` then unused.
    std::string data;
    sql::StoreKind store{sql::StoreKind::oltp};        // a new file's
    std::chrono::seconds history_retention{7 * 24 * 3600};   // a swmr database's points (BR3)
    std::map<std::string, pgwire::ScramVerifier> users;   // none: trust
    std::shared_ptr<http::TlsContext> tls;             // none: SSLRequest answered 'N'
    std::chrono::milliseconds lock_timeout{30000};     // when the session's lock_timeout is 0
    std::chrono::seconds checkpoint_interval{60};
    std::string domains{"numa"};                       // P3.4: "numa", "l3" or "CORES@NODE; ..."
    int max_active{0};                                 // P5c: statements a thread runs at once; 0: no cap
    // PostgreSQL's max_connections (X-R7): a connection past it is refused
    // with 53300 at its startup, before the descriptors run out.
    int max_connections{100};
    bool rebalance{false};
    // docs/msqld-cache-budget-design.md: the bytes the OLTP stores' caches
    // share; 0: one store's caches now (MEMORIA_SWMR_CACHE_BOUND and kin).
    uint64_t cache_budget{0};
    // P-R2: how often a thread looks whether the clients of its sessions
    // running a statement are still there (PostgreSQL's
    // client_connection_check_interval); one gone: the statement cancelled
    // (its UPDATE queued for the writer ran after its client left). 0: never.
    std::chrono::milliseconds client_check{1000};
    // CL4 (docs/msqld-cluster-design.md): the bootstrap superuser's name (a
    // --data directory's cluster takes it when it is made); a user that is
    // no role nor it logs in (as the bootstrap superuser) only with
    // superuser_for_unknown (the behaviour before CL4).
    std::string superuser{"postgres"};
    bool superuser_for_unknown{false};
    // CL6 (docs/msqld-cluster-design.md, C5): pg_hba.conf's path; empty: a
    // --data directory's DIR/pg_hba.conf when there is one. No file: the
    // implicit rules (role passwords and --passwords, else trust).
    std::string hba;                             // P5d: reads of a busy thread's sessions run elsewhere (measured: off)
};

// A database the server serves (docs/msqld-databases-design.md, D4).
struct Hosted {
    std::string name;
    std::string path;                                  // its file; empty: in memory
    std::shared_ptr<sql::Database> db;                 // the server's session of it (its core)
    int home{};                                        // its writer's thread
    uint32_t oid{};                                    // pg_database.oid (D2)
    bool shared{};                                     // an OLTP or SWMR store (P0): no transaction lock
    // The memory store's transaction lock (its home thread's).
    fibers::mutex mutex;
    fibers::condition_variable cv;
    Session* owner{};
    bool dirty{};                                      // changes since the last checkpoint
    std::chrono::steady_clock::time_point last_checkpoint{std::chrono::steady_clock::now()};
    // Under Server::dbs_mutex_: its sessions' process IDs; dropped or
    // renamed (no session joins it).
    std::set<int32_t> pids;
    bool closed{};
    // Its part of the cache budget (docs/msqld-cache-budget-design.md), on
    // the main thread: bytes; the bounds set from it; the device reads at
    // the last division.
    uint64_t share{};
    sql::Database::CacheBounds bounds{};
    uint64_t reads_seen{};
    double reads_rate{};   // the device reads a division, decayed (C4)
    uint64_t resident{};   // its caches' bytes at the last division (B-R3)
    // Branches (docs/sql-branches-design.md, BR2): a branch's database is a
    // Hosted of its own (its sessions, its catalog, NOTIFY's registry) over
    // its store's (`parent`, the main branch's), on its home thread. Under
    // Server::dbs_mutex_: the branches opened (closed with the store).
    std::string branch;
    // A point's database (BR3: `db@at`): read only, its sessions on its
    // home thread (no thread's read context opens a point).
    bool pinned{};
    std::weak_ptr<Hosted> parent;
    std::map<std::string, std::shared_ptr<Hosted>> branches;
};

class Server {
public:
    // On the main thread (the first database's home).
    explicit Server(ServerOptions options);
    // The databases opened: the data directory's (`postgres` made in an
    // empty one), or the one. An error names the file.
    Expected<void> open();
    // At the end, after the sessions: each database closed on its thread.
    void close_all();

    // A connection's life, on its fiber (of the thread it was placed on).
    void serve(std::unique_ptr<http::TcpStream> tcp);
    // The thread for the next connection (P5b): with an OLTP store the least
    // loaded (its sessions, a thread fully busy counting as two more), the
    // home thread with the memory store. Its session count is taken: serve()
    // gives it back, or unplace() for a connection that never got there.
    int place() noexcept;
    void unplace(int cpu) noexcept;
    // P5d: where a session of thread `own`, its reads now on `current`, runs
    // them next: back on its own thread when that is no busier (5%); else on
    // the idlest thread when `current` is busier by 20%, one session leaving
    // a thread an epoch; else where it is.
    int rebalance(int own, int current) noexcept;
    // The calling thread's rebalancing epoch, every 100 ms (main's tickers).
    void tick_epoch() noexcept;
    // The calling thread's sessions running a statement whose clients are
    // gone: their statements cancelled (Options::client_check).
    void check_clients() noexcept;
    std::chrono::milliseconds client_check() const noexcept { return options_.client_check; }
    std::vector<sql::Database::WorkerRow> worker_rows() const;
    // The main thread's (the domains', the first database's home).
    int home() const noexcept { return main_; }
    // Sessions run on other threads than the main one.
    bool parallel() const noexcept { return cpus_ > 1 && (many() || (single_ && single_->shared)); }
    bool many() const noexcept { return !options_.data.empty(); }

    // Every `checkpoint_interval`, a file database with changes is written
    // when no transaction holds it; at stop too. Each on its home thread.
    void tick();
    // The cache budget divided among the OLTP stores by their device reads
    // since the last division (docs/msqld-cache-budget-design.md, C4); on
    // the main thread, the DDL lock held (or at the start).
    // `joining`: a store hosted, not yet served (B-R2: it was served with
    // the default bounds, its share 0, until the division after).
    void divide_caches(const std::shared_ptr<Hosted>& joining = nullptr);
    std::vector<sql::Database::CacheRow> cache_rows() const;
    void checkpoint_now();
    void stop();

    // P3.4: the domains given (options' at the start, msql_set_domains'
    // after): each thread bound to its domain's cores (thread i to domain
    // i mod their number, the home thread to the first), its read contexts
    // to the domain's cache. On the home thread; refused (nothing changed)
    // with a message naming the core or node.
    Expected<std::string> set_domains(std::string_view spec);
    // After stop(): the sessions whose statements did not end, cut.
    void abort_all();
    std::vector<sql::Database::DomainRow> domain_rows() const;

    size_t sessions() const noexcept { return count_.load(); }
    bool stopping() const noexcept { return stopping_.load(); }

private:
    friend class Session;

    // A session's database by the startup's name (any with one database), its
    // pid among its sessions; null: none of that name.
    std::shared_ptr<Hosted> attach(int32_t pid, const std::string& name);
    void detach(int32_t pid, Hosted& h);
    // The database of the branch `branch` of `h`'s store (its main: `h`'s
    // store's), opened at the first ask; 3D000: no such branch.
    // `revision`: "branch", "branch@at", "@at" (BR3: a point's database, by
    // a point's ID or a time on the branch).
    Expected<std::shared_ptr<Hosted>> branch_host(const std::shared_ptr<Hosted>& h, const std::string& revision);
    // `pid` moved to the database `to` (memoria_checkout) of the same store.
    void move_session(int32_t pid, Hosted& from, Hosted& to);
    // A database opened on its home thread (the one of fewest homes): `oid`
    // written when not 0.
    Expected<std::shared_ptr<Hosted>> host(std::string name, std::string path, uint32_t oid);
    // Its store let go: every thread's read context, then closed at home.
    void unhost(Hosted& h);
    void set_hooks(const std::shared_ptr<Hosted>& h);
    std::string file_of(std::string_view name) const;
    // CREATE, DROP, ALTER DATABASE (ServerHooks; D3), from a session of `from`.
    Expected<void> create_database(const Hosted& from, int32_t pid, const std::string& name, const std::string& templ);
    Expected<bool> drop_database(const Hosted& from, int32_t pid, const std::string& name, bool force);
    Expected<void> rename_database(const Hosted& from, const std::string& name, const std::string& target);
    std::vector<sql::Database::DatabaseRow> database_rows() const;
    // The other sessions of `h` (under dbs_mutex_): 55006's detail.
    static std::string others_detail(size_t n);

    // The waiters of h's transaction lock woken, on its home thread (its
    // fibers' primitives are that thread's scheduler's; A-R1: a cancel's
    // and the stop's wakes from other threads aborted msqld). None with the
    // OLTP store: nothing waits for its lock.
    void wake(const std::shared_ptr<Hosted>& h);
    void wait_others(const std::string& name, int32_t pid);

    // The transaction lock: waits while another session holds it.
    // ErrorCode as 55P03 at the timeout, 57014 when the waiter is canceled.
    Expected<void> acquire(Session& s);
    void release(Session& s);
    void release_owner(Session& s);
    void cancel(int32_t pid, int32_t key);
    void cancel_here(int cpu, int32_t pid, int32_t key);
    // pg_cancel_backend, pg_terminate_backend (P-R10): false: no session `pid`.
    bool signal(int32_t pid, bool terminate);
    // On h's home thread.
    void checkpoint_if_due(Hosted& h, bool force);
    std::vector<std::shared_ptr<Hosted>> hosts() const;

    ServerOptions options_;
    const int main_;
    const int cpus_;
    // The databases by name (D4); `single_`: the one of --db or memory.
    mutable std::mutex dbs_mutex_;
    std::map<std::string, std::shared_ptr<Hosted>> dbs_;
    // CL4: the cluster's system database (--data DIR's global/catalog.mdb),
    // on the main thread; its roles every database's.
    std::shared_ptr<sql::Database> cluster_;
    // The databases joined to it (h's database and its sessions read roles there).
    Expected<void> join_cluster(const std::shared_ptr<Hosted>& h);
    Expected<void> open_cluster();
    // The other databases' references to a role (DROP ROLE's DETAIL).
    std::vector<std::pair<std::string, size_t>> role_references(const Hosted& from, uint64_t rid) const;
public:
    // The bootstrap superuser's name: the cluster's, else --superuser.
    std::string superuser() const;

    // CL6: pg_hba.conf. load_hba at the start (a file with an error: the
    // start's error); reload_hba at SIGHUP and pg_reload_conf() (a file with
    // an error not taken: the rules before stay, a LOG line; false). hba():
    // the rules in force (none: no file). hba_rules(): the file as it is now
    // (pg_hba_file_rules).
    Expected<void> load_hba();
    bool reload_hba();
    std::shared_ptr<const pgwire::HbaFile> hba() const;
    std::vector<sql::Database::HbaRuleRow> hba_rules() const;
private:
    std::string hba_path() const;
    mutable std::mutex hba_mutex_;
    std::shared_ptr<const pgwire::HbaFile> hba_;
    std::set<std::string> making_;                    // names a CREATE or RENAME is making
    std::shared_ptr<Hosted> single_;
    std::vector<int> homes_;                          // databases a thread is home of
    fibers::mutex ddl_;                               // CREATE, DROP, RENAME one at a time
    mutable std::mutex caches_mutex_;                 // Hosted's share, bounds, reads_seen (msql_caches reads them)
    // Each thread's sessions by their process id (BackendKeyData), its own
    // to read and change; `where_`: a process id's thread (a cancel's).
    std::vector<std::map<int32_t, Session*>> local_;
    // Each thread's counts (P5): sessions, and its admission (P5c), changed
    // on the thread, read by the views and place() from any.
    struct alignas(64) Worker {
        std::atomic<int> sessions{0};
        std::atomic<int> running{0};
        std::atomic<int> queued{0};
        std::atomic<uint64_t> epoch{0};               // P5d: its ticker's
        std::atomic<uint64_t> moved_epoch{~0ull};     // the epoch a session last left it
        std::atomic<uint64_t> moves{0};               // sessions' reads sent elsewhere
        // P5c's FIFO: the statements waiting for a place, in arrival order.
        fibers::mutex mutex;
        fibers::condition_variable cv;
        uint64_t next_ticket{}, serving{};
        std::set<uint64_t> skipped;                   // tickets that left the queue (a cancel, the stop)
    };
    std::unique_ptr<Worker[]> workers_;
    std::atomic<uint64_t> place_seed_{0x9e3779b97f4a7c15ull};
    friend class Admission;
    // H-R13: the logins admitted, per database and per role (all of the
    // cluster's databases): CONNECTION LIMIT's check and count are one step
    // under the mutex (the sessions' registries counted before a session was
    // in them, so a burst of logins passed a limit).
    std::mutex logins_mutex_;
    std::map<std::string, size_t> db_logins_, role_logins_;
public:
    // 0: admitted (counted); 1: the database's limit reached; 2: the role's.
    // A limit < 0: none.
    int admit_login(const std::string& db, const std::string& user, int64_t db_limit, int64_t role_limit);
    void release_login(const std::string& db, const std::string& user);
private:
    std::mutex where_mutex_;
    std::map<int32_t, int> where_;
    std::atomic<size_t> count_{0};
    std::atomic<int32_t> next_pid_{1000};
    std::atomic<bool> stopping_{false};
    // P3.4: the domains in force; a change's caches are new (their keys).
    fibers::mutex domains_change_;                    // the home thread's changes, one at a time
    mutable std::mutex domains_mutex_;
    std::vector<reactor::CpuDomain> domains_;
    reactor::Topology topology_;                      // the process's, before its threads were bound
    int domains_generation_{};
    static int cache_key(int generation, int domain) noexcept { return generation * 4096 + domain; }
};

}
