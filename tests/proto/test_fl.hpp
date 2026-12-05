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

// TestFL: a container of the BTFL prototype for white-box tests of the
// prototype itself, with no container API over it. The tests hold its
// bt::ReadCtr / bt::WriteCtr and call the prototype's operations (ctr_*,
// rides, iterators) directly; the containers' own tests then test only what
// they add to the prototype.
//
// Three data streams and the structure stream, so the structure stream's
// alphabet has more than the two symbols of a Multimap:
//
//  - stream 0, keys: UBigInt, MAX-indexed (a key column, as Map's);
//  - stream 1, numbers: UBigInt, SUM-indexed (a measure for SUM guides and
//    side accumulators);
//  - stream 2, strings: Varchar, not indexed (variable-length values);
//  - stream 3, the structure stream: one symbol per element, the number of
//    its data stream.
//
// TestFLV is the same container with Varchar keys in stream 0: its
// branches hold the largest key of each child, a value of variable length,
// so an update of a branch entry may not fit in the node (the split of
// bt_c_branch_variable.hpp). Its keys are the same numbers as TestFL's,
// written by key_text(): order-preserving, of different lengths.
//
// Both are registered for CowProfile (the memory store) by init_test_fl(),
// in the test binary only.

#include <memoria/prototypes/bt/bt_factory.hpp>
#include <memoria/prototypes/bt/bt_structure_chunk.hpp>
#include <memoria/prototypes/bt/rides/standard.hpp>
#include <memoria/containers/multimap/multimap_tools.hpp>

#include <memoria/api/common/ctr_api_btfl.hpp>
#include <memoria/api/common/ctr_input_btfl.hpp>
#include <memoria/core/container/ctr_impl_btfl.hpp>
#include <memoria/core/datatypes/traits.hpp>
#include <memoria/core/datatypes/varchars/varchar_dt.hpp>
#include <memoria/core/reflection/reflection.hpp>
#include <memoria/core/reflection/typehash.hpp>

#include <memoria/profiles/impl/cow_profile.hpp>

#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

namespace memoria::proto {

template <bool VarKeys>
struct TestFLT {
    static constexpr bool var_keys = VarKeys;
};

using TestFL  = TestFLT<false>;
using TestFLV = TestFLT<true>;

template <bool VarKeys>
using TestFLKeyDT = std::conditional_t<VarKeys, Varchar, UBigInt>;

// TestFLV's key of number `n`: its 20 decimal digits, then (n >> 40) % 61
// characters, so keys appended KeyStep apart (test_fl_support.hpp) grow in
// length. The digits order the keys.
inline std::string key_text(uint64_t n)
{
    std::string out = std::to_string(n);
    out.insert(0, 20 - out.size(), '0');
    out.append(static_cast<size_t>((n >> 40) % 61), '~');
    return out;
}

inline uint64_t key_of_text(std::string_view text) {
    return std::stoull(std::string(text.substr(0, 20)));
}

inline constexpr size_t KeysStream    = 0;
inline constexpr size_t NumbersStream = 1;
inline constexpr size_t StringsStream = 2;
inline constexpr size_t DataStreams   = 3;

// The batch input: a buffer per data stream and the structure symbols.
template <bool VarKeys>
class TestFLInputT: public FLCtrBatchInput<TL<
        TL<BatchDTBuffer<TestFLKeyDT<VarKeys>>>,
        TL<BatchDTBuffer<UBigInt>>,
        TL<BatchDTBuffer<Varchar>>
>> {
public:
    BatchDTBuffer<TestFLKeyDT<VarKeys>>& keys() { return this->template get<KeysStream, 1>(); }
    BatchDTBuffer<UBigInt>& numbers() { return this->template get<NumbersStream, 1>(); }
    BatchDTBuffer<Varchar>& strings() { return this->template get<StringsStream, 1>(); }
};

using TestFLInput = TestFLInputT<false>;

template <typename Name>
using TestFLInputOf = TestFLInputT<Name::var_keys>;

}

