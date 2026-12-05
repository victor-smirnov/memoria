# Metaprogramming: profiles, container factories, the generator

Status: draft, 2026-11-28.

This is the design of the rework of Memoria's metaprogramming: the profile system, the factories
that assemble containers (`BTTypes` and `CtrTF` in `prototypes/bt/bt_factory.hpp`, and their
layers per container), the partial-class pattern, the metafunction library, and MBT. It builds
on two surveys and a prototype:

- the inventory of profiles, the partial-class pattern, the factories and the metafunction
  library (`meta-survey`, summarized in "What is there today");
- the inventory of MBT (`mbt-inventory`, summarized in "The generator");
- docs/metaprogramming-prototype.md, which reproduced CowLiteProfile and the six types `CtrTF`
  derives for `Map<BigInt, Varchar>` with C++26 reflection on GCC 16, and the profile with a
  generator-style table on clang.


## Decisions

Made by the owner on 2026-11-28:

1. GCC 16 with C++26 static reflection (`-freflection`) is the main path. The compiler is GCC
   16.2 built into `~/opt/gcc-16.2`; the Ubuntu 26.04 `g++-16` is a trunk snapshot of
   2026-03-22 that rejects some valid reflection code. The language mode is `-std=c++26`.
2. The goals are order in the code, good diagnostics on errors, and debuggable metaprograms
   (see "Debugging metaprograms"). Build speed is not a goal of this work.
3. There are two kinds of profile, both kept: API profiles (what a container's user sees:
   `SnapshotID`, `CtrID`, `CtrSizeT`, ID factories) and implementation profiles (`CowProfile`,
   `CowLiteProfile`, `NoCowProfile`), each referring to its API profile. There is one API
   profile today, but there may be several.
4. `NoCowProfile` stays: a B-tree without copy on write, for stores where CoW is not needed
   (RocksDB) or is provided by the layer below (LMDB).
5. Profile descriptions live in the sources.
6. The `seq_dense` and `composite` prototypes are removed; they are rebuilt later on the new
   base.
7. MBT may be rewritten as a whole; every output it has today is kept or replaced on purpose.
8. The read-only/writable split of containers is open for experiment.


## What is there today

- **Profiles** are trait specializations: `ProfileTraits<P>` with 17 members and
  `ApiProfileTraits<A>` with six, plus edits in about ten places in four modules
  (`BTNodeNodeMethodsSelector`, `profile_metadata.cpp`, `codegen_memoria.hpp`, CMake options and
  defines, store `#ifdef`s, store partial specializations, introspect). Whether a profile is CoW
  is decided three ways; a CoW profile without its `BTNodeNodeMethodsSelector` specialization
  silently uses the non-CoW serializer. Introspect recovers a profile's name from `typeid`.
- **Container factories**: `BTTypes<Profile, Name>` is a bag of about 25 typedefs (ten part
  lists for fixed or variable, branch or leaf, read or write, plus common lists and unused
  extension hooks), layered per container by inheritance and name hiding; a layer that writes
  `TypeList<...>` instead of `MergeLists<typename Base::X, ...>` drops parts without a
  diagnostic. `CtrTF<Profile, BT, Name>` computes the layout: from one nested type-list tree of
  stream descriptors it derives six parallel structures with separate recursive builders that
  must agree by index, then selects part lists with `IfThenElse`, then defines a self-referring
  `Types` bag of about 55 names that every part sees. The one structural check of the layout is
  disabled (`static_assert(true, ...)`).
- **Partial classes**: a container is a linear inheritance chain of about 60 classes built by
  `CtrHelper` recursion, with `self()` casts, 462 `using typename Base::X` lines and
  `M_TYPE`/`M_PARAMS` macros for out-of-line members. Two parts defining the same member are not
  detected.
- **Metafunctions**: 1768 lines in `core/types`, used almost only by `containers/`. Most have a
  direct standard replacement; `Linearize` and the `list_tree` path arithmetic need a new
  representation; `TypeHash` computes MD5 values that are stored on disk (SHA-256 since step 1).
- **Boost.Hana** is already gone. Boost.MP11 has 14 uses.


## Descriptions as values

### Profiles

A profile is a value of a described struct, written in C++. Types are `std::meta::info`;
scalars are plain values; sub-structures group related slots.

```cpp
// profiles/defs/api/core.hpp
inline constexpr ApiProfileDesc core_api {
    .name       = "Core",
    .type_hash  = 594836793845763ull,
    .snapshot_id = ^^UID256,
    .ctr_id      = ^^UID256,
    .ctr_size    = ^^uint64_t,
};

// profiles/defs/cow_lite.hpp
inline constexpr ProfileDesc cow_lite {
    .name       = "CowLite",
    .type_hash  = 348752398579234857ull,
    .api        = &core_api,
    .cow        = true,
    .block_guid = ^^UID64,
    .block_id   = ^^CowBlockID<UID64>,
    .store      = { .interface = ^^ICowStore, .pointers = PointerFamily::cow },
    .stores     = { "swmr_lite_mapped", "swmr_lite_raw", "oltp" },
};
```

Derived slots (the block type, the shared block pointers) are computed from these with
`substitute`, not written by hand. The `type_hash` values are the ones on disk today and do not
change.

Queries read a slot by path, as Writ queries do in Logos:

```cpp
using BlockID = profile_type<P, "block_id">;
using Store   = profile_type<P, "store.interface">;
constexpr bool cow = profile_value<P, "cow">;
```

A misspelled path is one error naming the profile, the path and the closest slot (the prototype
prints `profile 'CowLite', path 'blokc_id': no slot 'blokc_id'; did you mean 'block_id'?`). A
completeness check over the described struct names the missing slots. Errors come from
`std::meta::exception` (P3560) or `static_assert` with a computed message.

Layout of the sources:

```
containers-api/include/memoria/profiles/
  descriptor.hpp      ApiProfileDesc, ProfileDesc and their sub-structures
  query.hpp           profile_type, profile_value, api_type, completeness, messages
  defs/
    api/core.hpp
    cow.hpp
    cow_lite.hpp
    no_cow.hpp
  all.hpp             the registry: every API profile and implementation profile
```

Adding a profile is one file in `defs/` and one line in `all.hpp`. CoW behaviour is chosen from
the `cow` slot everywhere; the specializations by profile name go.

### Containers

A container is described by a `ContainerSpec` value: its name, its named parameters, its data
streams, each stream's groups of leaf packed structs (`std::meta::info`) with the stream's branch
struct factory, the parts it adds and its interface adaptors (see "Parts"). The spec of
`Map<K, V>` replaces the `BTTypes<Profile, Map<K, V>>` layer:

```cpp
template <typename Key, typename Value>
constexpr ContainerSpec ctr_spec<Map<Key, Value>> = SpecBuilder(^^Map<Key, Value>)
    .param("key", ^^Key)
    .param("value", ^^Value)
    .stream(^^map::MapBranchStructTF)
        .group({^^StreamSize})
        .group({^^typename map::MapKeyStructTF<Key>::Type})
        .group({^^typename map::MapValueStructTF<Value>::Type})
    .parts({^^map::CtrRApiPart, ^^map::CtrWApiPart})
    .api(^^map::ReadApi, ^^map::WriteApi)
    .build();
```

Every container has the free layout (BTFL): one or more data streams laid over each other in
the same nodes, and, after two or more, a structure stream, the searchable symbol sequence that
interleaves them and translates positions between them. The spec lists the data streams; the
factory adds the structure stream (Multimap names its branch factory with
`.structure_stream(...)`). One data stream needs no symbol sequence: that degenerate case is the
single-stream prototype (BTSS), derived from the spec, not chosen by it.

`validate(spec)` checks it before anything is instantiated, with one error per problem in terms
of the spec (`stream 0, group 0: the first packed struct of a stream must have SUM search type,
... has MAX; prepend StreamSize`). Today the same mistake gives 17 errors and 188 KB of output.


## Debugging metaprograms

The current stack can hardly be debugged: a metaprogram is template recursion, there is
nothing to step through, and an error surfaces deep inside a 60-class instantiation chain.
Making the new code debuggable is a requirement of every step, not an extra. Four mechanisms,
used together:

1. **The algorithm works on plain data; reflection stays at the edges.** Every stage of the
   factory is split three ways. Reflection at the entry extracts plain data from the
   description: indices, sizes, enumerations, strings. The algorithm (stream layout, part
   selection, paths, monomorphization of rules) is ordinary `constexpr` functions over that
   data, with no `std::meta::info` inside. Reflection at the exit turns the result back into
   types. A `constexpr` function runs both at compile time and at run time, so the same
   algorithm the compiler evaluates is called from unit tests, stepped through in gdb, and
   inspected with breakpoints. Debugging a metaprogram becomes debugging C++.
2. **Concepts at every boundary.** A profile description, an API profile, a `ContainerSpec`, a
   `Layout`, a part and an assembled container each have a concept, and every transition between
   stages has a `static_assert` with a computed message in the terms of the description (which
   stream, which slot, which part, what is missing). An error stops at the boundary where the
   contract is broken. GCC names the unmet requirement; `-fconcepts-diagnostics-depth` sets how
   deep it explains.
3. **The results are introspectable at run time.** Everything a metaprogram computes is kept as
   data (`define_static_string`, `define_static_array`): for every container and profile, the
   parts and where each came from, the layout table, the node types, the profile's slots, the
   `TypeHash`. `memoria::meta::describe<Ctr>()` prints it. Datascope gets relations over it
   (`profiles`, `ctr_types`, `ctr_parts`, `ctr_layout`), so the type system is queried with SQL
   the way stores are.
