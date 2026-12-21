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
#include <memoria/core/strings/format.hpp>

#include "linux_socket.hpp"
#include "linux_fd.hpp"

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif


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

ServerSocketImpl::ServerSocketImpl(Error& err, const IPAddress& ip_address, uint16_t ip_port, const ServerSocketOptions& options):
    ip_address_(ip_address),
    ip_port_(ip_port),
    sock_address_{tools::make_zeroed<sockaddr_in>()},
    options_(options),
    fiber_io_message_(engine().cpu(), "::server_socket")
{
    MEMORIA_CTOR_TRY_VOID(err, open());
}

Expected<void> ServerSocketImpl::open()
{
    if (!ip_address_.is_v4()) {
        return make_error(ErrorCode::UNSUPPORTED, "server socket {}: only IPv4 sockets are supported", ip_address_);
    }

    fd_ = ::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd_ < 0) {
        int err = errno;
        return make_io_error(err, "can't create a server socket for {}:{}", ip_address_, ip_port_);
    }

    sock_address_.sin_family        = AF_INET;
    sock_address_.sin_addr.s_addr   = ip_address_.to_in_addr().s_addr;
    sock_address_.sin_port          = htons(ip_port_);

    // Lets a restarted server bind the port while connections of the
    // previous one are still in TIME_WAIT.
    const int reuse_address = 1;
    if (::setsockopt(fd_, SOL_SOCKET, SO_REUSEADDR, &reuse_address, sizeof(reuse_address)) < 0) {
        int err = errno;
        return make_io_error(err, "can't set SO_REUSEADDR on the socket for {}:{}", ip_address_, ip_port_);
    }

    if (options_.reuse_port)
    {
        const int reuse_port = 1;
        if (::setsockopt(fd_, SOL_SOCKET, SO_REUSEPORT, &reuse_port, sizeof(reuse_port)) < 0) {
            int err = errno;
            return make_io_error(err, "can't set SO_REUSEPORT on the socket for {}:{}", ip_address_, ip_port_);
        }
    }

    if (::bind(fd_, ptr_cast<sockaddr>(&sock_address_), sizeof(sock_address_)) < 0) {
        int err = errno;
        return make_io_error(err, "can't bind a socket to {}:{}", ip_address_, ip_port_);
    }

    if (!ip_port_ || !ip_address_)
    {
        ::socklen_t addrlen = sizeof(sock_address_);
        if (::getsockname(fd_, ptr_cast<sockaddr>(&sock_address_), &addrlen) < 0) {
            int err = errno;
            return make_io_error(err, "can't get the address and port of the socket bound to {}:{}", ip_address_, ip_port_);
        }

        ip_port_ = ntohs(sock_address_.sin_port);
        ip_address_ = IPAddress(sock_address_.sin_addr);
    }

    MEMORIA_TRY_VOID_CONTEXT(
        // Edge-triggered: accept() calls until EAGAIN before it waits. A
        // level-triggered listener with connections queued and no fiber in
        // accept() made every epoll_wait return at once (M-R5).
        epoll_add(fd_, EPOLLIN | EPOLLERR | EPOLLHUP | EPOLLRDHUP | EPOLLET, &fiber_io_message_),
        "server socket {}:{}", ip_address_, ip_port_
    );
    registered_ = true;

    return {};
}


ServerSocketImpl::~ServerSocketImpl() noexcept {
    // A destructor can't return the error; close() first to see it.
    (void)close();
}

Expected<void> ServerSocketImpl::close()
{
    if (closed_) {
        return {};
    }
    closed_ = true;

    Expected<void> result;
    if (registered_)
    {
        registered_ = false;
        result = epoll_remove(fd_);
        engine().drain_pending_io_events(&fiber_io_message_);
    }

    if (fd_ >= 0)
    {
        auto closed = close_fd(std::exchange(fd_, -1));
        if (result && !closed) {
            result = std::move(closed);
        }
    }

    // A fiber blocked in accept() wakes, sees closed_ and returns CLOSED.
    fiber_io_message_.wake_all();

    if (!result) {
        return with_context(std::move(result.error()), "while closing server socket {}:{}", ip_address_, ip_port_);
    }
    return {};
}

Expected<void> ServerSocketImpl::listen()
{
    // The kernel caps the backlog at net.core.somaxconn.
    if (::listen(fd_, SOMAXCONN) < 0) {
        int err = errno;
        return make_io_error(err, "can't listen on the socket for {}:{}", ip_address_, ip_port_);
    }
    return {};
}


Expected<SocketConnectionData> ServerSocketImpl::accept()
{
    sockaddr_in client_addr;
    socklen_t cli_len = sizeof(client_addr);

    while(true)
    {
        if (closed_) {
            return make_error(ErrorCode::CLOSED, "server socket {}:{} is closed", ip_address_, ip_port_);
        }

        cli_len = sizeof(client_addr);
        int fd = ::accept4(fd_, ptr_cast<sockaddr>(&client_addr), &cli_len, SOCK_CLOEXEC);
        if (fd >= 0) {
            // The peer's address (M-R5: the server's own was reported).
            return SocketConnectionData(fd, IPAddress(client_addr.sin_addr), ntohs(client_addr.sin_port));
        }

        int err = errno;
        if (err == EAGAIN || err == EWOULDBLOCK) {
            fiber_io_message_.wait_for();
        }
        else if (err != EINTR) {
            return make_io_error(err, "can't accept a connection on {}:{}", ip_address_, ip_port_);
        }
    }
}

}}
