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


#include "linux_socket.hpp"

namespace memoria {
namespace reactor {


Expected<ServerSocket> ServerSocket::create(const IPAddress& ip_address, uint16_t ip_port)
{
    return create(ip_address, ip_port, ServerSocketOptions{});
}

Expected<ServerSocket> ServerSocket::create(const IPAddress& ip_address, uint16_t ip_port, const ServerSocketOptions& options)
{
    LOGOS_TRY(auto impl, make_local_shared_init<ServerSocketImpl>(ip_address, ip_port, options));
    return ServerSocket(std::move(impl));
}

Expected<void> ServerSocket::listen() {
    return this->ptr_->listen();
}

Expected<SocketConnectionData> ServerSocket::accept() {
    return this->ptr_->accept();
}

int ServerSocket::fd() const {
    return ptr_->fd();
}

Expected<void> ServerSocket::close() {
    return ptr_->close();
}

bool ServerSocket::is_closed() {
    return ptr_->is_closed();
}

uint16_t ServerSocket::port() const {
    return ptr_->port();
}

const IPAddress& ServerSocket::address() const {
    return ptr_->address();
}

Expected<ServerSocketConnection> ServerSocketConnection::create(SocketConnectionData&& data)
{
    LOGOS_TRY(auto impl, make_local_shared_init<ServerSocketConnectionImpl>(std::move(data)));
    return ServerSocketConnection(std::move(impl));
}


int ServerSocketConnection::fd() const {
    return ptr_->fd();
}

Expected<void> ServerSocketConnection::close() {
    return ptr_->close();
}

bool ServerSocketConnection::is_closed() {
    return ptr_->is_closed();
}


BinaryInputStream ServerSocketConnection::input() {
    return this->ptr_->input();
}

BinaryOutputStream ServerSocketConnection::output() {
    return this->ptr_->output();
}



ServerSocketConnection::operator SocketConnection() const {
    return SocketConnection(StaticPointerCast<SocketConnectionImpl>(ptr_));
}



Expected<ClientSocket> ClientSocket::create(const IPAddress& ip_address, uint16_t ip_port)
{
    LOGOS_TRY(auto impl, make_local_shared_init<ClientSocketImpl>(ip_address, ip_port));
    return ClientSocket(std::move(impl));
}

BinaryInputStream ClientSocket::input() {
    return this->ptr_->input();
}

BinaryOutputStream ClientSocket::output() {
    return this->ptr_->output();
}

Expected<void> ClientSocket::close() {
    return this->ptr_->close();
}

bool ClientSocket::is_closed() {
    return ptr_->is_closed();
}


void InitSockets() {}
void DestroySockets() {}


}}
