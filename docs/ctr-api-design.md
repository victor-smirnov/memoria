# Memoria container API: design

Status: draft for review, 2026-12-01.

The containers' API today is a sketch: it shows that the idea works, not a finished design.
This document defines the finished one. Boost.Hana sets the bar: every concept has a minimal
complete definition, laws, and operations derived from the minimum; every model implements
the minimum and nothing else; a generic test suite checks the laws on every model.

Decisions already made are inputs:

- the error model (`docs/error-model.md`): recoverable failures are `Expected<T>`, programming
  errors terminate, exceptions leave the product;
- Writ semantics are canonical for datatypes (`core/datatypes/catalog.hpp`): equality, order and
  hash of a datatype's values are Writ's; keys are only of `ORDERED` datatypes;
- the virtual interface (`ICtrApi`) is the firewall between the containers' code (big,
  instantiated in libraries) and the client's code; nothing above it is virtual.


## 1. What is wrong today

Measured on the code (2026-12-01), beyond "containers should take commands":

| Area | Defect |
|---|---|
| Ownership | A view, a view that holds memory, and an owned value are not distinct types. `Map::remove_and_return()` returned a view into the leaf it changed (fixed: `DTValue`). |
| Spans | `OSpan` is not a `std::ranges` model (boost `iterator_facade`, proxy by value): not `contiguous_range` even for fixed-size data; no `enable_view`/`enable_borrowed_range`. |
| Comparison | `<=>` only on `WritKey`; no `std::hash`; `std::formatter` for two view types. |
| Entries | No tuple protocol: no `auto [k, v]`, no `zip(keys, values)`. |
| Input | No concept of "a value of datatype `DT`"; sugar cannot take `std::string`, `const char*`, integers of other widths. |
| Chunks | Immutable chunk: one allocation per `next()`; three invalid states (`nullptr`, before start, after end); `keys()` is the whole leaf, the offset is the caller's problem; `size_t` and `CtrSizeT` mixed. |
| Contracts | `last_entry()` of an empty container threw in Collection, returned "after end" in Map (fixed: the latter, everywhere); `Set::contains()` not const; positional `insert` in a `Set` (removed: nothing implemented it). |
| Order | Batches of Map/Multimap could break key order (fixed: L0 refuses them, section 5); Multimap has `remove_keys()` by position because of it. |
| Dead code | `for_each_remaining()` never compiled; `read_to()` of every chunk returned null (removed). |
| Read-only | A container of a read-only snapshot is another class (`SharedCtr`) of the same interface; its mutations throw at run time (fixed: it is const, section 9). |
| Errors | The API throws generic errors without codes; inside, everything is `Expected`. |


## 2. Layers

```
L5  composition      split, concat, merge, clone, build from containers
L4  batch sources    values, STL containers, ranges, generators, other containers -> batches
L3  generic API      concepts, cursors, ranges, point/linear reads, search, scan, fold
L2  profile bindings C++ types <-> datatypes, policies (batch size, value types)      (consteval)
L1  value model      View<DT>, Ref<DT>, Value<DT>, Span<DT>, Entry<...>
L0  firewall         ICtrApi<Name, Profile>, chunk interfaces: virtual, minimal
```

L0 is the only virtual layer, and it is *minimal*: each container exposes the smallest set of
virtual operations from which L3 derives the rest. A virtual function that L3 can derive
(`first_entry()`, `last_entry()`, `for_each()`, `contains()`, `upsert(key, span)`) leaves L0.
L1–L5 are header-only templates, constrained by concepts, `constexpr` where possible.


## 3. L1: the value model

Implemented in `core/datatypes/dt_values.hpp` and `core/datatypes/dt_span.hpp`; the laws are
checked by `tests/unit/dt_laws_test.cpp` on every datatype (integers, reals, booleans, UUID,
UID256, Varchar, WritKey, WritDoc).

For every datatype `DT` there are three kinds of values, as `std::string_view` / `std::string`:

| Type | Owns | Lives | Fixed-size DT | Varchar | WritKey, WritDoc |
|---|---|---|---|---|---|
| `DTViewT<DT>` | nothing | while its source does | `T` | `U8StringView` | `WritKeyView`, `WritDocView` |
| `DTRef<DT>` | a counted reference to its block (`LWMemHolder`), which it borrows (`MEMORIA_PKD_CHECKS`) | while it lives | `T` | `HeldView<Varchar>` | `HeldView<DT>` |
| `DTValue<DT>` | its data | as any value | `T` | `std::string` (`DataTypeTraits::ValueType`) | `DTOwned<DT>` |

`HeldView<DT>` derives from the view: a ref *is* a view whose memory it keeps alive, and taking
its view (`dt_view<DT>(ref)`, or a conversion) borrows it, as a `std::string_view` of a
`std::string` does. A ref converts to the value implicitly (a copy).

`DTSpan<DT>`: views in memory a holder keeps alive. A `std::ranges::view`, `random_access_range`,
`sized_range`, not borrowed; of a fixed-size `DT` a `contiguous_range` of `T` (its iterator is a
pointer into the leaf); of a variable-size `DT` its reference is `DTRef<DT>` and its value type
`DTValue<DT>`, so `span | ranges::to<std::vector>()` is a vector of owned values.

The `FxdSizeView`/`NumberView` wrappers, `OSpan`, `U8StringOView`, `WritKeyOView`,
`WritDocOView` and the dead members of the traits (`View2Type`, `OSpanT`, `SharedPtrT`, ...) are
gone.

### Laws

For values `v`, `w` of `DTValue<DT>`, `x` of any kind:

1. `DTValue<DT>` is `std::regular`; with ordered views it is `std::totally_ordered`
   (`UUID`, `UID64`, `UID256` have `<=>`).
2. Round trip: `DTValue<DT>(dt_view<DT>(v)) == v`; `dt_view<DT>(dt_value<DT>(x)) == x`.
3. `==` and `<=>` between any two kinds agree with their views', which agree with Writ.
4. Hash: `DTHash<DT>{}(x)` is one for every kind of equal values, and is `std::hash` of the view
   and of the value (`std::hash<std::string>` of a `std::string`; Writ's hash of a `WritKey`, so
   `-0.0` and `+0.0`, one key of two images, hash alike). `DTHash`, `DTEqual`, `DTLess` are
   transparent: `unordered_set<DTValue<DT>, DTHash<DT>, DTEqual<DT>>` is searched by views and refs.
5. `common_reference_t<DTRef<DT>, DTValue<DT>&>` is `DTValue<DT>`; of a view and an owned value,
   the view.
6. `fmt::formatter` (and `std::formatter` for refs and owned values): one text for every kind.

### Entries

