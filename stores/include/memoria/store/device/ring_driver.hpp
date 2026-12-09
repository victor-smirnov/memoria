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

// A file device's driver over the thread's io_uring (docs/swmr-aio-design.md,
// S5 D4). start() puts a transfer on the ring (readv; writev with RWF_DSYNC
// for FUA, a linked fdatasync before it for PREFLUSH; fdatasync for FLUSH);
// the queue's dispatch submits them together (flush_starts()), and the
// thread's event loop delivers the completions (IoTransfer::complete_async).
// Where the thread has no ring the transfer runs synchronously, as with
// SyncDriver. A short transfer (rare on a file) is finished synchronously.
//
// A DISCARD (docs/raw-device-design.md, R3, P5): on a partition the ring's
// BLOCK_URING_CMD_DISCARD (kernel 6.12), in batches: one started while
// others of ours are in the kernel is held until they all complete (an
// inline one would block the submit, IOSQE_ASYNC ones run serially); in a file
// the ring's fallocate(PUNCH_HOLE). A kernel without the command fails it,
// and from then on a helper thread issues BLKDISCARD (it blocks for ~0.4 ms)
// and signals an eventfd that the ring reads: the completion arrives on the
// ring's thread like any other. The helper touches the device only (the
// ioctl), never the queue: I/O offload, not parallelism of the store.

#pragma once

#include <memoria/store/device/io_queue.hpp>

#include <memory>
#include <vector>

namespace memoria::io { class IoRing; }

namespace memoria::store {

// How a RingDriver discards. AUTO: as above. HELPER: always by the helper
// thread. COMMAND: by the block command, in a file too (where it fails, and
// the driver turns to the helper: how a test sees an older kernel).
enum class RingDiscards: uint8_t { AUTO, HELPER, COMMAND };

class RingDriver final: public IoDriver {
public:
    explicit RingDriver(FileDevice& device, RingDiscards how = RingDiscards::AUTO);
    ~RingDriver() noexcept override;

    DeviceLimits limits() const noexcept override { return limits_; }
    void start(IoTransfer& transfer) override;
    void flush_starts() override;
    bool reap(bool wait) override;
    bool waiter_reaps() const noexcept override;

    // Transfers on rings now.
    size_t in_flight() const noexcept { return in_flight_; }

    // Whether discards still go to the ring's command (false once the kernel
    // failed one, or for RingDiscards::HELPER).
    bool command_discards() const noexcept { return ring_discards_ && how_ != RingDiscards::HELPER; }

    struct Op;
    struct Discarder;

private:
    friend struct Op;
    friend struct Discarder;
    void finished(Op* op) noexcept;
    void start_discard(io::IoRing& ring, Op* op);

    FileDevice& device_;
    DeviceLimits limits_;
    std::vector<std::unique_ptr<Op>> ops_;
    std::vector<Op*> free_;
    size_t in_flight_{};
    bool started_{};
    RingDiscards how_;
    bool ring_discards_{true};      // the kernel has BLOCK_URING_CMD_DISCARD
    size_t discards_in_kernel_{};    // command discards submitted, not completed
    size_t discards_unsubmitted_{};  // prepared since the last submit
    std::vector<Op*> discards_held_; // started while others were in the kernel
    std::unique_ptr<Discarder> discarder_;
};

}
