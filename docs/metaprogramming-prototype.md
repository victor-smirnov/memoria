# Metaprogramming prototype: GCC 16 reflection against Clang with a generator

A time-boxed spike on branch `spike/meta-gcc` to choose how Memoria's profiles
and container factories are described next. Two candidates were built and
compared on the same tasks:

- reflection: g++-16 (Ubuntu snapshot 16-20260322, `-std=c++26 -freflection`),
  P2996 static reflection, annotations, `template for`, constexpr exceptions;
- hybrid: clang-22 (and clang-21, the current compiler) without reflection; a
  generator would turn a Writ document into a constexpr table and a closed
  type list, and consteval code looks paths up in the table. The generator
  output was written by hand.

Build speed was not a goal. The criteria were order in the code, quality of
error messages, and how close each gets to Logos's Writ-documents-as-constants.

Code: `spikes/meta/` (reflection: `reflection/`, hybrid: `hybrid/`). The hybrid
spike builds in every preset; the reflection spikes build only under GCC 16
(the `gcc-dev` preset). Each spike checks its claims with `static_assert`, so
compiling it is the test; the error demos are ctest tests that compile a file
with `-DSPIKE_ERROR=N` and match the expected sentence in the diagnostic.

## Part A: building Memoria with GCC 16

New preset `gcc-dev`: like `dev` (-O2 -g, asserts on), `g++-16`/`gcc-16`,
`-std=c++26` (`MEMORIA_CXX_STANDARD` is now a cache variable, default 23),
`LogosWrit_DIR=<logos-build>`. MBT is a host tool
built at configure time; new cache variables `MBT_C_COMPILER` and
`MBT_CXX_COMPILER` (default: the product compiler) let the preset keep it on
clang-21. The `dev` preset is unchanged.

| | Count |
|---|---|
| Object files in the build | 380 |
| TUs that compiled on the first try | 371 |
| TUs that failed with ordinary errors | 9 |
| TUs that crashed the compiler (ICE) | 0 |
| Distinct causes of the 9 failures | 3 |
| Distinct warning sites (default warnings, no `-Wall`) | 15, in 5 groups |
| Link errors against Writ/C++ built by clang-21 | 0 |
| ctest, first run | 324/326 (2 failures, both real bugs, both fixed) |
| ctest after the fixes | 326/326 (336/336 with the new spike tests) |

No internal compiler error occurred in the product build or in any of the
reflection spikes. The snapshot did reject valid reflection code in three
ways (section "Snapshot bugs"), with ordinary diagnostics, not crashes.

MBT also builds with g++-16 against libclang 21 (checked in a scratch tree:
0 errors, and `mbt --dry-run` prints byte-identical output to the clang-built
MBT). It does not need to stay on clang; the preset keeps it there only to
match `dev`.

### The failures and their fixes (all portable, clang `dev` stays green)

1. 5 TUs in `runtimes/reactor` (`application.cpp`, `process.cpp`,
   `reactor.cpp`, `posix/posix_application.cpp`, `posix/posix_process.cpp`):

   ```
   /usr/include/boost/program_options/detail/value_semantic.hpp:98:9: error: exception handling disabled, use ‘-fexceptions’ to enable
      98 |         catch(const bad_lexical_cast&) {
   ```

   These TUs are `-fno-exceptions`, and `application.hpp` instantiates
   `boost::program_options::value<T>()` in inline functions. Clang accepts
   `try`/`catch` in system headers under `-fno-exceptions` (it treats them as
   no-ops); GCC does not. Fix: `Application`'s parsing constructors,
   `CommandLine`'s constructor and `default_options` became templates, so the
   parser is instantiated only in callers, which are built with exceptions.
   The header comment already said that was the intent.

2. 3 TUs, `SetVarchar_{CowProfile,CowLiteProfile,NoCowProfile}_.cpp`:

   ```
   containers-api/include/memoria/api/common/ctr_batch_input.hpp:338:20: error: call of overloaded ‘U8StringView(const memoria::Own<memoria::U8StringOView, memoria::OwningKind::HOLDING>&)’ is ambiguous
     338 |             append(ViewT(vv));
       • candidate 1: ‘constexpr memoria::U8StringView::U8StringView(std::string_view)’
       • candidate 2: ‘constexpr memoria::U8StringView::U8StringView(const memoria::U8StringView&)’
   ```

   `U8StringView` derives from `std::string_view` and has a constructor from
   it; the argument derives from both. Clang prefers the copy constructor,
   GCC calls it ambiguous (the ranking rule in [over.ics.rank] covers
   reference-to-reference and value-to-value conversions, not this mix).
   Fix: when the element derives from `ViewT`, pass `static_cast<const ViewT&>(vv)`.

