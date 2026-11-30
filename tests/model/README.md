# Model tests

`memoria_model_tests` (ctest label `model`) runs operations on real containers and the same
operations on a plain model of their content (`prototypes/bt/rides/model.hpp`), and compares every
query with the model's answer. The design is in `docs/btfl-rides-design.md`, "Model and oracle".

## How a run goes

A container test is a harness (`*_model_test.cpp`) driven by `model_driver.hpp`. An operation is
data: a kind and its arguments, printed as `kind(a,b,c)`. The harness makes the next operation from
the state of the container and the shape of its tree, applies it to both, and checks what it
touched. The driver runs the phases of a plan: the tree grows until it has the levels the plan asks
for (3; 4 for Multimap in the memory store), changes for a while, is emptied by removals, grows
again and changes again, a few times. A run fails if the tree does not reach its height or the
root never shrinks.

The aim comes from the tree's real shape (`tree_aim.hpp`, `rides/shape.hpp`): where every node of
every level begins in each stream. Four in five positions are at a boundary: the first or last
element of a node of some level, the element before or after it, the ends of the container.
Skip distances end at a node's last element, at the next node's first one, one past it, or at the
container's end. Ranks are those of boundary positions, so selects land on them. Ranges cover a
whole node or two. Multimap keys come from the boundaries of the keys, the values and the
structure stream; the allocation map's units sit at leaf boundaries, and its extents cross them.
Batch sizes follow the leaf size, so that inserts split and removals merge and empty leaves.

The containers' tests run in three stores: `.memory` (the memory store, CowProfile), `.swmr` (the
CowLite SWMR store) and `.cow` (the Cow SWMR store, CowProfile, blocks counted by references).

## Checks

After each operation:

- the local check: the leaf at each touched position and its two neighbours against the model,
  every node of their paths against the parent's entry for it (the container check for one path),
  and the stored prefixes of the iterators against an uptree ride;
- the chunk an insert returns: its position, its leaf's size, its path;
- a few queries aimed at boundaries, every kind the container answers, against the model.

Full checks (every leaf forward and back, the container's `check()`) run after steps 1, 2, 4, 8,
..., whenever the tree's height changes, at the end of each phase and at the end of the run. The
cost of a run is linear in its steps.

`rides_model_test.cpp` runs every standard ride compiled and interpreted on trees of three levels,
compares results and traces, and checks both against the model; its positions, ranks and
distances are aimed the same way, and the trees change at their boundaries between rounds.
`pool_stress_test.cpp` checks the SWMR allocation pool: accounting after every commit, the store's
`check()` after strict commits 1, 2, 4, ... and at every reopen, every refill limit from 0 to 5 in
turn.
`swmr_store_model_test.cpp` checks the SWMR stores' snapshots (`model.store.swmr.cow`, `.cowlite`,
and `.raw`, the CowLite store in a memory buffer) against a model of their contents: the head of each branch, the persistent snapshots not removed,
the snapshots readers hold. Writers create and drop Maps, upsert, remove and append, then commit
with every kind of consistency point or roll back; snapshots and branches are removed, branches
made from heads and persistent snapshots, the store closed and opened again. A crash is a copy of
the file while the store has it open: opened, it must have the branches, heads and persistent
snapshots of the last consistency point. Reader threads open persistent snapshots and branch heads
and read them while the writer writes, removes snapshots and branches, and branches; an open
fails only for what the writer has begun to remove. `MEMORIA_STORE_CHECK_EVERY` (8): steps between the store's `check()` runs;
`MEMORIA_STORE_MB` (512): the store's size.
`model.store.swmr.writers` runs writers in three threads, each on its own branch, and two readers of
the branches' heads: the store has one writable snapshot open at a time, and `begin()` waits for
the other writer's commit or rollback (a second `begin()` in the writer's own thread throws). The
heads must have what each writer committed last, also after a reopen, and the store checks clean.

## A failure

