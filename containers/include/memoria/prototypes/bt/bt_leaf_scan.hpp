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

#include <cstdint>

namespace memoria::bt {

// What a leaf scan (FindPart::ctr_scan_leaves, bt_c_find.hpp) does after a
// leaf: on to the next leaf, stop, or skip to a global position of the
// scan's stream.
struct LeafScanStep {
    enum class Kind {next, stop, skip};
    Kind kind{Kind::next};
    uint64_t target{};

    static LeafScanStep go_on() noexcept { return {}; }
    static LeafScanStep stop() noexcept { return {Kind::stop, {}}; }
    static LeafScanStep skip_to(uint64_t target) noexcept { return {Kind::skip, target}; }
};

}
