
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
#include <memoria/core/container/macros.hpp>

#include <memoria/core/tools/optional.hpp>

#include <vector>

namespace memoria {

MEMORIA_V1_CONTAINER_PART_BEGIN(map::CtrWApiName)

    using Types = typename Base::Types;

    using typename Base::TreeNodePtr;
    using typename Base::Position;
    using typename Base::BranchNodeEntry;
    using typename Base::Profile;
    using typename Base::ApiProfileT;
    using typename Base::CtrSizeT;
    using typename Base::ShuttleTypes;

    using Key   = typename Types::Key;
    using Value = typename Types::Value;

    using KeyView   = typename DataTypeTraits<Key>::ViewType;
    using ValueView = typename DataTypeTraits<Value>::ViewType;

    using MapChunkT = MapChunk<Key, Value, ApiProfile<Profile>>;
    using ChunkSharedPtr = IterSharedPtr<MapChunkT>;

    using typename Base:: MapChunkTypes;

    using ChunkImplT = MapChunkImpl<MapChunkTypes>;


    template <typename LeafPath>
    using TargetType = typename Types::template TargetType<LeafPath>;

    using typename Base::KeysPath;
    using typename Base::ValuesPath;

    template <typename ShuttleTypes>
    using FindShuttle = bt::FindForwardShuttle<ShuttleTypes, KeysPath, ChunkImplT>;


    using CtrInputBuffer = typename Types::CtrInputBuffer;


    // The container API. TEMPORARY: it still throws; each mutation runs
    // through ctr_mutate(), which reserves space first and fails the
    // snapshot if the B-tree returns an error halfway.

    bool upsert_key(const KeyView& key, const ValueView& value)
    {
      return self().ctr_mutate([&]() -> Expected<bool> {
        auto& self = this->self();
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



    bool remove_key(const KeyView& key)
    {
      return self().ctr_mutate([&]() -> Expected<bool> {
        auto& self = this->self();
        LOGOS_TRY(auto iter, self.ctr_map_find(key));

        if (iter->is_found(key))
        {
          LOGOS_TRY_VOID(self.ctr_remove_map_entry(std::move(iter)));
          return true;
        }

        return false;
      });
    }


    ChunkSharedPtr append(CtrBatchInputFn<CtrInputBuffer> producer)
    {
        return self().ctr_mutate([&]() -> Expected<ChunkSharedPtr> {
            auto& self = this->self();

            LOGOS_TRY(auto size, self.ctr_size());
            LOGOS_TRY(auto iter, self.ctr_seek_entry(size));

            LOGOS_TRY(auto jj, self.ctr_insert_batch(std::move(iter), producer));
            return memoria_static_pointer_cast<ChunkImplT>(jj);
        });
    }

    ChunkSharedPtr prepend(CtrBatchInputFn<CtrInputBuffer> producer)
    {
        return self().ctr_mutate([&]() -> Expected<ChunkSharedPtr> {
            auto& self = this->self();
            LOGOS_TRY(auto iter, self.ctr_seek_entry(0));
            LOGOS_TRY(auto jj, self.ctr_insert_batch(std::move(iter), producer));
            return memoria_static_pointer_cast<ChunkImplT>(jj);
        });
    }

    ChunkSharedPtr insert(KeyView before, CtrBatchInputFn<CtrInputBuffer> producer)
    {
        auto& self = this->self();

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






    Optional<DTView<Value>> remove_and_return(const KeyView& key)
    {
        return self().ctr_mutate([&]() -> Expected<Optional<DTView<Value>>> {
            auto& self = this->self();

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

    Optional<DTView<Value>> replace_and_return(const KeyView& key, const ValueView& value)
    {
      return self().ctr_mutate([&]() -> Expected<Optional<DTView<Value>>> {
        auto& self = this->self();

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


    virtual void with_value(
            KeyView key,
            std::function<Optional<DTView<Value>> (Optional<DTView<Value>>)> value_fn
    )
    {
      using OptionalValue = Optional<DTView<Value>>;
      auto& self = this->self();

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

    void remove(CtrSizeT from, CtrSizeT to)
    {
        self().ctr_mutate([&]{
            return self().ctr_remove(from, to);
        }, 2);
    }

    void remove_from(CtrSizeT from) {
        self().ctr_mutate([&]{
            return self().ctr_remove_from(from);
        }, 2);
    }

    void remove_up_to(CtrSizeT pos) {
        self().ctr_mutate([&]{
            return self().ctr_remove_up_to(pos);
        }, 2);
    }

    template <typename IterT>
    Expected<void> ctr_remove_map_entry(IterT&& iter)
    {
      auto idx = iter->iter_leaf_position();
      LOGOS_TRY_VOID(self().ctr_remove_entry(iter->path(), idx));
      return {};
    }

    template <typename IterT>
    Expected<void> ctr_insert_map_entry(IterT&& iter, KeyView key, ValueView value) {
      LOGOS_TRY_VOID(self().ctr_insert_entry(
          std::move(iter),
          map::KeyValueEntry<KeyView, ValueView, CtrSizeT>(key, value)
      ));
      return {};
    }

    template <typename IterT>
    Expected<void> ctr_update_map_entry(IterT&& iter, ValueView value)
    {
      LOGOS_TRY_VOID(self().template ctr_update_entry2<ValuesPath>(std::move(iter), map::ValueBuffer<ValueView>(value)));
      return {};
    }


MEMORIA_V1_CONTAINER_PART_END

#define M_TYPE      MEMORIA_V1_CONTAINER_TYPE(map::CtrWApiName)
#define M_PARAMS    MEMORIA_V1_CONTAINER_TEMPLATE_PARAMS

#undef M_PARAMS
#undef M_TYPE

}
