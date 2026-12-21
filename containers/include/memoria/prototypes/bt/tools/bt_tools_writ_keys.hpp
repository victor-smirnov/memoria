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

// A container of Writ keys (writ_key_dt.hpp: Map, Set, Multimap) keeps its
// declared key type, an Ordered datatype of the catalog, in the ext data of
// the keys' substream, in branch and leaf nodes.

#include <memoria/core/error.hpp>
#include <memoria/core/tools/writ_keys.hpp>

#include <tuple>

namespace memoria::bt {

template <typename Ctx, typename KeysPath>
struct WritKeyExtData {
    using BranchNodeExtData = typename Ctx::nodes::BranchNodeExtData;
    using LeafNodeExtData = typename Ctx::nodes::LeafNodeExtData;

    static constexpr size_t LeafIdx = Ctx::nodes::LeafNodeSO::template SubstreamIdxByLeafPath<KeysPath>;
    static constexpr size_t BranchIdx = Ctx::nodes::BranchNodeSO::template SubstreamIdxByLeafPath<KeysPath>;

    // The declared type of a new container: refused unless Ordered.
    static Expected<void> configure(const WritKey& key, BranchNodeExtData& branch, LeafNodeExtData& leaf)
    {
        LOGOS_TRY_VOID(writ_key_type(key));
        auto type = DataTypeTraits<WritKey>::describe_type(key);
        std::get<LeafIdx>(leaf) = type;
        std::get<BranchIdx>(branch) = type;
        return {};
    }

    static Expected<const DatatypeDescr*> key_type(const LeafNodeExtData& leaf) {
        return writ_key_type(WritKey(std::get<0>(std::get<LeafIdx>(leaf))));
    }

    // INVALID_ARGUMENT unless `key` is a key image of the declared type.
    static Expected<void> check(const LeafNodeExtData& leaf, WritKeyView key)
    {
        LOGOS_TRY(auto type, key_type(leaf));
        return writ_key_check(*type, key);
    }

    // The batch input of Writ keys (writ_key_input.hpp) converts what the
    // producer appends to the declared type: given it before the producer runs.
    template <typename KeysBuffer>
    static Expected<void> prepare_batch(const LeafNodeExtData& leaf, KeysBuffer& keys)
    {
        LOGOS_TRY(auto type, key_type(leaf));
        keys.set_key_type(type);
        return {};
    }

    // A filled batch: of the declared type.
    template <typename KeysBuffer>
    static Expected<void> check_batch(const LeafNodeExtData& leaf, const KeysBuffer& keys)
    {
        LOGOS_TRY(auto type, key_type(leaf));
        if (keys.size() && keys.key_type() != type) {
            return make_error(ErrorCode::INVALID_ARGUMENT, "WritKey batch input: keys of {}, the container's are {}",
                              keys.key_type() ? keys.key_type()->name : "no type", type->name);
        }
        return {};
    }
};

}
