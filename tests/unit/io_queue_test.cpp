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

// The block I/O queue's laws (stores/include/memoria/store/device/io_queue.hpp,
// docs/io-stack-design.md, I1): R1-R4, merging within the driver's limits,
// the devices' vectored I/O (L4), and the cache's plugged writes.

#include <memoria/store/device/io_queue.hpp>
#include <memoria/store/device/block_cache.hpp>

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <deque>
#include <map>
#include <optional>
#include <random>
#include <string>
#include <vector>

#include <sys/wait.h>
#include <unistd.h>

using namespace memoria;
using namespace memoria::store;

namespace fs = std::filesystem;

namespace {

constexpr size_t B = DEVICE_ALIGNMENT;

// A RAM device that records its driver calls and can fail writes that touch
// a range.
class RecordingDevice final: public BlockDevice {
public:
    struct Call {
        char op;                // 'r', 'w', 'b', 'd'
        uint64_t pos;
        size_t bytes;
        size_t segments;
        bool fua;
    };

    RecordingDevice(uint64_t size, DeviceLimits limits = {}): ram_(size), limits_(limits) {}

    size_t alignment() const noexcept override { return B; }
    uint64_t size() const noexcept override { return ram_.size(); }
    Expected<void> read(uint64_t pos, std::span<uint8_t> out) override { return ram_.read(pos, out); }
    Expected<void> write(uint64_t pos, std::span<const uint8_t> in) override { return ram_.write(pos, in); }
    Expected<void> barrier() override {
        calls.push_back(Call{'b', 0, 0, 0, false});
        return {};
    }
    Expected<void> grow(uint64_t new_size) override { return ram_.grow(new_size); }
    Expected<void> discard(uint64_t pos, uint64_t length) override {
        calls.push_back(Call{'d', pos, length, 0, false});
        return ram_.discard(pos, length);
    }
    std::string describe() const override { return "recording"; }
    DeviceLimits limits() const noexcept override { return limits_; }

    Expected<void> readv(uint64_t pos, std::span<const std::span<uint8_t>> segments) override
    {
        size_t bytes = 0;
        for (auto s: segments) {
            bytes += s.size();
        }
        calls.push_back(Call{'r', pos, bytes, segments.size(), false});
        return BlockDevice::readv(pos, segments);
    }

    Expected<void> writev(uint64_t pos, std::span<const std::span<const uint8_t>> segments, bool fua) override
    {
        size_t bytes = 0;
        for (auto s: segments) {
            bytes += s.size();
        }
        calls.push_back(Call{'w', pos, bytes, segments.size(), fua});
        if (pos < fail_to_ && pos + bytes > fail_from_) {
            return make_error(ErrorCode::IO, "recording: a failing write at {}", pos);
        }
        // FUA is native here: no barrier of its own.
        return BlockDevice::writev(pos, segments, false);
    }

    void fail_writes(uint64_t from, uint64_t to) noexcept { fail_from_ = from; fail_to_ = to; }

    size_t count(char op) const {
        size_t n = 0;
        for (const Call& c: calls) {
            n += c.op == op;
        }
        return n;
    }

    std::span<const uint8_t> bytes() const noexcept { return ram_.bytes(); }

    std::vector<Call> calls;

private:
    RamDevice ram_;
    DeviceLimits limits_;
    uint64_t fail_from_{0}, fail_to_{0};
};

// A request with its own buffer and a record of its completions.
struct Probe {
    IoRequest request;
    AlignedBuffer buffer;
    int completions{0};
    bool ok{false};
    ErrorCode code{};
    // Times on the simulator's clock: submitted (by the test), started and
    // finished (by the simulator's hooks).
    uint64_t submitted{UINT64_MAX}, started{UINT64_MAX}, finished{UINT64_MAX};

    Probe(IoOp op, uint64_t pos, size_t size, uint8_t seed = 0, uint8_t flags = IO_NONE, std::optional<IoClass> cls = {}):
        buffer(size ? size : B)
    {
        for (size_t c = 0; c < size; c++) {
            buffer.data()[c] = static_cast<uint8_t>(seed + c / B);
        }
        request = IoRequest{
            .op = op, .cls = cls ? *cls : op == IoOp::READ ? IoClass::SYNC_READ : IoClass::CHECKPOINT, .flags = flags, .pos = pos,
            .buffer = size && op != IoOp::DISCARD ? buffer.span() : std::span<uint8_t>{},
            .length = op == IoOp::DISCARD ? size : 0,
            .done = [](IoRequest& r, Expected<void>&& status) noexcept {
                auto* p = static_cast<Probe*>(r.context);
                p->completions++;
                p->ok = static_cast<bool>(status);
                if (!status) {
                    p->code = error_code(status.error());
                }
            },
            .context = this,
        };
    }

