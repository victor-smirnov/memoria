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

// docs/session-store-design.md, SS3: a spill's rows written and read back,
// in a temporary file (SpillFile's way: an O_TMPFILE appended through a
// buffer, read with pread) and in a Multimap<BigInt, UTinyInt> of an OLTP
// store's writable snapshot, never committed (the session store's way).
// SS6: `vector`, the file's bytes (a row its size and its bytes) appended in
// 64 KiB pieces to a Vector<UTinyInt> of such a snapshot, read a leaf's frame
// at a time; `vector64` the same in a Vector<UBigInt>, a row padded to a word.
//
//   session_spill_bench file|store|vector|vector64 ROWS ROW_BYTES [DIR] [CACHE_MB]
//
// Count instructions with perf stat -e instructions:u, one mode a run; the
// process's own setup (store creation, init) is measured by ROWS = 0.

#include <memoria/store/internal/writer.hpp>
#include <memoria/api/multimap/multimap_api.hpp>
#include <memoria/api/vector/vector_api.hpp>
#include <memoria/api/common/ctr_ranges.hpp>
#include <memoria/api/store/swmr_store_api.hpp>
#include <memoria/memoria.hpp>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

#include <fcntl.h>
#include <unistd.h>

using namespace memoria;

namespace {

using Spill = Multimap<BigInt, UTinyInt>;

double ms_since(std::chrono::steady_clock::time_point t0)
{
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
}

void fill(std::vector<uint8_t>& row, uint64_t i)
{
    for (size_t b = 0; b < row.size(); b++) row[b] = uint8_t(i * 31 + b);
}

int run_file(uint64_t rows, size_t bytes, const std::string& dir)
{
    int fd = ::open(dir.c_str(), O_TMPFILE | O_RDWR, 0600);
    if (fd < 0) { std::perror("open"); return 1; }
    std::vector<uint8_t> row(bytes);
    std::string buf;
    uint64_t written = 0;
    auto t0 = std::chrono::steady_clock::now();
    for (uint64_t i = 0; i < rows; i++) {
        fill(row, i);
        const uint32_t sz = uint32_t(bytes);
        buf.append(reinterpret_cast<const char*>(&sz), 4);
        buf.append(reinterpret_cast<const char*>(row.data()), bytes);
        if (buf.size() >= 64 * 1024) {
            if (::pwrite(fd, buf.data(), buf.size(), off_t(written)) != ssize_t(buf.size())) return 1;
            written += buf.size();
            buf.clear();
        }
    }
    if (!buf.empty()) {
        if (::pwrite(fd, buf.data(), buf.size(), off_t(written)) != ssize_t(buf.size())) return 1;
        written += buf.size();
    }
    const double w = ms_since(t0);
    t0 = std::chrono::steady_clock::now();
    uint64_t sum = 0, n = 0;
    std::vector<char> in(64 * 1024);
    uint64_t at = 0;
    std::string carry;
    while (at < written) {
        const ssize_t got = ::pread(fd, in.data(), in.size(), off_t(at));
        if (got <= 0) return 1;
        at += uint64_t(got);
        carry.append(in.data(), size_t(got));
        size_t pos = 0;
        while (carry.size() - pos >= 4) {
            uint32_t sz;
            std::memcpy(&sz, carry.data() + pos, 4);
            if (carry.size() - pos < 4 + sz) break;
            sum += uint8_t(carry[pos + 4]);
            n++;
            pos += 4 + sz;
        }
        carry.erase(0, pos);
    }
    const double r = ms_since(t0);
    ::close(fd);
    std::printf("file: %llu rows of %zu bytes, write %.1f ms, read %.1f ms (%llu, %llu)\n",
                (unsigned long long)rows, bytes, w, r, (unsigned long long)n, (unsigned long long)sum);
    return n == rows ? 0 : 1;
}

int run_store(uint64_t rows, size_t bytes, const std::string& dir, uint64_t cache_mb)
{
    InitMemoriaExplicit();
    const std::string path = dir + "/session-spill-bench-" + std::to_string(::getpid()) + ".mma";
    SWMRParams params(4);
    params.cache_size(cache_mb << 20);
    auto store = create_oltp_store(U8String(path), params);
    std::filesystem::remove(path);   // the bench keeps no file behind (the store holds its fd)
    auto snp = ::memoria::store::internal::begin(*store);
    auto ctr = create(snp, Spill(), ApiProfileCtrID<CoreApiProfile>::make_random());
    std::vector<uint8_t> row(bytes);
    auto t0 = std::chrono::steady_clock::now();
    uint64_t i = 0;
    if (rows) {
        ctr->append_entries([&](auto& buff) {
            for (size_t k = 0; k < 256 && i < rows; k++, i++) {
                fill(row, i);
                buff.symbols().append_run(0, 1);
                buff.keys().append(int64_t(i));
                buff.symbols().append_run(1, row.size());
                buff.values().append(Span<const uint8_t>(row.data(), row.size()));
            }
            return i == rows;
        });
    }
    const double w = ms_since(t0);
    t0 = std::chrono::steady_clock::now();
    uint64_t sum = 0, n = 0;
    if (rows) {
        // A leaf at a time, as the SQL engine's scan of a clustered table
        // (Storage::scan, Impl::run_bytes): the row's bytes in the frame.
        std::vector<uint8_t> buf;
        auto first_byte = [&](const auto& cur) -> uint8_t {
            const auto& f = *cur.frame();
            const size_t i = cur.index_in_chunk();
            const uint8_t* p;
            if (i + 1 < f.stream(0).size) {
                const auto [a, b] = f.template run_at<1>(i);
                p = reinterpret_cast<const uint8_t*>(f.template column_at<1>().storage().data()) + a;
            }
            else {
                buf.clear();
                for (const auto& col: cur.run().spans()) {
                    const auto st = col.storage();
                    buf.insert(buf.end(), reinterpret_cast<const uint8_t*>(st.data()), reinterpret_cast<const uint8_t*>(st.data()) + st.size());
                }
                p = buf.data();
            }
            return p[0];
        };
        for (auto cur = ctr::cursor(*ctr, 0); cur; cur.advance()) {
            sum += first_byte(cur);
            n++;
        }
    }
    const double r = ms_since(t0);
    ::memoria::store::internal::rollback(snp);
    store->close();
    std::printf("store: %llu rows of %zu bytes, cache %llu MiB, write %.1f ms, read %.1f ms (%llu, %llu)\n",
                (unsigned long long)rows, bytes, (unsigned long long)cache_mb, w, r,
                (unsigned long long)n, (unsigned long long)sum);
    return n == rows ? 0 : 1;
}

int run_vector(uint64_t rows, size_t bytes, const std::string& dir, uint64_t cache_mb)
{
    using Bytes = Vector<UTinyInt>;
    InitMemoriaExplicit();
    const std::string path = dir + "/session-spill-bench-" + std::to_string(::getpid()) + ".mma";
    SWMRParams params(4);
    params.cache_size(cache_mb << 20);
    params.no_sync();
    auto store = create_oltp_store(U8String(path), params);
    std::filesystem::remove(path);
    auto snp = ::memoria::store::internal::begin(*store);
    auto ctr = create(snp, Bytes(), ApiProfileCtrID<CoreApiProfile>::make_random());
    std::vector<uint8_t> row(bytes);
    std::string buf;
    auto t0 = std::chrono::steady_clock::now();
    auto put = [&]() {
        ctr->append(Span<const uint8_t>(reinterpret_cast<const uint8_t*>(buf.data()), buf.size()));
        buf.clear();
    };
    for (uint64_t i = 0; i < rows; i++) {
        fill(row, i);
        const uint32_t sz = uint32_t(bytes);
        buf.append(reinterpret_cast<const char*>(&sz), 4);
        buf.append(reinterpret_cast<const char*>(row.data()), bytes);
        if (buf.size() >= 64 * 1024) put();
    }
    if (!buf.empty()) put();
    const double w = ms_since(t0);
    t0 = std::chrono::steady_clock::now();
    uint64_t sum = 0, n = 0;
    if (rows) {
        // A leaf's bytes at a time; a row across leaves through `carry`.
        std::string carry;
        for (auto chunk = ctr->seek_entry(0); chunk; chunk = chunk->next_chunk()) {
            auto f = Frame<Bytes>::make(Frame<Bytes>::request_all(), [&](FrameRequest r, FrameABI& abi) {
                chunk->export_frame(r, abi);
            });
            const auto values = f.template column<"value">();
            const char* p = reinterpret_cast<const char*>(&*values.begin());
            const size_t len = size_t(values.end() - values.begin());
            size_t pos = 0;
            if (!carry.empty()) {
                // The row begun in the previous leaf.
                uint32_t sz = 0;
                while (carry.size() < 4 && pos < len) carry.push_back(p[pos++]);
                if (carry.size() >= 4) {
                    std::memcpy(&sz, carry.data(), 4);
                    const size_t need = std::min<size_t>(4 + sz - carry.size(), len - pos);
                    carry.append(p + pos, need);
                    pos += need;
                    if (carry.size() == 4 + sz) {
                        sum += uint8_t(carry[4]);
                        n++;
                        carry.clear();
                    }
                }
            }
            while (carry.empty() && pos < len) {
                if (len - pos < 4) { carry.assign(p + pos, len - pos); pos = len; break; }
                uint32_t sz;
                std::memcpy(&sz, p + pos, 4);
                if (len - pos < 4 + sz) { carry.assign(p + pos, len - pos); pos = len; break; }
                sum += uint8_t(p[pos + 4]);
                n++;
                pos += 4 + sz;
            }
        }
    }
    const double r = ms_since(t0);
    ::memoria::store::internal::rollback(snp);
    store->close();
    std::printf("vector: %llu rows of %zu bytes, cache %llu MiB, write %.1f ms, read %.1f ms (%llu, %llu)\n",
                (unsigned long long)rows, bytes, (unsigned long long)cache_mb, w, r,
                (unsigned long long)n, (unsigned long long)sum);
    return n == rows ? 0 : 1;
}


int run_vector64(uint64_t rows, size_t bytes, const std::string& dir, uint64_t cache_mb)
{
    using Bytes = Vector<UBigInt>;
    InitMemoriaExplicit();
    const std::string path = dir + "/session-spill-bench-" + std::to_string(::getpid()) + ".mma";
    SWMRParams params(4);
    params.cache_size(cache_mb << 20);
    params.no_sync();
    auto store = create_oltp_store(U8String(path), params);
    std::filesystem::remove(path);
    auto snp = ::memoria::store::internal::begin(*store);
    auto ctr = create(snp, Bytes(), ApiProfileCtrID<CoreApiProfile>::make_random());
    std::vector<uint8_t> row(bytes);
    std::string buf;   // the rows' bytes, appended as words (a row's end padded to a word)
    auto t0 = std::chrono::steady_clock::now();
    auto put = [&]() {
        ctr->append(Span<const uint64_t>(reinterpret_cast<const uint64_t*>(buf.data()), buf.size() / 8));
        buf.clear();
    };
    for (uint64_t i = 0; i < rows; i++) {
        fill(row, i);
        const uint32_t sz = uint32_t(bytes);
        buf.append(reinterpret_cast<const char*>(&sz), 4);
        buf.append(reinterpret_cast<const char*>(row.data()), bytes);
        buf.resize((buf.size() + 7) & ~size_t(7));
        if (buf.size() >= 64 * 1024) put();
    }
    if (!buf.empty()) put();
    const double w = ms_since(t0);
    t0 = std::chrono::steady_clock::now();
    uint64_t sum = 0, n = 0;
    if (rows) {
        // A leaf's bytes at a time; a row across leaves through `carry`.
        std::string carry;
        for (auto chunk = ctr->seek_entry(0); chunk; chunk = chunk->next_chunk()) {
            auto f = Frame<Bytes>::make(Frame<Bytes>::request_all(), [&](FrameRequest r, FrameABI& abi) {
                chunk->export_frame(r, abi);
            });
            const auto values = f.template column<"value">();
            const char* p = reinterpret_cast<const char*>(&*values.begin());
            const size_t len = size_t(values.end() - values.begin()) * 8;
            size_t pos = 0;
            if (!carry.empty()) {
                // The row begun in the previous leaf.
                uint32_t sz = 0;
                while (carry.size() < 4 && pos < len) carry.push_back(p[pos++]);
                if (carry.size() >= 4) {
                    std::memcpy(&sz, carry.data(), 4);
                    const size_t need = std::min<size_t>(((4 + sz + 7) & ~size_t(7)) - carry.size(), len - pos);
                    carry.append(p + pos, need);
                    pos += need;
                    if (carry.size() == ((4 + sz + 7) & ~size_t(7))) {
                        sum += uint8_t(carry[4]);
                        n++;
                        carry.clear();
                    }
                }
            }
            while (carry.empty() && pos < len) {
                if (len - pos < 4) { carry.assign(p + pos, len - pos); pos = len; break; }
                uint32_t sz;
                std::memcpy(&sz, p + pos, 4);
                if (len - pos < ((4 + sz + 7) & ~size_t(7))) { carry.assign(p + pos, len - pos); pos = len; break; }
                sum += uint8_t(p[pos + 4]);
                n++;
                pos += (4 + sz + 7) & ~size_t(7);
            }
        }
    }
    const double r = ms_since(t0);
    ::memoria::store::internal::rollback(snp);
    store->close();
    std::printf("vector64: %llu rows of %zu bytes, cache %llu MiB, write %.1f ms, read %.1f ms (%llu, %llu)\n",
                (unsigned long long)rows, bytes, (unsigned long long)cache_mb, w, r,
                (unsigned long long)n, (unsigned long long)sum);
    return n == rows ? 0 : 1;
}

}

int main(int argc, char** argv)
{
    if (argc < 4) {
        std::fprintf(stderr, "usage: %s file|store|vector|vector64 ROWS ROW_BYTES [DIR] [CACHE_MB]\n", argv[0]);
        return 2;
    }
    const std::string mode = argv[1];
    const uint64_t rows = std::strtoull(argv[2], nullptr, 10);
    const size_t bytes = std::strtoull(argv[3], nullptr, 10);
    const std::string dir = argc > 4 ? argv[4] : (std::getenv("TMPDIR") ? std::getenv("TMPDIR") : "/tmp");
    const uint64_t cache = argc > 5 ? std::strtoull(argv[5], nullptr, 10) : 8;
    if (mode == "file") return run_file(rows, bytes, dir);
    if (mode == "store") return run_store(rows, bytes, dir, cache);
    if (mode == "vector") return run_vector(rows, bytes, dir, cache);
    if (mode == "vector64") return run_vector64(rows, bytes, dir, cache);
    std::fprintf(stderr, "mode: file or store\n");
    return 2;
}
