
// Copyright 2019-2025 Victor Smirnov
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

#include <memoria/prototypes/bt/nodes/node_common_so.hpp>
#include <memoria/prototypes/bt/pkd_adapters/bt_pkd_adapter_generic.hpp>
#include <memoria/prototypes/bt/tools/bt_tools_substreamgroup_dispatcher.hpp>
#include <memoria/prototypes/bt/tools/bt_tools.hpp>

#include <memoria/core/packed/tools/packed_dispatcher.hpp>

#include <memoria/core/packed/tools/packed_stateful_dispatcher.hpp>

#include <memoria/core/tools/generic_error.hpp>
#include <memoria/core/tools/checks.hpp>

namespace memoria {

template <typename CtrT, typename NodeType_>
class BranchNodeSO: public NodeCommonSO<CtrT, NodeType_> {
    using Base = NodeCommonSO<CtrT, NodeType_>;

    using Base::node_;
    using Base::ctr_;

    using Position = typename NodeType_::TypesT::Position;

public:

    using MyType = BranchNodeSO;

    using BranchNodeEntry = typename NodeType_::TypesT::BranchNodeEntry;
    using ChildID = typename NodeType_::TypesT::ID;
    using Value = ChildRef<ChildID>;

    using BranchSubstreamsStructList    = typename NodeType_::TypesT::BranchStreamsStructList;
    using LeafSubstreamsStructList      = typename NodeType_::TypesT::LeafStreamsStructList;

    // Substream paths, looked up in the layout table (bt/factory/paths.hpp).
    using LayoutPaths = bt::factory::Paths<typename NodeType_::TypesT::LayoutT>;

    template <typename PkdT>
    using PkdExtDataT = typename PkdT::ExtData;
    using BranchSubstreamExtensionsList = meta::transform<PkdExtDataT, typename NodeType_::TypesT::BranchStructList>;
    using BranchExtData = meta::to_tuple<BranchSubstreamExtensionsList>;

    using LeafSubstreamExtensionsList = meta::transform<PkdExtDataT, typename NodeType_::TypesT::LeafStructList>;
    using LeafExtData = meta::to_tuple<LeafSubstreamExtensionsList>;

    using CtrPropertiesMap = PackedMap<Varchar, Varchar>;
    using CtrReferencesMap = PackedMap<Varchar, ProfileCtrID<typename NodeType_::TypesT::Profile>>;

    using RootMetadataList = meta::concat<
        typename NodeType_::TypesT::Metadata,
        PackedTuple<BranchExtData>,
        PackedTuple<LeafExtData>,
        CtrPropertiesMap,
        CtrReferencesMap
    >;

    using StreamDispatcherStructList = typename PackedStatefulDispatchersListBuilder<
            typename NodeType_::TypesT::BranchStructList, NodeType_::Base::StreamsStart
    >::Type;

    using Dispatcher = PackedStatefulDispatcher<BranchExtData, StreamDispatcherStructList, NodeType_::StreamsStart>;

    template <size_t StartIdx, size_t EndIdx>
    using SubrangeDispatcher = typename Dispatcher::template SubrangeDispatcher<StartIdx, EndIdx>;


    template <size_t StreamIdx>
    using StreamStartIdx = IntValue<LayoutPaths::stream_first_branch(StreamIdx)>;

    template <size_t StreamIdx>
    using StreamSize = IntValue<LayoutPaths::stream_branches(StreamIdx)>;


    template <typename SubstreamsPath>
    using SubstreamsDispatcher = SubrangeDispatcher<
            LayoutPaths::template branch_range<SubstreamsPath>.start,
            LayoutPaths::template branch_range<SubstreamsPath>.end
    >;


    template <size_t SubstreamIdx>
    using LeafPathT = typename LayoutPaths::template LeafPath<SubstreamIdx>;

    template <size_t SubstreamIdx>
    using BranchPathT = typename LayoutPaths::template BranchPath<SubstreamIdx>;


    static const size_t Streams            = meta::size<BranchSubstreamsStructList>;

    static const size_t Substreams         = Dispatcher::Size;

    static const size_t SubstreamsStart    = Dispatcher::AllocatorIdxStart;
    static const size_t SubstreamsEnd      = Dispatcher::AllocatorIdxEnd;

    static const size_t ValuesBlockIdx     = SubstreamsEnd;

    static const PackedDataTypeSize SizeType = PackedListStructSizeType<typename NodeType_::TypesT::BranchStructList>::Value;


    template <typename LeafPath>
    using BuildBranchPath = typename LayoutPaths::template BranchPathOfLeaf<LeafPath>;

    template <typename BranchPath>
    using SubstreamByBranchPath = typename Dispatcher::template StreamTypeT<
        LayoutPaths::template branch_index<BranchPath>
    >::Type;

    template <typename LeafPath>
    using SubstreamByLeafPath = typename Dispatcher::template StreamTypeT<
        LayoutPaths::template leaf<LeafPath>.branch
    >::Type;