4. **Explanations.** `mbt --explain <instance>` prints how an instance came about: the rule or
   registry entry, the factory, the headers and why. A consteval trace mode collects steps in a
   `std::vector<std::string>` and returns them through `std::meta::exception` or as a static
   string a test reads; GCC has no printing from constant evaluation, so mechanism 1 remains the
   main one.

Acceptance for steps 1 to 4: each stage of the factory has a test that runs its algorithm at run
time on the same input the compiler sees and checks the result; each assembled container has a
golden `describe` output; each error path has a test that checks its message.


## The container factory

`CtrTF` becomes three stages with their own types.

1. **Spec** (input): the `ContainerSpec` above, validated.
2. **Layout** (derived data): consteval functions compute one table of rows from the spec, one
   row per branch struct and per substream, with the leaf struct, the branch struct, range
   offsets and the path as plain values (`std::array`, not `IntList` types). The six structures
   `CtrTF` builds today (`BranchStreamsStructList`, `LeafStreamsStructList`,
   `IteratorBranchNodeEntry`, `LeafRangeOffsetList`, `LeafRangeList`, `BranchNodeEntry`) are
   views of this table, materialized with splices and `define_static_array`, and
   `define_aggregate` where a named structure helps. The prototype reproduced all six for
   `Map<BigInt, Varchar>`; index ranges, which no current container uses, are added next.
3. **Assembly** (the container type): the set of parts is computed from the spec, the layout and
   the profile description: the B-tree's base parts, the parts for fixed or variable branch and
   leaf nodes, the CoW or non-CoW parts from the profile's `cow` slot, and the container's own
   parts. Parts are annotated; the set is checked for two parts defining one member.

Parts see a context, not a bag of names: `Ctx::profile`, `Ctx::spec`, `Ctx::layout`,
`Ctx::nodes`, so a name says where it comes from.


## Parts

A part is a class template over the context whose member functions take the container as an
explicit object parameter instead of calling `self()`: `this const ReadCtr<Ctx>& self` in a read
part, `this WriteCtr<Ctx>& self` in a write part (the fixed type was chosen over a deduced
`this auto& self` by the experiment of step 3, below). There are no `using typename Base::X`
lines and no `M_TYPE`/`M_PARAMS` macros. The container derives from its parts as a flat base
list built from the assembly, not through a 60-class chain, and the assembly reports a member
defined by two parts in one message. An intended override is a part annotated with `overrides`
that derives from the part it replaces.

The read-only container's parts and the writable container's are separate layers: `ReadCtr`
is the state, the read parts and the read adaptors; `WriteCtr` derives from `ReadCtr` and adds
the write parts and the write adaptors. A read part takes `ReadCtr`, so it sees only the
read-only container, also when it is called on the writable one; a read part that calls a
write member does not compile (`factory.errors.8`).

The virtual functions of the container's interface (`ICtrApi`) cannot be explicit object
member functions, so a container also has interface adaptors: class templates over
`<Ctx, Base>` named in the spec, which override each virtual function by forwarding to the part
member that implements it, by its qualified name. The assembly reports a part member that has
the name of an interface function and that no adaptor forwards.


## The metafunction library

- Direct replacements: `IfThenElse` by `std::conditional_t`, `TypeTag` and `HasType` by
  `std::type_identity`, `HasValue` by `std::integral_constant`, `Select` and `ListHead` by pack
  indexing, `FnTraits` by `std::invoke_result` or `requires`.
- What remains is a small `memoria::meta` with a type list and consteval operations, used where a
  pack is not enough. Boost.MP11 goes.
- `Linearize` and `list_tree` go with the old layout; the new layout has no type-level trees.
- `TypeHash`: its values are on disk (block headers, superblocks). A golden table of every hash
  computed today is taken first; the reimplementation is checked against it bit for bit.
- Dead code goes: about 15 metafunctions and printers, `SharedIter`, the unused extension hooks,
  `types/registry.hpp`, `ProfileIsCopyOnWrite`, and the `seq_dense` and `composite` prototypes
  (decision 6; removed in step 0).


## The generator

MBT is replaced. What it does today (from the inventory):

- parses `codegen_memoria.hpp` with libclang and reads SDN annotations on the codegen config, 20
  container instances and 6 type factories, and evaluates `TypeFactory<T>::ID` to pick a
  factory;
- writes 52 instantiation TUs (one per container instance and enabled profile), two
  `ctr_init.cpp` files with the initialization data (type reflection and container metadata
  registration for every instance), two empty `ctr_datatypes.cpp` files, 27 clang PCH files that
  nothing reads, and a list that CMake reads at configure time to split the sources between the
  Containers and Stores libraries and to set the profile defines.

The configuration MBT reads is `codegen/include/codegen_memoria.hpp`: SDN documents in
`[[clang::annotate]]` strings on empty specializations (`CodegenConfig<>` with the groups,
their output paths and init functions, and the profiles with their includes and `enabled`
flags; and one `TypeInstance<T>` per container instance with its profiles, includes and group,
where `"config": "$/groups/stores/containers"` is a path query into the config). It is already a
configuration document, but C++ sees only strings: a misspelled profile name or path is found by
MBT at build time if at all, every instance repeats the headers its type already implies, and
profiles are named by strings unrelated to their definitions. It also holds profile data in the
wrong place:

- `Map<UID256, CowBlockID<UID64>>` (CowLite only) and `Map<UID256, CowBlockID<UID256>>` (Cow
  only) are two different instances, since the profiles' `block_id` differ, written by hand
  from one rule: `Map<UID256, block_id>`, monomorphized per profile. The rule belongs to the
  profile description (the service containers its stores need); each profile then yields its
  own instance from it. The same holds for `AllocationMap`, `Sequence<2>` and
  `Sequence<4>`, listed for `["CowProfile", "CowLiteProfile"]`, that is, for the CoW profiles.
- `Map<UID256, SnapshotMetadataDT<DataTypeFromProfile<ApiProfile<CowProfile>>>>` names
  `CowProfile` inside the type but is instantiated for CowLite too; it works only because both
  have the same API profile, and breaks with a second API profile. It should name the API
  profile of the profile it is instantiated for.
- `"NoCowProfile": {"enabled": false}` contradicts CMake.

The new arrangement (built in step 4, below):

- **The registry is C++** (`containers-api/include/memoria/generator/registry.hpp`). The
  container kinds and the core container instances are values; the service containers of the
  stores are rules in the profile descriptions (`ProfileDesc::service_containers`, written
  with `rule::fixed`, `rule::slot` and `rule::apply`: `rule::apply(^^Map, {rule::fixed(^^UID256),
  rule::slot("block_id")})`, the snapshot metadata map from `api.tag`); each profile
  monomorphizes the rules on its own slots, so two profiles with different `block_id` get two
  different `Map` instances from one rule. Profiles are referred to by their descriptions, not
  by strings, so a typo is a compile error. The headers to include come from where each type is
  defined (`std::meta::source_location_of`, see "The new MBT"), so `includes` lists go. The
  `handler` names go with the generated init files.
- **Lookup of the factory.** The factory of an instance (BTSS or BTFL, and its headers) is
  found by its container template in the registry's list of container kinds, not by
  evaluating a `TypeFactory<T>::ID` constant. When the container specs of step 3 exist, the
  kind can come from the spec's `base`.
- **Initialization data.** `init_core_containers` and `init_store_containers` keep their
  meaning: `register_ctr_type_reflection<T>()` for every container type and
  `InitCtrMetadata<T, Profile>()` for every instance and enabled profile. They are hand-written
  C++ with `template for` over the registry (below); `ctr_init.cpp` is no longer generated.
- **The enabled profiles come from CMake only.** Every registered profile is built unless the
  cache variable `MEMORIA_DISABLED_PROFILES` names it. CMake passes the list to MBT as
  `--disable` and to C++ through `memoria/generator/profile_switches.hpp`, which it writes with
  `configure_file`; `memoria/generator/enabled.hpp` checks the names against the registry.
- **Dropped:** the empty `ctr_datatypes.cpp` files, the factory and instance headers and all
  PCH files (clang PCHs that the build never reads), `generated-codegen.hpp`, the state file,
  the dry-run list, libclang.

### The new MBT

MBT stays a program run at configure time that writes the per-instance translation units and
tells CMake about them (the owner's choice, option A). What changes is its input: instead of
parsing `codegen_memoria.hpp` with libclang and reading SDN strings, it is built with GCC 16.2
and `-freflection`, includes the registry, and reads it by reflection. Its output half (Trama
templates, files written only when they change) stays.

It works in two phases.

**At MBT's compile time** reflection turns the registry into plain tables, and the plain
algorithms of `memoria/generator/plan.hpp` work on them. `instances_of()` builds the list of
instances: the core instances, then every profile's rules monomorphized for it (the rule is
checked on the plain slot table by `rule_error()`, then `realize_rule()` substitutes). Every
profile counts, enabled or not, so an instance's index does not depend on the switches.
`plain_of()` extracts, per instance, the type's name, its group, its kind, where it comes from
(`core_instances[6]` or `profile 'CowLiteProfile', service_containers[1]`), the rule as written
and as monomorphized, and the type's headers:

```cpp
struct InstanceInfo {
    const char* type_name_c;        // display_string_of the type
    Group group;                    // core or store
    int profile;                    // -1 for a core instance, else the profile whose rule made it
    std::uint32_t source;           // the index in core_instances or service_containers
    int kind;                       // the index in the kinds, -1 when none matches
    const char* rule_c;             // the rule as written, "" for core
    const char* rule_instance_c;
    const char* rule_slots_c;
    const Header* headers_c;
    std::uint32_t n_headers_c;

    constexpr std::string_view type_name() const noexcept { return type_name_c; }
    constexpr std::span<const Header> headers() const noexcept { return {headers_c, n_headers_c}; }
    // and the other accessors
};

constexpr Plain reg = plain_of(kinds, instances, profiles::registry, true);
static_assert(registry_message(reg, true).empty(), registry_message(reg, true));
```

