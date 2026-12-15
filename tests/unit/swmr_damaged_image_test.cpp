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

// Damaged images: a device shorter than the store, a header overwritten, both
// headers, a block of the store overwritten. An open either fails with an
// error (an exception, in the user's terms) or opens the store; it does not
// crash, and an opened store reads or reports the damage as an error.

#include <memoria/api/map/map_api.hpp>
#include <memoria/api/store/swmr_store_api.hpp>
#include <memoria/introspect/store/registry.hpp>
#include <memoria/store/device/block_device.hpp>
#include <memoria/store/swmr/device_swmr_store.hpp>
#include <memoria/store/swmr/common/swmr_store_counters.hpp>

#include <catch2/catch_test_macros.hpp>

#include <cstring>
#include <filesystem>
#include <fstream>
#include <sys/wait.h>
#include <unistd.h>
#include <map>
#include <string>
#include <vector>

using namespace memoria;
using namespace memoria::store;

namespace {

using MapT = Map<BigInt, BigInt>;
using CtrID = ApiProfileCtrID<CoreApiProfile>;

CtrID map_id() {
    UID256 id(0x0fb7000000000001ull, 0x0fb7000000000001ull, 0x0fb7000000000001ull, 0x0fb7000000000001ull);
    id.set_type(UID256::Type::TYPE1);
    return id;
}

constexpr uint64_t REGION = 32ull << 20;
constexpr uint64_t STORE = 4ull << 20;

std::vector<uint8_t> make_image(SWMRProfileKind kind, uint64_t& store_size, int cps = 3)
{
    AlignedBuffer region(REGION);
    auto st = create_device_swmr_store(std::make_unique<RamDevice>(region.span(), STORE), kind);
    {
        value_or_throw(st->write([&](auto& snp) {
            snp.set_consistency_point(ConsistencyPoint::YES);
            auto map = create(snp, MapT(), map_id());
            for (int64_t k = 0; k < 30000; k++) {
                map->upsert_key(k, k);
            }
        }));
    }
    for (int c = 0; c < cps; c++) {
        value_or_throw(st->write([&](auto& snp) {
            snp.set_consistency_point(ConsistencyPoint::YES);
            auto map = find<MapT>(snp, map_id());
            for (int64_t k = 0; k < 3000; k++) {
                map->upsert_key(k * 7 % 30000, c);
            }
        }));
    }
    st->close();
    std::vector<uint8_t> image(region.span().begin(), region.span().end());
    // The store's size: the last byte not of the region's initial zeros is
    // no guide; the store grew in steps from STORE.
    store_size = STORE;
    for (uint64_t at = REGION; at > STORE; at -= 4096) {
        bool zero = true;
        for (uint64_t i = at - 4096; i < at && zero; i++) {
            zero = image[i] == 0;
        }
        if (!zero) {
            store_size = at;
            break;
        }
    }
    return image;
}

// Opens the image; true if it opened. Reads and checks what opened.
bool try_open(const std::vector<uint8_t>& image, uint64_t size, SWMRProfileKind kind, std::string& what)
{
    AlignedBuffer region(size);
    std::memcpy(region.span().data(), image.data(), size);
    try {
        auto st = open_device_swmr_store(std::make_unique<RamDevice>(region.span()), kind);
        try {
            auto map = find<MapT>(st->open(), map_id());
            if (map) {
                int64_t n = 0;
                map->for_each([&](auto, auto) { n++; });
            }
            st->check([&](CheckSeverity, const U8String&) {});
        }
        catch (const std::exception& ex) {
            what = std::string("after the open: ") + ex.what();
        }
        st->close();
        return true;
    }
    catch (const std::exception& ex) {
        what = ex.what();
        return false;
    }
}

}

