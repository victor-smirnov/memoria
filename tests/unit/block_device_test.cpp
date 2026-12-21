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

// The block device's laws (stores/include/memoria/store/device/block_device.hpp,
// docs/swmr-aio-design.md A2) on every device, and the crash device's
// survivors.

#include <memoria/store/device/block_device.hpp>

#include "test_partition.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <functional>
#include <random>
#include <string>

#include <unistd.h>

using namespace memoria;
using namespace memoria::store;

namespace fs = std::filesystem;

namespace {

constexpr size_t B = DEVICE_ALIGNMENT;

class TempDir {
public:
    TempDir() {
        std::random_device rd;
        path_ = fs::temp_directory_path() / ("memoria-device-" + std::to_string(rd()) + "-" + std::to_string(::getpid()));
        fs::create_directories(path_);
    }
    ~TempDir() noexcept {
        std::error_code ec;
        fs::remove_all(path_, ec);
    }
    const fs::path& path() const noexcept { return path_; }

private:
    fs::path path_;
};

AlignedBuffer filled(size_t size, uint8_t seed)
{
    AlignedBuffer buf(size);
    for (size_t c = 0; c < size; c++) {
        buf.data()[c] = static_cast<uint8_t>(seed + c * 7 + c / 4096);
    }
    return buf;
}

bool equal(const AlignedBuffer& a, const AlignedBuffer& b) {
    return a.size() == b.size() && std::memcmp(a.data(), b.data(), a.size()) == 0;
}

// L1 and L2 on a device of 4 blocks.
void check_laws(BlockDevice& dev)
{
    REQUIRE(dev.alignment() == B);
    REQUIRE(dev.size() == 4 * B);

    // L1: never written: zero.
    AlignedBuffer z(4 * B), zero(4 * B);
    REQUIRE(dev.read(0, z.span()));
    REQUIRE(equal(z, zero));

    // L1: read after write, the last write wins, partial overlap.
    auto a = filled(2 * B, 1), b = filled(B, 2);
    REQUIRE(dev.write(B, a.span()));
    REQUIRE(dev.write(2 * B, b.span()));
    AlignedBuffer got(B);
    REQUIRE(dev.read(B, got.span()));
    REQUIRE(std::memcmp(got.data(), a.data(), B) == 0);
    REQUIRE(dev.read(2 * B, got.span()));
    REQUIRE(equal(got, b));

    // L2: past the size.
    auto past = dev.read(4 * B, got.span());
    REQUIRE_FALSE(past);
    REQUIRE(error_code(past.error()) == ErrorCode::INVALID_ARGUMENT);
    REQUIRE_FALSE(dev.write(3 * B, a.span()));
    REQUIRE(dev.size() == 4 * B);

    // L2: grow keeps the bytes, the new ones are zero, never shrinks.
    REQUIRE(dev.barrier());
    REQUIRE(dev.grow(6 * B));
    REQUIRE(dev.size() == 6 * B);
    REQUIRE(dev.read(2 * B, got.span()));
    REQUIRE(equal(got, b));
    AlignedBuffer tail(2 * B), tail_zero(2 * B);
    REQUIRE(dev.read(4 * B, tail.span()));
    REQUIRE(equal(tail, tail_zero));
    REQUIRE(dev.grow(2 * B));
    REQUIRE(dev.size() == 6 * B);
    REQUIRE(dev.write(5 * B, b.span()));
    REQUIRE(dev.read(5 * B, got.span()));
    REQUIRE(equal(got, b));
}

}

TEST_CASE("block device laws: ram", "[device]")
{
    RamDevice dev(4 * B);
    check_laws(dev);
}

// FG5: a growth the memory can't take is OUT_OF_SPACE, the device as it was.
// A request past the address space is the case tested: ASan's allocator
// and TSan's fail it with null here, as malloc does, instead of aborting
// (X-R10).
extern "C" const char* __asan_default_options()
{
    return "allocator_may_return_null=1";
}
extern "C" const char* __tsan_default_options()
{
    return "allocator_may_return_null=1";
}

TEST_CASE("ram device: a growth past the memory fails", "[device]")
{
    RamDevice dev(4 * B);
    auto grown = dev.grow(1ull << 52);
    REQUIRE_FALSE(grown);
    REQUIRE(error_code(grown.error()) == ErrorCode::OUT_OF_SPACE);
    REQUIRE(dev.size() == 4 * B);
    REQUIRE(dev.grow(8 * B));
    REQUIRE(dev.size() == 8 * B);
}

