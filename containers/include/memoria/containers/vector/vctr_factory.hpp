
// Copyright 2013-2025 Victor Smirnov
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

#include <memoria/prototypes/bt/bt_factory.hpp>

#include <memoria/containers/vector/vctr_tools.hpp>
#include <memoria/containers/vector/vctr_names.hpp>
#include <memoria/containers/vector/vector_api_impl.hpp>

#include <memoria/containers/vector/container/vctr_cr_api.hpp>
#include <memoria/containers/vector/container/vctr_cw_api.hpp>

#include <memoria/containers/collection/collection_cr_api.hpp>
#include <memoria/containers/collection/collection_cw_api.hpp>

#include <memoria/containers/vector/vctr_names.hpp>

#include <memoria/core/packed/packed.hpp>

#include <memoria/api/vector/vector_api.hpp>

#include <memoria/core/datatypes/traits.hpp>
#include <memoria/core/datatypes/varchars/varchar_dt.hpp>

namespace memoria::bt::factory {

template <typename Value>
constexpr ContainerSpec ctr_spec<Vector<Value>> = SpecBuilder(^^Vector<Value>)
    .param("value", ^^Value)
    .param("key", ^^Value)    // the key of the collection parts
    .stream(^^bt::DefaultBranchStructTF)
        .group({^^StreamSize})
        .group({^^typename mvector::VectorValueStructTF<Value>::Type})
    .parts({^^collection::CtrApiRPart, ^^mvector::CtrApiRPart, ^^collection::CtrApiWPart, ^^mvector::CtrApiWPart})
    .api(^^mvector::ReadApi, ^^mvector::WriteApi)
    .build();

}

