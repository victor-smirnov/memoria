
// Copyright 2015 Victor Smirnov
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
#include <memoria/containers/multimap/multimap_names.hpp>
#include <memoria/containers/multimap/container/multimap_cr_api.hpp>
#include <memoria/containers/multimap/container/multimap_cw_api.hpp>

#include <memoria/containers/multimap/multimap_tools.hpp>

#include <memoria/api/multimap/multimap_api.hpp>

#include <memoria/core/datatypes/traits.hpp>
#include <memoria/core/datatypes/varchars/varchar_dt.hpp>

#include <memoria/containers/multimap/multimap_keys_chunk_impl.hpp>
#include <memoria/containers/multimap/multimap_values_chunk_impl.hpp>

#include <tuple>

namespace memoria::bt::factory {

// Two data streams, keys and values; the layout adds the structure stream
// (the symbol sequence that interleaves them) after them.
template <typename Key, typename Value>
constexpr ContainerSpec ctr_spec<Multimap<Key, Value>> = SpecBuilder(^^Multimap<Key, Value>)
    .param("key", ^^Key)
    .param("value", ^^Value)
    .stream(^^multimap::MMapBranchStructTF)
        .group({^^StreamSize})
        .group({^^typename multimap::MMapKeyStructTF<Key>::Type})
    .stream(^^multimap::MMapBranchStructTF)
        .group({^^StreamSize})
        .group({^^typename multimap::MMapValueStructTF<Value>::Type})
    .structure_stream(^^multimap::MMapBranchStructTF)
    .parts({^^multimap::CtrRApiPart, ^^multimap::CtrWApiPart})
    .api(^^multimap::ReadApi, ^^multimap::WriteApi)
    .build();

}

// Multimap<RowId, Value>: its factory and parts.
#include <memoria/containers/multimap/rowid_multimap.hpp>
