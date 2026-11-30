# Rides: an eDSL for walks over BTFL trees

Status: draft, 2026-11-28. Step 6 of [metaprogramming-design.md](metaprogramming-design.md);
it uses the layout table with named paths that step 3 builds.
Source of the facts below: an inventory of every shuttle and tree walk in the code (kept outside
the repository; its findings are summarized here with file references).


## Why

Memoria's B+tree is composite. Several trees are laid over each other like columns: a node holds
all streams for one key range, each stream holds its substreams, and a branch entry holds one
aggregate (a sum or a maximum) per indexed column of every stream. Data needed together is
always in one physical node. BTFL is the general form: several data streams plus a structure
stream, a searchable symbol sequence with one symbol per data element, which interleaves the
streams and translates positions between them. BTSS is its special case with one stream and no
symbol sequence.

Queries walk this tree with shuttles. A shuttle is hand-written C++ over node types: eleven
classes in `containers/include/memoria/prototypes/bt/shuttles/` and
`containers/allocation_map/allocation_map_shuttles.hpp`, driven by `ctr_descend`, `ctr_ride_fw`,
`ctr_ride_bw` and `ctr_ride_uptree` (`prototypes/bt/container/bt_c_find.hpp`). Users of a
container cannot write one, and writing one inside Memoria means knowing branch paths, column
translation, `FIX_TARGET` and the drivers' clamping rules.

The goal is an eDSL in which a walk is a value: what to measure, where to stop, what to collect
on the way. The value is checked against the container's layout, compiled to the same code a
hand-written shuttle would be, and also interpreted on a model of the tree in tests. Client code
can then define its own walks without seeing B+tree internals.


## What the inventory found

- **Every shuttle is a measured search**, the split operation of finger trees (Hinze and
  Paterson 2006): a monoid of measures read from one column, a monotone predicate on the
  accumulated prefix that picks the child in each branch, the same predicate in the leaf through
  the packed struct's search, and a result written into the iterator. Find (SUM, MAX), Skip,
  Select and the allocation map's Count are this; GlobalLeafPrefix, Rank and AlcMapRank are the
  prefix of a measure at a known path. Count is the only one whose predicate reads two measures.
- **No ride accumulates anything besides its guide.** The hook built for it, `PREFIXES` through
  `RideNodeChain::processChain` (`bt_c_find.hpp:144-192`), is dead: `simple_ride_` is always true.
- **So the iterator keeps no prefixes**, only a tree path and a leaf position, and every
  `entry_offset()`, `chunk_offset()` and `level0_pos()` is a second ride from the leaf to the
  root. Scans of the allocation map and the store cursor do one per leaf. `Sequence::rank(start,
  end)` takes four rides; Multimap `values_chunk` up to four rides plus leaf work.
- **The not-found policy is hand-written per shuttle** (`FIX_TARGET`), and two of those are
  suspected wrong. Reading the code also turned up a swapped argument pair in the allocation
  map's `ctr_alcmap_select0` (confirmed by reading: `SelectForwardShuttle(rank, symbol, op)` is
  called as `(level, rank, op)`), a run-count shuttle returning a length as a position, a
  backward sum search that does not reduce its target, and a backward driver branch that does not
  update its end path. The model-based tests of item 1 confirmed all of them; they are fixed (see
  "Model and oracle").


## One tree

The prototypes BT, BTSS and BTFL exist because the old metaprogramming made a branch on the
number of streams a separate template specialization: streams were nested type lists, so the
single-stream case got its own set of classes. In the new base the number of streams is data in
the layout table (step 3 already adds the structure stream only for two or more data streams), so
there is one tree, and the single-stream case is handled inside it:

- position translation between streams is the identity with one stream (`select(stream 0, k)`
  is `k`, `rank(p, stream 0)` is `p`), and `if constexpr (layout.has_structure_stream())`
  compiles the symbol-sequence access away;
- updates translate a structure position into per-stream positions and update the symbol
  sequence only when it exists;
- the iterator keeps one position per stream, an array whose size the layout gives.

Merging the prototypes into this one core is the first part of step 6, before rides: rides and
the new iterators are then written once. Code of the prototypes that no container uses is not
carried over (step 5 deletes it). Done; see "One tree: done" at the end.


## The model

A ride is described by:

- **Measures.** A measure names a column by its path in the layout table (stream, substream,
  column; or a symbol class of the structure stream: `count(symbol 1)`, `count(symbols < 2)`) and
  an aggregate kind (SUM, MAX, COUNT). The layout says which measures branches index; a ride may
  only use those.
- **The guide.** One measure and a predicate on its accumulated prefix. The predicate is from a
  small set with a known lowering to packed-struct primitives:

  | predicate | branch | leaf |
  |---|---|---|
  | SUM prefix `>=` / `>` target, forward or backward | `findForward` / `findGE/GTBackward` | same, or size arithmetic |
  | MAX `>=` / `>` key | `find_fw_ge/gt` | same |
  | symbol count reaches rank | `find_for_select_fw/bw` | `select_fw/bw` |
  | none (leftmost or rightmost descent) | first or last child | first or last position |

  A predicate outside the set (a lambda over measure values) is allowed and lowers to a loop over
  children and elements: correct and slower. A predicate over two measures at once (the
  allocation map's Count) is such a lambda until branches get a primitive for it.
- **Side accumulators.** Any list of other measures, possibly of other streams. In each branch,
  after the guide picks child `i`, the ride adds each side measure over `[start, i)` of the same
  node; in the final leaf it adds the prefix up to the found position (`sum(col, pos)`,
  `rank(pos, symbol, op)`). The nodes are already read, so the extra cost is a column read per
  node and per side measure. The result carries all of them.
- **Start.** From the root; from an iterator's position forward or backward (finger search:
  climb while not found, then descend); or the prefix at an iterator's path (no search). The
  check that the guide supports the start mode is static: MAX structs have no start-relative
  search, so a MAX guide from a position is a compile error naming the measure.
- **Not found.** Derived from the monoid, not written: forward clamps to the last child and
  subtracts its measure for SUM (nothing for MAX), backward clamps to the first child. This
  replaces every `FIX_TARGET`.