    template <typename LeafPath>
    static constexpr size_t SubstreamIdxByLeafPath = LayoutPaths::template leaf<LeafPath>.branch;


    template <typename PkdStruct>
    using PkdStructToUpdateStateMap = typename PkdStruct::Type::SparseObject::UpdateState;

    using UpdateState = meta::as_tuple<
        meta::concat<
            typename Dispatcher::template ForAllStructs<PkdStructToUpdateStateMap>,
            PackedAllocatorUpdateState
        >
    >;


    template <typename LeafPath>
    static const size_t translateLeafIndexToBranchIndex(size_t leaf_index) {
        return leaf_index + LayoutPaths::template leaf_offset<LeafPath>;
    }


    BranchNodeSO() : Base() {}
    BranchNodeSO(CtrT* ctr) : Base(ctr, nullptr) {}
    BranchNodeSO(CtrT* ctr, NodeType_* node) :
        Base(ctr, node)
    {}

    template <typename LeafPath, typename ExtData>
    void set_ext_data(ExtData&& data) const
    {
        constexpr size_t substream_idx = SubstreamIdxByLeafPath<LeafPath>;
        std::get<substream_idx>(ctr_->branch_node_ext_data()) = std::forward<ExtData>(data);
    }

    const PackedAllocator* allocator() const  {
        return node_->allocator();
    }

    PackedAllocator* allocator()  {
        return node_->allocator();
    }

    BranchExtData& state() const  {
        return ctr_->branch_node_ext_data();
    }

    void prepare()
    {
        return node_->prepare();
    }

    template <typename V>
    std::vector<V> values_as_vector(size_t start, size_t end) const
    {
        std::vector<V> vals;

        const auto* vv = node_->values();

        for (size_t c = start; c < end; c++)
        {
            vals.emplace_back(vv[c]);
        }

        return std::move(vals);
    }

    template <typename V>
    std::vector<V> values_as_vector() const
    {
        auto size = this->size();
        return values_as_vector<V>(0, size);
    }


    template <typename OtherNode>
    void copy_node_data_to(OtherNode&& other) const
    {
        PackedAllocator* other_alloc = other.allocator();
        const PackedAllocator* my_alloc = this->allocator();

        for (size_t c = 0; c <= ValuesBlockIdx; c++)
        {
            other_alloc->import_block(c, my_alloc, c);
        }
    }

    template <typename V>
    void forAllValues(size_t start, size_t end, const std::function<void (const V&)>& fn) const
    {
        const Value* v = node_->values();
        for (size_t c = start; c < end; c++)
        {
            fn(v[c]);
        }
    }

    template <typename V>
    void forAllValues(size_t start, const std::function<void (const V&)>& fn) const
    {
        auto end = size();
        return forAllValues(start, end, fn);
    }

    template <typename V>
    void forAllValues(const std::function<void (const V&)>& fn) const
    {
        return forAllValues(0, fn);
    }

    struct LayoutFn {
        template <size_t AllocatorIdx, size_t Idx, typename StreamType>
        void stream(StreamType&, PackedAllocator* allocator)
        {
            if (allocator->is_empty(AllocatorIdx)) {
                allocator->template allocate_empty<
                    typename StreamType::PkdStructT
                >(AllocatorIdx);
            }
        }
    };


    void layout()
    {
        return Dispatcher::dispatchAllStatic(LayoutFn(), allocator());
    }

    struct MaxFn {
        template <size_t Idx, typename StreamType>
        void stream(const StreamType& obj, BranchNodeEntry& accum)
        {
            bt::BTPkdStructAdaper<StreamType> adapter(obj);
            adapter.branch_max_entry(std::get<Idx>(accum));
        }
    };

    void max(BranchNodeEntry& entry) const
    {
        Dispatcher(state()).dispatchNotEmpty(allocator(), MaxFn(), entry);
    }


    Value& value(size_t idx)
    {

        return *(node_->values() + idx);
    }

    const Value& value(size_t idx) const
    {

        return *(node_->values() + idx);
    }


    struct CheckFn {
        template <typename Tree>
        void stream(Tree&& tree, const CheckResultConsumerFn& consumer)
        {
            auto status = tree.check();
            if (!status) {
                consumer(CheckSeverity::ERROR, U8String(to_string(status.error())));
            }
        }
    };