    Probe(const Probe&) = delete;
};

std::vector<std::unique_ptr<Probe>> contiguous_writes(size_t n, uint64_t from = 0)
{
    std::vector<std::unique_ptr<Probe>> out;
    for (size_t c = 0; c < n; c++) {
        out.push_back(std::make_unique<Probe>(IoOp::WRITE, from + c * B, B, static_cast<uint8_t>(c + 1)));
    }
    return out;
}

void submit_all(IoQueue& queue, std::vector<std::unique_ptr<Probe>>& probes)
{
    IoQueue::Plug plug(queue);
    for (auto& p: probes) {
        plug.add(p->request);
    }
    plug.submit();
}

// A driver with a virtual clock: a transfer takes a base time per op plus its
// bytes over a bandwidth, with seeded jitter; up to `depth` are in flight;
// reap() completes the earliest one (completions reorder). Data lives in a RAM
// device and moves at completion.
class SimDriver final: public IoDriver {
public:
    struct Start {
        uint64_t at;
        IoOp op;
        IoClass cls;
        uint64_t pos;
        uint64_t bytes;
        uint8_t flags;
        size_t parts;
    };

    SimDriver(uint64_t size, DeviceLimits limits, uint64_t seed): ram_(size), limits_(limits), rng_(seed) {}

    DeviceLimits limits() const noexcept override { return limits_; }
    uint64_t now_ns() const noexcept override { return now_; }

    void start(IoTransfer& t) override
    {
        starts.push_back(Start{now_, t.op, t.cls, t.pos, t.bytes, t.flags, t.parts.size()});
        for (IoRequest* r: t.parts) {
            if (auto* p = static_cast<Probe*>(r->context)) {
                p->started = now_;
            }
        }
        uint64_t service = (t.op == IoOp::READ ? 100'000 : t.op == IoOp::WRITE ? 200'000 : 1'000'000) + t.bytes / 2;
        service = service / 2 + rng_() % service;     // [0.5, 1.5) of it
        max_service = std::max(max_service, service);
        flights_.push_back(Flight{now_ + service, &t});
        in_flight_++;
        writes_in_flight_ += t.op != IoOp::READ;
        max_in_flight = std::max(max_in_flight, in_flight_);
        max_writes_in_flight = std::max(max_writes_in_flight, writes_in_flight_);
    }

    bool waiter_reaps() const noexcept override { return true; }

    bool reap(bool wait) override
    {
        if (flights_.empty()) {
            return false;
        }
        auto it = std::min_element(flights_.begin(), flights_.end(), [](const Flight& a, const Flight& b) { return a.at < b.at; });
        if (!wait && it->at > now_) {
            return true;
        }
        now_ = std::max(now_, it->at);
        IoTransfer* t = it->transfer;
        flights_.erase(it);
        in_flight_--;
        writes_in_flight_ -= t->op != IoOp::READ;

        uint64_t at = t->pos;
        for (IoRequest* r: t->parts) {
            if (t->op == IoOp::READ) {
                REQUIRE(ram_.read(at, r->buffer));
            }
            else if (t->op == IoOp::WRITE) {
                REQUIRE(ram_.write(at, r->buffer));
            }
            at += r->buffer.size();
            if (auto* p = static_cast<Probe*>(r->context)) {
                p->finished = now_;
            }
        }
        t->complete({});
        return true;
    }

    void advance(uint64_t ns) noexcept { now_ += ns; }
    std::span<const uint8_t> bytes() const noexcept { return ram_.bytes(); }

    std::vector<Start> starts;
    size_t max_in_flight{};
    size_t max_writes_in_flight{};
    uint64_t max_service{};

private:
    struct Flight {
        uint64_t at;
        IoTransfer* transfer;
    };