The storage fields are `const char*` and pointer plus count because `define_static_array`
needs structural types, and `std::string_view` and `std::span` are not; code reads them through
accessors that return `std::string_view` and `std::span`.

The header list of an instance comes from `std::meta::source_location_of` of the type and of
each type argument, recursively. A class template's own location is its first declaration, so
the specialization is used, after `size_of` has instantiated it (a specialization that a rule
named while only `forward.hpp` declared its template keeps that location until then). Each
absolute path is cut at the last `/include/`, which gives `memoria/api/map/map_api_factory.hpp`.
The factory's headers come from the container kind; the profile's implementation header from
its slot `implementation`. A type that MBT sees only declared is an error naming the type and
`forward.hpp`.

**At MBT's run time** plain C++ turns the tables into files (`mbt/main.cpp`):

1. Keep the rows whose profile is enabled (`expand()`; `--disable` on the command line).
2. Name each file by the old rule (`file_stem()`): split the type name at characters that are
   not letters or digits, drop the tokens `class`, `struct`, `union` and `memoria`, join, then
   `_<Profile>_.cpp` (`MapBigIntVarchar_CowProfile_.cpp`), in `containers/generated` or
   `stores/generated` by group.
3. Render the TU with Trama and write it only if it differs.
4. Delete the files in the output folders that no row produced.
5. Write `generated/instances.cmake` with the profiles, the enabled ones and the source lists
   per group, which CMake includes.

The order is the registry's, then the profiles' order, so the output is the same on every run.
An instance whose container has no kind, two instances with one file name, and a type MBT
cannot find the header of are errors naming the instances, at MBT's compile time; the first
two are also checked by `registry.hpp` in every TU.

**What a TU contains.** It does not spell the container type as text: a string from
`display_string_of` is not guaranteed to be valid C++ (aliases, default arguments, constant
expressions in template arguments). It names the type and the profile by their indices,
through splices, and checks that the indices still name what it was generated for:

```cpp
// Generated by MBT (mbt/main.cpp) from the container registry,
// memoria/generator/registry.hpp; do not edit.
// memoria::Map<memoria::BigInt, memoria::Varchar>
// for CowProfile, from core_instances[6].
// `mbt --explain MapBigIntVarchar_CowProfile_.cpp` says why each header is here.

#include <memoria/containers/map/map_factory.hpp>
#include <memoria/containers/map/map_impl.hpp>
#include <memoria/api/map/map_api_factory.hpp>
#include <memoria/core/datatypes/core.hpp>
#include <memoria/profiles/impl/cow_profile.hpp>
#include <memoria/generator/registry.hpp>

namespace memoria {

using Profile = typename [: profiles::registry[0]->tag :];
using CtrName = typename [: generator::instance_type(6) :];

static_assert(generator::stale_message(6, "memoria::Map<memoria::BigInt, memoria::Varchar>", 0, "CowProfile").empty(),
              generator::stale_message(6, "memoria::Map<memoria::BigInt, memoria::Varchar>", 0, "CowProfile"));

MMA_INSTANTIATE_CTR_BTSS(CtrName, Profile)

}
```

`template struct [: r :];` does not compile (the grammar of an explicit instantiation wants a
template name with arguments), and is not needed.

The registry header holds descriptions and declarations, not container implementations, so
both MBT and the TUs include it cheaply, and MBT builds without the B-tree engine.

**Initialization in C++** (`containers/ctr_init.cpp`, `stores/ctr_init.cpp`):

```cpp
void init_core_containers()
{
    template for (constexpr std::meta::info type: generator::instance_types<generator::Group::core>) {
        register_ctr_type_reflection<typename [: type :]>();
    }
    template for (constexpr generator::EnabledInstance i: generator::enabled_instances<generator::Group::core>) {
        InitCtrMetadata<typename [: i.type :], typename [: i.profile :]>();
    }
}
```

`enabled_instances<G>` are the rows of `expand()`, the function MBT runs, for the enabled
profiles; `instance_types<G>` their types, each once. `template for` expands the body once per
element, so the loops make the call list the generated files made. The definitions the calls
need are in the per-instance TUs; a missing TU is a link error, as before.

### Verification

Before the rewrite, the current outputs are snapshotted (stage 0). The new MBT's outputs are
compared to them: file names exactly; contents after normalizing type spelling (clang writes
`class memoria::Map<...> >`, GCC `memoria::Map<...>>`) and the new type-by-index line.


## Tools

- **clangd** cannot parse reflection syntax. Reflection is kept to a narrow set of headers (the
  descriptions, the queries, the factory, the registry); part implementations stay ordinary C++
  so that the editor understands most of the code.
- **clang** is not needed for the product after the switch. The `dev` preset moves to GCC 16.2;
  a clang preset is kept only while some code still needs it, and its removal is a step of its
  own.
- **The Logos Writ library** is built by clang and links against the same libstdc++ ABI; the
  prototype linked it from GCC. The build uses the libstdc++ of GCC 16.2 (rpath).


## Order of work

0. **Safety net.** GCC 16.2 installed; the `dev` preset on GCC 16.2 with `-std=c++26
   -freflection`; full ctest and ASan green. Golden snapshots: every `TypeHash`, the node layouts
   (`sizeof`, field offsets) and the six `CtrTF` structures of every container and profile, and
   MBT's outputs. Remove `seq_dense` and `composite`. Fix the `NoCowProfile` contradiction.
1. **The metafunction library**: standard replacements, dead code, MP11 out; `TypeHash`
   reimplemented against its golden table.
2. **Profiles**: descriptions, queries, `compat.hpp`; every consumer of `ProfileTraits` moved to
   the queries; the ten places reduced to one; CoW chosen by the `cow` slot.
3. **The container factory**: spec, layout, assembly for Map, equal to the golden structures;
   the parts experiment and the read-only/writable decision on Map; then every container. The
   downcast in the read-only parts' `self()` (below) goes, and UBSan's vptr check is turned
   back on.
4. **The generator**: the registry, initialization in C++, the host program, CMake; MBT
   removed.
5. **Cleanup**: `compat.hpp` removed, the clang preset removed if nothing needs it.
6. **Rides**: the eDSL for walks over BTFL trees on the new base, in
   [btfl-rides-design.md](btfl-rides-design.md).

Each step keeps ctest green and the golden snapshots equal.

### Step 0: done

Branch `meta/stage0`, 2026-11-28.

- **Toolchain.** All presets but `clang-dev` build with the GCC 16.2 in `~/opt/gcc-16.2`
  (cache variable `MEMORIA_GCC_ROOT`, checked at configure time), `-std=c++26 -freflection`
  (`MEMORIA_REFLECTION`). Binaries carry a RUNPATH to its `lib64` and load its libstdc++;
  Writ/C++ (clang-21), Boost, ICU, fmt and libclang link unchanged. MBT is built by GCC 16.2
  on libclang 21, and its outputs are byte-identical to the clang-built MBT's. `gcc-dev` is
  folded into `dev`; `clang-dev` is Clang 22, C++26 without reflection.
- **GCC 16.2 port.** The product compiled on the first try (the snapshot fixes of the
  prototype were already in). The asan preset needed three changes: UBSan's vptr check is off
  (below); the null-pointer checks of UBSan make GCC refuse `p == nullptr` on the address of
  a template parameter object in a constant expression, so the reflection spikes compile
  without them; and an `extern thread_local` read under `-fsanitize=null` was reported as a
  null store (a GCC code generation fault, avoided with `constinit`). One test's stack budget
  is relaxed under ASan.
- **Undefined behaviour found.** GCC's vptr check reports, on every container call, the cast
  in the read-only parts' `self()`: `this` is cast to the read-only `Ctr<CtrTypesT<...>>`,
  but the object is the writable `Ctr<RWCtrTypesT<...>>`, of which the read-only `Ctr` is not
  a base. `MemoryStoreBase`'s constructor also casts to the derived store before it exists.
  The check stays off until step 3 removes `self()`.
- **Golden snapshots** in `tests/golden` (its README), compared by ctest (label `golden`):
  `typehash.txt` (every `TypeHash` value and the registry `ctr_init` fills), `ctrtf.txt` (the
  six `CtrTF` structures and `sizeof` of headers, nodes and packed structs of the 52 container
  and profile instances), `layouts.txt` (every field offset, by reflection), and MBT's dry-run
  list and the SHA-256 of its 84 text outputs. Produced by GCC 16.2; type names are demangled
  `typeid` names, the same with clang.
- **Removed:** `seq_dense`, `composite`, and `core/tools/isymbols.hpp`, which only
  `seq_dense` used.
- **NoCowProfile.** The `"enabled"` key is gone from `codegen_memoria.hpp`, and MBT rejects it;
  the profiles listed there are all enabled unless CMake passes `--disable`. NoCowProfile's
  `TypeHash` is new, 6127387569382240222 (the first 8 bytes of SHA-256 of
  `memoria::NoCowProfile`); no store wrote one before.