3. `tests/runner/main.cpp`: `U8String("Task ") + std::to_string(num)`,
   ambiguous `operator+`. Fix: `U8String("Task " + std::to_string(num))`.

### Warnings

| Warning | Sites | Status |
|---|---|---|
| `std::is_trivial` deprecated in C++26 | 2 (`branch_node.hpp:103`, `bzero_struct.hpp:28`) | fixed: `is_trivially_default_constructible_v && is_trivially_copyable_v` |
| `-Wnon-template-friend` | 4 (`stores/include/memoria/store/lmdb/lmdb_store.hpp:72-75`) | left: friend declarations of non-template functions inside a class template; harmless here, needs a decision about those factory functions |
| `-Wunused-result` on `fiber.join()` | 4 (`tests/hrpc/hrpc_limits_test.cpp` x3, `tests/reactor/tests/reactor/socket_close_test.cpp`) | left: HRPC tests belong to the parallel HRPC/QUIC branch |
| `-Walloc-size-larger-than=` | 5 (`tests/unit/malloc/malloc_test.cpp:383-394`) | left: the test calls malloc with overflowing sizes on purpose |

Every TU also prints `cc1plus: note: unrecognized command-line option
‘-Wno-unknown-warning-option’`, because the top level adds that clang flag
unconditionally. It is a note, not a warning; it could be made clang-only.

### ctest

The first run on the GCC build passed 324 of 326. Both failures are bugs in
Memoria that Clang hides:

- `unit.UnsignedAccumulator subtraction wraps modulo 2^N`: the GCC-only
  carry primitive `BuiltinAddCH` in
  `core/include/memoria/core/integer/gcc/integer_primitives.hpp` dropped the
  overflow of `x + carry_in` (it only kept the overflow of the second add).
  When a limb is all ones and a carry comes in, the carry is lost. The Clang
  build uses `__builtin_addcl` and is correct. Fixed.
- `datascope.http.mcp_http_legacy_session`, check "ping":
  `c.legacy("ping").body == ... + std::to_string(c.next_id - 1) + ...` reads
  `next_id` in one operand of `==` and changes it in the other; the order is
  unspecified, and GCC evaluates the right side first. Fixed in the test.

After the fixes, ctest on the GCC build passes 326/326, and 336/336 with
the 10 tests of `spikes/meta` (4 spike programs, 6 error-message tests).

