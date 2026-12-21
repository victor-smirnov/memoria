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

// The initialization of the core containers: the type reflection of each
// container type, and the metadata (block operations, container factories)
// of each instance for each enabled profile. The loops run over the rows MBT
// writes the instantiation files for (memoria/generator/enabled.hpp); the
// metadata functions are defined in those files, so a missing file is a link
// error.

#include <memoria/generator/enabled.hpp>

#include <memoria/api/map/map_api.hpp>
#include <memoria/api/multimap/multimap_api.hpp>
#include <memoria/api/set/set_api.hpp>
#include <memoria/api/vector/vector_api.hpp>

#include <memoria/profiles/impl/cow_lite_profile.hpp>
#include <memoria/profiles/impl/cow_profile.hpp>
#include <memoria/profiles/impl/no_cow_profile.hpp>

#include <memoria/core/reflection/reflection.hpp>

namespace memoria {

void init_core_containers()
{
    template for (constexpr std::meta::info type: generator::instance_types<generator::Group::core>) {
        register_ctr_type_reflection<typename [: type :]>();
    }
    template for (constexpr generator::EnabledInstance i: generator::enabled_instances<generator::Group::core>) {
        InitCtrMetadata<typename [: i.type :], typename [: i.profile :]>();
    }
}

}
