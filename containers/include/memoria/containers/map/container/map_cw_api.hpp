
// Copyright 2014-2025 Victor Smirnov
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


#include <memoria/api/common/ordered_batch.hpp>
#include <memoria/containers/map/map_names.hpp>
#include <memoria/containers/map/map_tools.hpp>
#include <memoria/containers/map/map_chunk_impl.hpp>

#include <memoria/core/container/container.hpp>
#include <memoria/prototypes/bt/factory/assembly.hpp>
#include <memoria/prototypes/bt/container/bt_api.hpp>

#include <memoria/core/tools/optional.hpp>

#include <limits>
#include <tuple>
#include <vector>

namespace memoria {

namespace map {

template <typename Ctx>
struct MEMORIA_PART(bt::Access::write) CtrWApiPart {
    using MyType = bt::WriteCtr<Ctx>;


    // Types: the context Ctx

    using TreeNodePtr = typename Ctx::nodes::TreeNodePtr;
    using Position = typename Ctx::layout::Position;
    using BranchNodeEntry = typename Ctx::layout::BranchNodeEntry;
    using Profile = typename Ctx::profile;
    using ApiProfileT = ApiProfile<typename Ctx::profile>;
    using CtrSizeT = ProfileCtrSizeT<typename Ctx::profile>;
    using ShuttleTypes = bt::ShuttleTypes<Ctx>;

    using Key = bt::ctr_param<Ctx, "key">;
    using Value = bt::ctr_param<Ctx, "value">;

    using KeyView   = typename DataTypeTraits<Key>::ViewType;
    using ValueView = typename DataTypeTraits<Value>::ViewType;

    // The owned value the API returns (the API profile's, bindings.hpp).
    using OwnedValue = profiles::ApiValueT<ApiProfileT, Value>;

    using MapChunkT = MapChunk<Key, Value, ApiProfile<Profile>>;
    using ChunkSharedPtr = IterSharedPtr<MapChunkT>;

    using MapChunkTypes = typename map::CtrRApiPart<Ctx>::MapChunkTypes;

    using ChunkImplT = MapChunkImpl<MapChunkTypes>;


    template <typename LeafPath>
    using TargetType = typename Ctx::layout::template TargetType<LeafPath>;

    using KeysPath = typename map::CtrRApiPart<Ctx>::KeysPath;
    using ValuesPath = typename map::CtrRApiPart<Ctx>::ValuesPath;



    using CtrInputBuffer = typename ICtrApiTypes<typename Ctx::name, typename Ctx::profile>::CtrInputBuffer;


    // The container API. TEMPORARY: it still throws; each mutation runs
    // through ctr_mutate(), which reserves space first and fails the
    // snapshot if the B-tree returns an error halfway.

    // The bytes of a view's data, for a variable-size datatype (0 for a
    // fixed-size one).
    template <typename DT>
    static size_t ctr_view_data_size(const typename DataTypeTraits<DT>::ViewType& view)
    {
        using Traits = DataTypeTraits<DT>;
        if constexpr (Traits::isFixedSize) {
            return 0;
        }
        else if constexpr (requires { Traits::describe_data(view); }) {
            size_t size = 0;
            std::apply([&](const auto&... span) {
                ((size += span.size() * sizeof(typename std::remove_cvref_t<decltype(span)>::value_type)), ...);
            }, Traits::describe_data(view));
            return size;
        }
        else {
            return std::numeric_limits<size_t>::max();
        }
    }

    // A batch of Writ keys is converted to the declared key type as the
    // producer appends to it (writ_key_input.hpp).
    Expected<void> ctr_prepare_batch_input(this const MyType& self, CtrInputBuffer& input)
        requires std::is_same_v<Key, WritKey>
    {
        return bt::WritKeyExtData<Ctx, KeysPath>::prepare_batch(self.leaf_node_ext_data(), input.keys());
    }

    // A filled batch of Writ keys: of the declared key type, checked once.
    Expected<void> ctr_check_batch_input(this const MyType& self, const CtrInputBuffer& input)
        requires std::is_same_v<Key, WritKey>
    {
        return bt::WritKeyExtData<Ctx, KeysPath>::check_batch(self.leaf_node_ext_data(), input.keys());
    }