`std::views::zip(keys, values)` of a chunk is the range of its entries: `auto [k, v]` binds refs,
and `| ranges::to<std::map<std::string, std::string>>()` copies them (law 5 through
`std::tuple`'s common reference). No entry type of its own is needed.

### Lifetime

Functions that hand out a view of memory they keep are marked `MEMORIA_LIFETIMEBOUND`
(`[[clang::lifetimebound]]`; GCC 16 has no such attribute, the macro is empty there).
`MEMORIA_PKD_CHECKS` stays the run-time net.


## 4. L2: profile bindings

Implemented in `profiles/descriptor.hpp` (the fields and the registry's check of their shape),
`profiles/bindings.hpp` (the queries) and `api/common/dt_input.hpp` (the conversions); tested by
`tests/unit/profile_bindings_test.cpp` and `profiles.errors.15`, `profiles.errors.16`.

An API profile (`profiles/defs/api/*.hpp`) describes, besides the API's types (`ctr_id`,
`snapshot_id`, `ctr_size`), what the generic layer needs to know about its clients:

```cpp
struct ApiProfileDesc {
    ...
    std::span<const Term> bindings{};       // bind<T, DT>: T is taken as a value of DT
    std::span<const Term> value_types{};    // value_type<DT, V>: owned values of DT are V
    std::uint64_t batch_entries{};          // entries a batch source puts in one batch
};
```

They are slots like the others (`api.bindings`, `api.value_types`, `api.batch_entries`: the
golden `profiles.txt` lists them). `T` of a binding may be a family: `any_integer` (the integer
types but `bool`, `char`, `wchar_t`, `charN_t`; `signed char` and `unsigned char` are `int8_t`
and `uint8_t`, numbers), `any_floating`, `any_string` (what converts to `std::string_view`). A
binding of `T` itself comes before a family's.

The core API profile binds `any_integer` to the eight integer datatypes, `any_floating` to `Real`
and `Double`, `any_string` to `Varchar`; it names no value types (`Varchar`'s own value is
`std::string`, section 3); `batch_entries` is 1024. The temporal datatypes are not bound: their
units are the user datatypes' (`DTUserRepr`), and their views (`int64_t`) are taken as they are.

### Queries (compile time)

- `api_binds<ApiProfile, T, DT>`; on descriptions: `binds(desc, ^^T, ^^DT)`, `binding_of`,
  `value_type_of`;
- `ApiValueT<ApiProfile, DT>`: the profile's value type, else `DTValue<DT>`. It must be
  `std::regular`, made of the view, and give it back;
- `api_batch_entries<ApiProfile>`.

### Conversions

`DTConvert<DT, T>` is chosen by the kind of DT's view: integers (`lossless` when every `T` is in
range), reals (when `T`'s digits and exponents fit), string views (always). Then:

- `ValueFor<T, DT, ApiProfile>`: a view, a ref, a value of DT; a type other than a number (and
  other than `nullptr_t`) that converts to the view; or a type the profile binds whose
  conversion is lossless. A number converts only through a binding: an `int` is a `BigInt`
  because the profile says so, and a `uint64_t` is not one, because 2^63 does not fit;
- `dt_input<DT, Profile>(x)`: its view, valid while `x` lives (a `std::string`'s is a view of
  it, not a copy);
- `dt_cast<DT>(x)`: the checked conversion of what may lose: `Expected`, `INVALID_ARGUMENT`
  when the value does not survive (a NaN stays a NaN).

There is no conversion that may fail implicitly: the run-time check is the caller's choice,
written as `dt_cast`.

### In the containers' API

Above each virtual function that takes keys or values (Map: `upsert_key`, `remove_key`, `find`,
`remove_and_return`, `replace_and_return`, `with_value`; Set: `find`, `contains`, `remove`,
`upsert`) there are two templates: one constrained by `ValueFor`, which converts and calls the
virtual function, and one for the rest, deleted with a message (C++26 `= delete("...")`):
otherwise the virtual's parameter would take a `uint64_t` for a `BigInt` key by a silent
conversion. The virtual is chosen for its own view types (an exact match beats a template).
`remove_and_return` and `replace_and_return` return `Optional<ApiValueT<Profile, Value>>`.

### Errors

A binding that is not `bind<T, DT>` of two types, a repeated binding, two value types of one
datatype: the registry's error (`registry_error`), naming the API profile. A binding to what is
not a datatype: the first query's `static_assert`. A value the profile does not take: the
deleted overload, whose diagnostic names `K`, `Key` and the profile.


## 5. L3: concepts of containers

Implemented in `api/common/ctr_ranges.hpp`; the laws are checked by
`tests/unit/ctr_laws_test.cpp` on Map (Varchar/Varchar, BigInt/BigInt), Set<Varchar>,
Vector<UTinyInt>, Vector<Varchar>, at sizes from 0 to several leaves, against a model.

As in Hana: a concept has a minimal complete definition (functions of `ICtrApi`, L0), laws, and
derived operations: function objects in `memoria::ctr` that take a container or the pointer a
store gives (`ctr::entries(map)`, `ctr::entries(*map)`).

| Concept | Minimal definition (L0) | Derived (L3), done |
|---|---|---|
| `Sized` | `size()` | `empty` |
| `Chunked` | `seek_entry(pos)` → a chunk: `export_frame()` of its leaf (section 11), `next_chunk()`, `entry_offset_in_chunk()`; a `frame_spec` of the container type | `cursor`, `entries`, `entries(from, to)`, `chunks`, `chunks(from, to)`, `at`, `front`, `back`; every `std::ranges` algorithm over `entries` |
| `Searchable` | `find(key)`: the first entry whose key is not less | `lower_bound`, `upper_bound`, `contains`, `get` (maps), `key_range(from_key, to_key)` |
| `Removable` | `remove(from, to)`; `remove_from`, `remove_up_to` where the container cuts a side of the tree | `erase(from, to)` (clamped; a head or a tail by the side cuts), `clear` |

Keys of `Searchable` operations are taken as the API profile takes them (`KeyFor<K, C>`, by
`ValueFor`, section 4): `ctr::contains(map, uint64_t{})` of a `BigInt` map does not compile.
`CtrProfileT<C>` is the API profile of a container's interface.

Left L0 for L3: `Set::contains` (was virtual and not const; now `ctr::contains`), the bodies of
`Map::for_each`, `Map::for_each_chunk`, `Set::for_each` (now const, over `ctr::entries` and
`ctr::chunks`). `remove_from`/`remove_up_to` stay in L0: they are not `remove(from, size)`,
they cut the tree at one side. Set's `remove(from, to)`, hidden by its `remove(key)`, is visible
again.

Laws:

- `Sized`: `size(c) == ranges::distance(entries(c))`.
- `Chunked`: `entries(c)` is the model; chunks are not empty and joined are `entries(c)`;
  `cursor(c, i).position() == min(i, size)`; `at(c, i)` is the i-th entry or nothing;
  `entries(c, i, j)` and `chunks(c, i, j)` are the `[i, j)` slice, clamped; a cursor advanced by
  `k` is the cursor at `i + k`.
- `Searchable`: keys strictly ordered; `lower_bound(c, k)` is the model's partition point;
  `upper_bound` one further when `k` is there; `contains`, `get`, `find()->is_found()` agree;
  `key_range(c, a, b)` is the slice between the two lower bounds.
- `Removable`: `entries(erase(c, i, j)) == take(c, i) ++ drop(c, j)`; `clear` leaves nothing.

To come, with the steps that give them their minimal definitions: `Indexed` reads into buffers
(`read(from, n, out)`, L4), `Ranked` (sequences), `Appendable`/`Insertable`/`Upsertable` from
sources (L4), `Clonable`, `Splittable`, `Concatenable` (L5), and the keyed-order invariant
(below). Sequence's chunks have another shape; it models the concepts when its chunks get
`ChunkOf`'s interface.

### Multimap: groups

A multimap is keyed like a map; an entry is a key and a run of values (any number, none too).
What its entries are comes from its frames' schema (section 11): a stream of keys, and a
stream of values in runs of the keys (`Grouped<C>`; a map is `Paired<C>`: one stream of two
columns). L0 gives the names the concepts take, as non-virtual functions over its own:
`seek_entry` (`seek_key`), `find` (`find_key`), `remove(from, to)` (`remove_keys`),
`append`/`prepend`/`insert(before, ...)` (the `*_entries` ones). So `Multimap` is `Chunked`,
`Searchable`, `Removable`, and L3–L5 work on it as on a map, with:

- `RunRange<C>`: the values of one key, a forward, sized, borrowed view of `DTRef<V>`, read
  from frames: the key's run in its frame, then the heads of the frames after it, until a
  frame with keys. `size()` asks for the tail of the leaf's last key (one ride) when it is
  called, not when the run is made; `spans()` gives the run a column at a time.
- an entry of `entries(mm)`: `std::pair<DTRef<K>, RunRange<...>>`; its value type (what
  `ranges::to` copies) `std::pair<DTValue<K>, std::vector<DTValue<V>>>`. `chunks(mm)` gives
  columns of keys (the runs are entries' work, or frames').
- `Cursor::run()`, the run of the cursor's key; `ctr::get(mm, k)`, `Optional<RunRange>`: none
  when `k` is not there, an empty run when it is with no values.
- an entry of a source: a pair of a key and any range of values the profile takes (a
  `std::vector`, a `RunRange`, `std::views::iota`...). The buffer's structure stream (a key,
  then its run) is generated. `source(mm, from, to)` copies a multimap by frames: keys and
  values as slices of columns, the structure as runs; the heads of the leaves after a leaf's
  last key go into that key's batch.
