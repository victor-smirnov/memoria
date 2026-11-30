
// Copyright 2019-2025 Victor Smirnov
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

// The implementation headers of CowLiteProfile. The profile itself is its
// description, memoria/profiles/defs/cow_lite.hpp.

#include <memoria/profiles/defs/cow_lite.hpp>

#include <memoria/profiles/common/common.hpp>
#include <memoria/profiles/common/block_cow.hpp>
#include <memoria/profiles/common/block_lw_cow.hpp>
#include <memoria/profiles/core_api/core_api_profile.hpp>
#include <memoria/profiles/impl/cow_impl_common.hpp>

#include <memoria/core/container/store.hpp>
#include <memoria/core/tools/uuid.hpp>
#include <memoria/core/tools/uid_64.hpp>
#include <memoria/core/tools/uid_256.hpp>