    // Load-time validation of the node (docs/error-model.md): the packed
    // allocator, the root metadata slots, the stream structures and the child
    // id array. The B-tree layer is to call it on every node it reads from a
    // store; until then the checks and introspection call it. CORRUPT_DATA
    // with the first problem.
    Expected<void> validate() const
    {
        LOGOS_TRY_VOID(node_->validate_allocator());
        LOGOS_TRY_VOID(node_->validate_header(false));
        LOGOS_TRY_VOID(node_->template validate_metadata_slots<RootMetadataList>());

        Expected<void> result;
        Dispatcher(state()).dispatchAll(allocator(), bt::ValidatePackedStreamsFn(), allocator(), &result);
        LOGOS_TRY_VOID(std::move(result));

        size_t children = size();

        // Every stream of a branch holds an entry per child.
        Dispatcher(state()).dispatchNotEmpty(allocator(), bt::ValidateBranchStreamSizesFn(), children, &result);
        LOGOS_TRY_VOID(std::move(result));
        size_t capacity = allocator()->element_size(ValuesBlockIdx) / sizeof(Value);
        if (capacity < children) {
            return make_error(ErrorCode::CORRUPT_DATA,
                "branch node: {} children, the child id array holds {}", children, capacity
            );
        }

        if (children == 0) {
            return make_error(ErrorCode::CORRUPT_DATA, "branch node: no children");
        }

        // The tree reads children by these IDs; a null one is not a block.
        const Value* ids = node_->values();
        for (size_t c = 0; c < children; c++) {
            if (!ids[c].id().is_set()) {
                return make_error(ErrorCode::CORRUPT_DATA, "branch node: child {} of {} has a null ID", c, children);
            }
        }

        return {};
    }

    void check(const CheckResultConsumerFn& consumer) const
    {
        Dispatcher(state()).dispatchNotEmpty(allocator(), CheckFn(), consumer);

        std::unordered_map<ChildID, size_t> map;

        auto node_size = size();
        for (size_t c = 0; c < node_size; c++) {
            ChildID vv = value(c);
            auto ii = map.find(vv);
            if (ii == map.end()) {
                map[vv] = c;
            }
            else {
                consumer(CheckSeverity::ERROR, format_u8(
                    "Branch node {}: duplicate child id {} at {} and {}", node_->id(), vv, ii->second, c
                ));
            }
        }
    }


    size_t capacity() const
    {
        size_t free_space  = node_->compute_streams_available_space();
        auto max_size = node_->max_tree_size1(free_space, -1ull);

        auto size = this->size();
        return max_size >= size ? max_size - size : 0;
    }


    struct SizeFn {
        size_t size_ = 0;

        template <size_t AllocatorIdx, size_t Idx, typename Tree>
        void stream(Tree&& tree)
        {
            size_ = tree ? tree.size() : 0;
        }
    };

    size_t size() const
    {
        SizeFn fn;
        Dispatcher(state()).dispatch(0, allocator(), fn);
        return fn.size_;
    }

    size_t size(size_t stream) const
    {
        SizeFn fn;
        Dispatcher(state()).dispatch(stream, allocator(), fn);
        return fn.size_;
    }


    struct SizeSumsFn {
        template <size_t ListIdx, typename Tree>
        void stream(Tree&& tree, Position& sizes)
        {
            sizes[ListIdx] = tree ? tree.sum(0) : 0;
        }
    };

    Position size_sums() const
    {
        Position sums;
        processStreamsStart(SizeSumsFn(), sums);
        return sums;
    }


    struct PrepareInsertFn {
        PkdUpdateStatus status{PkdUpdateStatus::SUCCESS};

        template <size_t Idx, typename StreamType>
        void stream(StreamType&& obj, size_t idx, const BranchNodeEntry& keys, UpdateState& update_state)
        {
            if (is_success(status)) {
                status = obj.prepare_insert(idx, 1, std::get<Idx>(update_state), [&](size_t column, size_t)  {
                    return std::get<Idx>(keys)[column];
                });
            }
        }
    };

    struct CommitInsertFn {
        template <size_t Idx, typename StreamType>
        void stream(StreamType&& obj, size_t idx, const BranchNodeEntry& keys, UpdateState& update_state)
        {
            return obj.commit_insert(idx, 1, std::get<Idx>(update_state), [&](size_t column, size_t) {
                return std::get<Idx>(keys)[column];
            });
        }
    };


    void commit_insert(size_t idx, const BranchNodeEntry& keys, const Value& value, UpdateState& update_state)
    {
        auto size = this->size();

        CommitInsertFn commit_insert_fn;
        Dispatcher(state()).dispatchNotEmpty(allocator(), commit_insert_fn, idx, keys, update_state);

        size_t requested_block_size = (size + 1) * sizeof(Value);

        allocator()->resize_block(ValuesBlockIdx, requested_block_size);

        Value* values = node_->values();

        CopyBuffer(values + idx, values + idx + 1, size - idx);

        values[idx] = value;
    }


    PkdUpdateStatus insert(size_t idx, const BranchNodeEntry& keys, const Value& value)
    {
        auto size = this->size();

        MEMORIA_ASSERT(idx, >=, 0);
        MEMORIA_ASSERT(idx, <=, size);

        UpdateState update_state = make_update_state();
        PrepareInsertFn prepare_insert_fn;
        Dispatcher(state()).dispatchNotEmpty(allocator(), prepare_insert_fn, idx, keys, update_state);

        if (is_success(prepare_insert_fn.status))
        {
            PackedAllocatorUpdateState& state = bt::get_allocator_update_state(update_state);
            if (is_success(state.inc_allocated(0, sizeof(Value)))) {
                commit_insert(idx, keys, value, update_state);
                pkd_check_consumed(allocator(), state, "branch insert");
                return PkdUpdateStatus::SUCCESS;
            }
        }

        return PkdUpdateStatus::FAILURE;
    }