The clang `dev` build with all the fixes passes 328/328 (the 326 of the
baseline plus the hybrid spike and its error test). In the first of two
runs `hrpc.reactor.quic` ("a consumer that stalls is not taken for a slow
peer") failed once under `-j12`; it passed three times alone and in the
second full run. None of the changes touch HRPC.

### Effort estimate

Porting the product to GCC 16 took three source fixes (two header lines, one
test line), one real bug fix found by the port, one test fix, and the preset.
GCC is not blocked on anything in the tree today. Keeping it green needs a
CI job; nothing else.

## Part B: a profile as a value

### Reflection (g++-16)

`spikes/meta/reflection/profile_meta.hpp` (the query engine, 270 lines) and
`cow_lite_profile_meta.hpp` (the schema and CowLiteProfile).

The schema is a plain struct. Type slots are `std::meta::info`, scalars are
plain members, sub-structures are nested structs, annotations carry a doc
string and an "optional" mark:

```cpp
struct StoreSlots {
    [[=doc("store interface the containers call")]]                 info interface;
    [[=doc("per-block shared state")]]                              info block_shared;
    [[=doc("block pointer template <Target, Store, BlockShared>")]] info block_ptr;
};

struct ProfileSchema {
    [[=doc("the C++ tag type of the profile")]]       info tag;
    ApiSlots   api;
    [[=doc("globally unique part of a block ID")]]    info block_guid;
    [[=doc("block ID as stored in nodes")]]           info block_id;
    [[=doc("the block header type")]]                 info block;
    StoreSlots store;
    [[=doc("copy-on-write store"), =optional_slot]]   info cow_ops;
    bool       cow{};
    uint64_t   type_hash{};
};
```

A profile is a constexpr value. Derived slots are computed with
`substitute`, not restated, so a CoW profile is a function of its tag and its
GUID type:

```cpp
consteval ProfileSchema cow_profile(info tag, info guid, uint64_t hash) {
    ProfileSchema p{};
    p.tag        = tag;
    p.api        = core_api();
    p.block_guid = guid;
    p.block_id   = std::meta::substitute(^^CowBlockID, {guid});
    p.block      = std::meta::substitute(^^AbstractPage, {p.block_id, p.api.snapshot_id});
    p.store.interface    = std::meta::substitute(^^ICowStore, {tag});
    p.store.block_shared = std::meta::substitute(^^PageShared, {p.store.interface, p.block, p.block_id});
    p.store.block_ptr    = ^^CowSharedBlockPtr;        // a template slot
    p.cow        = true;
    p.type_hash  = hash;
    return p;
}

constexpr ProfileSchema CowLite = cow_profile(^^CowLiteProfile, ^^UID64, 348752398579234857ull);
```

Queries by dotted path, resolved with `nonstatic_data_members_of`,
`identifier_of` and a splice of the member (`obj.[:m:]`) inside `template for`:

```cpp
static_assert(std::is_same_v<profile_type<CowLite, "block_id">,        Traits::BlockID>);
static_assert(std::is_same_v<profile_type<CowLite, "store.interface">, Traits::StoreType>);
static_assert(std::is_same_v<profile_block_ptr<CowLite, Traits::Block>, Traits::SharedBlockPtr>);
static_assert(profile_value<CowLite, "cow"> == Traits::IsCoW);
static_assert(profile_complete<CowLite>(), profile_missing_message<CowLite>());

// code that today reads ProfileTraits<Profile>::BlockID
template <typename Profile>
using ProfileBlockIDR = profile_type<profile_of<Profile>, "block_id">;
static_assert(std::is_same_v<ProfileBlockIDR<CowLiteProfile>, ProfileBlockID<CowLiteProfile>>);
```

All twelve slots give the same types and values as today's
`ProfileTraits<CowLiteProfile>`, including the `SharedBlockPtrTF` template
(`substitute(block_ptr, {Target, store.interface, store.block_shared})`).
The program also prints the profile from its members (`describe_profile`):

```
tag = memoria::CowLiteProfile {aka memoria::CowLiteProfileT<>}
api.snapshot_id = memoria::UID256
block_id = memoria::CowBlockID<memoria::UID64>
store.interface = memoria::ICowStore<memoria::CowLiteProfileT<> >
store.block_ptr = template<class PageT, class StoreT, class Shared_> class memoria::CowSharedBlockPtr
cow_ops = <unset>
cow = 1
...
```

The profile is passed as `const auto&` (identity by object). By value it also
works and gives content identity like Logos's `WStaticLit`, but every
diagnostic then prints the whole profile value (one 1500-character line per
template argument), so the spike uses the reference form.

### Hybrid (clang-22, also clang-21 and g++-16 without reflection)

`spikes/meta/hybrid/profile_doc.hpp` (the library half, 160 lines) and
`cow_lite_profile_doc.hpp` (what a generator would emit from the Writ document
quoted in its header comment):

```cpp
struct CowLiteDoc {
    static constexpr std::string_view name = "CowLite";

    using types = type_list<
        /* 0 */ CowLiteProfile,
        /* 1 */ UID256,
        /* 2 */ uint64_t,
        /* 3 */ UID64,
        /* 4 */ CowBlockID<UID64>,
        /* 5 */ AbstractPage<CowBlockID<UID64>, UID256>,
        /* 6 */ ICowStore<CowLiteProfile>,
        /* 7 */ PageShared<ICowStore<CowLiteProfile>, AbstractPage<CowBlockID<UID64>, UID256>, CowBlockID<UID64>>
    >;

    static constexpr Slot slots[] = {
        {"tag",                SlotKind::Type, 0, 0},
        {"api.snapshot_id",    SlotKind::Type, 1, 0},
        ...
        {"store.interface",    SlotKind::Type, 6, 0},
        {"store.block_ptr",    SlotKind::Template, -1, 0},
        {"cow",                SlotKind::Bool, -1, 1},
        {"type_hash",          SlotKind::U64,  -1, 348752398579234857ull},
    };

    // Template slots cannot live in the table; the generator emits an alias.
    template <typename Target>
    using block_ptr = CowSharedBlockPtr<Target, ICowStore<CowLiteProfile>, PageShared<...>>;
};
template <> struct profile_doc<CowLiteProfile> { using type = CowLiteDoc; };
```

The query is a consteval linear search over `slots` and a pack index into
`types`:

```cpp
template <typename Doc, fixed_string Path>
struct type_slot {
    static constexpr int idx = find<Doc>(Path.view());
    static_assert(idx >= 0, not_found<Doc>(Path.view()));   // computed message
    ...
    using type = typename at<..., typename Doc::types>::type;   // T...[I]
};
static_assert(std::is_same_v<profile_type<CowLiteProfile, "block_id">, Traits::BlockID>);
```

The same queries and `is_same` checks pass. Differences in what the author
and the generator have to do:

- types are spelled as strings in the document; the generator expands
  references (`$block_id`) and writes every type in full; a misspelled type
  shows up as an error in the generated header, not in the document;
- derived slots must be computed by the generator (in C++ there is no
  `substitute` on a stored type);
- template slots cannot be table entries and become generated aliases;
- the completeness check cannot iterate the members of anything in C++, so
  the generator emits the list of required paths and a `static_assert` over
  it (the real check belongs in the generator, with document positions).

### Error messages, verbatim

Misspelled path, reflection (g++-16, static_assert form):

```
spikes/meta/reflection/profile_meta.hpp: In instantiation of ‘struct memoria::spike::detail::type_slot<memoria::spike::CowLite, memoria::spike::fixed_string<9>{"blokc_id"}>’:
spikes/meta/reflection/profile_meta.hpp:246:7:   required by substitution of ‘template<const auto& Profile, fixed_string<...auto...> Path> using memoria::spike::profile_type = typename memoria::spike::detail::type_slot::type [with const auto& Profile = memoria::spike::CowLite; fixed_string<...auto...> Path = memoria::spike::fixed_string<9>{"blokc_id"}]’
  246 | using profile_type = typename detail::type_slot<Profile, Path>::type;
      |       ^~~~~~~~~~~~
spikes/meta/reflection/profile_spike.cpp:70:44:   required from here
   70 | using E1 = profile_type<CowLite, "blokc_id">;
      |                                            ^
spikes/meta/reflection/profile_meta.hpp:187:27: error: static assertion failed: profile 'memoria::spike::CowLite', path 'blokc_id': no slot 'blokc_id'; did you mean 'block_id'? (slots: tag, api, block_guid, block_id, block, store, cow_ops, cow, type_hash)
  187 |     static_assert(r.error == nullptr, std::string_view(r.error ? r.error : ""));
      |                   ~~~~~~~~^~~~~~~~~~
  • ‘(((const char*)memoria::spike::detail::type_slot<memoria::spike::CowLite, memoria::spike::fixed_string<9>{"blokc_id"}>::r.memoria::spike::detail::lookup_result::error) == 0)’ evaluates to false
```

Misspelled path, hybrid (clang-22):

```
In file included from spikes/meta/hybrid/profile_hybrid_spike.cpp:19:
In file included from spikes/meta/hybrid/cow_lite_profile_doc.hpp:36:
spikes/meta/hybrid/profile_doc.hpp:121:19: error: static assertion failed due to requirement 'idx >= 0': profile 'CowLite', path 'blokc_id': no such slot; did you mean 'block_id'? (slots: tag, api.snapshot_id, api.ctr_id, api.ctr_size, block_guid, block_id, block, store.interface, store.block_shared, store.block_ptr, cow, type_hash)
  121 |     static_assert(idx >= 0, not_found<Doc>(Path.view()));
      |                   ^~~~~~~~
spikes/meta/hybrid/profile_doc.hpp:142:1: note: in instantiation of template class 'memoria::hybrid::detail::type_slot<memoria::hybrid::CowLiteDoc, fixed_string<9>{"blokc_id"}>' requested here
  142 | using profile_type = typename detail::type_slot<typename profile_doc<Tag>::type, Path>::type;
      | ^
spikes/meta/hybrid/profile_hybrid_spike.cpp:52:12: note: in instantiation of template type alias 'profile_type' requested here
   52 | using E1 = profile_type<CowLiteProfile, "blokc_id">;
      |            ^
spikes/meta/hybrid/profile_doc.hpp:121:23: note: expression evaluates to '-1 >= 0'
  121 |     static_assert(idx >= 0, not_found<Doc>(Path.view()));
      |                   ~~~~^~~~
1 error generated.
```

Nested path (`store.interfac`): reflection says
`no slot 'interfac' in 'store'; did you mean 'interface'? (slots: interface, block_shared, block_ptr)`;
the hybrid says
`path 'store.interfac': no such slot; did you mean 'store.interface'?` and lists all twelve paths.

Misspelled path, reflection, constexpr exception form
(`typename [: profile_slot(CowLite, "blokc_id") :]`, which throws
`std::meta::exception`):

```
spikes/meta/reflection/profile_spike.cpp:74:58: error: uncaught exception of type ‘std::meta::exception’; ‘what()’: ‘profile 'memoria::spike::ProfileSchema', path 'blokc_id': no slot 'blokc_id'; did you mean 'block_id'? (slots: tag, api, block_guid, block_id, block, store, cow_ops, cow, type_hash)’
   74 | using E3 = typename [: profile_slot(CowLite, "blokc_id") :];
      |                                                          ^~
spikes/meta/reflection/profile_spike.cpp:74:12: error: expected type-specifier before ‘typename’
```

The throw form is shorter (no instantiation chain) and points at the user's
line, but it adds a follow-on error. Clang has no constexpr exceptions, so the
hybrid has only the static_assert form.

Incomplete profile, reflection (block_id and store.interface left unset;
the check walks the members, nothing is listed by hand):

```
spikes/meta/reflection/profile_spike.cpp:83:39: error: static assertion failed: profile is incomplete; missing slots: block_id, store.interface
   83 | static_assert(profile_complete<Broken>(), profile_missing_message<Broken>());
```

Incomplete document, hybrid (against the generated list of required paths):

```
spikes/meta/hybrid/profile_hybrid_spike.cpp:64:15: error: static assertion failed due to requirement 'missing<memoria::hybrid::BrokenDoc>(profile_required_slots).size() == 0': profile 'Broken' is incomplete; missing slots: api.snapshot_id, api.ctr_id, api.ctr_size, block_guid, block_id, block, store.interface, store.block_shared, store.block_ptr, type_hash
```

A value slot read as a type (`profile_type<..., "cow">`): both print
`profile 'CowLite', path 'cow': the slot holds a value, not a type; use profile_value`.

For a profile, the two give messages of the same quality. The message is
computed by the library in both cases; neither compiler adds anything.

## Part C: the Map factory with reflection (g++-16)

`spikes/meta/reflection/ctr_layout.hpp` (spec, validation, layout,
materialization, 380 lines) and `map_layout_spike.cpp`.

### Spec

What a container author writes, as a value. Today's

```cpp
using StreamDescriptors = TL<bt::StreamTF<
    TL< TL<StreamSize>, TL<LeafKeyStruct>, TL<LeafValueStruct> >,
    map::MapBranchStructTF>>;
```

becomes

```cpp
consteval ContainerSpec map_spec(info key, info value) {
    SpecBuilder b{"Map<" + ... + ">", ^^uint64_t};
    b.stream(^^map::MapBranchStructTF)
        .group({^^StreamSize})
        .group({detail::nested_type(std::meta::substitute(^^map::MapKeyStructTF, {key}))})
        .group({detail::nested_type(std::meta::substitute(^^map::MapValueStructTF, {value}))});
    return b.build();
}
constexpr ContainerSpec MapSpec = map_spec(^^BigInt, ^^Varchar);
```

`ContainerSpec` holds two flat tables (`SubstreamSpec{stream, group, leaf}`
and `StreamSpec{stream, branch_tf}`) in static storage.

### Layout

`layout_of(spec)` is a consteval function. It computes one row per group
(that is, per branch struct), which is what `BuildKeyMetadataList`,
`BranchStructListBuilder` and `BTStreamDescritorsBuilder` compute today by
recursion over nested type lists:

```cpp
struct BranchRow {
    int stream;
    int group;
    PkdSearchType search;
    info key_type;          // IdxSearchType::KeyType
    int indexes;            // IdxSearchType::Indexes
    info branch_struct;     // BranchStructTF<IdxSearchType<...>>::Type
};
```

The packed structs' own traits (`PkdKeySearchType`, `PkdSearchKeyDataType`,
`PkdStructIndexes`, `AccumType`) are reused through `substitute` and
`extract`; only the list machinery is replaced. The program prints the
layout:

