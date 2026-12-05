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

// The error paths of the B-tree container factory. The file compiles as it
// is (test factory.errors.none); each factory.errors.N test compiles it with
// -DFACTORY_ERROR=N, must fail, and the diagnostic must contain the message
// (tests/factory/CMakeLists.txt).

#include <memoria/containers/map/map_factory.hpp>
#include <memoria/containers/map/map_impl.hpp>
#include <memoria/prototypes/bt/factory/paths.hpp>

#include <memoria/core/strings/string.hpp>
#include <memoria/profiles/impl/cow_profile.hpp>

#ifndef FACTORY_ERROR
#define FACTORY_ERROR 0
#endif

namespace memoria::factory_errors {

using KeyStruct = typename map::MapKeyStructTF<BigInt>::Type;
using ValueStruct = typename map::MapValueStructTF<Varchar>::Type;

struct NoStreamSize {};
struct MixedGroup {};
struct NotPacked {};
struct NoSpec {};
struct NotATemplate {};

}

namespace memoria::bt::factory {

using namespace memoria::factory_errors;

template <>
inline constexpr ContainerSpec ctr_spec<NoStreamSize> = SpecBuilder(^^NoStreamSize)
    .stream(^^map::MapBranchStructTF)
        .group({^^KeyStruct})
        .group({^^ValueStruct})
    .build();

template <>
inline constexpr ContainerSpec ctr_spec<MixedGroup> = SpecBuilder(^^MixedGroup)
    .stream(^^map::MapBranchStructTF)
        .group({^^StreamSize, ^^KeyStruct})
    .build();

template <>
inline constexpr ContainerSpec ctr_spec<NotPacked> = SpecBuilder(^^NotPacked)
    .stream(^^map::MapBranchStructTF)
        .group({^^StreamSize})
        .group({^^int64_t})
    .build();

template <>
inline constexpr ContainerSpec ctr_spec<NotATemplate> = SpecBuilder(^^NotATemplate)
    .stream(^^KeyStruct)
        .group({^^StreamSize})
    .build();

}

// The parts of the assembly's error cases. Each case gives Map<UBigInt,
// UBigInt> a spec of its own, which is more specialized than Map's.
namespace memoria::factory_errors {

// A second definition of a member of map::CtrRApiPart.
template <typename Ctx>
struct MEMORIA_PART(bt::Access::read) DuplicatePart {
    using MyType = bt::ReadCtr<Ctx>;
    using KeyView = typename map::CtrRApiPart<Ctx>::KeyView;

    auto ctr_map_find(this const MyType& self, const KeyView& k) {
        return self.map::CtrRApiPart<Ctx>::ctr_map_find(k);
    }
};

// A read part that calls a member of a write part: the read-only container
// it takes as its parameter has no such member.
template <typename Ctx>
struct MEMORIA_PART(bt::Access::read) ReadCallsWritePart {
    using MyType = bt::ReadCtr<Ctx>;
    using KeyView = typename map::CtrRApiPart<Ctx>::KeyView;
    using ValueView = typename map::CtrWApiPart<Ctx>::ValueView;

    void set_value(this const MyType& self, const KeyView& key, const ValueView& value) {
        auto iter = value_or_throw(self.ctr_map_find(key));
        value_or_throw(self.ctr_update_map_entry(iter, value));
    }
};

// A part without its annotation.
template <typename Ctx>
struct UnannotatedPart {};

// A read adaptor of Map that forwards size() and find(), not seek_entry():
// the read part defines it, and no adaptor overrides it.
template <typename Ctx, typename Base>
struct UnforwardingReadApi: Base {
    using Part      = map::CtrRApiPart<Ctx>;
    using KeyView   = typename Part::KeyView;
    using CtrSizeT  = ApiProfileCtrSizeT<ApiProfile<typename Ctx::profile>>;
    using ChunkPtr  = IterSharedPtr<MapChunk<typename Part::Key, typename Part::Value, ApiProfile<typename Ctx::profile>>>;

    CtrSizeT size() const override {
        return this->adapted().bt::template FindPart<Ctx>::size();
    }

