# The allocation pool of the SWMR stores

Status: invariants and checks, 2026-11-29.

The SWMR stores (`stores/include/memoria/store/swmr`) keep free space in the allocation map, a
CoW B+tree of bitmaps (`containers/include/memoria/containers/allocation_map`, leaves in
`core/packed/sseq/packed_allocation_map.hpp`). A leaf has 9 bitmap levels. A bit of level k covers
an aligned extent of 2^k blocks of 4 KiB and is set if any block under it is allocated. The map
lives in the same CoW tree as the data, so it is transactional. Its updates cannot be reentrant:
an update needs blocks for its own node copies while the tree is in the middle of the update. The
store therefore takes blocks from an allocation pool (`AllocationPool`,
`common/allocation_pool.hpp`), a list of extents per level that the map marks allocated. The pool
is refilled from the map at points where no update of the map is in progress.

This document states what the code assumes about the pool and where it checks it. The code is
`SWMRStoreWritableSnapshotBase` (`common/swmr_store_writable_snapshot_base.hpp`) unless another
file is named.

## The pool

`AllocationPool` holds at most `capacity()` extents (220, the slots of
`SWMRSuperblock::allocation_pool_data_`). An extent has a level, a position in 4 KiB blocks and a
size in units of its level. `level0_total()` is the number of 4 KiB blocks in all extents. A
request of level k takes one unit from the queue of level k, or splits a unit of a higher level
(`borrow_from_above()`). The pool keeps a reserve: `allocate_one()` refuses a block that would
leave fewer than `reserve()` blocks, `allocate_reserved()` may take them.

The pool's structural invariants, checked by `AllocationPool::broken_invariant()`:

- every extent is non-empty, is in the queue of its level, and its position is a multiple of its
  level's unit;
- a queue's total is the sum of its extents, and `level0_total()` is the sum of the totals in
  4 KiB blocks;
- the pool holds at most `capacity()` extents;
- no two extents overlap;
- for a pool loaded from a superblock, every extent lies inside the file and after the two
  header blocks.

`assert_invariants()` asserts them after a refill (`refill_allocation_pool()`), before the pool is
stored in prepare() and after a rollback restores it. `load()` validates them for a pool read
from a superblock and fails with `CORRUPT_DATA`: the store open fails, and the store check reports
the snapshot's pool (`check_allocation_pool()`).

Every block in the pool is allocated in the map of the snapshot that holds the pool, and no block
of any snapshot is in it. The store check (`SWMRStoreBase::do_check_allocations()`) and the
datascope relations (`tests/unit/block_relations_test.cpp`) check this on stored snapshots.
The store check expects the head's map to allocate exactly the blocks of the snapshots, the
superblocks, the counters, the pool and the head's deferred frees (see "Frees").

## System and ordinary allocations

An allocation is a system allocation when it is for the allocation map or the BlockMap (Cow), or
when it happens during a refill or while the map is updated (`is_system_allocation()`). System
allocations take blocks with `allocate_system_block()`, from the reserve, and never refill the
pool. Every other allocation is ordinary (`allocate_ordinary_block()`): it is a safe point, where
the pool may be refilled before the block is taken.

The bounds, in 4 KiB blocks (the comment "Block allocation and the pool reserve" in the header
has the derivation):

- `B(c)`: the node size of container c (`node_blocks()`).
- `U`: the BlockMap update for one new block ID; 0 in CowLite. An insert copies at most H nodes
  and creates at most H + 1 by splits, H being the BlockMap height plus one:
  `U = (2 H + 1) B(BlockMap)` (`blockmap_update_cost()`).
- `L`: the update of one allocation map leaf. The map never splits; the leaf's path of H_a nodes
  is copied, each with its BlockMap update: `L = H_a (B(AllocationMap) + U)`
  (`allocation_map_leaf_cost()`).
- `R`: the reserve, `R = U + L` (`allocation_pool_reserve()`).

