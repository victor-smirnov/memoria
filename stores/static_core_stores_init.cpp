
// Copyright 2021-2025 Victor Smirnov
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

#include <memoria/memoria_stores.hpp>
#include <memoria/generator/enabled.hpp>

namespace memoria {

void InitMemoriaStoresExplicit() 
{
    init_store_containers();

    // The stores of a profile are compiled only when it is enabled
    // (stores/CMakeLists.txt); a discarded call needs no definition.
    if constexpr (generator::profile_enabled<CowLiteProfile>) {
        InitLiteSWMRStore();
        InitLiteRawSWMRStore();
    }

    if constexpr (generator::profile_enabled<CowProfile>) {
        InitCoWInMemStore();
        InitSWMRStore();
    }

    if constexpr (generator::profile_enabled<NoCowProfile>) {
        InitLMDBStore();
    }
}

}
