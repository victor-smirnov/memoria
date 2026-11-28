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

#pragma once

// The file descriptor operations the reactor's sockets, pipes and timers
// share. Each failure is ErrorCode::IO with the system's message and the fd;
// the callers add what the fd is for.

#include <memoria/core/error.hpp>

#include <cstdint>

namespace memoria::reactor {

// Sets O_NONBLOCK.
[[nodiscard]] Expected<void> set_nonblocking(int fd);

// Sets TCP_NODELAY on a TCP socket. The reactor's TCP sockets carry
// request/response traffic (HTTP, HRPC), where Nagle's algorithm holds a small
// write back until the previous one is acknowledged.
[[nodiscard]] Expected<void> set_tcp_nodelay(int fd);

// Adds `fd` to the calling reactor's epoll set; events go to `message`
// (epoll_event.data.ptr).
[[nodiscard]] Expected<void> epoll_add(int fd, std::uint32_t events, void* message);

// Takes `fd` out of the calling reactor's epoll set.
[[nodiscard]] Expected<void> epoll_remove(int fd);

// ::close(fd).
[[nodiscard]] Expected<void> close_fd(int fd);

}