- **Result.** Leaf position, leaf size, before-start and after-end, the found flag, the exact
  match flag where the predicate has one (MAX `>=` finds the first key not less than `k`; the API
  asks whether it equals `k`), and the side accumulators. A per-container hook loads leaf data at
  the position (a map's key and value views).

Two compositions, both needed by BTFL:

- **Stream translation.** `select(stream s, ordinal k)` gives the structure position of the k-th
  element of data stream `s`; `rank(structure position, stream s)` gives the ordinal back. In a
  leaf they are leaf operations on the symbol sequence; across the tree they are rides guided by
  a symbol count. Combined with side accumulators, "go to the next key and count the values on
  the way" is one ride: guide `count(symbol 0) reaches 1` from the key's structure position, side
  accumulators `count(symbol 1)` (the number of values) and the size prefix of stream 1 (the
  first value's ordinal). Multimap `values_chunk` becomes this one ride.
- **Sequences of rides.** A ride's result feeds the next ride's start or target. `rank(start,
  end)` is a descent to `start` with a side accumulator, then a forward ride to `end` from there.
  The sequence is still a value, so the compiler sees all of it.

The iterator state changes with this: it keeps the prefixes its ride accumulated (at least the
position in every stream), so `entry_offset()` and friends become reads, not rides. A leaf scan
carries those prefixes from leaf to leaf by adding the leaf's sizes.


## The query contract of packed structs

The lowering table is also the specification of the packed structs' query API: every
combination of aggregate kind, predicate, direction and start mode that rides offer needs one
primitive, in branches and in leaves. It becomes a concept per aggregate kind (SUM, MAX, COUNT of
symbols) with uniform signatures:

- search from a start position, forward and backward, with the target already reduced by the
  accumulated prefix, returning the position and the prefix it passed;
- the prefix of a column over `[start, end)` (side accumulators, uptree prefixes);
- the total of a column (root aggregates).

A ride's checker then asks whether the struct of each measure's column satisfies the concept
the ride needs, and an error names the missing operation and the column. Each gap the inventory
found is either an operation to write or a limit the checker states:

- MAX structs search only forward from the start of the node: no start position, no backward
  search (so MAX guides are root-only today);
- branches have no run-length primitive (the allocation map's Count loops over children);
- leaf `select_bw` lacks `EQ_NLT`, which the branch counterpart has;
- the range prefix is `sum(col, start, end)` in SUM buffers but `sum_for_rank` or `rank` in
  symbol structs, with different argument orders;
- `PackedEmptyStruct` answers only `access`, and no ride may target it.

The concepts and their tests come with item 2 of the scope below; filling the gaps is part of
the same item where a ride needs it.


## In C++

Descriptions are constexpr values, written by containers (and later by clients):

```cpp
constexpr Ride next_key_with_values = ride({
    .start  = from_position(forward),
    .guide  = reaches(count(structure, symbol(0)), 1),
    .also   = { count(structure, symbol(1)), size(stream(1)) },
    .result = position | accumulated,
});
```

A consteval checker reads the container's layout (from step 3) and the description and reports,
in the description's terms, an unknown path, a measure branches do not index, a predicate with no
lowering for the measure's aggregate, a start mode the guide cannot do. As elsewhere in this
rework, the checker is an ordinary constexpr function on plain data with a run-time test, and its
errors are exceptions at compile time.

The compiled ride is one generic driver specialized by the description: the layout gives the
branch and leaf columns of every measure, the predicate gives the primitive, the start mode gives
the climb and descent. The four drivers and eleven shuttle classes become instances of it.
Virtual calls in the ride go away; the container-level API stays type-erased where it is now.

Three things make rides debuggable:

1. **An interpreter.** The same description runs on a model of the tree: one `std::vector` per
   stream and the symbol sequence as a vector of symbols. Model-based tests run random rides on
   random trees and compare the compiled ride with the interpreter, result by result, including
   side accumulators. This is also the oracle for the suspected bugs above: the current shuttles
   are checked against it before they are replaced.
2. **`describe(ride)`**: the description, its lowering per node level (which column, which
   primitive), as text, with golden tests.
3. **A trace mode.** A ride built with tracing records per node: the child range searched, the
   child chosen, the guide and side accumulators before and after. The trace of a compiled ride
   and of the interpreter are compared step by step when results differ.


## Requirements that keep later optimizations open

Fusing several measures into one ride saves little when block lookups are cached; its value is
that a walk described as a whole allows later work that hand-written shuttles do not:

- several rides with a shared path prefix done as one (batched lookups of nearby keys);
- prefetching the next block while the current node is processed (asynchronous descent for disk
  stores), since the walk is known before it starts;
- guide and side measures of one node computed in one vectorized pass;
- a ride shipped over HRPC to where the blocks are, returning only the result.

So: a ride is fully described before it starts, has no hidden side effects on the tree, and its
per-node work depends only on the node and the ride's accumulated state.


## Scope for this cycle

In:

0. One tree: the BT, BTSS and BTFL prototypes merged, one stream as the special case.
1. The model tree, the interpreter, and model-based tests of the current shuttles (they find or
   clear the suspected bugs; each confirmed bug is fixed with its test).
2. Measures, the guide predicates of the table, side accumulators, the four start modes, the
   derived not-found policy, the result and the per-container finish hook.
3. Stream translation and sequences of rides.
4. The iterator state with prefixes; `entry_offset()` without a ride.
5. Every existing shuttle reimplemented as a ride, the old classes removed.
6. The BTFL showcase: Multimap `values_chunk` in one ride, `remove(key)` and `upsert` without
   the extra ride for the key's end, `Sequence::rank(start, end)` in two rides, `select` with the
   position as a side accumulator.
7. A leaf-scan combinator with carried prefixes and early exit (store scans, set and sequence
   `read_to`, allocation map scans without the per-leaf root ride).

Later: writes during a walk (the allocation map's per-leaf updates), walks driven by an external
sorted list, a zip of two trees, two-target descent for range removal, full-tree visitors (check,
clone), and rides written by clients through a public header. The structural updates (insert,
remove, split, merge) stay hand-written; rides produce the multi-stream positions they consume.

Order: step 6 of the metaprogramming rework, after step 5. Item 1 first, since it needs only
the current code and protects everything after it; then item 0, checked by item 1's model-based
tests through the containers' API; then items 2 to 7.


## Model and oracle

Item 1, done on branch `rides/model`, 2026-11-29.

The model is `containers/include/memoria/prototypes/bt/rides/model.hpp` (namespace
`memoria::bt::rides::model`). It sits where the rides go: they are walks over the one tree of
`prototypes/bt`, and the interpreter of item 2 runs their descriptions on this data. The header
needs nothing of Memoria but `SeqOpType`. It holds a container's content as plain data: a
`std::vector` per data stream; for Multimap (`MultimapModel`) the structure stream as a vector of
symbols, 0 for a key and 1 for each of its values; for the allocation map
(`AllocationMapModel`) the bitmap as a vector of bits per level, each bit the OR of the two
below. Its reference queries are linear and obvious: `find_ge`, `skip_fw` and `skip_bw`, `rank`,
`select_fw` and `select_bw` for every `SeqOpType` (`EQ_NLT` forward only, as in the leaves), the
run length `count_fw`; for Multimap the key's structure position, its values window, `upsert`
and `remove`; for the allocation map `rank`, `select0`, the free run of a level,
`find_unallocated`, the units `scan` reports, the mismatches `compare_with` reports, and, given
where the leaves end (the shape of the tree is not part of the model), `count_leaves` and
`populate_allocation_pool`. `tests/model/model_queries_test.cpp` checks them on small inputs.

The tests are `tests/model` (`memoria_model_tests`, ctest label `model`, 16 tests): Map<BigInt,
BigInt>, Set<Varchar>, Vector<UTinyInt>, Multimap<UBigInt, UBigInt>, Sequence<4> and
AllocationMap, each in the memory store (1 KiB nodes, 2 KiB for Sequence and Multimap) and in
the SWMR store (CowLite, its own block size), each on a tree of three levels or more (checked).
A run does random inserts, removals, bulk appends, upserts, bit updates and commits with reopen,
mirrors each on the model, and after each step asks a few random queries: find, seek,
`next(n)` and `prev(n)` within a leaf, across a few and across many, `entry_offset`,
`chunk_offset`, rank and select from the root and from a position, `rank(start, end)`, `read`,
`read_to`, a key's values chunk walked and positioned, and for the allocation map
`get_allocation_status`, `check_allocated`, `rank`, `unallocated`, `count_fw()`,
`find_unallocated` at every level, `scan`, `count_leaves`; `allocate`,
`populate_allocation_pool` (against a copy of the pool) and `compare_with` of two maps with
different leaves are steps. Every 50 steps a full check walks the leaves forward and back
against the model and runs the container's `check()`. The suite takes about 20 s on `dev`.

The tests were reworked later to aim at the tree's boundaries instead of running long (branch
`tests/model-aim`, `tests/model/README.md`): positions, distances, ranks and ranges at node
boundaries read from the real shape, operations that split, merge, empty and regrow the tree, a
local check of the touched leaves and paths after each operation, full checks at steps 1, 2, 4,
..., and a reduction of a failing run to a short list of operations that replays. The rest of
this section describes the first version.

A failure is an exception with the test, the seed, the step, its operation and the twelve
before, and the line that repeats it. The environment sets a run: `MEMORIA_MODEL_SEED` (default
fixed per test), `MEMORIA_MODEL_RUNS` (seeds SEED, SEED + 1, ...), `MEMORIA_MODEL_SCALE` (steps
and sizes), `MEMORIA_MODEL_FULL_EVERY`, `MEMORIA_MODEL_BLOCK` (node size in the memory store, 0
for the store's) and `MEMORIA_MODEL_VERBOSE=1` (each step as it starts, for a failure that
aborts). A long run:

```
MEMORIA_MODEL_SCALE=10 MEMORIA_MODEL_RUNS=20 MEMORIA_MODEL_SEED=$RANDOM \
    build/dev/tests/model/memoria_model_tests
```

The suspected bugs of "What the inventory found", each confirmed by a failing test and fixed in
its own commit:

- `ctr_alcmap_select0` with swapped arguments: confirmed. `populate_allocation_pool(level)` for
  level > 0 started at the wrong leaf and could report nothing to add while free blocks of the
  level were there. The SWMR stores refill their pool this way for blocks larger than 4 KiB; such
  refills now find those blocks, where before the allocation could fail with "No free space".
- CountForwardShuttle returning a run length as a position, and its `FIX_TARGET` subtracting the
  child at `start`: both confirmed (`count_fw()` from inside a leaf, and a free run to the end of
  the map).
- CountForwardShuttle only at level 0 while `find_unallocated` pushes pieces at `level`:
  confirmed, with a second unit error in the select from a position; `find_unallocated` now
  counts and selects in units of the level. No store calls it.
- The backward sum search not reducing its target: confirmed, `prev(n)` that leaves the leaf
  landed too far back, mostly before the start.
- `ctr_ride_bw` not updating its end path in one descending branch: confirmed, `prev(n)` past
  the start in a tree of three levels gave an iterator whose `chunk_offset()` panicked.
- The OLTP eviction scan's `break`: confirmed by a unit test of the scan, now a function of its
  own (`oltp/eviction_queue_scan.hpp`); the store itself is still only compiled.

Found on the way, fixed with their tests: `AllocationMap::rank(level, pos)` for level > 0 counted
in the wrong units; `scan()` shifted every leaf's report by the leaf's first free bit;
`Set::read_to` copied from the start of the leaf (and `OSpan::subspan` had never compiled);
Multimap `upsert` of a present key inserted after the next key when both were in one leaf; a
merge with a sibling of an older snapshot took it with `as_mutable()`, which fails in a
committed container; `remove(from, to)` in a committed container updated nodes of an older
snapshot (a PANIC), which Multimap's `upsert` and `remove(key)` also hit; a removal from the
middle of a full sequence leaf asserted room it did not have (it now splits the leaf).

Found and not fixed: `Sequence::insert` with 1 KiB nodes can overflow a branch node (PANIC
"packed allocator is out of space"), so the tests use 2 KiB nodes for the sequence; `select` with
`EQ_NLT` that finds nothing panics in the clamp (`sum_for_rank` has no `EQ_NLT`; fixed in item
2, see "Item 2: done"); the keys chunk of a Multimap leaf
that holds only values is "after the end", so a walk over the keys with `next_chunk()` must go on
past it; `Vector::read_to` does nothing.


## One tree: done

Item 0, done on branch `rides/one-tree`, 2026-11-29.

There is one prototype, `containers/include/memoria/prototypes/bt`. The directories `bt_ss` and
`bt_fl` are gone. The number of streams is data: `Layout::DataStreams` is the table's count of
data streams, and `Layout::HasStructureStream` is `factory::has_structure_stream(table)`, a
constexpr function on the plain table (`factory/layout_plain.hpp`), with a run-time test in
`factory_layout_test.cpp`. Code that differs with one stream branches on it with `if constexpr`.
Before, `Layout::DataStreams` was `Streams - 1`, which is 0 for one stream; nothing read it there.

What moved where:

- The iterator state. `bt::BlockIterState` (`bt/bt_iterator.hpp`) replaces
  `BlockIterStateBase`, `btss::IterStatePart` and `btfl::IterStatePart`. It keeps the leaf
  position in every stream, an array of the layout's size. A chunk iterator sets the position
  of its own stream with `iter_set_leaf_position(pos, stream)`. With a structure stream the
  state then sets the other streams through the leaf's symbol sequence: the place of the
  element in the structure stream (`select_fw_eq`), and for each other data stream the number
  of its elements before it (`rank_eq`). With one stream it only stores the position.
  `iter_leaf_positions()` reads all of them. This replaces the Multimap chunks' virtual
  `iter_leafrank()`, which did the same translation on demand, and the no-op
  `iter_finish_update()`. The chunk iterators read their position with `leaf_pos()`; the skip
  shuttles read the position of their own stream.
- The batch input. `bt::CtrBatchInputProvider` (`bt/bt_batch_input.hpp`) replaces
  `btss::BTSSCtrBatchInputProvider` (fixed and variable leaves) and
  `btfl::CtrBatchInputProvider` (variable leaves). It counts positions per data stream. With one
  stream the rank of n buffered entries is n and there is no symbol sequence to fill. Fixed
  leaves have one stream and take the leaf's capacity, as before. The free-space thresholds of
  the old providers stay: 0.05 for one stream, 0.1 with a structure stream; the shapes of the
  test trees depend on them.
- The parts. `size()` and `ctr_size()` are in `bt::FindPart` (the size of data stream 0, which
  is also Multimap's size; Multimap's and Vector's copies are gone). `ctr_get_leaf_node_capacity`
  is in `bt::LeafFixedPart`. `ctr_insert_entry`, `ctr_update_entry2` and `ctr_insert_batch` are
  in `bt::InsertPart`. `ctr_is_at_the_end` and `split_leaf_in_a_half` are in
  `bt::LeafWCommonPart`. `ctr_remove`, `ctr_remove_from`, `ctr_remove_up_to`, `ctr_remove_entry`
  and `ctr_remove_range` are in `bt::RemoveBatchPart`. The functions that need one stream say so
  in their declaration (a requires-clause, or a `static_assert` in a template). The structure
  stream check of `btfl::ChecksPart` is in `bt::ChecksPart::ctr_check_content`.
- The structure stream chunk. `BTFLStructureChunkImpl` is `bt::StructureChunkImpl` in
  `bt/bt_structure_chunk.hpp`.
- The adaptors. `btss::ReadApi`, `btss::WriteApi`, `btfl::ReadApi` and `btfl::WriteApi` are
  gone. Their only member was `dump_leafs`, a no-op in every prototype; it is a no-op in
  `bt::ReadApi`. The containers' adaptors derive from the B-tree's directly.
- The factory. The candidate parts are the B-tree's (`bt_parts`, through `TreeParts<Ctx>` in
  `bt_factory.hpp`) and the spec's. `Prototype`, `prototype_of()`, `ContainerSpec::prototype`
  and `PrototypeParts` are gone.

Deleted besides the prototype directories: the empty parts `bt::UpdatePart`,
`bt::LeafRCommonPart`, `bt::NoCoWOpsRPart`, `bt::WalkWPart`, `bt::LeafVariablePart` and
`btss::LeafVariablePart`; `btfl::MiscPart` (only `dump_leafs`); the empty headers
`btss_names.hpp`, `btfl_names.hpp`, `btfl_structure_shuttles.hpp` and
`btfl_iovector_tools.hpp`; unused counters of the batch input providers (`totals_`,
`total_symbols_`, `orphan_splits_`, `split_watcher_`) and the run buffers of the structure chunk,
which nothing filled. In all, the prototypes and containers lost about 1,900 lines.

Behavior: what the containers do is the same, with one exception. `ctr_insert_batch` is one
function for any number of streams, and it leaves the iterator at the end of the inserted data
in every stream with its caches reset; for Multimap the old version left the iterator as it was.
Multimap's API drops that iterator. `ctr_reserve_for_update` found the stream count through a
static member of a prototype part (`MyType::Streams`); it reads the layout now, with the same
values.

Golden files: only `describe.txt` changed. Its spec line gives the data streams (`1 data stream`,
`2 data streams and the structure stream`) instead of the prototype, the parts lists have the
merged parts and not the deleted ones, and the adaptor chains have no prototype level
(`memoria::map::ReadApi over memoria::bt::ReadApi`). `typehash.txt`, `layouts.txt`,
`ctrtf.txt`, `profiles.txt` and the MBT outputs are unchanged: the nodes, their layouts and the
type hashes do not depend on the prototype. `factory_parts_test.cpp` checks the override rule on
`alcmap::LeafLayoutPart` now, since `btfl::ChecksPart` is gone.

What stays for later:

- The instantiation macros `MMA_INSTANTIATE_CTR_BTSS` and `MMA_INSTANTIATE_CTR_BTFL`
  (`api/common/ctr_api.hpp`, identical) and the factory names `BTSS` and `BTFL` of the
  generator's container kinds (`generator/registry.hpp`), which MBT writes into the generated
  files and its golden outputs. They are part of the API and the generator, not of the tree.
  The include shims `core/container/ctr_impl_btss.hpp` and `ctr_impl_btfl.hpp` stay with them.
- The API headers `ctr_api_btss.hpp`, `ctr_api_btfl.hpp` and `ctr_input_btss.hpp`
  (containers-api): the container-level API is unchanged by this item.
- The shuttles and the ride drivers are unchanged; items 2 to 5 replace them. Multimap's batch
  insert and range removal read the iterator's positions in all streams; no ride reads them yet.
- The stale `size_` of a chunk after an insert: `iter_reset_caches()` of the Map, Set and
  Multimap chunks compares the position with the leaf size of the ride before the insert (read,
  not run). The iterator state of item 4 replaces it.


## Item 2: done

Item 2, the rides core, on branch `rides/core`, 2026-11-29.

A ride is a constexpr value checked against the container's layout at compile time. One generic
driver runs it on real nodes, and the interpreter runs it on the model. Both record the same
trace. The current shuttles and drivers are unchanged; item 5 moves the containers onto rides.

### Files

All in `containers/include/memoria/prototypes/bt/rides/` (namespace `memoria::bt::rides`):

- `coords.hpp`: the typed coordinates.
- `ride.hpp`: the description (`Measure`, `Guide`, `Start`, `Ride`, `CustomRide`) and its text.
  Plain C++, no Memoria header besides `SeqOpType`.
- `check.hpp`: `StructCaps`, `check()`, `describe()`, on plain tables. No reflection.
- `pkd_query.hpp`: the query contract of packed structs, its adaptors and concepts, and
  `caps_of<SO>()`.
- `caps.hpp`: the edge from types to plain data. `LayoutCaps<Layout>` holds the caps of every leaf
  and branch struct, with names by reflection. `checked<Layout>(ride)` runs `check()` at compile
  time and throws the messages as `std::meta::exception`.
- `result.hpp`: `Result`, `Accumulated`, `TraceStep`, their text, `trace_diff()`.
- `walk.hpp`: the walk of a ride over a walker: start modes, climb, descent, not-found policy.
- `driver.hpp`: the walker of real nodes and `run<ride>(ctr, start, target, trace, finish)`.
- `interpreter.hpp`: `ModelTree`, `Content`, the walker of the model and `interpret()`.
- `shape.hpp`: `tree_shape(ctr)`, the shape of a real tree for the interpreter, and
  `child_indexes()`.
- `standard.hpp`: the rides of the current shuttles as descriptions.

Tests: `tests/unit/rides_coords_test.cpp`, `rides_check_test.cpp` and `rides_interpreter_test.cpp`
(ctest `unit.rides: ...`); `tests/rides` (`rides.errors.none` and `rides.errors.1` to `.7`, label
`rides`); `tests/model/rides_model_test.cpp` (`model.rides.*`, 8 tests); `tests/golden/rides.txt`
(compared by `golden.types`).

### Typed coordinates

`coords.hpp` has one type per kind of number: `StreamPos<S>` (a position in stream S of the
layout; the structure stream is a stream like the others, so its positions have a type of their
own), `Count`, `Rank`, `Level`, `UnitPos` and `UnitCount`. The last two are positions and counts in
units of an allocation map level, and they carry their level. A value is made with an explicit
constructor and read with `value()`. A position plus a count is a position, two positions of one
stream give a count, ranks add up. Nothing else compiles. The conversions are functions:
`units_at()` (the unit that holds a level-0 bit), `units_from()` (the first unit that starts at
or after it), `level0()`, `units_in()`, and the rides' rank and select. Two units of different
levels in one operation fail an assertion, since a level is known at run time only. Every type is
a trivially copyable struct of one or two integers.

The typed boundary:

- typed: the rides, the query adaptors (a COUNT search takes and returns a `Rank`), the
  allocation map's sparse object (`rank(UnitPos)`, `select0(UnitPos, Rank)`,
  `count_free(UnitPos)`, `units(Level)`, `total(Level)`), `CountForwardShuttle`,
  `AlcMapRankShuttle`, `ctr_alcmap_select0(Level, Rank)`, the chunk's `iter_rank`,
  `iter_select_fw`, `iter_count_fw` and `iter_level0_pos`, and `find_unallocated` with
  `push_pieces`;
- raw integers: the container API (`ICtrApi`, the chunk's virtual `rank`, `select_fw`,
  `count_fw`, `level0_pos`), the other shuttles, and the results of the generic driver
  (`Result::leaf_pos`, the accumulators). The driver accumulates measures of every kind, so it
  keeps them as `uint64_t` and converts at the adaptors.

The allocation map bugs of item 1 do not compile now: `select0` with the level and the rank
swapped, a level-0 position passed where the leaf counts units, a run length (a `UnitCount`)
stored as a position. `rides_coords_test.cpp` checks the conversions that must not compile and the
typed queries of the leaf.

### The query contract

`pkd::Query<SO>` adapts a packed struct's sparse object to one set of signatures per aggregate
kind, the same in branches and in leaves:

- SUM: `sum_search_fw` and `sum_search_bw (so, column, start, target, gt)`, `sum_prefix (so,
  column, start, end)`, `sum_total`, `sum_element`;
- MAX: `max_search (so, column, key, gt)` from the first position of the node, `max_element`;
- COUNT: `count_search_fw` and `count_search_bw (so, symbol, start, rank, op)`, `count_prefix`,
  `count_total`, `count_element`.

A search starts at `start`, inclusive, with the target already reduced by what the ride has
accumulated. It returns the position found and the measure passed, the position excluded. Not
found forward is `size()` with the measure of `[start, size)`. Not found backward is `npos` with
the measure of `[0, start]`.

The adaptors are `SumBufferQuery` (the SUM `PackedDataTypeBuffer`; in branches it also holds the
symbol counts, so it answers SUM and COUNT), `MaxBufferQuery` (the MAX buffer and the optional
buffer of Multimap branches), `SizedQuery` (`PackedSizedStruct`, whose searches and prefixes are
position arithmetic), `SymbolsQuery` (`PkdSSRLESeq`), `AllocMapQuery` (`PkdAllocationMap`),
`EmptyQuery` (`PackedEmptyStruct`, nothing), `UnorderedQuery` and `NoQuery`. One concept per
operation (`SumSearchFw`, `CountSearchBw` and so on) says what an adaptor defines; `SumStruct`,
`MaxStruct` and `CountStruct` are the minimum of each kind. `caps_of<SO>()` turns them into the
bits of `StructCaps`, which the checker reads, so a missing operation is reported with the measure
and the struct: `count(stream 0, substream 1, symbol 2): the leaf struct
memoria::PkdAllocationMap<...> (allocation map) has no search_bw for COUNT`.

Gaps filled: `PkdSSRLESeq::select_bw` has `EQ_NLT`, the mirror of the forward one and of the
branch's. The branch's backward `EQ_NLT` returned "not found" when the symbol itself was missing
and a smaller one was there; it now returns the smaller one. The allocation map's leaf has its
typed queries.

Limits the checker states:

- MAX structs search from the first child only, with nothing from a start position and nothing
  backward. A MAX guide starts from the root.
- `PkdAllocationMap` has no backward select and no per-element access, so it takes no backward
  guide and no custom predicate.
- Leaf symbol sequences have no SUM search: a guide over symbol counts is COUNT.
- A symbol class other than EQ adds columns from 0 of the branch struct, so that struct must hold
  exactly the symbols.
- `EQ_NLT` is a guide class only, not a side accumulator, and lowers to the packed structs'
  `EQ_NLT`, which stops at the rank-th smaller symbol. The model stops at the first one. The two
  agree at rank 0 only. `standard::select_eq_nlt` is the model's definition as a custom predicate
  over two measures, right at any rank.
- A side accumulator is in the stream of the ride's positions. Measures of other streams need the
  stream translation of item 3.
- Branches have no run-length primitive; the allocation map's Count is still the old shuttle.

### Descriptions

A measure is `size(stream(s))`, `sum(path(s, sub, col))`, `max(path(...))`, `count(path(s, sub),
symbol(k))` or `count(path, symbols(op, k))`, `count(structure, symbol(k))`, or `free_units(path,
level)`. The guide is `ge` or `gt` (SUM and MAX), `reaches` (COUNT: the symbol number `rank`,
from 0), `leftmost`, `rightmost`, or `custom(label, m1, m2)`. A custom guide lowers to a loop over
children and elements; `ride(r, pred)` makes a `CustomRide` that carries the predicate, so the
description is complete before the ride starts. The start is `from_root`, `from_position(forward)`,
`from_position(backward)` or `uptree_prefix`. A ride has up to four side accumulators. The
guide's target (a key, a sum, a rank) is an argument of the run, not part of the description;
this differs from the sketch in "In C++".

The result holds the leaf position and size in the ride's stream, `found`, `exact` (MAX: the key
there equals the target), `before_start`, `after_end`, and the accumulated guide and side measures.
From the root they are prefixes. From a position they are what the ride passed: forward
`[start, found)`, backward `(found, start]`. Uptree they are the prefix before the position. The
finish hook of `run()` is called with the final leaf and the result; the Map test reads the key
there.

The not-found policy comes from the monoid. A forward search that fails in the root, or from a
position in every node up to the root, has accumulated everything from the start to the end. The
ride then ends at the end of the last leaf, after the end. Clamping to the last child and
subtracting its measure at every level leads to the same place; the walk goes there directly.
Backward is the same before the start. A descent into a child its parent found clamps and
subtracts if it fails, which consistent aggregates never cause.

### The checker and describe

`check(layout, caps, ride)` returns one message per problem, prefixed with the ride's name:

- an unknown path (stream, substream, column or symbol);
- a measure branches do not index (an unindexed leaf struct over `PackedEmptyStruct`);
- a measure of the wrong aggregate for its column;
- a predicate with no lowering for the aggregate;
- a struct without an operation the guide or a side accumulator needs;
- a start mode the guide cannot do;
- a side accumulator that is MAX, `EQ_NLT`, or in another stream.

It is a template over the tables. `rides_check_test.cpp` runs it at run time on copies of the
compiler's tables, also changed ones, and checks every message. `checked<Layout>()` runs it at
compile time, and `run()` asserts it, so a ride that does not fit its container does not compile
and the messages are the error. `tests/rides` compiles seven bad rides and matches the messages.

`describe(ride)` prints the description and, for every measure, the branch struct and column and
the leaf struct and column with their primitive, then the not-found policy and any problems.
`tests/golden/rides.txt` holds it for the standard rides on Map, Sequence, AllocationMap and
Multimap (CowLiteProfile). It is a new golden file; the others did not change.

### Driver, interpreter, trace

`run<ride>()` is the walk over `CompiledWalker`. What a node step needs is static: the measure's
leaf and branch paths from `Paths<Layout>`, the column, the adaptor, the direction. A step is a
node functor dispatched by node type, as every node access of the B-tree is; the ride has no
virtual call. It only reads nodes, and its work per node depends on the node and the accumulated
measures.

`interpret()` is the same walk over `ModelWalker`. Its input is the tree's shape (`ModelTree`,
which elements of each stream every node covers, from `tree_shape()` of the real tree) and the
content (`Content`, the measure of an element, from the item 1 model). It never reads an
aggregate. A child's measure is a sum over its elements (prefix sums per measure, built on first
use), and a node's search is a loop with the predicate's definition. For `EQ_NLT` it computes what
the packed structs compute.

