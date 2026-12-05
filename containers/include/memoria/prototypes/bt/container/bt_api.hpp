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

// The interface adaptors of every B-tree container (factory/assembly.hpp):
// the virtual functions of CtrReferenceable, forwarded to the parts that
// implement them. Each forwarder names its part.

#pragma once

#include <memoria/prototypes/bt/factory/assembly.hpp>

namespace memoria::bt {

template <typename Ctx> struct BasePart;
template <typename Ctx> struct ChecksPart;
template <typename Ctx> struct FindPart;
template <typename Ctx> struct BlockPart;
template <typename Ctx> struct BaseWPart;
template <typename Ctx> struct CoWOpsWPart;
template <typename Ctx> struct NoCoWOpsWPart;

template <typename Ctx, typename Base>
struct ReadApi: Base {
    using MyType    = ReadCtr<Ctx>;
    using ProfileT  = typename Ctx::profile;
    using CtrID     = ProfileCtrID<ProfileT>;

    MyType& adapted() noexcept { return static_cast<MyType&>(*this); }
    const MyType& adapted() const noexcept { return static_cast<const MyType&>(*this); }

    int32_t get_new_block_size() const override {
        return adapted().BasePart<Ctx>::get_new_block_size();
    }

    Optional<U8String> get_ctr_property(U8StringView key) const override {
        return adapted().BasePart<Ctx>::get_ctr_property(key);
    }

    size_t ctr_properties() const override {
        return adapted().BasePart<Ctx>::ctr_properties();
    }

    void for_each_ctr_property(std::function<void (U8StringView, U8StringView)> consumer) const override {
        return adapted().BasePart<Ctx>::for_each_ctr_property(consumer);
    }

    Optional<CtrID> get_ctr_reference(U8StringView key) const override {
        return adapted().BasePart<Ctx>::get_ctr_reference(key);
    }

    size_t ctr_references() const override {
        return adapted().BasePart<Ctx>::ctr_references();
    }

    void for_each_ctr_reference(std::function<void (U8StringView, const CtrID&)> consumer) const override {
        return adapted().BasePart<Ctx>::for_each_ctr_reference(consumer);
    }

    void check(const CheckResultConsumerFn& fn) const override {
        return adapted().ChecksPart<Ctx>::check(fn);
    }

    CtrBlockPtr<ApiProfile<ProfileT>> root_block() override {
        return adapted().BlockPart<Ctx>::root_block();
    }

    CtrBlockPtr<ApiProfile<ProfileT>> find_block(const AnyID& block_id) override {
        return adapted().BlockPart<Ctx>::find_block(block_id);
    }

    size_t tree_height() const override {
        return adapted().BlockPart<Ctx>::tree_height();
    }

    CtrStats stats(bool count_nodes) const override {
        return adapted().BlockPart<Ctx>::stats(count_nodes);
    }

    // No container prints its leaves.
    void dump_leafs(ApiProfileCtrSizeT<ApiProfile<ProfileT>>) override {}
};


template <typename Ctx, typename Base>
struct WriteApi: Base {
    using MyType    = WriteCtr<Ctx>;
    using ProfileT  = typename Ctx::profile;
    using CtrID     = ProfileCtrID<ProfileT>;
    using TreePathT = typename Ctx::nodes::TreePathT;

    // The parts of the CoW or the non-CoW profile.
    using OpsPart = std::conditional_t<profiles::profile_value<ProfileT, "cow">, CoWOpsWPart<Ctx>, NoCoWOpsWPart<Ctx>>;

    MyType& adapted() noexcept { return static_cast<MyType&>(*this); }

    void set_new_block_size(int32_t block_size) override {
        return adapted().BaseWPart<Ctx>::set_new_block_size(block_size);
    }

    void set_ctr_property(U8StringView key, U8StringView value) override {
        return adapted().BaseWPart<Ctx>::set_ctr_property(key, value);
    }

    void remove_ctr_property(U8StringView key) override {
        return adapted().BaseWPart<Ctx>::remove_ctr_property(key);
    }

    void set_ctr_properties(const std::vector<std::pair<U8String, U8String>>& entries) override {
        return adapted().BaseWPart<Ctx>::set_ctr_properties(entries);
    }

    void set_ctr_reference(U8StringView key, const CtrID& value) override {
        return adapted().BaseWPart<Ctx>::set_ctr_reference(key, value);
    }

    void remove_ctr_reference(U8StringView key) override {
        return adapted().BaseWPart<Ctx>::remove_ctr_reference(key);
    }

    void set_ctr_references(const std::vector<std::pair<U8String, CtrID>>& entries) override {
        return adapted().BaseWPart<Ctx>::set_ctr_references(entries);
    }

    void drop() override {
        return adapted().OpsPart::drop();
    }

    void cleanup() override {
        return adapted().OpsPart::cleanup();
    }

    Expected<void> writable_update_path(TreePathT& path, size_t level) override {
        return adapted().ctr_update_path(path, level);
    }

    Expected<void> writable_cow_clone_path(TreePathT& path, size_t level) override {
        return adapted().ctr_cow_clone_path(path, level);
    }
};

}
