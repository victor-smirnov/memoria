

// Copyright 2019 Victor Smirnov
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

#include <memoria/profiles/common/metadata.hpp>

#include <memoria/profiles/impl/no_cow_profile.hpp>
#include <memoria/profiles/impl/cow_lite_profile.hpp>
#include <memoria/profiles/impl/cow_profile.hpp>

namespace memoria {

// The metadata store of every registered profile (memoria/profiles/all.hpp),
// in registry order.
void InitProfileMetadata()
{
    template for (constexpr const profiles::ProfileDesc* p: profiles::registry) {
        using Profile = [: p->tag :];
        typename ProfileMetadataStore<Profile>::Init init_store;
        (void)init_store;
    }
}

}