Both walkers record a `TraceStep` per node: the level, whether the ride climbs, the range searched,
the child or position chosen, found or not, and the accumulators before and after. `trace_diff()`
names the first step where two traces differ. Sharing the walk means the comparison checks the
node steps, the primitives and the adaptors; the walk itself is checked by the reference queries.

### Rides and tests on real containers

`standard.hpp` has `find_ge` and `find_gt` (MAX, with the position as a side accumulator),
`find_sum_ge` and `seek` (SUM on the size), `skip_fw`, `skip_bw`, `select`, `select_fw` and
`select_bw` (every class and `EQ_NLT`, with the position), `rank_uptree` (the uptree prefix of a
class and the position), `seek_rank` (a descent with two class counts as side accumulators),
`skip_fw_count` (a skip that counts a class on the way), `select_eq_nlt` (custom), `select0` and
`seek_free_units` (the allocation map, by level), `next_key_with_values` (Multimap: from a key's
structure position to the next key, with its values and the structure positions passed), and
`end` (rightmost, with the size).

`rides_model_test.cpp` runs them at random on Map<BigInt, BigInt>, Sequence<4>, AllocationMap and
Multimap<UBigInt, UBigInt>, in the memory store (CowProfile) and the SWMR store (CowLiteProfile),
on trees of three levels or more (checked). Between rounds the trees change: appends, removals,
inserts, bit updates, commits. Every ride runs compiled and interpreted, each with a trace. The
results must be equal field by field and the traces step by step, and both must agree with the
item 1 reference queries (`find_ge`, `skip_fw`, `skip_bw`, `select_fw`, `select_bw`, `rank`,
`select0`, `values_window`), side accumulators included. An off-by-one planted in `SizedQuery`
failed the Map test at once, with both traces in the message.

