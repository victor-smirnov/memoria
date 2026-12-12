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

#include <sys/types.h>
#include <sys/socket.h>

#include <memory>


namespace memoria {
namespace reactor {

ClientSocketImpl::ClientSocketImpl(Error& err, const IPAddress& ip_address, uint16_t ip_port):
    ip_address_(ip_address),
    ip_port_(ip_port),
    sock_address_{tools::make_zeroed<sockaddr_in>()},
    fiber_io_message_(engine().cpu(), "::client_socket_connection")
{
    MEMORIA_CTOR_TRY_VOID(err, open());
}

Expected<void> ClientSocketImpl::open()
{
    if (!ip_address_.is_v4()) {
        return make_error(ErrorCode::UNSUPPORTED, "client socket {}: only IPv4 sockets are supported", ip_address_);
    }

    fd_ = ::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd_ < 0) {
        int err = errno;
        return make_io_error(err, "can't create a socket for {}:{}", ip_address_, ip_port_);
    }

    MEMORIA_TRY_VOID_CONTEXT(set_tcp_nodelay(fd_), "client socket {}:{}", ip_address_, ip_port_);

    // Edge-triggered, as a server's connections: a connected socket is
    // writable nearly always, and level-triggered EPOLLOUT would be an event
    // in every poll (and end every idle sleep at once). Reads and writes try
    // the call first and wait only on EAGAIN.
    MEMORIA_TRY_VOID_CONTEXT(
        epoll_add(fd_, EPOLLIN | EPOLLOUT | EPOLLERR | EPOLLHUP | EPOLLRDHUP | EPOLLET, &fiber_io_message_),
        "client socket {}:{}", ip_address_, ip_port_
    );
    registered_ = true;

    return connect();
}

Expected<void> ClientSocketImpl::connect()
{
    sock_address_.sin_family        = AF_INET;
    sock_address_.sin_addr.s_addr   = ip_address_.to_in_addr().s_addr;
    sock_address_.sin_port          = htons(ip_port_);

    while(true)
    {
        // A non-blocking connect() returns EINPROGRESS; called again once
        // the socket is ready, it returns 0 when the connection is made.
        if (::connect(fd_, ptr_cast<sockaddr>(&sock_address_), sizeof(sock_address_)) >= 0) {
            return {};
        }

        int err = errno;
        if (err == EAGAIN || err == EWOULDBLOCK || err == EINPROGRESS || err == EALREADY) {
            fiber_io_message_.wait_for();
        }
        else if (err != EINTR) {
            return make_io_error(err, "can't connect to {}:{}", ip_address_, ip_port_);
        }
    }
}

ClientSocketImpl::~ClientSocketImpl() noexcept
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

Expected<void> ClientSocketImpl::close()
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
        return with_context(std::move(result.error()), "while closing client socket {}:{}", ip_address_, ip_port_);
    }
    return {};
}

Expected<size_t> ClientSocketImpl::read(uint8_t* data, size_t size)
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
        else if (err == ECONNRESET || err == ECONNABORTED) {
            data_closed_ = true;
            return 0;
        }
        else if (err != EINTR) {
            return make_io_error(err, "can't read from connection {}:{} (fd {})", ip_address_, ip_port_, fd_);
        }
    }
}

Expected<size_t> ClientSocketImpl::write(const uint8_t* data, size_t size)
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

Expected<size_t> ClientSocketImpl::write_(const uint8_t* data, size_t size)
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

}}