- **ctest:** 338 of 338 on `dev` (74 s) and on `asan` (362 s), exit code 0. The asan test
  preset sets `ASAN_OPTIONS=detect_stack_use_after_return=0`: with ASan's fake stacks the HRPC
  tests over h2, h2c, h3 and quic run 20 to 45% slower alone and pass the 100 s limit of
  their script under the full ctest load; no report depends on the option. The ASan
  runs found one real fault outside this work: the QUIC transport counted a message's timeout
  from its last byte even across a window closed by a stalled consumer, and stopped the stream
  as soon as the window opened; fixed, with a test. `ingest_map` and `point_ops` run a tenth of
  their rows under sanitizers.

### Step 1: done

Branch `meta/step1-metafunctions`, 2026-11-28.

- **Replaced by the standard** at every use: `IfThenElse` by `std::conditional_t`, `TypeTag` by
  `std::type_identity`, `VoidT` by `std::void_t`. `FnTraits` is gone: the packed dispatcher takes
  the return type of `fn.stream(...)` with `decltype` and picks its specialization with a
  `requires` clause. Traits whose specializations all derived from `HasType` or `HasValue`
  (`UnPtr`, `DTTParameters`, `DTTIsNDFixedSize`, `IsExternalizable` and eleven others) derive
  from `std::type_identity` or `std::integral_constant` and are read through `::type` and
  `::value`. `Select` and `ListHead` are `meta::at`, which is pack indexing (`Ts...[I]`).
- **`memoria::meta`** (`core/include/memoria/core/meta/`): `list.hpp` has the operations on
  `TypeList` and `ValueList` that code keeping types in lists still needs (`size`, `at`,
  `value_at`, `concat`, `concat_values`, `take`, `drop`, `sublist`, `replace`, `pick`,
  `transform`, `to_tuple`, `as_tuple`), each a pack expansion; `message.hpp` builds
  `static_assert` messages at compile time; `type_hash.hpp` is the `TypeHash` function. The
  headers need no reflection, so MBT's libclang and clangd read them. Every error of `list.hpp`
  is one `static_assert` with a computed message (`meta::at: index 3 is out of range for a list
  of 3 elements`) and the only error of the compile; ctest `unit.meta.error.1` to `.14` compile
  `tests/unit/meta_errors.cpp` and match each message. `meta_test.cpp` checks the operations
  with `static_assert` (they have no run-time part) and runs the message builder at run time.
  `MergeLists`, `MergeValueLists`, `ListSize`, `Sublist`, `ListSubset`, `TransformTL`,
  `MakeTuple` and `AsTuple` became these operations at all their uses.
- **Boost.MP11 is out**: `mp_at_c`, `mp_take_c`, `mp_drop_c` and `mp_transform` were its uses.
- **TypeHash.** `meta::type_hash` is a constexpr function over a span of `uint64_t`;
  `HashHelper<Base, Values...>` keeps its name and calls it, so the `TypeHash` specializations
  did not change. The template MD5 it replaces was not MD5 of a byte string: the input is the
  number of 32-bit words, then each value as its low and high half, zero-filled to blocks of
  16 words, without MD5's padding; and step 9 of round 3 reads word 3 instead of word 13. The
  new code reproduces both, and `md5_word_order` says so. Before the old code was removed, a
  scratch program compared the two at compile time on 130 inputs of 1 to 41 values; the golden
  `typehash.txt` is equal. `tests/unit/type_hash_test.cpp` runs the function at run time on the
  inputs of `Map<BigInt, Varchar>`, `Sequence<2>` and five sequences of one to three blocks and
  compares with the compile-time values, and checks the word layout and the word order.
- **TypeHash is SHA-256** (owner, 2026-11-28: fix the word order; compatibility with stores on
  disk is dropped). The input is the number of values and the values as 64-bit little-endian
  integers; the hash is the first 8 bytes of its SHA-256, little-endian, the same scheme as
  `compute_full_type_hash` and the `NoCowProfile` hash. `meta::type_hash` uses the constexpr
  `Sha256` of `core/tools`. Every composite `TypeHash` changed (the golden files with them);
  hand-written leaf numbers did not. Stores written before do not open. The unused run-time
  `MD5Hash` (`core/tools/md5.hpp`) went with it. The test's expected values come from Python's
  `hashlib`.
- **Removed:** `IfThenElseT`, `IfTypesEqual`, `Select`, `SelectV`, `SelectVOrDefault`,
  `ListHead`, `ListTail`, `False`, `TypePrinter`, `ListPrinter`, `TypesPrinter`, `Max`, `Min`,
  `ToMp11`, `FromMp11`, `ForEachItem`, `ForOneOf`, `FailIf`, `FailIfV`, `NullType`,
  `IncompleteType`, `TypeIsNotDefined`, `TypeNotFound`, `Composite`, `UInt32List`, `HasType`,
  `HasValue`, `HasU64Value`; `ViewToDTMapping` (30 specializations, no reader),
  `CtrDirectoryHelper`, `BlockDispatcher` (`core/container/dispatcher.hpp`, which could not
  compile: it read `List::Head`); the `TypeHash` specializations for `TypeList` and
  `std::tuple`, which named a member that `Md5Sum` does not have; `SharedIter`; the extension
  hooks `ContainerExtensionsTF`, `RWContainerExtensionsTF`, `BlockIteratorStateExtensionsTF` and
  `BTTypes::BlockIteratorStateInterface`, never specialized or read; `types/registry.hpp`.
  `ProfileIsCopyOnWrite` had no users; step 2 removed it. Of the 1768 lines of `core/types`,
  554 remain: `Linearize` and `list_tree` (418, kept for step 3), `ForEach` (97, run-time
  loops over indices) and two umbrella headers.
- **Deviation: `Type` members kept in the layout builders.** The builders of the B-tree layout
  (`bt_tools_size_list_builder`, `bt_tools_streamdescr_factory`, `bt_tools_index_range`,
  `list_tree`, `linearize`) and the stream type factories of the containers (`MapKeyStructTF`
  and the others) mixed `HasType` with hand-written `Type` members, and generic code reads them
  through `::Type`, the reflection spike too. They now spell `using Type = ...` out instead of
  moving to `std::type_identity`: the protocol goes with these builders in step 3, and changing
  it now would touch every builder twice.
- **Kept:** `ConstValue` and its aliases (`IntValue`, `UInt64Value`, `BoolValue`), which the
  `TypeHash` specializations and the value lists use as values with a `Value` member;
  `TypeList`, `TL` and `ValueList` themselves, whose names are in `ctrtf.txt` and `layouts.txt`.
- **Step 2's scope.** Steps 1 and 2 ran at the same time; step 1 was rebased onto step 2.
  Nothing in `containers-api/include/memoria/profiles/`, `profile_metadata.cpp`, `codegen/` or
  the profile CMake options changed in step 1. The two part-list lines of `BTTypes` that pick
  the CoW parts read `std::conditional_t<ProfileIsCoW<Profile>, ...>`.
- **ctest:** after the rebase onto step 2, 382 of 382 on `dev` (102 s) and on `asan` (369 s),
  exit code 0: the 360 of step 2, the 15 compile tests of `meta_errors.cpp` (14 errors and the
  file without errors) and 7 unit test cases. The golden snapshots are unchanged.

### Step 2: done

Branch `meta/step2-profiles`, 2026-11-28.

- **Files**, in `containers-api/include/memoria/profiles/`: `descriptor.hpp` (`ApiProfileDesc`,
  `ProfileDesc`, `StoreDesc`, the slot annotations, `slot_table()`, `derive()`), `slots.hpp`
  (the algorithms on plain data, no reflection), `query.hpp`, `defs/api/core.hpp`,
  `defs/cow.hpp`, `defs/cow_lite.hpp`, `defs/no_cow.hpp`, `all.hpp` (the registry and its
  check), `compat.hpp`, and two the design did not list: `forward.hpp` declares the templates
  the descriptions name (`AbstractPage`, `PageShared`, `ICowStore`, the block pointers), so the
  registry includes no block or store header and those headers can use the queries;
  `config.hpp` holds `fixed_string` and the mode for MBT (below). A profile's tag type
  (`CowProfileT`) is declared in its `defs/` file. `impl/*_profile.hpp` only include the
  implementation headers of a profile now.
- **Descriptions.** A profile is written as in the sketch above, with two differences: it
  has a `tag` slot (the type the code is templated on), and `.store.interface` is the
  template (`^^ICowStore`); `derive()` computes `block`, `store.type`, `store.block_shared`
  and `store.block_ptr` (the CoW or non-CoW pointer, from `cow`) with `substitute`. The derived
  slots are annotated; `slots.hpp` holds their rules as data (target, inputs), checked on the
  plain table before anything is substituted. `api` points to the `ApiProfileDesc`. Names are
  the tag names (`CowProfile`, not `Cow`), the ones MBT, the generated files and datascope
  already use. The `stores` list of the sketch is not there: nothing would read it before
  step 4. The ID factories are not slots: `make_random_ctr_id<P>()` and the others are
  derived from the ID types (`RandomID<T>`). `type_hash` values are unchanged (golden).
- **Queries:** `profile_type<P, "block_id">`, `profile_type<P, "api.ctr_id">`,
  `profile_template<P, "store.block_ptr", Args...>`, `profile_value<P, "cow">` (flag, number
  or string), `api_type<A, "ctr_id">`, `api_value`, `profile_name<P>`, `is_profile<T>`,
  `require_api<P, A>`, `profile_slots<P>` (the plain table, readable at run time) and
  `describe<P>()`, `describe_registry()`. P is the tag type; the description is found in the
  registry by its tag. The short names in `profiles/common/common.hpp` (`ProfileBlockID`,
  `ProfileStoreType`, `ApiProfile`, `ProfileSharedBlockPtrTF`, `ProfileIsCoW` and the others)
  are now one-line queries, so their 300 or so uses read the descriptions. The 20 direct uses
  of `ProfileTraits<P>::...` (stores, `store.hpp`, `bt_factory.hpp`) moved to the queries.
  `TypeHash` of every registered profile and API profile is one constrained partial
  specialization reading `type_hash`.
