
// Copyright 2021 Victor Smirnov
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

#include <memoria/reactor/socket.hpp>
#include <memoria/core/strings/u8_string.hpp>
#include <memoria/core/strings/u8_string_view.hpp>

#include <memoria/core/error.hpp>

#include "ip_address_parse.hpp"

#include <string>
#include <string.h>
#include <iostream>


namespace memoria {
namespace reactor {

Expected<IPAddress> parse_ipv4(U8StringView str)
{
    std::string_view text(str.data(), str.size());
    uint8_t octets[4];
    if (parse_ipv4_octets(text, octets)) {
        return IPAddress(octets, true);
    }
    return make_error(ErrorCode::PARSE_ERROR, "invalid IPv4 address: '{}'", text);
}

Expected<IPAddress> parse_ipv6(U8StringView str) {
    return make_error(
        ErrorCode::UNSUPPORTED, "parsing IPv6 addresses is not implemented: '{}'",
        std::string_view(str.data(), str.size())
    );
}


}}