    struct PrepareInsertEntriesFn {
        PkdUpdateStatus status{PkdUpdateStatus::SUCCESS};

        template <size_t Idx, typename StreamType, typename KeysFn>
        void stream(StreamType&& obj, size_t idx, size_t n, const KeysFn& keys, UpdateState& update_state)
        {
            if (is_success(status)) {
                status = obj.prepare_insert(idx, n, std::get<Idx>(update_state), [&](size_t column, size_t row) {
                    return std::get<Idx>(keys(row))[column];
                });
            }
        }
    };

    struct CommitInsertEntriesFn {
        template <size_t Idx, typename StreamType, typename KeysFn>
        void stream(StreamType&& obj, size_t idx, size_t n, const KeysFn& keys, UpdateState& update_state)
        {
            obj.commit_insert(idx, n, std::get<Idx>(update_state), [&](size_t column, size_t row) {
                return std::get<Idx>(keys(row))[column];
            });
        }
    };

    // Entries [idx, idx + n): the i-th has keys(i) and value(i). All of them
    // or none (FAILURE, the node unchanged); each stream grows once, not n
    // times (docs/packed-performance.md 5.18).
    template <typename KeysFn, typename ValueFn>
    PkdUpdateStatus insert_entries(size_t idx, size_t n, const KeysFn& keys, const ValueFn& value)
    {
        const size_t size = this->size();
        MEMORIA_ASSERT(idx, <=, size);

        UpdateState update_state = make_update_state();
        PrepareInsertEntriesFn prepare_fn;
        Dispatcher(state()).dispatchNotEmpty(allocator(), prepare_fn, idx, n, keys, update_state);
        if (!is_success(prepare_fn.status)) {
            return PkdUpdateStatus::FAILURE;
        }

        PackedAllocatorUpdateState& alloc_state = bt::get_allocator_update_state(update_state);
        const auto values_before = PackedAllocatable::round_up_bytes(size * sizeof(Value));
        const auto values_after = PackedAllocatable::round_up_bytes((size + n) * sizeof(Value));
        if (!is_success(alloc_state.inc_allocated(values_before, values_after))) {
            return PkdUpdateStatus::FAILURE;
        }

        CommitInsertEntriesFn commit_fn;
        Dispatcher(state()).dispatchNotEmpty(allocator(), commit_fn, idx, n, keys, update_state);

        allocator()->resize_block(ValuesBlockIdx, (size + n) * sizeof(Value));
        Value* values = node_->values();
        CopyBuffer(values + idx, values + idx + n, size - idx);
        for (size_t c = 0; c < n; c++) {
            values[idx + c] = value(c);
        }

        pkd_check_consumed(allocator(), alloc_state, "branch insert_entries");
        return PkdUpdateStatus::SUCCESS;
    }


    void insertValuesSpace(size_t old_size, size_t room_start, size_t room_length)
    {
        MEMORIA_ASSERT(room_start, >=, 0);
        MEMORIA_ASSERT(room_start, <=, old_size);

        size_t requested_block_size = (old_size + room_length) * sizeof(Value);

        allocator()->resize_block(ValuesBlockIdx, requested_block_size);

        Value* values = node_->values();

        CopyBuffer(values + room_start, values + room_start + room_length, old_size - room_start);

        for (size_t c = room_start; c < room_start + room_length; c++)
        {
            values[c] = Value();
        }
    }


    void commit_insert_values(size_t old_size, size_t idx, size_t length, PackedAllocatorUpdateState&, std::function<Value()> provider)
    {
        insertValuesSpace(old_size, idx, length);

        Value* values = node_->values();

        for (size_t c = idx; c < idx + length; c++) {
            values[c] = provider();
        }
    }


    struct PrepareRemoveSpaceFn {
        PkdUpdateStatus status{PkdUpdateStatus::SUCCESS};

        template <size_t Idx, typename Tree>
        void stream(Tree&& tree, size_t room_start, size_t room_end, UpdateState& update_state)
        {
            if (status == PkdUpdateStatus::SUCCESS) {
                status = tree.prepare_remove(room_start, room_end, std::get<Idx>(update_state));
            }
        }
    };


    PkdUpdateStatus prepare_remove(size_t room_start, size_t room_end, UpdateState& update_state) const
    {
        if (SizeType == PackedDataTypeSize::VARIABLE) {
            PrepareRemoveSpaceFn remove_fn;
            Dispatcher(state()).dispatchNotEmpty(allocator(), remove_fn, room_start, room_end, update_state);
            return remove_fn.status;
        }
        else {
            return PkdUpdateStatus::SUCCESS;
        }
    }


