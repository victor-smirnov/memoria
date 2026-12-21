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

// CowLiteProfile: copy on write, 64-bit block IDs that are file positions
// (SWMR lite stores, the OLTP store).

#pragma once

#include <memoria/profiles/defs/api/core.hpp>
#include <memoria/profiles/defs/service_containers.hpp>

namespace memoria {

template <typename ChildType = void>
class CowLiteProfileT {};

using CowLiteProfile = CowLiteProfileT<>;

}

namespace memoria::profiles::defs {

inline constexpr ProfileDesc cow_lite = derive({
    .name       = "CowLiteProfile",
    .type_hash  = 348752398579234857ull,
    .tag        = ^^CowLiteProfile,
    .api        = &core_api,
    .cow        = true,
    .block_guid = ^^UID64,
    .block_id   = ^^CowBlockID<UID64>,
    .store      = { .interface = ^^ICowStore },
    .implementation = "memoria/profiles/impl/cow_lite_profile.hpp",
    .service_containers = cow_service_containers,
});

}
