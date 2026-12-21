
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

#include <memoria/profiles/impl/cow_lite_profile.hpp>
#include <memoria/store/swmr/block/swmr_device_store.hpp>
#include <memoria/store/swmr/device_swmr_store.hpp>

namespace memoria {

using Profile = CowLiteProfile;
using ApiProfileT = ApiProfile<Profile>;

template struct ISWMRStore<ApiProfileT>;
template class DeviceSWMRStore<Profile>;
template class BlockSWMRStoreWritableSnapshot<Profile>;
template class BlockSWMRStoreReadOnlySnapshot<Profile>;
template class SWMRStoreHistoryViewImpl<Profile>;

namespace {

template <typename PP>
struct Initializer {
    Initializer() {
        DeviceSWMRStore<Profile>::init_profile_metadata();
    }
};

}

void InitLiteRawSWMRStore() {
    Initializer<Profile> init0;
}



SharedPtr<ISWMRStore<ApiProfileT>> open_lite_raw_swmr_store(Span<uint8_t> buffer)
{
    auto ptr = MakeShared<DeviceSWMRStore<Profile>>(buffer);

    ptr->do_open_store();

    return ptr;
}

SharedPtr<ISWMRStore<ApiProfileT>> inspect_lite_raw_swmr_store(Span<const uint8_t> buffer)
{
    auto ptr = MakeShared<DeviceSWMRStore<Profile>>(buffer);

    ptr->do_open_store();

    return ptr;
}

SharedPtr<ISWMRStore<ApiProfileT>> create_lite_raw_swmr_store(Span<uint8_t> buffer)
{
    auto ptr = MakeShared<DeviceSWMRStore<Profile>>(buffer);

    ptr->init_store();

    return ptr;
}

namespace detail {

SharedPtr<ISWMRStore<ApiProfileT>> create_lite_device_swmr_store(store::BlockDevicePtr device, SWMRReclamation reclamation)
{
    auto ptr = MakeShared<DeviceSWMRStore<Profile>>(std::move(device));
    ptr->set_reclamation(reclamation);
    ptr->init_store();
    return ptr;
}

SharedPtr<ISWMRStore<ApiProfileT>> open_lite_device_swmr_store(store::BlockDevicePtr device, bool inspect)
{
    auto ptr = MakeShared<DeviceSWMRStore<Profile>>(std::move(device), inspect);
    ptr->do_open_store();
    return ptr;
}

SharedPtr<ISWMRStore<ApiProfileT>> open_lite_device_swmr_store(store::BlockDevicePtr device, const SWMRParams& params)
{
    auto ptr = MakeShared<DeviceSWMRStore<Profile>>(std::move(device), params.is_inspection());
    ptr->set_open_options(params);
    ptr->do_open_store();
    return ptr;
}

}

bool is_lite_raw_swmr_store(Span<uint8_t> buffer) {
    return DeviceSWMRStore<Profile>::is_my_block(buffer);
}

}