    struct CommitRemoveSpaceFn {
        template <size_t Idx, typename Tree>
        void stream(Tree&& tree, size_t start, size_t end, UpdateState& update_state)
        {
            return tree.commit_remove(start, end, std::get<Idx>(update_state));
        }
    };


    void commit_remove(size_t start, size_t end, UpdateState& update_state)
    {
        auto old_size = this->size();

        CommitRemoveSpaceFn remove_fn;
        Dispatcher(state()).dispatchNotEmpty(allocator(), remove_fn, start, end, update_state);

        Value* values = node_->values();
        CopyBuffer(values + end, values + start, old_size - end);

        MEMORIA_ASSERT(old_size, >=, end - start);
        size_t requested_block_size = (old_size - (end - start)) * sizeof(Value);
        allocator()->resize_block(ValuesBlockIdx, requested_block_size);
    }


    PkdUpdateStatus try_remove_entries(size_t start, size_t end)
    {
        UpdateState update_state = make_update_state();
        PkdUpdateStatus status = prepare_remove(start, end, update_state);
        if (is_success(status)) {
            commit_remove(start, end, update_state);
            pkd_check_consumed(allocator(), bt::get_allocator_update_state(update_state), "branch remove");
            return PkdUpdateStatus::SUCCESS;
        }
        else {
            return PkdUpdateStatus::FAILURE;
        }
    }

    void remove_entries(size_t start, size_t end) {
        UpdateState update_state = make_update_state();
        (void)commit_remove(start, end, update_state);
    }


    struct CommitMergeWithFn {
        template <size_t AllocatorIdx, size_t Idx, typename Tree, typename OtherNodeT>
        void stream(const Tree& tree, OtherNodeT&& other, UpdateState& update_state)
        {
            size_t size = tree.size();

            if (size > 0)
            {
                Dispatcher other_disp = other.dispatcher();
                Tree other_tree = other_disp.template get<Idx>(other.allocator());
                return tree.commit_merge_with(other_tree, std::get<Idx>(update_state));
            }
        }
    };

    template <typename OtherNodeT>
    void commit_merge_with(OtherNodeT&& other, UpdateState& update_state) const
    {
        auto other_size = other.size();
        auto my_size = size();

        CommitMergeWithFn fn;
        Dispatcher(state()).dispatchNotEmpty(allocator(), fn, std::forward<OtherNodeT>(other), update_state);

        // The values block takes exactly the merged values, as the prepare
        // step counted (prepare_merge_with): a block left larger would take
        // space the prepare step did not count.
        size_t other_values_block_size          = other.allocator()->element_size(ValuesBlockIdx);
        size_t required_other_values_block_size = PackedAllocatable::round_up_bytes((my_size + other_size) * sizeof(Value));

        if (required_other_values_block_size != other_values_block_size)
        {
            other.allocator()->resize_block(ValuesBlockIdx, required_other_values_block_size);
        }

        CopyBuffer(node_->values(), other.node()->values() + other_size, my_size);
    }

    struct PrepareMergeWithFn {
        PkdUpdateStatus status_{PkdUpdateStatus::SUCCESS};

        template <size_t AllocatorIdx, size_t Idx, typename Tree, typename OtherNodeT, typename UpdateState>
        void stream(const Tree& tree, OtherNodeT&& other, UpdateState& update_state)
        {
            if (status_ == PkdUpdateStatus::SUCCESS)
            {
                size_t size = tree.size();
                if (size) {
                    Dispatcher other_disp = other.dispatcher();

                    Tree other_tree = other_disp.template get<Idx>(other.allocator());
                    status_ = tree.prepare_merge_with(other_tree, std::get<Idx>(update_state));
                }
            }
        }
    };

    template <typename OtherNodeT, typename UpdateState>
    PkdUpdateStatus prepare_merge_with(OtherNodeT&& other, UpdateState& update_state) const {
        PrepareMergeWithFn fn;
        Dispatcher(state()).dispatchNotEmpty(allocator(), fn, std::forward<OtherNodeT>(other), update_state);
        if (is_success(fn.status_))
        {
            PackedAllocatorUpdateState& state = bt::get_allocator_update_state(update_state);

            size_t block_size = other.allocator()->element_size(ValuesBlockIdx);
            size_t new_size = PackedAllocatable::round_up_bytes((this->size() + other.size()) * sizeof(Value));

            return state.inc_allocated(block_size, new_size);
        }

        return PkdUpdateStatus::FAILURE;
    }

    template <typename OtherNodeT>
    PkdUpdateStatus merge_with(OtherNodeT&& other) const
    {
        auto update_state = other.make_update_state();
        if (is_success(prepare_merge_with(std::forward<OtherNodeT>(other), update_state))) {
            commit_merge_with(std::forward<OtherNodeT>(other), update_state);
            pkd_check_consumed(other.allocator(), bt::get_allocator_update_state(update_state), "branch merge");
            return PkdUpdateStatus::SUCCESS;
        }
        else {
            return PkdUpdateStatus::FAILURE;
        }
    }