```
Map<memoria::BigInt, memoria::Varchar>
  stream 0 group 0: leaf { memoria::StreamSize {aka memoria::PackedSizedStruct<long int, 1, memoria::PkdSearchType::SUM>} } -> SUM key uint64_t {aka long unsigned int} x1 -> branch memoria::PackedDataTypeBuffer<memoria::PackedDataTypeBufferTypes<long unsigned int, true, 1, memoria::DTOrdering::SUM> >
  stream 0 group 1: leaf { memoria::PackedDataTypeBuffer<memoria::PackedDataTypeBufferTypes<memoria::BigInt, true, 1, memoria::DTOrdering::MAX> > } -> MAX key memoria::BigInt x1 -> branch memoria::PackedDataTypeBuffer<memoria::PackedDataTypeBufferTypes<memoria::BigInt, true, 1, memoria::DTOrdering::MAX> >
  stream 0 group 2: leaf { memoria::PackedDataTypeBuffer<memoria::PackedDataTypeBufferTypes<memoria::Varchar, false, 1, memoria::DTOrdering::UNORDERED> > } -> MAX key memoria::Varchar x0 -> branch memoria::PackedEmptyStruct<memoria::Varchar, memoria::PkdSearchType::MAX>
```

### The six CtrTF types: all six match

