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

#pragma once

// ADR 0062 R12: an IPv4 address read by the parser peg_gen_cpp generates from
// runtimes/reactor/grammars/ip_address.peg in value mode (ip_address_parse.cpp).

#include <cstdint>
#include <string_view>

namespace memoria::reactor {

// False unless the whole text is four dot-separated octets of 1-3 decimal
// digits, each at most 255.
bool parse_ipv4_octets(std::string_view text, uint8_t (&octets)[4]);

}