- merges: as a map's, on keys; `keep_left`, `keep_right`, `combine(fn)` with
  `fn(left run, right run)` giving a range of values (`std::views::concat` keeps both). With
  `combine`, a merge's runs are owned (`std::vector<DTValue<V>>`): a run of one side and the
  range `fn` makes are one type then.

A multimap's leaves may hold no keys (a long run fills them), and its `find()` stops after a
leaf's last key: both are a frame with no entries of the root after the cursor's place, and
the cursor goes on to the next frame with entries (`Cursor::load`, for every container).

Laws, as a map's, with the models `std::map<K, std::vector<V>>`
(`tests/unit/ctr_multimap_test.cpp`): `entries`, `get`, `lower_bound`, `key_range`, `erase`,
`build`, `append` (order refused), `upsert` (runs replaced), `clone`, `split`, `split_at_key`,
`concat`, the merges.

Order of keys is an invariant L0 keeps (`api/common/ordered_batch.hpp`): Map, Set and
Multimap wrap the producer of every batch (`append`, `prepend`, `insert` before a key) with
`ordered_batches`, which checks each buffer after it is filled: its keys strictly increasing,
after the key before the batch's place, before the key after it. The bounds are owned values
(a view would be borrowed through the insertion). The first key out of order throws
`INVALID_ARGUMENT`, and L0 removes what the batch inserted before (`ctr_insert_batch`): a
refused batch changes nothing, however many buffers it had. Raw producers, filling buffers by
hand, are checked as sources are. `Multimap::remove_keys()` by position stays as the undo path
only.


## 6. Cursors and ranges

The chunk interface stays the firewall, and what it gives is frames (section 11); above it,
values:

- `Cursor<C>`: a position, not virtual, cheap to copy (the chunk and its frame are
  reference-counted; a frame is exported once per leaf, without the prefixes). `state()`
  (`before_start`, `at`, `after_end`), `position()` (after the end: the size; derived on
  demand, below), `key()`, `value()`, `run()`,
  `entry()` (a map's: a pair of refs), `keys_rest()`/`values_rest()` (the leaf's columns from
  here), `frame()`, `advance(n)` (in place along a leaf, leaf by leaf across),
  `next_chunk()`. A place past a leaf's entries (what `find` gives for a key above a leaf's,
  a multimap's leaf of no keys) is read as the first entry of the next leaf with entries.
- `entries(c, from, to)`: a forward, sized, common, borrowed view; its reference is
  `std::pair<DTRef<K>, DTRef<V>>` for maps, `DTRef<K>` otherwise; its value type the owned pair
  or value, so `ranges::to<std::map<std::string, std::string>>()` and `views::keys` work. Its
  iterator gives its cursor (`it.cursor().position()`).
- `chunks(c, from, to)`: the same entries as columns (`DTSpan<DT>` of fixed-size values,
  `DTColumn<DT>` of variable-size ones, in the leaf's packed layout), one element per leaf:
  the fast path of linear reads.

A cursor, a ref, a span and a range keep their leaves borrowed while they live
(`MEMORIA_PKD_CHECKS` panics when a leaf they borrow changes in place). A cursor must not live
through a mutation of its container: take what is needed first (`auto pos = lower_bound(c,
k).position(); erase(c, pos, ...)`), not in one expression with the mutation. The check sees
only a change in place: in a snapshot branched from a committed one the first write to a leaf
copies it, and a cursor on the old copy reads the values of before without a diagnostic (Q-R17,
open: a per-container mutation count in the cursor would see it).

Errors are the virtual functions' (thrown, as the containers' API does today). Ranges over
`Expected` steps come with the error-model change of L0 (section 9).


### Positions on demand; point reads without a cursor

Status: accepted, 2026-12-04.