    RamDevice ram_;
    DeviceLimits limits_;
    std::mt19937_64 rng_;
    uint64_t now_{1'000'000};
    std::vector<Flight> flights_;
    size_t in_flight_{};
    size_t writes_in_flight_{};
};

// Random plugs against a model of the device's bytes (R1, R2, R4's
// completions): stretches of non-overlapping requests separated by flushes;
// a read overlaps no write of its plug (reads are not ordered) and sees the
// bytes as of the plug's start.
template <typename BytesFn>
void check_model(IoQueue& queue, BytesFn&& device_bytes, size_t blocks, uint64_t seed, int rounds)
{
    std::vector<uint8_t> model(blocks, 0);      // the first byte of every block (each block is uniform)
    std::mt19937_64 rng(seed);

    for (int round = 0; round < rounds; round++) {
        std::vector<std::unique_ptr<Probe>> probes;
        std::vector<uint8_t> next = model;
        std::vector<uint8_t> taken(blocks, 0), written(blocks, 0), read(blocks, 0);
        std::vector<std::pair<Probe*, std::vector<uint8_t>>> reads;
        auto any = [&](const std::vector<uint8_t>& v, size_t at, size_t len) {
            return std::any_of(v.begin() + at, v.begin() + at + len, [](uint8_t x) { return x != 0; });
        };
        size_t n = 1 + rng() % 24;
        for (size_t c = 0; c < n; c++) {
            if (rng() % 10 == 0) {
                probes.push_back(std::make_unique<Probe>(IoOp::FLUSH, 0, 0));
                std::fill(taken.begin(), taken.end(), 0);
                continue;
            }
            size_t at = rng() % blocks;
            size_t len = 1 + rng() % 3;
            if (at + len > blocks || any(taken, at, len)) {
                continue;
            }
            if (rng() % 2) {
                if (any(read, at, len)) {
                    continue;
                }
                uint8_t s = static_cast<uint8_t>(rng());
                probes.push_back(std::make_unique<Probe>(IoOp::WRITE, at * B, len * B, s));
                for (size_t k = 0; k < len; k++) {
                    next[at + k] = static_cast<uint8_t>(s + k);
                }
                std::fill(written.begin() + at, written.begin() + at + len, 1);
            }
            else {
                if (any(written, at, len)) {
                    continue;
                }
                probes.push_back(std::make_unique<Probe>(IoOp::READ, at * B, len * B));
                reads.push_back({probes.back().get(), std::vector<uint8_t>(model.begin() + at, model.begin() + at + len)});
                std::fill(read.begin() + at, read.begin() + at + len, 1);
            }
            std::fill(taken.begin() + at, taken.begin() + at + len, 1);
        }

        submit_all(queue, probes);
        model = next;

        for (auto& p: probes) {
            REQUIRE(p->completions == 1);
            REQUIRE(p->ok);
        }
        for (auto& [p, expected]: reads) {
            for (size_t k = 0; k < expected.size(); k++) {
                REQUIRE(p->buffer.data()[k * B] == expected[k]);
            }
        }
        auto bytes = device_bytes();
        for (size_t k = 0; k < blocks; k++) {
            REQUIRE(bytes[k * B] == model[k]);
        }
    }
    REQUIRE(queue.queued() == 0);
    REQUIRE(queue.in_flight() == 0);
}

class TempDir {
public:
    TempDir() {
        std::random_device rd;
        path_ = fs::temp_directory_path() / ("memoria-ioqueue-" + std::to_string(rd()) + "-" + std::to_string(::getpid()));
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

// L4 on a device: segments laid end to end, read back whole and in pieces.
void check_vectors(BlockDevice& dev)
{
    REQUIRE(dev.size() >= 8 * B);
    AlignedBuffer a(B), b(2 * B), c(B);
    std::memset(a.data(), 0xA1, a.size());
    std::memset(b.data(), 0xB2, b.size());
    std::memset(c.data(), 0xC3, c.size());
    std::vector<std::span<const uint8_t>> in{a.span(), b.span(), c.span()};
    REQUIRE(dev.writev(2 * B, in, true));

    AlignedBuffer whole(4 * B);
    REQUIRE(dev.read(2 * B, whole.span()));
    REQUIRE(whole.data()[0] == 0xA1);
    REQUIRE(whole.data()[B] == 0xB2);
    REQUIRE(whole.data()[3 * B - 1] == 0xB2);
    REQUIRE(whole.data()[3 * B] == 0xC3);

    AlignedBuffer x(3 * B), y(B);
    std::vector<std::span<uint8_t>> out{x.span(), y.span()};
    REQUIRE(dev.readv(2 * B, out));
    REQUIRE(std::memcmp(x.data(), whole.data(), 3 * B) == 0);
    REQUIRE(std::memcmp(y.data(), whole.data() + 3 * B, B) == 0);

    // L2 for vectors: past the end fails.
    REQUIRE_FALSE(dev.writev(dev.size() - B, in, false));
}

}

TEST_CASE("io queue: readv and writev lay segments end to end (L4)", "[ioqueue]")
{
    SECTION("ram") {
        RamDevice dev(8 * B);
        check_vectors(dev);
    }
    SECTION("file") {
        TempDir dir;
        auto dev = FileDevice::open(dir.path() / "dev", FileDeviceOptions{.create = true, .initial_size = 8 * B});
        REQUIRE(dev);
        check_vectors(**dev);
        // FUA is a write and a barrier unless asked for (O5 B1).
        REQUIRE_FALSE((*dev)->limits().native_fua);
    }
}

TEST_CASE("io queue: a plug merges adjacent requests within the limits (Q2)", "[ioqueue]")
{
    SECTION("contiguous writes, added in any order, are one transfer") {
        RecordingDevice dev(128 * B);
        IoQueue queue(dev);
        auto probes = contiguous_writes(64);
        std::shuffle(probes.begin(), probes.end(), std::mt19937(5));
        submit_all(queue, probes);
        REQUIRE(dev.count('w') == 1);
        REQUIRE(dev.calls[0].segments == 64);
        REQUIRE(dev.calls[0].bytes == 64 * B);
        for (auto& p: probes) {
            REQUIRE(p->completions == 1);
            REQUIRE(p->ok);
        }
        REQUIRE(queue.stats().merged == 63);
        for (size_t c = 0; c < 64; c++) {
            REQUIRE(dev.bytes()[c * B] == static_cast<uint8_t>(c + 1));
        }
    }
    SECTION("max_bytes splits a run") {
        RecordingDevice dev(128 * B, DeviceLimits{.max_bytes = 16 * B, .max_segments = 256});
        IoQueue queue(dev);
        auto probes = contiguous_writes(64);
        submit_all(queue, probes);
        REQUIRE(dev.count('w') == 4);
        for (const auto& call: dev.calls) {
            REQUIRE(call.bytes == 16 * B);
        }
    }
    SECTION("max_segments splits a run") {
        RecordingDevice dev(128 * B, DeviceLimits{.max_bytes = 1 << 30, .max_segments = 8});
        IoQueue queue(dev);
        auto probes = contiguous_writes(64);
        submit_all(queue, probes);
        REQUIRE(dev.count('w') == 8);
    }
    SECTION("a gap, and reads next to writes, are not merged") {
        RecordingDevice dev(128 * B);
        IoQueue queue(dev);
        std::vector<std::unique_ptr<Probe>> probes;
        probes.push_back(std::make_unique<Probe>(IoOp::WRITE, 0, B, 1));
        probes.push_back(std::make_unique<Probe>(IoOp::WRITE, B, B, 2));
        probes.push_back(std::make_unique<Probe>(IoOp::WRITE, 3 * B, 2 * B, 3));
        probes.push_back(std::make_unique<Probe>(IoOp::READ, 5 * B, B));
        probes.push_back(std::make_unique<Probe>(IoOp::READ, 6 * B, B));
        submit_all(queue, probes);
        REQUIRE(dev.count('w') == 2);
        REQUIRE(dev.count('r') == 1);
        REQUIRE(dev.calls.size() == 3);
    }
}

TEST_CASE("io queue: flushes and PREFLUSH requests order a plug (R2)", "[ioqueue]")
{
    RecordingDevice dev(64 * B);
    IoQueue queue(dev);
    Probe w1(IoOp::WRITE, 0, B, 1), w2(IoOp::WRITE, B, B, 2), f(IoOp::FLUSH, 0, 0);
    Probe w3(IoOp::WRITE, 2 * B, B, 3), w4(IoOp::WRITE, 3 * B, B, 4, IO_PREFLUSH), w5(IoOp::WRITE, 4 * B, B, 5);

    {
        IoQueue::Plug plug(queue);
        for (Probe* p: {&w5, &w1, &w2, &f, &w3, &w4}) {
            plug.add(p->request);
        }
    }   // submitted by the plug's destructor

    // Before the flush: [w1 w2] merged and [w5] (not adjacent); the barrier;
    // [w3]; the barrier of w4's PREFLUSH, then w4.
    std::vector<char> ops;
    for (const auto& c: dev.calls) {
        ops.push_back(c.op);
    }
    REQUIRE(ops == std::vector<char>{'w', 'w', 'b', 'w', 'b', 'w'});
    REQUIRE(dev.calls[0].pos == 0);
    REQUIRE(dev.calls[0].segments == 2);
    REQUIRE(dev.calls[1].pos == 4 * B);
    REQUIRE(dev.calls[3].pos == 2 * B);
    REQUIRE(dev.calls[5].pos == 3 * B);
    for (Probe* p: {&w1, &w2, &f, &w3, &w4, &w5}) {
        REQUIRE(p->completions == 1);
        REQUIRE(p->ok);
    }
}

// R5: a DISCARD is ordered as a write, never merged (with writes or other
// discards), and reaches the device as one call; the synchronous helper too.
TEST_CASE("io queue: discards are ordered as writes and not merged (R5)", "[ioqueue][discard]")
{
    RecordingDevice dev(64 * B);
    IoQueue queue(dev);
    Probe w1(IoOp::WRITE, 0, B, 1), d1(IoOp::DISCARD, B, B), d2(IoOp::DISCARD, 2 * B, 2 * B);
    Probe w2(IoOp::WRITE, 4 * B, B, 2), f(IoOp::FLUSH, 0, 0), d3(IoOp::DISCARD, 0, B);
    {
        IoQueue::Plug plug(queue);
        for (Probe* p: {&d2, &w2, &w1, &d1, &f, &d3}) {
            plug.add(p->request);
        }
    }
    std::vector<char> ops;
    for (const auto& c: dev.calls) {
        ops.push_back(c.op);
    }
    REQUIRE(ops == std::vector<char>{'w', 'd', 'd', 'w', 'b', 'd'});
    REQUIRE(dev.calls[1].pos == B);
    REQUIRE(dev.calls[1].bytes == B);
    REQUIRE(dev.calls[2].pos == 2 * B);
    REQUIRE(dev.calls[2].bytes == 2 * B);
    REQUIRE(dev.calls[5].pos == 0);
    for (Probe* p: {&w1, &d1, &d2, &w2, &f, &d3}) {
        REQUIRE(p->completions == 1);
        REQUIRE(p->ok);
    }
    REQUIRE(queue.stats().discards == 3);
    REQUIRE(queue.stats().bytes_discarded == 4 * B);

    REQUIRE(queue.discard(8 * B, 4 * B));
    REQUIRE(dev.calls.back().op == 'd');
    AlignedBuffer got(B);
    REQUIRE(queue.read(8 * B, got.span()));
    REQUIRE(got.data()[0] == DISCARDED_BYTE);
}

TEST_CASE("io queue: FLUSH, PREFLUSH and FUA make writes durable (R3)", "[ioqueue]")
{
    std::vector<uint8_t> image(16 * B, 0);

    SECTION("emulated FUA: a barrier after the write") {
        CrashDevice dev(image, 0);
        IoQueue queue(dev);
        AlignedBuffer a(B), b(B), c(B);
        std::memset(a.data(), 0xAA, B);
        std::memset(b.data(), 0xBB, B);
        std::memset(c.data(), 0xCC, B);
        REQUIRE(queue.write(0, a.span(), IoClass::CHECKPOINT));
        REQUIRE(queue.write(B, b.span(), IoClass::CHECKPOINT, IO_FUA));
        REQUIRE(queue.write(2 * B, c.span(), IoClass::CHECKPOINT));

        auto lost = dev.survivor(CrashDevice::Mode::lose);
        REQUIRE(lost[0] == 0xAA);          // before the FUA write's barrier
        REQUIRE(lost[B] == 0xBB);          // FUA
        REQUIRE(lost[2 * B] == 0);         // after it, not flushed
        REQUIRE(queue.stats().barriers == 1);
    }
    SECTION("a FLUSH covers the writes added before it to the plug") {
        CrashDevice dev(image, 0);
        IoQueue queue(dev);
        Probe w1(IoOp::WRITE, 0, B, 7), w2(IoOp::WRITE, B, B, 8), f(IoOp::FLUSH, 0, 0), w3(IoOp::WRITE, 2 * B, B, 9);
        {
            IoQueue::Plug plug(queue);
            for (Probe* p: {&w1, &w2, &f, &w3}) {
                plug.add(p->request);
            }
            plug.submit();
        }
        auto lost = dev.survivor(CrashDevice::Mode::lose);
        REQUIRE(lost[0] == 7);
        REQUIRE(lost[B] == 8);
        REQUIRE(lost[2 * B] == 0);
    }
    SECTION("a PREFLUSH write: the writes before it are durable, it is not") {
        CrashDevice dev(image, 0);
        IoQueue queue(dev);
        Probe w1(IoOp::WRITE, 0, B, 3), w2(IoOp::WRITE, B, B, 4, IO_PREFLUSH);
        {
            IoQueue::Plug plug(queue);
            plug.add(w1.request);
            plug.add(w2.request);
        }
        auto lost = dev.survivor(CrashDevice::Mode::lose);
        REQUIRE(lost[0] == 3);
        REQUIRE(lost[B] == 0);
        REQUIRE(w2.completions == 1);
    }
    SECTION("native FUA: one writev, no barrier") {
        RecordingDevice dev(16 * B, DeviceLimits{.native_fua = true});
        IoQueue queue(dev);
        AlignedBuffer a(B);
        REQUIRE(queue.write(0, a.span(), IoClass::CHECKPOINT, IO_FUA));
        REQUIRE(dev.calls.size() == 1);
        REQUIRE(dev.calls[0].op == 'w');
        REQUIRE(dev.calls[0].fua);
        REQUIRE(queue.stats().fua_writes == 1);
    }
}

TEST_CASE("io queue: every part of a failed merged transfer fails (R1, R4)", "[ioqueue]")
{
    RecordingDevice dev(64 * B);
    dev.fail_writes(2 * B, 3 * B);
    IoQueue queue(dev);
    auto failing = contiguous_writes(4);           // [0, 4B): one transfer that touches the range
    auto passing = contiguous_writes(4, 8 * B);    // [8B, 12B)
    std::vector<std::unique_ptr<Probe>> all;
    for (auto& p: failing) {
        all.push_back(std::move(p));
    }
    for (auto& p: passing) {
        all.push_back(std::move(p));
    }
    submit_all(queue, all);

    REQUIRE(dev.count('w') == 2);
    for (size_t c = 0; c < 8; c++) {
        REQUIRE(all[c]->completions == 1);
        REQUIRE(all[c]->ok == (c >= 4));
        if (c < 4) {
            REQUIRE(all[c]->code == ErrorCode::IO);
        }
    }
}

TEST_CASE("io queue: random plugs agree with a model (R1, R2)", "[ioqueue]")
{
    constexpr size_t BLOCKS = 96;
    SECTION("synchronous driver") {
        RecordingDevice dev(BLOCKS * B, DeviceLimits{.max_bytes = 8 * B, .max_segments = 5});
        IoQueue queue(dev);
        check_model(queue, [&] { return dev.bytes(); }, BLOCKS, 11, 300);
        for (const auto& call: dev.calls) {
            REQUIRE(call.bytes <= 8 * B);
            REQUIRE(call.segments <= 5);
        }
    }
    SECTION("simulated driver: completions reorder") {
        SimDriver drv(BLOCKS * B, DeviceLimits{.max_bytes = 8 * B, .max_segments = 5, .depth = 6}, 3);
        IoQueue queue(drv);
        check_model(queue, [&] { return drv.bytes(); }, BLOCKS, 12, 300);
        REQUIRE(drv.max_in_flight > 1);
        for (const auto& st: drv.starts) {
            REQUIRE(st.bytes <= 8 * B);
            REQUIRE(st.parts <= 5);
        }
    }
}

TEST_CASE("io queue: reads overtake queued writes, checkpoints overtake write-backs (S1)", "[ioqueue]")
{
    SimDriver drv(256 * B, DeviceLimits{.depth = 1}, 1);
    IoQueue queue(drv);
    std::vector<std::unique_ptr<Probe>> wb;
    for (size_t c = 0; c < 5; c++) {
        wb.push_back(std::make_unique<Probe>(IoOp::WRITE, 2 * c * B, B, 1, IO_NONE, IoClass::WRITEBACK));
        queue.submit(wb.back()->request);
    }
    REQUIRE(drv.starts.size() == 1);            // the first in flight, four queued

    Probe cp(IoOp::WRITE, 100 * B, B, 2, IO_NONE, IoClass::CHECKPOINT);
    Probe rd(IoOp::READ, 200 * B, B);
    queue.submit(cp.request);
    queue.submit(rd.request);

    queue.poll(true);
    REQUIRE(drv.starts.size() == 2);
    REQUIRE(drv.starts[1].op == IoOp::READ);
    queue.poll(true);
    REQUIRE(drv.starts[2].cls == IoClass::CHECKPOINT);
    for (auto& p: wb) {
        queue.wait(p->request);
    }
    queue.wait(cp.request);
    queue.wait(rd.request);
    REQUIRE(drv.starts.size() == 7);
}

namespace {

// Reads kept queued for 20 ms of the simulator's clock, three write-backs
// submitted at the start; returns the write-backs.
std::vector<std::unique_ptr<Probe>> writes_under_reads(SimDriver& drv, IoQueue& queue)
{
    std::deque<std::unique_ptr<Probe>> reads;
    auto keep_reads_queued = [&] {
        while (queue.queued() < 8) {
            reads.push_back(std::make_unique<Probe>(IoOp::READ, (reads.size() % 900) * B, B));
            queue.submit(reads.back()->request);
        }
    };
    keep_reads_queued();

    std::vector<std::unique_ptr<Probe>> writes;
    for (size_t c = 0; c < 3; c++) {
        writes.push_back(std::make_unique<Probe>(IoOp::WRITE, (1000 + 2 * c) * B, B, 9, IO_NONE, IoClass::WRITEBACK));
        writes.back()->submitted = drv.now_ns();
        queue.submit(writes.back()->request);
    }

    const uint64_t until = drv.now_ns() + 20'000'000;
    while (drv.now_ns() < until) {
        keep_reads_queued();
        queue.poll(true);
    }
    std::vector<uint64_t> started;
    for (auto& w: writes) {
        started.push_back(w->started);
    }
    while (queue.in_flight() || queue.queued()) {
        queue.poll(true);
    }
    for (size_t c = 0; c < writes.size(); c++) {
        writes[c]->started = started[c];        // as of the 20 ms
    }
    return writes;
}

}

TEST_CASE("io queue: a write dispatches within its deadline under a stream of reads (S2)", "[ioqueue]")
{
    SECTION("with a deadline of 1 ms") {
        IoSchedulerParams params;
        params.expire_ns[static_cast<size_t>(IoClass::WRITEBACK)] = 1'000'000;
        SimDriver drv(1024 * B, DeviceLimits{.depth = 4}, 7);
        IoQueue queue(drv, params);
        REQUIRE(queue.read_reserve() == 1);
        for (auto& w: writes_under_reads(drv, queue)) {
            INFO("submitted " << w->submitted << ", started " << w->started);
            REQUIRE(w->started != UINT64_MAX);
            REQUIRE(w->started - w->submitted <= 1'000'000 + drv.max_service);
        }
        REQUIRE(queue.stats().expired >= 3);
    }
    SECTION("the control: a deadline past the run, the writes starve") {
        IoSchedulerParams params;
        params.expire_ns[static_cast<size_t>(IoClass::WRITEBACK)] = 1'000'000'000;
        SimDriver drv(1024 * B, DeviceLimits{.depth = 4}, 7);
        IoQueue queue(drv, params);
        for (auto& w: writes_under_reads(drv, queue)) {
            REQUIRE(w->started == UINT64_MAX);
        }
    }
}

TEST_CASE("io queue: tags, epochs and completions on random submissions (S3, S5, R1)", "[ioqueue]")
{
    for (uint64_t seed: {1, 2, 3, 4}) {
        SimDriver drv(512 * B, DeviceLimits{.max_bytes = 16 * B, .depth = 4}, seed);
        IoQueue queue(drv);
        std::mt19937_64 rng(seed * 101);
        std::vector<std::unique_ptr<Probe>> probes;

        for (int step = 0; step < 3000; step++) {
            uint64_t k = rng() % 20;
            if (k < 12) {
                IoClass cls = static_cast<IoClass>(rng() % 3);
                IoOp op = cls == IoClass::SYNC_READ ? IoOp::READ : IoOp::WRITE;
                uint8_t flags = op == IoOp::WRITE && rng() % 15 == 0 ? (rng() % 2 ? IO_PREFLUSH : IO_FUA) : IO_NONE;
                probes.push_back(std::make_unique<Probe>(op, (rng() % 500) * B, (1 + rng() % 2) * B, 0, flags, cls));
            }
            else if (k == 12) {
                probes.push_back(std::make_unique<Probe>(IoOp::FLUSH, 0, 0));
            }
            else {
                queue.poll(k < 17);
                continue;
            }
            queue.submit(probes.back()->request);
        }
        while (queue.in_flight() || queue.queued()) {
            queue.poll(true);
        }

        REQUIRE(drv.max_in_flight <= 4);
        REQUIRE(drv.max_writes_in_flight <= 4 - queue.read_reserve());
        for (size_t i = 0; i < probes.size(); i++) {
            REQUIRE(probes[i]->completions == 1);
            const IoRequest& o = probes[i]->request;
            const bool ordering = o.op == IoOp::FLUSH || (o.flags & IO_PREFLUSH);
            if (!ordering) {
                continue;
            }
            for (size_t j = 0; j < probes.size(); j++) {
                const IoRequest& w = probes[j]->request;
                if (j == i || w.op == IoOp::READ) {
                    continue;
                }
                if (j < i) {
                    REQUIRE(probes[j]->finished <= probes[i]->started);
                }
                else {
                    REQUIRE(probes[j]->started >= probes[i]->finished);
                }
            }
        }
    }
}

TEST_CASE("io queue: readahead is refused when the queue is full of it (S4)", "[ioqueue]")
{
    IoSchedulerParams params;
    params.readahead_max_queued = 4;
    SimDriver drv(64 * B, DeviceLimits{.depth = 1}, 5);
    IoQueue queue(drv, params);

    std::vector<std::unique_ptr<Probe>> ra;
    for (size_t c = 0; c < 6; c++) {
        ra.push_back(std::make_unique<Probe>(IoOp::READ, 2 * c * B, B, 0, IO_NONE, IoClass::READAHEAD));
        queue.submit(ra.back()->request);
    }
    // One in flight, four queued, the sixth refused.
    REQUIRE(ra[5]->completions == 1);
    REQUIRE_FALSE(ra[5]->ok);
    REQUIRE(ra[5]->code == ErrorCode::REFUSED);
    REQUIRE(queue.stats().refused == 1);
    for (size_t c = 0; c < 5; c++) {
        queue.wait(ra[c]->request);
        REQUIRE(ra[c]->ok);
    }

    Probe again(IoOp::READ, 40 * B, B, 0, IO_NONE, IoClass::READAHEAD);
    queue.submit(again.request);
    queue.wait(again.request);
    REQUIRE(again.ok);
    REQUIRE(queue.stats().refused == 1);
}

TEST_CASE("io queue: overlapping requests in one plug terminate with a message (R2)", "[ioqueue]")
{
    int fds[2];
    REQUIRE(::pipe(fds) == 0);
    pid_t pid = ::fork();
    REQUIRE(pid >= 0);
    if (pid == 0) {
        ::dup2(fds[1], 1);
        ::dup2(fds[1], 2);
        ::close(fds[0]);
        RamDevice dev(16 * B);
        IoQueue queue(dev);
        Probe a(IoOp::WRITE, 0, 2 * B, 1), b(IoOp::WRITE, B, B, 2);
        IoQueue::Plug plug(queue);
        plug.add(a.request);
        plug.add(b.request);
        plug.submit();
        std::_Exit(0);
    }
    ::close(fds[1]);
    std::string out;
    char buf[512];
    ssize_t n;
    while ((n = ::read(fds[0], buf, sizeof(buf))) > 0) {
        out.append(buf, static_cast<size_t>(n));
    }
    ::close(fds[0]);
    int status = 0;
    REQUIRE(::waitpid(pid, &status, 0) == pid);
    REQUIRE_FALSE((WIFEXITED(status) && WEXITSTATUS(status) == 0));
    INFO(out);
    REQUIRE(out.find("of one plug overlap") != std::string::npos);
}

TEST_CASE("io queue: the cache's flush and write-backs are plugged and merged", "[ioqueue][cache]")
{
    RamDevice dev(256 * B);

    SECTION("flush") {
        BlockCache cache(dev, 1 << 30);
        std::vector<CachePin> pins;
        for (size_t c = 0; c < 32; c++) {
            auto pin = cache.create(c * B, B);
            REQUIRE(pin);
            std::memset(pin->data(), static_cast<int>(c + 1), B);
            pins.push_back(std::move(*pin));
        }
        REQUIRE(cache.flush());
        REQUIRE(cache.queue().stats().writes == 1);
        REQUIRE(cache.queue().stats().requests == 32);
        REQUIRE(cache.dirty_count() == 0);
        for (size_t c = 0; c < 32; c++) {
            REQUIRE(dev.bytes()[c * B] == c + 1);
        }
    }
    SECTION("eviction") {
        BlockCache cache(dev, 1 << 30);
        for (size_t c = 0; c < 32; c++) {
            auto pin = cache.create(64 * B + c * B, B);
            REQUIRE(pin);
            std::memset(pin->data(), static_cast<int>(c + 101), B);
        }
        cache.set_bound(0);
        REQUIRE(cache.shrink());
        REQUIRE(cache.resident_bytes() == 0);
        REQUIRE(cache.stats().write_backs == 32);
        REQUIRE(cache.queue().stats().writes == 1);
        for (size_t c = 0; c < 32; c++) {
            REQUIRE(dev.bytes()[64 * B + c * B] == c + 101);
        }
    }
}

// S1, IQ7: the read reserve holds under a backlog of expired writes: a read
// dispatches on a reserved tag (it waited for every write with an earlier
// deadline: the writes took the tags reads freed, reads were held for them).
TEST_CASE("io queue: a read under a backlog of expired writes", "[ioqueue]")
{
    SimDriver drv(1024 * B, DeviceLimits{.depth = 4}, 3);
    IoQueue queue(drv, IoSchedulerParams{.read_reserve = 1});
    std::vector<std::unique_ptr<Probe>> writes;
    for (size_t c = 0; c < 200; c++) {
        writes.push_back(std::make_unique<Probe>(IoOp::WRITE, 2 * c * B, B, 1, IO_NONE, IoClass::CHECKPOINT));
        queue.submit(writes.back()->request);
    }
    drv.advance(600'000'000);
    queue.poll(false);
    const size_t before = drv.starts.size();
    Probe rd(IoOp::READ, 900 * B, B);
    queue.submit(rd.request);
    // The read starts before more than the write tags' worth of writes.
    size_t writes_before_read = 0;
    while (rd.started == UINT64_MAX) {
        queue.poll(true);
        writes_before_read = drv.starts.size() - before;
    }
    INFO("writes started before the read: " << writes_before_read);
    CHECK(writes_before_read <= 3);
    for (auto& w: writes) {
        queue.wait(w->request);
    }
    queue.wait(rd.request);
}