TEST_CASE("damaged images: an open fails with an error or opens, it does not crash", "[store][swmr]")
{
    introspect::store::init_memoria();

    for (SWMRProfileKind kind: {SWMRProfileKind::COW, SWMRProfileKind::COW_LITE, SWMRProfileKind::OLTP})
    {
        INFO("kind " << static_cast<int>(kind));
        uint64_t size = 0;
        const auto image = make_image(kind, size);
        std::string what;

        // Shorter than the store: at a half, at the last block.
        for (uint64_t cut: {size / 2 / 4096 * 4096, size - 4096, uint64_t{8192}, uint64_t{4096}}) {
            INFO("cut at " << cut << " of " << size);
            const bool opened = try_open(image, cut, kind, what);
            INFO(what);
            CHECK_FALSE(opened);
        }

        // A header, both headers, overwritten.
        for (int damage = 0; damage < 3; damage++) {
            INFO("damage " << damage);
            auto broken = image;
            if (damage == 0 || damage == 2) {
                std::memset(broken.data(), 0x5a, 4096);
            }
            if (damage == 1 || damage == 2) {
                std::memset(broken.data() + 4096, 0x5a, 4096);
            }
            const bool opened = try_open(broken, REGION, kind, what);
            INFO(what);
            if (damage == 2) {
                CHECK_FALSE(opened);
            }
        }

        // Blocks of the store overwritten, a few at a time.
        for (uint64_t at = 16384; at < size; at += size / 13 / 4096 * 4096) {
            INFO("block at " << at);
            auto broken = image;
            std::memset(broken.data() + at, 0xa5, 4096);
            try_open(broken, REGION, kind, what);
        }
    }
}

namespace {

// Runs fn in a child: true if the child ended normally (not by a signal).
template <typename Fn>
bool survives(Fn&& fn)
{
    pid_t pid = ::fork();
    if (pid == 0) {
        try { fn(); } catch (...) {}
        ::_exit(0);
    }
    int status = 0;
    ::waitpid(pid, &status, 0);
    return WIFEXITED(status);
}

}

// A snapshot superblock's metadata length, every 8-byte word of it set to
// lengths that overflow a bounds check: the open fails or works, it does not
// crash (snapshot superblocks are not sealed, the header slots are).
TEST_CASE("damaged images: a snapshot superblock's words set to huge values", "[store][swmr]")
{
    introspect::store::init_memoria();
    for (SWMRProfileKind kind: {SWMRProfileKind::COW, SWMRProfileKind::COW_LITE})
    {
        INFO("kind " << static_cast<int>(kind));
        uint64_t size = 0;
        auto image = make_image(kind, size);
        std::vector<uint64_t> positions;
        {
            AlignedBuffer region(size);
            std::memcpy(region.span().data(), image.data(), size);
            auto st = open_device_swmr_store(std::make_unique<RamDevice>(region.span()), kind);
            for (auto& info: st->history_info()) {
                if (info.superblock_pos >= 2 * 4096) {
                    positions.push_back(info.superblock_pos);
                }
            }
            st->close();
        }
        REQUIRE(!positions.empty());
        const uint64_t sb = positions.front();
        size_t crashed = 0;
        for (uint64_t word = 0; word < 4096; word += 8)
        for (uint64_t value: {~uint64_t{0} - 7, ~uint64_t{0}})
        {
            auto damaged = image;
            std::memcpy(damaged.data() + sb + word, &value, sizeof(value));
            if (!survives([&] { std::string what; try_open(damaged, size, kind, what); })) {
                crashed++;
                UNSCOPED_INFO("crashed: word " << word << " = " << value);
            }
        }
        CHECK(crashed == 0);
    }
}

// superblock_info() at every block of an inspected store: information, an
// empty result or an error, never a crash (a position inside a resident node
// of another size).
TEST_CASE("damaged images: superblock_info at every position", "[store][swmr]")
{
    introspect::store::init_memoria();
    for (SWMRProfileKind kind: {SWMRProfileKind::COW, SWMRProfileKind::COW_LITE})
    {
        INFO("kind " << static_cast<int>(kind));
        uint64_t size = 0;
        auto image = make_image(kind, size);
        const bool ok = survives([&] {
            AlignedBuffer region(size);
            std::memcpy(region.span().data(), image.data(), size);
            auto st = open_device_swmr_store(std::make_unique<RamDevice>(region.span()), kind, true);
            auto ro = st->open();
            auto map = find<MapT>(ro, map_id());
            map->for_each([](auto, auto) {});   // nodes resident
            for (uint64_t pos = 0; pos < size; pos += 4096) {
                try { (void)st->superblock_info(pos); } catch (const std::exception&) {}
            }
            st->close();
        });
        CHECK(ok);
    }
}