A cursor was made for scans, and the point reads were made of it: `get` and `contains` are
`lower_bound` and a look at the cursor's entry. A cursor exports the frame of its leaf with
every column and with the streams' prefixes (`StreamABI::prefix`, the leaf's first entry in
the container: a sum of the sizes of the subtrees before it, up the path), in a frame shared
through a heap box (`detail::SharedFrame`). `ctr::get` of a `Map<BigInt, BigInt>` was 3312
instructions at 20K entries and 4151 at 10^6, against 2129 and 2794 of `find()`,
`is_found()` and `current_value()` (`frames_bench`, the lines `BigInt map`). The prefix was
about 400 of the difference, the box about 150.

Changes:

- **The prefixes are a component** of a `FrameRequest` (`prefixes`, asked by default: every
  request a frame's functions build asks for them, as before). `without_prefixes()` drops
  it; a frame without them has `StreamABI::prefix == StreamABI::NoPrefix`. The law of
  requests holds: a request does not change the content of what it asks for.
- **A cursor's position is derived on demand.** `Cursor` exports frames without prefixes;
  `position()` asks the chunk (`chunk_offset()` and the index; after the end, the offset of
  the last leaf the cursor saw and its size; before the start, 0). A call of `position()` is
  a virtual call and, the first time for a leaf, the sum up the path: a scan does not ask
  for it, a scan's iterators compare by the entries left. The laws of section 5 are
  unchanged (`cursor(c, i).position() == min(i, size)`, `lower_bound`'s and `upper_bound`'s
  positions).
- **Point reads go without a cursor where `find()` stays in its leaf.** `find(k)` is the
  minimal definition of `Searchable`, and `is_found(k)` of its chunk is exact there: then
  `contains(c, k)` is `find(k)->is_found(k)`, and `get(c, k)` reads the value (a map's: a
  frame of the value column alone, on the stack) or the run (a multimap's: `RunRange` over a
  shared frame without prefixes) at the chunk's index. Where `find()` stops after the leaf's
  last entry (a key above a leaf's, a multimap's leaf of no keys), the read is the cursor's,
  as before: the next leaf with entries.

A map's `get` takes the value from the chunk (`current_value()`) where it is of the
cursor's type, as the maps' are; a frame of the value column costs about 300 instructions
more (the export's virtual call, the frame).

Laws, added to section 5's: for every key of the model and every key between two of them,
before the first and after the last, `contains` and `get` agree with the model; on maps,
sets and multimaps (runs of 10^4 give multimap leaves of no keys). A key between a leaf's
last key and the next leaf's first is where `find()` stops after the leaf's entries: the
multimap's test asks that both paths are taken.

Measured (`frames_bench`, `build/release`, instructions by callgrind; a point read's is the
difference of two runs of 2000 and 12000 reads):

| | before | after |
|---|---|---|
| `Map<BigInt, BigInt>` `get`, 20K entries | 3312 | 2171 |
| `Map<BigInt, BigInt>` `get`, 10^6 | 4151 | 2849 |
| `Map<BigInt, BigInt>` `contains` (half absent), 10^6 | — | 2835 |
| `Map<Varchar, Varchar>` `get`, 10^6 | 6760 | 5129 |
| `Multimap<UBigInt>` geo 1 `get`, 10^6 | 7353 | 5704 |
| `Multimap<Varchar>` geo 1 `get`, 10^6 | 9747 | 7340 |
| `Map<Varchar, Varchar>` scan by `entries`, an entry | 137 | 127 |
| `Map<BigInt, BigInt>` scan by `entries`, an entry | 25.0 | 23.8 |

`find()`, `is_found()` and `current_value()` without the API are 2129 and 2794 (20K,
10^6): `get` is that now. The write side (`frames_write_bench`, the probe of
docs/packed-performance.md 5.15) is unchanged, within 0.3%.

## 7. L4: batch sources

Implemented in `api/common/ctr_sources.hpp`; tested by `tests/unit/ctr_sources_test.cpp`.

A source is any `std::ranges::input_range` of entries the container takes (`SourceFor<R, C>`):
for a map, tuple-likes `(key, value)`; for a set or a vector, values; each element as the API
profile takes it (`ValueFor`, section 4). What the standard library makes is a source as it is,
so the library does not repeat it:

| Source | Spelled |
|---|---|
| a variable | `std::views::single(v)` |
| an STL container | the container: by reference; moved in, owned |
| a repetition, a sequence | `std::views::repeat(v, n)`, `std::views::iota(a, b)` |
| a composition | `std::views::concat`, `transform`, `take`, `filter`, ... |
| a coroutine | `std::generator<T>` |
| a function | `ctr::from_fn(fn)`: `fn() -> Optional<T>` until it gives nothing |
| a container's entries | `ctr::source(c, from, to)`: copied a chunk at a time, by spans |

`ctr::source(c, ...)` is a `BatchSource`: it fills the input buffer itself (`fill(buffer, n)`),
with no call per entry. Ranges are put in batches of `api_batch_entries` (1024 in the core
profile).

Operations: `append(c, src)`, `prepend(c, src)`, `insert(c, pos, src)` (containers without
keys), `upsert(c, src)` (keyed, entry by entry, any order), `upsert_sorted(c, src)` (keyed,
a sorted source in runs, 7.4), `build(snapshot, Name(), id, src)`
(create, then append).

Laws: `entries(append(c, s)) == entries(c) ++ s`; `prepend`: `s ++ entries(c)`; `insert`:
`take(c, i) ++ s ++ drop(c, i)` (a position past the end is the end).

Keyed containers keep their keys ordered and unique: L0 refuses a batch out of order with
`INVALID_ARGUMENT` (section 5), so sources do not check it again. Whatever a source throws, the refusal or its own error, leaves
the container as it was: L0 removes the part of the batch it inserted (`ctr_insert_batch`), even
after many batches. Sources stay with the exceptions of L0 (`fill` returns `bool`, not
`Expected<bool>`), until section 9 changes L0's error model.

Multimap's sources: a key with a range of values, the structure stream generated (section 5,
"Multimap: groups").

### 7.4 A sorted source merged (2026-12-05)

`upsert_sorted(c, src)`: a forward source of a set or a map, its keys strictly increasing,
merged in one pass (the SQL engine's C7, C15: an index's keys, sorted, go in as a batch).
The source is cut at the container's keys: from a key `k` the container has not, the run is
the source's keys before the container's next key (`find(k)`'s), inserted as one batch
(`insert(k, ...)`, or `append` when there is no next key); a run of one key is an `upsert`.
A key the container has is kept (set) or its value replaced (map). Returns the keys
inserted. Multimaps are not taken (a key's run of values merged is another operation).

Laws (`tests/unit/ctr_sources_test.cpp`): `entries(upsert_sorted(c, s))` is
`upsert(c, s)`'s, which is `set_union(entries(c), s)` by keys with the source's values;
the count returned is `|keys(s) \ keys(c)|`; a source out of order is refused with
`INVALID_ARGUMENT`, the runs before the refused one stay (as `upsert`'s keys before a
refused one).

Costs: a run is a `find` and a batch insert (about five descents and the leaves' inserts,
F5's batch insert); a key alone two descents, where `upsert` is one. A sorted batch of
`m` keys into `n` costs `O(r log n + m)` for `r` runs; for keys scattered one a run,
`upsert(c, src)` is the cheaper.


## 8. L5: composition

Implemented in `api/common/ctr_compose.hpp`; tested by `tests/unit/ctr_compose_test.cpp`.

Merges of two keyed containers of one type are sources (`std::generator`), in the order of keys:
`set_union(a, b, policy)`, `set_intersection(a, b, policy)`, `set_difference(a, b)`. A key of
both is taken by the policy: `keep_left` (default), `keep_right`, `combine(fn)` with
`fn(left value, right value)` giving a value the map takes. Built with `build`, they are new
containers; appended, they extend one.

| Operation | How | Cost now | Cost later |
|---|---|---|---|
| `clone(snapshot, c, id)` | `build(..., source(c))` | O(n) | O(1) with CoW: the store's `clone_ctr`, not implemented for bt containers (it throws) |
| `split(snapshot, c, pos, id)` → the tail | copy `[pos, end)`, `erase` (by `remove_from`) | O(n − pos) | O(log n) blocks: clone + cuts on both sides |
| `split_at_key(snapshot, c, k, id)` | `split` at `lower_bound(c, k)` | as `split` | |
| `concat(a, b)` | `append(a, source(b))`; `b` is not changed | O(size(b)) | O(log n): the tree-level join (bt prototype) |
| `merge(snapshot, a, b, id, policy)` | `build(..., set_union(a, b, policy))` | O(size(a) + size(b)) | |

Laws: `entries(clone(c)) == entries(c)`, and a change of one is not seen in the other; `split`
then `concat` is the container, and the sizes add up; `split_at_key(k)` leaves the keys `< k`;
`concat` of keyed containers requires `last_key(a) < first_key(b)` (else `INVALID_ARGUMENT`,
nothing changed); the merges are the `std::ranges::set_*` algorithms of the entries.

A container's entries into the container itself (`concat(c, c)`, `insert(c, i, source(c))`) are
refused with `INVALID_ARGUMENT`: the source's chunks borrow the leaves the batch changes. Through
a clone, it is a copy.


## 9. Read-only and writable

The read interface of a container is its const interface. Every query of L0 is a const virtual
function, every mutation a non-const one; L3's queries take `const C&`, its mutations `C&` and
require `detail::Writable<C>`: a container that is not const. A read-only snapshot's `find()`
(`ISWMRStoreReadOnlySnapshot`, and the LMDB and OLTP stores through it) returns
`CtrSharedPtr<const ICtrApi<Name, Profile>>`; a writable one's, `CtrSharedPtr<ICtrApi<...>>`.
A mutation of a read-only container is a compile error, at the virtual function and at L3
(`erase`, `clear`, `append`, `prepend`, `insert`, `upsert`, `split`, `split_at_key`,
`concat`); its queries, ranges and sources are the writable one's, and it is a source for a
writable container. `CtrReferenceable::check()` became const (a query that was not). Tested by
`tests/unit/ctr_read_only_test.cpp`: concepts of the const and non-const containers, and a
committed SWMR snapshot read through L3.

Why not a separate `IReadCtr<Name, Profile>` base: the interfaces form a hierarchy (`Set` over
`Collection`), so `ICtrApi<Set>` over `IReadCtr<Set>` and `ICtrApi<Collection>` is a diamond;
its bases would be virtual, and the stores' `memoria_static_pointer_cast` from
`CtrReferenceable` down to `ICtrApi` cannot cross a virtual base. const gives the same split
with one vtable and no casts. The bt assembly keeps its split too: `ReadCtr` implements the
queries, `WriteCtr` the mutations.

`MEMORIA_READ_ONLY_API` stays as the run-time refusal (`REFUSED`) where the type does not tell:
the memory store's snapshots are one type, committed at run time; and code holding a non-const
pointer to a read-only container (`const_cast`, the untyped `CtrReferenceable`).


## 10. Errors at the API

L3–L5 return `Expected`. L0 keeps its throwing signatures until the error-model migration
reaches the containers; L3 wraps them (`catch_as_error`) at one place per operation, so the
switch of L0 to `Expected` is invisible above it.


## 11. Frames: a leaf's data across the firewall

Status (2026-12-02): F1–F4 done. F1: `api/common/frame.hpp` (the eDSL, the ABI,
`Frame<Name>`), `core/datatypes/symbol_span.hpp`, `core/datatypes/dt_column.hpp`; laws in
`tests/unit/frame_test.cpp` on frames built by hand. F2: `prototypes/bt/bt_frame_export.hpp`,
`export_frame()` of the chunks of Map, Set, Vector, Multimap, the schemas next to their
interfaces; `tests/unit/ctr_frame_test.cpp`. F3: L3 over frames (`api/common/ctr_ranges.hpp`,
`ctr_sources.hpp`). F4: the benchmark and the policy. F5 to come.

### What is wrong with chunks

A container's leaf is columnar already: a data stream per level of nesting, packed structs
(substreams) of columns in each, and, with several streams, the structure stream that interleaves them
(SSRLE runs of stream symbols: the repetition levels of Dremel). The chunk interface hides
that behind objects:

- nesting is a graph of objects: a multimap's keys chunk gives a values chunk per key
  (`values_chunk(i)`: two `select`s over the structure stream, and a ride for a run that
  leaves the leaf), each a virtual call and an allocation;
- a variable-size column is copied into an array of views per chunk (`detail::SpanHolder`),
  although the leaf stores it as Arrow does (`offsets[size + 1]` in bytes, then the bytes);
- the edges of a leaf are special cases: a leaf with no keys, a run that began in a leaf
  before, `find()` stopping after a leaf's last key (`Cursor::load` patches it);
- every container shape needs concepts of its own (`EntryChunkOf`, `GroupChunkOf`,
  `RunChunkOf`), and L3 code for each.

### The model

A *frame* is a leaf's data in nested columnar form (Arrow's `ListArray`, DuckDB's list
vectors), with the shape the bt layout already has:

| Frame | bt | Today |
|---|---|---|
| stream | a data stream: a level of nesting | Multimap: keys, values |
| substream | a packed struct of the stream (a leaf struct of a group) | Map's stream: keys, values |
| column | a column of a packed struct | one per struct today; `PackedDataTypeBuffer<DT, ..., Columns>` has N of one datatype |

A substream is one of two kinds:

- *data*: a datatype's buffer, `N` columns of one datatype, each a column of values;
- *symbols*: a symbol sequence (`PkdSSRLESeq<AlphabetSize>`), one column of symbols. Flags of
  entries, searchable ones among them (rank and select), are symbol substreams, one per flag.

The structure stream, which interleaves the data streams, is a symbol column too: of the
frame, not of a stream. The runs between a stream and its parent are derived from it.
`StreamSize` (the group bt keeps for the stream's sizes) is not part of a frame.

One schema, written once in an eDSL, describes the frames of a container type; both sides of
the firewall are derived from it:

- the containers' side (bt) fills a frame from the leaf's substreams; the schema is checked
  against the container's `ctr_spec` at compile time (each stream of the schema is a data
  stream, each substream a packed struct of its datatype and number of columns, or a
  sequence of its alphabet);
- the client's side (L3) reads frames as typed views, and derives entries, cursors, nested
  ranges, sources and merges from the schema, for every container at once.

### The eDSL

A schema is a `consteval` value, as the bt factory's `ContainerSpec` (it holds reflections),
declared next to the container's interface (containers-api, so both sides see it):

```cpp
template <typename K, typename V>
constexpr FrameSpec frame_spec<Multimap<K, V>> = FrameSpecBuilder()
    .stream("keys").substream("key", ^^K)
    .stream("values").runs_of("keys").substream("value", ^^V)
    .build();

template <typename K, typename V>
constexpr FrameSpec frame_spec<Map<K, V>> = FrameSpecBuilder()
    .stream("entries").substream("key", ^^K).substream("value", ^^V)
    .build();

// What the applied API has no case of yet: several columns of a substream, and flags.
constexpr FrameSpec docs = FrameSpecBuilder()
    .stream("docs")
        .substream("id", ^^UUID)
        .substream("point", ^^Double).columns({"x", "y"})
        .symbols("deleted", 2)
        .symbols("lang", 16)
    .build();
```

Set and Vector are a stream of one substream; Map a stream of two; Multimap two streams, the
second in runs of the first; a table (rows of columns of values) three streams; Sequence a
stream of one symbol substream. A substream of one column names the column as itself. Streams
form a tree: the first is the root, every other one has a parent (`runs_of`); the substreams
of a stream, and their columns, have its size. Every stream, substream and column has a name,
so client code says `frame.column<"x">()`, not an index; and a schema is a value, so generic
code iterates it (`template for`): one implementation of nested entries, of a frame-to-buffer
copy, of a merge, for every container.

### Spans

What client code gets of a frame are spans, borrowed from the leaf, one type per kind of
column (L1, `core/datatypes`):

- `DTSpan<DT>`: a column of values (section 3); exported in the packed layout itself (below);
- `SymbolSpan<AlphabetSize>`: a column of symbols. A sized range of symbols (`uint8_t`), not
  random access in O(1): it is its SSRLE runs. It has `runs()` (the native form: a pattern of
  symbols and its repetitions, which loops consume a run at a time), `operator[]`,
  `rank(pos, symbol)`, `select(rank, symbol)` (by its runs; O(log) with the sequence's block
  index when F4 shows that a leaf's runs are too many to scan), `decode(std::span<uint8_t>)`, and `subspan`. The SSRLE run format is
  in `core` already (`SSRLERun`), on both sides.

### The ABI

The schema has no virtual functions; the firewall stays one virtual call per frame. The chunk
gets one function:

```cpp
virtual void export_frame(FrameRequest request, FrameABI& out) const = 0;
```

`FrameABI` is plain data in arrays whose sizes the schema fixes (the client allocates them):

```cpp
struct ColumnABI {
    ColumnKind kind;           // absent | fixed | var | views | symbols
    uint32_t size;             // values, or symbols
    const void* data;          // fixed: T[size]; var: the atoms; views: View[size]; symbols: SSRLE units
    const uint32_t* offsets;   // var: size + 1 byte offsets into data
    uint32_t units;            // symbols: code units of the runs
    const void* index;         // symbols: the block index (sizes and sums per block), or null
};                             // offsets: uint32_t, a block is < 2 GB (PackedAllocator)
struct StreamABI {
    uint32_t size;             // the stream's entries in the frame
    uint64_t prefix;           // the frame's first entry of the stream, in the container;
};                             // NoPrefix when not asked (FrameRequest::prefixes, section 6)
struct FrameABI {
    StreamABI* streams;  ColumnABI* columns;   // columns of all substreams, in schema order
    ColumnABI structure;       // the structure stream, symbols; absent with one stream
    LWMemHolder* holder;       // keeps the leaf's block alive; borrows it (MEMORIA_PKD_CHECKS)
};
```

A column is exported in its native encoding: `fixed`, `var` and `symbols` are the packed
layouts themselves, with nothing copied; `views` (an array of views made for the frame) is for
encodings that are not random access (compressed columns, later) and the benchmarks'
baseline. The typed side dispatches on the kind once per column, not once per element:
`column.visit([](auto col) { ... })` gives `FixedColumn<T>`, `VarColumn<DT>` or
`ViewColumn<DT>`, so the loops inside are monomorphic.

Both sides are compiled from one schema, so they agree statically; there is no run-time check
of the schema (decided 2026-12-02: everything is static now). Frames are of one process: a
frame across a process boundary (HRPC) is a separate design.

### Runs and the edges of a leaf

The runs of a stream in its parent are offsets, derived on the client's side from the
structure column: `runs[i]..runs[i + 1]` are the entries of the parent's `i`-th entry in the
frame. The edges of a leaf are data, not special cases:

- `runs[0]`, the *head*: the child entries before the frame's first parent, which belong to
  the last parent of a frame before;
- the last parent's run may go on in the heads of the next frames;
- a frame with no parents (a leaf filled by one long run): `runs = {size}`, all head;
- `tail(stream)`: how many child entries after the frame belong to its last parent. It needs
  a ride, so it is the one derived thing the container gives (`FrameRequest::tail`), only
  when asked (a sized run needs it, a scan does not).

### Lazy and eager

The unit of laziness is a *component*: a column, the runs of a stream, a tail. `FrameRequest`
is a mask of components. Across components the frame is lazy (only what is asked is exported
or derived); within one it is eager (one tight loop over the leaf). Runs are derived from the
structure column's SSRLE runs: a run of `k` parent symbols gives `k` offsets, a run of `n`
child symbols adds `n`. That is one pass over a few hundred runs per leaf, against two
`select`s and maybe a ride per key today; for one key (a point `get`), `select` over the
exported index stays possible, since the symbols are a `SymbolSpan`. The mask is a constant
of the algorithm: `frames<"key">(mm)` asks for the keys' column alone, and `entries(mm)` asks
for what its entry type reads.

Whether deriving eagerly beats deriving lazily (mechanical sympathy against work that is not
needed) is measured, not assumed. The benchmark:

- distributions: keys `Varchar` of 8–64 bytes (log-normal) and `UBigInt`; runs of values
  geometric with means 1, 4, 64, and runs of 10^4;
- operations: a full scan of entries; a scan of keys only; `get(mm, k)` at random keys; the
  size of a key's run;
- variants: chunks as today (`values_chunk` per key); frames with runs derived per frame,
  and per key by `select`; `var` columns native against `views`.

The default request policy is chosen from the numbers and written down here with them.

Measured (2026-12-02, `benchmarks/frames_bench.cpp`, a Release build without
`MEMORIA_PKD_CHECKS`, `build/release`; 10^6 values, the memory store, the best of 5; ns per
value for scans, per key for key scans, per lookup for `get`; the machine was loaded, so
ratios within a run are what counts):

| keys, runs | scan: chunks | scan: `entries` | scan: frames | keys: views | keys: frames | `get`: chunks | `get`: `ctr::get` | `get`: select |
|---|---|---|---|---|---|---|---|---|
| Varchar, geo 1 | 471 | 34 | 8.0 | 8.7 | 6.4 | 4494 | 4387 | 4366 |
| Varchar, geo 4 | 213 | 19 | 6.1 | 16.5 | 11.5 | 3973 | 3529 | 3595 |
| Varchar, geo 64 | 26 | 7.9 | 3.8 | 114 | 114 | 3886 | 2876 | 2858 |
| Varchar, 10^4 | 11 | 6.2 | 3.2 | 13676 | 15044 | 92276 | 38256 | 49997 |
| UBigInt, geo 1 | 765 | 24 | 4.2 | 1.4 | 1.5 | 4271 | 5342 | 5095 |
| UBigInt, geo 64 | 14 | 2.4 | 0.8 | 31 | 35 | 2758 | 2231 | 2289 |
| UBigInt, 10^4 | 2.3 | 1.5 | 0.6 | 3783 | 4433 | 20704 | 12183 | 8008 |

What follows from them:

- A scan by frames is 15–100 times the old path's speed for short runs (a ride per key,
  `values_chunk(i)`, was the cost), 2–4 times for long ones. `entries` costs 3–5 times the
  frames it reads: what a key costs (a cursor's step, a run's range), not the leaf.
- `var` columns native are as fast as an array of views or faster (Varchar keys: 6.4 against
  8.7 ns), and the views are made per leaf: `views` is not a default, and `SpanHolder` goes.
- Exporting a frame costs little against walking to its leaf (`walk` 1.19, `walk+export`
  1.37, a typed frame 1.39 ns per key of UBigInt geo 1): every column is exported (they are
  pointers), the request matters for derived components only.
- `get` is `find`: per key by `select`, or runs derived over the leaf, cost the same (within
  the noise). Runs are derived per frame, when first asked for, in one pass.
- The size of a run asks for a tail (a ride) only for a leaf's last key: as cheap as the
  chunk's.
- A scan of keys walks every leaf: with runs of 10^4 most leaves have no keys, and a ride to
  the next key (`next(n)`) is 3–8 times faster; with short runs it is 2.5–3 times slower than
  the next leaf. Both: to the next leaf, and when it has no keys, a ride from the leaf left
  (`Cursor::next_chunk`): `ctr::chunks` over runs of 10^4 went from 17752 to 3585 ns per
  key (Varchar; 10.6 times the leaf walk's speed in the same run), the short runs unchanged.
  F5 replaced both with one step, `next_chunk_with_entries()` (`ctr_next_leaf_in<S>`): the
  path moves to the next leaf as `next_chunk()` does, and a parent's child whose size in
  stream S is zero is passed by that size, not visited; the prefixes are carried, the
  passed subtrees' sizes added. As fast as the next leaf when it has keys (UBigInt geo 64:
  45 against 44 ns per key; the ride, 140–165), faster than the ride when leaves have none
  (runs of 10^4: Varchar 1976 against 2780, UBigInt 1613 against 2149).
- A frame was shared through a `std::shared_ptr`: atomic counts, several per entry. It is
  counted without atomics now (`detail::SharedFrame`; a frame is of its thread, as a
  chunk is).

The policy: columns exported eagerly and native (`fixed`, `var`, `symbols`, zero-copy);
runs derived lazily per frame, eagerly within it; tails only when a size asks; leaves of no
entries passed by the tree's sizes (`next_chunk_with_entries()`).

### Safety

- A frame holds its chunk, which holds the leaf's block; columns and runs borrow the leaf as
  `DTSpan` does (`LWMemHolder`, `MEMORIA_PKD_CHECKS`): a frame alive through a mutation of
  its leaf panics.
- In checked builds the export checks the laws below once per frame; the typed side checks
  indexes against sizes.
- The typed frame gives no pointers: columns are ranges (`DTRef` references, as `DTSpan`),
  runs are ranges of indexes.

### Laws

For each frame: `runs` is non-decreasing, `runs[0]` is the head, `runs.back()` is the child
stream's size; the columns of a stream's substreams have its size; a symbol column's runs
hold its size, and its `rank`/`select` agree with its decoded symbols. Over the frames of a
container: each column joined over the frames is the container's column; the entries assembled from the frames (heads joined
to the runs before them) are `entries(c)`, the model; the request does not change the
content of what it asks for.

### Write side

The same schema describes input: a producer fills a frame-shaped buffer (columns, symbol
columns, and run lengths instead of `symbols().append_run`), and L0 turns run lengths into SSRLE runs in bulk.
A container's frames are then input for a container of the same schema as they are: `source`,
`clone`, `concat` and the merges copy columns, not entries.

Measured first (2026-12-02, `benchmarks/frames_write_bench.cpp`, `build/release`, 10^6
values, ns per value; before F5): what a source costs is small against what L0 costs to
insert. `Map<BigInt, BigInt>`: a clone by chunks 5.3, by entries 7.0; a merge 12–14 either
way. `Multimap<Varchar, Varchar>` geo 1: a clone by frames 82, by entries 121; merges 137–142.
`Multimap<UBigInt, UBigInt>`: 410–440 (geo 1) and 220–240 (geo 64) whatever the source.
(A build from a `std::map` of random keys is slower than either: its nodes are cache misses.)
Where a multimap's insert goes (callgrind, a clone of UBigInt geo 64): 45% in `rank_to` over
the input buffer's structure symbols — `CtrBatchInputProvider::rank()` scans the buffer's
SSRLE sequence from its start for every size the leaf fill tries (a binary search over how
much fits) — and 19% in the leaf's SSRLE `prepare_insert`.

So F5 begins in L0:

- F5.1 (done). The next leaf with entries by the tree's sizes (above, "Lazy and eager").
- F5.2. The input buffer's structure as runs with prefix sums: `rank(i)` by a binary search
  over the runs, not a scan; run lengths appended in bulk (`append_runs(parent, child,
  offsets)`, the frame's runs as they are: the same shape both ways). The rank part is done:
  `IOSSRLEBuffer` keeps an index of its runs (where each ends, the ranks before it), built
  at the first `rank_to()` after a change. (Done, 2026-12-04.) The leaf's SSRLE insert from the
  place (docs/packed-performance.md, 5.1–5.3); the buffer is its runs, with no packed
  sequence to encode and decode (5.15); the leaf fill's tries measured at 4%, left as they
  are. `Multimap<UBigInt, UBigInt>` geo 64: 220 → 114 ns
  per value (every variant: the source was never the cost). Geo 1 stays at about 410: now
  78% of it is the leaf's SSRLE insert (`prepare_insert`, `commit_insert`), which decodes
  the leaf's whole sequence into runs, splits it at the place, encodes and reindexes it, at
  every size the leaf fill tries. That is the next item of L0: an insert that touches the
  segments it changes, and a leaf fill that tries fewer sizes. (Done, 2026-12-04: the insert already edits from the run
  before the place; the rest of the batch insert, the leaf fill's tries among it, is
  docs/packed-performance.md, 5.17: a clone of geo 1 is 130 instructions per value.)
- F5.3 (done, 2026-12-04). Input frames: `InputFrame<C>` over the container's buffer
  (`containers-api/.../common/input_frame.hpp`), typed by the schema as `Frame<Name>` is:
  `column<"key">()` the column's buffer (`BatchDTBuffer<DT>`, checked against the schema's
  datatype at compile time), `append_runs<"values">(offsets)`, `append_head<"values">(n)`
  (values of the last parent of a batch before), `append_structure(symbols)` (a frame's
  structure column or a slice of it, as it is: `IOSSRLEBuffer::append(SymbolSpan)`). Laws:
  `tests/unit/ctr_input_frame_test.cpp`.
- F5.4 (done, 2026-12-04). Frame sources: one `FrameSource<C>` from the schema instead of
  `ChunkSource` and `GroupSource`; each column copied as slices of the frames' columns, the
  structure as slices of theirs. Merges are sources of frames (`MergeSource<C, Policy>`):
  as timsort merges, entry by entry until one side has given 8 in a row, then a galloping
  search in its frame's keys for how many more it gives, copied as column slices; a key of
  both by the policy (`combine` through the entry path); still ranges of entries when read
  as ranges. A batch into either side is refused (`borrows()`). Numbers:
  docs/packed-performance.md, 5.16; laws: `tests/unit/ctr_merge_source_test.cpp`.

Each is measured against the numbers above.

### What goes

`GroupChunkOf`, `RunChunkOf`, `values_chunk` in L3, `EntryChunkOf` (a map is a stream of two
substreams), `detail::SpanHolder` for variable-size columns, and the multimap special case in
`Cursor::load` (a frame past its last parent is generic). L0 keeps `values_chunk()` while its
own tests use it.

Gone (checked 2026-12-04): none of them is left in L3; `ChunkSource` and `GroupSource` went
with F5.4. `values_chunk()` is L0's (`multimap_api.hpp`, the Writ adapter, `frames_bench`).

### Steps

- F1 (done). The eDSL, `FrameABI`, `SymbolSpan`, the typed frame and columns; law tests on
  frames built by hand.
- F2 (done). bt: a generic `export_frame` (`bt::export_frame<Name>`) from the layout and
  `frame_spec`, checked against each other at compile time (every container instantiated in
  the library is: 64 of them); the chunks of Map, Set, Vector (`CollectionChunk`) and
  Multimap. Multimap's tail is one ride (`values_chunk()` of the leaf's last key).
  Sequence (its own chunk, a stream of one symbol substream) gets its schema when it gets
  L3 (`Ranked`).
- F3 (done). L3 over frames: what an entry is comes from the schema (`Paired`, `Grouped`,
  `CtrKeyT`, `CtrValueT`, `CtrRunValueT`); `Cursor<C>`, `RunRange<C>`, `EntryRange<C>`,
  `ChunkRange<C>` read frames; `ChunkOf`, `EntryChunkOf`, `GroupChunkOf`, `RunChunkOf` and
  the multimap case of `Cursor::load` are gone; a multimap's source copies by frames; input
  buffers take `DTColumn`s (a column's bytes at once). Merges are unchanged: they read
  entries.
- F4 (done). The benchmark (`benchmarks/frames_bench.cpp`), the policy above;
  `SpanHolder` is gone: a chunk's `keys()`/`values()` are its leaf's columns as they are
  packed (`DTColumnT<DT>`: `DTSpan` of fixed-size values, `DTColumn` of variable-size ones,
  `bt::frame_detail::leaf_column`), nothing copied and nothing kept.
- F5 (done, 2026-12-04). The write side (above, "Write side"): F5.1–F5.4.


## 12. Plan

1. Cheap fixes (done in this change): `for_each_remaining`, `last_entry`, `read_to` stubs,
   default arguments of virtual `dump`, `REFUSED` for read-only, `DTValue` for
   `remove_and_return`/`replace_and_return`/`with_value`, `Set::insert(pos)` removed.
2. L1 (done): views, refs, values, spans with the laws; law tests for every datatype.
3. L2 (done): bindings and policies in API profiles; the core profile's bindings.
4. L3 (done for Map, Set, Vector, Multimap): concepts, cursor, ranges, derived operations; law tests; then the
   derivable virtual functions leave L0.
5. L4 (done for Map, Set, Vector, Multimap): sources.
6. L5 (done, by copies): composition; then O(1) `clone_ctr` in the CoW stores and the tree-level
   join in the bt prototype.
7. (done) Section 9: the read/write split by const; the keyed-order invariant (section 5) in L0
   for Map, Set, Multimap.
8. Section 11: frames (steps F1–F5); they replace the chunk concepts of section 5, multimap's
   groups among them.

Open questions for review:

Decided (2026-12-01): `DTValue<Varchar>` is `std::string` (the datatype's default; the profile
may override it, section 4), `DTOwned` the fallback; the read/write split comes after L3;
`merge` has the policies keep-left, keep-right, combine.
