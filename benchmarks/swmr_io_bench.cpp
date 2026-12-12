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

// The SWMR store's I/O costs (docs/swmr-aio-design.md, S6), on a file at a
// given path (a real disk: the NVMe), Map<BigInt, BigInt>:
//
//   swmr_io_bench commit <cow|lite|oltp|lmdb> <path> <commits> <keys> <no|yes|full> [ring] [heap]
//       commits of `keys` random upserts each, with that consistency point
//       (or every<N>: one on every N-th commit);
//       wall time per commit; run_commits() is the callgrind probe.
//   swmr_io_bench scan <cow|lite|oltp|lmdb> <path> <entries> [ring] [heap]
//       a scan of a reopened store (cold: O_DIRECT, or the file's page
//       cache dropped by fadvise), in ns per leaf; `ring`: on the thread's
//       io_uring (the main context reaps). MEMORIA_SWMR_READAHEAD=0 turns
//       readahead off.
//   swmr_io_bench aged <cow|lite|oltp|lmdb> <path> <entries> <commits> <keys> [ring] [heap]
//       the scan of a store aged by random upserts; for OLTP and LMDB also
//       copy_to() without and with compaction, and the copies' scans.
//   swmr_io_bench trim <cow|lite|oltp> <path> <entries> <commits> <keys> [ring] [heap]
//       a store aged as above, then explicit trim passes (min_run 4 KiB): the
//       first discards; the repeats find nothing new, so they cost the CPU
//       only (the head map's free runs, docs/raw-device-design.md).
//   `settle=<ms>`: scan mode waits so long before the scan (a drive's
//   background programming after the fill, docs/raw-device-design.md).
//   `mb=<N>`: the store's file is N MiB (commit, aged, trim; 4096 by default).
//   `heap`: the thread allocates from a CPU heap (docs/memory-design.md), as a
//   reactor's does: malloc is the replacement's, not glibc's.
//
// The file compiles against the mmap store too (before S3), for the
// "before" numbers: no ring there.

#include <memoria/api/store/swmr_store_api.hpp>
#include <memoria/api/map/map_api.hpp>
#include <memoria/memoria.hpp>

#if __has_include(<memoria/core/memory/heaps.hpp>)
#include <memoria/core/memory/heaps.hpp>
#define SWMR_IO_BENCH_HEAPS 1
#endif

#if __has_include(<memoria/core/io/io_ring.hpp>)
#include <memoria/core/io/io_ring.hpp>
#define SWMR_IO_BENCH_RING 1
#endif

#include <memoria/store/device/block_device.hpp>

#include <algorithm>
#include <vector>

#include <fcntl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>

#include <chrono>
#include <ctime>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <optional>
#include <random>
#include <thread>
#include <string>
#include <string_view>

using namespace memoria;