// Node headers: in every block of the store, each of the first 16 words set to
// ~0 in turn (sizes, counts, IDs, levels): the open, the reads and the check
// fail with errors or work, they do not crash.
TEST_CASE("damaged images: node header words set to ~0", "[store][swmr]")
{
    introspect::store::init_memoria();
    for (SWMRProfileKind kind: {SWMRProfileKind::COW, SWMRProfileKind::COW_LITE})
    {
        INFO("kind " << static_cast<int>(kind));
        uint64_t size = 0;
        auto image = make_image(kind, size);
        size_t crashed = 0, tried = 0;
        // Every fourth block: the run stays within a test's time.
        for (uint64_t block = 2 * 4096; block < size && crashed < 20; block += 4 * 4096)
        {
            bool zero = true;
            for (uint64_t i = block; i < block + 64 && zero; i++) {
                zero = image[i] == 0;
            }
            if (zero) {
                continue;
            }
            for (uint64_t word = 0; word < 128; word += 8)
            {
                auto damaged = image;
                const uint64_t value = ~uint64_t{0};
                std::memcpy(damaged.data() + block + word, &value, sizeof(value));
                tried++;
                if (!survives([&] { std::string what; try_open(damaged, size, kind, what); })) {
                    crashed++;
                    UNSCOPED_INFO("crashed: block " << block << ", word " << word);
                }
            }
        }
        INFO("tried " << tried);
        CHECK(crashed == 0);
    }
}

namespace {

// The first counter block of the last consistency point's area.
uint64_t first_counter_block(const std::vector<uint8_t>& image, uint64_t size, SWMRProfileKind kind)
{
    AlignedBuffer region(size);
    std::memcpy(region.span().data(), image.data(), size);
    auto st = open_device_swmr_store(std::make_unique<RamDevice>(region.span()), kind, true);
    auto a = st->superblock_info(0);
    auto b = st->superblock_info(4096);
    REQUIRE(a.has_value());
    REQUIRE(b.has_value());
    const auto& h = a->cp_sequence_id > b->cp_sequence_id ? *a : *b;
    const uint64_t slot = h.cp_sequence_id % 2;
    st->close();
    return h.counters_pos + slot * (h.counters_blocks / 2) * 4096;
}

void put_word(std::vector<uint8_t>& image, uint64_t at, uint64_t value) {
    std::memcpy(image.data() + at, &value, sizeof(value));
}

// A counters block's seal made again over damaged bytes: the damage of a
// writer's bug, past S3 (docs/merkle-design.md), for the checks behind it.
constexpr uint64_t COUNTER_BLOCK_BYTES = 4096 << 4;

void reseal_chain(std::vector<uint8_t>& image, uint64_t blk) {
    memoria::seal_chain_block(std::span<uint8_t>(image.data() + blk, COUNTER_BLOCK_BYTES));
}

}