namespace memoria {

template <bool V, typename Profile>
struct ICtrApiTypes<proto::TestFLT<V>, Profile> {
    using CtrInputBuffer = proto::TestFLInputT<V>;
};

// The interface every container's core implements, and nothing more: TestFL
// has no container API.
template <bool V, typename Profile>
struct ICtrApi<proto::TestFLT<V>, Profile>: public CtrReferenceable<Profile> {
    using CtrSizeT = ApiProfileCtrSizeT<Profile>;
    using CtrInputBuffer = proto::TestFLInputT<V>;

    template <typename ImplProfile>
    static void init_profile_metadata();
};

template <>
struct TypeHash<proto::TestFL>: UInt64Value<HashHelper<7701>> {};

template <>
struct TypeHash<proto::TestFLV>: UInt64Value<HashHelper<7702>> {};

template <bool V>
struct DataTypeTraits<proto::TestFLT<V>> {
    using CxxType   = EmptyType;
    using InputView = EmptyType;
    using Ptr       = EmptyType*;
};

}

namespace memoria::proto {

template <typename Ctx>
struct TestFLChunkTypes: bt::ChunkTypes<Ctx> {};

// One element of TestFL: its stream and its value (a key or a number in
// `num`, a string in `str`).
struct Elem {
    uint8_t stream{};
    uint64_t num{};
    std::string str;

    bool operator==(const Elem&) const = default;
};

// An iterator in stream `Stream` (a data stream, or the structure stream,
// 3): its position there, and the positions in every stream that the ride
// that made it sets (iter_set_leaf_position()). It reads its leaf, and moves
// to the next and the previous leaf.
template <typename Ctx, size_t Stream = 3>
class TestFLChunk: public bt::BlockIterState<Ctx> {
    using Base = bt::BlockIterState<Ctx>;

    template <size_t S>
    struct GetStruct {
        template <typename LeafNodeSO>
        auto treeNode(const LeafNodeSO& node) {
            return node.template substream<IntList<S, 1>>();
        }
    };

    template <size_t S>
    auto data_struct() const {
        return Base::ctr().leaf_dispatcher().dispatch(Base::path().leaf(), GetStruct<S>{});
    }

public:
    using CtrSizeT = ProfileCtrSizeT<typename Ctx::profile>;

    static constexpr size_t StreamIdx = Stream;

protected:
    CtrSizeT size_{};
    bool before_start_{};

public:
    CtrSizeT leaf_pos() const { return Base::iter_leaf_position(Stream); }

    bool is_before_start() const { return before_start_; }
    bool is_after_end() const { return leaf_pos() >= size_; }

    // The size of the iterator's stream in the leaf.
    CtrSizeT leaf_size() const { return size_; }

    CtrSizeT entry_offset_in_chunk() const { return leaf_pos(); }
    CtrSizeT chunk_offset() const { return Base::iter_leaf_prefix(Stream); }
    CtrSizeT entry_offset() const { return chunk_offset() + entry_offset_in_chunk(); }

    // The size of stream S in the leaf.
    size_t leaf_stream_size(size_t s) const {
        return static_cast<size_t>(Base::ctr().ctr_leaf_sizes(Base::path().leaf())[s]);
    }

    // The leaf's elements, in the order of its structure stream.
    std::vector<Elem> leaf_elements() const
    {
        auto seq = data_struct<3>();
        auto keys = data_struct<0>();
        auto nums = data_struct<1>();
        auto strs = data_struct<2>();

        std::vector<Elem> out;
        size_t idx[3]{};
        for (size_t c = 0; c < seq.size(); c++) {
            const auto s = static_cast<uint8_t>(seq.access(c));
            Elem e{s, 0, {}};
            if (s == 0) {
                if constexpr (Ctx::name::var_keys) {
                    e.num = key_of_text(std::string_view(keys.access(0, idx[0]++)));
                }
                else {
                    e.num = keys.access(0, idx[0]++);
                }
            }
            else if (s == 1) {
                e.num = nums.access(0, idx[1]++);
            }
            else {
                e.str = std::string(strs.access(0, idx[2]++));
            }
            out.push_back(std::move(e));
        }
        return out;
    }