namespace {

using MapT = Map<BigInt, BigInt>;
using StorePtr = SharedPtr<ISWMRStore<CoreApiProfile>>;
using CtrID = ApiProfileCtrID<CoreApiProfile>;
using Clock = std::chrono::steady_clock;

double ns_since(Clock::time_point t0) {
    return std::chrono::duration<double, std::nano>(Clock::now() - t0).count();
}

// The thread's CPU time in ns, user and system: the rest of a wall time is waiting.
struct CpuTime {
    double user, sys;
    long faults;
    static CpuTime now() {
        rusage ru{};
        ::getrusage(RUSAGE_THREAD, &ru);
        auto ns = [](const timeval& tv) { return static_cast<double>(tv.tv_sec) * 1e9 + static_cast<double>(tv.tv_usec) * 1e3; };
        return {ns(ru.ru_utime), ns(ru.ru_stime), ru.ru_minflt};
    }
};

// The kinds: SWMR "cow" and "lite", "oltp" (the OLTP store,
// docs/oltp-store-design.md, P8: CowLite with QUEUE reclamation) and "lmdb".
enum class Kind { COW, LITE, OLTP, LMDB };

// The store's file size, MiB: 4096, or `mb=<N>` on the command line.
uint64_t g_file_mb = 4096;
// trim=<auto|on|off|every>: the stores' discards (docs/raw-device-design.md,
// R3); every: a pass over every free run at every consistency point.
SWMRTrimPolicy g_trim{};
// settle=<ms>: scan mode waits that long between the fill and the scan. A
// drive with power-loss protection acknowledges a write at once and programs
// the flash after: reads right after a fill wait behind that.
uint64_t g_settle_ms{};
// copy=<path>: where aged's copy_to() writes (default: next to the store;
// required for a store on a partition).
std::string g_copy;
// The latency of each commit of the last run_commits(), ns.
std::vector<double> g_latencies;
Kind g_kind = Kind::COW;

const char* kind_name(Kind kind) {
    switch (kind) {
        case Kind::COW: return "cow";
        case Kind::LITE: return "lite";
        case Kind::OLTP: return "oltp";
        case Kind::LMDB: return "lmdb";
    }
    return "?";
}

using BasicPtr = SharedPtr<IBasicSWMRStore<CoreApiProfile>>;
using LMDBPtr = SharedPtr<ILMDBStore<CoreApiProfile>>;
using OLTPPtr = SharedPtr<IOLTPStore<CoreApiProfile>>;

// A store of any kind: `basic` reads and writes, the others are its own
// interface.
struct Store {
    BasicPtr basic;
    StorePtr swmr;
    OLTPPtr oltp;
    LMDBPtr lmdb;

