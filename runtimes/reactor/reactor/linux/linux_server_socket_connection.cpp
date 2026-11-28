// Copyright 2017 Victor Smirnov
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


#include <memoria/reactor/linux/linux_socket_impl.hpp>
#include <memoria/reactor/reactor.hpp>

#include "linux_socket.hpp"
#include "linux_fd.hpp"

#include <utility>

#include <stdio.h>
#include <unistd.h>
#include <sys/syscall.h>
#include <sys/epoll.h>
#include <string.h>
#include <stdint.h>
#include <arpa/inet.h>

#include <memory>

namespace memoria {
namespace reactor {

ServerSocketConnectionImpl::ServerSocketConnectionImpl(Error& err, SocketConnectionData&& data):
    ip_address_(data.ip_address()),
    ip_port_(data.ip_port()),
    fiber_io_message_(engine().cpu(), "::server_socket_connection")
{
    fd_ = data.take_fd();
    if (fd_ < 0) {
        panic("a ServerSocketConnection is already made of this SocketConnectionData");
    }

    MEMORIA_CTOR_TRY_VOID(err, set_nonblocking(fd_));
    MEMORIA_CTOR_TRY_VOID(err, set_tcp_nodelay(fd_));
    MEMORIA_CTOR_TRY_VOID(err, epoll_add(fd_, EPOLLIN | EPOLLOUT | EPOLLERR | EPOLLHUP | EPOLLRDHUP | EPOLLET, &fiber_io_message_));
    registered_ = true;
}

ServerSocketConnectionImpl::~ServerSocketConnectionImpl() noexcept
{
    // A destructor can't return the error; close() first to see it.
    (void)close();

    // close() only shuts the socket down, because fibers may still use the
    // fd through the streams. The streams own this object, so here nobody
    // does, and the fd can be released. This also releases it after a
    // failed constructor.
    if (fd_ >= 0) {
        (void)close_fd(std::exchange(fd_, -1));
    }
}


Expected<size_t> ServerSocketConnectionImpl::read(uint8_t* data, size_t size)
{
    if (op_closed_ || data_closed_) {
        return 0;
    }

    while (true)
    {
        ssize_t result = ::recv(fd_, data, size, MSG_NOSIGNAL);
        if (result >= 0) {
            data_closed_ = result == 0;
            return static_cast<size_t>(result);
        }

        int err = errno;
        if (err == EAGAIN || err == EWOULDBLOCK)
        {
            fiber_io_message_.wait_for();

            if (op_closed_ || data_closed_) {
                return 0;
            }
        }
        else if (err == ECONNRESET || err == ECONNABORTED || err == EBADF) {
            data_closed_ = true;
            return 0;
        }
        else if (err != EINTR) {
            return make_io_error(err, "can't read from connection {}:{} (fd {})", ip_address_, ip_port_, fd_);
        }
    }
}

Expected<size_t> ServerSocketConnectionImpl::write(const uint8_t* data, size_t size)
{
    size_t tt{};
    while (tt < size && !data_closed_) {
        LOGOS_TRY(size_t written, write_(data + tt, size - tt));
        if (written > 0) {
            tt += written;
        }
        else {
            break;
        }
    }
    return tt;
}

Expected<size_t> ServerSocketConnectionImpl::write_(const uint8_t* data, size_t size)
{
    while (true)
    {
        ssize_t result = ::send(fd_, data, size, MSG_NOSIGNAL);
        if (result >= 0) {
            data_closed_ = result == 0;
            return static_cast<size_t>(result);
        }

        int err = errno;
        if (err == EAGAIN || err == EWOULDBLOCK)
        {
            fiber_io_message_.wait_for();

            if (op_closed_ || data_closed_) {
                return 0;
            }
        }
        else if (err == ECONNRESET || err == ECONNABORTED || err == EPIPE) {
            data_closed_ = true;
            return 0;
        }
        else if (err != EINTR) {
            return make_io_error(err, "can't write to connection {}:{} (fd {})", ip_address_, ip_port_, fd_);
        }
    }
}


Expected<void> ServerSocketConnectionImpl::close()
{
    if (op_closed_) {
        return {};
    }
    op_closed_ = true;

    if (fd_ < 0) {
        return {};
    }

    Expected<void> result;
    if (registered_)
    {
        registered_ = false;
        result = epoll_remove(fd_);
        engine().drain_pending_io_events(&fiber_io_message_);
    }

    // The fd stays open until the destructor: shutdown() ends the connection
    // for the peer and for the fibers that still use the streams, and the fd
    // number can't be reused while they do.
    if (::shutdown(fd_, SHUT_RDWR) < 0 && result)
    {
        int err = errno;
        if (err != ENOTCONN) {
            result = make_io_error(err, "can't shut down fd {}", fd_);
        }
    }

    fiber_io_message_.wake_all();

    if (!result) {
        return with_context(std::move(result.error()), "while closing connection {}:{}", ip_address_, ip_port_);
    }
    return {};
}

}}