    void reset_state() noexcept {
        Base::reset_state();
    }

    void finish_ride(size_t pos, size_t size, bool before_start)
    {
        Base::iter_set_leaf_position(static_cast<CtrSizeT>(pos), Stream);
        size_ = static_cast<CtrSizeT>(size);
        before_start_ = before_start;
    }

    EmptyType prepare_next_leaf() const { return EmptyType{}; }
    EmptyType prepare_prev_leaf() const { return EmptyType{}; }

    void on_next_leaf(EmptyType) {
        finish_ride(0, leaf_stream_size(Stream), false);
    }

    void on_prev_leaf(EmptyType) {
        finish_ride(0, leaf_stream_size(Stream), false);
    }

    void iter_reset_caches() {
        size_ = static_cast<CtrSizeT>(leaf_stream_size(Stream));
    }
};

template <typename Ctx>
struct MEMORIA_PART(bt::Access::read) ReadPart {
    using MyType = bt::ReadCtr<Ctx>;

    using CtrSizeT = ProfileCtrSizeT<typename Ctx::profile>;
    using ChunkT = TestFLChunk<Ctx, 3>;
    using ChunkPtrT = IterSharedPtr<ChunkT>;

    template <size_t S>
    using StreamChunkT = TestFLChunk<Ctx, S>;

    using CtrInputBuffer = TestFLInputOf<typename Ctx::name>;

    static constexpr int StructureStream = static_cast<int>(Ctx::layout::StructureStreamIdx);

    using BranchNodeExtData = typename Ctx::nodes::BranchNodeExtData;
    using LeafNodeExtData = typename Ctx::nodes::LeafNodeExtData;

    // No types to configure.
    void configure_types(this MyType&, const typename Ctx::name&, BranchNodeExtData&, LeafNodeExtData&) {}

    // Element `pos` of stream 0 (ctr_remove_positions() seeks by it).
    Expected<IterSharedPtr<StreamChunkT<0>>> ctr_seek_key(this const MyType& self, CtrSizeT pos) {
        return self.template ctr_ride_root<bt::rides::standard::seek>(std::type_identity<StreamChunkT<0>>{}, static_cast<uint64_t>(pos));
    }

    // Element `pos` of the structure stream (its end: the size).
    Expected<ChunkPtrT> ctr_seek_ss(this const MyType& self, CtrSizeT pos)
    {
        static constexpr bt::rides::Ride seek_ss = bt::rides::ride({
            .name  = "seek_ss",
            .start = bt::rides::from_root,
            .guide = bt::rides::gt(bt::rides::size(bt::rides::stream(StructureStream))),
        });

        return self.template ctr_ride_root<seek_ss>(std::type_identity<ChunkT>{}, static_cast<uint64_t>(pos));
    }

    // The prototype's entry positions (ctr_remove(), ctr_remove_from(),
    // ctr_remove_up_to()): those of the structure stream.
    Expected<ChunkPtrT> ctr_seek_entry(this const MyType& self, CtrSizeT pos) {
        return self.ctr_seek_ss(pos);
    }

    // Element `pos` of data stream S (its end: the stream's size).
    template <int S>
    Expected<IterSharedPtr<StreamChunkT<S>>> ctr_seek_in(this const MyType& self, CtrSizeT pos)
    {
        static constexpr bt::rides::Ride seek_in = bt::rides::ride({
            .name  = "seek_in",
            .start = bt::rides::from_root,
            .guide = bt::rides::gt(bt::rides::size(bt::rides::stream(S))),
        });

        return self.template ctr_ride_root<seek_in>(std::type_identity<StreamChunkT<S>>{}, static_cast<uint64_t>(pos));
    }

