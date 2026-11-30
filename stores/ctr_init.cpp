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

// The initialization of the stores' service containers: the instances the
// enabled profiles' rules make (memoria/profiles/defs/service_containers.hpp),
// as containers/ctr_init.cpp does for the core instances.

#include <memoria/generator/enabled.hpp>

#include <memoria/api/allocation_map/allocation_map_api.hpp>
#include <memoria/api/map/map_api.hpp>
#include <memoria/api/sequence/sequence_api.hpp>

#include <memoria/store/swmr/common/swmr_store_datatypes.hpp>

#include <memoria/profiles/impl/cow_lite_profile.hpp>
#include <memoria/profiles/impl/cow_profile.hpp>
#include <memoria/profiles/impl/no_cow_profile.hpp>

#include <memoria/core/reflection/reflection.hpp>

namespace memoria {

void init_store_containers()
{
    template for (constexpr std::meta::info type: generator::instance_types<generator::Group::store>) {
        register_ctr_type_reflection<typename [: type :]>();
    }
    template for (constexpr generator::EnabledInstance i: generator::enabled_instances<generator::Group::store>) {
        InitCtrMetadata<typename [: i.type :], typename [: i.profile :]>();
    }
}

}
