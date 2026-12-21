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

// Declarations of the templates and classes that profile descriptions name
// (defs/*.hpp).
// A description reflects a template (^^AbstractPage) and applies it with
// std::meta::substitute, which needs the template declared, not defined. So
// the registry (all.hpp) does not include the block, pointer and store
// headers, and those headers can use the profile queries themselves.
//
// A default template argument is given here and not repeated in the
// definition.

#pragma once

#include <memoria/core/types.hpp>

namespace memoria {

template <typename BlockIdT, typename SnapshotID>
class AbstractPage;

template <typename StoreT, typename PageT, typename BlockID, typename Base = EmptyType>
class PageShared;

template <typename PageT, typename StoreT, typename Shared_>
class CowSharedBlockPtr;

template <typename PageT, typename StoreT, typename Shared_>
class NoCowSharedBlockPtr;

template <typename Profile>
struct IStore;

template <typename Profile>
struct ICowStore;

template <typename ValueHolder_>
class CowBlockID;

class UID64;
class UID256;

// The containers that service-container rules name (defs/service_containers.hpp).
template <typename Key, typename Value>
class Map;

class AllocationMap;

template <size_t AlphabetSize>
struct Sequence;

template <typename ProfileDT>
struct SnapshotMetadataDT;

}
