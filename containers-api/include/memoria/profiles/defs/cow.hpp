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

// CowProfile: copy on write, 256-bit random block IDs mapped to file
// positions by a block map (SWMR mapped store, in-memory CoW store).

#pragma once

#include <memoria/profiles/defs/api/core.hpp>
#include <memoria/profiles/defs/service_containers.hpp>

namespace memoria {

template <typename ChildType = void>
class CowProfileT {};

using CowProfile = CowProfileT<>;

}

namespace memoria::profiles::defs {

inline constexpr ProfileDesc cow = derive({
    .name       = "CowProfile",
    .type_hash  = 4863967982592845444ull,
    .tag        = ^^CowProfile,
    .api        = &core_api,
    .cow        = true,
    .block_guid = ^^UID256,
    .block_id   = ^^CowBlockID<UID256>,
    .store      = { .interface = ^^ICowStore },
    .implementation = "memoria/profiles/impl/cow_profile.hpp",
    .service_containers = cow_service_containers,
});

}