    struct SplitToFn {
        template <size_t StreamIdx, size_t AllocatorIdx, size_t Idx, typename Tree, typename OtherNodeT>
        void stream(Tree& tree, OtherNodeT&& other, size_t idx)
        {
            size_t size = tree.size();
            if (size > 0)
            {
                Dispatcher other_disp = other.dispatcher();

                Tree other_tree = other_disp.template get<Idx>(other.allocator());
                if (!other_tree.data())
                {
                    other_tree = other_disp.template allocate_empty<Idx>(other.allocator());
                }

                return tree.split_to(other_tree, idx);
            }
        }
    };


    template <typename OtherNodeT>
    void split_to(OtherNodeT&& other, size_t split_idx)
    {
        auto size = this->size();
        size_t remainder = size - split_idx;

        MEMORIA_ASSERT(split_idx, <=, size);

        SplitToFn fn;
        Dispatcher(state()).dispatchNotEmpty(allocator(), fn, std::forward<OtherNodeT>(other), split_idx);
        other.allocator()->template allocate_array_by_size<Value>(ValuesBlockIdx, remainder);

        Value* other_values = other.node()->values();
        Value* my_values    = node_->values();

        CopyBuffer(my_values + split_idx, other_values, remainder);
    }


    struct KeysAtFn {
        template <size_t Idx, typename Tree>
        void stream(const Tree& tree, size_t idx, BranchNodeEntry* acc)
        {
            bt::BTPkdStructAdaper<Tree> adapter(tree);
            adapter.assign_to(std::get<Idx>(*acc), idx);
        }
    };

    BranchNodeEntry keysAt(size_t idx) const
    {
        BranchNodeEntry acc;
        Dispatcher(state()).dispatchNotEmpty(allocator(), KeysAtFn(), idx, &acc);
        return acc;
    }


    struct SumsFn {
        template <size_t Idx, typename StreamType>
        void stream(const StreamType& obj, size_t start, size_t end, BranchNodeEntry& accum)
        {
            obj.sums(start, end, std::get<Idx>(accum));
        }

        template <size_t StreamIdx, size_t AllocatorIdx, size_t Idx, typename StreamType>
        void stream(const StreamType& obj, const Position& start, const Position& end, BranchNodeEntry& accum)
        {
            obj.sums(start[StreamIdx], end[StreamIdx], std::get<AllocatorIdx - SubstreamsStart>(accum));
        }

        template <size_t Idx, typename StreamType>
        void stream(const StreamType& obj, BranchNodeEntry& accum)
        {
            obj.sums(std::get<Idx>(accum));
        }

        template <typename StreamType>
        void stream(const StreamType& obj, size_t block, size_t start, size_t end, int64_t& accum)
        {
            accum += obj.sum(block, start, end);
        }

        template <typename StreamType>
        void stream(const StreamType& obj, size_t block, int64_t& accum)
        {
            accum += obj.sum(block);
        }
    };


    template <typename SubstreamPath>
    void sum_substream(size_t block_num, size_t start, size_t end, int64_t& accum) const
    {
        processStream<SubstreamPath>(SumsFn(), block_num, start, end, accum);
    }

    template <typename LeafSubstreamPath>
    void sum_substream_for_leaf_path(size_t leaf_block_num, size_t start, size_t end, int64_t& accum) const
    {
        using BranchPath = BuildBranchPath<LeafSubstreamPath>;
        const size_t index = MyType::translateLeafIndexToBranchIndex<LeafSubstreamPath>(leaf_block_num);
        return processStream<BranchPath>(SumsFn(), index, start, end, accum);
    }


    struct CommitUpdateFn {
        template <size_t Idx, typename StreamType, typename UpdateState>
        void stream(StreamType&& tree, size_t idx, const BranchNodeEntry& accum, UpdateState& update_state)
        {
            return tree.commit_update(idx, 1, std::get<Idx>(update_state), [&](psize_t col, psize_t)  {
                return std::get<Idx>(accum)[col];
            });
        }
    };

    struct PrepareUpdateFn {
        PkdUpdateStatus status{PkdUpdateStatus::SUCCESS};

        template <size_t Idx, typename StreamType, typename UpdateState>
        void stream(StreamType&& tree, size_t idx, const BranchNodeEntry& accum, UpdateState& update_state)
        {
            if (is_success(status)) {
                status = tree.prepare_update(idx, 1, std::get<Idx>(update_state), [&](psize_t col, psize_t)  {
                    return std::get<Idx>(accum)[col];
                });
            }
        }
    };


    void commit_update(size_t idx, const BranchNodeEntry& keys, UpdateState& update_state) {
        CommitUpdateFn fn2;
        Dispatcher(state()).dispatchNotEmpty(allocator(), fn2, idx, keys, update_state);
    }