    // An entry of a variable-size key or value too large for a leaf is
    // refused before a mutation (it would fail halfway, and so the
    // snapshot): an INVALID_ARGUMENT error, the snapshot stays usable. Small
    // ones (an eighth of a leaf at most) are not looked at: they fit.
    // A Writ key not of the container's key type is refused here too.
    Expected<void> ctr_check_map_entry(this const MyType& self, const KeyView& key, const ValueView& value)
    {
        LOGOS_TRY_VOID(self.ctr_check_key(key));

        if constexpr (!(DataTypeTraits<Key>::isFixedSize && DataTypeTraits<Value>::isFixedSize))
        {
            size_t data_size = ctr_view_data_size<Key>(key);
            size_t value_size = ctr_view_data_size<Value>(value);
            data_size = value_size > std::numeric_limits<size_t>::max() - data_size
                    ? std::numeric_limits<size_t>::max() : data_size + value_size;

            LOGOS_TRY(int32_t leaf_size, self.ctr_new_leaf_size());
            if (data_size > static_cast<size_t>(leaf_size) / 8)
            {
                LOGOS_TRY(bool fits, self.template ctr_entry_fits_empty_leaf<0>(
                    map::KeyValueEntry<KeyView, ValueView, CtrSizeT>(key, value)
                ));
                if (MMA_UNLIKELY(!fits)) {
                    return make_error(ErrorCode::INVALID_ARGUMENT,
                        "An entry of {} bytes does not fit a leaf of {} bytes of container {}",
                        data_size, leaf_size, self.name());
                }
            }
        }

        return {};
    }

    bool upsert_key(this MyType& self, const KeyView& key, const ValueView& value)
    {
      value_or_throw(self.ctr_check_map_entry(key, value));
      return self.ctr_mutate([&]() -> Expected<bool> {
        LOGOS_TRY(auto iter, self.ctr_map_find(key));

        if (iter->is_found(key))
        {
          LOGOS_TRY_VOID(self.ctr_update_map_entry(std::move(iter), value));
          return true;
        }
        else {
          LOGOS_TRY_VOID(self.ctr_insert_map_entry(std::move(iter), key, value));
          return false;
        }
      });
    }



    bool remove_key(this MyType& self, const KeyView& key)
    {
      // Before the mutation: a refused key leaves the snapshot usable.
      value_or_throw(self.ctr_check_key(key));
      return self.ctr_mutate_freeing([&]() -> Expected<bool> {
        LOGOS_TRY(auto iter, self.ctr_map_find(key));

        if (iter->is_found(key))
        {
          LOGOS_TRY_VOID(self.ctr_remove_map_entry(std::move(iter)));
          return true;
        }

        return false;
      });
    }


    // The keys around position `pos`, owned: the bounds of a batch there
    // (api/common/ordered_batch.hpp).
    KeyBounds<Key> ctr_key_bounds(this const MyType& self, CtrSizeT pos)
    {
        KeyBounds<Key> bounds;
        const auto size = self.size();
        if (pos > 0) {
            bounds.lower = DTValue<Key>(dt_view<Key>(self.seek_entry(pos - 1)->current_key()));
        }
        if (pos < size) {
            bounds.upper = DTValue<Key>(dt_view<Key>(self.seek_entry(pos)->current_key()));
        }
        return bounds;
    }

    ChunkSharedPtr append(this MyType& self, CtrBatchInputFn<CtrInputBuffer> producer)
    {
        producer = ordered_batches<Key>(std::move(producer), self.ctr_key_bounds(self.size()));
        return self.ctr_mutate([&]() -> Expected<ChunkSharedPtr> {

            LOGOS_TRY(auto size, self.ctr_size());
            LOGOS_TRY(auto iter, self.ctr_seek_entry(size));

            LOGOS_TRY(auto jj, self.ctr_insert_batch(std::move(iter), producer));
            return memoria_static_pointer_cast<ChunkImplT>(jj);
        });
    }