The message has the test, the seed, the step and the operations before it. The driver then
reduces the list of operations: delta debugging over the steps, then halving the batch sizes, each
candidate run in a child process. It prints the reduced list and the line that replays it:

```
MEMORIA_MODEL_SEED=1001 MEMORIA_MODEL_REPLAY='app(574,1);rm(1,458);rm(0,116);app(9,9229)' \
    build/dev/tests/model/memoria_model_tests "model.map.memory"
```

The queries after an operation take their random numbers from the seed and the operation's text,
so a list replays the same way. A run that hangs prints its list after
`MEMORIA_MODEL_HANG_SECONDS`; `MEMORIA_MODEL_REDUCE=1` reduces such a list without running it in
the test process first.

## Environment

| Variable | Default | Meaning |
|---|---|---|
| `MEMORIA_MODEL_SEED` | per test | the seed of the first run |
| `MEMORIA_MODEL_RUNS` | 1 | runs, with seeds SEED, SEED + 1, ... |
| `MEMORIA_MODEL_SCALE` | 1 | a factor on the steps of each phase, the cycles, the rides' rounds |
| `MEMORIA_MODEL_FULL_EVERY` | 0 | a full check every N steps besides the schedule |
| `MEMORIA_MODEL_BLOCK` | per test | the node size in the memory store (0: the store's) |
| `MEMORIA_MODEL_VERBOSE` | 0 | print each step as it starts |
| `MEMORIA_MODEL_SHAPE` | 0 | print the tree's shape after each step |
| `MEMORIA_MODEL_REPLAY` | | a list of operations to run instead of a generated one |
| `MEMORIA_MODEL_SHRINK_SECONDS` | 60 | the time the reduction may take (0: none) |
| `MEMORIA_MODEL_TRIAL_SECONDS` | 3 x the run, 5 at least | the time one candidate may run |
| `MEMORIA_MODEL_REDUCE` | 0 | with a list: only reduce it |
| `MEMORIA_MODEL_HANG_SECONDS` | 300 | print the steps so far and exit |
| `MEMORIA_MODEL_CHECK_STEPS` | 0 | `model.rides.map.*`: the tree check after each change of a round |
| `MEMORIA_MODEL_CHECK_ROUND` | 0 | `model.rides.map.*`: also after each removal of round r - 1 (0: none) |
| `MEMORIA_POOL_CHECK_EVERY` | 0 | the store's `check()` every N strict commits instead |
| `MEMORIA_POOL_STORE_MB` | 256 | the SWMR store's size in the pool tests |

A longer run for the occasional search:

```
MEMORIA_MODEL_SCALE=10 MEMORIA_MODEL_RUNS=20 MEMORIA_MODEL_SEED=$RANDOM \
    build/dev/tests/model/memoria_model_tests "model.map.*"
```

## Timings

Seconds per test from `ctest -L model -j 8` (dev, then asan), before this rework (dev at
4dc0744dc) and after it. The machine ran other builds during both; alone, `model.pool.stress.cow`
takes 3 to 5 s on dev. The whole label took 30 s of wall time on dev and 211 s
under asan before; 10 s (62 s·proc against 117) and 37 s (254 s·proc against 828) after.

| Test | dev before | dev after | asan before | asan after |
|---|---|---|---|---|
| `model.alcmap.memory` | 2.9 | 2.1 | 43.1 | 14.5 |
| `model.alcmap.swmr` | 8.7 | 4.5 | 58.8 | 37.5 |
| `model.map.memory` | 0.5 | 0.2 | 10.3 | 3.0 |
| `model.map.swmr` | 0.6 | 0.3 | 8.2 | 2.8 |
| `model.multimap.memory` | 2.0 | 1.6 | 17.2 | 8.8 |
| `model.multimap.swmr` | 4.1 | 0.6 | 30.8 | 5.1 |
| `model.pool.crash.cow` | 4.1 | 4.5 | 34.7 | 12.4 |
| `model.pool.crash.cowlite` | 2.4 | 2.3 | 18.9 | 6.8 |
| `model.pool.crash_evicted.cow` | 0.3 | 0.3 | 2.4 | 1.3 |
| `model.pool.crash_evicted.cowlite` | 0.2 | 0.2 | 1.7 | 1.0 |
| `model.pool.quiet_commits.cow` | 0.6 | 0.7 | 11.3 | 4.4 |
| `model.pool.quiet_commits.cowlite` | 0.3 | 0.3 | 6.8 | 2.9 |
| `model.pool.rollback_deferred.cow` | 0.0 | 0.0 | 0.9 | 0.4 |
| `model.pool.rollback_deferred.cowlite` | 0.0 | 0.0 | 1.0 | 0.4 |
| `model.pool.stress.cow` | 28.9 | 10.1 | 201.2 | 37.4 |
| `model.pool.stress.cowlite` | 14.3 | 6.7 | 118.3 | 24.8 |
| `model.regress.alcmap_rank_at_end` | - | 0.0 | - | 0.3 |
| `model.regress.emptied_leaf` | - | 0.0 | - | 0.7 |
| `model.regress.emptied_root` | - | 0.0 | - | 0.3 |
| `model.regress.small_root` | - | 0.0 | - | 0.3 |
| `model.rides.alcmap.memory` | 0.3 | 0.7 | 4.3 | 3.8 |
| `model.rides.alcmap.swmr` | 0.7 | 0.9 | 5.3 | 6.9 |
| `model.rides.map.memory` | 0.2 | 0.2 | 3.0 | 1.1 |
| `model.rides.map.swmr` | 0.3 | 0.4 | 4.6 | 2.3 |
| `model.rides.multimap.memory` | 2.5 | 1.0 | 19.2 | 5.4 |
| `model.rides.multimap.swmr` | 4.2 | 1.5 | 32.2 | 4.1 |
| `model.rides.sequence.memory` | 2.9 | 5.2 | 12.7 | 10.1 |
| `model.rides.sequence.swmr` | 4.3 | 6.2 | 12.7 | 12.6 |
| `model.sequence.memory` | 11.0 | 3.1 | 39.4 | 7.5 |
| `model.sequence.swmr` | 15.9 | 5.8 | 54.6 | 11.5 |
| `model.set.memory` | 1.8 | 0.4 | 25.2 | 4.9 |
| `model.set.swmr` | 1.7 | 1.1 | 24.9 | 9.6 |
| `model.vector.memory` | 0.7 | 0.3 | 11.1 | 2.9 |
| `model.vector.swmr` | 0.7 | 0.7 | 10.6 | 5.0 |

The old runs started from 8000 to 1.5 M elements and walked every leaf every 50 steps, so their
cost grew with the square of the steps; at `MEMORIA_MODEL_SCALE=5` `model.sequence.memory` took
over an hour. The new runs start empty, stay at the smallest trees of their height and walk the
leaves after steps 1, 2, 4, ...; their cost is linear in the steps.

## Bugs the aim catches

Fixed bugs put back one at a time (locally), each run with the old tests (dev at 4dc0744dc, built
against the same library) and the new ones, on dev:

| Bug put back | Old tests | New tests |
|---|---|---|
| `prev(n)` past the leaf does not reduce its target (dc3b46ada) | all six fail at step 0, after their bulk insert | fail at step 3 to 15; reduced to 1 to 4 steps |
| the backward ride leaves the start leaf in the path where it clamps (ac11db4f7) | PANIC "Child ... is not found in its parent", the process aborts, no step or seed line | the same PANIC as a failure at step 17 to 2215 (0.01 to 0.25 s); reduced to 5 to 83 steps |
| the Map chunk keeps the leaf size of the ride before an insert (e2677d687) | step 13 (memory), 16 (SWMR) | step 3 and 1; reduced to 1 step |
| a commit without a consistency point frees the evicted snapshots' blocks at once (31eed6009) | `model.pool.stress.*` pass (600 snapshots, 5 and 11 s); `model.pool.crash.cowlite` and the directed `crash_evicted` fail | `model.pool.stress.cowlite` fails at step 59, `.cow` at step 41, both in 0.1 s |

Bugs the new tests found, which the old ones pass:

- `ctr_remove_entry()` left an emptied leaf in the tree when the next leaf was under another
  branch and the branches did not merge; the parent's entry had the maximum key 0 after larger
  ones. Found by `model.map.memory` with 2 KiB nodes at step 936 (0.12 s), reduced to 148 steps.
  Fixed; `model.regress.emptied_leaf`.
- The root's only child took the root's place although it was a node of the small size set for
  new nodes: with the metadata in it there was no room for entries, and the next insert never
  ended. Found by the drain phase (`model.set.memory` hung at step 773; the reduction, with
  `MEMORIA_MODEL_REDUCE`, left 8 steps). Fixed; `model.regress.small_root`.
- A container emptied by a removal got a root of that small size too, with the same end. Found
  at the first emptying of `model.map.memory`. Fixed; `model.regress.emptied_root`.
- `AllocationMap::rank(level, size())` missed the last leaf's block when the leaf holds one block
  of 512 bits. Found by `model.alcmap.memory` at step 23 (0.01 s), reduced to 6 `expand` steps.
  Fixed; `model.regress.alcmap_rank_at_end`.
- `ctr_remove_entry()` also left the emptied leaf when neither neighbour took it in: the root had
  just grown, its last child a chain of single children down to one leaf, the other child a
  full branch. The root's entry for the chain had the maximum key 0, and `find()` from the root
  missed every key. Found by `model.rides.map.memory` at `MEMORIA_MODEL_SCALE=10` (seed 27795,
  round 102, 5 levels); `MEMORIA_MODEL_CHECK_STEPS` and `MEMORIA_MODEL_CHECK_ROUND` put it at
  the removal of the last key. The chain goes now. Fixed; `model.regress.emptied_last_leaf`.
- An insert that filled a Sequence leaf split it at the end of the inserted symbols, inside the
  leaf's last run: the left half had two runs where there was one (a pattern repeated, then the
  rest of a repetition), more than the leaf holds, and `PkdSSRLESeq::split_to` hit the PANIC
  "packed allocator is out of space". Found by `model.sequence.memory` at
  `MEMORIA_MODEL_SCALE=10` (seed 27803); a run at scale 3 (seed 10937) reduced it to 14 steps. The
  insert splits at the run's start now (`ctr_leaf_split_point()`) and goes on in the right half.
  Fixed; `model.regress.ssrle_split`.