    PkdUpdateStatus update(size_t idx, const BranchNodeEntry& keys)
    {
        UpdateState update_state = make_update_state();

        PrepareUpdateFn fn1;
        if (SizeType == PackedDataTypeSize::VARIABLE) {
            Dispatcher(state()).dispatchNotEmpty(allocator(), fn1, idx, keys, update_state);
        }

        if (is_success(fn1.status)) {
            commit_update(idx, keys, update_state);
            pkd_check_consumed(allocator(), bt::get_allocator_update_state(update_state), "branch update");
            return PkdUpdateStatus::SUCCESS;
        }
        else {
            return PkdUpdateStatus::FAILURE;
        }
    }


    struct GenerateDataEventsFn {
        template <size_t AllocIdx, size_t Idx, typename Tree>
        void stream(Tree&& tree, IBlockDataEventHandler* handler)
        {
            handler->startSlot(AllocIdx);
            tree.generateDataEvents(handler);
            handler->endSlot();
        }
    };

    // The non-empty slots of the node's allocator: the root metadata, then the
    // streams, by slot.
    std::vector<PackedStructInfo> packed_structs() const
    {
        std::vector<PackedStructInfo> out;
        if (!node_->validate_allocator()) {
            return out;
        }
        node_->template describe_metadata_slots<RootMetadataList>(out);
        Dispatcher(state()).dispatchNotEmpty(allocator(), bt::DescribePackedStreamsFn(), static_cast<const void*>(node_), allocator(), &out);
        return out;
    }

    void generateDataEvents(IBlockDataEventHandler* handler) const
    {
        node_->template generateDataEvents<RootMetadataList>(handler);
        Dispatcher(state()).dispatchNotEmpty(allocator(), GenerateDataEventsFn(), handler);

        auto size = this->size();

        handler->startGroup("TREE_VALUES", size);

        for (size_t idx = 0; idx < size; idx++) {
            ValueHelper<ChildID>::setup(handler, "CHILD_ID", value(idx).id());
            ValueHelper<uint64_t>::setup(handler, "CHILD_HASH_LO", value(idx).hash().lo);
            ValueHelper<uint64_t>::setup(handler, "CHILD_HASH_HI", value(idx).hash().hi);
        }

        handler->endGroup();
    }

    void init_root_metadata()  {
        return node_->template init_root_metadata<RootMetadataList>();
    }

    // The child at `hint`, if it is the one; else the search.
    size_t find_child_idx(const ChildID& child_id, size_t hint) const
    {
        if (hint < node_->size() && node_->values()[hint] == child_id) {
            return hint;
        }
        return find_child_idx(child_id);
    }

    size_t find_child_idx(const ChildID& child_id) const
    {
        size_t idx = std::numeric_limits<size_t>::max();

        const Value* values = node_->values();
        auto size = node_->size();

        for (size_t c = 0; c < size; c++) {
            if (child_id == values[c]) {
                return c;
            }
        }

        return idx;
    }


    /******************************************************************/

    Dispatcher dispatcher() const  {
        return Dispatcher(state());
    }

    template <typename Fn, typename... Args>
    void dispatchAll(Fn&& fn, Args&&... args) const
    {
        Dispatcher(state()).dispatchAll(allocator(), std::forward<Fn>(fn), std::forward<Args>(args)...);
    }


    template <typename SubstreamPath>
    auto substream()
    {
        const size_t SubstreamIdx = LayoutPaths::template branch_index<SubstreamPath>;
        return Dispatcher(state()).template get<SubstreamIdx>(allocator());
    }

    template <typename SubstreamPath>
    auto substream() const
    {
        const size_t SubstreamIdx = LayoutPaths::template branch_index<SubstreamPath>;
        return Dispatcher(state()).template get<SubstreamIdx>(allocator());
    }


    template <typename Fn, typename... Args>
    auto processNotEmpty(Fn&& fn, Args&&... args) const
    {
        return Dispatcher(state()).dispatchNotEmpty(allocator(), std::forward<Fn>(fn), args...);
    }

    template <typename Fn, typename... Args>
    auto processNotEmpty(Fn&& fn, Args&&... args)
    {
        return Dispatcher(state()).dispatchNotEmpty(allocator(), std::forward<Fn>(fn), args...);
    }


    template <typename Fn, typename... Args>
    auto process(size_t stream, Fn&& fn, Args&&... args) const
    {
        return Dispatcher(state()).dispatch(
                stream,
                allocator(),
                std::forward<Fn>(fn),
                std::forward<Args>(args)...
        );
    }

    template <typename Fn, typename... Args>
    auto process(size_t stream, Fn&& fn, Args&&... args)
    {
        return Dispatcher(state()).dispatch(stream, allocator(), std::forward<Fn>(fn), std::forward<Args>(args)...);
    }


    template <typename Fn, typename... Args>
    auto processAll(Fn&& fn, Args&&... args) const
    {
        return Dispatcher(state()).dispatchAll(allocator(), std::forward<Fn>(fn), std::forward<Args>(args)...);
    }


