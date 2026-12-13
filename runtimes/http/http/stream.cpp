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

#include <memoria/http/stream.hpp>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>

#include <cerrno>

namespace memoria::http {

namespace {

std::string peer_of(int fd)
{
    sockaddr_storage addr{};
    socklen_t len = sizeof(addr);
    if (::getpeername(fd, reinterpret_cast<sockaddr*>(&addr), &len) < 0) {
        return fmt::format("tcp fd {}", fd);
    }
    char text[INET6_ADDRSTRLEN]{};
    if (addr.ss_family == AF_INET) {
        auto* a = reinterpret_cast<sockaddr_in*>(&addr);
        inet_ntop(AF_INET, &a->sin_addr, text, sizeof(text));
        return fmt::format("tcp {}:{}", text, ntohs(a->sin_port));
    }
    if (addr.ss_family == AF_INET6) {
        auto* a = reinterpret_cast<sockaddr_in6*>(&addr);
        inet_ntop(AF_INET6, &a->sin6_addr, text, sizeof(text));
        return fmt::format("tcp [{}]:{}", text, ntohs(a->sin6_port));
    }
    return fmt::format("tcp fd {}", fd);
}

}

TcpStream::TcpStream(reactor::ServerSocketConnection conn, std::string peer):
    socket_(conn),
    in_(conn.input()),
    out_(conn.output()),
    peer_(std::move(peer)),
    fd_(conn.fd())
{}

TcpStream::TcpStream(reactor::ClientSocket socket, std::string peer):
    socket_(socket),
    in_(socket.input()),
    out_(socket.output()),
    peer_(std::move(peer))
{}

TcpStream::~TcpStream() noexcept {
    abort();
}

std::unique_ptr<TcpStream> TcpStream::accepted(reactor::ServerSocketConnection conn)
{
    std::string peer = peer_of(conn.fd());
    return std::unique_ptr<TcpStream>(new TcpStream(std::move(conn), std::move(peer)));
}

Expected<std::unique_ptr<TcpStream>> TcpStream::connect(const reactor::IPAddress& address, uint16_t port)
{
    MEMORIA_TRY_CONTEXT(auto socket, reactor::ClientSocket::create(address, port), "connecting to {}:{}", address, port);
    return std::unique_ptr<TcpStream>(new TcpStream(std::move(socket), fmt::format("tcp {}:{}", address, port)));
}

Expected<std::size_t> TcpStream::read(uint8_t* data, std::size_t size)
{
    if (aborted_) {
        return std::size_t{0};
    }
    MEMORIA_TRY_CONTEXT(std::size_t n, in_.read(data, size), "reading from {}", peer_);
    return n;
}

Expected<void> TcpStream::write(const uint8_t* data, std::size_t size)
{
    if (aborted_ || write_shut_) {
        return make_error(ErrorCode::CLOSED, "writing to {}: the connection is closed", peer_);
    }
    MEMORIA_TRY_CONTEXT(std::size_t n, out_.write_fully(data, size), "writing to {}", peer_);
    if (n < size) {
        return make_error(ErrorCode::CLOSED, "writing to {}: the peer closed the connection", peer_);
    }
    return {};
}

Expected<void> TcpStream::shutdown()
{
    if (write_shut_ || aborted_) {
        return {};
    }
    write_shut_ = true;
    if (fd_ >= 0 && ::shutdown(fd_, SHUT_WR) < 0)
    {
        int err = errno;
        if (err != ENOTCONN) {
            return make_io_error(err, "can't shut down the output of {}", peer_);
        }
    }
    return {};
}

bool TcpStream::peer_gone() const noexcept
{
    if (fd_ < 0 || aborted_) return false;
    pollfd p{fd_, POLLRDHUP, 0};
    return ::poll(&p, 1, 0) == 1 && (p.revents & (POLLRDHUP | POLLHUP | POLLERR)) != 0;
}

void TcpStream::abort() noexcept
{
    if (aborted_) {
        return;
    }
    aborted_ = true;
    // The socket's close() removes it from epoll, shuts it down and wakes
    // its waiters; an error there leaves nothing to do for the caller.
    std::visit([](auto& socket) { (void)socket.close(); }, socket_);
}

}