- **Errors.** Every message is built by `slots.hpp`; the queries put it in one
  `static_assert` (`derive()` throws `std::meta::exception`, so the error points at the
  description). Covered by `tests/profiles` (14 tests, label `profiles`): a misspelled path,
  nested and in the API profile, with "did you mean"; a type that is not a registered profile
  or API profile, with the list of registered ones; a value slot read as a type and the
  reverse; a missing slot; a derived slot without its input; a template slot holding a type;
  a profile whose API profile is not the registered one; an API profile mismatch; two
  profiles with one name. `tests/unit/profile_slots_test.cpp` runs the same algorithms at run
  time on the tables the compiler built for the registered profiles and checks the same
  messages. `tests/golden/profiles.txt` (in `golden.types`) is `describe_registry()`: every
  slot of every description with its kind, whether it is derived, and its value.
- **GCC 16.2 under UBSan's null checks** (the asan preset) cannot evaluate, in a constant
  expression, a comparison of a static object's address with null or with another object's
  address. `std::string`'s constructors, `append()` and `operator+` and `std::string_view`'s
  `find()` make such comparisons with their pointer arguments. So the profile code builds
  strings with `push_back` (`cat()` in `slots.hpp`), keeps names as `std::string_view`, never
  compares description pointers (an unset `api` points to an empty description, and identity
  is compared with `reflect_object`), and finds registry entries by index. The prototype's
  other GCC bugs: the `inline constexpr` one is fixed in 16.2; the slot annotations have no
  members, which avoids the `reflect_constant failed` one; `define_static_array` of `Slot`
  rows works when their strings come from `define_static_string`.
- **CoW is chosen by the `cow` slot everywhere:** the B-tree parts (`bt_factory.hpp`), the node
  serializer (`if constexpr (ProfileIsCoW<Profile>)` in `NodePageAdaptor`; the
  `BTNodeNodeMethodsSelector` specializations are gone), `IBlockOperations` (a partial
  specialization constrained on `cow`, instead of one per profile name) and the block
  pointer (`store.block_ptr`). `ProfileIsCopyOnWrite`, the specializations of
  `ProfileSpecificBlockTools` (all three did nothing) and `ContainerOperations<CowProfile>`
  (the same as the primary template) are gone. A CoW profile can no longer get the non-CoW
  serializer.
- **The ten places.** Now one (the `defs/` file and the line in `all.hpp`): `ProfileTraits`,
  `TypeHash`, `IBlockOperations` and the other per-profile specializations,
  `BTNodeNodeMethodsSelector`, `profile_metadata.cpp` (`InitProfileMetadata()` loops over the
  registry with `template for`; `global()` and `local()` are defined in `metadata.hpp`, so no
  explicit instantiation per profile is needed), and introspect (the SWMR store reports its
  description's name, the LMDB and memory stores use `profile_name<NoCowProfile>` and
  `profile_name<CowProfile>`; no name is recovered from `typeid`). Left for step 4: the
  profile list in `codegen_memoria.hpp`, the CMake options `BUILD_*_PROFILE` and the defines
  `MEMORIA_*_PROFILE`, the `#ifdef`s in `stores/static_core_stores_init.cpp` and
  `tests/golden/golden_dump_main.cpp` (they need the enabled profiles from a header CMake
  writes), and the store partial specializations on `CowProfileT<>` and `CowLiteProfileT<>`
  (the SWMR mapped and OLTP snapshots: they pick a store implementation, the store's choice
  rather than the profile's; a slot for the block ID scheme could select them when the
  registry also lists stores).
- **MBT** still parses `codegen_memoria.hpp` with libclang 21, which has no reflection. In that
  parse (`MEMORIA_CODEGEN`, `config.hpp`) the descriptions, the registry and `compat.hpp` are
  left out and the queries are declared without definitions; `codegen_slot` specializations
  next to `core_api` give the three API types that some headers use outside templates, and
  `ApiProfile<P>` is `CoreApiProfile`. The unit test checks `codegen_slot` against the
  description. MBT's outputs are unchanged (golden). The mode goes with MBT in step 4.
- **What goes through `compat.hpp`:** `ProfileTraits<P>` and `ApiProfileTraits<A>`, now
  primary templates derived from the short names. Nothing in the product uses them; the
  metaprogramming spikes compare their own descriptions with them. Step 5 removes them.
- **Clang.** The product needs reflection now; the `clang-dev` preset no longer builds it
  (`descriptor.hpp` stops with an `#error` that names the requirement). The plain half,
  `slots.hpp`, still parses with clang and clangd.
- **ctest:** 360 of 360 on `dev` (197 s) and on `asan` (878 s), exit code 0: the 338 of step
  0, the 14 tests of `tests/profiles` and 8 unit test cases. The golden files of step 0
  (type hashes, `CtrTF` structures, layouts, MBT outputs) are unchanged; `profiles.txt` is
  new.

### Step 4: done

Branch `meta/step4-mbt`, 2026-11-28.