### Bugs

Fixed, with its test: `select` with `EQ_NLT` that finds nothing panicked in the shuttles' clamp,
which called `sum_for_rank(EQ_NLT)`. The clamp now subtracts the symbol's own count, which is what
the ride accumulated. `model.sequence.*` selects `EQ_NLT` of symbol 0 past its last occurrence,
and `EQ_NLT` at rank 0 without the guard it had.

Fixed as a gap of the contract: the branch's backward `EQ_NLT` (above).

Not fixed, outside what item 2 touches: `Sequence::insert` with 1 KiB nodes can overflow a branch
node. The tests keep 2 KiB nodes for sequences.

### What stays for later

- The containers' operations still use the shuttles; item 5 moves them onto the standard rides.
- Stream translation (side measures of another stream) and sequences of rides are item 3.
- The iterator keeps no prefixes yet (item 4); a ride's result has them.
- A run-length primitive for branches, so that the allocation map's Count can be a guide.
- `EQ_NLT` as the model defines it, in the packed structs.


## Item 3: done

Item 3, stream translation and sequences of rides, on branch `rides/streams`, 2026-11-29.

### Side accumulators of other streams

A side accumulator may be in another stream than the ride's positions. Branches need nothing new:
a branch entry holds the aggregates of every stream, so a side measure adds its children as before.
In a leaf the range the ride passed is translated through the structure stream's symbol sequence.
A position p of data stream s is the structure position of its element number p (select of symbol
s), or the leaf's structure size when p is the stream's size. A structure position P gives the
elements of stream t before it (rank of symbol t).

