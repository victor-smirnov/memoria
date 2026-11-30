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

// NoCowProfile: a B-tree without copy on write, for stores that do not need
// it (RocksDB) or get it from the layer below (LMDB).

#pragma once

#include <memoria/profiles/defs/api/core.hpp>

namespace memoria {

template <typename ChildType = void>
class NoCowProfileT {};

using NoCowProfile = NoCowProfileT<>;

}

namespace memoria::profiles::defs {

// The type hash was chosen on 2026-11-28, when NoCowProfile had none: the
// first 8 bytes, little-endian, of SHA-256("memoria::NoCowProfile"). No
// store wrote a NoCowProfile hash before (the LMDB store keeps none), so no
// file format depends on an older value. The other profiles' values are
// older literals.
inline constexpr ProfileDesc no_cow = derive({
    .name       = "NoCowProfile",
    .type_hash  = 6127387569382240222ull,
    .tag        = ^^NoCowProfile,
    .api        = &core_api,
    .cow        = false,
    .block_guid = ^^UID256,
    .block_id   = ^^UID256,
    .store      = { .interface = ^^IStore },
    .implementation = "memoria/profiles/impl/no_cow_profile.hpp",
});

}
