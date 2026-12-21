// Copyright 2023 Victor Smirnov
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

#include <memoria/hrpc/hrpc.hpp>

namespace memoria::reactor::hrpc {

using namespace memoria::hrpc;

// An HRPC server over TCP: a session per accepted connection.
class TCPServer: public st::Server {
public:
    // The port the server is bound to (the configured one, or the one the
    // system chose for port 0).
    virtual uint16_t port() const = 0;
};

// Connects to an HRPC server over TCP. ErrorCode::PARSE_ERROR for a host that
// is not an IPv4 address, ErrorCode::IO when the connection fails.
// kb-anchor: runtime.hrpc.open_tcp_session
[[nodiscard]] Expected<PoolSharedPtr<st::Session>> open_tcp_session(
    const TCPClientSocketConfig& cfg,
    const PoolSharedPtr<st::EndpointRepository>& endpoints
);

// A server bound to the configured host and port; listen() starts it.
// kb-anchor: runtime.hrpc.make_tcp_server
[[nodiscard]] Expected<PoolSharedPtr<TCPServer>> make_tcp_server(
    const TCPServerSocketConfig& cfg,
    const PoolSharedPtr<st::EndpointRepository>& endpoints
);


}
