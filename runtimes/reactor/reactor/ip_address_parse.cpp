// Copyright 2026 Victor Smirnov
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

#include "ip_address_parse.hpp"

#include "ip_address_parser.hpp"

#include <optional>

namespace memoria::reactor {

bool parse_ipv4_octets(std::string_view text, uint8_t (&octets)[4])
{
    ip_grammar::IpAddressParser p(text);
    std::optional<uint32_t> addr = p.parse_ipv4();
    if (!addr || !p.at_eof()) return false;
    for (int i = 0; i < 4; i++) {
        octets[i] = uint8_t(*addr >> (24 - 8 * i));
    }
    return true;
}

}