    ChunkPtr find(const KeyView& key) const override {
        return this->adapted().Part::find(key);
    }
};

// A write part that overrides a read part.
template <typename Ctx>
struct MEMORIA_PART(bt::Access::write, bt::When::always, true) CrossOverridePart: map::CtrRApiPart<Ctx> {};

#if FACTORY_ERROR >= 7 && FACTORY_ERROR <= 11
#define FACTORY_ERROR_PART FACTORY_ERROR
#endif

}

#ifdef FACTORY_ERROR_PART
namespace memoria::bt::factory {

using namespace memoria::factory_errors;

template <>
inline constexpr ContainerSpec ctr_spec<Map<UBigInt, UBigInt>> = SpecBuilder(^^Map<UBigInt, UBigInt>)
    .param("key", ^^UBigInt)
    .param("value", ^^UBigInt)
    .stream(^^map::MapBranchStructTF)
        .group({^^StreamSize})
        .group({^^typename map::MapKeyStructTF<UBigInt>::Type})
        .group({^^typename map::MapValueStructTF<UBigInt>::Type})
#if FACTORY_ERROR == 7
    .parts({^^map::CtrRApiPart, ^^map::CtrWApiPart, ^^DuplicatePart})
#elif FACTORY_ERROR == 9
    .parts({^^map::CtrRApiPart, ^^map::CtrWApiPart, ^^UnannotatedPart})
#elif FACTORY_ERROR == 10
    .parts({^^map::CtrRApiPart, ^^map::CtrWApiPart})
#elif FACTORY_ERROR == 11
    .parts({^^map::CtrRApiPart, ^^map::CtrWApiPart, ^^CrossOverridePart})
#else
    .parts({^^map::CtrRApiPart, ^^map::CtrWApiPart})
#endif
#if FACTORY_ERROR == 10
    .api(^^UnforwardingReadApi, ^^map::WriteApi)
#else
    .api(^^map::ReadApi, ^^map::WriteApi)
#endif
    .build();

}
#endif

namespace memoria::factory_errors {

using CtrSizeT = ProfileCtrSizeT<CowProfile>;
using TestCtx = bt::Ctx<CowProfile, Map<UBigInt, UBigInt>>;

#if FACTORY_ERROR == 0
// The valid spec gives the layout, and the container its checks.
static_assert(sizeof(bt::WriteChecks<bt::Ctx<CowProfile, Map<BigInt, Varchar>>>) > 0);
static_assert(bt::factory::LayoutOf<CtrSizeT, Map<BigInt, Varchar>>::table.groups.size() == 3);
static_assert(std::is_same_v<bt::factory::ctr_param<Map<BigInt, Varchar>, "key">, BigInt>);
#elif FACTORY_ERROR == 1
using E = bt::factory::LayoutOf<CtrSizeT, NoStreamSize>::LeafStreamsStructList;
#elif FACTORY_ERROR == 2
using E = bt::factory::LayoutOf<CtrSizeT, MixedGroup>::LeafStreamsStructList;
#elif FACTORY_ERROR == 3
using E = bt::factory::LayoutOf<CtrSizeT, NotPacked>::LeafStreamsStructList;
#elif FACTORY_ERROR == 4
using E = bt::factory::LayoutOf<CtrSizeT, NoSpec>::LeafStreamsStructList;
#elif FACTORY_ERROR == 5
using E = bt::factory::ctr_param<Map<BigInt, Varchar>, "kye">;
#elif FACTORY_ERROR == 6
using E = bt::factory::LayoutOf<CtrSizeT, NotATemplate>::LeafStreamsStructList;
#elif FACTORY_ERROR == 7 || FACTORY_ERROR == 9 || FACTORY_ERROR == 10 || FACTORY_ERROR == 11
constexpr std::size_t E = sizeof(bt::WriteChecks<TestCtx>);
#elif FACTORY_ERROR == 8
template struct ReadCallsWritePart<bt::Ctx<CowProfile, Map<BigInt, Varchar>>>;
#elif FACTORY_ERROR == 12
using E = bt::Ctx<int, Map<BigInt, Varchar>>;
constexpr std::size_t S = sizeof(E);
#elif FACTORY_ERROR == 13
// A substream path that names nothing (factory/paths.hpp).
constexpr int E = bt::factory::Paths<bt::factory::LayoutOf<CtrSizeT, Map<BigInt, Varchar>>>::leaf_index<IntList<0, 5>>;
#endif

}

int main() { return 0; }