- **The registry** is `containers-api/include/memoria/generator/registry.hpp`: six container
  kinds (the template or class, `BTSS` or `BTFL`, the factory's headers), the 14 core
  instances of `codegen_memoria.hpp` in its order, and `instances`, built by
  `instances_of()`: the core instances, then each profile's rules monomorphized for it, 24 in
  all. Every profile counts, enabled or not, so an index does not depend on the switches.
  `instance_type(N)` is the type a generated file splices. The header includes the API
  factory headers that declare the container types and the datatype headers, not the
  containers' implementations.
- **The rules** are a slot of the profile description, `service_containers`, written with
  `rule::fixed`, `rule::slot` and `rule::apply`; the two CoW profiles list the five of
  `defs/service_containers.hpp` (`AllocationMap`, `Map<UID256, block_id>`, the snapshot
  history map `Map<UID256, SnapshotMetadataDT<DataTypeFromProfile<api.tag>>>`, `Sequence<2>`,
  `Sequence<4>`), NoCowProfile none. So `Map<UID256, CowBlockID<UID64>>` (CowLite) and
  `Map<UID256, CowBlockID<UID256>>` (Cow) are two instances of one rule, and the history map
  names the profile's own API profile instead of `CowProfile`'s. A rule is flattened into plain
  rows (`profiles/rules.hpp`) and checked there (`rule_error()`: the rows are one term, each slot
  exists and holds a type, with "did you mean"); `realize_rule()` substitutes at the exit and
  removes aliases. A second new slot, `implementation`, names the profile's implementation
  header. `profiles.txt` shows both.
- **The plain algorithms** are `memoria/generator/plan.hpp`, without reflection: `expand()`
  (rows of an instance and a profile, for the enabled profiles), `file_stem()` and
  `file_name()` (the old rule), `header_lines()` (the headers of a file, without repeats, each
  with its reason), `explain()`, and the messages: `kind_error()`, `duplicate_file_error()`,
  `header_error()`, `unknown_profile_error()`, `disabled_profile_error()`. `plain_of()`
  extracts their input by reflection. The storage fields are `const char*` and pointer plus
  count (structural types for `define_static_array`); accessors return `std::string_view` and
  `std::span`. `registry.hpp` checks the kinds and the file names at compile time in every TU;
  MBT also checks the headers.
- **Header selection.** The headers of a type come from `source_location_of` of the type and
  its type arguments, recursively, cut after the last `/include/`. Two things were found on
  GCC 16.2: the location of a class template is its first declaration (often
  `profiles/forward.hpp`), while a specialization's is the template's definition; and a
  specialization that was named while only the declaration was visible (a rule in a profile
  description) keeps the declaration's location until it is instantiated. So the generator
  takes the specialization's location after `size_of` has instantiated it, and a type that MBT
  sees only declared is an error naming `forward.hpp`. MBT includes
  `swmr_store_datatypes.hpp` for `SnapshotMetadataDT`.
- **The host program** is `mbt/main.cpp`, built by GCC 16.2 with `-freflection` in
  `build/<preset>/mbt-explicit` at configure time (it links Core for the include paths and
  Logos::writ for Trama). At configure time CMake runs it: it writes the 52 files only when
  their text changes, removes the files of `containers/generated` and `stores/generated` that
  no row makes (in an old build directory, the 44 old headers, PCHs and init files), and writes
  `generated/instances.cmake` (`MEMORIA_PROFILES`, `MEMORIA_ENABLED_PROFILES`,
  `MEMORIA_GENERATED_CORE_SOURCES`, `MEMORIA_GENERATED_STORE_SOURCES`), which CMake includes.
  A generated file names its instance and profile by index and checks with a `static_assert`
  that the indices still name the type and profile it was generated for (`stale_message()`).
- **The outputs compared with the old ones.** The old MBT's outputs of the base commit were
  kept and compared with the new ones, types normalized as `tests/golden/README.md` says: the
  52 file names are the same; in each file the container type, the profile and the
  instantiation macro are the same; the headers differ on purpose: the API header (`map_api.hpp`
  and the five others, which the factory headers include) is replaced by the header that
  declares the container (`map_api_factory.hpp`), `core/datatypes/core.hpp` (32 files) and the
  registry (52) are added. The calls of the two old `ctr_init.cpp` files are the calls of the
  C++ initialization (72, `tests/unit/data/generator/ctr_init_calls.txt`, checked by
  `generator_test.cpp`), the store metadata now in profile order. `golden.types` did not
  change. `golden.mbt` now keeps every output with its text (`mbt/outputs.txt`: the 52 files
  and the CMake list) and two `--explain` outputs (`mbt/explain.txt`), in place of the dry-run
  list and the SHA-256 sums, so that a change shows as a diff.
- **ctr_init in C++.** `containers/ctr_init.cpp` and `stores/ctr_init.cpp` loop with `template
  for` over `generator::instance_types<G>` (the types of a group's rows, each once) and
  `generator::enabled_instances<G>` (its rows for the enabled profiles), both computed by
  `expand()`, the function MBT runs. The step went straight to the C++ functions instead of
  first generating `ctr_init.cpp` with the new MBT: the comparison of the call lists and the
  unchanged `golden.types` (which records what the initialization registers per profile) cover
  what a generated file would have shown.
- **`mbt --explain <file>`** prints the instance and its index, where it comes from (the
  registry entry, or the profile's rule as written, as monomorphized and the slot values it
  read), the profile, the factory and macro, the folder and library, and each header with the
  reason for it. `mbt/explain.txt` is its golden output for a core instance and a rule-made one.
- **CMake.** The options `BUILD_COW_PROFILE`, `BUILD_COW_LITE_PROFILE`, `BUILD_NO_COW_PROFILE`
  and the defines `MEMORIA_*_PROFILE` are gone; every registered profile is built unless the
  cache variable `MEMORIA_DISABLED_PROFILES` names it (an old option set to OFF stops the
  configure with a message). CMake passes the list to MBT as `--disable` and writes it into
  `generated/include/memoria/generator/profile_switches.hpp`; `generator/enabled.hpp` checks
  the names against the registry and gives `enabled_profiles` and `profile_enabled<P>`. The
  `#ifdef`s of `static_core_stores_init.cpp` and `golden_dump_main.cpp` are `if constexpr
  (profile_enabled<P>)`; the stores and the reactor tests choose sources by `IN_LIST
  MEMORIA_ENABLED_PROFILES`. CMake configures again when the registry, a profile header or MBT
  changes, or when a build-time run of MBT rewrote the list; at build time a rebuilt MBT
  rewrites the files whose text changed (a stamp, `generated/mbt.stamp`, keeps it from running
  on every build). A run with `--disable NoCowProfile` writes 38 files.
- **Removed:** the libclang MBT (its 20 sources and headers), `codegen/include/codegen_memoria.hpp`,
  the annotated `TypeFactory` specializations (`app_init/include/memoria/codegen/codegen.hpp`),
  `codegen_ctrinit.hpp`, `cmake/MemoriaClang.cmake`, `MEMORIA_LLVM_VERSION`,
  `MBT_C_COMPILER`, `MBT_CXX_COMPILER`, `BUILD_REUSE_CODEGEN_CONFIG`, and, from the profile
  headers, the mode for the libclang parse (`MEMORIA_CODEGEN`, `MEMORIA_PROFILES_REFLECTION`,
  the declaration-only queries, `codegen_slot`, the `ApiProfile = CoreApiProfile` branch).
  libclang is no longer used anywhere and the build no longer finds it; `libclang-21-dev` and
  `llvm-21-dev` left the Docker package list. The PCHs are gone, and with them the failure
  "generated-codegen.hpp is newer than its precompiled header" once seen in a fresh asan build:
  the asan tree of this step was configured from scratch and built MBT without it.
- **Errors**, each with a test that checks the message: a registry type of no container kind
  (`generator.errors.1`), a rule that makes the file of a core instance (`generator.errors.2`),
  a name in `MEMORIA_DISABLED_PROFILES` that is not a registered profile (`generator.errors.3`),
  and for MBT's command line a profile not in the registry, a file of a disabled profile asked
  for with `--explain`, an unknown file, missing arguments (`generator.mbt.*`); a rule with a
  misspelled slot (`profiles.errors.14`). `tests/unit/generator_test.cpp` runs the same
  functions at run time on the tables the compiler built and checks the same messages, the 52
  old file names, the header lists and the initialization's calls.
- **Deviations from the design.** The factory is found by the container kinds of the registry,
  not by a `ContainerSpec`'s `base` (the specs are step 3's, done at the same time). The rows
  are not one `Row` array computed at MBT's compile time: the plain tables hold the instances,
  and the rows (`expand()`) are computed where they are used, by MBT at run time and by
  `enabled.hpp` at compile time. The profile's header in a file is its implementation header
  (`impl/cow_profile.hpp`, from the new slot), not its description's: the factories need the
  block types. ctr_init was not generated first (above). A generated file splices the profile
  too (`profiles::registry[N]->tag`) and checks both indices. The stores of a profile are still
  chosen by the stores' CMake and init code, by profile name; no `stores` list was added to the
  descriptions.
- **ctest:** 398 of 398 on `dev` (217 s) and on `asan` (377 s, one test skipped as before:
  the malloc test that needs the malloc replacement), exit code 0: the 382 of step 1, the 16
  new ones (`profiles.errors.14`, `generator.errors.none` and `.1` to `.3`, the four
  `generator.mbt.*`, seven unit test cases of `generator_test.cpp`). The asan tree was
  configured from scratch. `golden.types` is unchanged; `profiles.txt` has the two new slots;
  the `golden.mbt` files are new.

### Step 3: done

Branch `meta/step3-factory`, 2026-11-28.

- **Files**, in `containers/include/memoria/prototypes/bt/factory/`: `layout_plain.hpp`
  (`validate()` and `layout()` on plain rows), `spec.hpp` (`ContainerSpec`, `SpecBuilder`,
  `ctr_spec<Name>`, `spec_tables()`, `ctr_param`), `layout.hpp` (`LayoutOf<CtrSizeT, Name>`:
  the checks, the table, the six views), `parts_plain.hpp` (`part_info`, `MEMORIA_PART`,
  `select_parts()`, `duplicate_members()`, `unforwarded_members()`, `override_problems()`) and
  `assembly.hpp` (`Ctx`, `Layout`, `Nodes`, `CtrCore`, `ReadParts`, `ReadCtr`, `WriteParts`,
  `WriteCtr`, `ReadChecks`, `WriteChecks`, `describe`). The two `_plain` headers have no
  reflection. The B-tree's candidate parts are listed in `bt/bt_factory.hpp`, the prototypes'
  in `bt_ss/btss_factory.hpp` and `bt_fl/btfl_factory.hpp`. The interface adaptors are in
  `bt/container/bt_api.hpp`, `bt_ss/btss_api.hpp`, `bt_fl/btfl_api.hpp`, and one pair per
  container at the end of its read and write part headers. Gone: `BTTypes`, `CtrTF` and the
  per-container `BTTypes` layers; `CtrHelper`, `CtrStart`, `Ctr`, `ROCtrBase`, `RWCtrBase`,
  `BTreeCtrBase`, `CtrTypesT`, `RWCtrTypesT`; `IterHelper`, `IterStart`, `IteratorBase`, the
  `IterPart` chain and `BTBlockIteratorStateBase`; the `*Name` tags; `core/container/macros.hpp`,
  `names.hpp` and `iterator.hpp`; the base-class macros of `bt_macros.hpp`; every `self()`,
  `using typename Base::X` and `M_TYPE`/`M_PARAMS`; the unused `bt::ReadName` part and
  `BlockUpdateManager`; the builders of the six structures
  (`bt_tools_packed_struct_list_builder.hpp`, most of `bt_tools_streamdescr_factory.hpp` and
  `bt_tools_index_range.hpp`).
- **One layout, BTFL first.** The spec, the layout and the part selection have one form, the
  free layout (BTFL): one or more data streams laid over each other in the same nodes and,
  after two or more, a structure stream, the searchable symbol sequence that interleaves them
  and translates positions between them. The spec lists the data streams only;
  `with_structure_stream()` adds the structure stream (`StreamSize` and a `PkdSSRLESeq`
  with one symbol per data stream, indexed by the factory the spec names with
  `structure_stream()`, `DefaultBranchStructTF` otherwise; its symbol index has a row per
  `structure_index_block()` bytes of runs per bit of a symbol, 256 by default), and each
  `StreamRow` of the layout says whether its stream is data or structure. BTSS is the degenerate instance: one
  data stream, so no structure stream; the prototype (`btss` or `btfl`, which chooses the
  prototype's own parts and iterator state) is derived from the number of data streams, not
  written in the spec. Multimap's spec is two data streams and its structure branch factory;
  its layout, and the old one, are the same. A measure is named by one path in both: (stream,
  substream, column), where `LeafRow` gives the substream's branch struct, its first index
  there and its number of columns, for a data stream and the structure stream alike; that is
  what a shuttle language over guide measures, side accumulations and position translation
  through the symbol sequence can refer to.
- **Spec.** Each container's spec is a specialization of `ctr_spec` in its `_factory.hpp`,
  written with `SpecBuilder` as in "Descriptions as values": name type, named parameters (`key`, `value`,
  `alphabet_size`, read by parts with `bt::ctr_param<Ctx, "key">`), the streams with their
  groups of leaf packed structs and branch struct factories, the structure stream's branch
  factory, the container's own parts, and its two adaptors. `spec_tables()` is the reflection edge: one plain `LeafIn` row per leaf struct
  (search type, key types, indexes, size kind, all as indexes into a table of type names and
  sizes). `validate()` returns one message per problem; `LayoutOf` puts them, one per line, in
  one `static_assert`, and computes nothing else when there is one.
- **Layout.** `layout()` gives a `GroupRow` per group (branch struct: search type, key type,
  indexes) and a `LeafRow` per leaf struct (its branch struct, its first index in it, its
  substream index), with the key rule of the old `BuildKeyMetadataList`. The exit substitutes the
  branch struct factories and builds the six structures from the rows. For the 20 instances and 3
  profiles they are the CtrTF types: `tests/factory/layout_check.cpp` checked that with
  `is_same` while CtrTF still existed (commit of the layout stage), and `ctrtf.txt` is
  unchanged. Groups of several leaf structs, which no container has, were checked against the
  old builders the same way; that showed that `LeafRangeOffsetList` has one entry per leaf
  struct, not per group. With the builders gone, `layout_check.cpp` keeps that case with the
  types written out.
- **Assembly.** `Ctx<Profile, Name>` is what a part sees: `Ctx::profile` (the tag, read with the
  profile queries), `Ctx::name`, `Ctx::spec`, `Ctx::layout` (the six structures, `Position`,
  `TargetType<Path>` and the other derived types) and `Ctx::nodes` (node types, node pointers,
  dispatchers, sparse objects, extension data). The candidates are the B-tree's list, the
  prototype's and the spec's; `select_parts()` keeps the ones of an access level whose `When`
  holds (the profile's `cow` slot, the branch and leaf size kinds of the layout). The layers:
  `CtrCore<Ctx>` holds the state and has `ICtrApi<Name, ApiProfile>` as a base;
  `ReadParts<Ctx>` is `Flat<CtrCore, read parts...>`; `ReadCtr<Ctx>` is the read adaptors over
  it; `WriteParts<Ctx>` is `Flat<ReadCtr, write parts...>`; `WriteCtr<Ctx>` is the write adaptors
  over that. `SharedCtr` and `RWSharedCtr` (`core/container/ctr_impl.hpp`) derive from
  `ReadCtr` and `WriteCtr`; their names and the `MMA_INSTANTIATE_CTR_BTSS`/`_BTFL` macros are
  unchanged, so MBT's TUs and step 4's need nothing new.
- **Parts.** A part is `template <typename Ctx> struct MEMORIA_PART(access, when) XPart`; the
  annotation is `[[=bt::part_info{...}]]`, left out for MBT's libclang parse. Its member
  functions take the container as an explicit object parameter. The 51 part files were
  converted by a script (the part header, the aliases from `Base` to `Ctx`, the explicit object
  parameter, `self()`, `this->` and calls to sibling members to `self.`, out-of-line
  definitions) and then by hand. Members of parts are public: a part reaches another's members
  through its container parameter, a sibling base.
- **Interface adaptors.** The interface's virtual functions cannot be explicit object member
  functions, and a part, a sibling of `CtrCore`, could not override them anyway. An adaptor is a
  class template over `<Ctx, Base>` that derives from `Base` and overrides each virtual function
  by forwarding to the part that implements it, by its qualified name
  (`this->adapted().map::CtrRApiPart<Ctx>::find(key)`); `adapted()` is a `static_cast` to
  `ReadCtr` or `WriteCtr`, of which the adaptor is a base. The chains are
  `map::ReadApi` over `btss::ReadApi` over `bt::ReadApi`, and the same for writing. The check
  `unforwarded_members()` reports a part member that has the name of an interface function
  and no adaptor forwards it: before this step such a member overrode the function by being
  declared in the chain; now it would silently not.
- **Duplicates and overrides.** `duplicate_members()` reports two selected parts that declare a
  member of one name (the read-only container's parts, and the writable container's pairs with a
  write part); names an adaptor declares are exempt, since the adaptor hides the parts' members
  and names the one it calls. An intended override is a part annotated with `overrides` that
  derives from the part it replaces: the replaced part is not selected, and lookup finds the
  derived part's member. `btfl::ChecksPart` overrides `bt::ChecksPart` this way, and
  `alcmap::LeafLayoutPart` overrides the new `bt::LeafLayoutPart`. The duplicates the old chain
  resolved by order were: `ctr_dump_path` (two copies; the one that won is kept),
  `createRootLeaf` and `snapshot_id` (in the read base and the write base; one each kept),
  `ctr_remove_branch_nodes` (two overloads in two write parts, brought together by
  `using Base::`; the one by block ID is now `ctr_remove_subtree`), `ctr_update_path` and
  `ctr_cow_clone_path` (read-only fallbacks, virtual, overridden by write parts; see below),
  `dump_leafs` (a no-op in the read part, the real one in the write part; each adaptor names
  its own, as the old final overriders did), and `size`, `remove`, `remove_from`,
  `remove_up_to` (Vector and Set over the collection parts; the adaptors name the winners). The
  checks run in `ReadChecks` and `WriteChecks`, instantiated by `SharedCtr` and `RWSharedCtr`:
  `members_of` deduces the return types of `auto` member functions and so needs the
  container complete.
- **Read-only/writable split.** The experiment on Map compared three forms. With a deduced
  object (`this auto& self`), a read part called on the writable container deduces `WriteCtr`
  and reaches every write member, so nothing stops a read part from writing. A constraint on
  the deduced type (`requires` not writable) rejects the read parts' calls on the writable
  container, which every write path makes. The chosen form gives read parts an explicit object
  parameter of a fixed type, `this const ReadCtr<Ctx>& self` (or non-const), and write parts
  `this WriteCtr<Ctx>& self`. `ReadCtr` is a real base of `WriteCtr`, so a read part's member
  binds to the read-only subobject of a writable container: a read part sees exactly the
  read-only container also when it is called on the writable one, which is the old lookup rule,
  any instantiation of a read member that names a write member fails, and the cast that UBSan
  reported is gone. Each member is one function per container, not a template per caller type,
  which also helps in gdb. `factory.errors.8` compiles a read part that calls
  `ctr_update_map_entry` and expects GCC's "has no member named" for `ReadCtr`. One write
  operation is reachable from the read-only type on purpose: AllocationMap's chunk iterator
  updates its leaf through `CtrCore::writable_update_path` and `writable_cow_clone_path`,
  virtual, refusing in the read-only container and forwarded to the write parts by
  `bt::WriteApi`; before, the same went through virtual `ctr_update_path` in `ToolsPart`.
- **Iterators.** `bt::BlockIterState<Ctx>` (`bt/bt_iterator.hpp`) is a plain class: the path,
  the container, and the prototype's part (`btss::IterStatePart` or `btfl::IterStatePart`, the
  leaf position). The chunk iterators derive from it through `bt::ChunkTypes<Ctx>`; the
  shuttles read `bt::ShuttleTypes<Ctx>`.
- **UB.** UBSan's vptr check is on again in the asan preset. `MemoryStoreBase`'s master
  snapshot node keeps the store as its base class and converts it when used (separate commit).
- **describe.** `bt::describe<Profile, Name>` is the spec, the layout table with its branch
  structs and size kinds, the node types with their sizes, the read and write parts with where
  each came from and why it was selected, and the adaptor chains. `tests/golden/describe.txt`
  holds it for the 20 instances and 3 profiles, written by `golden_dump`, compared by
  `golden.types` and rewritten by `golden-update`.
- **Tests.** `tests/unit/factory_layout_test.cpp` runs `validate()` and `layout()` at run time
  on the rows the compiler extracted and on changed rows; `tests/unit/factory_parts_test.cpp`
  runs `select_parts()`, the override rule and the three checks on the candidate rows of Map
  and Multimap. `tests/factory`: `factory.layout.check`, `factory.errors.none` and
  `factory.errors.1` to `.12`: no StreamSize, a mixed group, a struct that is not packed, a
  type without a spec, a misspelled parameter, a branch struct factory that is not a template,
  two parts with one member, a read part calling a write member, a part without annotation, an
  unforwarded interface member, an override across access levels, a context whose profile is
  not registered. Each checks its message.
- **Golden files.** `typehash.txt`, `ctrtf.txt` and `profiles.txt` are unchanged. In
  `layouts.txt` only the names of the node types changed, from
  `bt::BranchNode<CtrTF<CowProfileT<void>, BT, Map<...> >::BranchNodeTypes>` to
  `bt::BranchNode<bt::NodeTypes<CowProfileT<void>, Map<...> > >` (the node types' argument is
  a new struct; sizes and offsets are equal). `describe.txt` is new. MBT's outputs are unchanged.
- **Step 4.** Steps 3 and 4 ran at the same time; step 3 was rebased onto step 4. Until then
  the libclang MBT parsed the factory headers, so the reflection code was guarded by
  `MEMORIA_PROFILES_REFLECTION`; the last code commit removes the guards. The factory headers
  kept their names, so the registry's container kinds (`generator/registry.hpp`) and the
  `MMA_INSTANTIATE_CTR_BTSS`/`_BTFL` calls of the generated files did not change.
- **Left.** The navigation helpers over the type-level trees stay: `list_tree`, `Linearize`,
  `LeafToBranchIndexTranslator`, `BuildBranchPath`, `BranchStructAccessorTool`,
  `StreamsStartSubset` in `bt_tools_size_list_builder.hpp`. Nodes, sparse objects and
  shuttles compute substream paths with them; they now run over the layout's views, and
  replacing them by lookups in the layout table (`LeafRow` has the branch struct and offset of
  every substream) is the next piece of work. Index ranges are not in the spec (no container
  used them). The parts keep the old helper wrappers (`MEMORIA_V1_FN_WRAPPER` and the others,
  over `MyType`) and their names (`ctr_*`).
- **Deviations from the design.** Parts take a fixed container type, not a deduced one (above).
  The interface is implemented by adaptor classes, which the design did not foresee. The spec
  names no prototype or `base`: it follows from the data streams. The checks run where the container is complete, not at the
  boundary of the assembly. Intended overrides need the overriding part to derive from the
  overridden one, besides the annotation; overrides across access levels are rejected, and the
  cases of that kind were resolved by moving or renaming members.
- **ctest:** after the rebase onto step 4, 424 of 424 on `dev` and on `asan`, exit code 0:
  the 398 of step 4, the 14 of `tests/factory` (`factory.layout.check`, `factory.errors.none`
  and `.1` to `.12`) and 12 unit test cases of `factory_layout_test.cpp` and
  `factory_parts_test.cpp`. UBSan's vptr check reports nothing. Before the rebase the same
  tree passed 407 of 407 on both.


### Step 5: done

Branch `meta/step5-cleanup`, 2026-11-28.

- **compat.hpp is gone.** `ProfileTraits` and `ApiProfileTraits` had no users in the product;
  the two profile spikes compared their own descriptions with them and now compare with the
  short names of `profiles/common/common.hpp` (`ProfileBlockID<P>` and the others), which read
  the product's descriptions. The trait test of `profile_slots_test.cpp` already used the short
  names.
- **The clang preset is gone.** Removed: the `clang-dev` configure, build and test presets, its
  README row, the clang warning flag of the top-level CMake, the fallback of the meta spikes for
  a compiler without reflection, and the golden file list without `layouts.txt` and
  `describe.txt`. Inside the product build the compiler is always GCC 16 with `-freflection`
  (MBT requires it), so those branches could not run. What stays: `MEMORIA_REFLECTION` and an
  empty `MEMORIA_GCC_ROOT` (the compilers given on the command line), for `BUILD_CORE_ONLY`
  and for a system GCC 16; the `__clang__` branches of Core's headers (`config.hpp`,
  `asan.hpp`) and of `golden_dump_main.cpp`, which are C++ and cost nothing; clang in the
  Docker package list. Writ/C++ is built by clang in Logos and linked as a library
  (`cmake/LogosWrit.cmake` only finds the package); nothing in Memoria compiles it.
- **Substream paths are lookups in the layout table.** A path is the type `IntList<>` (every
  substream of the node), `IntList<stream>` or `IntList<stream, substream>`; in a leaf the
  substream is a leaf struct (`LeafRow::substream`), in a branch a branch struct numbered in
  its stream (`GroupRow::group`). The plain functions are in `factory/layout_plain.hpp`
  ("Paths"): `path_error()`, `path_range()` (the flat indexes a path covers), `leaf_of()`,
  `leaf_path()`, `branch_path()`, `branch_path_of_leaf()`, `stream_first_leaf()` and the other
  per-stream counts. They are templates over the table, so the same call runs on the
  `LayoutPlain` that `layout()` returns at run time and on the static `LayoutTable` the
  compiler built. `factory/paths.hpp` turns them into what nodes and shuttles use,
  `Paths<Layout>`: `leaf_range<Path>`, `branch_range<Path>`, `leaf_index<Path>`,
  `leaf<Path>` (the `LeafRow`), `leaf_offset<Path>`, `LeafPath<N>`, `BranchPath<N>`,
  `BranchPathOfLeaf<Path>`, the stream starts and ranges as `IntList`s. A path that names
  nothing is a `std::meta::exception` with the message of `path_error()` (`leaf path
  IntList<0, 5>: stream 0 has 3 leaf structs, no substream 5`). The lookup knows nothing of
  the prototypes: BTSS is the table with one stream. The layout gives two more views, the
  flat lists of leaf structs and branch structs (`LeafStructList`, `BranchStructList`), which
  the node dispatchers, the extension data and the golden dump read instead of
  `Linearize`. Removed: `bt_tools_size_list_builder.hpp` (`LeafToBranchIndexTranslator`,
  `BuildBranchPath`, `BranchStructAccessorTool`, `StreamsStartSubset` and the offset builders
  under them), `BuildTopLevelLeafSubsets`, `core/types/list/` (`list_tree.hpp`,
  `linearize.hpp`), the index range types (`SumRange`, `MaxRange`, `SumVector` and the
  others; `EmptyVector`, the entry of `IteratorBranchNodeEntry`, stays) and the stream list
  parsers of the batch input. One meaning changed where no container depended on it: the
  second element of a leaf path was a group, now it is a substream; every container has one
  leaf struct per group, so the two are the same. Node layouts and every golden file are
  unchanged.
- **Unused code of the prototypes is gone**, found by evidence, not by reading: a scan of the
  DWARF of every object file of the dev build (`llvm-dwarfdump`; a member declared in an
  instantiated class that has no definition and no inlined copy in any object is not used,
  overloads told apart by their line), then removal, and the build as the check: a
  non-virtual member that anything calls does not compile without it. The scan ran twice,
  the second time on the build without the first round. It missed two entry getters of
  `map_tools.hpp` and `set_tools.hpp`, which the build then showed as used; they stay.
  Removed:
  the never-true `!is_simple_ride()` paths of `ctr_descend`, `ctr_ride_fw` and `ctr_ride_bw`
  (`simple_ride_` was never set to false), with `RideNodeChain::processChain`, the `PREFIXES`
  dispatch, the shuttles' leaf hook for walk commands, `inc_branch_node` and `init_search`;
  `FindForwardShuttle` for SUM paths, `FindBackwardShuttle` and their bases
  `FindSumForwardShuttleBase` and `FindSumBackwardShuttleBase`; part members:
  `ctr_touch_bits` and `TouchBitsFn`, `ctr_can_merge_nodes` and `iter_get_bit` (allocation
  map), `make_values_chunk_iter` (Multimap), an `insert` overload of Set, `ctr_clone` and
  `ctr_clone_tree`, `ctr_upsize_node`, `ctr_set_ctr_root_metadata`, `ctr_set_root_metadata`,
  `ctr_copy_all_root_metadata_from_to`, the model name functions, `ctr_get_container_name`,
  `ctr_get_ctr_root_metadata`, `pools`, `ctr_check_it`, `ctr_check_path_td`,
  `ctr_remove_entry2`, one `ctr_update_branch_node` overload, `is_cascade_tree_removal`,
  `ctr_is_empty`, and in `ToolsPart` `ctr_dump_block_sizes`, `ctr_check_node_capacities`,
  `ctr_node_stream_sizes`, `ctr_sums`, `ctr_get_active_streams`, `ctr_is_node_empty`, two
  `ctr_for_all_ids` overloads, `ctr_get_node_children_count`, `ctr_leaf_sums`,
  `ctr_get_packed_struct` and their functors; unused members of the iterator state (dumps,
  `pair`, `model`, `ctr_ptr`, `assign`), of `CtrCore` (`make_shared_ptr`, `isNew`,
  `allocator_holder`, `pair`, `is_updatable`), of the nodes and their sparse objects (the
  `setup` overloads, `sums`, `sum`, `checkCapacities`, dumps, `is_empty`, `is_stream_empty`,
  `active_streams`, `client_area`, root metadata accessors and their functors), of the
  dispatchers (`set_ctr`), of `TreePath` (`root`), of the batch input providers and of the
  BTFL structure chunk (its navigation, reading and dump members); the iterator prefix caches
  of BT and BTFL, the entry adaptors and `PkdStructSelector` of `bt_tools.hpp`, and
  `btfl_tools.hpp`, which had nothing else; the profile hook `ProfileSpecificBlockTools`, empty
  for every profile; about 180 lines of commented-out code. In all, the prototypes and
  containers lost about 2,900 lines. What is used behaves as before; the golden files are
  equal.
- **The node function macros are gone.** `MEMORIA_V1_DECLARE_NODE_FN` (31 uses), its `_RTN`
  form, `MEMORIA_V1_CONST_FN_WRAPPER` and `MEMORIA_V1_CONST_STATIC_FN_WRAPPER_RTN` are written
  out as the structs they expanded to; the other wrapper macros had no uses left after the
  removals, and `bt_macros.hpp` is deleted.
- **What stays, and why.** The pure virtual functions of the batch input providers and the
  iterator state parts (`findCapacity`, `iter_reset_caches`, `iter_leafrank`,
  `iter_finish_update`, `ILeafProvider`) are interfaces with overrides; whether every override
  is called is a question for the rides of step 6, which replace the iterator state. Virtual
  functions in general: the scan sees every override of an instantiated class as used, so
  unused overrides are not found this way. The `ctr_*` names of part members and the
  `MyType` aliases stay: renaming is not mechanical and step 6 rewrites the walks. The
  `Type` members of the stream type factories (`MapKeyStructTF<K>::Type`, kept in step 1):
  the specs name them, and they are input to the layout, not part of the old chain.
  `WalkCmd` keeps its values in Core. Core's packed structures were not scanned for this
  step. The store partial specializations on `CowProfileT<>` and `CowLiteProfileT<>` (step 2)
  pick store implementations, the stores' choice. The split into BT, BTSS and BTFL
  prototypes stays for step 6; nothing added here depends on it.
- **Tests.** `factory_layout_test.cpp` has three new cases: the path lookups on the run-time
  rows and on the compiler's table for Multimap and Map, with the `Paths<Layout>` types
  checked by `STATIC_CHECK`; paths in a group of several leaf structs, where a leaf substream
  and its branch struct differ; the messages of `path_error()`. `factory.errors.13` compiles a
  path outside the table and expects its message.
- **ctest:** after the rebase onto `dev`, 428 of 428 on `dev` (126 s) and on `asan` (404 s,
  the eight malloc cases that need the malloc replacement skipped, as before), exit code 0:
  the 424 of step 3 and four new ones (`factory.errors.13` and three unit test cases). The
  asan tree was configured from scratch. Every golden file is unchanged.

## Open questions

- Whether container instance descriptions should later come from data documents (as in Logos)
  rather than C++ values; C++ values with reflection give the same queries for now.
