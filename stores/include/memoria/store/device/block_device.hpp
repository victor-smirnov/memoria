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

// A block device (docs/swmr-aio-design.md, A2): bytes in and out at aligned
// positions, and a barrier that orders them. The store's cache is above it;
// nothing above it holds an address into the device.
//
// Minimal complete definition: alignment, size, read, write, barrier, grow.
// Laws (tests/unit/block_device_test.cpp checks them on every device):
//
//   L1 read after write: read(p, n) returns the bytes of the last write(p, n')
//      covering them; bytes never written since grow() are zero.
//   L2 bounds: read and write of [p, p + n) with p + n > size() fail
//      (INVALID_ARGUMENT); size() changes only by grow(), which never shrinks
//      and keeps the bytes below the old size.
//   L3 durability: a write followed by a completed barrier() survives a crash.
//      A write not so followed may survive whole, torn at a 512-byte sector,
//      or not at all (CrashDevice gives both crashes: kill and lose).
//   L4 vectors: readv(p, segs) and writev(p, segs) are read and write of the
//      segments laid end to end from p; a writev with `fua` that completes is
//      durable (L3) by itself. Derived: the defaults do them one segment at a
//      time, and FUA as write then barrier().
//
// The block I/O stack (docs/io-stack-design.md) drives a device through its
// limits(): what one readv/writev may carry, and whether FUA is native.
//
// Preconditions (programming errors, they terminate): p, n and the buffer's
// address are multiples of alignment().

#pragma once

#include <memoria/core/error.hpp>

#include <cstdint>
#include <filesystem>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace memoria::store {

// What one readv()/writev() of a device may carry.
struct DeviceLimits {
    size_t max_bytes{1 << 20};
    size_t max_segments{256};
    // A writev() with `fua` costs no more than the write (the device flushes
    // only what it writes); otherwise the stack emulates FUA with a barrier.
    bool native_fua{false};
    // Transfers in flight at most (the queue's tags). For a synchronous
    // device: the threads that may run transfers at once.
    size_t depth{32};
    // discard() reaches the device (docs/raw-device-design.md, R3);
    // otherwise it does nothing.
    bool discard{false};
};

class BlockDevice {
public:
    virtual ~BlockDevice() noexcept = default;

    // Positions, sizes and buffers are its multiples.
    virtual size_t alignment() const noexcept = 0;
    virtual uint64_t size() const noexcept = 0;

    virtual Expected<void> read(uint64_t pos, std::span<uint8_t> out) = 0;
    virtual Expected<void> write(uint64_t pos, std::span<const uint8_t> in) = 0;
    virtual Expected<void> barrier() = 0;
    virtual Expected<void> grow(uint64_t new_size) = 0;
    // A read-only device of a file another opening grows (a read context's,
    // docs/msqld-parallelism-design.md P3.1): reads reach `new_size` now.
    // Nothing is written; a device that is not read-only ignores it.
    virtual void follow_size(uint64_t new_size) noexcept { (void)new_size; }
    // The size grow() can reach at most: a partition's capacity, a caller's
    // region; no bound otherwise (a file system may still run out).
    virtual uint64_t max_size() const noexcept { return ~uint64_t{0}; }

    // L5. A hint (docs/raw-device-design.md, R3, D3): [pos, pos + length)
    // holds nothing the caller will read before writing it again. After it a
    // read of the range returns unspecified bytes until the range is written.
    // A device that can't tell its medium does nothing; a failure to tell is
    // not an error. Ordered like a write (the IoQueue's R2).
    virtual Expected<void> discard(uint64_t pos, uint64_t length);

    // A short name for messages: "ram", "file:<path>", "partition:<path>".
    virtual std::string describe() const = 0;

    virtual DeviceLimits limits() const noexcept { return {}; }

    // L4. Segments are aligned as read() and write() buffers.
    virtual Expected<void> readv(uint64_t pos, std::span<const std::span<uint8_t>> segments);
    virtual Expected<void> writev(uint64_t pos, std::span<const std::span<const uint8_t>> segments, bool fua);
};

using BlockDevicePtr = std::unique_ptr<BlockDevice>;

constexpr size_t DEVICE_ALIGNMENT = 4096;

// An aligned byte buffer for a device's reads and writes.
class AlignedBuffer {
public:
    AlignedBuffer() = default;
    explicit AlignedBuffer(size_t size, size_t alignment = DEVICE_ALIGNMENT);
    // Not zeroed: for a buffer a read fills at once (the cache's loads).
    struct Uninitialized {};
    AlignedBuffer(size_t size, Uninitialized, size_t alignment = DEVICE_ALIGNMENT);
    // Not zeroed, and no panic: OUT_OF_SPACE when the memory can't take it
    // (a device's growth, FG5).
    static Expected<AlignedBuffer> try_allocate(size_t size, size_t alignment = DEVICE_ALIGNMENT);
    AlignedBuffer(AlignedBuffer&& other) noexcept;
    AlignedBuffer& operator=(AlignedBuffer&& other) noexcept;
    AlignedBuffer(const AlignedBuffer&) = delete("an aligned buffer is moved, not copied");
    AlignedBuffer& operator=(const AlignedBuffer&) = delete("an aligned buffer is moved, not copied");
    ~AlignedBuffer() noexcept;

