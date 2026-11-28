
// Copyright 2015-2025 Victor Smirnov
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


#include <memoria/containers/multimap/multimap_names.hpp>
#include <memoria/containers/multimap/multimap_tools.hpp>
#include <memoria/core/container/container.hpp>
#include <memoria/core/container/macros.hpp>

#include <memoria/core/tools/static_array.hpp>

#include <memoria/api/multimap/multimap_api.hpp>

#include <memoria/containers/multimap/multimap_keys_chunk_impl.hpp>
#include <memoria/containers/multimap/multimap_values_chunk_impl.hpp>

#include <vector>

namespace memoria {

MEMORIA_V1_CONTAINER_PART_BEGIN(multimap::CtrWApiName)
public:
    using Types = typename Base::Types;

protected:
    using typename Base::Profile;
    using typename Base::TreeNodePtr;
    using typename Base::Position;
    using typename Base::BranchNodeEntry;
    using typename Base::CtrSizeT;
    using typename Base::CtrSizesT;
    using typename Base::ApiProfileT;
    using typename Base::ShuttleTypes;

    using Key   = typename Types::Key;
    using Value = typename Types::Value;

    using KeyView   = typename DataTypeTraits<Key>::ViewType;
    using ValueView = typename DataTypeTraits<Value>::ViewType;

    using CtrApiTypes = ICtrApiTypes<typename Types::ContainerTypeName, ApiProfileT>;

    using typename Base::KeysChunkT;
    using typename Base::KeysChunkPtrT;

    using typename Base::MultimapChunkTypes;


    using typename Base::KeysChunkImplT;
    using typename Base::KeysChunkImplPtrT;

    using typename Base::KeysPath;

    template <typename ShuttleTypes>
    using FindShuttle = bt::FindForwardShuttle<ShuttleTypes, KeysPath, KeysChunkImplT>;

    using CtrInputBuffer = typename Types::CtrInputBuffer;

public:





    void append_entries(CtrBatchInputFn<CtrInputBuffer> producer)
    {
        return self().ctr_mutate([&]() -> Expected<void> {
            auto& self = this->self();
            LOGOS_TRY(auto ii, self.ctr_seek_key(self.size()));
            LOGOS_TRY_VOID(self.ctr_insert_batch(std::move(ii), producer));

            return {};
        });
    }

    void prepend_entries(CtrBatchInputFn<CtrInputBuffer> producer)
    {
        return self().ctr_mutate([&]() -> Expected<void> {
            auto& self = this->self();
            LOGOS_TRY(auto ii, self.ctr_seek_key(CtrSizeT{}));
            LOGOS_TRY_VOID(self.ctr_insert_batch(std::move(ii), producer));

            return {};
        });
    }




    void insert_entries(KeyView before, CtrBatchInputFn<CtrInputBuffer> producer)
    {
        return self().ctr_mutate([&]() -> Expected<void> {
            auto& self = this->self();
            LOGOS_TRY(auto ii, self.ctr_map_find(before));
            LOGOS_TRY_VOID(self.ctr_insert_batch(std::move(ii), producer));

            return {};
        });
    }

    bool upsert(KeyView key, CtrBatchInputFn<CtrInputBuffer> producer)
    {
        return self().ctr_mutate([&]() -> Expected<bool> {
            auto& self = this->self();
            LOGOS_TRY(auto ii, self.ctr_map_find(key));

            if (ii->is_found(key))
            {
                LOGOS_TRY(auto jj, ii->iter_next(1));
                LOGOS_TRY(auto kk, self.ctr_remove_range(std::move(ii), std::move(jj)));

                LOGOS_TRY_VOID(self.ctr_insert_batch(std::move(kk), producer));
                return true;
            }

            LOGOS_TRY_VOID(self.ctr_insert_batch(std::move(ii), producer));
            return false;
        }, 2);
    }





    bool remove(const KeyView& key)
    {
        return self().ctr_mutate([&]() -> Expected<bool> {
            auto& self = this->self();
            LOGOS_TRY(auto ii, self.ctr_map_find(key));
            if (ii->is_found(key))
            {
                LOGOS_TRY(auto jj, ii->iter_next(1));
                LOGOS_TRY_VOID(self.ctr_remove_range(std::move(ii), std::move(jj)));
                return true;
            }

            return false;
        }, 2);
    }


    bool remove_all(const KeyView& from, const KeyView& to)
    {
        return self().ctr_mutate([&]() -> Expected<bool> {
            auto& self = this->self();
            LOGOS_TRY(auto ii, self.ctr_map_find(from));
            LOGOS_TRY(auto jj, self.ctr_map_find(to));

            LOGOS_TRY_VOID(self.ctr_remove_range(std::move(ii), std::move(jj)));

            return true;
        }, 2);
    }

    bool remove_from(const KeyView& from)
    {
        return self().ctr_mutate([&]() -> Expected<bool> {
            auto& self = this->self();
            LOGOS_TRY(auto ii, self.ctr_map_find(from));
            LOGOS_TRY(auto jj, self.ctr_seek_key(self.size()));

            LOGOS_TRY_VOID(self.ctr_remove_range(std::move(ii), std::move(jj)));
            return true;
        }, 2);
    }


    bool remove_before(const KeyView& to)
    {
        return self().ctr_mutate([&]() -> Expected<bool> {
            auto& self = this->self();
            LOGOS_TRY(auto ii, self.ctr_seek_key(0));
            LOGOS_TRY(auto jj, self.ctr_map_find(to));

            LOGOS_TRY_VOID(self.ctr_remove_range(std::move(ii), std::move(jj)));
            return true;
        }, 2);
    }


protected:

MEMORIA_V1_CONTAINER_PART_END

#define M_TYPE      MEMORIA_V1_CONTAINER_TYPE(multimap::CtrWApiName)
#define M_PARAMS    MEMORIA_V1_CONTAINER_TEMPLATE_PARAMS



#undef M_PARAMS
#undef M_TYPE

}