- The same in the other places a Sequence leaf is cut, once the generator inserted runs of patterns
  (`max_run` 0, in `random_runs()`): a run with a pattern of two or three symbols split inside the
  pattern is two runs on each side.
  - An insert at the first run of a full leaf still split inside it (the run's start is the leaf's
    start), and the right half did not fit (seed 5446, scale 3). The split goes to the run's end
    there, and the insert goes on in the left half.
  - A removal with an end inside a pattern can need more room than a full leaf has: in one leaf,
    and in the start leaf's suffix, the stop leaf's prefix, from the start and to the end, where the
    code only asserted it fit (PANIC "there is no space for an update that must fit"). Now
    `ctr_remove_leaf_range()` splits the leaf at the boundaries of the runs the range touches and
    removes in the small leaf. The removal in one leaf split it at the range's start before, inside
    a run too.

  Fixed; `model.sequence.pattern_removals` (a million symbols of patterns, removals in the full
  leaves) fails without it.
- A removal in one leaf that left the root with one child removed it from the start path only;
  `ctr_remove_entries()` returned the stop path with the old root. Nothing inserted at the
  iterator a removal returns, so only an upsert that stopped searching the key again showed it
  (PANIC "Child ... is not found in its parent", `model.multimap.memory`, seed 5001, step 1472).
  Fixed in 8c525ef01 with the removal's leaf split; `ctr_check_path_in_tree()` checks the paths
  after each removal now. `model.regress.remove_stale_stop_path`.