```cpp
using TF = CtrTF<CowProfile, Map<BigInt, Varchar>, Map<BigInt, Varchar>>;

using BranchStreamsStructList = [: branch_streams_struct_list(MapLayout) :];
using LeafStreamsStructList   = [: leaf_streams_struct_list(MapSpec) :];
using IteratorBranchNodeEntry = [: iterator_branch_node_entry(MapLayout) :];
using LeafRangeOffsetList     = [: leaf_range_offset_list(MapLayout) :];
using LeafRangeList           = [: leaf_range_list(MapLayout) :];
using BranchNodeEntry         = [: branch_node_entry(MapLayout) :];

static_assert(std::is_same_v<BranchStreamsStructList, TF::BranchStreamsStructList>);
static_assert(std::is_same_v<LeafStreamsStructList,   TF::LeafStreamsStructList>);
static_assert(std::is_same_v<IteratorBranchNodeEntry, TF::IteratorBranchNodeEntry>);
static_assert(std::is_same_v<LeafRangeOffsetList,     TF::LeafRangeOffsetList>);
static_assert(std::is_same_v<LeafRangeList,           TF::LeafRangeList>);
static_assert(std::is_same_v<BranchNodeEntry,         TF::BranchNodeEntry_>);
```

All six pass for `Map<BigInt, Varchar>`; three of them were also checked for
`Map<UBigInt, BigInt>` from the same `map_spec` function. Each
materializer is a loop over the layout rows that builds a vector of `info`
and calls `substitute(^^TypeList, ...)` or `substitute(^^std::tuple, ...)`.

