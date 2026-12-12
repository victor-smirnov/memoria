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

// The three block stores on a raw partition (docs/raw-device-design.md, R1):
// the same API as on a file. Each starts small, grows within the partition
// in commits, some of them consistency points, is checked, closed and opened
// again with its content; a second writer is refused while one has it.

#include <memoria/api/map/map_api.hpp>
#include <memoria/api/store/swmr_store_api.hpp>
#include <memoria/core/error_adapters.hpp>
#include <memoria/store/device/block_device.hpp>
#include <memoria/introspect/store/registry.hpp>

#include "test_partition.hpp"

#include <catch2/catch_test_macros.hpp>

#include <map>
#include <random>
#include <string>

using namespace memoria;

namespace {

using MapT = Map<BigInt, BigInt>;
using CtrID = ApiProfileCtrID<CoreApiProfile>;
using Entries = std::map<int64_t, int64_t>;

CtrID map_id() {
    UID256 id(0x0fa2000000000001ull, 0x0fa2000000000001ull, 0x0fa2000000000001ull, 0x0fa2000000000001ull);
    id.set_type(UID256::Type::TYPE1);
    return id;
}

enum class Kind { cow, cowlite, oltp };

const char* kind_name(Kind k) {
    return k == Kind::cow ? "cow" : k == Kind::cowlite ? "cowlite" : "oltp";
}

// One of the three, through what they share.
struct AnyStore {
    SharedPtr<ISWMRStore<CoreApiProfile>> swmr;
    SharedPtr<IOLTPStore<CoreApiProfile>> oltp;

    // A write transaction on either (docs/write-transactions.md).
    template <typename Fn>
    void write(ConsistencyPoint cp, Fn&& fn) {
        auto body = [&](auto& ctx) { ctx.set_consistency_point(cp); fn(ctx); };
        if (swmr) value_or_throw(swmr->write(body));
        else value_or_throw(oltp->write(body));
    }
    auto head() { return swmr ? swmr->open() : oltp->open(); }

    std::string check() {
        std::string errors;
        auto consumer = [&](CheckSeverity sev, const U8String& msg) {
            if (sev == CheckSeverity::ERROR) {
                errors += msg.to_std_string() + "; ";
            }
        };
        if (swmr) swmr->check(consumer);
        else oltp->check(consumer);
        return errors;
    }

    void close() {
        if (swmr) swmr->close();
        if (oltp) oltp->close();
        swmr.reset();
        oltp.reset();
    }
};

AnyStore create(Kind k, const std::string& path, const SWMRParams& params) {
    AnyStore st;
    if (k == Kind::cow) st.swmr = create_swmr_store(path, params);
    else if (k == Kind::cowlite) st.swmr = create_lite_swmr_store(path, params);
    else st.oltp = create_oltp_store(path, params);
    return st;
}

AnyStore open(Kind k, const std::string& path) {
    AnyStore st;
    if (k == Kind::cow) st.swmr = open_swmr_store(path);
    else if (k == Kind::cowlite) st.swmr = open_lite_swmr_store(path);
    else st.oltp = open_oltp_store(path);
    return st;
}

Entries read_all(AnyStore& st) {
    Entries out;
    auto snp = st.head();
    auto map = find<MapT>(snp, map_id());
    REQUIRE(map);
    map->for_each([&](auto k, auto v) {
        out[k] = v;
    });
    return out;
}

}