    uint8_t* data() noexcept { return data_; }
    const uint8_t* data() const noexcept { return data_; }
    size_t size() const noexcept { return size_; }
    std::span<uint8_t> span() noexcept { return {data_, size_}; }
    std::span<const uint8_t> span() const noexcept { return {data_, size_}; }

private:
    uint8_t* data_{};
    size_t size_{};
};

// What a test device reads from a discarded range: not zeros, which a drive
// may return and a reader could take for an empty block.
constexpr uint8_t DISCARDED_BYTE = 0xDB;

// A device in memory: its own bytes, or a caller's region (which cannot grow
// past its length). barrier() does nothing.
class RamDevice final: public BlockDevice {
public:
    explicit RamDevice(uint64_t size);
    // The caller's region, kept by the caller for the device's life: the
    // device is its first `size` bytes (all of them by default) and grows up
    // to its length. Its address need not be aligned.
    explicit RamDevice(std::span<uint8_t> region);
    RamDevice(std::span<uint8_t> region, uint64_t size);

    size_t alignment() const noexcept override { return DEVICE_ALIGNMENT; }
    uint64_t size() const noexcept override { return size_; }
    Expected<void> read(uint64_t pos, std::span<uint8_t> out) override;
    Expected<void> write(uint64_t pos, std::span<const uint8_t> in) override;
    Expected<void> barrier() override { return {}; }
    Expected<void> grow(uint64_t new_size) override;
    uint64_t max_size() const noexcept override { return borrowed_ ? region_.size() : ~uint64_t{0}; }
    // Fills the range with DISCARDED_BYTE: a read of a discarded block shows.
    Expected<void> discard(uint64_t pos, uint64_t length) override;
    std::string describe() const override { return "ram"; }
    DeviceLimits limits() const noexcept override { return DeviceLimits{.discard = true}; }

    // The bytes (tests: crash images, comparisons).
    std::span<const uint8_t> bytes() const noexcept { return {region_.data(), size_}; }

private:
    AlignedBuffer own_;
    std::span<uint8_t> region_;
    uint64_t size_{};
    bool borrowed_{};
};

struct FileDeviceOptions {
    bool create{};          // made (or truncated) with `initial_size` zero bytes
    bool read_only{};
    uint64_t initial_size{};
    // O_DIRECT when the file system takes it (the store's cache is then the
    // only one); buffered otherwise, and when false.
    bool direct{true};
    // FUA as the device's own (RWF_DSYNC) instead of a write followed by
    // fdatasync. Off by default: a FUA write costs a drive with a volatile
    // cache about two flushes (docs/oltp-store-design.md, O5 B1; on a raw
    // partition of the 970 Pro 2.7 ms against 1.2, docs/raw-device-design.md
    // R2). The environment variable MEMORIA_DEVICE_FUA=native turns it on.
    bool native_fua{false};
    // A partition: `create` over one that holds a file system's signature is
    // refused unless this is set.
    bool overwrite{false};
    // No barriers (SWMRParams::no_sync): barrier() does nothing, FUA is a
    // plain write, a new file's directory is not synced. A file only.
    bool no_sync{false};
};

// A file through pread, pwrite, fdatasync (the barrier) and fallocate (grow);
// synchronous, on the calling thread. A new file's directory is synced, so
// the file itself survives a crash after the first barrier.
//
// A block device (a raw partition, docs/raw-device-design.md, R1) the same
// way, with these differences: its size is the store's extent, not the
// partition's: `create` gives it `initial_size` (0: the whole partition),
// grow() extends it within the partition's capacity() (past it:
// OUT_OF_SPACE), an open gives the whole partition (the store's header says
// how much of it is the store's); a writer opens it O_EXCL
// (no mounted partition, no second writer); `create` discards the whole
// partition instead of truncating, and refuses a file system's signature
// (FileDeviceOptions::overwrite). discard() is BLKDISCARD on a partition and
// FALLOC_FL_PUNCH_HOLE in a file.
class FileDevice final: public BlockDevice {
public:
    static Expected<std::unique_ptr<FileDevice>> open(const std::filesystem::path& path, const FileDeviceOptions& options);
    ~FileDevice() noexcept override;

