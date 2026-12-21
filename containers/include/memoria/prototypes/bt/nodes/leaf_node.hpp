
// Copyright 2013 Victor Smirnov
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

#include <memoria/profiles/common/child_ref.hpp>
#include <memoria/core/exceptions/exceptions.hpp>
#include <memoria/core/packed/tools/packed_allocator.hpp>
#include <memoria/core/packed/tools/packed_dispatcher.hpp>
#include <memoria/core/tools/assert.hpp>
#include <memoria/core/meta/list.hpp>
#include <memoria/core/reflection/typehash.hpp>
#include <memoria/core/types.hpp>

#include <memoria/prototypes/bt/nodes/branch_node.hpp>
#include <memoria/prototypes/bt/tools/bt_tools_core.hpp>
#include <memoria/prototypes/bt/tools/bt_tools_index_range.hpp>
#include <memoria/prototypes/bt/tools/bt_tools_streamdescr_factory.hpp>

#include <memoria/prototypes/bt/factory/paths.hpp>
#include <memoria/prototypes/bt/tools/bt_tools_substreamgroup_dispatcher.hpp>
#include <memoria/prototypes/bt/tools/bt_tools_batch_input.hpp>

#include <memoria/prototypes/bt/nodes/leaf_node_so.hpp>

#include <memoria/core/packed/datatype_buffer/packed_datatype_buffer.hpp>

namespace memoria {
namespace bt {




template <
    typename Types
>
class LeafNode: public Types::NodeBase
{
    using MyType = LeafNode<Types>;

public:
    static constexpr uint32_t VERSION = 2;

    static constexpr bool Leaf = true;

    template <typename CtrT, typename NodeT>
    using NodeSparseObject = LeafNodeSO<CtrT, NodeT>;

    using Base = typename Types::NodeBase;

    using TypesT = Types;

    using LeafSubstreamsStructList = typename Types::LeafStreamsStructList;
    using BranchSubstreamsStructList = typename Types::BranchStreamsStructList;

    template <typename PkdT>
    using PkdExtDataT = typename PkdT::ExtData;

    using BranchSubstreamExtensionsList = meta::transform<PkdExtDataT, typename Types::BranchStructList>;
    using BranchExtData = meta::to_tuple<BranchSubstreamExtensionsList>;

    using LeafSubstreamExtensionsList = meta::transform<PkdExtDataT, typename Types::LeafStructList>;
    using LeafExtData = meta::to_tuple<LeafSubstreamExtensionsList>;

    using CtrPropertiesMap = PackedMap<Varchar, Varchar>;
    using CtrReferencesMap = PackedMap<Varchar, ProfileCtrID<typename Types::Profile>>;

    using RootMetadataList = meta::concat<
        typename Types::Metadata,
        PackedTuple<BranchExtData>,
        PackedTuple<LeafExtData>,
        CtrPropertiesMap,
        CtrReferencesMap
    >;


    using StreamDispatcherStructList = typename PackedDispatchersListBuilder<
            typename Types::LeafStructList,
            Base::StreamsStart
    >::Type;


    using Dispatcher = PackedDispatcher<
        StreamDispatcherStructList
    >;

    using Base::allocator;

    LeafNode()  = default;

    struct SerializeFn {
        template <typename Tree, typename SerializationData>
        void stream(const Tree* tree, SerializationData* buf)
        {
            return tree->serialize(*buf);
        }
    };

    template <typename SerializationData>
    void serialize(SerializationData& buf) const
    {
        Base::template serialize<RootMetadataList>(buf);

        return Dispatcher::dispatchNotEmpty(allocator(), SerializeFn(), &buf);
    }

    struct CowSerializeFn {
        template <typename Tree, typename SerializationData, typename IDResolver>
        void stream(const Tree* tree, SerializationData* buf, const IDResolver*)
        {
            return tree->serialize(*buf);
        }

        template <typename SerializationData, typename IDResolver, bool Indexed, CowBlockRefValue BlockRefT>
        void stream(
                const PackedDataTypeBuffer<
                        PackedDataTypeBufferTypes<
                            BlockRefT,
                            Indexed,
                            1,
                            DTOrdering::UNORDERED
                        >
                >* pkd_buffer,
                SerializationData* buf,
                const IDResolver* id_resolver
        )
        {
            return pkd_buffer->cow_serialize(*buf, id_resolver);
        }
    };

    template <typename SerializationData, typename IDResolver>
    void cow_serialize(SerializationData& buf, const IDResolver* id_resolver) const
    {
        Base::template cow_serialize<RootMetadataList>(buf, id_resolver);
        return Dispatcher::dispatchNotEmpty(allocator(), CowSerializeFn(), &buf, id_resolver);
    }







    struct MemCowResolveIDSFn {
        template <typename Tree, typename IDResolver>
        void stream(const Tree* tree, const IDResolver*)
        {}

