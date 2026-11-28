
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

#include <cstring>
#include <type_traits>

namespace memoria {
namespace tools {

template <typename StructT>
StructT make_zeroed()
{
    static_assert(std::is_trivially_default_constructible_v<StructT> && std::is_trivially_copyable_v<StructT>, "Requested zeroed type is not trivial");
    
    StructT result;
    
    std::memset(&result, 0, sizeof(result));
    
    return result;
}



}}