TEST_CASE("block device laws: a caller's region", "[device]")
{
    AlignedBuffer region(6 * B);
    RamDevice dev(region.span(), 4 * B);
    check_laws(dev);    // grows to 6 blocks: the whole region
}

TEST_CASE("block device laws: file", "[device]")
{
    TempDir dir;
    for (bool direct: {true, false}) {
        auto path = dir.path() / (direct ? "direct" : "buffered");
        auto dev = FileDevice::open(path, {.create = true, .initial_size = 4 * B, .direct = direct});
        REQUIRE(dev);
        if (!direct) {
            REQUIRE_FALSE((*dev)->direct());
        }
        check_laws(**dev);
        REQUIRE((*dev)->barrier());
        dev->reset();

        // Reopened: the size and the bytes.
        auto again = FileDevice::open(path, {});
        REQUIRE(again);
        REQUIRE((*again)->size() == 6 * B);
        AlignedBuffer got(B);
        REQUIRE((*again)->read(5 * B, got.span()));
        REQUIRE(equal(got, filled(B, 2)));

        // Read-only: reads, refuses writes and growth.
        again->reset();
        auto ro = FileDevice::open(path, {.read_only = true});
        REQUIRE(ro);
        REQUIRE((*ro)->read(5 * B, got.span()));
        REQUIRE_FALSE((*ro)->write(0, got.span()));
        REQUIRE_FALSE((*ro)->grow(8 * B));
    }
}

TEST_CASE("block device: a caller's region does not grow past its length", "[device]")
{
    AlignedBuffer region(2 * B);
    RamDevice dev(region.span());
    auto r = dev.grow(3 * B);
    REQUIRE_FALSE(r);
    REQUIRE(error_code(r.error()) == ErrorCode::OUT_OF_SPACE);
    REQUIRE(dev.size() == 2 * B);
}

TEST_CASE("block device: a missing file", "[device]")
{
    TempDir dir;
    auto dev = FileDevice::open(dir.path() / "none", {});
    REQUIRE_FALSE(dev);
    REQUIRE(error_code(dev.error()) == ErrorCode::IO);
}

namespace {

// A publication in miniature: data blocks, a barrier, a header, a barrier.
// Returns false at the device's first failure.
bool publish(BlockDevice& dev, uint8_t seed)
{
    auto data = filled(2 * B, seed), header = filled(B, seed + 100);
    return dev.write(2 * B, data.span()) && dev.barrier() && dev.write(0, header.span()) && dev.barrier();
}

}

TEST_CASE("crash device: every crash point, kill and lose", "[device]")
{
    std::vector<uint8_t> image(4 * B, 0);
    CrashDevice probe(image, 0);
    REQUIRE(publish(probe, 1));
    REQUIRE(probe.operations() == 4);
    REQUIRE_FALSE(probe.crashed());
    REQUIRE(probe.survivor(CrashDevice::Mode::kill) == probe.survivor(CrashDevice::Mode::lose));

    auto data = filled(2 * B, 1), header = filled(B, 101);
    for (uint64_t k = 1; k <= 4; k++) {
        CrashDevice dev(image, k);
        REQUIRE_FALSE(publish(dev, 1));
        REQUIRE(dev.crashed());
        REQUIRE(dev.operations() == k);
        // After a crash every operation fails.
        AlignedBuffer got(B);
        REQUIRE_FALSE(dev.read(0, got.span()));
        REQUIRE_FALSE(dev.barrier());

        auto kill = dev.survivor(CrashDevice::Mode::kill);
        auto lose = dev.survivor(CrashDevice::Mode::lose);
        auto data_in = [&](const std::vector<uint8_t>& s, size_t bytes) {
            return std::memcmp(s.data() + 2 * B, data.data(), bytes) == 0;
        };
        auto header_in = [&](const std::vector<uint8_t>& s, size_t bytes) {
            return std::memcmp(s.data(), header.data(), bytes) == 0;
        };
        auto zero = [&](const std::vector<uint8_t>& s, size_t pos, size_t bytes) {
            return std::all_of(s.begin() + pos, s.begin() + pos + bytes, [](uint8_t x) { return x == 0; });
        };

        switch (k) {
        case 1:     // the data write crashes: kill tears it in half, lose keeps nothing
            REQUIRE(data_in(kill, B));
            REQUIRE(zero(kill, 3 * B, B));
            REQUIRE(zero(lose, 0, 4 * B));
            break;
        case 2:     // the first barrier: the data written, not durable
            REQUIRE(data_in(kill, 2 * B));
            REQUIRE(zero(lose, 0, 4 * B));
            break;
        case 3:     // the header write: the data durable; the header torn (kill)
            REQUIRE(data_in(kill, 2 * B));
            REQUIRE(data_in(lose, 2 * B));
            REQUIRE(header_in(kill, B / 2));
            REQUIRE(zero(kill, B / 2, B / 2));
            REQUIRE(zero(lose, 0, B));
            break;
        case 4:     // the last barrier: the header written, not durable
            REQUIRE(header_in(kill, B));
            REQUIRE(data_in(lose, 2 * B));
            REQUIRE(zero(lose, 0, B));
            break;
        }
    }
}

