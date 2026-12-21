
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

#pragma once

#include <memoria/core/types.hpp>

#include <memoria/core/packed/tools/packed_stateful_dispatcher.hpp>

#include <memoria/core/packed/tools/packed_dispatcher.hpp>

#include <memoria/core/packed/misc/packed_tuple.hpp>
#include <memoria/core/packed/misc/packed_map.hpp>
#include <memoria/core/packed/misc/packed_empty_struct.hpp>

#include <memoria/prototypes/bt/tools/bt_tools.hpp>

#include <memoria/core/container/ctr_referenceable.hpp>
#include <memoria/core/tools/type_name.hpp>

#include <string>
#include <type_traits>
#include <vector>


namespace memoria {

namespace bt {

// The demangled name of a packed structure type, without the memoria:: prefixes.
template <typename T>
std::string packed_struct_type_name()
{
    std::string s = TypeNameFactory<std::remove_cvref_t<T>>::name().to_std_string();
    std::string out;
    out.reserve(s.size());
    constexpr std::string_view ns = "memoria::";
    for (size_t c = 0; c < s.size();) {
        if (s.compare(c, ns.size(), ns) == 0) {
            c += ns.size();
        }
        else {
            out += s[c++];
        }
    }
    return out;
}

// The packed structure behind a sparse object (its data()), or the object itself.
template <typename SO>
auto packed_struct_type_of(const SO& so)
{
    if constexpr (requires { *so.data(); }) {
        return packed_struct_type_name<decltype(*so.data())>();
    }
    else {
        return packed_struct_type_name<SO>();
    }
}

template <typename SO>
Optional<size_t> packed_struct_elements(const SO& so)
{
    if constexpr (requires { { so.size() } -> std::convertible_to<size_t>; }) {
        return static_cast<size_t>(so.size());
    }
    else {
        return Optional<size_t>{};
    }
}

// The slot's place in the block and the allocator's size for it.
inline PackedStructInfo packed_struct_info(
        const void* block,
        const PackedAllocator* alloc,
        size_t slot,
        std::string type,
        Optional<size_t> elements
)
{
    PackedStructInfo info;
    info.slot = slot;
    info.type = std::move(type);
    info.offset = static_cast<size_t>(alloc->base() + alloc->element_offset(slot) - static_cast<const uint8_t*>(block));
    info.size = alloc->element_size(slot);
    info.elements = elements;
    return info;
}

// The packed structure type behind a sparse object, or the object's type.
template <typename SO>
struct PackedStructOf {
    using Type = std::remove_cvref_t<SO>;
};

template <typename SO>
    requires requires (const SO& so) { *so.data(); }
struct PackedStructOf<SO> {
    using Type = std::remove_cvref_t<decltype(*std::declval<const SO&>().data())>;
};

// The validation message of a slot, empty when the slot validates.
template <typename T>
std::string packed_slot_validation(const PackedAllocator* alloc, size_t slot)
{
    auto res = validate_packed_slot<T>(alloc, slot);
    return res ? std::string{} : to_string(res.error());
}

// Collects the node's stream structures from its stateful dispatcher.
struct DescribePackedStreamsFn {
    template <size_t AllocIdx, size_t Idx, typename Tree>
    void stream(Tree&& tree, const void* block, const PackedAllocator* alloc, std::vector<PackedStructInfo>* out)
    {
        using T = typename PackedStructOf<Tree>::Type;
        std::string validation = packed_slot_validation<T>(alloc, AllocIdx);
        out->push_back(packed_struct_info(block, alloc, AllocIdx, packed_struct_type_of(tree),
                                          validation.empty() ? packed_struct_elements(tree) : Optional<size_t>{}));
        out->back().validation = std::move(validation);
    }
};

template <typename T>
constexpr bool IsPackedEmptyStructV = false;

template <typename Value, PkdSearchType SearchType>
constexpr bool IsPackedEmptyStructV<PackedEmptyStruct<Value, SearchType>> = true;

// Every stream structure of a branch node holds an entry per child (after
// ValidatePackedStreamsFn, so the sizes can be read); a PackedEmptyStruct
// holds none. Stops at the first error.
struct ValidateBranchStreamSizesFn {
    template <size_t AllocIdx, size_t Idx, typename Tree>
    void stream(Tree&& tree, size_t children, Expected<void>* result)
    {
        using T = typename PackedStructOf<Tree>::Type;
        if (*result && !IsPackedEmptyStructV<T>) {
            if constexpr (requires { tree.size(); }) {
                size_t size = static_cast<size_t>(tree.size());
                if (size != children) {
                    *result = make_error(ErrorCode::CORRUPT_DATA,
                        "branch node: slot {} ({}) holds {} entries, the node has {} children", AllocIdx, packed_struct_type_of(tree), size, children
                    );
                }
            }
        }
    }
};

// Stands in for the container when a node is validated without one, at load
// time in a store (IBlockOperations::validate()). Validation does not read the
// extension data; the sparse objects only need somewhere to point.
struct DetachedNodeCtrProbe;

template <typename BranchExtData, typename LeafExtData>
struct DetachedNodeCtr {
    mutable BranchExtData branch_ext_data_{};
    mutable LeafExtData leaf_ext_data_{};

    BranchExtData& branch_node_ext_data() const noexcept { return branch_ext_data_; }
    LeafExtData& leaf_node_ext_data() const noexcept { return leaf_ext_data_; }
};

// Validates the node's stream structures (validate_packed_slot()); stops at
// the first error.
struct ValidatePackedStreamsFn {
    template <size_t AllocIdx, size_t Idx, typename Tree>
    void stream(Tree&& tree, const PackedAllocator* alloc, Expected<void>* result)
    {
        if (*result) {
            using T = typename PackedStructOf<Tree>::Type;
            // Every stream slot holds its structure: a node's layout makes
            // them all, readers take them without a check (M-R3: an empty
            // one was skipped, then read as null).
            *result = validate_packed_slot<T>(alloc, AllocIdx, true);
        }
    }
};

}


template <typename CtrT, typename NodeType_>
class NodeCommonSO {
protected:
    CtrT* ctr_;
    NodeType_* node_;
public:

    using NodeType = NodeType_;

    NodeCommonSO(): ctr_(), node_() {}
    NodeCommonSO(CtrT* ctr, NodeType* node):
        ctr_(ctr), node_(node)
    {}

    NodeType* node() {return node_;}
    const NodeType* node() const {return node_;}

};

}