    ChunkSharedPtr prepend(this MyType& self, CtrBatchInputFn<CtrInputBuffer> producer)
    {
        producer = ordered_batches<Key>(std::move(producer), self.ctr_key_bounds(0));
        return self.ctr_mutate([&]() -> Expected<ChunkSharedPtr> {
            LOGOS_TRY(auto iter, self.ctr_seek_entry(0));
            LOGOS_TRY(auto jj, self.ctr_insert_batch(std::move(iter), producer));
            return memoria_static_pointer_cast<ChunkImplT>(jj);
        });
    }

    ChunkSharedPtr insert(this MyType& self, KeyView before, CtrBatchInputFn<CtrInputBuffer> producer)
    {
        producer = ordered_batches<Key>(std::move(producer),
                                        self.ctr_key_bounds(self.find(before)->entry_offset()));

        auto iter = value_or_throw(self.ctr_map_find(before));

        if (iter->is_found(before))
        {
            MEMORIA_MAKE_GENERIC_ERROR("Requested key is found. Can't insert enties this way.").do_throw();
        }
        else {
            return self.ctr_mutate([&]() -> Expected<ChunkSharedPtr> {
                LOGOS_TRY(auto jj, self.ctr_insert_batch(std::move(iter), producer));
                return memoria_static_pointer_cast<ChunkImplT>(jj);
            });
        }
    }






    Optional<OwnedValue> remove_and_return(this MyType& self, const KeyView& key)
    {
        value_or_throw(self.ctr_check_key(key));
        return self.ctr_mutate_freeing([&]() -> Expected<Optional<OwnedValue>> {

            LOGOS_TRY(auto iter, self.ctr_map_find(key));

            if (iter->is_found(key))
            {
                // A copy: a view would borrow the leaf the removal changes.
                OwnedValue val(dt_view<Value>(iter->current_value()));
                LOGOS_TRY_VOID(self.ctr_remove_map_entry(std::move(iter)));
                return Optional<OwnedValue>{std::move(val)};
            }
            else {
                return Optional<OwnedValue>{};
            }
        });
    }

    Optional<OwnedValue> replace_and_return(this MyType& self, const KeyView& key, const ValueView& value)
    {
      value_or_throw(self.ctr_check_map_entry(key, value));
      return self.ctr_mutate([&]() -> Expected<Optional<OwnedValue>> {

        LOGOS_TRY(auto iter, self.ctr_map_find(key));

        if (iter->is_found(key))
        {
          // A copy: a view would borrow the leaf the update changes.
          OwnedValue prev(dt_view<Value>(iter->current_value()));
          LOGOS_TRY_VOID(self.ctr_update_map_entry(std::move(iter), value));
          return Optional<OwnedValue>{std::move(prev)};
        }
        else {
          LOGOS_TRY_VOID(self.ctr_insert_map_entry(std::move(iter), key, value));
          return Optional<OwnedValue>{};
        }
      });
    }


    void with_value(this MyType& self, KeyView key,
            std::function<Optional<DTRef<Value>> (Optional<DTRef<Value>>)> value_fn)
    {
      using OptionalValue = Optional<DTRef<Value>>;

      auto iter = value_or_throw(self.ctr_map_find(key));
      if (iter->is_found(key))
      {
        // The new value, owned: value_fn() may return a view of the leaf
        // the update changes (the value it got, or a part of it).
        Optional<DTValue<Value>> new_value;
        const uint64_t mutations = self.mutations_;
        {
          auto fn_value = value_fn(iter->current_value());
          if (fn_value) {
            new_value = dt_value<Value>(fn_value.value());
          }
        }
        self.ctr_check_unchanged_by(mutations, "with_value()");
        if (new_value) {
          value_or_throw(self.ctr_check_map_entry(key, dt_view<Value>(new_value.value())));
        }
        self.ctr_mutate([&]() -> Expected<void> {
          if (new_value) {
            return self.ctr_update_map_entry(std::move(iter), dt_view<Value>(new_value.value()));
          }
          else {
            return self.ctr_remove_map_entry(std::move(iter));
          }
        });
      }
      else {
        const uint64_t mutations = self.mutations_;
        auto value = value_fn(OptionalValue{});
        self.ctr_check_unchanged_by(mutations, "with_value()");
        if (value) {
          value_or_throw(self.ctr_check_map_entry(key, value.value()));
          self.ctr_mutate([&]() -> Expected<void> {
            return self.ctr_insert_map_entry(std::move(iter), key, value.value());
          });
        }
      }
    }

