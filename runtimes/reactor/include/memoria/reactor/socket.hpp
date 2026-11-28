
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

#pragma once

#include <memoria/reactor/linux/linux_socket_impl.hpp>

#include <memoria/core/tools/pimpl_base.hpp>
#include <memoria/core/tools/iostreams.hpp>

#include <string>

namespace memoria {
namespace reactor {

class SocketImpl;
class ServerSocketImpl;
class ClientSocketImpl;
class ConnectionImpl;
class SocketConnectionImpl;
class DummySocketImpl;

class ServerSocketConnectionImpl;
class ClientSocketConnectionImpl;

class ServerSocketConnection;
class Socket;
class ServerSocket;
class ClientSocket;


// Options of a listening socket, set before it is bound.
struct ServerSocketOptions {
    // SO_REUSEPORT: several sockets, one per reactor CPU, bind the same
    // address and port, and the kernel spreads new connections over them.
    bool reuse_port{false};
};

// The sockets of the calling thread's reactor. A failed system call is an
// error, ErrorCode::IO with the system's message and the address; a peer
// that closed the connection reads and writes 0 bytes.
class ServerSocket final : public PimplBase<ServerSocketImpl>  {
    using Base = PimplBase<ServerSocketImpl>;
public:
    MMA_PIMPL_DECLARE_DEFAULT_FUNCTIONS(ServerSocket)

    // A socket bound to the address and port (0: a free port, see port()).
    // Only IPv4 addresses: ErrorCode::UNSUPPORTED otherwise.
    [[nodiscard]] static Expected<ServerSocket> create(const IPAddress& ip_address, uint16_t ip_port);
    [[nodiscard]] static Expected<ServerSocket> create(const IPAddress& ip_address, uint16_t ip_port, const ServerSocketOptions& options);

    [[nodiscard]] Expected<void> listen();
    int fd() const;
    [[nodiscard]] Expected<void> close();
    bool is_closed();

    uint16_t port() const;
    const IPAddress& address() const;

    // Blocks the calling fiber until a client connects.
    [[nodiscard]] Expected<SocketConnectionData> accept();
};

class SocketConnection final: public PimplBase<SocketConnectionImpl> {
    using Base = PimplBase<SocketConnectionImpl>;
public:
    MMA_PIMPL_DECLARE_DEFAULT_FUNCTIONS(SocketConnection)

    BinaryInputStream input();
    BinaryOutputStream output();

    [[nodiscard]] Expected<void> close();
    bool is_closed();

    template <typename T> T cast_to() const;
};


class ServerSocketConnection final : public PimplBase<ServerSocketConnectionImpl> {
    using Base = PimplBase<ServerSocketConnectionImpl>;
public:
    using typename Base::PtrType;

    MMA_PIMPL_DECLARE_DEFAULT_FUNCTIONS(ServerSocketConnection)

    // The connection of an accepted socket; takes its fd.
    [[nodiscard]] static Expected<ServerSocketConnection> create(SocketConnectionData&& data);

    int fd() const;

    BinaryInputStream  input();
    BinaryOutputStream output();

    [[nodiscard]] Expected<void> close();
    bool is_closed();

    operator SocketConnection() const;

    template <typename T> T cast_to() const;
};


class ClientSocket final : public PimplBase<ClientSocketImpl> {
    using Base = PimplBase<ClientSocketImpl>;
public:
    MMA_PIMPL_DECLARE_DEFAULT_FUNCTIONS(ClientSocket)

    // Connects to the address and port; blocks the calling fiber until the
    // connection is made. Only IPv4 addresses.
    [[nodiscard]] static Expected<ClientSocket> create(const IPAddress& ip_address, uint16_t ip_port);

    BinaryInputStream  input();
    BinaryOutputStream output();

    [[nodiscard]] Expected<void> close();
    bool is_closed();
};

// ErrorCode::PARSE_ERROR for a text that is not an IPv4 address.
[[nodiscard]] Expected<IPAddress> parse_ipv4(U8StringView str);

// ErrorCode::UNSUPPORTED: not implemented.
[[nodiscard]] Expected<IPAddress> parse_ipv6(U8StringView str);

void InitSockets();
void DestroySockets();

}}