    void close() {
        if (swmr) swmr->close();
        if (oltp) oltp->close();
        swmr.reset();
        oltp.reset();
        lmdb.reset();
        basic.reset();
    }
};

bool is_partition(const std::string& path) {
    return store::is_block_device_path(path);
}

// A file store's files; a partition is overwritten by the next create.
void remove_store(const std::string& path)
{
    if (is_partition(path)) {
        return;
    }
    std::filesystem::remove(path);
    std::filesystem::remove(path + "-lock");
}

Store create_store(const std::string& path, uint64_t mb)
{
    remove_store(path);
    Store st;
    SWMRParams params(mb);
    params.trim(g_trim);
    switch (g_kind) {
        case Kind::COW: st.swmr = create_swmr_store(path, params); st.basic = st.swmr; break;
        case Kind::LITE: st.swmr = create_lite_swmr_store(path, params); st.basic = st.swmr; break;
        case Kind::OLTP: st.oltp = create_oltp_store(path, params); st.basic = st.oltp; break;
        case Kind::LMDB: st.lmdb = create_lmdb_store(path, mb); st.basic = st.lmdb; break;
    }
    return st;
}

Store open_store(const std::string& path)
{
    Store st;
    switch (g_kind) {
        case Kind::COW: st.swmr = open_swmr_store(path, SWMRParams().trim(g_trim)); st.basic = st.swmr; break;
        case Kind::LITE: st.swmr = open_lite_swmr_store(path, SWMRParams().trim(g_trim)); st.basic = st.swmr; break;
        case Kind::OLTP: st.oltp = open_oltp_store(path, SWMRParams().trim(g_trim)); st.basic = st.oltp; break;
        case Kind::LMDB: st.lmdb = open_lmdb_store(path); st.basic = st.lmdb; break;
    }
    return st;
}

void drop_page_cache(const std::string& path)
{
    int fd = ::open(path.c_str(), O_RDONLY);
    if (fd >= 0) {
        (void)::fdatasync(fd);
        (void)::posix_fadvise(fd, 0, 0, POSIX_FADV_DONTNEED);
        ::close(fd);
    }
}

// every > 0: a consistency point on every `every`-th commit, none on the
// others. LMDB has no consistency points: "no" makes it asynchronous
// (MDB_NOSYNC), and the every-th commit is followed by a sync.
[[gnu::noinline]] int64_t run_commits(Store& store, const CtrID& id, int commits, int keys, ConsistencyPoint cp,
                                      int every, int64_t key_range = 10'000'000)
{
    std::mt19937_64 rng(7);
    int64_t n = 0;
    g_latencies.clear();
    g_latencies.reserve(static_cast<size_t>(commits));
    for (int c = 0; c < commits; c++) {
        const auto tc = Clock::now();
        const bool point = every > 0 ? (c + 1) % every == 0 : cp != ConsistencyPoint::NO;
        value_or_throw(store.basic->write([&](auto& snp) {
            snp.set_consistency_point(every > 0 ? (point ? ConsistencyPoint::YES : ConsistencyPoint::NO) : cp);
            auto map = find<MapT>(snp, id);
            for (int k = 0; k < keys; k++) {
                int64_t key = static_cast<int64_t>(rng() % static_cast<uint64_t>(key_range));
                map->upsert_key(key, key);
                n++;
            }
        }));
        if (store.lmdb && every > 0 && point) {
            store.lmdb->flush(true);
        }
        g_latencies.push_back(ns_since(tc));
    }
    return n;
}

#ifdef SWMR_IO_BENCH_RING
struct RingScope {
    std::unique_ptr<io::IoRing> ring;
    std::optional<io::IoRing::Binding> binding;
    explicit RingScope(bool on) {
        if (on) {
            auto made = io::IoRing::make(256);
            if (!made) {
                std::fprintf(stderr, "no io_uring\n");
                std::exit(1);
            }
            ring = std::move(*made);
            binding.emplace(*ring);
        }
    }
};
#else
struct RingScope {
    explicit RingScope(bool on) {
        if (on) {
            std::fprintf(stderr, "this build has no io_uring\n");
            std::exit(1);
        }
    }
};
#endif

void print_cache(Store& store)
{
#ifdef SWMR_IO_BENCH_RING
    if (!store.swmr) {
        return;
    }
    if (auto st = store.swmr->cache_stats()) {
        std::printf("  cache: misses %llu, write-backs %llu (%llu plugs), background %llu, flushed %llu, prefetches %llu/%llu; "
                    "read transfers %llu (%llu merged), %llu KiB\n",
                    (unsigned long long)st->misses, (unsigned long long)st->write_backs,
                    (unsigned long long)st->write_back_batches,
                    (unsigned long long)st->background, (unsigned long long)st->flushed,
                    (unsigned long long)st->prefetch_hits, (unsigned long long)st->prefetches,
                    (unsigned long long)st->read_transfers, (unsigned long long)st->merged,
                    (unsigned long long)(st->bytes_read / 1024));
    }
#else
    (void)store;
#endif
}

int commit_mode(const std::string& path, int commits, int keys, std::string_view cp_name, bool ringed)
{
    RingScope ring(ringed);
    ConsistencyPoint cp = cp_name == "no" ? ConsistencyPoint::NO : cp_name == "full" ? ConsistencyPoint::FULL
                                                                                      : ConsistencyPoint::YES;
    // "every<N>": a consistency point on every N-th commit.
    int every = cp_name.starts_with("every") ? std::atoi(std::string(cp_name.substr(5)).c_str()) : 0;
    Store store = create_store(path, g_file_mb);
    CtrID id;
    {
        value_or_throw(store.basic->write([&](auto& snp) {
            snp.set_consistency_point(ConsistencyPoint::FULL);
            auto map = create<MapT>(snp, MapT{});
            id = map->name();
        }));
    }
    if (store.lmdb) {
        store.lmdb->set_async(every > 0 || cp == ConsistencyPoint::NO);
    }
    auto t0 = Clock::now();
    int64_t n = run_commits(store, id, commits, keys, cp, every);
    double per_commit = ns_since(t0) / commits;
    std::printf("commit %s%s cp=%s: %d commits of %d keys: %.1f us per commit (%lld upserts)\n",
                kind_name(g_kind), ringed ? " ring" : "", std::string(cp_name).c_str(), commits, keys,
                per_commit / 1000.0, static_cast<long long>(n));
    {
        auto l = g_latencies;
        std::sort(l.begin(), l.end());
        auto q = [&](double p) { return l[std::min(l.size() - 1, static_cast<size_t>(p * static_cast<double>(l.size())))] / 1000.0; };
        std::printf("  latency us: p50 %.1f, p90 %.1f, p99 %.1f, max %.1f\n", q(0.5), q(0.9), q(0.99), l.back() / 1000.0);
    }
    print_cache(store);
    store.close();
    // The file after the run: its size, and the space its extents take.
    struct stat st{};
    if (!is_partition(path) && ::stat(path.c_str(), &st) == 0) {
        std::printf("  file: %.1f MiB, %.1f MiB allocated\n", st.st_size / 1048576.0, st.st_blocks * 512 / 1048576.0);
    }
    remove_store(path);
    return 0;
}

// A map of `entries` keys 0, 2, 4, ..., appended in one commit.
CtrID fill(Store& store, int64_t entries)
{
    CtrID id;
    value_or_throw(store.basic->write([&](auto& snp) {
        snp.set_consistency_point(ConsistencyPoint::FULL);
        auto map = create<MapT>(snp, MapT{});
        id = map->name();
        int64_t next = 0;
        map->append([&](auto& buf) {
            int64_t end = std::min(entries, next + 10000);
            for (int64_t k = next; k < end; k++) {
                buf.keys().append(k * 2);
                buf.values().append(k * 2);
            }
            next = end;
            return next == entries;
        });
    }));
    return id;
}

// A cold scan of the store at `path` (O_DIRECT, or the page cache dropped):
// the map read leaf by leaf, from a reopened store.
void cold_scan(const std::string& path, const CtrID& id, bool ringed, const char* what)
{
    drop_page_cache(path);
    RingScope ring(ringed);

    double per_leaf, user_per_leaf, sys_per_leaf, faults_per_leaf, total_ms;
    int64_t leaves = 0, sum = 0;
    {
        Store store = open_store(path);
        auto snp = store.basic->open();
        auto map = find<MapT>(snp, id);
        auto t0 = Clock::now();
        const CpuTime c0 = CpuTime::now();
        auto ii = map->first_entry();
        while (is_valid_chunk(ii)) {
            leaves++;
            sum += ii->chunk_size();
            ii = ii->next_chunk();
        }
        total_ms = ns_since(t0) / 1e6;
        per_leaf = ns_since(t0) / leaves;
        const CpuTime c1 = CpuTime::now();
        user_per_leaf = (c1.user - c0.user) / leaves;
        sys_per_leaf = (c1.sys - c0.sys) / leaves;
        faults_per_leaf = static_cast<double>(c1.faults - c0.faults) / static_cast<double>(leaves);
        print_cache(store);
        map.reset();
        snp.reset();
        store.close();
    }
    const char* ra = std::getenv("MEMORIA_SWMR_READAHEAD");
    std::printf("scan %s%s%s%s: %lld entries, %lld leaves, %.1f ms: %.1f ns per leaf (user %.0f, system %.0f; %.2f page faults)\n",
                kind_name(g_kind), what, ringed ? " ring" : "", (ra && ra[0] == '0') ? " no-readahead" : "",
                static_cast<long long>(sum), static_cast<long long>(leaves), total_ms, per_leaf, user_per_leaf,
                sys_per_leaf, faults_per_leaf);
}

int scan_mode(const std::string& path, int64_t entries, bool ringed)
{
    CtrID id;
    {
        Store store = create_store(path, g_file_mb);
        id = fill(store, entries);
        store.close();
    }
    if (g_settle_ms) {
        std::this_thread::sleep_for(std::chrono::milliseconds(g_settle_ms));
    }
    cold_scan(path, id, ringed, "");
    remove_store(path);
    return 0;
}

// An aged store: `entries` appended, then `commits` of `keys` random upserts
// over twice the key range (new keys between the old ones: leaves split and
// are copied), a consistency point on every 100th. Its cold scan; then its
// copies by copy_to(), without and with compaction (OLTP, LMDB), and theirs.
int aged_mode(const std::string& path, int64_t entries, int commits, int keys, bool ringed)
{
    CtrID id;
    {
        // The commits on the thread's ring too: a flush's writes in flight
        // together, as in a reactor (without it, one at a time).
        RingScope ring(ringed);
        Store store = create_store(path, g_file_mb);
        id = fill(store, entries);
        if (store.lmdb) {
            store.lmdb->set_async(true);
        }
        auto t0 = Clock::now();
        run_commits(store, id, commits, keys, ConsistencyPoint::NO, 100, entries * 2);
        std::printf("aged %s: %lld entries, %d commits of %d keys: %.1f us per commit\n", kind_name(g_kind),
                    static_cast<long long>(entries), commits, keys, ns_since(t0) / commits / 1000.0);
        if (store.oltp) {
            std::printf("  eviction queue: %llu blocks\n", (unsigned long long)store.oltp->eviction_queue_blocks());
        }
        print_cache(store);
        if (store.lmdb) {
            store.lmdb->flush(true);
        }
        store.close();
    }
    cold_scan(path, id, ringed, " aged");

    if (g_kind == Kind::OLTP || g_kind == Kind::LMDB)
    {
        for (bool compaction: {false, true})
        {
            if (g_copy.empty() && is_partition(path)) {
                std::printf("copy_to: skipped (a store on a partition: copy=<path>)\n");
                break;
            }
            const std::string copy = g_copy.empty() ? path + (compaction ? ".compact" : ".plain") : g_copy;
            remove_store(copy);
            {
                Store store = open_store(path);
                auto t0 = Clock::now();
                if (store.oltp) store.oltp->copy_to(U8String(copy), compaction);
                else store.lmdb->copy_to(U8String(copy), compaction);
                std::printf("copy_to %s%s: %.1f ms, %llu MiB\n", kind_name(g_kind), compaction ? " with compaction" : "",
                            ns_since(t0) / 1e6,
                            (unsigned long long)(std::filesystem::file_size(copy) >> 20));
                store.close();
            }
            cold_scan(copy, id, ringed, compaction ? " compacted copy" : " plain copy");
            remove_store(copy);
        }
    }
    remove_store(path);
    return 0;
}

int trim_mode(const std::string& path, int64_t entries, int commits, int keys, bool ringed)
{
    if (!(g_kind == Kind::COW || g_kind == Kind::LITE || g_kind == Kind::OLTP)) {
        std::fprintf(stderr, "trim: SWMR kinds only\n");
        return 2;
    }
    RingScope ring(ringed);
    Store store = create_store(path, g_file_mb);
    CtrID id = fill(store, entries);
    run_commits(store, id, commits, keys, ConsistencyPoint::NO, 100, entries * 2);
    auto trim = [&](uint64_t min_run) -> uint64_t {
        return store.swmr ? store.swmr->trim(min_run) : store.oltp->trim(min_run);
    };

    auto t0 = Clock::now();
    const uint64_t first = trim(4096);
    const double first_ms = ns_since(t0) / 1e6;
    constexpr int REPEATS = 20;
    uint64_t again{};
    t0 = Clock::now();
    for (int r = 0; r < REPEATS; r++) {
        again += trim(4096);
    }
    const double repeat_ms = ns_since(t0) / 1e6 / REPEATS;
    std::printf("trim %s: %lld entries, %d commits of %d keys, store %llu MiB: first pass %.2f ms, %llu MiB "
                "discarded; repeat %.3f ms (%llu bytes)\n",
                kind_name(g_kind), static_cast<long long>(entries), commits, keys, (unsigned long long)g_file_mb,
                first_ms, (unsigned long long)(first >> 20), repeat_ms, (unsigned long long)again);
    store.close();
    remove_store(path);
    return 0;
}

}

