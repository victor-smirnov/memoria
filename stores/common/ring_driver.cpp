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

#include <memoria/store/device/ring_driver.hpp>
#include <memoria/core/io/io_ring.hpp>
#include <memoria/fibers/scheduler.hpp>

#include <fcntl.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/uio.h>
#include <unistd.h>

#include <cerrno>
#include <climits>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <mutex>
#include <thread>

namespace memoria::store {

struct RingDriver::Op final: io::RingOp {
    RingDriver* driver{};
    IoTransfer* transfer{};
    std::vector<iovec> iov;
    uint64_t bytes{};
    int pending{};
    // A transfer is up to three linked operations, completed in order: the
    // fdatasync of a PREFLUSH, the read or write, the fdatasync of an
    // emulated FUA (docs/oltp-store-design.md, O5 B1). `transfer_cqe` is the
    // read's or write's place among them.
    int seen{};
    int transfer_cqe{};
    int32_t error{};          // the first failure, -errno
    bool short_transfer{};
    Expected<void> discarded; // a DISCARD's status, from the helper thread
    // A DISCARD on the ring (P5): the block device's command, or a hole in
    // a file; the helper's otherwise.
    enum class Ring: uint8_t { NO, COMMAND, HOLE } on_ring{};

    void complete(int32_t result) noexcept override
    {
        if (on_ring != Ring::NO) {
            error = result < 0 ? result : 0;
            driver->finished(this);
            return;
        }
        const bool is_transfer = transfer->op != IoOp::FLUSH && seen++ == transfer_cqe;
        if (result < 0) {
            // A short write breaks the link: the FUA's fdatasync after it is
            // cancelled, and the retry of the whole transfer makes it again.
            if (!error && !(short_transfer && result == -ECANCELED)) {
                error = result;
            }
        }
        else if (is_transfer && static_cast<uint64_t>(result) < bytes) {
            short_transfer = true;
        }
        if (--pending == 0) {
            driver->finished(this);
        }
    }
};

// The helper thread of DISCARDs and the ring's read of its eventfd.
struct RingDriver::Discarder final: io::RingOp {
    RingDriver* driver{};
    int event_fd{-1};
    uint64_t counter{};
    iovec counter_iov{&counter, sizeof(counter)};
    bool armed{};
    size_t outstanding{};     // started, not yet finished on the ring's thread

    std::mutex mutex;
    std::condition_variable cv;
    std::deque<Op*> todo;     // guarded by `mutex`
    std::vector<Op*> done;    // guarded by `mutex`
    bool stop{};              // guarded by `mutex`
    std::thread thread;

    explicit Discarder(RingDriver* d): driver(d)
    {
        event_fd = ::eventfd(0, EFD_CLOEXEC);
        if (event_fd < 0) {
            panic("ring driver: can't make an eventfd for discards: {}", std::strerror(errno));
        }
        try {
            thread = std::thread([this] { run(); });
        }
        catch (...) {
            ::close(event_fd);    // M-R5: it leaked when the thread could not start
            throw;
        }
    }

    ~Discarder() noexcept
    {
        {
            std::lock_guard<std::mutex> lock(mutex);
            stop = true;
        }
        cv.notify_one();
        thread.join();
        ::close(event_fd);
    }

    void run() noexcept
    {
        while (true) {
            Op* op;
            {
                std::unique_lock<std::mutex> lock(mutex);
                cv.wait(lock, [&] { return stop || !todo.empty(); });
                if (todo.empty()) {
                    return;
                }
                op = todo.front();
                todo.pop_front();
            }
            op->discarded = driver->device_.discard(op->transfer->pos, op->transfer->bytes);
            {
                std::lock_guard<std::mutex> lock(mutex);
                done.push_back(op);
            }
            const uint64_t one = 1;
            while (::write(event_fd, &one, sizeof(one)) < 0 && errno == EINTR) {}
        }
    }

    void arm(io::IoRing& ring)
    {
        if (!armed) {
            armed = true;
            ring.readv(event_fd, &counter_iov, 1, 0, this);
        }
    }

