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

// A thread's io_uring (docs/swmr-aio-design.md, S5 D3): the file I/O of the
// thread's fibers goes to it and returns; the thread's event loop reaps the
// completions (a reactor when the ring's eventfd is readable in its epoll
// set; a test's loop by polling). One thread uses a ring.
//
// An operation carries a RingOp; reap() calls its complete() with the CQE's
// result (bytes transferred, or -errno), once. Operations are prepared and
// go to the kernel at submit().

#pragma once

#include <memoria/core/error.hpp>

#include <cstddef>
#include <cstdint>
#include <memory>

struct iovec;

namespace memoria::io {

class RingOp {
public:
    virtual void complete(int32_t result) noexcept = 0;

protected:
    ~RingOp() noexcept = default;
};

class IoRing {
public:
    // `entries`: the submission queue's size (a power of two).
    static Expected<std::unique_ptr<IoRing>> make(unsigned entries = 256);
    ~IoRing() noexcept;

    IoRing(const IoRing&) = delete("a ring belongs to its thread");
    IoRing& operator=(const IoRing&) = delete("a ring belongs to its thread");

    // The calling thread's ring, while a Binding of it lives.
    static IoRing* current() noexcept;

    class Binding {
    public:
        explicit Binding(IoRing& ring) noexcept;
        ~Binding() noexcept;
        Binding(const Binding&) = delete("a binding is the thread's");
        Binding& operator=(const Binding&) = delete("a binding is the thread's");
    private:
        IoRing* previous_;
    };

    // Readable when completions are posted (registered with the ring).
    int event_fd() const noexcept;

    // `link`: the next operation runs only after this one succeeds (a
    // failure cancels it: -ECANCELED). The iovecs live until completion.
    void readv(int fd, const iovec* iov, unsigned count, uint64_t offset, RingOp* op, bool link = false);
    void writev(int fd, const iovec* iov, unsigned count, uint64_t offset, int rw_flags, RingOp* op, bool link = false);
    void fdatasync(int fd, RingOp* op, bool link = false);

    // BLOCK_URING_CMD_DISCARD on a block device (kernel 6.12;
    // docs/raw-device-design.md, P5). `async`: IOSQE_ASYNC, the kernel's
    // io-wq issues it (an inline discard blocks the submit while others are
    // in the device). An older kernel fails it: -EOPNOTSUPP or -EINVAL.
    void discard(int fd, uint64_t offset, uint64_t length, bool async, RingOp* op);
    // fallocate(2) on the ring (kernel 5.6): `mode` as there.
    void fallocate(int fd, int mode, uint64_t offset, uint64_t length, RingOp* op);

    // The prepared operations to the kernel.
    void submit();

    // Room for n entries prepared next, submitting what is prepared when
    // there is less: a linked chain is never split by a submit (the kernel
    // ends a chain open at a submit's end: an emulated FUA's fdatasync ran
    // unlinked, before its write).
    void reserve(unsigned n);

    // Delivers completions; with `wait`, at least one when any operation is
    // in flight. Returns how many were delivered.
    size_t reap(bool wait);

    // Clears the eventfd's count (after it was readable).
    void drain_event_fd() noexcept;

    size_t in_flight() const noexcept { return in_flight_; }

private:
    struct Impl;
    explicit IoRing(std::unique_ptr<Impl> impl) noexcept;
    void* next_sqe();

    std::unique_ptr<Impl> impl_;
    size_t in_flight_{};
    size_t prepared_{};
};

}
