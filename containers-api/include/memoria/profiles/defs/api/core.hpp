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

// CoreApiProfile, the API profile of every implementation profile today.
// The tag type is declared in memoria/core/types.hpp.

#pragma once

#include <memoria/profiles/descriptor.hpp>

namespace memoria::profiles::defs {

inline constexpr ApiProfileDesc core_api {
    .name        = "CoreApiProfile",
    .type_hash   = 594836793845763ull,
    .tag         = ^^CoreApiProfile,
    .snapshot_id = ^^UID256,
    .ctr_id      = ^^UID256,
    .ctr_size    = ^^::uint64_t,
};

}