U and L depend on the heights only, and a height changes only with a new root. The snapshot
counts the new roots of each map (`set_root_legacy()`) and computes U and L again when a
count has changed (2026-12-07). Computed at every allocation, they read the heights through
the roots: 7% of a commit's instructions. `commit <kind> /dev/shm/... 1500 100 yes mb=2`,
the program, before -> after: CowLite 3,580,616,343 -> 3,341,183,358 (-6.7%), OLTP
3,367,463,817 -> 3,131,194,777 (-7.0%), Cow 7,821,671,356 -> 7,399,851,224 (-5.4%). A
check that compared the counted L with a fresh one at every call passed the store tests
and the pool tests with an 8 GiB store (`MEMORIA_POOL_STORE_MB=8192`).

The map's nodes and the BlockMap's nodes are 4 KiB, so system allocations are at level 0. A
request of level k > 0 comes from a container with larger nodes and is ordinary.

## What the pool must hold

1. Before an allocation map leaf is updated, the pool holds `R + L` blocks
   (`ensure_leaf_update_budget()`). prepare() updates the map one leaf at a time: `touch_bits()`
   copies each leaf's path and calls the budget between leaves. A refill updates a leaf only while
   the pool holds `L` blocks (`populate_allocation_pool()`).
2. After an ordinary block of level k is taken, the pool holds `R` blocks. `can_allocate()` keeps
   `R + 2^k` before the block is taken. The BlockMap update that follows takes at most `U`, so the
   pool holds `L` at the next safe point, which is what the first leaf of a refill needs.
3. At the end of prepare() the pool holds `R + L` blocks, so that the next snapshot can take its
   superblock (1 block, the first system allocation of `init_snapshot()`) and still pay the first
   leaf of a refill. prepare() calls `touch_allocation_map()` for the evicted blocks even when
   there are none, and its budget is the last change of the pool before it is stored. An
   assertion before `AllocationPool::store()` checks this.
4. While the pool has no free slot, it holds at least `capacity - LEVELS + 1` blocks, so as long
   as `R + L + LEVELS` stays below the capacity, a refill that is needed has a slot
   (`ensure_leaf_update_budget()` fails the snapshot when it does not).

Each safe point opens a budget window for the system allocations up to the next one
(`open_system_window()`): 1 for the superblock in `init_snapshot()`, `U` after an ordinary
allocation, `L` after `ensure_leaf_update_budget()`, 0 for the deallocations at the end of
prepare(), whose leaves are already copied. A refill runs unbounded inside its caller's window
(`UnboundedWindowScope`): it pays each leaf from the pool itself. `count_system_allocation()`
asserts that no window is exceeded. A bound that is wrong shows there before the pool runs out.

Running out of the pool in the middle of an update fails the snapshot with `OUT_OF_SPACE`
("reserve is exhausted", `fail_snapshot()`). The snapshot can only be rolled back.

## Refills

A refill (`refill_allocation_pool(level, needed)`) moves free extents of the level and above from
the map into the pool, leaf by leaf, until the pool has no slot for another extent. If the pool
has no slot to begin with, `return_small_extents()` first returns its smallest extents to the map;
that update is paid from the blocks that stay. The refills happen:

- in `allocate_ordinary_block()`, when the pool can't give the block and keep `R`;
- in `ensure_leaf_update_budget()`, before each leaf of a map update in prepare();
- in `reserve_blocks()`, before a container mutation, for the blocks it announces.

`ISWMRStore::set_pool_refill_limit(extra)` makes a refill stop once the pool holds `needed + extra`
blocks (`AllocationPool::set_refill_target()`, `refill_units()`). It is for tests: the pool stays
near its minimum and every bound above is exercised.

## Frees

`remove_block()` frees a block whose last reference is gone. A block free in the head's map
(allocated in this snapshot after a refill) goes back to the pool. A block allocated in the head
but free in the last consistency point goes to this snapshot's postponed deallocations; prepare()
clears its bits, and the next snapshot can use it. A block allocated in both goes to the head
descriptor's postponed list (`add_cp_postponed_deallocation()`) and is cleared at the next
consistency point: until then a crash restores the consistency point, which may still use it.

