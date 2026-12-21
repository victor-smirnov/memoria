
// Copyright 2017 Victor Smirnov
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

#include <memoria/core/error.hpp>
#include <memoria/core/error_adapters.hpp>
#include <memoria/core/types.hpp>
#include <memoria/core/tools/uuid.hpp>
#include <memoria/core/memory/memory.hpp>
#include <memoria/core/strings/string.hpp>
#include <memoria/profiles/common/common.hpp>
#include <memoria/core/tools/optional.hpp>
#include <memoria/core/tools/generic_error.hpp>
#include <memoria/core/tools/any_id.hpp>

#include <memoria/core/tools/checks.hpp>

#include <string>
#include <functional>

// A mutation of a container's API. A container of a read-only snapshot
// (SharedCtr, bt::ReadCtr) implements none, and refuses them with this body;
// a writable one (RWSharedCtr) implements all.
#define MEMORIA_READ_ONLY_API { ::memoria::throw_error(::memoria::make_error(::memoria::ErrorCode::REFUSED, "The container is read-only")); }

namespace memoria {



struct IBlockDataEventHandler;

template <typename Profile>
struct CtrBlock;

template <typename Profile>
using CtrBlockPtr = std::shared_ptr<CtrBlock<Profile>>;


// One packed structure in a B-tree node's allocator.
struct PackedStructInfo {
    size_t slot{};              // the allocator slot (element index)
    std::string type;           // the structure's C++ type, demangled
    size_t offset{};            // bytes from the start of the block
    size_t size{};              // bytes the allocator gives the slot
    Optional<size_t> elements;  // the structure's size(), where it has one
    std::string validation;     // why the slot fails load-time validation; empty when it passes
};


// A node of a container's B-tree. It holds the block and the container, so
// reading it and walking to its children does not look the container up again.
template <typename Profile>
struct CtrBlock {

    virtual ~CtrBlock() noexcept = default;

    // The children in child index order; none for a leaf. Reads every child.
    virtual std::vector<CtrBlockPtr<Profile>> children() const = 0;

    // The text dump of the node (TextBlockDumper over generate_data_events()).
    virtual void describe(std::ostream& out) const = 0;

    virtual bool is_leaf() const = 0;
    virtual AnyID block_id() const = 0;

    // The UID in the block's header. Memory store: unique per block version and
    // kept in the store's file (its block ids are memory addresses); SWMR: copied
    // to the new version on copy-on-write, so one UID names the versions of a block
    // across snapshots; LMDB: equal to the block id.
    virtual AnyID block_uid() const = 0;

    // The node's data as an event stream: the dispatch the text dump uses, to
    // any handler.
    virtual void generate_data_events(IBlockDataEventHandler& handler) const = 0;

    virtual bool is_root() const = 0;
    virtual size_t level() const = 0;           // 0 for a leaf
    virtual size_t size_bytes() const = 0;      // the block's memory block size
    virtual AnyID next_leaf_id() const = 0;     // holder empty when not set

    // The child ids in child index order, without reading the children.
    virtual size_t children_count() const = 0;
    virtual void for_each_child_id(const std::function<void (size_t idx, AnyID child_id)>& fn) const = 0;

    // The child at `idx`; throws when there is none or it cannot be read.
    virtual CtrBlockPtr<Profile> child(size_t idx) const = 0;

    // The index of `child_id` among the children; empty when it is not one.
    virtual Optional<size_t> child_index(const AnyID& child_id) const = 0;

    // The non-empty slots of the node's allocator, by slot, each with its
    // validation result. None when the allocator itself fails validation.
    virtual std::vector<PackedStructInfo> packed_structs() const = 0;

    // Load-time validation of the node (docs/error-model.md): its packed
    // allocator, the root metadata and the stream structures. CORRUPT_DATA
    // with the first problem found.
    virtual Expected<void> validate() const = 0;