        template <typename IDResolver, bool Indexed, CowBlockRefValue BlockRefT>
        void stream(
                PackedDataTypeBuffer<
                        PackedDataTypeBufferTypes<
                            BlockRefT,
                            Indexed,
                            1,
                            DTOrdering::UNORDERED
                        >
                >* pkd_buffer,
                const IDResolver* id_resolver
        )
        {
            using DataType = BlockRefT;

            using Buffer = PackedDataTypeBuffer<
                PackedDataTypeBufferTypes<
                    DataType,
                    Indexed,
                    1,
                    DTOrdering::UNORDERED
                >
            >;

            using ExtData = typename DataTypeTraits<DataType>::TypeDimensionsTuple;

            using BufferSO = PackedDataTypeBufferSO<
                ExtData,
                Buffer
            >;

            ExtData ext_data{};
            BufferSO buffer_so(&ext_data, pkd_buffer);

            size_t size = buffer_so.size();
            for (size_t c = 0; c < size; c++)
            {
                const DataType old_ref = buffer_so.access(0, c);
                const DataType memref_id = with_block_id(old_ref, id_resolver->resolve_id(block_id_of(old_ref)));

                auto state = buffer_so.make_update_state();
                buffer_so.commit_update(c, 1, state.first, [&](auto col, auto row)  {
                    return memref_id;
                });
            }
        }
    };


    template <typename IDResolver>
    void cow_resolve_ids(const IDResolver* id_resolver)
    {
        Base::cow_resolve_ids(id_resolver);
        return Dispatcher::dispatchNotEmpty(allocator(), MemCowResolveIDSFn(), id_resolver);
    }


    struct CowForEachChildFn {
        template <typename Tree, typename CallbackFn>
        void stream(const Tree*, CallbackFn&&){}

        template <CowBlockRefValue BlockRefT, bool Indexed, typename CallbackFn>
        void stream(
                const PackedDataTypeBuffer<
                        PackedDataTypeBufferTypes<
                            BlockRefT,
                            Indexed,
                            1,
                            DTOrdering::UNORDERED
                        >
                >* pkd_buffer,
                CallbackFn&& callback
        )
        {
            using DataType = BlockRefT;

            using Buffer = PackedDataTypeBuffer<
                PackedDataTypeBufferTypes<
                    DataType,
                    Indexed,
                    1,
                    DTOrdering::UNORDERED
                >
            >;

            using ExtData = typename DataTypeTraits<DataType>::TypeDimensionsTuple;

            using BufferSO = PackedDataTypeBufferSO<
                ExtData,
                Buffer
            >;

            ExtData ext_data{};
            BufferSO buffer_so(&ext_data, const_cast<Buffer*>(pkd_buffer));

            size_t size = buffer_so.size();
            for (size_t c = 0; c < size; c++) {
                callback(block_id_of(buffer_so.access(0, c)));
            }
        }
    };



    template <typename Fn>
    void for_each_child_node(Fn&& fn) const {
        return Dispatcher::dispatchNotEmpty(allocator(), CowForEachChildFn(), std::forward<Fn>(fn));
    }

    // M1 (docs/merkle-design.md 2.5): the leaf's ChildRef values, the
    // directory's roots; a changed hash is written back.
    struct ForEachChildRefFn {
        template <typename Tree, typename CallbackFn>
        void stream(Tree*, CallbackFn&&){}

        template <typename ID, bool Indexed, typename CallbackFn>
        void stream(
                PackedDataTypeBuffer<
                        PackedDataTypeBufferTypes<
                            ChildRef<ID>,
                            Indexed,
                            1,
                            DTOrdering::UNORDERED
                        >
                >* pkd_buffer,
                CallbackFn&& callback
        )
        {
            using DataType = ChildRef<ID>;
            using Buffer = PackedDataTypeBuffer<
                PackedDataTypeBufferTypes<DataType, Indexed, 1, DTOrdering::UNORDERED>
            >;
            using ExtData = typename DataTypeTraits<DataType>::TypeDimensionsTuple;
            using BufferSO = PackedDataTypeBufferSO<ExtData, Buffer>;

            ExtData ext_data{};
            BufferSO buffer_so(&ext_data, pkd_buffer);

            size_t size = buffer_so.size();
            for (size_t c = 0; c < size; c++)
            {
                const DataType old_ref = buffer_so.access(0, c);
                DataType ref = old_ref;
                callback(ref);
                if (ref.hash() != old_ref.hash())
                {
                    auto state = buffer_so.make_update_state();
                    buffer_so.commit_update(c, 1, state.first, [&](auto, auto) {
                        return ref;
                    });
                }
            }
        }
    };

    template <typename Fn>
    void for_each_child_ref(Fn&& fn) {
        return Dispatcher::dispatchNotEmpty(allocator(), ForEachChildRefFn(), std::forward<Fn>(fn));
    }


    struct DeserializeFn {
        template <typename Tree, typename DeserializationData>
        void stream(Tree* tree, DeserializationData* buf)
        {
            return tree->deserialize(*buf);
        }
    };

    template <typename DeserializationData>
    void deserialize(DeserializationData& buf)
    {
        Base::template deserialize<RootMetadataList>(buf);
        if (buf.overrun || allocator()->elements() < Dispatcher::AllocatorIdxEnd) {
            buf.refuse("a leaf's streams the layout does not have");
            return;
        }
        Dispatcher::dispatchNotEmpty(allocator(), DeserializeFn(), &buf);
    }

};




}



template <typename Types>
struct TypeHash<bt::LeafNode<Types> > {

    using Node = bt::LeafNode<Types>;

    static const uint64_t Value = HashHelper<
            TypeHashV<typename Node::Base>,
            Node::VERSION,
            true,
            TypeHashV<typename Types::Name>
    >;
};


}