    // The size of the structure stream: every element of every stream.
    CtrSizeT ss_size(this const MyType& self) {
        return value_or_throw(self.ctr_sizes())[StructureStream];
    }
};

template <typename Ctx>
struct MEMORIA_PART(bt::Access::write) WritePart {
    using MyType = bt::WriteCtr<Ctx>;

    using CtrSizeT = ProfileCtrSizeT<typename Ctx::profile>;
    using CtrInputBuffer = TestFLInputOf<typename Ctx::name>;

    // Inserts what `producer` writes at position `pos` of the structure
    // stream; the iterator after the inserted elements.
    Expected<IterSharedPtr<bt::BlockIterState<Ctx>>> ctr_insert_ss(this MyType& self, CtrSizeT pos,
            CtrBatchInputFn<CtrInputBuffer> producer)
    {
        LOGOS_TRY(auto ii, self.ctr_seek_ss(pos));
        return self.ctr_insert_batch(std::move(ii), producer);
    }

    // Removes the elements [from, to) of the structure stream through
    // ctr_remove_range(); the iterator it returns.
    Expected<IterSharedPtr<bt::BlockIterState<Ctx>>> ctr_remove_ss(this MyType& self, CtrSizeT from, CtrSizeT to)
    {
        LOGOS_TRY(auto ii, self.ctr_seek_ss(from));
        LOGOS_TRY(auto jj, self.ctr_seek_ss(to));
        return self.ctr_remove_range(std::move(ii), std::move(jj));
    }
};

}

namespace memoria::bt::factory {

template <>
inline constexpr ContainerSpec ctr_spec<proto::TestFL> = SpecBuilder(^^proto::TestFL)
    .stream(^^multimap::MMapBranchStructTF)
        .group({^^StreamSize})
        .group({^^typename multimap::MMapKeyStructTF<UBigInt>::Type})
    .stream(^^multimap::MMapBranchStructTF)
        .group({^^StreamSize})
        .group({^^typename multimap::MMapSumKeyStructTF<UBigInt>::Type})
    .stream(^^multimap::MMapBranchStructTF)
        .group({^^StreamSize})
        .group({^^typename multimap::MMapValueStructTF<Varchar>::Type})
    .structure_stream(^^multimap::MMapBranchStructTF)
    // The smallest index block: the proto tests run a container with a
    // block other than the default. TestFLV keeps the default.
    .structure_index_block(64)
    .parts({^^proto::ReadPart, ^^proto::WritePart})
    .build();

template <>
inline constexpr ContainerSpec ctr_spec<proto::TestFLV> = SpecBuilder(^^proto::TestFLV)
    .stream(^^multimap::MMapBranchStructTF)
        .group({^^StreamSize})
        .group({^^typename multimap::MMapKeyStructTF<Varchar>::Type})
    .stream(^^multimap::MMapBranchStructTF)
        .group({^^StreamSize})
        .group({^^typename multimap::MMapSumKeyStructTF<UBigInt>::Type})
    .stream(^^multimap::MMapBranchStructTF)
        .group({^^StreamSize})
        .group({^^typename multimap::MMapValueStructTF<Varchar>::Type})
    .structure_stream(^^multimap::MMapBranchStructTF)
    .parts({^^proto::ReadPart, ^^proto::WritePart})
    .build();

}

namespace memoria::proto {

template <typename Profile, typename Name = TestFL>
using TestFLCtx = bt::Ctx<Profile, Name>;

template <typename Profile, typename Name = TestFL>
using TestFLRead = bt::ReadCtr<TestFLCtx<Profile, Name>>;

template <typename Profile, typename Name = TestFL>
using TestFLWrite = bt::WriteCtr<TestFLCtx<Profile, Name>>;

// Registers the types of TestFL and TestFLV and their CowProfile instances
// (once).
void init_test_fl();

}