TEST_CASE("stores on a raw partition: Cow, CowLite, OLTP", "[store][partition]")
{
    MEMORIA_REQUIRE_TEST_PARTITION(part);
    introspect::store::init_memoria();

    for (Kind kind: {Kind::cow, Kind::cowlite, Kind::oltp})
    {
        INFO(kind_name(kind));
        // Whatever an earlier test left at the start: a store is created
        // over it, not over a file system's signature.
        {
            auto dev = store::FileDevice::open(part, {.create = true, .overwrite = true});
            REQUIRE(dev);
            store::AlignedBuffer zero(68 << 10);
            REQUIRE((*dev)->write(0, zero.span()));
            REQUIRE((*dev)->barrier());
        }

        Entries model;
        std::mt19937_64 rng(17 + static_cast<int>(kind));
        {
            auto st = create(kind, part, SWMRParams(2));
            st.write(ConsistencyPoint::YES, [&](auto& snp) {
                create(snp, MapT(), map_id());
            });
            // Past the initial 2 MiB: the store grows within the partition.
            for (int c = 0; c < 40; c++) {
                st.write(c % 3 == 0 ? ConsistencyPoint::YES : ConsistencyPoint::NO, [&](auto& snp) {
                    auto map = find<MapT>(snp, map_id());
                    for (int k = 0; k < 2000; k++) {
                        int64_t key = static_cast<int64_t>(rng() % 1'000'000);
                        map->upsert_key(key, key + c);
                        model[key] = key + c;
                    }
                });
            }
            REQUIRE(read_all(st) == model);
            REQUIRE(st.check().empty());

            // A second writer is refused while this one has it.
            REQUIRE_THROWS(open(kind, part));
            st.close();
        }

        auto st = open(kind, part);
        REQUIRE(read_all(st) == model);
        REQUIRE(st.check().empty());
        st.write(ConsistencyPoint::YES, [&](auto& snp) {
            find<MapT>(snp, map_id())->upsert_key(-1, -1);
            model[-1] = -1;
        });
        st.close();
        st = open(kind, part);
        REQUIRE(read_all(st) == model);
        st.close();
    }
}

// B19: a copy_to() a partition refuses (here: it holds a file system's
// signature) leaves the partition as it was; the copy wiped its first
// 8 KiB, the file system's superblock with it.
TEST_CASE("OLTP copy_to() a partition it may not overwrite", "[store][partition]")
{
    MEMORIA_REQUIRE_TEST_PARTITION(part);
    introspect::store::init_memoria();
    const std::string dir = std::string(std::getenv("TMPDIR") ? std::getenv("TMPDIR") : "/tmp");
    const std::string src = dir + "/memoria-copy-to-partition";
    std::remove(src.c_str());
    // An ext4 superblock's magic at 0x438.
    auto write_at = [&](uint64_t pos, const void* data, size_t size) {
        int fd = ::open(part.c_str(), O_WRONLY | O_CLOEXEC);
        REQUIRE(fd >= 0);
        REQUIRE(::pwrite(fd, data, size, static_cast<off_t>(pos)) == static_cast<ssize_t>(size));
        REQUIRE(::fsync(fd) == 0);
        ::close(fd);
    };
    auto read_at = [&](uint64_t pos, size_t size) {
        std::vector<uint8_t> bytes(size);
        int fd = ::open(part.c_str(), O_RDONLY | O_CLOEXEC);
        REQUIRE(fd >= 0);
        REQUIRE(::pread(fd, bytes.data(), size, static_cast<off_t>(pos)) == static_cast<ssize_t>(size));
        ::close(fd);
        return bytes;
    };
    const uint8_t magic[2] = {0x53, 0xEF};
    {
        auto st = create_oltp_store(U8String(src), SWMRParams(4));
        value_or_throw(st->write([&](auto& snp) {
            snp.set_consistency_point(ConsistencyPoint::YES);
            auto map = create(snp, MapT(), map_id());
            for (int64_t k = 0; k < 1000; k++) {
                map->upsert_key(k, k);
            }
        }));
        for (bool compaction: {false, true}) {
            INFO("compaction " << compaction);
            write_at(0x438, magic, 2);
            std::string what = "accepted";
            try {
                st->copy_to(U8String(part), compaction);
            }
            catch (const std::exception& ex) {
                what = ex.what();
            }
            INFO(what);
            CHECK(what != "accepted");
            CHECK(read_at(0x438, 2) == std::vector<uint8_t>{0x53, 0xEF});
        }
        st->close();
    }
    const uint8_t zero[2] = {0, 0};
    write_at(0x438, zero, 2);
    std::remove(src.c_str());
}