    template <typename Fn, typename... Args>
    auto processAll(Fn&& fn, Args&&... args)
    {
        return Dispatcher(state()).dispatchAll(allocator(), std::forward<Fn>(fn), std::forward<Args>(args)...);
    }


    template <typename SubstreamsPath, typename Fn, typename... Args>
    auto processSubstreams(Fn&& fn, Args&&... args) const
    {
        return SubstreamsDispatcher<SubstreamsPath>(state())
                .dispatchAll(allocator(), std::forward<Fn>(fn), std::forward<Args>(args)...);
    }


    template <typename SubstreamsPath, typename Fn, typename... Args>
    auto processSubstreams(Fn&& fn, Args&&... args)
    {
        return SubstreamsDispatcher<SubstreamsPath>(state())
                .dispatchAll(allocator(), std::forward<Fn>(fn), std::forward<Args>(args)...);
    }


    template <typename SubstreamPath, typename Fn, typename... Args>
    auto processStream(Fn&& fn, Args&&... args) const
    {
        const size_t StreamIdx = LayoutPaths::template branch_index<SubstreamPath>;
        return Dispatcher(state())
                .template dispatch<StreamIdx>(allocator(), std::forward<Fn>(fn), std::forward<Args>(args)...);
    }

    template <typename SubstreamPath, typename Fn, typename... Args>
    auto processStream(Fn&& fn, Args&&... args)
    {
        const size_t StreamIdx = LayoutPaths::template branch_index<SubstreamPath>;
        return Dispatcher(state())
                .template dispatch<StreamIdx>(allocator(), std::forward<Fn>(fn), std::forward<Args>(args)...);
    }


    template <size_t StreamIdx, typename Fn, typename... Args>
    auto processStreamByIdx(Fn&& fn, Args&&... args) const
    {
        return Dispatcher(state())
                .template dispatch<StreamIdx>(allocator(), std::forward<Fn>(fn), std::forward<Args>(args)...);
    }

    template <size_t StreamIdx, typename Fn, typename... Args>

    auto processStreamByIdx(Fn&& fn, Args&&... args)
    {
        return Dispatcher(state())
                .template dispatch<StreamIdx>(allocator(), std::forward<Fn>(fn), std::forward<Args>(args)...);
    }


    template <typename Fn, typename... Args>
    auto processSubstreamGroups(Fn&& fn, Args&&... args)
    {
        using GroupsList = typename LayoutPaths::BranchStreamRanges;

        return bt::GroupDispatcher<Dispatcher, GroupsList>::dispatchGroups(
                state(),
                allocator(),
                std::forward<Fn>(fn),
                std::forward<Args>(args)...
        );
    }

    template <typename Fn, typename... Args>
    static auto processSubstreamGroupsStatic(Fn&& fn, Args&&... args)
    {
        using GroupsList = typename LayoutPaths::BranchStreamRanges;

        return bt::GroupDispatcher<Dispatcher, GroupsList>::dispatchGroupsStatic(
                std::forward<Fn>(fn),
                std::forward<Args>(args)...
        );
    }


    template <typename Fn, typename... Args>
    auto processStreamsStart(Fn&& fn, Args&&... args)
    {
        using Subset = typename LayoutPaths::BranchStreamStarts;
        using SD = typename Dispatcher::template SubsetDispatcher<Subset>;
        return SD(state()).dispatchAll(
                allocator(),
                std::forward<Fn>(fn),
                std::forward<Args>(args)...
        );
    }


    template <typename Fn, typename... Args>
    auto processStreamsStart(Fn&& fn, Args&&... args) const
    {
        using Subset = typename LayoutPaths::BranchStreamStarts;

        using SD = typename Dispatcher::template SubsetDispatcher<Subset>;

        return SD(state()).dispatchAll(
                allocator(),
                std::forward<Fn>(fn),
                std::forward<Args>(args)...
        );
    }


    template <typename Fn, typename... Args>
    auto processStreamStart(size_t stream, Fn&& fn, Args&&... args)
    {
        using Subset = typename LayoutPaths::BranchStreamStarts;
        using SD = typename Dispatcher::template SubsetDispatcher<Subset>;
        return SD(state()).dispatch(
                stream,
                allocator(),
                std::forward<Fn>(fn),
                std::forward<Args>(args)...
        );
    }


    template <typename Fn, typename... Args>
    auto processStreamStart(size_t stream, Fn&& fn, Args&&... args) const
    {
        using Subset = typename LayoutPaths::BranchStreamStarts;

        using SD = typename Dispatcher::template SubsetDispatcher<Subset>;

        return SD(state()).dispatch(
                stream,
                allocator(),
                std::forward<Fn>(fn),
                std::forward<Args>(args)...
        );
    }


    UpdateState make_update_state() {
        UpdateState state;
        bt::get_allocator_update_state(state) = allocator()->make_allocator_update_state();

        bt::UpdateStateInitializer<UpdateState>::process(state);
        return state;
    }
};

}