Limit: index ranges (the third `StreamTF` argument) are not modeled.
`validate()` rejects a spec that would need them. Map, Set, Vector and
Multimap use none; with ranges, `LeafRangeOffsetList` and the accumulator
vectors would need the range-gluing logic of `bt_tools_index_range.hpp` as
another consteval pass over the same rows.

`define_aggregate` was tried where it adds something: the branch entry as a
struct with named members instead of a tuple
(`consteval { define_branch_entry(^^MapBranchEntry, MapLayout); }` gives
`MapBranchEntry::s0_g0`, `s0_g1`, `s0_g2`, each `is_same` to the
corresponding tuple element). It works; nothing in Memoria consumes it yet.

### Validation errors, verbatim

`validate(spec)` restates the checks CtrTF does with `static_assert` inside
the builders, plus one it does not do (a leaf type that is not a packed
struct). The stream without StreamSize (its first struct is MAX):

```
spikes/meta/reflection/map_layout_spike.cpp:89:29: error: static assertion failed: Map<BigInt, Varchar> without StreamSize: stream 0, group 0: the first packed struct of a stream must have SUM search type, memoria::PackedDataTypeBuffer<memoria::PackedDataTypeBufferTypes<memoria::BigInt, true, 1, memoria::DTOrdering::MAX> > has MAX; prepend StreamSize (PackedSizedStruct)
```

Three lines of output in total. The same mistake through today's CtrTF
(a scratch file, not committed: a `BTTypes` whose
`StreamDescriptors` lacks `StreamSize`):

