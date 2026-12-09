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

// The block I/O stack's queue (docs/io-stack-design.md, I1-I2): requests wait
// in the queue by class and position; a dispatcher sends them to a driver as
// transfers (adjacent requests merged into one readv/writev within the
// driver's limits), within the driver's tags; the driver completes them, at
// once or later and in any order. A plug collects requests and enters them
// together, so that they merge. One thread uses a queue (docs/swmr-aio-design.md,
// S5 D0), concurrently by its fibers: no locks.
//
// Laws (tests/unit/io_queue_test.cpp):
//   R1 a request completes exactly once, with its status;
//   R2 writes have no order among them, except that a FLUSH or a PREFLUSH
//      write runs after every write submitted (or added to a plug) before it
//      completed, and before every write submitted after it; reads are not
//      ordered; overlapping READ/WRITE requests in one stretch of a plug
//      between such requests are a programming error;
//   R3 a WRITE completed before a FLUSH (or a PREFLUSH write) is submitted,
//      or submitted before it, is durable when that request completes; a FUA
//      write is durable when it completes;
//   R4 requests merged into one transfer complete with its status;
//   R5 a DISCARD (docs/raw-device-design.md, R3) is ordered as a write (R2)
//      and is never merged; it carries `length`, no buffer; a write over
//      its range is submitted after it completes;
// and the scheduler's laws S1-S5 (the document, "I2: the design").

#pragma once

#include <memoria/store/device/block_device.hpp>
#include <memoria/fibers/context.hpp>
#include <memoria/fibers/mutex.hpp>

#include <cstdint>
#include <map>
#include <memory>
#include <span>
#include <vector>

namespace memoria::store {

enum class IoOp: uint8_t { READ, WRITE, FLUSH, DISCARD };

// The scheduling class (Q3), in priority order.
enum class IoClass: uint8_t { SYNC_READ, CHECKPOINT, WRITEBACK, READAHEAD };
constexpr size_t IO_CLASSES = 4;

enum IoFlags: uint8_t {
    IO_NONE     = 0,
    IO_PREFLUSH = 1,     // the writes before it are durable first (an ordering point)
    IO_FUA      = 2,     // durable when it completes
};

class IoRequest;
class IoQueue;

// The completion: runs once (R1), on the thread that
// completes the transfer. The status is the request's own (the parts of a
// failed merged transfer each get an error of the transfer's code).
using IoDone = void (*)(IoRequest& request, Expected<void>&& status) noexcept;

class IoRequest {
public:
    IoOp op{IoOp::READ};
    IoClass cls{IoClass::SYNC_READ};
    uint8_t flags{IO_NONE};
    uint64_t pos{};
    // The bytes read into or written from; empty for FLUSH and DISCARD.
    // Aligned to the driver's alignment, as its buffers.
    std::span<uint8_t> buffer;
    // DISCARD: the bytes discarded at `pos`.
    uint64_t length{};

    IoDone done{};
    void* context{};          // the submitter's, for `done`

    uint64_t end() const noexcept { return pos + (op == IoOp::DISCARD ? length : buffer.size()); }

    // ---- the queue's, while the request is in it ----
    IoRequest* q_prev_{};
    IoRequest* q_next_{};
    std::multimap<uint64_t, IoRequest*>::iterator q_at_{};
    uint64_t q_deadline_{};
    uint64_t q_epoch_{};
    bool q_ordering_{};       // a FLUSH or a PREFLUSH write
    bool q_complete_{};
    fibers::FiberContext* q_waiter_{};   // the context in wait() for it
};

// What the queue sends to a driver: one op at one position, the merged
// requests' buffers end to end.
class IoTransfer {
public:
    IoOp op{};
    IoClass cls{};
    uint8_t flags{};
    uint64_t pos{};
    uint64_t bytes{};
    std::vector<IoRequest*> parts;

    // The driver's call, exactly once: the transfer is done with `status`.
    // The transfer is not touched after it.
    void complete(Expected<void>&& status) noexcept;

    // complete(), then the queue dispatches what waits for a tag: for a
    // completion that arrives outside the queue's calls (an event loop).
    void complete_async(Expected<void>&& status) noexcept;

private:
    friend class IoQueue;
    IoQueue* queue_{};
};

// A driver: bytes in and out for the queue.
class IoDriver {
public:
    virtual ~IoDriver() noexcept = default;