// L5: a discard is a hint; what a range reads after it is unspecified, and a
// test device shows it (DISCARDED_BYTE). A file gets a hole: zeros.
TEST_CASE("block device: discard", "[device][discard]")
{
    auto data = filled(4 * B, 9);
    auto check_around = [&](BlockDevice& dev) {
        AlignedBuffer got(B);
        REQUIRE(dev.read(0, got.span()));
        REQUIRE(std::memcmp(got.data(), data.data(), B) == 0);
        REQUIRE(dev.read(3 * B, got.span()));
        REQUIRE(std::memcmp(got.data(), data.data() + 3 * B, B) == 0);
    };

    SECTION("ram") {
        RamDevice dev(4 * B);
        REQUIRE(dev.limits().discard);
        REQUIRE(dev.write(0, data.span()));
        REQUIRE(dev.discard(B, 2 * B));
        check_around(dev);
        AlignedBuffer got(2 * B);
        REQUIRE(dev.read(B, got.span()));
        REQUIRE(std::all_of(got.data(), got.data() + got.size(), [](uint8_t b) { return b == DISCARDED_BYTE; }));
        REQUIRE_FALSE(dev.discard(3 * B, 2 * B));    // past the size
    }
    SECTION("file") {
        TempDir dir;
        auto dev = FileDevice::open(dir.path() / "f", {.create = true, .initial_size = 4 * B});
        REQUIRE(dev);
        REQUIRE((*dev)->limits().discard);
        REQUIRE((*dev)->write(0, data.span()));
        REQUIRE((*dev)->discard(B, 2 * B));
        check_around(**dev);
        AlignedBuffer got(2 * B), zero(2 * B);
        REQUIRE((*dev)->read(B, got.span()));
        REQUIRE(equal(got, zero));
        REQUIRE((*dev)->size() == 4 * B);
    }
}

// A discard among a crash device's operations: it counts as one, and a
// survivor has it in its place among the writes, in both modes.
TEST_CASE("crash device: discards in the survivors", "[device][discard]")
{
    std::vector<uint8_t> image(4 * B, 0);
    auto a = filled(2 * B, 3), b = filled(B, 4);
    auto run = [&](CrashDevice& dev) {
        return dev.write(0, a.span()) && dev.barrier() && dev.discard(0, 2 * B) && dev.write(B, b.span());
    };
    CrashDevice probe(image, 0);
    REQUIRE(run(probe));
    REQUIRE(probe.operations() == 4);

    auto block = [&](const std::vector<uint8_t>& img, size_t n) { return std::span<const uint8_t>(img.data() + n * B, B); };
    auto is_discarded = [](std::span<const uint8_t> s) {
        return std::all_of(s.begin(), s.end(), [](uint8_t x) { return x == DISCARDED_BYTE; });
    };
    auto is = [](std::span<const uint8_t> s, const uint8_t* bytes) { return std::memcmp(s.data(), bytes, B) == 0; };

    // No crash, kill: the discard, then b over block 1.
    auto all = probe.survivor(CrashDevice::Mode::kill);
    REQUIRE(is_discarded(block(all, 0)));
    REQUIRE(is(block(all, 1), b.data()));
    // Lose: b is lost, the discard is not (a drive acts on it at any time).
    auto lost = probe.survivor(CrashDevice::Mode::lose);
    REQUIRE(is_discarded(block(lost, 0)));
    REQUIRE(is_discarded(block(lost, 1)));

    // A crash at the discard: it did not happen.
    CrashDevice at3(image, 3);
    REQUIRE_FALSE(run(at3));
    auto s3 = at3.survivor(CrashDevice::Mode::kill);
    REQUIRE(is(block(s3, 0), a.data()));
    REQUIRE(is(block(s3, 1), a.data() + B));
    // After it: reads see the discard.
    CrashDevice at4(image, 4);
    REQUIRE_FALSE(run(at4));
    REQUIRE(is_discarded(block(at4.survivor(CrashDevice::Mode::lose), 1)));
}

