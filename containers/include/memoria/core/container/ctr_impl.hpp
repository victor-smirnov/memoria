
// Copyright 2017-2025 Victor Smirnov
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

#include <memoria/core/types.hpp>
#include <memoria/core/container/container.hpp>

#include <memoria/api/common/ctr_api.hpp>
#include <memoria/prototypes/bt/factory/assembly.hpp>

#include <memory>

namespace memoria {

// The read-only and the writable container of CtrName for Profile, as the
// stores create them (bt::ReadCtr and bt::WriteCtr, prototypes/bt/factory).
template <typename CtrName, typename ROAllocator, typename Profile>
class SharedCtr: public bt::ReadCtr<bt::Ctx<Profile, CtrName>> {
    using Base = bt::ReadCtr<bt::Ctx<Profile, CtrName>>;
    static_assert(sizeof(bt::ReadChecks<bt::Ctx<Profile, CtrName>>) > 0);   // the checks of the assembly
public:

    SharedCtr(const SharedCtr&) = delete;
    SharedCtr(SharedCtr&&) = delete;

    SharedCtr(
            const SnpSharedPtr<ROAllocator>& allocator,
            const ProfileSharedBlockConstPtr<Profile>& root_block
    ):
        Base(allocator, root_block)
    {}

    SharedCtr(
            ROAllocator* allocator,
            const ProfileSharedBlockConstPtr<Profile>& root_block
    ):
        Base(allocator, root_block)
    {}
};

template <typename CtrName, typename ROAllocator, typename Profile>
class RWSharedCtr: public bt::WriteCtr<bt::Ctx<Profile, CtrName>> {
    using Base = bt::WriteCtr<bt::Ctx<Profile, CtrName>>;
    static_assert(sizeof(bt::WriteChecks<bt::Ctx<Profile, CtrName>>) > 0);  // the checks of the assembly
public:
    RWSharedCtr(const RWSharedCtr&) = delete;
    RWSharedCtr(RWSharedCtr&&) = delete;

    RWSharedCtr(
            const SnpSharedPtr<ROAllocator>& allocator,
            const ProfileCtrID<Profile>& name,
            CtrName type_decl
    ):
        Base(allocator, name, type_decl)
    {}

    RWSharedCtr(
            const SnpSharedPtr<ROAllocator>& allocator,
            const ProfileSharedBlockConstPtr<Profile>& root_block
    ):
        Base(allocator, root_block)
    {}

    RWSharedCtr(
            ROAllocator* allocator,
            const ProfileSharedBlockConstPtr<Profile>& root_block
    ):
        Base(allocator, root_block)
    {}
};

}
