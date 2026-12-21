
// Copyright 2015-2025 Victor Smirnov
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
#include <iostream>

namespace memoria {
namespace bt {

// The entry of IteratorBranchNodeEntry for a branch struct: index ranges,
// which no container uses, would put their prefixes here.
template <typename T>
struct EmptyVector {
    static const int32_t To     = 0;
    static const int32_t From   = 0;

    bool operator==(const EmptyVector<T>&) const {
        return true;
    }

    bool operator!=(const EmptyVector<T>&) const {
        return false;
    }
};

template <typename T>
std::ostream& operator<<(std::ostream& out, const EmptyVector<T>& v) {
    out<<"EmptyVector<>";
    return out;
}


}}