// R1: a raw partition through FileDevice: its size, O_EXCL, growth within
// it, the file system check of `create`, discards.
TEST_CASE("block device: a raw partition", "[device][partition]")
{
    MEMORIA_REQUIRE_TEST_PARTITION(part);
    REQUIRE(is_block_device_path(part));

    // A file system's signature (ext4's magic) refuses `create`.
    {
        auto dev = FileDevice::open(part, {.create = true, .overwrite = true});
        REQUIRE(dev);
        AlignedBuffer head(2 * B);
        head.data()[0x438] = 0x53;
        head.data()[0x439] = 0xEF;
        REQUIRE((*dev)->write(0, head.span()));
        REQUIRE((*dev)->barrier());
    }
    {
        auto refused = FileDevice::open(part, {.create = true});
        REQUIRE_FALSE(refused);
        REQUIRE(error_code(refused.error()) == ErrorCode::INVALID_ARGUMENT);
        INFO(refused.error().message());
        REQUIRE(std::string(refused.error().message()).find("ext2/3/4") != std::string::npos);
    }

    auto opened = FileDevice::open(part, {.create = true, .initial_size = 16 * B, .overwrite = true});
    REQUIRE(opened);
    FileDevice& dev = **opened;
    REQUIRE(dev.is_block_device());
    REQUIRE(dev.direct());
    REQUIRE(dev.describe() == "partition:" + part);
    REQUIRE(dev.alignment() == B);
    // The store's extent starts at the initial size; the partition is its
    // capacity (R1).
    REQUIRE(dev.size() == 16 * B);
    REQUIRE(dev.capacity() >= (uint64_t{1} << 30));
    REQUIRE(dev.capacity() % B == 0);
    REQUIRE(dev.limits().discard);
    REQUIRE_FALSE(dev.write(16 * B, filled(B, 1).span()));

    // A second writer is refused while this one holds it; a reader is not.
    auto second = FileDevice::open(part, {});
    REQUIRE_FALSE(second);
    REQUIRE(std::string(second.error().message()).find("busy") != std::string::npos);
    auto reader = FileDevice::open(part, {.read_only = true});
    REQUIRE(reader);

    // Grown to the whole partition: reads and writes at both ends.
    REQUIRE(dev.grow(dev.capacity()));
    REQUIRE(dev.size() == dev.capacity());
    auto data = filled(4 * B, 5);
    const uint64_t last = dev.size() - 4 * B;
    REQUIRE(dev.write(0, data.span()));
    REQUIRE(dev.write(last, data.span()));
    REQUIRE(dev.barrier());
    AlignedBuffer got(4 * B);
    REQUIRE((*reader)->read(last, got.span()));
    REQUIRE(equal(got, data));
    REQUIRE_FALSE(dev.write(dev.size(), data.span()));

    // Growth: no shrinking, past the partition OUT_OF_SPACE.
    const uint64_t size = dev.size();
    REQUIRE(dev.grow(size / 2));
    REQUIRE(dev.grow(size));
    REQUIRE(dev.size() == size);
    auto past = dev.grow(size + B);
    REQUIRE_FALSE(past);
    REQUIRE(error_code(past.error()) == ErrorCode::OUT_OF_SPACE);

    // A discard succeeds; the rest keeps its bytes.
    REQUIRE(dev.discard(B, 2 * B));
    REQUIRE(dev.read(0, got.span()));
    REQUIRE(std::memcmp(got.data(), data.data(), B) == 0);
    REQUIRE(std::memcmp(got.data() + 3 * B, data.data() + 3 * B, B) == 0);
    REQUIRE_FALSE(dev.discard(size - B, 2 * B));
}
