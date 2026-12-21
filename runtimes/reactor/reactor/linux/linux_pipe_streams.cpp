// Copyright 2018 Victor Smirnov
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

#include <memoria/reactor/reactor.hpp>
#include <memoria/reactor/pipe_streams.hpp>
#include <memoria/core/memory/smart_ptrs.hpp>
#include <memoria/core/construct.hpp>

#include "linux_io_messages.hpp"
#include "linux_fd.hpp"

#include <fcntl.h>
#include <unistd.h>

namespace memoria {
namespace reactor {

namespace {

// The part both ends of a pipe share. It owns the fd from its constructor on;
// the epoll registration points at fiber_io_message_, so the object is made
// by make_local_shared_init() (core/construct.hpp) and registers itself
// there. close() undoes what a failed constructor did.
class PipeEnd {
protected:
    IOHandle handle_;
    SocketIOMessage fiber_io_message_;

    bool registered_{false};
    bool op_closed_{false};
    bool data_closed_{false};

    // Edge-triggered (`events` has EPOLLET): a pipe's write end is writable
    // nearly always; reads and writes try the call first and wait only on
    // EAGAIN.
    PipeEnd(Error& err, IOHandle handle, uint32_t events, const char* id):
        handle_(handle),
        fiber_io_message_(engine().cpu(), id)
    {
        MEMORIA_CTOR_TRY_VOID(err, set_nonblocking(handle_));
        MEMORIA_CTOR_TRY_VOID(err, epoll_add(handle_, events, &fiber_io_message_));
        registered_ = true;
    }

    ~PipeEnd() noexcept {
        // A destructor can't return the error; close() first to see it.
        (void)close_end();
    }

    Expected<void> close_end()
    {
        if (op_closed_) {
            return {};
        }
        op_closed_ = true;

        Expected<void> result;
        if (registered_)
        {
            registered_ = false;
            result = epoll_remove(handle_);
            engine().drain_pending_io_events(&fiber_io_message_);
        }

        if (handle_ >= 0)
        {
            auto closed = close_fd(std::exchange(handle_, -1));
            if (result && !closed) {
                result = std::move(closed);
            }
        }

        // Fibers waiting in read() or write() return 0 (M-R5: they were
        // never woken).
        fiber_io_message_.wake_all();

        return result;
    }

    bool end_closed() const {
        return op_closed_ || fiber_io_message_.connection_closed() || data_closed_;
    }

    Expected<IOHandle> detach_end()
    {
        // An end that saw its end of stream still owns its fd: it is
        // detached as any other (M-R5: it was handed out and still owned,
        // and the destructor closed the caller's fd). A closed end has none.
        if (op_closed_) {
            return make_error(ErrorCode::CLOSED, "the pipe end is closed: nothing to detach");
        }

        op_closed_ = true;
        registered_ = false;

        if (auto removed = epoll_remove(handle_); !removed)
        {
            ::close(std::exchange(handle_, -1));
            return std::unexpected(std::move(removed.error()));
        }

        int state = ::fcntl(handle_, F_GETFL);
        if (state >= 0) {
            ::fcntl(handle_, F_SETFL, state & ~O_NONBLOCK);
        }

        engine().drain_pending_io_events(&fiber_io_message_);

        return std::exchange(handle_, -1);
    }
};


class PipeInputStreamImpl final: public IPipeInputStream, PipeEnd {
    friend struct memoria::Construct;

    PipeInputStreamImpl(Error& err, IOHandle handle):
        PipeEnd(err, handle, EPOLLIN | EPOLLOUT | EPOLLERR | EPOLLHUP | EPOLLRDHUP | EPOLLET, "::input")
    {}

public:
    virtual ~PipeInputStreamImpl() noexcept {}

    virtual IOHandle handle() const {return handle_;}

    virtual Expected<size_t> read(uint8_t* data, size_t size)
    {
        while (!data_closed_ && !op_closed_)
        {
            ssize_t result = ::read(handle_, data, size);
            if (result >= 0) {
                data_closed_ = result == 0;
                return static_cast<size_t>(result);
            }

            int err = errno;
            if (err == EAGAIN || err == EWOULDBLOCK) {
                fiber_io_message_.wait_for();
            }
            else if (err != EINTR) {
                return make_io_error(err, "can't read from pipe {}", handle_);
            }
        }

        return 0;
    }