    size_t alignment() const noexcept override { return DEVICE_ALIGNMENT; }
    uint64_t size() const noexcept override { return size_; }
    Expected<void> read(uint64_t pos, std::span<uint8_t> out) override;
    Expected<void> write(uint64_t pos, std::span<const uint8_t> in) override;
    Expected<void> barrier() override;
    Expected<void> grow(uint64_t new_size) override;
    void follow_size(uint64_t new_size) noexcept override {
        if (read_only_ && new_size > size_ && (!block_ || new_size <= capacity_)) {
            size_ = new_size;
        }
    }
    Expected<void> discard(uint64_t pos, uint64_t length) override;
    std::string describe() const override { return (block_ ? "partition:" : "file:") + path_.string(); }

    // preadv/pwritev2 of up to IOV_MAX segments; FUA is RWF_DSYNC when
    // native, a write and a barrier otherwise (FileDeviceOptions::native_fua).
    DeviceLimits limits() const noexcept override;
    Expected<void> readv(uint64_t pos, std::span<const std::span<uint8_t>> segments) override;
    Expected<void> writev(uint64_t pos, std::span<const std::span<const uint8_t>> segments, bool fua) override;

    // Whether the file is open with O_DIRECT.
    bool direct() const noexcept { return direct_; }

    // Whether it is a block device (a partition), not a file.
    bool is_block_device() const noexcept { return block_; }

    // How far size() may grow: a partition's size; unbounded for a file.
    uint64_t capacity() const noexcept { return block_ ? capacity_ : ~uint64_t{0}; }
    uint64_t max_size() const noexcept override { return capacity(); }

    // For a driver that does the I/O itself (RingDriver).
    int fd() const noexcept { return fd_; }

    // discard()'s checks, for a driver that discards itself: whether there
    // is anything to do (not on a read-only device), or the error.
    Expected<bool> check_discard(uint64_t pos, uint64_t length) const;

    // read()'s and write()'s checks of one segment of a transfer at pos, for
    // a driver that transfers itself: a misaligned one panics (L7); past
    // the size, or a write to a read-only device, is the error (L2, L8).
    Expected<void> check_transfer(uint64_t pos, std::span<const uint8_t> segment, bool write) const;

private:
    FileDevice(std::filesystem::path path, int fd, uint64_t size, bool direct, bool read_only) noexcept;
    static Expected<std::unique_ptr<FileDevice>> open_partition(const std::filesystem::path& path,
                                                                const FileDeviceOptions& options);

    std::filesystem::path path_;
    int fd_{-1};
    uint64_t size_{};
    uint64_t capacity_{};
    bool direct_{};
    bool read_only_{};
    bool native_fua_{};
    bool block_{};
    bool no_sync_{};
};

// Whether `path` names a block device (a partition): the stores take one
// where they take a file (docs/raw-device-design.md, R1).
bool is_block_device_path(const std::filesystem::path& path) noexcept;

// A device for crash tests (docs/swmr-aio-design.md, A10): over a starting
// image, it counts its writes and barriers and fails the one numbered
// `crash_at` (1-based) and every operation after it. Reads see every write
// before the crash. survivor() is what a crash at that point leaves:
//
//   kill: every write before the crashing one, and the crashing write torn
//         (its first half, in whole 512-byte sectors);
//   lose: only the writes followed by a completed barrier.
//
// A discard is an operation too: it reads as DISCARDED_BYTE until written,
// and a survivor has every discard done before the crash, in either mode
// (a drive may act on one at any time), in its order among the writes.
//
// crash_at 0: no crash; operations() then tells how many a run took.
class CrashDevice final: public BlockDevice {
public:
    enum class Mode { kill, lose };

    CrashDevice(std::span<const uint8_t> image, uint64_t crash_at);

    size_t alignment() const noexcept override { return DEVICE_ALIGNMENT; }
    uint64_t size() const noexcept override { return now_.size(); }
    Expected<void> read(uint64_t pos, std::span<uint8_t> out) override;
    Expected<void> write(uint64_t pos, std::span<const uint8_t> in) override;
    Expected<void> barrier() override;
    Expected<void> grow(uint64_t new_size) override;
    Expected<void> discard(uint64_t pos, uint64_t length) override;
    std::string describe() const override { return "crash"; }
    DeviceLimits limits() const noexcept override { return DeviceLimits{.discard = true}; }

    bool crashed() const noexcept { return crashed_; }
    uint64_t operations() const noexcept { return ops_; }
    std::vector<uint8_t> survivor(Mode mode) const;

private:
    Expected<void> step();

    struct Write {
        uint64_t pos;
        std::vector<uint8_t> bytes;
        uint64_t discarded{};         // a discard of this many bytes (`bytes` empty)
    };

    RamDevice now_;
    std::vector<uint8_t> start_;
    std::vector<Write> log_;          // every write, in order (the crashing one last, when it is one)
    size_t barriered_{};              // log_[0, barriered_) precede a completed barrier
    uint64_t grown_to_{};             // the size after the completed grows
    uint64_t crash_at_;
    uint64_t ops_{};
    bool crashed_{};
    bool torn_write_{};               // the crashing operation is a write (the log's last)
};

}
