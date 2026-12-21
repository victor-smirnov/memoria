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

#include "linux_fd.hpp"

#include <memoria/reactor/reactor.hpp>

#include <memoria/core/tools/bzero_struct.hpp>

#include <cerrno>

#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <sys/epoll.h>
#include <unistd.h>

namespace memoria::reactor {

Expected<void> set_nonblocking(int fd)
{
    int flags = ::fcntl(fd, F_GETFL, 0);
    if (flags < 0 || ::fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) {
        int err = errno;
        return make_io_error(err, "can't set O_NONBLOCK on fd {}", fd);
    }
    return {};
}

Expected<void> set_tcp_nodelay(int fd)
{
    int on = 1;
    if (::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &on, sizeof(on)) < 0) {
        int err = errno;
        return make_io_error(err, "can't set TCP_NODELAY on fd {}", fd);
    }
    return {};
}

Expected<void> epoll_add(int fd, std::uint32_t events, void* message)
{
    epoll_event event = tools::make_zeroed<epoll_event>();
    event.events = events;
    event.data.ptr = message;

    if (::epoll_ctl(engine().io_poller().epoll_fd(), EPOLL_CTL_ADD, fd, &event) < 0) {
        int err = errno;
        return make_io_error(err, "can't add fd {} to the reactor's epoll set", fd);
    }
    return {};
}

Expected<void> epoll_remove(int fd)
{
    if (::epoll_ctl(engine().io_poller().epoll_fd(), EPOLL_CTL_DEL, fd, nullptr) < 0) {
        int err = errno;
        return make_io_error(err, "can't remove fd {} from the reactor's epoll set", fd);
    }
    return {};
}

Expected<void> close_fd(int fd)
{
    if (::close(fd) < 0) {
        int err = errno;
        return make_io_error(err, "can't close fd {}", fd);
    }
    return {};
}

}