    virtual Expected<void> close()
    {
        MEMORIA_TRY_VOID_CONTEXT(close_end(), "while closing the input pipe");
        return {};
    }

    virtual bool is_closed() const {
        return end_closed();
    }

    virtual Expected<IOHandle> detach() {
        return detach_end();
    }
};

class PipeOutputStreamImpl final: public IPipeOutputStream, PipeEnd {
    friend struct memoria::Construct;

    PipeOutputStreamImpl(Error& err, IOHandle handle):
        PipeEnd(err, handle, EPOLLOUT | EPOLLIN | EPOLLERR | EPOLLHUP | EPOLLRDHUP | EPOLLET, "::output")
    {}

public:
    virtual ~PipeOutputStreamImpl() noexcept {}

    virtual IOHandle handle() const {return handle_;}

    virtual Expected<size_t> write(const uint8_t* data, size_t size)
    {
        size_t total{};
        while (total < size)
        {
            LOGOS_TRY(size_t written, write_(data + total, size - total));
            if (written == 0) {
                break;
            }
            total += written;
        }
        return total;
    }

    Expected<size_t> write_(const uint8_t* data, size_t size)
    {
        while (!data_closed_ && !op_closed_)
        {
            ssize_t result = ::write(handle_, data, size);
            if (result >= 0) {
                data_closed_ = result == 0;
                return static_cast<size_t>(result);
            }

            int err = errno;
            if (err == EAGAIN || err == EWOULDBLOCK) {
                fiber_io_message_.wait_for();
            }
            else if (err == EPIPE) {
                data_closed_ = true;
            }
            else if (err != EINTR) {
                return make_io_error(err, "can't write to pipe {}", handle_);
            }
        }

        return 0;
    }

    virtual Expected<void> close()
    {
        MEMORIA_TRY_VOID_CONTEXT(close_end(), "while closing the output pipe");
        return {};
    }

    virtual bool is_closed() const {
        return end_closed();
    }

    virtual Expected<void> flush() {return {};}

    virtual Expected<IOHandle> detach() {
        return detach_end();
    }
};

// The two ends of a pipe from two fds; each end owns its fd from here on.
Expected<PipeStreams> make_pipe_streams(IOHandle input, IOHandle output)
{
    auto in = make_local_shared_init<PipeInputStreamImpl>(input);
    if (!in) {
        ::close(output);
        return std::unexpected(std::move(in.error()));
    }

    LOGOS_TRY(auto out, make_local_shared_init<PipeOutputStreamImpl>(output));

    return PipeStreams{
        PipeInputStream(std::move(*in)),
        PipeOutputStream(std::move(out)),
    };
}

}


Expected<PipeStreams> open_pipe()
{
    int32_t fds[2];
    if (::pipe(fds) < 0) {
        int err = errno;
        return make_io_error(err, "can't create a pipe");
    }

    return make_pipe_streams(fds[0], fds[1]);
}

Expected<PipeStreams> duplicate_pipe(IOHandle input, IOHandle output)
{
    int32_t new_input = ::dup(input);
    if (new_input < 0) {
        int err = errno;
        return make_io_error(err, "can't duplicate the input end of pipe {}", input);
    }

    int32_t new_output = ::dup(output);
    if (new_output < 0) {
        int err = errno;
        ::close(new_input);
        return make_io_error(err, "can't duplicate the output end of pipe {}", output);
    }

    return make_pipe_streams(new_input, new_output);
}

Expected<PipeInputStream> open_input_pipe(const char* name)
{
    auto [fd, err] = engine().run_in_thread_pool([=](){
        int fd = ::open(name, O_RDONLY);
        int err = errno;
        return std::make_pair(fd, err);
    });

    if (fd < 0) {
        return make_io_error(err, "can't open pipe {} for reading", name);
    }

    LOGOS_TRY(auto impl, make_local_shared_init<PipeInputStreamImpl>(fd));
    return PipeInputStream(std::move(impl));
}

Expected<PipeOutputStream> open_output_pipe(const char* name)
{
    auto [fd, err] = engine().run_in_thread_pool([=](){
        int fd = ::open(name, O_WRONLY);
        int err = errno;
        return std::make_pair(fd, err);
    });

    if (fd < 0) {
        return make_io_error(err, "can't open pipe {} for writing", name);
    }

    LOGOS_TRY(auto impl, make_local_shared_init<PipeOutputStreamImpl>(fd));
    return PipeOutputStream(std::move(impl));
}


}}
