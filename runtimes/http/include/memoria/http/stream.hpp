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

// The byte stream of one connection (docs/http-design.md): plain TCP, or TLS
// over TCP. HTTP/1.1 runs over either; HTTP/2 will too.
//
// A stream belongs to the reactor thread that made it. Reads and writes block
// the calling fiber, not the thread. One fiber may read while another writes
// (HTTP/2's reader and writer fibers); two fibers must not read at once, nor
// two write at once.

#include <memoria/core/error.hpp>
#include <memoria/reactor/socket.hpp>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <variant>

namespace memoria::http {

class TcpStream;

class Stream {
public:
    virtual ~Stream() noexcept = default;

    // Up to `size` bytes, blocking the fiber until some arrive; 0 at the
    // orderly end of the peer's data (for TLS: its close_notify).
    [[nodiscard]] virtual Expected<std::size_t> read(uint8_t* data, std::size_t size) = 0;

    // Writes all `size` bytes or fails; a stream may buffer them until
    // flush(). ErrorCode::CLOSED if the connection is gone.
    [[nodiscard]] virtual Expected<void> write(const uint8_t* data, std::size_t size) = 0;

    // Sends what write() buffered, blocking the fiber while the socket's send
    // buffer is full.
    [[nodiscard]] virtual Expected<void> flush() = 0;

    // Ends this side's output: TLS sends close_notify, then the TCP side
    // sends FIN. Reading on the TCP level still works (a lingering close
    // reads and drops what the peer still sends).
    [[nodiscard]] virtual Expected<void> shutdown() = 0;

    // Closes the socket at once. A fiber blocked in read() or write() wakes
    // and sees the end of the stream. Safe from any fiber of the thread, and
    // more than once.
    virtual void abort() noexcept = 0;

    virtual TcpStream& tcp() noexcept = 0;

    // The other side, for messages: "tcp 127.0.0.1:41234".
    virtual std::string_view peer() const noexcept = 0;

    [[nodiscard]] Expected<void> write(std::string_view text) {
        return write(reinterpret_cast<const uint8_t*>(text.data()), text.size());
    }
};


// A reactor TCP connection: an accepted one or a client's.
class TcpStream final: public Stream {
    std::variant<reactor::ServerSocketConnection, reactor::ClientSocket> socket_;
    BinaryInputStream in_;
    BinaryOutputStream out_;
    std::string peer_;
    int fd_{-1};            // accepted connections only: the reactor's client socket hides it
    bool aborted_{false};
    bool write_shut_{false};

    TcpStream(reactor::ServerSocketConnection conn, std::string peer);
    TcpStream(reactor::ClientSocket socket, std::string peer);

public:
    ~TcpStream() noexcept override;

    // Takes an accepted connection.
    static std::unique_ptr<TcpStream> accepted(reactor::ServerSocketConnection conn);

    // Connects, blocking the fiber.
    [[nodiscard]] static Expected<std::unique_ptr<TcpStream>> connect(const reactor::IPAddress& address, uint16_t port);

    [[nodiscard]] Expected<std::size_t> read(uint8_t* data, std::size_t size) override;
    [[nodiscard]] Expected<void> write(const uint8_t* data, std::size_t size) override;
    [[nodiscard]] Expected<void> flush() override {return {};}
    [[nodiscard]] Expected<void> shutdown() override;
    void abort() noexcept override;

    TcpStream& tcp() noexcept override {return *this;}
    std::string_view peer() const noexcept override {return peer_;}

    using Stream::write;

    bool is_aborted() const noexcept {return aborted_;}

    // The peer closed its side or the connection is gone (POLLRDHUP, POLLHUP,
    // POLLERR; PostgreSQL's pq_check_connection), the bytes it sent before
    // still readable. Accepted connections only (a client's socket: false).
    bool peer_gone() const noexcept;
};

}
