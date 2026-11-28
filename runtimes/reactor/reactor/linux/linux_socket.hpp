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

#include <memoria/core/construct.hpp>
#include <memoria/core/tools/bzero_struct.hpp>
#include <memoria/reactor/message/fiber_io_message.hpp>
#include <memoria/reactor/linux/linux_socket_impl.hpp>
#include <memoria/reactor/socket.hpp>

#include "linux_io_messages.hpp"


#include <memory>

namespace memoria {
namespace reactor {

// The sockets are made by make_local_shared_init() (core/construct.hpp): their
// epoll registration points at a member, so it is done once the object has
// its final address, inside the constructor. A constructor that fails leaves
// fd_ = -1 or registered_ = false, and the destructor undoes only what was
// done: close() removes the registration and shuts the socket down, then the
// fd is closed.
class SocketImpl {
protected:
    int fd_{-1};
    bool closed_{false};
    bool registered_{false};
public:
    SocketImpl() noexcept = default;
    virtual ~SocketImpl() noexcept {}

    int fd() const {return fd_;}

    [[nodiscard]] virtual Expected<void> close() = 0;
    virtual bool is_closed() const noexcept {return closed_;}

    virtual const IPAddress& address() const = 0;
    virtual uint16_t port() const = 0;
};

class ServerSocketImpl final: public SocketImpl {
    friend struct memoria::Construct;

    IPAddress ip_address_;
    uint16_t  ip_port_;

    sockaddr_in sock_address_{};
    ServerSocketOptions options_;

    SocketIOMessage fiber_io_message_;

    ServerSocketImpl(Error& err, const IPAddress& ip_address, uint16_t ip_port, const ServerSocketOptions& options);

    [[nodiscard]] Expected<void> open();

public:
    virtual ~ServerSocketImpl() noexcept;

    [[nodiscard]] Expected<void> listen();
    [[nodiscard]] Expected<SocketConnectionData> accept();

    virtual const IPAddress& address() const {return ip_address_;}
    virtual uint16_t port() const {return ip_port_;}

    [[nodiscard]] virtual Expected<void> close();
};


class ConnectionImpl {
protected:
    int fd_{-1};
    bool op_closed_{false};
    bool data_closed_{false};
    bool registered_{false};

public:
    ConnectionImpl() noexcept = default;
    virtual ~ConnectionImpl() noexcept {}

    int fd() const {return fd_;}
    [[nodiscard]] virtual Expected<void> close() = 0;
    virtual bool is_closed() const = 0;

    virtual BinaryInputStream input()   = 0;
    virtual BinaryOutputStream output() = 0;
};


class SocketConnectionImpl: public ConnectionImpl {
public:
    SocketConnectionImpl() noexcept = default;

    virtual BinaryInputStream input()   = 0;
    virtual BinaryOutputStream output() = 0;
};



class ServerSocketConnectionImpl final:
        public SocketConnectionImpl,
        public IBinaryInputStream,
        public IBinaryOutputStream,
        public EnableSharedFromThis<ServerSocketConnectionImpl>
{
    friend struct memoria::Construct;

    IPAddress ip_address_;
    uint16_t ip_port_;

    SocketIOMessage fiber_io_message_;

    ServerSocketConnectionImpl(Error& err, SocketConnectionData&& data);

public:
    virtual ~ServerSocketConnectionImpl() noexcept;


    virtual BinaryInputStream input() {
        return BinaryInputStream(StaticPointerCast<IBinaryInputStream>(shared_from_this()));
    }

    virtual BinaryOutputStream output() {
        return BinaryOutputStream(StaticPointerCast<IBinaryOutputStream>(shared_from_this()));
    }

    [[nodiscard]] virtual Expected<size_t> read(uint8_t* data, size_t size);
    [[nodiscard]] virtual Expected<size_t> write(const uint8_t* data, size_t size);

    [[nodiscard]] Expected<size_t> write_(const uint8_t* data, size_t size);

    [[nodiscard]] virtual Expected<void> flush() {return {};}

    [[nodiscard]] virtual Expected<void> close();
    virtual bool is_closed() const {return op_closed_ || fiber_io_message_.connection_closed() || data_closed_;}
};


class ClientSocketConnectionImpl:
        public SocketConnectionImpl,
        public IBinaryInputStream,
        public IBinaryOutputStream,
        public EnableSharedFromThis<ClientSocketImpl>
{
public:
    ClientSocketConnectionImpl() noexcept = default;

    virtual BinaryInputStream input() {
        return BinaryInputStream(StaticPointerCast<IBinaryInputStream>(shared_from_this()));
    }
    virtual BinaryOutputStream output() {
        return BinaryOutputStream(StaticPointerCast<IBinaryOutputStream>(shared_from_this()));
    }
};

class ClientSocketImpl final: public ClientSocketConnectionImpl {
    friend struct memoria::Construct;

    using Base = ClientSocketConnectionImpl;

    IPAddress ip_address_;
    uint16_t ip_port_;

    sockaddr_in sock_address_;

    SocketIOMessage fiber_io_message_;

    ClientSocketImpl(Error& err, const IPAddress& ip_address, uint16_t ip_port);

    [[nodiscard]] Expected<void> open();
    [[nodiscard]] Expected<void> connect();

public:
     virtual ~ClientSocketImpl() noexcept;

     virtual const IPAddress& address() const {return ip_address_;}
     virtual uint16_t port() const {return ip_port_;}

     [[nodiscard]] virtual Expected<size_t> read(uint8_t* data, size_t size);
     [[nodiscard]] virtual Expected<size_t> write(const uint8_t* data, size_t size);

     [[nodiscard]] Expected<size_t> write_(const uint8_t* data, size_t size);

     [[nodiscard]] virtual Expected<void> flush() {return {};}

     [[nodiscard]] virtual Expected<void> close();
     virtual bool is_closed() const {
         return op_closed_ ||
                 fiber_io_message_.connection_closed() ||
                 data_closed_;
     }
};

void InitSockets();
void DestroySockets();

}}