- clang-21: 17 errors, 1813 lines, 188 KB. The first error is the existing
  `static_assert` ("First packed struct in each stream must has
  PkdSearchType::SUM search type. Consider prepending PackedSizedStruct"),
  with a four-level instantiation chain; it is followed by 16 cascade
  errors (`no type named 'Type' in BTStreamDescritorsBuilder<...>`,
  `implicit instantiation of undefined template PackedStructTraits<int>`,
  `type 'int' cannot be used prior to '::'`, ...), one of which (a missing
  `TypeHash<BadMap>`) is an artifact of the probe.
- g++-16: 1 error, 26 lines; GCC stops after the failed static_assert.

A group mixing SUM and MAX, throwing form (`layout_of` throws
`std::meta::exception`):

```
spikes/meta/reflection/map_layout_spike.cpp:99:43: error: uncaught exception of type ‘std::meta::exception’; ‘what()’: ‘Map<BigInt, Varchar> with a mixed group: stream 0, group 0: packed structs of one group must have the same search type: memoria::StreamSize {aka memoria::PackedSizedStruct<long int, 1, memoria::PkdSearchType::SUM>} and memoria::PackedDataTypeBuffer<memoria::PackedDataTypeBufferTypes<memoria::BigInt, true, 1, memoria::DTOrdering::MAX> >’
```

A plain `int64_t` given as a leaf struct:

```
spikes/meta/reflection/map_layout_spike.cpp:107:29: error: static assertion failed: Map<BigInt, int64_t>: stream 0, group 1: int64_t {aka long int} is not a packed struct (no PackedStructTraits)
```

Today this case has no check; it ends in `implicit instantiation of
undefined template PackedStructTraits<...>` deep in a builder.

No hybrid counterpart was written for Part C. Without reflection, the
derived types (a branch struct is `BranchStructTF<IdxSearchType<...>>::Type`
of a leaf struct's traits) can only be computed by template instantiation,
so the hybrid would keep type-level code here, or the generator would have to
know the packed structs' traits (it could ask clang, as MBT already does
through `infer()`).

### Part selection and deducing this (`parts_spike.cpp`, toy parts)

Parts are plain classes in one namespace, annotated with
`part_info{access, cow_only, nocow_only}`. A part calls its siblings
through deducing `this`, so there is no `CtrPart<Name, Base, Types>` chain,
no `using typename Base::X`, no `self()`, no `M_TYPE`/`M_PARAMS`:

```cpp
struct [[=part_info{Access::RW, false, false}]] InsertPart {
    void insert(this auto& self, int k) {
        if (!self.contains(k)) {
            self.before_update();
            self.keys.insert(self.lower_bound(k), k);
        }
    }
};

struct [[=part_info{Access::RW, true, false}]] CowOpsPart {
    void before_update(this auto& self) { self.version++; }
};
```

The set is computed by consteval code over `members_of(^^parts)` and the
annotations; the container is an aggregate with the parts as bases:

```cpp
template <typename... Parts>
struct Compose: CtrState, Parts... {};

template <Access A, bool Cow>
struct CtrSpec {
    static constexpr auto parts = std::define_static_array(select_parts(A, Cow));
    static constexpr const char* dup = duplicate_members(std::vector<std::meta::info>(parts.begin(), parts.end()));
    static_assert(dup == nullptr, std::string_view(dup ? dup : ""));
    using type = [: std::meta::substitute(^^Compose, std::vector<std::meta::info>(parts.begin(), parts.end())) :];
};
```

Output:

```
RW CoW parts:   FindPart, ChecksPart, InsertPart, CowOpsPart
RW NoCoW parts: FindPart, ChecksPart, InsertPart, NoCowOpsPart
RO parts:       FindPart, ChecksPart
```

The profile chooses the CoW part by data (the annotation), not by
`IfThenElse<IsCoW, ...>` inside the generic part list. Two parts defining
the same member (`-DSPIKE_ERROR=1` adds `FastFindPart::contains`):

```
spikes/meta/reflection/parts_spike.cpp:150:23: error: static assertion failed: member 'contains' is defined by two parts: FindPart and FastFindPart
```

With flat bases instead of a linear chain, a duplicate is an ambiguity
error at each use anyway (today a later part silently hides an earlier
one), so the reflection check mainly turns several "request for member
'contains' is ambiguous" errors at call sites into one line at the
container. The read-only container has no `insert` because RW parts are not
in its set. A read-only part called on the RW container deduces `Self` as
the RW type and could reach write members; keeping the split strict would
need a constraint on `Self` or a read-only view object. That was not
explored.

## Snapshot bugs and limits (g++-16 16-20260322)

No ICE. Three rejections of valid code, each reduced to a few lines
(quoted below), each with a workaround used in the
spike. They were not checked against GCC Bugzilla or the released GCC 16.

1. An `inline` variable of consteval-only type, used in constant evaluation,
   is rejected at the end of the TU:

   ```cpp
   struct P { std::meta::info t; };
   inline constexpr P prof{^^int};
   template <const auto& X> using T = [: X.t :];
   static_assert(std::is_same_v<T<prof>, int>);
   // error: odr-used inline variable ‘prof’ is not defined
   ```

   Also for `inline constexpr auto uctx = std::meta::access_context::unchecked();`.
   It happens with `-c`, not with `-fsyntax-only`, and at any `-O`.
   Workaround: no `inline` (internal linkage, one copy per TU).

2. `define_static_array` of a class type fails when an element's value
   already appeared in an earlier `define_static_array` of that type; the
   element is printed as value-initialized:

   ```cpp
   struct Row2 { int a; int b; };
   consteval std::span<const Row2> make2(int x, int y) {
       std::vector<Row2> v{{x, 7}, {1, y}};
       return std::define_static_array(v);
   }
   constexpr auto C = make2(0, 1);
   constexpr auto D = make2(9, 1);
   // error: ‘const Row2 [2]{Row2{9, 7}, Row2()}’ is not a constant expression
   ```

   Arrays of scalars and of `info` are not affected. Workaround in
   `ctr_layout.hpp`: `Table<Row>` keeps a table column by column (one
   `define_static_array` per member, found with reflection) and rebuilds
   rows on access.

3. Extracting an annotation whose type has a `const char*` member breaks a
   later `define_static_array` in the same evaluation:

   ```cpp
   struct Ann { const char* name; int x; };
   namespace ns { struct [[=Ann{"a", 1}]] A {}; struct [[=Ann{"b", 2}]] B {}; }
   // select the annotated classes with extract<Ann>(annotation), then
   constexpr auto x = std::define_static_array(sel());
   // error: uncaught exception of type ‘std::meta::exception’; ‘what()’: ‘reflect_constant failed’
   ```

   Workaround: `part_info` has no string member; the part's name is its
   class name.

Other limits met:

- `^^` cannot be applied to a template parameter (`^^Profile` where
  `Profile` is `const auto&`): `‘^^’ cannot be applied to a non-type
  template parameter`. `reflect_object(Profile)` gives the object and its
  name.
- `std::to_string` is not constexpr; the spike has its own.
- A splice in a template argument needs `typename [: ... :]`.
- The null reflection prints as `^^<unresolved overloaded function type>`
  in diagnostics.

Present in the snapshot: P2996 (`__cpp_impl_reflection` and
`__cpp_lib_reflection` 202506), `template for` (`__cpp_expansion_statements`
202506), constexpr exceptions (202411), `std::define_static_array` and
`define_static_string` (`__cpp_lib_define_static` 202506), annotations
(P3394; `__cpp_annotations` is not defined but `[[=x]]` and
`annotations_of` work), `std::meta::exception` (P3560), `parameters_of`
(P3096), splicing a base class subobject (P3293), consteval blocks for
`define_aggregate`. Not found: P3795's `current_function`/`current_class`.

## Recommendation

Keep Clang as the main compiler, and build the new profile and container
descriptions in the hybrid shape now: descriptors as data, consteval
lookup by path, flat layout tables, computed static_assert messages. Keep
the `gcc-dev` preset building and tested, and continue the reflection
version of Part C and the parts selection on it. Switch the descriptors'
implementation to reflection when Clang (or clangd and libclang) can parse
P2996.

Reasons:

1. Tooling parses Memoria with libclang. MBT reads the headers through
   libclang 21 (`codegen_memoria.hpp` includes most of the tree), and clangd
   does the same for the editor. A header that uses `^^` or `[: :]` is a
   parse error for both. Reflection in profile or container headers would
   break MBT and the IDE for those headers until Clang has P2996. Clang 22
   does not have it.
2. For profiles, the hybrid gives messages of the same quality (Part B:
   same sentence, same "did you mean", one error). The gain from reflection
   there is less work in the generator (derived slots via `substitute`,
   member iteration for completeness, template slots as values), not better
   diagnostics.
3. Reflection's large gain is in Part C: deriving types from data. All six
   CtrTF types came out of about 380 lines of consteval loops over flat
   rows, with one-line validation messages (against a 17-error, 188 KB clang
   cascade today). The hybrid has no equivalent for that step; it keeps
   type-level code or moves the knowledge of packed-struct traits into the
   generator.
4. The snapshot is usable but not clean: three rejections of valid code in
   about 1100 lines of reflection code, all with workarounds, no ICE. The
   released GCC 16 may have fixed them; that was not checked.
5. GCC itself is cheap to support (Part A: three small source fixes) and
   already paid for itself: it found a wrong carry in the GCC integer
   primitives and an order-of-evaluation bug in a test.

If the owner prefers to move to GCC now anyway, the blocker is reason 1,
not the compiler: MBT would need to stop parsing reflection headers (for
example, parse a reflection-free subset), and editing reflection code would
happen without clangd.
