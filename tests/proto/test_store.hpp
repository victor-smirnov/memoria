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

// TestSnapshot: the least store a container of CowProfile runs on, for tests
// of the containers' error paths (docs/error-model.md). One writable
// snapshot, no history: no commits, no branches. Blocks live in the heap,
// counted as the memory store counts them (a block's references: its
// parent's or the root map's, and one per handle). Roots are in a std::map.
//
// Faults: a read of a block (getBlock()) fails when on_read says so, and
// with reserves_space set, mutations reserve their blocks (reserve_blocks())
// and fail when on_reserve says so. With none set it behaves as the memory
// store's writable snapshot.

#include <memoria/core/container/store.hpp>
#include <memoria/core/container/ctr_instance_pool.hpp>
#include <memoria/core/memory/malloc.hpp>
#include <memoria/profiles/common/container_operations.hpp>
#include <memoria/profiles/common/metadata.hpp>
#include <memoria/profiles/impl/cow_profile.hpp>

#include <functional>
#include <map>
#include <memory>
#include <unordered_map>

namespace memoria::proto::test {

class TestSnapshot final:
        public ProfileStoreType<CowProfile>,
        public SnpSharedFromThis<TestSnapshot>
{
public:
    using Profile     = CowProfile;
    using Base        = ProfileStoreType<Profile>;
    using ApiProfileT = ApiProfile<Profile>;

    using typename Base::CtrID;
    using typename Base::BlockID;
    using typename Base::BlockType;
    using typename Base::SnapshotID;
    using typename Base::Shared;
    using typename Base::SharedBlockPtr;
    using typename Base::SharedBlockConstPtr;

    using CtrPtr = CtrSharedPtr<CtrReferenceable<ApiProfileT>>;

    // Faults, by default none.
    std::function<Expected<void> (const BlockID&)> on_read;
    bool reserves_space_{false};
    std::function<Expected<void> (const CtrID&, uint64_t blocks, int32_t block_size)> on_reserve;

    // The largest block (0: the default) and the blocks the store counts
    // as allocated (none set: every block it has).
    int32_t max_block_size_{};

    // An inactive snapshot (as a committed one): containers are created
    // read-only and refuse changes.
    bool active_{true};
    std::function<bool (const BlockID&)> allocated;

    // What the store saw: reads and reservations.
    uint64_t reads{};
    uint64_t reserved_blocks{};

private:
    std::unordered_map<BlockID, BlockType*> blocks_;
    std::map<CtrID, BlockID> roots_;
    std::shared_ptr<CtrInstancePool<Profile>> instance_pool_ = std::make_shared<CtrInstancePool<Profile>>();
    mutable ObjectPools object_pools_;
    SnapshotID id_ = profiles::make_random_snapshot_id<Profile>();
    bool failed_{false};

public:
    ~TestSnapshot() noexcept override
    {
        // The instances hold their roots' handles: they go first.
        instance_pool_.reset();
        for (auto& [id, block]: blocks_) {
            ::free(block);
        }
    }

    // The number of blocks alive: a test of a failed mutation expects no
    // more than it had.
    size_t blocks() const { return blocks_.size(); }

    bool is_failed() const { return failed_; }

    CtrPtr create(const TypeSignature& decl, const CtrID& ctr_id)
    {
        // A name in use: the container refuses it (CONFLICT).
        auto factory = ProfileMetadata<Profile>::local()->get_container_factories(decl.name());
        auto instance = factory->create_ctr_instance(self_ptr(), ctr_id, decl, active_);
        return instance_pool_->put_new_instance(ctr_id, std::move(instance));
    }

    // IStoreBase

    Expected<BlockID> getRootID(const CtrID& ctr_id) override
    {
        auto ii = roots_.find(ctr_id);
        return ii != roots_.end() ? ii->second : BlockID{};
    }

    Expected<void> setRoot(const CtrID& ctr_id, const BlockID& root) override
    {
        std::optional<BlockID> prev;
        if (auto ii = roots_.find(ctr_id); ii != roots_.end()) {
            prev = ii->second;
        }
        if (root.is_set()) {
            LOGOS_TRY(auto block, block_of(root));
            block->ref_block(1);
            roots_[ctr_id] = root;
        }
        else {
            roots_.erase(ctr_id);
        }
        if (prev) {
            return unref_block(*prev);
        }
        return {};
    }

    Expected<bool> hasRoot(const CtrID& ctr_id) override {
        return roots_.contains(ctr_id);
    }

    CtrID createCtrName() override {
        return profiles::make_random_ctr_id<Profile>();
    }

    Expected<SharedBlockConstPtr> getBlock(const BlockID& id) override
    {
        reads++;
        if (on_read) {
            LOGOS_TRY_VOID(on_read(id));
        }
        if (!id.is_set()) {
            return SharedBlockConstPtr{};
        }
        LOGOS_TRY(auto block, block_of(id));
        block->ref_block(1);
        return SharedBlockConstPtr{handle(block)};
    }

    Expected<SharedBlockPtr> createBlock(int32_t initial_size, const CtrID&) override
    {
        LOGOS_TRY_VOID(check_updates_allowed());
        if (initial_size == -1) {
            initial_size = DEFAULT_BLOCK_SIZE;
        }
        auto* buf = static_cast<uint8_t*>(::calloc(1, static_cast<size_t>(initial_size)));
        BlockType* p = new (buf) BlockType(newId());
        return SharedBlockPtr{register_block(p, initial_size)};
    }

    Expected<SharedBlockPtr> cloneBlock(const SharedBlockConstPtr& block, const CtrID&) override
    {
        LOGOS_TRY_VOID(check_updates_allowed());
        const int32_t size = block->memory_block_size();
        auto* buf = static_cast<uint8_t*>(::malloc(static_cast<size_t>(size)));
        std::memcpy(buf, block.block(), static_cast<size_t>(size));
        BlockType* p = reinterpret_cast<BlockType*>(buf);
        p->id() = newId();
        return SharedBlockPtr{register_block(p, size)};
    }

    Expected<void> reserve_blocks(const CtrID& ctr_id, uint64_t blocks, int32_t block_size) override
    {
        LOGOS_TRY_VOID(check_updates_allowed());
        reserved_blocks += blocks;
        if (on_reserve) {
            return on_reserve(ctr_id, blocks, block_size);
        }
        return {};
    }

    bool reserves_space() const noexcept override {
        return reserves_space_;
    }

    void mark_failed(const Error&) noexcept override {
        failed_ = true;
    }

    BlockID newId() override {
        return BlockID{UID256::make_random()};
    }

    SnapshotID snaphsot_Id() const override {
        return id_;
    }

    void* allocateMemory(size_t size) override {
        return ::malloc(size);
    }

    void freeMemory(void* ptr) noexcept override {
        ::free(ptr);
    }

    bool isActive() const override {
        return active_;
    }

    void flush_open_containers() override {}

    void on_ctr_drop(const CtrID& ctr_id) override {
        instance_pool_->remove(ctr_id);
    }

    CtrPtr find(const CtrID& ctr_id) override
    {
        auto ii = roots_.find(ctr_id);
        if (ii == roots_.end()) {
            return CtrPtr{};
        }
        auto ptr = instance_pool_->get(ctr_id, self_ptr());
        if (ptr) {
            return ptr;
        }
        auto root = value_or_throw(getBlock(ii->second));
        auto& ops = ProfileMetadata<Profile>::local()->get_container_operations(root->ctr_type_hash());
        return instance_pool_->put_new_instance(ctr_id, ops->create_ctr_instance(self_ptr(), root, true));
    }

    CtrPtr from_root_id(const BlockID& root_id) override
    {
        auto root = value_or_throw(getBlock(root_id));
        auto& ops = ProfileMetadata<Profile>::local()->get_container_operations(root->ctr_type_hash());
        return find(ops->get_ctr_id(root));
    }

    void check(const CheckResultConsumerFn& consumer) override
    {
        for (auto& [name, root_id]: roots_) {
            auto root = value_or_throw(getBlock(root_id));
            auto& ops = ProfileMetadata<Profile>::local()->get_container_operations(root->ctr_type_hash());
            ops->check(name, self_ptr(), consumer);
        }
    }

    void check_storage(SharedBlockConstPtr, const CheckResultConsumerFn&) override {}

    void walkContainers(ContainerWalker<Profile>* walker, const char*) override
    {
        for (auto& [name, root_id]: roots_) {
            auto root = value_or_throw(getBlock(root_id));
            auto& ops = ProfileMetadata<Profile>::local()->get_container_operations(root->ctr_type_hash());
            ops->walk(name, self_ptr(), walker);
        }
    }

    bool drop_ctr(const CtrID& ctr_id) override
    {
        auto ii = roots_.find(ctr_id);
        if (ii == roots_.end()) {
            return false;
        }
        value_or_throw(setRoot(ctr_id, BlockID{}));
        on_ctr_drop(ctr_id);
        return true;
    }

    U8String ctr_type_name(const CtrID& ctr_id) override
    {
        auto root = value_or_throw(getBlock(roots_.at(ctr_id)));
        return ProfileMetadata<Profile>::local()->get_container_operations(root->ctr_type_hash())->ctr_type_name();
    }

    ObjectPools& object_pools() const override {
        return object_pools_;
    }

    void start_no_reentry(const CtrID&) override {}
    void finish_no_reentry(const CtrID&) noexcept override {}

    bool is_allocated(const BlockID& id) override {
        return allocated ? allocated(id) : blocks_.contains(id);
    }

    int32_t max_block_size() const noexcept override {
        return max_block_size_ ? max_block_size_ : Base::max_block_size();
    }

    // ICowStore

    SnpSharedPtr<ICowStore<Profile>> self_ptr() override {
        return this->shared_from_this();
    }

    Expected<void> ref_block(const BlockID& id) override
    {
        LOGOS_TRY(auto block, block_of(id));
        block->ref_block(1);
        return {};
    }

    Expected<void> unref_block(const BlockID& id) override
    {
        LOGOS_TRY(auto block, block_of(id));
        if (block->unref_block()) {
            free_block(block);
        }
        return {};
    }

    void releaseBlock(Shared* shared) noexcept override
    {
        BlockType* block = shared->get();
        delete shared;
        if (block->unref_block()) {
            free_block(block);
        }
    }

    Expected<void> updateBlock(Shared*) override {
        return {};
    }

    void traverse_ctr(const BlockID& id, BTreeTraverseNodeHandler<Profile>& handler) override
    {
        if (id.is_null() || !handler.proceed_with(id)) {
            return;
        }
        BlockType* block = blocks_.at(id);
        handler.process_node(block);
        ProfileMetadata<Profile>::local()
            ->get_block_operations(block->ctr_type_hash(), block->block_type_hash())
            ->for_each_child(block, [&](const BlockID& child) { traverse_ctr(child, handler); });
    }

    Expected<void> check_updates_allowed() override
    {
        if (failed_) {
            return make_error(ErrorCode::REFUSED, "The test snapshot has failed");
        }
        return {};
    }

private:
    Expected<BlockType*> block_of(const BlockID& id)
    {
        auto ii = blocks_.find(id);
        if (ii == blocks_.end()) {
            return make_error(ErrorCode::NOT_FOUND, "Block {} is not found", id);
        }
        return ii->second;
    }

    Shared* handle(BlockType* block)
    {
        Shared* shared = new Shared(block->id(), block);
        shared->set_store(this);
        shared->set_mutable(true);
        return shared;
    }

    Shared* register_block(BlockType* p, int32_t size)
    {
        p->uid() = newId();
        p->snapshot_id() = id_;
        p->set_memory_block_size(size);
        p->set_references(1);
        blocks_[p->id()] = p;
        Shared* shared = handle(p);
        shared->set_orphan(true);
        return shared;
    }

    // The last reference: the children lose theirs.
    void free_block(BlockType* block) noexcept
    {
        ProfileMetadata<Profile>::local()
            ->get_block_operations(block->ctr_type_hash(), block->block_type_hash())
            ->for_each_child(block, [&](const BlockID& child) {
                if (auto ii = blocks_.find(child); ii != blocks_.end() && ii->second->unref_block()) {
                    free_block(ii->second);
                }
            });
        blocks_.erase(block->id());
        ::free(block);
    }
};

inline SnpSharedPtr<TestSnapshot> make_test_snapshot() {
    return snp_make_shared<TestSnapshot>();
}

}