The elements of stream t that a ride passes in a leaf are those between its start and its end in
structure order. Forward, that is from just before the start element to just before the element
found. Backward, it is from just after the element found to just after the start element. A ride
that comes into a leaf from its parent starts at the leaf's edge. So the walk now tells the leaf
step whether it entered the leaf or climbed from a position in it (`leaf_step(..., entered, ...)`
in `walk.hpp`). The compiled walker (`driver.hpp`) and the model walker (`interpreter.hpp`) do the
same translation: the first with the symbol sequence's `select_fw` and `rank`, the second with
prefix sums over the content's structure symbols (`model_to_structure`, `model_structure_rank`).

The checker drops the limit of item 2. It checks instead that the structure stream's leaf symbols
answer what the translation needs: a COUNT search when the ride's positions are in a data stream,
a COUNT prefix when the side's stream is a data stream. A guide still reads one stream, since a
leaf position is in one stream. `describe()` prints the translation as an extra leaf line.

### Stream translation

`translate.hpp` has four typed functions:

- `select<S>(ctr, StreamPos<S> k)` returns the `StructurePos` of element k of data stream S, or
  the structure size when the stream has k elements or fewer;
- `rank<S>(ctr, StructurePos p)` returns the `StreamPos<S>` of the elements of stream S before p;
- `leaf_select<Ctx>(leaf, StreamPos<S>)` and `leaf_rank<Ctx, S>(leaf, StructurePos)` do the same
  inside one leaf, on its symbol sequence.