int main(int argc, char** argv)
{
    if (argc < 4) {
        std::fprintf(stderr, "usage: swmr_io_bench commit <cow|lite|oltp|lmdb> <path> <commits> <keys> <no|yes|full|every<N>>\n"
                             "       swmr_io_bench scan <cow|lite|oltp|lmdb> <path> <entries> [ring]\n"
                             "       swmr_io_bench aged <cow|lite|oltp|lmdb> <path> <entries> <commits> <keys> [ring]\n"
                             "       swmr_io_bench trim <cow|lite|oltp> <path> <entries> <commits> <keys> [ring]\n"
                             "  options: mb=<initial MiB> trim=<auto|on|off|every> copy=<path> settle=<ms> ring heap\n"
                             "  <path> may be a raw partition (docs/raw-device-design.md)\n");
        return 2;
    }
    bool ringed = false, heap = false;
    size_t heap_reserve = size_t{64} << 30;
    for (int c = 1; c < argc; c++) {
        ringed |= std::string_view(argv[c]) == "ring";
        heap |= std::string_view(argv[c]) == "heap";
        // heap=<GiB>: the CPU heap's reserve (64 GiB by default; valgrind
        // takes a few GiB only).
        if (std::string_view(argv[c]).starts_with("heap=")) {
            heap = true;
            heap_reserve = std::strtoull(argv[c] + 5, nullptr, 10) << 30;
        }
        if (std::string_view(argv[c]).starts_with("copy=")) {
            g_copy = argv[c] + 5;
        }
        if (std::string_view(argv[c]).starts_with("trim=")) {
            std::string_view t = std::string_view(argv[c]).substr(5);
            g_trim.mode = t == "on" || t == "every" ? SWMRTrimMode::ON : t == "off" ? SWMRTrimMode::OFF : SWMRTrimMode::AUTO;
            if (t == "every") {
                g_trim.min_run = 4096;
                g_trim.after = 0;
            }
        }
        if (std::string_view(argv[c]).starts_with("settle=")) {
            g_settle_ms = std::strtoull(argv[c] + 7, nullptr, 10);
        }
        if (std::string_view(argv[c]).starts_with("mb=")) {
            g_file_mb = std::strtoull(argv[c] + 3, nullptr, 10);
        }
    }
    if (heap) {
#ifdef SWMR_IO_BENCH_HEAPS
        memory::start_heaps({.cpus = 1, .reserve_per_cpu = heap_reserve});
        memory::bind_thread(0, memory::Routing::MALLOC);
#else
        std::fprintf(stderr, "this build has no CPU heaps\n");
        return 1;
#endif
    }
    InitMemoriaExplicit();
    std::string_view mode = argv[1];
    std::string_view kind = argv[2];
    g_kind = kind == "lite" ? Kind::LITE : kind == "oltp" ? Kind::OLTP : kind == "lmdb" ? Kind::LMDB : Kind::COW;
    std::string path = argv[3];
    if (mode == "commit" && argc >= 7) {
        return commit_mode(path, std::atoi(argv[4]), std::atoi(argv[5]), argv[6], ringed);
    }
    if (mode == "scan" && argc >= 5) {
        return scan_mode(path, std::atoll(argv[4]), ringed);
    }
    if (mode == "trim" && argc >= 7) {
        return trim_mode(path, std::atoll(argv[4]), std::atoi(argv[5]), std::atoi(argv[6]), ringed);
    }
    if (mode == "aged" && argc >= 7) {
        return aged_mode(path, std::atoll(argv[4]), std::atoi(argv[5]), std::atoi(argv[6]), ringed);
    }
    std::fprintf(stderr, "bad arguments\n");
    return 2;
}