    // The eventfd was read (or the read failed): the finished discards.
    void complete(int32_t) noexcept override
    {
        armed = false;
        std::vector<Op*> finished;
        {
            std::lock_guard<std::mutex> lock(mutex);
            finished.swap(done);
        }
        outstanding -= finished.size();
        if (outstanding) {
            if (io::IoRing* ring = io::IoRing::current()) {
                arm(*ring);
                ring->submit();
            }
        }
        for (Op* op: finished) {
            driver->finished(op);
        }
    }
};

void RingDriver::start_discard(io::IoRing& ring, Op* op)
{
    if (!discarder_) {
        discarder_ = std::make_unique<Discarder>(this);
    }
    {
        // What can throw first (no memory): then nothing is counted.
        std::lock_guard<std::mutex> lock(discarder_->mutex);
        discarder_->todo.push_back(op);
    }
    op->pending = 1;
    discarder_->outstanding++;
    discarder_->cv.notify_one();
    discarder_->arm(ring);
}

namespace {

// The thread's eventfd that a wakeup from another thread writes while the
// idle hook waits (the scheduler's park() waker).
struct IdleWakeFd {
    int fd{::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC)};
    ~IdleWakeFd() noexcept {
        if (fd >= 0) {
            ::close(fd);
        }
    }
};

void wake_idle_reaper(void* arg) noexcept
{
    (void)::eventfd_write(*static_cast<int*>(arg), 1);
}

// The scheduler's idle hook (IQ12): with no context ready, the thread's
// bound ring is reaped; its completions make the waiting contexts ready. It
// waits for the first of: a completion (the ring's eventfd), the earliest
// timer (the timeout), a wakeup from another thread (the scheduler parked,
// its waker writes the thread's eventfd). M-R4: it waited in the ring alone
// (a remote wakeup held until a completion) or not at all when a timer was
// pending (a completion held until the timer).
bool reap_bound_ring(int64_t timeout_ns) noexcept
{
    io::IoRing* ring = io::IoRing::current();
    if (!ring || ring->in_flight() == 0) {
        return false;
    }
    try {
        if (ring->reap(false) > 0) {
            return true;
        }
        if (timeout_ns == 0) {
            return false;
        }

        thread_local IdleWakeFd wake;
        if (wake.fd < 0) {
            return ring->reap(timeout_ns < 0) > 0;
        }

        fibers::Scheduler& scheduler = fibers::Scheduler::current();
        if (!scheduler.park(&wake_idle_reaper, &wake.fd)) {
            return true;    // a context is ready, or a wakeup is queued
        }

        pollfd fds[2] = {{ring->event_fd(), POLLIN, 0}, {wake.fd, POLLIN, 0}};
        timespec ts{};
        timespec* tsp = nullptr;
        if (timeout_ns > 0) {
            ts.tv_sec = static_cast<time_t>(timeout_ns / 1'000'000'000);
            ts.tv_nsec = static_cast<long>(timeout_ns % 1'000'000'000);
            tsp = &ts;
        }
        (void)::ppoll(fds, 2, tsp, nullptr);
        scheduler.unpark();

        eventfd_t value;
        (void)::eventfd_read(wake.fd, &value);
        ring->drain_event_fd();
        ring->reap(false);
        return true;
    }
    catch (...) {
        return false;
    }
}

}

RingDriver::RingDriver(FileDevice& device, RingDiscards how): device_(device), limits_(device.limits()), how_(how)
{
    // A thread whose main context blocks on a fiber primitive (a writer's
    // mutex) while a fiber's I/O is on the ring reaps it in the scheduler's
    // idle step.
    fibers::Scheduler& s = fibers::Scheduler::current();
    if (!s.idle_hook()) {
        s.set_idle_hook(&reap_bound_ring);
    }

    limits_.max_segments = std::min<size_t>(limits_.max_segments, IOV_MAX);
}

RingDriver::~RingDriver() noexcept
{
    if (in_flight_) {
        panic("ring driver: destroyed with {} transfers in flight", in_flight_);
    }
}

void RingDriver::start(IoTransfer& t)
{
    io::IoRing* ring = io::IoRing::current();
    if (!ring) {
        t.complete(execute_transfer(device_, limits_, t));
        return;
    }
    if (t.op == IoOp::DISCARD) {
        Expected<bool> todo = device_.check_discard(t.pos, t.bytes);
        if (!todo || !*todo) {
            t.complete(todo ? Expected<void>{} : Expected<void>{std::unexpected(std::move(todo).error())});
            return;
        }
    }
    else if (t.op == IoOp::READ || t.op == IoOp::WRITE) {
        // The device's own checks (as SyncDriver's calls make them): the
        // fd takes what the store may not (a file grows past its size).
        uint64_t at = t.pos;
        for (IoRequest* r: t.parts) {
            Expected<void> ok = device_.check_transfer(at, r->buffer, t.op == IoOp::WRITE);
            if (!ok) {
                t.complete(std::move(ok));
                return;
            }
            at += r->buffer.size();
        }
    }

    Op* op;
    if (free_.empty()) {
        ops_.push_back(std::make_unique<Op>());
        op = ops_.back().get();
        op->driver = this;
    }
    else {
        op = free_.back();
        free_.pop_back();
    }
    op->transfer = &t;
    op->bytes = t.bytes;
    op->error = 0;
    op->short_transfer = false;
    op->seen = 0;
    op->transfer_cqe = 0;
    op->iov.clear();
    for (IoRequest* r: t.parts) {
        op->iov.push_back(iovec{r->buffer.data(), r->buffer.size()});
    }

    const int fd = device_.fd();
    op->on_ring = Op::Ring::NO;
    if (t.op == IoOp::DISCARD) {
        const bool block = device_.is_block_device();
        if (ring_discards_ && (block ? how_ != RingDiscards::HELPER : how_ == RingDiscards::COMMAND)) {
            op->on_ring = Op::Ring::COMMAND;
            op->pending = 1;
            if (discards_in_kernel_) {
                // An inline discard behind others blocks the submit, and
                // IOSQE_ASYNC runs them one by one: held for the next batch
                // (P5).
                discards_held_.push_back(op);
            }
            else {
                ring->discard(fd, t.pos, t.bytes, false, op);
                discards_unsubmitted_++;
            }
        }
        else if (!block && how_ == RingDiscards::AUTO) {
            op->on_ring = Op::Ring::HOLE;
            op->pending = 1;
            ring->fallocate(fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, t.pos, t.bytes, op);
        }
        else {
            start_discard(*ring, op);
        }
    }
    else if (t.op == IoOp::FLUSH) {
        op->pending = 1;
        ring->fdatasync(fd, op);
    }
    else if (t.op == IoOp::READ) {
        op->pending = 1;
        ring->readv(fd, op->iov.data(), static_cast<unsigned>(op->iov.size()), t.pos, op);
    }
    else {
        const bool fua = t.flags & IO_FUA;
        const bool native = fua && limits_.native_fua;
        // The chain in one submit (IQ3, IQ11).
        ring->reserve(1 + ((t.flags & IO_PREFLUSH) ? 1 : 0) + (fua && !native ? 1 : 0));
        op->pending = 1;
        if (t.flags & IO_PREFLUSH) {
            op->pending++;
            op->transfer_cqe = 1;
            ring->fdatasync(fd, op, true);
        }
        ring->writev(fd, op->iov.data(), static_cast<unsigned>(op->iov.size()), t.pos, native ? RWF_DSYNC : 0, op,
                     fua && !native);
        if (fua && !native) {
            op->pending++;
            ring->fdatasync(fd, op);
        }
    }
    in_flight_++;
    started_ = true;
}

void RingDriver::flush_starts()
{
    discards_in_kernel_ += discards_unsubmitted_;
    discards_unsubmitted_ = 0;
    if (started_) {
        started_ = false;
        if (io::IoRing* ring = io::IoRing::current()) {
            ring->submit();
        }
    }
}

void RingDriver::finished(Op* op) noexcept
{
    IoTransfer& t = *op->transfer;
    Expected<void> status;
    if (t.op == IoOp::DISCARD && op->on_ring != Op::Ring::NO) {
        const auto how = op->on_ring;
        op->on_ring = Op::Ring::NO;
        const int32_t err = -op->error;
        if (how == Op::Ring::COMMAND) {
            // (A full submission queue submits before flush_starts() counts.)
            if (discards_in_kernel_) {
                discards_in_kernel_--;
            }
            else {
                discards_unsubmitted_--;
            }
            io::IoRing* ring = io::IoRing::current();
            if (err == EINVAL) {
                // This range only (an unaligned one on a partition, M-R5:
                // it turned ring discards off for good): by the helper's
                // BLKDISCARD, which reports its own error. The held ones
                // and the later ones stay on the ring.
                op->on_ring = Op::Ring::NO;
                try {
                    start_discard(*ring, op);
                }
                catch (...) {
                    op->discarded = device_.discard(t.pos, t.bytes);
                    finished(op);
                }
                if (!discards_in_kernel_ && !discards_unsubmitted_ && !discards_held_.empty()) {
                    for (Op* held: discards_held_) {
                        ring->discard(device_.fd(), held->transfer->pos, held->transfer->bytes, false, held);
                    }
                    discards_in_kernel_ = discards_held_.size();
                    discards_held_.clear();
                }
                ring->submit();
                return;
            }
            if (err == EOPNOTSUPP) {
                // A kernel before 6.12 (or a device without discards): this
                // one, the held ones and the later ones by the helper's
                // BLKDISCARD (P5). The helper's thread starts here, in a
                // noexcept completion: if it can't (no memory, no thread),
                // the discards run here, synchronously.
                ring_discards_ = false;
                auto by_helper = [&](Op* d) noexcept {
                    // A held one was COMMAND too: its helper's completion
                    // then took the ring's path, its BLKDISCARD's result
                    // lost and a counter of the kernel's decremented below
                    // zero (M-R5).
                    d->on_ring = Op::Ring::NO;
                    try {
                        start_discard(*ring, d);
                    }
                    catch (...) {
                        d->on_ring = Op::Ring::NO;
                        d->discarded = device_.discard(d->transfer->pos, d->transfer->bytes);
                        finished(d);
                    }
                };
                by_helper(op);
                for (Op* held: discards_held_) {
                    by_helper(held);
                }
                discards_held_.clear();
                ring->submit();
                return;
            }
            if (!discards_in_kernel_ && !discards_unsubmitted_ && !discards_held_.empty()) {
                // The batch is done: the held ones go inline together.
                for (Op* held: discards_held_) {
                    ring->discard(device_.fd(), held->transfer->pos, held->transfer->bytes, false, held);
                }
                discards_in_kernel_ = discards_held_.size();
                discards_held_.clear();
                ring->submit();
            }
        }
        else if (err == EOPNOTSUPP || err == ENOSYS) {
            op->error = 0; // a file system without holes: the hint is lost (D3)
        }
        if (op->error) {
            status = make_error(ErrorCode::IO, "{}: can't discard {} bytes at {}: {}", device_.describe(),
                                t.bytes, t.pos, std::strerror(err));
        }
    }
    else if (t.op == IoOp::DISCARD) {
        status = std::move(op->discarded);
        op->discarded = Expected<void>{};
    }
    else if (op->error == -EINTR || op->error == -EAGAIN) {
        // Interrupted or would block: retried, as the synchronous driver
        // retries EINTR (the whole of it, synchronously; a FUA's fdatasync
        // and a PREFLUSH again).
        status = execute_transfer(device_, limits_, t);
    }
    else if (op->error) {
        status = make_error(op->error == -ENOSPC || op->error == -EDQUOT ? ErrorCode::OUT_OF_SPACE : ErrorCode::IO,
                            "{}: {} of {} bytes at {} failed: {}", device_.describe(),
                            t.op == IoOp::READ ? "a read" : t.op == IoOp::WRITE ? "a write" : "a flush",
                            t.bytes, t.pos, std::strerror(-op->error));
    }
    else if (op->short_transfer) {
        // The whole of it again, synchronously: the same bytes.
        status = execute_transfer(device_, limits_, t);
    }
    in_flight_--;
    free_.push_back(op);
    t.complete_async(std::move(status));
}

bool RingDriver::reap(bool wait)
{
    io::IoRing* ring = io::IoRing::current();
    if (!ring || in_flight_ == 0) {
        return false;
    }
    ring->reap(wait);
    return true;
}

bool RingDriver::waiter_reaps() const noexcept
{
    // A fiber suspends (the event loop reaps); the thread's main context is
    // the event loop.
    if (!io::IoRing::current()) {
        return false;
    }
    fibers::Scheduler* s = fibers::Scheduler::current_if_any();
    return !s || s->in_main_context();
}

}
