// Point-operation baseline for Logos ADR 0018 §5: i64 -> i64 Map, in-memory
// CoW store, one thread. Random-order upsert_key (fresh, then overwrite),
// find+value, replace_and_return. Usage: point_ops [N]
#include <memoria/api/store/memory_store_api.hpp>
#include <memoria/api/map/map_api.hpp>
#include <memoria/memoria.hpp>

#include <chrono>
#include <cstdlib>

using namespace memoria;

static double ms_since(std::chrono::steady_clock::time_point t0) {
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count() * 1000.0;
}

int main(int argc, char** argv) {
    int64_t n = argc > 1 ? std::atoll(argv[1]) : 1000000;
    using DT = Map<BigInt, BigInt>;
    auto store = create_memory_store();
    (void)(store->write([&](auto& snp) {
        auto ctr = create<DT>(snp, DT{});
        int64_t s = 0;
        auto t0 = std::chrono::steady_clock::now();
        for (int64_t k = 0; k < n; k++) { ctr->upsert_key((k * 7919) % n, k); }
        println("upsert (fresh): {:.0f} ms", ms_since(t0));
        t0 = std::chrono::steady_clock::now();
        for (int64_t k = 0; k < n; k++) { ctr->upsert_key((k * 104729) % n, k + 1); }
        println("upsert (overwrite): {:.0f} ms", ms_since(t0));
        t0 = std::chrono::steady_clock::now();
        for (int64_t k = 0; k < n; k++) {
            int64_t key = (k * 104729) % n;
            auto it = ctr->find(key);
            if (it->is_found(key)) { s += it->current_value(); }
        }
        println("find + value: {:.0f} ms", ms_since(t0));
        t0 = std::chrono::steady_clock::now();
        for (int64_t k = 0; k < n; k++) {
            auto r = ctr->replace_and_return((k * 104729) % n, k + 2);
            if (r) { s += r.value(); }
        }
        println("replace_and_return: {:.0f} ms", ms_since(t0));
        println("{}", s % 7);
        snp.abort(make_error(ErrorCode::CONFLICT, "rolled back"));
    }));
}