prepare() frees the blocks of the evicted snapshots, the transient snapshots no one holds. The
history of the last consistency point still lists such a snapshot when it was evicted after that
consistency point, and a crash restores it: the reopened store walks the snapshot to rebuild the
counters and evicts it again. A commit without a consistency point therefore puts an evicted block
that the last consistency point's map has allocated into the head's postponed list, like
`remove_block()` does (`allocated_in_consistency_point()`); the other evicted blocks are free
at once. A commit that makes a consistency point frees them all at once: its history no longer
lists the evicted snapshots.

The list belongs to the head, and the head changes with every commit. commit() moves the list into
the new head when the snapshot made no consistency point
(`SnapshotDescriptor::transfer_postponed_deallocations_to()`), and clears it when prepare() made
one and cleared the bits. A rollback truncates the list to the size it had when the snapshot
started (`head_cp_deallocations_at_start_`): the entries the snapshot added are blocks the
restored pool holds again.

## Commit, rollback, crash

prepare() (`prepare_active_snapshot()`) flushes the containers, records the snapshot in the
history, removes the evicted snapshots' blocks, copies the map leaves of every block to be freed
(`touch_allocation_map()`, then `do_postponed_deallocations()`), clears their bits, and stores the
pool in the snapshot's superblock. Then `SWMRStoreBase::do_prepare()` writes a consistency point if
one is due: the block counters for FULL, `flush_data()`, the superblock into header slot
`cp_sequence_id % 2`, `flush_header()`. A commit without a consistency point writes nothing to
the header. `do_commit()` applies the snapshot's counter changes to the store's counters and
attaches the snapshot to the history.

The pool belongs to the store (`SWMRStoreBase::allocation_pool_`). A writable snapshot copies it
when it starts (`pool_checkpoint_`), and rollback() restores the copy: the blocks the snapshot
took, refilled or freed belong to trees that rollback() discards. rollback() also drops the
snapshot's entries from the head's deferred list, see "Frees".

The atomic flush is the header write. The data and the snapshot's superblock are flushed before
the header slot is written, and the header slot is flushed last. A crash before the header write
leaves the previous consistency point in the other slot. A reopen (`do_open_store()`) takes the
slot with the higher `cp_sequence_id`, loads the history and the pool from that consistency
point's superblock, and rebuilds the block counters when the header is not clean. Commits after
that consistency point are lost, and the space they used is free again in its map or in its
pool. The blocks of every snapshot in the consistency point's history are never reused before
the next one (the postponed lists above), so the lost commits cannot have overwritten them. This
covers the snapshots evicted after the consistency point, which its history still lists.

A rollback after a prepare() that wrote a consistency point (2026-12-07). The header is on
disk, and rollback() forgets the snapshot: the blocks it took are free again in the pool, the
store's last consistency point in memory is the one before, and that is the one the allocator
protects. On disk the rolled-back one would open after a crash, over blocks the next commits
reuse (found by `cow_blockmap_test.cpp`, "small cache": a corrupt tree in all three kinds).
rollback() now makes its header slot unusable (`invalidate_header_slot()`: zeros, written with
FUA and flushed) before it releases the writer lock, so a crash opens the consistency point
before it, as the allocator assumes. The crash gate (`swmr_crash_test.cpp`) runs a prepared
and rolled-back consistency point, with a crash at every operation, the invalidating write
included; without the invalidation it fails. The next consistency point writes that slot again. A rollback after a
prepare() without a consistency point wrote no header and needs nothing. prepare() also holds
the blocks it frees in the cache instead of forgetting them (docs/raw-device-design.md, R6): a
rollback keeps their snapshots.

ConsistencyPoint::AUTO (`should_make_consistency_point()`) makes one when the commits since
the last reach `cp_snapshot_threshold` (10,000), the blocks allocated since reach
`cp_allocation_threshold` (100 MiB in 4 KiB blocks), or `cp_timeout` (1 s; negative: never)
has passed. The allocations counted were only the new blocks (`createBlock()`), not the
copies of an update, so a store of updates never reached the threshold; since 2026-12-07
`allocate_block_or_throw()` counts every block a snapshot takes. The laws are in
`swmr_cp_policy_test.cpp` (each threshold alone, read from crash images).

## Bugs these checks found

- A commit without a consistency point left the deferred list in the old head, which nothing
  reads again: those blocks stayed allocated and unused for good. Fixed in commit(), test
  `model.pool.stress.*`.
