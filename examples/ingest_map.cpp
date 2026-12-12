// Ingestion baseline for Logos ADR 0020 §4.3: dense i64 -> i64 pairs, ascending
// keys, into an empty Map through the batch input path (append(producer)),
// in-memory CoW store, one thread. Also the per-entry upsert_key path.
// Usage: ingest_map [N] [chunk]
#include <memoria/api/store/memory_store_api.hpp>
#include <memoria/api/map/map_api.hpp>
#include <memoria/memoria.hpp>

#include <chrono>
#include <cstdlib>
#include <string>
#include <string_view>

using namespace memoria;

static double secs_since(std::chrono::steady_clock::time_point t0) {
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
}

// Map<Varchar, Varchar> batch append: the variable-size batch-input path.
// Keys are zero-padded so their text order is the insertion order; values
// vary in length. Every `step`-th key (argv[4], default 997) is looked up and
// its value compared; step 1 checks every row.
static std::string vc_key(int64_t k) { return format_u8("k{:012}", k).to_std_string(); }
static std::string vc_value(int64_t k) { return std::string(size_t(k % 23), 'x') + std::to_string(k); }

static int ingest_varchar(int64_t n, int64_t chunk, int64_t step) {
    using DT = Map<Varchar, Varchar>;
    auto store = create_memory_store();
    // The time includes the commit; the container is read back from the
    // committed snapshot.
    auto t0 = std::chrono::steady_clock::now();
    ApiProfileCtrID<CoreApiProfile> ctr_id;
    value_or_throw(store->write([&](auto& snp) {
        auto ctr = create<DT>(snp, DT{});
        ctr_id = ctr->name();
        snp.set_as_master();
        int64_t next = 0;
        ctr->append([&](auto& buf) {
            int64_t end = std::min(n, next + chunk);
            for (int64_t k = next; k < end; k++) {
                std::string key = vc_key(k), value = vc_value(k);
                buf.keys().append(U8StringView(key));
                buf.values().append(U8StringView(value));
            }
            next = end;
            return next >= n;
        });
    }));
    double s = secs_since(t0);
    auto ctr = find<DT>(store->master(), ctr_id);
    println("varchar batch append: n={} size={} {:.3f}s {:.1f} Mrows/s",
            n, ctr->size(), s, double(n) / s / 1e6);
    int64_t checked = 0;
    for (int64_t k = 0; k < n; k += step) {
        std::string key = vc_key(k);
        auto it = ctr->find(U8StringView(key));
        if (!it->is_found(U8StringView(key)) || it->current_value() != U8StringView(vc_value(k))) {
            println("varchar verify: FAIL at {}", k);
            return 1;
        }
        checked++;
    }
    println("varchar verify: ok {}", checked);
    return 0;
}

int main(int argc, char** argv) {
    int64_t n     = argc > 1 ? std::atoll(argv[1]) : 10000000;
    int64_t chunk = argc > 2 ? std::atoll(argv[2]) : 4096;
    int64_t step  = argc > 4 ? std::max<int64_t>(1, std::atoll(argv[4])) : 997;
    if (argc > 3 && std::string_view(argv[3]) == "varchar") {
        return ingest_varchar(n, chunk, step);
    }
    using DT = Map<BigInt, BigInt>;
    double mb = double(n) * 16.0 / (1024.0 * 1024.0);

    {
        auto store = create_memory_store();
        auto t0 = std::chrono::steady_clock::now();
        ApiProfileCtrID<CoreApiProfile> ctr_id;
        value_or_throw(store->write([&](auto& snp) {
            auto ctr = create<DT>(snp, DT{});
            ctr_id = ctr->name();
            snp.set_as_master();
            int64_t next = 0;
            ctr->append([&](auto& buf) {
                int64_t end = std::min(n, next + chunk);
                for (int64_t k = next; k < end; k++) {
                    buf.keys().append(k * 2);
                    buf.values().append(k);
                }
                next = end;
                return next >= n;
            });
        }));
        double s = secs_since(t0);
        auto ctr = find<DT>(store->master(), ctr_id);
        println("batch  append: n={} size={} {:.3f}s {:.1f} MB/s {:.1f} Mrows/s",
                n, ctr->size(), s, mb / s, double(n) / s / 1e6);
        int64_t checked = 0;
        for (int64_t k = 0; k < n; k += step) {
            auto it = ctr->find(k * 2);
            if (!it->is_found(k * 2) || it->current_value() != k) {
                println("batch verify: FAIL at {}", k);
                return 1;
            }
            checked++;
        }
        println("batch verify: ok {}", checked);
    }
    {
        int64_t m = n / 10;
        auto store = create_memory_store();
        auto t0 = std::chrono::steady_clock::now();
        ApiProfileCtrID<CoreApiProfile> ctr_id;
        value_or_throw(store->write([&](auto& snp) {
            auto ctr = create<DT>(snp, DT{});
            ctr_id = ctr->name();
            snp.set_as_master();
            for (int64_t k = 0; k < m; k++) { ctr->upsert_key(k * 2, k); }
        }));
        double s = secs_since(t0);
        auto ctr = find<DT>(store->master(), ctr_id);
        println("per-row upsert: n={} size={} {:.3f}s {:.1f} MB/s {:.1f} Mrows/s",
                m, ctr->size(), s, double(m) * 16.0 / (1024.0 * 1024.0) / s, double(m) / s / 1e6);
    }
}