// Counter blocks are sealed (S3): a damaged one is refused by its seal; one
// sealed over the damage (a writer's bug) has a damaged size or next position
// found at the open, not a read past the block, a loop or a panic on alignment.
TEST_CASE("damaged images: counter blocks", "[store][swmr]")
{
    introspect::store::init_memoria();
    for (SWMRProfileKind kind: {SWMRProfileKind::COW, SWMRProfileKind::COW_LITE})
    {
        INFO("kind " << static_cast<int>(kind));
        uint64_t size = 0;
        auto image = make_image(kind, size);
        const uint64_t blk = first_counter_block(image, size, kind);
        struct Damage { const char* name; uint64_t word; uint64_t value; };
        const Damage damages[] = {
            {"size ~0", 8, ~uint64_t{0}},
            {"size 0, next itself", 8, 0},
            {"next unaligned", 0, blk + 1},
            {"next past the file", 0, size + 4096},
            {"next itself", 0, blk},
            {"capacity ~0", 16, ~uint64_t{0}},
        };
        for (const auto& d: damages)
        {
            INFO(d.name);
            auto damaged = image;
            put_word(damaged, blk + d.word, d.value);
            if (d.value == 0 && d.word == 8) {
                put_word(damaged, blk, blk);
            }
            {
                std::string what;
                CHECK_FALSE(try_open(damaged, size, kind, what));
                CHECK(what.find("do not hash to its seal") != std::string::npos);
            }
            reseal_chain(damaged, blk);
            CHECK(survives([&] { std::string w; try_open(damaged, size, kind, w); }));
        }
    }
}

// The history root swapped for the directory's (a real block of another
// container): an error, not a call through the wrong container's interface.
TEST_CASE("damaged images: a root of another container", "[store][swmr]")
{
    introspect::store::init_memoria();
    for (SWMRProfileKind kind: {SWMRProfileKind::COW, SWMRProfileKind::COW_LITE})
    {
        INFO("kind " << static_cast<int>(kind));
        uint64_t size = 0;
        auto image = make_image(kind, size);
        // The last consistency point's superblock.
        AlignedBuffer region(size);
        std::memcpy(region.span().data(), image.data(), size);
        uint64_t sb = 0;
        {
            auto st = open_device_swmr_store(std::make_unique<RamDevice>(region.span()), kind, true);
            for (auto& info: st->history_info()) {
                sb = std::max(sb, info.superblock_pos);
            }
            st->close();
        }
        REQUIRE(sb >= 8192);
        // history_root_id_ at 592, then directory, allocator, BlockMap; IDs of
        // 32 bytes (Cow) or 8 (CowLite).
        const uint64_t id = kind == SWMRProfileKind::COW ? 32 : 8;
        for (uint64_t from: {uint64_t{1}, uint64_t{2}})
        {
            INFO("root " << from << " as the history's");
            auto damaged = image;
            std::memcpy(damaged.data() + sb + 592, image.data() + sb + 592 + from * id, id);
            CHECK(survives([&] { std::string w; try_open(damaged, size, kind, w); }));
        }
    }
}

// ST5, ER3: an inspection open of a damaged image opens; nothing panics or
// crashes (inspection skips validation: the open walked the history and the
// BlockMap unvalidated). Reads through it are unvalidated by design.
TEST_CASE("damaged images: inspection opens", "[store][swmr]")
{
    introspect::store::init_memoria();
    namespace fs = std::filesystem;
    const fs::path dir = fs::path(std::getenv("TMPDIR") ? std::getenv("TMPDIR") : "/tmp") / (std::string("memoria-damaged-inspect-") + std::to_string(::getpid()));
    fs::remove_all(dir);
    fs::create_directories(dir);
    for (SWMRProfileKind kind: {SWMRProfileKind::COW, SWMRProfileKind::COW_LITE})
    {
        uint64_t size = 0;
        const auto image = make_image(kind, size);
        const fs::path path = dir / "image";
        int crashed = 0, refused = 0, opened = 0;
        std::string first_refusal, crashes;
        for (uint64_t at = 8192; at < size; at += 8 * 4096)
        {
            auto broken = image;
            for (int c = 0; c < 64; c++) {
                broken[at + 64 + c * 61] ^= 0xA5;
            }
            {
                std::ofstream out(path, std::ios::binary | std::ios::trunc);
                out.write(reinterpret_cast<const char*>(broken.data()), static_cast<std::streamsize>(size));
            }
            int result = 0;   // 1 opened, 2 refused
            const bool ok = survives([&] {
                try {
                    auto st = kind == SWMRProfileKind::COW ? open_swmr_store(path.string(), SWMRParams().inspect())
                                                           : open_lite_swmr_store(path.string(), SWMRParams().inspect());
                    st->close();
                }
                catch (const std::exception&) {}
            });
            if (!ok) {
                crashed++;
                crashes += std::to_string(at) + " ";
                continue;
            }
            // Out of the child: is it refused?
            try {
                auto st = kind == SWMRProfileKind::COW ? open_swmr_store(path.string(), SWMRParams().inspect())
                                                       : open_lite_swmr_store(path.string(), SWMRParams().inspect());
                st->close();
                result = 1;
            }
            catch (const std::exception& ex) {
                result = 2;
                if (!refused) first_refusal = std::to_string(at) + ": " + ex.what();
            }
            (result == 1 ? opened : refused)++;
        }
        INFO("kind " << static_cast<int>(kind) << ": opened " << opened << ", refused " << refused
             << " (first: " << first_refusal << "), crashed " << crashed << " at " << crashes);
        // A damaged snapshot superblock may be refused (with an error).
        CHECK(crashed == 0);
    }
    fs::remove_all(dir);
}

