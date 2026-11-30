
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


#include <memoria/containers/map/map_names.hpp>
#include <memoria/containers/map/map_tools.hpp>
#include <memoria/containers/map/map_chunk_impl.hpp>

#include <memoria/core/container/container.hpp>
#include <memoria/prototypes/bt/factory/assembly.hpp>
#include <memoria/prototypes/bt/container/bt_api.hpp>

#include <memoria/core/tools/optional.hpp>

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

    bool upsert_key(this MyType& self, const KeyView& key, const ValueView& value)
    {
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
      return self.ctr_mutate([&]() -> Expected<bool> {
        LOGOS_TRY(auto iter, self.ctr_map_find(key));

        if (iter->is_found(key))
        {
          LOGOS_TRY_VOID(self.ctr_remove_map_entry(std::move(iter)));
          return true;
        }

        return false;
      });
    }


    ChunkSharedPtr append(this MyType& self, CtrBatchInputFn<CtrInputBuffer> producer)
    {
        return self.ctr_mutate([&]() -> Expected<ChunkSharedPtr> {

            LOGOS_TRY(auto size, self.ctr_size());
            LOGOS_TRY(auto iter, self.ctr_seek_entry(size));

            LOGOS_TRY(auto jj, self.ctr_insert_batch(std::move(iter), producer));
            return memoria_static_pointer_cast<ChunkImplT>(jj);
        });
    }

    ChunkSharedPtr prepend(this MyType& self, CtrBatchInputFn<CtrInputBuffer> producer)
    {
        return self.ctr_mutate([&]() -> Expected<ChunkSharedPtr> {
            LOGOS_TRY(auto iter, self.ctr_seek_entry(0));
            LOGOS_TRY(auto jj, self.ctr_insert_batch(std::move(iter), producer));
            return memoria_static_pointer_cast<ChunkImplT>(jj);
        });
    }

    ChunkSharedPtr insert(this MyType& self, KeyView before, CtrBatchInputFn<CtrInputBuffer> producer)
    {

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






    Optional<DTView<Value>> remove_and_return(this MyType& self, const KeyView& key)
    {
        return self.ctr_mutate([&]() -> Expected<Optional<DTView<Value>>> {

            LOGOS_TRY(auto iter, self.ctr_map_find(key));

            if (iter->is_found(key))
            {
                auto val = iter->current_value();
                LOGOS_TRY_VOID(self.ctr_remove_map_entry(std::move(iter)));
                return Optional<DTView<Value>>{val};
            }
            else {
                return Optional<DTView<Value>>{};
            }
        });
    }

    Optional<DTView<Value>> replace_and_return(this MyType& self, const KeyView& key, const ValueView& value)
    {
      return self.ctr_mutate([&]() -> Expected<Optional<DTView<Value>>> {

        LOGOS_TRY(auto iter, self.ctr_map_find(key));

        if (iter->is_found(key))
        {
          auto prev = iter->current_value();
          LOGOS_TRY_VOID(self.ctr_update_map_entry(std::move(iter), value));
          return Optional<DTView<Value>>{prev};
        }
        else {
          LOGOS_TRY_VOID(self.ctr_insert_map_entry(std::move(iter), key, value));
          return Optional<DTView<Value>>{};
        }
      });
    }


    void with_value(this MyType& self, KeyView key,
            std::function<Optional<DTView<Value>> (Optional<DTView<Value>>)> value_fn)
    {
      using OptionalValue = Optional<DTView<Value>>;

      auto iter = value_or_throw(self.ctr_map_find(key));
      if (iter->is_found(key))
      {
        auto new_value = value_fn(iter->current_value());
        self.ctr_mutate([&]() -> Expected<void> {
          if (new_value) {
            return self.ctr_update_map_entry(std::move(iter), new_value.value());
          }
          else {
            return self.ctr_remove_map_entry(std::move(iter));
          }
        });
      }
      else {
        auto value = value_fn(OptionalValue{});
        if (value) {
          self.ctr_mutate([&]() -> Expected<void> {
            return self.ctr_insert_map_entry(std::move(iter), key, value.value());
          });
        }
      }
    }

    void remove(this MyType& self, CtrSizeT from, CtrSizeT to)
    {
        self.ctr_mutate([&]{
            return self.ctr_remove(from, to);
        }, 2);
    }

    void remove_from(this MyType& self, CtrSizeT from) {
        self.ctr_mutate([&]{
            return self.ctr_remove_from(from);
        }, 2);
    }

    void remove_up_to(this MyType& self, CtrSizeT pos) {
        self.ctr_mutate([&]{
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

    Optional<DTView<Value>> remove_and_return(const KeyView& key) override {
        return this->adapted().Part::remove_and_return(key);
    }

    Optional<DTView<Value>> replace_and_return(const KeyView& key, const ValueView& value) override {
        return this->adapted().Part::replace_and_return(key, value);
    }

    void with_value(KeyView key, std::function<Optional<DTView<Value>> (Optional<DTView<Value>>)> value_fn) override {
        return this->adapted().Part::with_value(key, value_fn);
    }
};

}