    void remove(this MyType& self, CtrSizeT from, CtrSizeT to)
    {
        self.check_remove_range(from, to);
        self.ctr_mutate_freeing([&]{
            return self.ctr_remove(from, to);
        }, 2);
    }

    void remove_from(this MyType& self, CtrSizeT from) {
        self.check_remove_range(from, self.size());
        self.ctr_mutate_freeing([&]{
            return self.ctr_remove_from(from);
        }, 2);
    }

    void remove_up_to(this MyType& self, CtrSizeT pos) {
        self.check_remove_range(0, pos);
        self.ctr_mutate_freeing([&]{
            return self.ctr_remove_up_to(pos);
        }, 2);
    }

    template <typename IterT>
    Expected<void> ctr_remove_map_entry(this MyType& self, IterT&& iter)
    {
      auto idx = iter->iter_leaf_position();
      LOGOS_TRY_VOID(self.ctr_remove_entry(iter->path(), idx));
      return {};
    }

    template <typename IterT>
    Expected<void> ctr_insert_map_entry(this MyType& self, IterT&& iter, KeyView key, ValueView value) {
      LOGOS_TRY_VOID(self.ctr_insert_entry(
          std::move(iter),
          map::KeyValueEntry<KeyView, ValueView, CtrSizeT>(key, value)
      ));
      return {};
    }

    template <typename IterT>
    Expected<void> ctr_update_map_entry(this MyType& self, IterT&& iter, ValueView value)
    {
      LOGOS_TRY_VOID(self.template ctr_update_entry2<ValuesPath>(std::move(iter), map::ValueBuffer<ValueView>(value)));
      return {};
    }
};

} // namespace map


}

namespace memoria::map {

// The write functions of ICtrApi<Map<K, V>>.
template <typename Ctx, typename Base>
struct WriteApi: Base {
    using Part          = CtrWApiPart<Ctx>;
    using Key           = typename Part::Key;
    using Value         = typename Part::Value;
    using KeyView       = typename Part::KeyView;
    using ValueView     = typename Part::ValueView;
    using CtrInputBuffer = typename Part::CtrInputBuffer;
    using CtrSizeT      = ApiProfileCtrSizeT<ApiProfile<typename Ctx::profile>>;
    using ChunkPtr      = IterSharedPtr<MapChunk<Key, Value, ApiProfile<typename Ctx::profile>>>;
    using OwnedValue    = profiles::ApiValueT<ApiProfile<typename Ctx::profile>, Value>;

    void remove(CtrSizeT from, CtrSizeT to) override {
        return this->adapted().Part::remove(from, to);
    }

    void remove_from(CtrSizeT from) override {
        return this->adapted().Part::remove_from(from);
    }

    void remove_up_to(CtrSizeT pos) override {
        return this->adapted().Part::remove_up_to(pos);
    }

    bool upsert_key(const KeyView& key, const ValueView& value) override {
        return this->adapted().Part::upsert_key(key, value);
    }

    bool remove_key(const KeyView& key) override {
        return this->adapted().Part::remove_key(key);
    }

    ChunkPtr append(CtrBatchInputFn<CtrInputBuffer> producer) override {
        return this->adapted().Part::append(producer);
    }

    ChunkPtr prepend(CtrBatchInputFn<CtrInputBuffer> producer) override {
        return this->adapted().Part::prepend(producer);
    }

    ChunkPtr insert(const KeyView& before, CtrBatchInputFn<CtrInputBuffer> producer) override {
        return this->adapted().Part::insert(before, producer);
    }

    Optional<OwnedValue> remove_and_return(const KeyView& key) override {
        return this->adapted().Part::remove_and_return(key);
    }

    Optional<OwnedValue> replace_and_return(const KeyView& key, const ValueView& value) override {
        return this->adapted().Part::replace_and_return(key, value);
    }

    void with_value(KeyView key, std::function<Optional<DTRef<Value>> (Optional<DTRef<Value>>)> value_fn) override {
        return this->adapted().Part::with_value(key, value_fn);
    }
};

}