// A block ID that names a resident block of another kind (here the
// snapshot's own superblock, loaded with no node validation): the cache hit
// was taken unvalidated and read as a node.
TEST_CASE("damaged images: an ID naming a resident superblock", "[store][swmr]")
{
    introspect::store::init_memoria();
    const SWMRProfileKind kind = SWMRProfileKind::COW_LITE;
    uint64_t size = 0;
    auto image = make_image(kind, size);
    AlignedBuffer region(size);
    std::memcpy(region.span().data(), image.data(), size);
    uint64_t sb = 0;
    {
        auto st = open_device_swmr_store(std::make_unique<RamDevice>(region.span()), kind, true);
        for (auto& info: st->history_info()) {
            sb = std::max(sb, info.superblock_pos);
        }
        st->close();
    }
    REQUIRE(sb >= 8192);
    for (uint64_t root: {uint64_t{0}, uint64_t{1}, uint64_t{3}})
    {
        INFO("root " << root);
        auto damaged = image;
        const uint64_t atom = (sb / 4096) << 4;
        std::memcpy(damaged.data() + sb + 592 + root * 8, &atom, 8);
        std::string what = "crashed";
        const bool ok = survives([&] { std::string w; try_open(damaged, size, kind, w); });
        CHECK(ok);
        if (ok) {
            const bool opened = try_open(damaged, size, kind, what);
            INFO(opened << ": " << what);
            CHECK((!opened || !what.empty()));
        }
    }
}

// CR2: a counters chain that loops back (the first block names itself, its
// count set so that the loop adds up to the header's): CORRUPT_DATA, as a
// chain that does not go forward. (In an area longer than the loop the
// length bound alone would let it open, the block read k times.)
TEST_CASE("damaged images: a counters chain looping back", "[store][swmr]")
{
    introspect::store::init_memoria();
    const SWMRProfileKind kind = SWMRProfileKind::COW;
    uint64_t size = 0;
    auto image = make_image(kind, size);
    const uint64_t blk = first_counter_block(image, size, kind);
    uint64_t total = 0;
    {
        AlignedBuffer region(size);
        std::memcpy(region.span().data(), image.data(), size);
        auto st = open_device_swmr_store(std::make_unique<RamDevice>(region.span()), kind, true);
        auto a = st->superblock_info(0);
        auto b = st->superblock_info(4096);
        REQUIRE(a.has_value());
        REQUIRE(b.has_value());
        total = (a->cp_sequence_id > b->cp_sequence_id ? *a : *b).counters_size;
        st->close();
    }
    uint64_t capacity;
    std::memcpy(&capacity, image.data() + blk + 16, 8);
    uint64_t k = 2;
    while (k <= total && (total % k != 0 || total / k > capacity)) {
        k++;
    }
    INFO("counters " << total << ", capacity " << capacity << ", loop of " << k);
    REQUIRE(k <= total);
    auto damaged = image;
    put_word(damaged, blk, blk);              // next: itself
    put_word(damaged, blk + 8, total / k);    // its count: k reads make the total
    reseal_chain(damaged, blk);               // past S3: the chain checks behind it
    std::string what;
    const bool opened = try_open(damaged, size, kind, what);
    INFO(what);
    CHECK_FALSE(opened);
    CHECK(what.find("goes forward") != std::string::npos);
}

