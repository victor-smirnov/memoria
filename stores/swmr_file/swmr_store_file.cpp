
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
#include <memoria/store/swmr/block/swmr_file_store.hpp>
#include <memoria/store/swmr/block/swmr_device_store.hpp>
#include <memoria/store/swmr/device_swmr_store.hpp>

namespace memoria {

using Profile = CowProfile;
using ApiProfileT = ApiProfile<Profile>;

template struct ISWMRStore<ApiProfileT>;
template class FileSWMRStore<Profile>;
template class DeviceSWMRStore<Profile>;
template class BlockSWMRStoreWritableSnapshot<Profile>;
template class BlockSWMRStoreReadOnlySnapshot<Profile>;
template class SWMRStoreHistoryViewImpl<Profile>;

namespace {

template <typename PP>
struct Initializer {
    Initializer() {
        FileSWMRStore<Profile>::init_profile_metadata();
    }
};

}

void InitSWMRStore() {
    Initializer<Profile> init0;
}



SharedPtr<ISWMRStore<ApiProfileT>> open_swmr_store(U8StringView path, const SWMRParams& params)
{
    auto ptr = MakeShared<FileSWMRStore<Profile>>(path, params);

    ptr->do_open_store();

    return ptr;
}

SharedPtr<ISWMRStore<ApiProfileT>> create_swmr_store(U8StringView path, const SWMRParams& params)
{
    // QUEUE reclamation is CowLite's (OLTP stores): a Cow store's BlockMap
    // finds its dead IDs at open from the block counters QUEUE has not.
    if (params.reclamation() == SWMRReclamation::QUEUE) {
        throw_error(make_error(ErrorCode::UNSUPPORTED,
            "A Cow store reclaims by block counters; QUEUE reclamation is for OLTP stores (create_oltp_store())"));
    }
    auto ptr = MakeShared<FileSWMRStore<Profile>>(path, params, CreateFileStore{});

    ptr->init_store();

    return ptr;
}

namespace detail {
SharedPtr<ISWMRStore<ApiProfileT>> create_lite_device_swmr_store(store::BlockDevicePtr device, SWMRReclamation reclamation);
SharedPtr<ISWMRStore<ApiProfileT>> open_lite_device_swmr_store(store::BlockDevicePtr device, bool inspect);
SharedPtr<ISWMRStore<ApiProfileT>> open_lite_device_swmr_store(store::BlockDevicePtr device, const SWMRParams& params);
}

SharedPtr<ISWMRStore<ApiProfileT>> create_device_swmr_store(store::BlockDevicePtr device, SWMRProfileKind kind)
{
    if (kind != SWMRProfileKind::COW) {
        return detail::create_lite_device_swmr_store(
            std::move(device),
            kind == SWMRProfileKind::OLTP ? SWMRReclamation::QUEUE : SWMRReclamation::COUNTERS
        );
    }
    auto ptr = MakeShared<DeviceSWMRStore<Profile>>(std::move(device));
    ptr->init_store();
    return ptr;
}

SharedPtr<ISWMRStore<ApiProfileT>> open_device_swmr_store(store::BlockDevicePtr device, SWMRProfileKind kind, bool inspect)
{
    if (kind != SWMRProfileKind::COW) {
        return detail::open_lite_device_swmr_store(std::move(device), inspect);
    }
    auto ptr = MakeShared<DeviceSWMRStore<Profile>>(std::move(device), inspect);
    ptr->do_open_store();
    return ptr;
}

SharedPtr<ISWMRStore<ApiProfileT>> open_device_swmr_store(store::BlockDevicePtr device, SWMRProfileKind kind, const SWMRParams& params)
{
    if (kind != SWMRProfileKind::COW) {
        return detail::open_lite_device_swmr_store(std::move(device), params);
    }
    auto ptr = MakeShared<DeviceSWMRStore<Profile>>(std::move(device), params.is_inspection());
    ptr->set_open_options(params);
    ptr->do_open_store();
    return ptr;
}

bool is_swmr_store(U8StringView path) {
    return FileSWMRStore<Profile>::is_my_file(path);
}

}
