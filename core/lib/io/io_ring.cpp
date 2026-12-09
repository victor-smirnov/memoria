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

#include <memoria/core/io/io_ring.hpp>

#include <liburing.h>
#include <sys/ioctl.h>

// <linux/blkdev.h> of kernel 6.12; the system's headers may be older.
#ifndef BLOCK_URING_CMD_DISCARD
#define BLOCK_URING_CMD_DISCARD _IO(0x12, 0)
#endif

#include <sys/eventfd.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>

namespace memoria::io {

namespace {
thread_local IoRing* current_ring = nullptr;
}

struct IoRing::Impl {
    io_uring ring{};
    int event_fd{-1};

    ~Impl() noexcept {
        io_uring_queue_exit(&ring);
        if (event_fd >= 0) {
            ::close(event_fd);
        }
    }
};

Expected<std::unique_ptr<IoRing>> IoRing::make(unsigned entries)
{
    auto impl = std::make_unique<Impl>();
    int rc = io_uring_queue_init(entries, &impl->ring, 0);
    if (rc < 0) {
        return make_error(ErrorCode::IO, "io_uring_queue_init({}): {}", entries, std::strerror(-rc));
    }
    impl->event_fd = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (impl->event_fd < 0) {
        int err = errno;
        io_uring_queue_exit(&impl->ring);
        impl->event_fd = -1;
        return make_error(ErrorCode::IO, "eventfd for an io_uring: {}", std::strerror(err));
    }
    rc = io_uring_register_eventfd(&impl->ring, impl->event_fd);
    if (rc < 0) {
        return make_error(ErrorCode::IO, "io_uring_register_eventfd: {}", std::strerror(-rc));
    }
    return std::unique_ptr<IoRing>(new IoRing(std::move(impl)));
}

IoRing::IoRing(std::unique_ptr<Impl> impl) noexcept: impl_(std::move(impl)) {}

IoRing::~IoRing() noexcept
{
    if (in_flight_ || prepared_) {
        panic("io ring: destroyed with {} operations in flight and {} prepared", in_flight_, prepared_);
    }
}

IoRing* IoRing::current() noexcept {
    return current_ring;
}

IoRing::Binding::Binding(IoRing& ring) noexcept: previous_(current_ring) {
    current_ring = &ring;
}

IoRing::Binding::~Binding() noexcept {
    current_ring = previous_;
}

int IoRing::event_fd() const noexcept {
    return impl_->event_fd;
}

void IoRing::reserve(unsigned n)
{
    if (io_uring_sq_space_left(&impl_->ring) < n) {
        submit();
        if (io_uring_sq_space_left(&impl_->ring) < n) {
            panic("io ring: {} submission queue entries asked, {} free after a submit",
                  n, io_uring_sq_space_left(&impl_->ring));
        }
    }
}

void* IoRing::next_sqe()
{
    io_uring_sqe* sqe = io_uring_get_sqe(&impl_->ring);
    if (!sqe) {
        // The submission queue is full: what is prepared goes now.
        submit();
        sqe = io_uring_get_sqe(&impl_->ring);
        if (!sqe) {
            panic("io ring: no submission queue entry after a submit");
        }
    }
    prepared_++;
    return sqe;
}

void IoRing::readv(int fd, const iovec* iov, unsigned count, uint64_t offset, RingOp* op, bool link)
{
    auto* sqe = static_cast<io_uring_sqe*>(next_sqe());
    io_uring_prep_readv(sqe, fd, iov, count, offset);
    io_uring_sqe_set_data(sqe, op);
    if (link) {
        sqe->flags |= IOSQE_IO_LINK;
    }
}

void IoRing::writev(int fd, const iovec* iov, unsigned count, uint64_t offset, int rw_flags, RingOp* op, bool link)
{
    auto* sqe = static_cast<io_uring_sqe*>(next_sqe());
    io_uring_prep_writev2(sqe, fd, iov, count, offset, rw_flags);
    io_uring_sqe_set_data(sqe, op);
    if (link) {
        sqe->flags |= IOSQE_IO_LINK;
    }
}

void IoRing::fdatasync(int fd, RingOp* op, bool link)
{
    auto* sqe = static_cast<io_uring_sqe*>(next_sqe());
    io_uring_prep_fsync(sqe, fd, IORING_FSYNC_DATASYNC);
    io_uring_sqe_set_data(sqe, op);
    if (link) {
        sqe->flags |= IOSQE_IO_LINK;
    }
}

void IoRing::discard(int fd, uint64_t offset, uint64_t length, bool async, RingOp* op)
{
    auto* sqe = static_cast<io_uring_sqe*>(next_sqe());
    io_uring_prep_rw(IORING_OP_URING_CMD, sqe, fd, nullptr, 0, 0);
    sqe->cmd_op = BLOCK_URING_CMD_DISCARD;
    sqe->addr = offset;
    sqe->addr3 = length;
    io_uring_sqe_set_data(sqe, op);
    if (async) {
        sqe->flags |= IOSQE_ASYNC;
    }
}

void IoRing::fallocate(int fd, int mode, uint64_t offset, uint64_t length, RingOp* op)
{
    auto* sqe = static_cast<io_uring_sqe*>(next_sqe());
    io_uring_prep_fallocate(sqe, fd, mode, offset, length);
    io_uring_sqe_set_data(sqe, op);
}

void IoRing::submit()
{
    while (prepared_ > 0) {
        int rc = io_uring_submit(&impl_->ring);
        if (rc < 0) {
            if (rc == -EINTR || rc == -EAGAIN || rc == -EBUSY) {
                // Completions first, then again.
                reap(false);
                continue;
            }
            panic("io ring: io_uring_submit: {}", std::strerror(-rc));
        }
        prepared_ -= static_cast<size_t>(rc);
        in_flight_ += static_cast<size_t>(rc);
    }
}

size_t IoRing::reap(bool wait)
{
    size_t delivered = 0;
    while (true) {
        io_uring_cqe* cqe = nullptr;
        int rc = io_uring_peek_cqe(&impl_->ring, &cqe);
        if (rc == -EAGAIN || !cqe) {
            if (!wait || delivered > 0 || in_flight_ == 0) {
                return delivered;
            }
            rc = io_uring_wait_cqe(&impl_->ring, &cqe);
            if (rc == -EINTR) {
                continue;
            }
            if (rc < 0) {
                panic("io ring: io_uring_wait_cqe: {}", std::strerror(-rc));
            }
        }
        else if (rc < 0) {
            panic("io ring: io_uring_peek_cqe: {}", std::strerror(-rc));
        }
        auto* op = static_cast<RingOp*>(io_uring_cqe_get_data(cqe));
        int32_t result = cqe->res;
        io_uring_cqe_seen(&impl_->ring, cqe);
        in_flight_--;
        delivered++;
        op->complete(result);
    }
}

void IoRing::drain_event_fd() noexcept
{
    eventfd_t value;
    (void)::eventfd_read(impl_->event_fd, &value);
}

}