    // The block's raw bytes (size_bytes() of them), valid while this object lives.
    virtual const void* data() const = 0;
};


// What CtrReferenceable::stats() reports about a container's tree.
struct CtrStats {
    uint64_t size{};        // entries in the container's first stream
    AnyID root_id;          // the root block
    uint64_t height{};      // levels, 1 for a single leaf
    // Counted only when asked: stats(true) walks every node.
    bool has_node_counts{};
    uint64_t branch_nodes{};
    uint64_t leaf_nodes{};
    uint64_t bytes{};       // sum of the nodes' block sizes
};

template <typename Profile>
struct CtrReferenceableBase {

    using CtrID = ApiProfileCtrID<Profile>;

    virtual ~CtrReferenceableBase() noexcept = default;

    virtual bool is_castable_to(uint64_t type_hash) const noexcept  = 0;
    virtual U8String describe_type() const                          = 0;
    virtual U8String describe_datatype() const                      = 0;
    virtual uint64_t type_hash() noexcept                           = 0;

    virtual const std::type_info& api_type_info() const noexcept    = 0;

    virtual void set_new_block_size(int32_t block_size) MEMORIA_READ_ONLY_API
    virtual int32_t get_new_block_size() const                      = 0;

    virtual Optional<U8String> get_ctr_property(U8StringView key) const = 0;
    virtual void set_ctr_property(U8StringView key, U8StringView value) MEMORIA_READ_ONLY_API
    virtual void remove_ctr_property(U8StringView key) MEMORIA_READ_ONLY_API

    virtual size_t ctr_properties() const = 0;
    virtual void for_each_ctr_property(std::function<void (U8StringView, U8StringView)> consumer) const = 0;
    virtual void set_ctr_properties(const std::vector<std::pair<U8String, U8String>>& entries) MEMORIA_READ_ONLY_API

    virtual Optional<CtrID> get_ctr_reference(U8StringView key) const = 0;
    virtual void set_ctr_reference(U8StringView key, const CtrID& value) MEMORIA_READ_ONLY_API
    virtual void remove_ctr_reference(U8StringView key) MEMORIA_READ_ONLY_API
    virtual size_t ctr_references() const = 0;
    virtual void for_each_ctr_reference(std::function<void (U8StringView, const CtrID&)> consumer) const = 0;
    virtual void set_ctr_references(const std::vector<std::pair<U8String, CtrID>>& entries) MEMORIA_READ_ONLY_API
    
    virtual const CtrID& name() const noexcept = 0;

    virtual void drop()    MEMORIA_READ_ONLY_API
    virtual void cleanup() MEMORIA_READ_ONLY_API
    virtual void flush()   MEMORIA_READ_ONLY_API

    virtual void check(const CheckResultConsumerFn& fn) const = 0;

    virtual CtrBlockPtr<Profile> root_block() = 0;

    // A node of this container's tree by its block id. The block is read as it
    // is: nothing checks that it is reachable from this container's root.
    virtual CtrBlockPtr<Profile> find_block(const AnyID& block_id) = 0;

    // Number of levels of the container's tree, 1 for a single leaf.
    virtual size_t tree_height() const = 0;

    // Size, root and height read from the root node; with count_nodes, also
    // the branch and leaf node counts and their bytes, which walks the tree.
    virtual CtrStats stats(bool count_nodes) const = 0;

    virtual void dump_leafs(ApiProfileCtrSizeT<Profile> leafs = -1) = 0;

    // Don't use in an application code
    virtual void internal_detouch_from_store() noexcept = 0;
    virtual void internal_attach_to_store(SnpSharedPtr<IStoreApiBase<Profile>>) noexcept = 0;
    virtual void internal_configure_shared_from_this(SharedPtrHolder*) noexcept = 0;
};

template <typename Profile>
struct CtrReferenceable: CtrReferenceableBase<Profile> {
    virtual CtrSharedPtr<CtrReferenceable<Profile>> shared_self() noexcept = 0;
};

}