    // max_bytes and max_segments of a transfer, native FUA, and `depth`, the
    // transfers in flight at most.
    virtual DeviceLimits limits() const noexcept = 0;

    // The clock of deadlines, in nanoseconds.
    virtual uint64_t now_ns() const noexcept;

    // Starts a transfer; the driver completes it before start() returns
    // (IoTransfer::complete()), or later from reap() (complete()), or later
    // from elsewhere, an event loop (IoTransfer::complete_async(), which also
    // dispatches what the queue holds).
    virtual void start(IoTransfer& transfer) = 0;

    // After dispatch() has started transfers: they go to the device together
    // (a ring's submit).
    virtual void flush_starts() {}

    // Delivers the completions of transfers this thread can reap; with
    // `wait`, at least one when any is in flight. False when none is in
    // flight here (nothing to wait for by reaping).
    virtual bool reap(bool wait) { (void)wait; return false; }

    // Whether a waiter on this thread waits by reaping (a test's simulated
    // driver; a plain thread over its own ring) rather than by sleeping until
    // whoever completes the transfer wakes it.
    virtual bool waiter_reaps() const noexcept { return false; }
};

// A transfer run on a device synchronously: its status. PREFLUSH and an
// emulated FUA (no native FUA in `limits`) are barriers around the write.
Expected<void> execute_transfer(BlockDevice& device, const DeviceLimits& limits, const IoTransfer& transfer);

// A block device as a driver: a transfer runs on the thread that starts it.
class SyncDriver final: public IoDriver {
public:
    explicit SyncDriver(BlockDevice& device) noexcept: device_(device), limits_(device.limits()) {}

    DeviceLimits limits() const noexcept override { return limits_; }
    void start(IoTransfer& transfer) override;

    BlockDevice& device() noexcept { return device_; }

private:
    BlockDevice& device_;
    DeviceLimits limits_;
};

struct IoSchedulerParams {
    // Deadlines after submission, per class (IoClass order), in nanoseconds.
    uint64_t expire_ns[IO_CLASSES]{
        50'000'000ull,         // SYNC_READ
        500'000'000ull,        // CHECKPOINT
        2'000'000'000ull,      // WRITEBACK
        200'000'000ull,        // READAHEAD
    };
    // Tags kept for reads: writes and flushes take at most depth - read_reserve.
    // SIZE_MAX: depth / 4.
    size_t read_reserve{SIZE_MAX};
    // Readahead is refused when this many requests are queued.
    size_t readahead_max_queued{64};
};

struct IoQueueStats {
    uint64_t requests{};      // READ and WRITE requests submitted
    uint64_t merged{};        // requests carried by another's transfer
    uint64_t reads{};         // read transfers
    uint64_t writes{};        // write transfers
    uint64_t bytes_read{};
    uint64_t bytes_written{};
    uint64_t barriers{};      // device barriers: FLUSH, PREFLUSH, emulated FUA
    uint64_t discards{};      // DISCARD transfers
    uint64_t bytes_discarded{};
    uint64_t fua_writes{};    // write transfers with native FUA
    uint64_t refused{};       // readahead refused at submission
    uint64_t expired{};       // transfers dispatched for a passed deadline
    uint64_t max_in_flight{};
};

class IoQueue {
public:
    explicit IoQueue(IoDriver& driver, IoSchedulerParams params = {});
    // Over a block device: the queue owns a SyncDriver.
    explicit IoQueue(BlockDevice& device, IoSchedulerParams params = {});
    ~IoQueue() noexcept;

    IoQueue(const IoQueue&) = delete("a queue is owned by its device's user");
    IoQueue& operator=(const IoQueue&) = delete("a queue is owned by its device's user");

    IoDriver& driver() noexcept { return driver_; }
    const DeviceLimits& limits() const noexcept { return limits_; }
    size_t depth() const noexcept { return limits_.depth; }
    size_t read_reserve() const noexcept { return reserve_; }

    // Enters a request and dispatches what can be; it may complete before
    // this returns. The request lives until it completes.
    void submit(IoRequest& request);

