// Copyright 2023-2026 Victor Smirnov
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

// The OLTP store is unfinished: nothing implements io::BlockIOProvider yet, so
// there is no factory. This file instantiates its templates so that the
// compiler keeps checking them while the code around them changes. It used to
// live in stores/oltp_seastar, which went away with Seastar.

#include <memoria/profiles/impl/cow_lite_profile.hpp>
#include <memoria/api/store/swmr_store_api.hpp>
#include <memoria/store/oltp/blockio_oltp_store.hpp>

namespace memoria {

using Profile = CowLiteProfile;
using ApiProfileT = ApiProfile<Profile>;

template struct IOLTPStore<ApiProfileT>;
template class BlockIOOLTPStore<Profile>;
template class BlockIOOLTPStoreWritableSnapshot<Profile>;
template class BlockIOOLTPStoreReadOnlySnapshot<Profile>;

}
