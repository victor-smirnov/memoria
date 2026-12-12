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

// The thread's io_uring and the file driver over it (docs/swmr-aio-design.md,
// S5 D3-D5): the queue's requests on the ring, the main context waiting by
// reaping, fibers waiting while an event loop reaps, the synchronous
// fallback where the thread has no ring.

#include <memoria/core/io/io_ring.hpp>
#include <memoria/store/device/ring_driver.hpp>
#include <memoria/store/device/block_cache.hpp>
#include <memoria/fibers/fibers.hpp>

#include <catch2/catch_test_macros.hpp>

#include "test_partition.hpp"

#include <sys/uio.h>
#include <unistd.h>

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <functional>
#include <random>
#include <thread>
#include <vector>

using namespace memoria;
using namespace memoria::store;
namespace fs = std::filesystem;

namespace {

constexpr size_t B = DEVICE_ALIGNMENT;

class TempDir {
public:
    TempDir() {
        std::random_device rd;
        path_ = fs::temp_directory_path() / ("memoria-ring-" + std::to_string(rd()) + "-" + std::to_string(::getpid()));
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

std::unique_ptr<FileDevice> make_file(const TempDir& dir, size_t blocks)
{
    auto dev = FileDevice::open(dir.path() / "dev", FileDeviceOptions{.create = true, .initial_size = blocks * B});
    REQUIRE(dev);
    return std::move(*dev);
}

std::unique_ptr<io::IoRing> make_ring()
{
    auto ring = io::IoRing::make(64);
    REQUIRE(ring);
    return std::move(*ring);
}

void fill(std::span<uint8_t> bytes, uint64_t pos, uint64_t version)
{
    for (size_t c = 0; c < bytes.size(); c++) {
        bytes[c] = static_cast<uint8_t>(pos / B * 13 + version * 5 + c / 64);
    }
}

bool filled(std::span<const uint8_t> bytes, uint64_t pos, uint64_t version)
{
    for (size_t c = 0; c < bytes.size(); c++) {
        if (bytes[c] != static_cast<uint8_t>(pos / B * 13 + version * 5 + c / 64)) {
            return false;
        }
    }
    return true;
}

struct CountingOp final: io::RingOp {
    int calls{};
    int32_t result{};
    void complete(int32_t r) noexcept override {
        calls++;
        result = r;
    }
};

// The thread's event loop, as a reactor's: the main context lets the fibers
// run, then delivers the ring's completions (waiting for one when nothing
// else can go on), until `done`.
void event_loop(io::IoRing& ring, const std::function<bool()>& done)
{
    while (!done()) {
        fibers::this_fiber::yield();
        if (ring.in_flight()) {
            ring.reap(true);
        }
    }
}

}

TEST_CASE("io ring: a file's writes, fdatasync and reads, linked and not", "[ioqueue][ring]")
{
    TempDir dir;
    auto dev = make_file(dir, 8);
    auto ring = make_ring();

    AlignedBuffer out(2 * B), in(2 * B);
    fill(out.span(), 0, 1);
    iovec wv{out.data(), out.size()};
    iovec rv{in.data(), in.size()};

    CountingOp sync_op, write_op, read_op;
    ring->fdatasync(dev->fd(), &sync_op, true);    // runs before the write
    ring->writev(dev->fd(), &wv, 1, 2 * B, RWF_DSYNC, &write_op);
    REQUIRE(ring->in_flight() == 0);
    ring->submit();
    REQUIRE(ring->in_flight() == 2);
    while (ring->in_flight()) {
        ring->reap(true);
    }
    REQUIRE(sync_op.calls == 1);
    REQUIRE(sync_op.result == 0);
    REQUIRE(write_op.calls == 1);
    REQUIRE(write_op.result == static_cast<int32_t>(2 * B));

    ring->readv(dev->fd(), &rv, 1, 2 * B, &read_op);
    ring->submit();
    REQUIRE(ring->reap(true) == 1);
    REQUIRE(read_op.result == static_cast<int32_t>(2 * B));
    REQUIRE(filled(in.span(), 0, 1));

    // A failure is a negative errno, and cancels what is linked to it.
    CountingOp bad, linked;
    ring->fdatasync(-1, &bad, true);
    ring->fdatasync(dev->fd(), &linked);
    ring->submit();
    while (ring->in_flight()) {
        ring->reap(true);
    }
    REQUIRE(bad.result == -EBADF);
    REQUIRE(linked.result == -ECANCELED);

    // Completions make the eventfd readable.
    CountingOp again;
    ring->fdatasync(dev->fd(), &again);
    ring->submit();
    ring->reap(true);
    uint64_t count{};
    REQUIRE(::read(ring->event_fd(), &count, sizeof(count)) == sizeof(count));
    REQUIRE(count > 0);
    ring->drain_event_fd();
}

TEST_CASE("ring driver: the queue's requests on the thread's ring", "[ioqueue][ring]")
{
    TempDir dir;
    auto dev = make_file(dir, 64);
    auto ring = make_ring();

    auto exercise = [&](RingDriver& driver, bool ringed) {
        IoQueue queue(driver);
        // Writes of every kind, a flush, reads back.
        std::vector<AlignedBuffer> bufs;
        for (uint64_t k = 0; k < 32; k++) {
            bufs.emplace_back(B);
            fill(bufs.back().span(), k * B, ringed ? 3 : 4);
        }
        {
            IoQueue::Plug plug(queue);
            for (uint64_t k = 0; k < 32; k++) {
                const uint8_t flags = k == 31 ? IO_FUA | IO_PREFLUSH : IO_NONE;
                REQUIRE(queue.write(k * B, bufs[k].span(), IoClass::CHECKPOINT, flags));
            }
        }
        REQUIRE(queue.flush());
        for (uint64_t k = 0; k < 32; k++) {
            AlignedBuffer got(B);
            REQUIRE(queue.read(k * B, got.span()));
            REQUIRE(filled(got.span(), k * B, ringed ? 3 : 4));
        }
        // A read past the file's end: short on the ring, then an error.
        AlignedBuffer past(B);
        REQUIRE_FALSE(queue.read(dev->size(), past.span()));
        // A write past the device's size is refused as the device refuses
        // it (L2; the fd would grow the file), the file stays as it was.
        const uint64_t size = dev->size();
        auto refused = queue.write(size, past.span(), IoClass::CHECKPOINT);
        REQUIRE_FALSE(refused);
        REQUIRE(error_code(refused.error()) == ErrorCode::INVALID_ARGUMENT);
        REQUIRE(std::filesystem::file_size(dir.path() / "dev") == size);
        REQUIRE(queue.in_flight() == 0);
        REQUIRE(driver.in_flight() == 0);
    };

    SECTION("with a ring: the main context waits by reaping") {
        io::IoRing::Binding binding(*ring);
        RingDriver driver(*dev);
        REQUIRE(driver.waiter_reaps());
        exercise(driver, true);
        REQUIRE(ring->in_flight() == 0);
    }
    SECTION("without one: synchronous") {
        REQUIRE(io::IoRing::current() == nullptr);
        RingDriver driver(*dev);
        REQUIRE_FALSE(driver.waiter_reaps());
        exercise(driver, false);
    }
}

// R3, P5 (docs/raw-device-design.md): in a file a DISCARD is the ring's
// fallocate (AUTO), or goes to the helper thread and completes on the ring's
// thread through the eventfd (HELPER); the block command fails in a file and
// the driver turns to the helper for it and every later one (COMMAND: how a
// kernel before 6.12 looks). Many at once, mixed with writes; without a
// ring, synchronously. A discard in a file is a hole.
TEST_CASE("ring driver: discards in a file, on the ring and by the helper", "[ioqueue][ring][discard]")
{
    TempDir dir;
    auto dev = make_file(dir, 64);
    auto ring = make_ring();

    auto exercise = [&](RingDriver& driver) {
        IoQueue queue(driver);
        std::vector<AlignedBuffer> bufs;
        for (uint64_t k = 0; k < 64; k++) {
            bufs.emplace_back(B);
            fill(bufs.back().span(), k * B, 5);
        }
        {
            IoQueue::Plug plug(queue);
            for (uint64_t k = 0; k < 64; k++) {
                REQUIRE(queue.write(k * B, bufs[k].span(), IoClass::CHECKPOINT));
            }
        }
        REQUIRE(queue.flush());

        // Every other block discarded, all in one plug, then a write over one.
        std::vector<std::unique_ptr<IoRequest>> discards;
        std::vector<int> done(32, 0);
        {
            IoQueue::Plug plug(queue);
            for (uint64_t k = 0; k < 32; k++) {
                discards.push_back(std::make_unique<IoRequest>(IoRequest{
                    .op = IoOp::DISCARD, .cls = IoClass::WRITEBACK, .pos = 2 * k * B, .length = B,
                    .done = [](IoRequest& r, Expected<void>&& status) noexcept {
                        *static_cast<int*>(r.context) += status ? 1 : 100;
                    },
                    .context = &done[k]}));
                plug.add(*discards.back());
            }
        }
        for (auto& r: discards) {
            queue.wait(*r);
        }
        REQUIRE(std::all_of(done.begin(), done.end(), [](int n) { return n == 1; }));
        REQUIRE(queue.write(2 * B, bufs[2].span(), IoClass::CHECKPOINT));

        AlignedBuffer zero(B);
        for (uint64_t k = 0; k < 64; k++) {
            AlignedBuffer got(B);
            REQUIRE(queue.read(k * B, got.span()));
            if (k % 2 == 1 || k == 2) {
                REQUIRE(filled(got.span(), k * B, 5));
            }
            else {
                REQUIRE(std::memcmp(got.data(), zero.data(), B) == 0);
            }
        }
        REQUIRE(queue.stats().discards == 32);
        REQUIRE(queue.in_flight() == 0);
        REQUIRE(driver.in_flight() == 0);
    };

    SECTION("with a ring: a hole by fallocate") {
        io::IoRing::Binding binding(*ring);
        RingDriver driver(*dev);
        exercise(driver);
        REQUIRE(ring->in_flight() == 0);
    }
    SECTION("with a ring: the helper") {
        io::IoRing::Binding binding(*ring);
        RingDriver driver(*dev, RingDiscards::HELPER);
        exercise(driver);
        REQUIRE_FALSE(driver.command_discards());
        REQUIRE(ring->in_flight() == 0);
    }
    SECTION("with a ring: the command fails, the helper takes over") {
        io::IoRing::Binding binding(*ring);
        RingDriver driver(*dev, RingDiscards::COMMAND);
        REQUIRE(driver.command_discards());
        exercise(driver);
        REQUIRE_FALSE(driver.command_discards());
        REQUIRE(ring->in_flight() == 0);
    }
    SECTION("without one") {
        RingDriver driver(*dev);
        exercise(driver);
    }
}

// P5: on a partition a DISCARD is the ring's BLOCK_URING_CMD_DISCARD (kernel
// 6.12), in batches: those started while others are in the kernel are held
// until those complete. A discarded
// range reads as anything (no zeros promised), the others as written, and a
// write after a discard reads back.
TEST_CASE("ring driver: discards on a partition by the ring's command", "[ioqueue][ring][discard][partition]")
{
    MEMORIA_REQUIRE_TEST_PARTITION(part);
    auto dev = store::FileDevice::open(part, {.create = true, .overwrite = true});
    REQUIRE(dev);
    auto ring = make_ring();
    io::IoRing::Binding binding(*ring);
    RingDriver driver(**dev);
    IoQueue queue(driver);

    constexpr uint64_t N = 256;
    std::vector<AlignedBuffer> bufs;
    for (uint64_t k = 0; k < N; k++) {
        bufs.emplace_back(B);
        fill(bufs.back().span(), k * B, 7);
    }
    {
        IoQueue::Plug plug(queue);
        for (uint64_t k = 0; k < N; k++) {
            REQUIRE(queue.write(k * B, bufs[k].span(), IoClass::CHECKPOINT));
        }
    }
    REQUIRE(queue.flush());

    // Two rounds: the second starts while the first is in the kernel (held).
    std::vector<std::unique_ptr<IoRequest>> discards;
    std::vector<int> done(N / 2, 0);
    for (uint64_t round = 0; round < 2; round++) {
        IoQueue::Plug plug(queue);
        for (uint64_t k = round; k < N / 2; k += 2) {
            discards.push_back(std::make_unique<IoRequest>(IoRequest{
                .op = IoOp::DISCARD, .cls = IoClass::WRITEBACK, .pos = 2 * k * B, .length = B,
                .done = [](IoRequest& r, Expected<void>&& status) noexcept {
                    *static_cast<int*>(r.context) += status ? 1 : 100;
                },
                .context = &done[k]}));
            plug.add(*discards.back());
        }
    }
    for (auto& r: discards) {
        queue.wait(*r);
    }
    REQUIRE(std::all_of(done.begin(), done.end(), [](int n) { return n == 1; }));
    REQUIRE(driver.command_discards());
    REQUIRE(queue.write(2 * B, bufs[2].span(), IoClass::CHECKPOINT));

    for (uint64_t k = 0; k < N; k++) {
        AlignedBuffer got(B);
        REQUIRE(queue.read(k * B, got.span()));
        if (k % 2 == 1 || k == 2) {
            REQUIRE(filled(got.span(), k * B, 7));
        }
    }
    REQUIRE(queue.stats().discards == N / 2);
    REQUIRE(queue.in_flight() == 0);
    REQUIRE(driver.in_flight() == 0);
    REQUIRE(ring->in_flight() == 0);
}

// M-R20 (M-R5's open item): EINVAL from the ring's discard command is the
// range's (past the partition's end; an unaligned range is a programming
// error the device stops at), not a kernel without the command: that one
// range fails, by the helper's BLKDISCARD; ring discards stay on.
TEST_CASE("M-R20: a discard the kernel refuses for its range keeps ring discards on", "[ioqueue][ring][discard][partition][memoria-review]")
{
    MEMORIA_REQUIRE_TEST_PARTITION(part);
    auto dev = store::FileDevice::open(part, {.create = true, .overwrite = true});
    REQUIRE(dev);
    auto ring = make_ring();
    io::IoRing::Binding binding(*ring);
    RingDriver driver(**dev);
    IoQueue queue(driver);
    REQUIRE(driver.command_discards());

    auto discard = [&](uint64_t pos, uint64_t length) {
        int outcome = 0;
        IoRequest r{.op = IoOp::DISCARD, .cls = IoClass::WRITEBACK, .pos = pos, .length = length,
                    .done = [](IoRequest& r, Expected<void>&& status) noexcept {
                        *static_cast<int*>(r.context) = status ? 1 : 2;
                    },
                    .context = &outcome};
        {
            IoQueue::Plug plug(queue);
            plug.add(r);
        }
        queue.wait(r);
        return outcome;
    };
    const uint64_t end = (*dev)->max_size() / B * B;
    CHECK(discard(end, B) == 2);
    CHECK(driver.command_discards());
    CHECK(discard(4 * B, B) == 1);
    CHECK(driver.command_discards());
    REQUIRE(queue.in_flight() == 0);
    REQUIRE(driver.in_flight() == 0);
    REQUIRE(ring->in_flight() == 0);
}

// O5 B1 (docs/oltp-store-design.md): FUA is the device's own only when asked
// for; otherwise the ring links the write to an fdatasync. Either way a FUA
// write, with a PREFLUSH or without, completes once and reads back.
TEST_CASE("ring driver: FUA writes, native and emulated", "[ioqueue][ring]")
{
    TempDir dir;
    auto ring = make_ring();
    io::IoRing::Binding binding(*ring);

    for (bool native: {false, true})
    {
        auto opened = FileDevice::open(dir.path() / (native ? "native" : "emulated"),
                                       FileDeviceOptions{.create = true, .initial_size = 16 * B, .native_fua = native});
        REQUIRE(opened);
        auto& dev = **opened;
        REQUIRE(dev.limits().native_fua == native);

        RingDriver driver(dev);
        IoQueue queue(driver);
        std::vector<AlignedBuffer> bufs;
        for (uint64_t k = 0; k < 8; k++) {
            bufs.emplace_back(B);
            fill(bufs.back().span(), k * B, native ? 7 : 8);
        }
        for (uint64_t k = 0; k < 8; k++) {
            const uint8_t flags = k % 2 ? IO_FUA | IO_PREFLUSH : IO_FUA;
            REQUIRE(queue.write(k * B, bufs[k].span(), IoClass::CHECKPOINT, flags));
        }
        REQUIRE(queue.in_flight() == 0);
        REQUIRE(driver.in_flight() == 0);
        REQUIRE(ring->in_flight() == 0);
        for (uint64_t k = 0; k < 8; k++) {
            AlignedBuffer got(B);
            REQUIRE(dev.read(k * B, got.span()));
            REQUIRE(filled(got.span(), k * B, native ? 7 : 8));
        }
    }
}

TEST_CASE("ring driver: fibers on a block cache while the event loop reaps", "[cache][ring]")
{
    // Readers pin published blocks and check them; a writer creates and
    // publishes; the cache keeps 4 of 128 blocks, so gets load and write
    // back. Fibers suspend on their I/O, the main context reaps the ring.
    constexpr size_t BLOCKS = 128;
    TempDir dir;
    auto dev = make_file(dir, BLOCKS);
    auto ring = make_ring();
    io::IoRing::Binding binding(*ring);
    RingDriver driver(*dev);
    BlockCache cache(driver, 4 * B);

    std::vector<uint64_t> published(BLOCKS);
    bool writer_done{false};
    int running{0};
    uint64_t reads{0}, failures{0};

    std::vector<fibers::fiber> ff;
    for (int r = 0; r < 4; r++) {
        running++;
        ff.emplace_back([&, r] {
            std::mt19937_64 rng(r + 1);
            while (!writer_done) {
                uint64_t k = rng() % BLOCKS;
                if (!published[k]) {
                    fibers::this_fiber::yield();
                    continue;
                }
                auto pin = cache.get(k * B, B);
                if (!pin || !filled(pin->span(), k * B, published[k])) {
                    failures++;
                }
                reads++;
            }
            running--;
        });
    }
    running++;
    ff.emplace_back([&] {
        std::mt19937_64 rng(99);
        for (uint64_t v = 1; v <= 1500; v++) {
            uint64_t k = rng() % BLOCKS;
            if (published[k]) {
                continue;
            }
            auto pin = cache.create(k * B, B);
            REQUIRE(pin);
            fill(pin->span(), k * B, v);
            pin->reset();
            published[k] = v;
            if (v % 300 == 0) {
                REQUIRE(cache.flush());
            }
        }
        REQUIRE(cache.flush());
        writer_done = true;
        running--;
    });

    event_loop(*ring, [&] { return running == 0; });
    for (auto& f: ff) {
        REQUIRE(f.join());
    }
    REQUIRE(failures == 0);
    REQUIRE(reads > 0);
    REQUIRE(driver.in_flight() == 0);

    AlignedBuffer got(B);
    for (uint64_t k = 0; k < BLOCKS; k++) {
        if (published[k]) {
            REQUIRE(dev->read(k * B, got.span()));
            REQUIRE(filled(got.span(), k * B, published[k]));
        }
    }
    REQUIRE(cache.stats().misses > 0);
    REQUIRE(cache.stats().write_backs > 0);
}

TEST_CASE("ring driver: the cache's controller from the main context", "[cache][ring]")
{
    // No fibers: the thread's main context creates blocks past dirty_limit,
    // waits for the controller's writes by reaping, gets blocks being
    // written, flushes.
    constexpr size_t BLOCKS = 256;
    TempDir dir;
    auto dev = make_file(dir, BLOCKS);
    auto ring = make_ring();
    io::IoRing::Binding binding(*ring);
    RingDriver driver(*dev);
    BlockCache cache(driver, BLOCKS * B);
    cache.set_dirty_thresholds(8 * B, 32 * B);

    for (uint64_t k = 0; k < BLOCKS; k++) {
        auto pin = cache.create(k * B, B);
        REQUIRE(pin);
        fill(pin->span(), k * B, 7);
        pin->reset();
        REQUIRE(cache.dirty_bytes() <= 33 * B);
        if (k % 16 == 0 && k) {
            // A block whose write may be in flight, changed again.
            auto again = cache.get((k - 1) * B, B);
            REQUIRE(again);
            cache.mark_dirty(*again);
            fill(again->span(), (k - 1) * B, 8);
        }
    }
    REQUIRE(cache.stats().background > 0);
    REQUIRE(cache.flush());
    REQUIRE(cache.dirty_count() == 0);
    REQUIRE(cache.background_in_flight() == 0);
    REQUIRE(driver.in_flight() == 0);
    AlignedBuffer got(B);
    for (uint64_t k = 0; k < BLOCKS; k++) {
        REQUIRE(dev->read(k * B, got.span()));
        const bool changed = (k + 1) % 16 == 0 && k + 1 < BLOCKS;
        REQUIRE(filled(got.span(), k * B, changed ? 8 : 7));
    }
}

// R10-A: the main context over a ring waits for a block another fiber is
// loading (wait_out): it hung (the reap left the loader READY, the state
// LOADING, and wait_some() then waited for a completion nobody reaped).
TEST_CASE("ring driver: the main context gets a block a fiber is loading", "[cache][ring]")
{
    constexpr size_t BLOCKS = 64;
    TempDir dir;
    auto dev = make_file(dir, BLOCKS);
    {
        AlignedBuffer b(B);
        for (uint64_t k = 0; k < BLOCKS; k++) {
            fill(b.span(), k * B, 3);
            REQUIRE(dev->write(k * B, b.span()));
        }
    }
    auto ring = make_ring();
    io::IoRing::Binding binding(*ring);
    RingDriver driver(*dev);
    BlockCache cache(driver, BLOCKS * B);
    for (uint64_t k = 0; k < 8; k++) {
        bool started = false, loaded = false;
        fibers::fiber f([&] {
            started = true;
            auto pin = cache.get(k * B, B);
            REQUIRE(pin);
            loaded = true;
        });
        while (!started) {
            fibers::this_fiber::yield();
        }
        auto pin = cache.get(k * B, B);
        REQUIRE(pin);
        CHECK(filled(pin->span(), k * B, 3));
        pin->reset();
        REQUIRE(f.join());
        CHECK(loaded);
    }
}

// M-R4 (docs/memoria-review.md): every context blocked on fiber primitives
// while an operation is on the ring (a pipe read that a thread satisfies
// later) and a fiber sleeps. The idle hook did not wait in the ring while a
// timer was pending; the scheduler slept until the timer, and the
// completion, and the fiber waiting for it, waited for the timer.
TEST_CASE("M-R4: a completion on the ring does not wait for a pending timer", "[ioqueue][ring][memoria-review]")
{
    auto ring = make_ring();
    io::IoRing::Binding binding(*ring);
    TempDir dir;
    auto dev = make_file(dir, 4);
    RingDriver driver(*dev);    // installs the idle hook

    int fds[2];
    REQUIRE(::pipe(fds) == 0);

    struct PromiseOp final: io::RingOp {
        fibers::promise<int32_t> done;
        void complete(int32_t r) noexcept override { done.set_value(r); }
    } op;
    auto result = op.done.get_future();

    char byte{};
    iovec iov{&byte, 1};
    ring->readv(fds[0], &iov, 1, 0, &op, false);
    ring->submit();

    using Clock = std::chrono::steady_clock;
    const auto t0 = Clock::now();
    Clock::duration took{};

    std::thread writer([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        REQUIRE(::write(fds[1], "x", 1) == 1);
    });
    fibers::fiber sleeper([] { fibers::this_fiber::sleep_for(std::chrono::milliseconds(500)); });
    fibers::fiber reader([&] {
        auto rr = result.get();
        REQUIRE(rr);
        REQUIRE(*rr == 1);
        took = Clock::now() - t0;
    });
    REQUIRE(reader.join());
    REQUIRE(sleeper.join());
    writer.join();
    ::close(fds[0]);
    ::close(fds[1]);
    CHECK(took < std::chrono::milliseconds(300));
}