The SWMR store model (`model.store.swmr.*`) found these in its first runs, each in both stores,
each with a scenario of a few commits that fails without the fix:

- `history_view()` after a commit without a consistency point read the history of the last
  consistency point, which lacks the branch heads committed since: "Can't find snapshot id ...
  for branch". It reads the head's history now. `model.regress.swmr_history_view_without_cp`.
- A container dropped and created again with its id in one snapshot: the dropped instance went
  back to the instance pool with its last reference (`CtrInstancePool::release_ctr_instance()`),
  and the create threw "Container instance ... is already registered".
  `model.regress.ctr_drop_then_create`.
- `remove_branch()` of a branch started from a head that had not moved on since walked past where
  the branch started: the other branch's persistent snapshots and head became transient
  ("Requested snapshot ... is not persistent"), and past the root it dereferenced null (SIGSEGV).
  The walk stays on the branch now. `model.regress.swmr_remove_branch_stops_at_fork`.
- A reopen made only the leaves of the history branch heads: the head of a branch another branch
  started from was lost ("Branch 'main' is not found") and, when transient, evicted.
  `model.regress.swmr_reopen_forked_head`.
- Removed branches came back on a reopen: after a crash right after the removing commit (its
  consistency point still lists the branch's snapshots), and after any reopen when a persistent
  snapshot of the branch stays for a branch started from it. The snapshots of a removed branch are
  marked (the history entry's removed-branch flag, which nothing read and which was set on the
  snapshot the branch started from), and a reopen makes no head of them.
  `model.regress.swmr_removed_branch_after_crash`, `model.regress.swmr_removed_branch_with_a_fork`.

With reader threads in the model (`model.regress.swmr_reader_descriptor_refs` for both):

- A snapshot descriptor's reference count was a plain `int32_t`, and readers take and drop
  descriptors in their own threads; the release queues the descriptor for eviction or unlinks and
  deletes it, racing with the writer over the eviction queue: SIGSEGV in
  `unlink_from_eviction_queue()`, "Requested snapshot ... is not persistent" for a persistent one.
  The count and the release go under the history mutex now.
- A commit walks the eviction queue three times under separate locks: at the prepare (the history
  entries), for the evicted snapshots' blocks, and at the cleanup. A reader dropping the last
  reference queued its snapshot in between, and the cleanup took it out of the history with its
  blocks never released: `check()` reports "mismatched number of counters" and allocation map
  mismatches. A commit evicts only what its prepare took now; the rest waits for the next commit.

With the raw store in the model (`model.store.swmr.raw`):

- The raw CowLite store refused to open a transient snapshot's descriptor without other
  references, and the store's open reads the history from the last consistency point's: after a
  transient commit, the default, it could not open its own buffer ("Snapshot ... is transient.").
  The other SWMR stores had the check commented out long ago.
  `model.regress.swmr_raw_reopen_after_transient_commit`.

`clone_ctr()` is not implemented for the containers ("Clone operation is not supported for this
container", `bt/factory/assembly.hpp`); the model does not clone.

Found and not fixed (reported; the tests use node sizes above them):

- With 512 B nodes in the memory store a Map branch holds one or two children. A split of a
  branch of one child makes an empty node, and the insert after it panics ("Can't insert node
  ... into the right path"). The tests use 1 KiB.
- `AllocationMap::expand()` with 512 B nodes never ends (memory grows without bound). The tests
  use 1 KiB and 2 KiB.
- Since the root keeps its size, the root of a memory-store container is the store's 8 KiB node
  above 1 KiB nodes, and its fanout makes a fourth level expensive; only Multimap reaches it.
  Removals one by one can leave the root with one empty leaf (height 2), which is valid.
- `Sequence` with 1 KiB nodes overflows a branch (known before); its tests keep 2 KiB nodes.