Across the tree they are rides: `standard::select_in<S>` is guided by the count of symbol S with
the structure size as a side accumulator; `standard::rank_in<S>` is guided by the structure size
with the size of stream S as a side accumulator, translated in the final leaf. `StructurePos<Ctx>`
is `StreamPos` of the structure stream's index. With one data stream it is `StreamPos<0>`, and the
four functions are the identity with no ride (`if constexpr` on `HasStructureStream`). A position
of a data stream and a structure position do not convert into each other except through them.

### Sequences of rides

A `RideSequence` (`sequence.hpp`) is a constexpr value of up to four steps. A step is a pointer to
a named constexpr `Ride` and a target link. The start of a step follows from its ride: from the
root; at the caller's position for step 0; otherwise where the step before ended, in its final
leaf. When the two rides' streams differ, that position is translated in the leaf: the position of
the next element of the new stream at or after the old one. The target of a step is the run's
argument for it (`argument()`), the argument minus the guide the step before accumulated
(`argument_minus_guide()`, an absolute target made relative to where the step before ended), or a
side accumulator of the step before plus the argument (`side_plus_argument(k)`). The builder is
`ride_sequence()`: the names `Sequence` and `sequence` are taken by the container and its
namespace. The steps end at the first one without a target link. A null ride pointer cannot mark
the end: under UBSan's null checks, comparing the address of an inline variable template with
null is not a constant expression, which the asan build showed.

`check()` checks a sequence as a whole: each ride, with its messages prefixed by the step, and how
the steps connect. It reports an empty sequence, a step after an empty one, a step 0 whose target
comes from a step before it, a target from the guide of a step whose guide accumulates nothing, a
side accumulator the step before does not have, a number fed into a MAX guide (which takes a key),
a step that takes nothing from the step before (from the root with an argument target), and a
start whose translation the structure symbols cannot do. `checked<Layout>()` runs it at compile
time, and `run_sequence()` asserts it. `describe()` prints every step's start, target and ride.

