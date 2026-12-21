
// Copyright 2011-2025 Victor Smirnov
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

#include <memoria/core/error_adapters.hpp>
#include <memoria/core/types.hpp>

#include <memoria/core/types/typelist.hpp>
#include <memoria/core/tools/reflection.hpp>
#include <memoria/core/tools/assert.hpp>
#include <memoria/core/tools/uuid.hpp>
#include <memoria/core/memory/memory.hpp>

#include <memoria/profiles/common/container_operations.hpp>

#include <memoria/core/container/builder.hpp>
#include <memoria/core/container/ctr_referenceable.hpp>

#include <memoria/profiles/common/common.hpp>

#include <memoria/core/strings/string.hpp>

#include <memoria/core/tools/pair.hpp>
#include <memoria/core/memory/memory.hpp>

#include <memoria/profiles/common/metadata.hpp>

#include <memoria/core/datatypes/traits.hpp>

#include <memoria/api/common/ctr_api.hpp>
#include <memoria/core/tools/generic_error.hpp>

#include <memoria/core/memory/object_pool.hpp>

#include <string>
#include <memory>
#include <unordered_set>
#include <any>

namespace memoria {

template <typename CtrName, typename Allocator, typename Profile> class SharedCtr;
template <typename CtrName, typename Allocator, typename Profile> class RWSharedCtr;

}
