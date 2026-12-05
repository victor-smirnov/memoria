
// Copyright 2014 Victor Smirnov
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

#include <memoria/containers/sequence/sequence_cr_api.hpp>
#include <memoria/containers/sequence/sequence_cw_api.hpp>

#include <memoria/containers/sequence/sequence_chunk_impl.hpp>

#include <memoria/prototypes/bt/bt_factory.hpp>

#include <memoria/core/packed/packed.hpp>

#include <memoria/core/strings/string.hpp>
#include <memoria/core/strings/string_codec.hpp>
#include <memoria/core/bytes/bytes_codec.hpp>

#include <memoria/core/tools/uuid.hpp>

#include <memoria/api/sequence/sequence_api.hpp>

namespace memoria::bt::factory {

// Sequence's symbol index block, as the structure stream's
// (ContainerSpec::structure_index_block): the bytes of runs per bit of a
// symbol one index row covers.
inline constexpr size_t SequenceIndexBlock = DefaultStructureIndexBlock;

template <size_t AlphabetSize>
constexpr ContainerSpec ctr_spec<Sequence<AlphabetSize>> = SpecBuilder(^^Sequence<AlphabetSize>)
    .param("alphabet_size", std::meta::reflect_constant(AlphabetSize))
    .stream(^^bt::DefaultBranchStructTF)
        .group({^^StreamSize})
        .group({^^PkdSSRLESeqT<AlphabetSize, SequenceIndexBlock, true>})
    .parts({^^sequence::CtrRApiPart, ^^sequence::CtrWApiPart})
    .api(^^sequence::ReadApi, ^^sequence::WriteApi)
    .build();

}