`run_sequence<SQ>(ctr, start, args, trace)` runs the steps with `run<ride>()`, one argument per
step in a tuple, and returns every step's `Result` and the last path. `interpret(tree, content,
sequence, start, args, trace)` runs the same steps on the model. A `SequenceTrace` holds one trace
per step; `sequence_trace_diff()` names the first step and node where two differ.

Two standard sequences:

- `rank_range<Symbol, Op>` is `Sequence::rank(start, end)` as two rides: `seek_rank` descends to
  `start` and counts the class, then `skip_fw_count` skips `end - start` elements from there and
  counts the class again. The rank of the range is the second step's side accumulator.
- `values_window` is the values window of Multimap key k: `seek_key` finds the key from the root
  with the ordinal of its first value (the size prefix of stream 1) and its structure position;
  `key_values` starts there, translated from stream 0 to the structure stream, and goes to the
  next key with the key's values counted as `count(symbol 1)` and as the size of stream 1.

### Tests

- `tests/model/rides_model_test.cpp`: the Multimap test runs `next_key_with_values` (now with the
  size of stream 1 as a third side accumulator), `seek_key`, a backward ride from the next key with
  the values of stream 1, a skip in stream 1 that counts keys and structure positions, `select<0>`,
  `select<1>`, `rank<0>`, `rank<1>`, rank after select, `leaf_select` and `leaf_rank`, and
  `values_window`. The Sequence test runs `rank_range` for three classes. The Map test checks that
  `select<0>` and `rank<0>` are the identity past the end, where a ride would stop. Every ride and
  sequence runs compiled and interpreted, results and traces are compared step by step, and both
  are checked against the item 1 reference queries.
- `tests/unit/rides_interpreter_test.cpp`: a hand-made Multimap of two leaves, the leaf
  translations, forward and backward rides with translated side accumulators, one trace, and
  `values_window` with both traces.
- `tests/unit/rides_check_test.cpp`: the translation messages on changed caps, a guide over two
  streams, and every sequence message.
- `tests/rides`: `rides.errors.6` is now a guide over two streams (side accumulators of another
  stream compile); `rides.errors.8` and `.9` are sequences with a missing side accumulator and a
  step that takes nothing.
- `tests/golden/rides.txt`: `seek_key`, `select_in<1>`, `rank_in<0>`, the third side accumulator
  of `next_key_with_values`, and the two sequences. Nothing else in it changed; the other golden
  files did not change.

A planted error showed the tests read the translation: starting a forward translated range one
structure position late failed `next_key_with_values` in `model.rides.multimap.memory` at once,
with both traces in the message.


## Item 4: done

Item 4, the iterator state with prefixes, on branch `rides/streams`, 2026-11-29.

### The prefixes

`bt::BlockIterState` (`bt/bt_iterator.hpp`) keeps the path, the leaf position in every stream, and
now the prefixes: the elements of every stream before the leaf, a `Position`. The global position
in stream s is `iter_leaf_prefix(s) + iter_leaf_position(s)` (`iter_global_position(s)`), a read.

The operations that make or move an iterator set them:

- `ctr_descend()` adds, in every branch it passes, the sizes of the children before the one it
  takes (`BranchPrefixFn`: one column read per stream and node, in nodes the descent reads anyway).
  Every find, seek and select from the root goes through it.
- `ctr_ride_fw()` and `ctr_ride_bw()` (skips, selects and counts from a position) carry the
  prefixes of the iterator they start from (`iter_carry_prefix()`). They compare the two paths by
  node ID. For the levels the ride changed, and the node above them, they take out the children
  before the old path and add those before the new one. A ride within the leaf reads no branch.
- `ctr_next_leaf()` adds the leaf's sizes; `ctr_prev_leaf()` subtracts the previous leaf's.
- `prepare_ride()` copies them with the path. `iter_copy_path()` gives them to a chunk made at the
  position of another: Multimap's values chunk and the structure chunk are configured from the
  chunk they start at, not from its path alone.
- `ctr_insert_entry()` and `ctr_update_entry2()` keep them when the entry stays in its leaf, and
  add the left half's sizes when a split moves the iterator to the right half.
- `ctr_insert_streaming()` (every batch insert: append, prepend, insert) computes them again with
  one uptree ride, since the insert may end in a leaf it created.

Two operations invalidate them: `set_path()` with a path from elsewhere, and `ctr_remove_range()`,
which removes entries before the leaf of `to`. A read of invalid prefixes computes them with an
uptree ride (`iter_uptree_prefix()`) and stores them. Operations that update a leaf in place
without changing sizes (the allocation map's bit updates, path clones) keep them as they are.

With asserts on (no `NDEBUG`: the dev and asan presets), `iter_check_prefix()` compares the
stored prefixes with an uptree ride at every read. A mismatch is an assertion failure with the
operation that set them (each operation above records its name with `iter_prefix_source()`) and
both values: `the iterator's prefixes, set by ctr_ride_fw, are [..], an uptree ride gives [..]
(leaf .., 4 levels)`. So every read of `entry_offset()` or `chunk_offset()` in the model tests is
checked, after the random updates of each test. A first version also checked after every
operation that sets the prefixes. That is an uptree ride per iterator move, which the old code did
not do, and `model.pool.stress.cow` timed out (900 s) in two full asan runs with it; with checks at
the reads only it took 180 s alone. `model.rides.map.*` stores a wrong prefix and expects the
failure at the next `chunk_offset()`, and checks that an invalidated prefix is computed again.

### What no longer rides

`chunk_offset()` reads the prefix of the chunk's stream, so `entry_offset()` (the chunk offset plus
the leaf position) and the allocation map's `level0_pos()` and `iter_level0_pos()` are reads too.
That holds for the chunks of Map, Set and Vector (the collection chunk), Sequence, Multimap's keys,
the structure stream and the allocation map. Each was an uptree ride before
(`GlobalLeafPrefixShuttle` through `ctr_ride_uptree`). Multimap's `values_chunk()` reads two
`entry_offset()`s, which were two rides; its select of the next key still is one.

The allocation map's scans read a leaf's first level-0 bit as the prefix of stream 0. They computed
`level0_pos() - iter_leaf_position()`, a ride per leaf: `count_leaves()` (the leaf limit), `scan()`
(the leaf's offset), `ctr_for_allocations()` (the leaf base) and `populate_allocation_pool()` (the
base). `find_unallocated()` reads `iter_level0_pos()` once per free run. The rank of a level
(`iter_rank`) and the Sequence chunk's rank are still uptree rides: they count symbols, not
elements. Replacing them and the other shuttles is item 5.

### The stale leaf size after an insert, and two bugs under it

Item 0 read that the Map, Set and Multimap chunks compare the position with the leaf size of the
ride before an insert. A test settled it: the Map model test now checks the chunk that `append()`,
`prepend()` and `insert()` return, and the Sequence test the chunk of `insert()`. The chunk
`append()` returned reported a `chunk_size()` of 6 for a leaf of 39 entries. `iter_reset_caches()`
of every chunk (Map, collection, Sequence, Multimap keys and values, allocation map) now reads the
leaf's size again.

The fix showed two bugs the stale size had hidden. After a batch insert that creates leaves
(`ctr_insert_data_rest`), the iterator kept the position where the insert started, in the leaf
after the new ones. Its position is now where the inserted data ends: 0 of the leaf after the
inserted leaves, the end of the last inserted leaf, or where that leaf ended in the leaf it was
merged into. And an insert that fills a leaf to its end left the iterator at that end, "after the
end" while entries follow in the next leaf; it now moves to the first of them.

`ctr_insert_entry()` and `ctr_update_entry2()` set the iterator to the split position after a
split instead of to the entry. No caller uses that iterator; it is at the entry now.

### Typed boundary

Item 3 made the rides' stream translation typed (`StreamPos<S>` and `StructurePos`, explicit
conversions through `select`, `rank`, `leaf_select` and `leaf_rank`). The iterator's prefixes and
positions stay `CtrSizeT` per stream, as the iterator state was: the chunks and the container API
use raw integers. The allocation map's typed paths (`iter_level0_pos()`) read them as before.

### What stays for later

- The shuttles and their drivers: item 5. The prefixes are kept by the old drivers here; a ride
  driver that builds iterators can set them from its side accumulators.
- `iter_carry_prefix()` finds a ride's child indexes again (`ctr_get_child_idx`, a scan of each
  changed node's children). The drivers know them; passing them on saves those scans.
- The rank rides of the allocation map and the Sequence chunk.


## Item 5: done

Item 5, done on `dev`, 2026-11-29. The containers' operations run on rides; the shuttles, their
drivers and `bt/shuttles/` are gone, with `allocation_map_shuttles.hpp` and the containers'
`*_shuttles.hpp` headers that only included them.

### The ride driver of the containers

`FindPart` (`bt_c_find.hpp`) makes iterators from rides:

- `ctr_ride_root<RD>(state_tag, target)`: a ride from the root; the iterator at its final leaf.
- `ctr_ride_from<RD>(current, start_pos, target, result)`: from an iterator's position in the
  ride's stream; `prepare_ride()` copies the chunk's own state (Multimap's values run) as before.
- `ctr_ride_fw_from<RD, S>` and `ctr_ride_bw_from<RD, S>`: the same with the old shuttles'
  eligibility rules, nothing when the chunk's offset is past the end of its leaf (forward) or the
  chunk is before the start (backward).
- `ctr_ride_uptree<RD>(path, pos, target)`: an uptree ride's result, for the ranks.
- `ctr_skip_fw<S>` and `ctr_skip_bw<S>`: the chunks' `next(n)` and `prev(n)` (`skip_fw_in<S>`,
  `skip_bw_in<S>`). A backward ride starts at an element, so `prev(n)` from after the end of a
  leaf starts at its last element with `n - 1`, and `prev(0)` there is a copy.

The chunk then sets its position and caches in `finish_ride(leaf_pos, leaf_size, before_start)`
from the ride's Result, as it did from the shuttles.

The iterator's prefixes come from the child indexes the ride read and chose. The compiled walker
records them (`RideIndexes` in `CompiledResult`): the index of the start path's child at every
level it climbed, and the child it took at every level it descended. From the root the prefix
is the children before the chosen ones; from an iterator it is that iterator's prefix with the
changed levels' old part taken out and the new part added. `iter_carry_prefix()`, which found
the indexes again with `ctr_get_child_idx`, is gone. The walker reads the start path in place
and copies it only at the first node it sets (never for an uptree ride), so a ride from an
iterator copies the path once, into the new iterator, as the shuttle drivers did.

### What runs on which ride

| Operation | Ride |
|---|---|
| Map, Set, Multimap find | `find_key` (MAX, no side accumulators) |
| seek in Map, Set, Vector, Multimap keys, Sequence, the allocation map | `seek` |
| `next(n)`, `prev(n)` of every chunk, Multimap values in stream 1 | `skip_fw_in<S>`, `skip_bw_in<S>` |
| `Sequence::select` | `select_class` |
| Sequence chunk `select_fw`, `select_bw` | `select_class_fw`, `select_class_bw` |
| Sequence chunk `rank` | `rank_class` (uptree) |
| structure chunk `select_fw` | `structure_select_fw` |
| allocation map `select0`, chunk `select_fw` | `select_free`, `select_free_fw` |
| allocation map chunk `rank` (`iter_rank`) | `rank_free` (uptree) |
| allocation map `count_fw()` (`iter_count_fw`) | `count_free_run` |

### The symbol class as an argument

A Sequence's select and rank take the symbol and the class at run time, the allocation map's
select and rank the level. A ride per symbol and class would be 28 instantiations of each walk
for `Sequence<4>`. Instead a COUNT measure can take them from the run: `count(path(0, 1),
class_arg())` (symbol and class), `free_units(path(0, 1), symbol_arg())` (the level). The run's
target is then a `ClassTarget{value, symbol, op}`; the walker reads the column and the class
from it where the description has an argument (`symbol_of`, `op_of`, `column_of`). The
description is still complete before the ride starts: what it measures is fixed, the symbol
class is an argument like the target.

The checker checks such a ride for every class it may get (`bind()` puts a class in its place;
symbol 0, which every symbol struct has), each problem once, with the class named. A class
argument only in side accumulators does not take EQ_NLT, which is a select and not a class: the
checker reported exactly that for `rank_class`, and the Sequence chunk's `rank` refuses EQ_NLT.
The interpreter runs the bound description.

### The run guide

The allocation map's Count was the one shuttle that was not a measured search with one measure:
it reads two (the free units of a level and the size) and stops at the first child that is not
all free. It is the guide `run(free_units(path(0, 1), symbol_arg()), size(stream(0)))`
(`Pred::run`, forward only):

- in a leaf, the struct's run from the unit of the start (`count_run_fw` of the allocation map's
  adaptor, over `count_free`; a new query operation `q_run`);
- in a branch, the children from the start while each one's count is the units of its size
  (`units_in`); the first that is not is where the ride descends;
- the run's length in units is the guide's accumulator, the size passed the second one.

The interpreter has it too: the content gives the units of an element (`Content::units`, 1 at
the first level-0 bit of a unit of the level).

### The rank of the allocation map

`AllocationMap::rank(level, pos)` counts the units before the unit of `pos`; the measure counts
the units that start before a position. The chunk runs `rank_free` at the first bit of the
position's unit, which is in the same leaf (leaves start at unit boundaries; the clamp keeps it
there). The first version without it was off by one, which `model.alcmap` found at once.

### Tests

`rides_model_test` runs each new ride compiled and interpreted, as the others, and compares it
with the ride it replaces or with the model: `select_class*` and `rank_class` against the
templated `select*` and `rank_uptree` for every class; `select_free` against `select0<L>`;
`rank_free` against the model's rank; `count_free_run` from aligned positions against the
model's free run. The model tests of the containers (`model.*`) run the operations themselves.
The prefix check's message names the ride that set the prefixes (`set by seek`).

### What stays for later

- `count_run_fw` starts at the unit of the start position; the interpreter starts at the start
  element, which is the same for level 0 and for aligned starts (the tests use those).


## Item 6: done

Item 6, done on `dev`, 2026-11-29.

### Multimap's values chunk

`values_chunk(idx)` of a keys chunk needs where the key's first value is and how many values it
has. It took a select ride to the next key, then, for a key at the end of its leaf, a second one
to the first value. Now:

- When the next key is in the key's leaf, both are leaf reads (the structure symbols): no ride.
- Otherwise one ride, `key_values`, from the key's structure position to the next key, with the
  key's values counted on the way (`count(symbol 1)`, the side accumulator). The first value is
  after the key in its leaf, or before the next key in the ride's final leaf (the values chunk is
  configured there, at the final leaf's values less the count).
- Only values that start in a leaf between those two (a key at the end of its leaf, values over
  more than a leaf) take a second ride, to the first value.

`model.multimap.memory` at the default scale reaches all four: about 23 600 leaf reads, 22 500
values after the key, 260 in the final leaf, 210 second rides (counted once, locally).

### `remove(key)` and `upsert` without the ride for the key's end

The key's end is the next key. `iter_key_end()` of the keys chunk is a copy at the next position
when the next key is in the leaf, `next(1)` otherwise. `ctr_remove_range()` now sets the
positions the removal left on the iterator it returns (they were the next key's from before the
removal).

`upsert` of a present key inserts at the iterator the removal returns (since the fix below; it
found the key again before).

The path of that iterator was wrong after one kind of removal. A removal in one leaf
(`ctr_remove_nodes()`) removed a root left with one child from the start path only, and
`ctr_remove_entries()` returned the stop path, with the old root. Inserting there hit a node that
is not in its parent (PANIC "Child ... is not found in its parent", `model.multimap.memory`, seed
5001, step 1472). The removal in one leaf hands over its path now (`stop_path = start_path`, since
8c525ef01, where the removal's leaf may also be split, `ctr_remove_leaf_range()`).
`ctr_check_path_in_tree()` (asserts on) checks both paths after every `ctr_remove_entries()`: the
root, the height and each node against its parent and the store. With the old handoff it fails at
that step; `model.regress.remove_stale_stop_path` replays it, reduced to 34 steps.

### `Sequence::rank(start, end)` in two rides

It was `rank(end) - rank(start)`: two seeks and two uptree ranks. Now it is `rank_range` with the
class as the run's argument: `seek_rank_class` descends to `start`, `skip_fw_count_class` skips
`end - start` from there and counts the class; the rank of the range is its side accumulator.
EQ_NLT is refused, as by `rank(pos)`. `ctr_ride_root()` takes an optional `Result*`.

### `select` with the position

The position of what `Sequence::select` finds is the iterator's prefix of stream 0 plus its leaf
position, both from the ride (item 4: `ctr_ride_root()` sums the children before the chosen ones).
`entry_offset()` is a read; a side accumulator would hold the same number. Nothing changed.

### Tests

`rides_model_test` runs `seek_rank_class` and `skip_fw_count_class` compiled and interpreted next
to `rank_range` for three classes, against the model. The containers' model tests run the
operations: `model.sequence.*` compares `rank(start, end)` with the model, `model.multimap.*`
walks and positions values chunks and upserts and removes keys.

## Item 7: done

Item 7, done on `dev`, 2026-11-29.

### The combinator

`ctr_scan_leaves<S>(start, fn)` (`FindPart`, `bt_c_find.hpp`) calls `fn(state)` for every leaf
from `start`'s, forward: the first time at `start`'s position, then at the start of each next
leaf. `state` is the scan's own copy of `start`. It moves to the next leaf in place: no new
iterator and no ride per leaf. Its path goes to the next leaf, its prefixes add the sizes of the
leaf it leaves (read before the path moves), and its caches (the spans of the leaf's data) are
dropped (`iter_reset_caches()`), so `iter_leaf_prefix()` stays a read and `keys()` reads the new
leaf. `fn` returns a `LeafScanStep` (`bt_leaf_scan.hpp`), or an `Expected` of one:

- `go_on()`: the next leaf;
- `stop()`: the early exit; the scan returns true;
- `skip_to(target)`: global position `target` of stream S. In the leaf, `fn` is called again at
  the new position; further on, it is a ride from the state's position (`ctr_skip_fw<S>`), not from
  the root, for scans over sparse positions.

The scan returns false when it passes the last leaf or a skip goes past the end. `fn` may change
the leaf (clone its path, update it), not the tree's shape.

### What runs on it

| Scan | Before | Now |
|---|---|---|
| `Set::read_to`, `Vector::read_to` | `next_chunk()` per leaf, a new iterator each | one scan |
| Sequence chunk `read_to` | the same | one scan |
| allocation map `count_leaves()` | a seek from the root per leaf | one scan, `skip_to` the next allocation's leaf |
| allocation map `ctr_setup_bits()` (mark allocated or unallocated) | `iter_next_chunk()` per leaf | one scan, the leaf updated in place |

The other scans had no per-leaf root ride left after item 4 (`next_chunk()` carries the prefixes)
and stay as they are:

- the allocation map's `scan()` and `populate_allocation_pool()` go to the next leaf and then
  select its first free unit, a ride from the leaf's start that skips full leaves through the
  branches;
- `compare_with()` walks two maps at once, `dump()` is the API's chunks;
- the store scans (the OLTP eviction queue, `Map::for_each` over the store's directory) run on the
  public chunk API.

`ctr_for_allocations()` still finds each leaf by position from the root: its updater runs the
store's allocations between leaves, which may change the tree, as its comment says.

### Bugs on the way

The prefix check (`iter_check_prefix()`) caught the first version reading the prefixes after the
path had moved; the Vector model test caught the stale span of the first leaf (`read_to` returned
176 384 of 200 000 elements in `model.pool.crash_evicted.*`).

### Tests

`model.rides.map.*` runs the scan directly: from aimed positions with random steps (on, skips in
the leaf and up to three leaves on, stop), each call at the position the steps say and with the
prefix of an uptree ride, and from the end of the container. The containers' model tests run the
scans through `read_to`, `count_leaves()` and marking.

`model.sequence.memory` at `MEMORIA_MODEL_SCALE=3` (seed 10937) reduced the packed allocator's
PANIC in `PkdSSRLESeq::split_to` (found at seed 27803, scale 10, on dev before this work) to 14
inserts and removals:

```
MEMORIA_MODEL_SEED=10937 MEMORIA_MODEL_REPLAY='ins(0,14,6321,1);ins(14,16,55707,100);ins(1,27,7815,100);ins(57,161,11482,100);ins(0,25,26957,100);ins(243,215,50699,1);ins(238,899,45058,1);ins(1357,886,29425,1);ins(1,1140,9521,1);ins(3383,4478,29857,1);ins(7861,15277,33292,1);ins(23138,11509,18070,100);rm(0,20149);ins(7303,1,6889,1)' memoria_model_tests model.sequence.memory
```

Fixed after item 7: an insert that fills a leaf splits it at the start of the run its end is in
(`ctr_leaf_split_point()`), not inside it, where the left half's two runs did not fit the leaf;
`model.regress.ssrle_split` replays the 14 steps (`tests/model/README.md`).