    // Until the request is complete: the waiting fiber (or the thread's main
    // context) suspends and is resumed by the completion; with a driver
    // whose waiters reap, it reaps. One waiter per request.
    void wait(IoRequest& request);

    // Until some request of the queue completes (with a driver whose waiters
    // reap: until a reap delivers something, or, with nothing in flight,
    // until the other fibers have run). For a caller waiting for requests
    // it has no handle on (the cache's background writes) or for another
    // fiber's step; it loops on its own condition.
    void wait_some();

    // Whether a waiter of this thread's context waits by reaping (the main
    // context over a ring): it must not suspend on anything else.
    bool waiter_reaps() const noexcept { return driver_.waiter_reaps(); }

    // Reaps the driver's completions (with `wait`: at least one when any
    // transfer is in flight) and dispatches.
    void poll(bool wait);

    // Requests collected and entered together, in the order added; submit()
    // waits for all of them. A plug destroyed with requests not submitted
    // submits them.
    class Plug {
    public:
        explicit Plug(IoQueue& queue) noexcept: queue_(queue) {}
        Plug(const Plug&) = delete("a plug belongs to the operation that collects requests");
        Plug& operator=(const Plug&) = delete("a plug belongs to the operation that collects requests");
        ~Plug() noexcept;

        void add(IoRequest& request) { requests_.push_back(&request); }
        size_t size() const noexcept { return requests_.size(); }
        bool empty() const noexcept { return requests_.empty(); }

        // Enters every added request, dispatches, and waits for them all.
        void submit();
        // Enters and dispatches without waiting: the requests complete by
        // their `done` (and must live until then).
        void start();

    private:
        std::vector<IoRequest*> enter_all();

        IoQueue& queue_;
        std::vector<IoRequest*> requests_;
    };

    // Synchronous helpers: one request each, the status returned.
    Expected<void> read(uint64_t pos, std::span<uint8_t> out, IoClass cls = IoClass::SYNC_READ);
    Expected<void> write(uint64_t pos, std::span<const uint8_t> in, IoClass cls, uint8_t flags = IO_NONE);
    Expected<void> flush(IoClass cls = IoClass::CHECKPOINT);
    Expected<void> discard(uint64_t pos, uint64_t length, IoClass cls = IoClass::WRITEBACK);

    size_t queued() const;
    size_t in_flight() const;
    IoQueueStats stats() const;

private:
    friend class IoTransfer;

    struct ClassQueue {
        std::multimap<uint64_t, IoRequest*> by_pos;     // READ and WRITE requests
        std::vector<IoRequest*> flushes;                 // FLUSH requests, in order
        IoRequest* head{};                               // arrival order (deadlines)
        IoRequest* tail{};
        uint64_t last_pos{};                             // the sweep
    };

    // Under the lock. Returns a request to refuse (readahead), or null.
    IoRequest* enter_locked(IoRequest& request, uint64_t now);
    void remove_locked(IoRequest& request);
    bool dispatchable_locked(const IoRequest& request) const;
    IoRequest* sweep_locked(ClassQueue& q) const;
    std::unique_ptr<IoTransfer> pick_locked(uint64_t now);

    // Dispatches until nothing more can be.
    void dispatch();
    void dispatch_noexcept() noexcept;
    void finish(IoTransfer& transfer, Expected<void>&& status) noexcept;
    void refuse(IoRequest& request) noexcept;

    std::unique_ptr<SyncDriver> own_driver_;
    IoDriver& driver_;
    DeviceLimits limits_;
    IoSchedulerParams params_;
    size_t reserve_;

    ClassQueue classes_[IO_CLASSES];
    size_t queued_{};
    size_t in_flight_{};
    size_t writes_in_flight_{};

    // Ordering (R2): writes open per epoch (queued or in flight), and the
    // ordering requests open per epoch; a FLUSH or PREFLUSH write closes its
    // epoch.
    uint64_t epoch_{};
    std::map<uint64_t, size_t> writes_open_;
    std::map<uint64_t, size_t> orders_open_;

    // Completed transfers, reused (their parts' capacity too).
    std::vector<std::unique_ptr<IoTransfer>> free_transfers_;
    // Contexts in wait_some().
    fibers::wait_list completions_;

    IoQueueStats stats_;
};

}