- A rollback left its entries in the head's deferred list; the next consistency point cleared
  the bits of blocks the pool held, and a refill could hand them out twice. Fixed in rollback(),
  test `model.pool.rollback_deferred.*`.
- A commit without a consistency point freed the blocks of the snapshots it evicted at once,
  though the history of the last consistency point still listed them. The next snapshots reused
  the blocks, and after a crash the reopened store found a snapshot of overwritten nodes: the
  store check failed ("Invalid child->parent nodes chain") or the counters' rebuild did ("the
  header says 4096 bytes"). Fixed in prepare(), test `model.pool.crash_evicted.*`; the crash
  writer checks the same at the crash point.
- `remove_block()` asked the maps for the status of `position >> level`, though
  `get_allocation_status()` takes the position in 4 KiB blocks. A block of level k > 0 was
  classified by the bit of an unrelated block. The same mistake in the first version of the
  eviction fix above let a 32 KiB block of a consistency point be freed early
  (`model.pool.crash.*`, scale 5, seed 3006, both stores).
- The store check left the head's deferred frees out of the allocations it expects, and
  reported a mismatch while the list was not empty. With the eviction fix the list is often
  not empty (`tests-rr`, `SWMRStores/*`). The check now adds the list.
- A refill for a block of level k > 0 with a refill target counted all blocks of the pool, so it
  could stop with enough blocks but none of the level. The target now asks for 2^k blocks above
  what the pool holds. Without a limit refills fill the pool's slots and were not affected.

## Tests

- `tests/model/pool_stress_test.cpp` (ctest label `model`, `model.pool.*`): random snapshots over
  vectors with 4 KiB to 128 KiB nodes (levels 0 to 5) in both stores, the pool at its minimum,
  commits of every kind, rollbacks, persistent snapshots removed later, reopen. After each commit
  the head's map, its pool and the blocks of every snapshot agree (`check_accounting()`): the pool
  is allocated and unused, every block is allocated, and after a consistency point the allocated
  blocks are exactly the blocks, superblocks, counters, header and pool. The store check runs
  after the strict commits 1, 2, 4, 8, ... and at every reopen. Every 50 snapshots the store is
  reopened with the next refill limit, 0 to 5 in turn. After the first commit without a
  consistency point that follows one (the commit that evicts), at the 1st, 2nd, 4th, ... such
  commit, a copy of the file checks that the writer's map still allocates every block of the
  copy's history. The crash test kills a writer in a child process and checks the reopened
  store, for inspection and for writing, against its last consistency point. Small tests cover a
  rollback with deferred frees, commits that free nothing, and an eviction after a consistency
  point (`model.pool.crash_evicted.*`): it copies the file of a live writer, which is what a
  crash leaves, and checks that the writer's map still allocates every block of the copy's
  history and its pool holds none of them. Seeds print at the start;
  `MEMORIA_MODEL_SEED`, `MEMORIA_MODEL_RUNS` and `MEMORIA_MODEL_SCALE` repeat or lengthen a run,
  `MEMORIA_POOL_STORE_MB` sets the store's size (256), `MEMORIA_POOL_CHECK_EVERY` a fixed number
  of strict commits between store checks instead. See `tests/model/README.md`.
- `tests/model/alcmap_model_test.cpp`: the map's queries and `populate_allocation_pool()` at
  every level against the model.
- `tests/unit/allocator_test.cpp`: the pool and the packed map; `load()` refusing a broken pool,
  the refill target, and random operations on a pool at every level (`MEMORIA_POOL_SEED`).

## Not covered

- The allocation map of these stores has 4 KiB nodes, so a 256 MiB store has a tree of two
  levels. A taller map needs a store of several GiB (`MEMORIA_POOL_STORE_MB`).
- A refill whose leaf gives fewer blocks than its copy costs makes the pool smaller. Near a full
  store this ends in `OUT_OF_SPACE` while the map still has a few free blocks; it is not a
  corruption, and the tests keep the data below a sixteenth of the store (the crash tests below a
  quarter).
- The BlockMap of the Cow store never removed entries, so it grew with every block ever made.
  Fixed by docs/cow-block-ids.md, B6.