// ER3: a Cow directory root naming an ID the BlockMap does not have: the
// open or the read fails with CORRUPT_DATA (it was INTERNAL).
TEST_CASE("damaged images: a Cow root ID not in the BlockMap", "[store][swmr]")
{
    introspect::store::init_memoria();
    const SWMRProfileKind kind = SWMRProfileKind::COW;
    uint64_t size = 0;
    auto image = make_image(kind, size);
    AlignedBuffer region(size);
    std::memcpy(region.span().data(), image.data(), size);
    uint64_t sb = 0;
    {
        auto st = open_device_swmr_store(std::make_unique<RamDevice>(region.span()), kind, true);
        for (auto& info: st->history_info()) {
            sb = std::max(sb, info.superblock_pos);
        }
        st->close();
    }
    REQUIRE(sb >= 8192);
    auto damaged = image;
    // The directory's root ID (after the history's, 32 bytes each): its
    // second word changed.
    damaged[sb + 592 + 32 + 8] ^= 0x5a;
    damaged[sb + 592 + 32 + 9] ^= 0xa5;
    std::memcpy(region.span().data(), damaged.data(), size);
    ErrorCode code = ErrorCode::INTERNAL;
    std::string what = "accepted";
    try {
        auto st = open_device_swmr_store(std::make_unique<RamDevice>(region.span()), kind);
        auto map = find<MapT>(st->open(), map_id());
        st->close();
    }
    catch (const ErrorException& ex) {
        code = error_code(ex.error());
        what = ex.what();
    }
    INFO(what);
    CHECK(code == ErrorCode::CORRUPT_DATA);
}


// M-R12: the counters area of a consistency point's slot holds the sealed
// blocks of the one two before it (the writes of its own were lost). The
// chain checks refuse it only when the counts disagree (they did here: the
// counts grow with the history); format 9 names the consistency point in each
// block, and the open refuses them whatever the counts.
TEST_CASE("damaged images: counters blocks of an older consistency point", "[store][swmr]")
{
    introspect::store::init_memoria();
    for (SWMRProfileKind kind: {SWMRProfileKind::COW, SWMRProfileKind::COW_LITE})
    {
        INFO("kind " << static_cast<int>(kind));
        uint64_t size_old = 0, size_new = 0;
        auto older = make_image(kind, size_old, 3);
        auto image = make_image(kind, size_new, 5);
        size_old = size_new = REGION;   // make_image's size guess is for its default run
        const uint64_t blk = first_counter_block(image, size_new, kind);
        REQUIRE(first_counter_block(older, size_old, kind) == blk);   // the same slot's area
        uint64_t area = 0;
        {
            AlignedBuffer region(size_new);
            std::memcpy(region.span().data(), image.data(), size_new);
            auto st = open_device_swmr_store(std::make_unique<RamDevice>(region.span()), kind, true);
            auto a = st->superblock_info(0);
            REQUIRE(a.has_value());
            area = a->counters_blocks / 2 * uint64_t(4096);
            st->close();
        }
        std::string what;
        REQUIRE(try_open(image, size_new, kind, what));

        auto damaged = image;
        std::memcpy(damaged.data() + blk, older.data() + blk, area);
        CHECK(memoria::chain_block_sealed(std::span<const uint8_t>(damaged.data() + blk, COUNTER_BLOCK_BYTES)));
        what.clear();
        CHECK_FALSE(try_open(damaged, size_new, kind, what));
        INFO(what);
        CHECK(what.find("a lost write") != std::string::npos);
    }
}
