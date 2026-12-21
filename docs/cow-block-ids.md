# Cow block IDs: sequential, not random

Status: accepted 2026-12-07; B7-B9 2026-12-08 (autonomous work on the user's plan for the block layer: «давай P4
и дальше работай автономно по своему плану»; the goal: «хорошенько отладить,
оптимизировать и оттестировать блочный уровень + аллокатор, во всех режимах»).

## The problem

SWMR Cow names a block by an ID, and its BlockMap maps the ID to the block's position (so
that a block can move without its parents changing). `newId()` gave each block a random
UID256. A commit's new blocks then land in as many BlockMap leaves as it has blocks, and
each leaf is copied: in 1,000 durable commits of 100 random upserts (`swmr_io_bench commit
cow ... 1000 100 yes`) the BlockMap took 95,973 block allocations against 87,610 for the
data. A durable commit cost 5,975 us on the 970 Pro's raw partition against CowLite's 4,159,
and wrote 2.5x its bytes.

An experiment with IDs from a counter: 3,276 BlockMap allocations (29x fewer), a commit on
tmpfs 1,081 -> 728 us, a durable commit on the partition 5,975 -> 4,922 us, bytes written
-55%.

## Decisions

- **B1. An ID is the store's base with a counter.** The store's superblock holds
  `block_id_base` (a random UID256 made when the store is created) and `next_block_id`.
  `newId()` returns the base with its atom 0 replaced by the counter, which it increments;
  the type stays TYPE1. The IDs a commit makes are consecutive: its BlockMap updates fall
  into one or two leaves.
- **B2. Store-wide, like the other store-wide roots.** A new snapshot's superblock takes
  the base and the counter from the head's (`init_from`), whichever branch it commits to:
  one writer at a time (SWMR) makes the counter's sequence linear.
- **B3. Unique.** An ID the counter gives is greater than every ID a committed snapshot
  holds. After a crash the store opens at its last consistency point, with that point's
  counter: the IDs the commits after it gave may be given again, but nothing the store
  opens holds them (their commits are gone with their BlockMap entries). A random ID of
  another store, or an ID of the BlockMap's own blocks (TYPE3), can't collide: the base is
  random over the atoms 1-3.
- **B4. Format 6.** The two fields take 40 bytes of `magic_buffer_` (480 -> 440); the
  superblock stays in its 4 KiB. Older files are refused, as for every format before.
- **B5. Determinism.** Two runs of the same workload make the same BlockMap: the IDs
  compare by the counter. So Cow joins the growth crash gate, which needs the same
  operations in every run.

- **B6. Dead IDs are removed in sweeps.** Added 2026-12-07, after B1-B5: the BlockMap
  never removed an entry (docs/allocation-pool.md, "Not covered"), and with IDs from a
  counter that was most of Cow's cost: the store of the commit test grew to 56 MiB (CowLite
  20), and its commits wrote 74 runs each (CowLite 17), the free space being single holes
  between live BlockMap leaves.
  - A block whose last reference goes (`remove_block()`, and the evicted snapshots' blocks in
    `prepare()`) leaves a *dead ID*: the commit's list goes to the store's at `commit()`; a
    rollback drops it. The superblock's ID (unset) and the BlockMap's own blocks (TYPE3) are
    not in the BlockMap.
  - Once the dead IDs are 1,024 or more and a quarter of the BlockMap's entries, `prepare()`
    removes the 512 smallest (`remove_key`, each from the reserve after a refill, as a new
    block's update), commit after commit, until they are less than a quarter. In their
    order a leaf is copied about once for all its dead IDs in a sweep, and a commit's work is
    bounded (a whole sweep in one commit cost a p99 of 3.7 ms against 2.6).
  - The list is in memory only. An open, clean or after a crash, finds it again: the IDs of
    the head's BlockMap that no block counter has (the counters are loaded or rebuilt by
    then).
  - Removing an entry while an older snapshot is read is safe: a snapshot reads its blocks
    through its own BlockMap, whose leaves the removal copies, not changes.
  - The update cost U (`blockmap_update_cost()`) is computed again only when the BlockMap
    gets a new root: computing it for each removal took 15% of the instructions.

- **B7. The store keeps where its committed blocks are.** Added 2026-12-08. After B1-B6
  Cow's durable commit of 1,000 random keys cost 8.2 ms on tmpfs against CowLite's 3.0
  (`swmr_io_bench commit cow /dev/shm/... 1000 1000 yes ring heap`): the CPU, not the
  device, flushed blocks differ by 10%. Callgrind (500 such commits, `heap=2`): 18.5G
  instructions against 7.8G; looking up blocks in the BlockMap 24% (`resolve_block`), the
  dead-ID sweeps 18%, each new ID's upsert about 20%. A snapshot remembered the placements
  it looked up (`placements_`), but each new snapshot started empty, so a commit looked up
  every block it touched again.
  - The store holds a placement cache: a block ID with the store's base, by its counter,
    to its position and level (`BlockPlacementCache`, an open-addressing map, 16 bytes an
    entry). It is cleared when it reaches its bound, four entries a block of the block
    cache's bound and no fewer than 2^16.
  - Only committed IDs enter it: a BlockMap lookup of an ID below the counter the snapshot
    started from, and at `commit()` the snapshot's own new IDs. A rollback reissues the IDs
    from the head's counter (B3); none of them is in the cache. An ID's position never
    changes in Cow (nothing relocates blocks), so an entry stays true while the ID lives.
  - A sweep (B6) erases the IDs it removes. An older reader may put a removed ID back; the
    ID is never given again, so the entry is only space until the cache is cleared.
  - A reader's snapshot looks there first too and adds what it finds in its BlockMap.
  - Memory only: an open starts empty.

- **B8. New IDs enter the BlockMap in batches.** Added 2026-12-08. Each new block's ID was
  an `upsert_key` of its own (about 5,000 instructions; 20% of the commit above). The IDs a
  snapshot makes are consecutive and above every key of the BlockMap (B3), so they are
  appended.
  - Until `prepare()` reaches the flush point (after the containers are flushed and the
    history is updated, before the allocation map is), a new ID waits in the snapshot's
    pending list, in counter order; `placement_of()` finds it there (binary search). The
    flush appends the list in chunks of 32 entries: each chunk is a BlockMap update from
    the reserve, its budget U plus the leaves 32 entries fill, and between chunks is a
    safe point (a refill there adds its own IDs to the end of the list).
  - After the flush point, the IDs of the allocation map's copies are upserted one by one,
    as before: few, and the budgets of `prepare()` stay as they were.
  - A block made and removed in the same snapshot leaves the pending list (its ID never
    enters the BlockMap and is not a dead ID).
  - At `commit()` the pending placements go to the store's cache (B7).
- **B9. The sweeps keep up and rewrite windows.** Added 2026-12-08. B6 removed 512 dead IDs
  a commit; the commit above leaves about 900 (the copies of the evicted snapshot), so the
  dead IDs grew without a bound: after 1,000 commits 343,408 of the BlockMap's 352,760
  entries were dead. Each removal was a `remove_key` (13,000 instructions), and each
  commit copied and sorted the whole dead list.
  - The store keeps the dead IDs sorted: an open finds them in order, a commit merges its
    sorted new ones in, a sweep takes a prefix.
  - A commit that sweeps removes at least twice the dead IDs the last commit added, and no
    fewer than 512 (the trigger, a quarter of the BlockMap and 1,024, is B6's).
  - A sweep goes in windows of at most 256 BlockMap entries, from the smallest dead ID:
    the window's entries are read, the range is removed by position, and the live ones
    are inserted back as one batch. A leaf is copied once a window, not once a dead ID.
    Each window is an update from the reserve with its budget, between safe points.

## Laws and tests

- `check()` (Cow): every ID the head's BlockMap holds is below `next_block_id` when it
  has the store's base.
- The crash gate's growth case runs Cow too (B5).
- The existing Cow tests (model, crash, partition) run unchanged.
- B6, `check()`: the IDs of the head's BlockMap that no block counter has are the dead IDs
  the store keeps, no more and no fewer. `cow_blockmap_test.cpp`: 400 commits with sweeps,
  prepared commits rolled back, a reader of an old snapshot across sweeps, a clean reopen
  and an open from a crash image, `check()` after each. A mutant that loses one dead ID in
  a hundred fails it.

## Costs

Measured before and after, in the Progress section.

## Progress
- B1-B5, 2026-12-07: format 6; `newId()` from the superblock's counter;
  `check()` law B3 in Cow's snapshot check (a mutant that adds 10^6 to every ID fails five
  Cow model tests); Cow in the growth crash gate (11,817 assertions, 30 s).
  Costs, random IDs -> counter, same code otherwise (`swmr_io_bench`, build/release):
  - `commit cow /dev/shm/... 1000 100 yes mb=64`: 1,081 -> 715 us per commit.
  - `commit cow <memoria-raw-2> 3000 100 yes mb=2`: 8,712 -> 6,060 us; sectors written
    7.57M -> 2.94M (-61%). CowLite on the same test: 4,864 (P3).
  - `aged cow /dev/shm/... 2000000 1000 100 mb=2`: 3,384 -> 2,585 us.
  - Instructions (callgrind, `commit cow /dev/shm/... 300 100 every10 mb=64`, run_commits
    inclusive): 1,187,635,357 -> 1,041,404,728 (-12.3%).
  - BlockMap block allocations in 1,000 durable commits: 95,973 -> 3,276.
- B6, 2026-12-07 (same measurements, commit test with 3,000 commits; before -> after):
  - The store: 56 MiB -> 20 MiB (CowLite 20). Write requests on the partition 230k -> 82k,
    77 -> 27 per durable commit (CowLite 20).
  - `commit cow <memoria-raw-2> 3000 100 yes mb=2`: 6,060 -> 5,437 us (CowLite 4,517); sectors
    2.94M -> 2.99M (CowLite 2.50M).
  - Instructions, `commit cow /dev/shm/... 1500 100 yes mb=2`, the program: 8,424,043,276 ->
    7,821,671,356 (-7.2%); the sweeps are 21% of it. `commit cow ... 300 100 every10 mb=64`,
    run_commits: 1,041,404,728 -> 1,011,227,519.
  - Latency on tmpfs, 3,000 durable commits: p50 1,098 us, p99 2,599 us (one sweep per
    commit at most 512 removals).
- B7-B9, 2026-12-08 (`swmr_io_bench commit cow <path> 1000 1000 yes ring heap`; before ->
  after; CowLite in brackets):
  - Instructions, the program, 500 commits on tmpfs (`heap=2`): 18,531,883,196 ->
    15,340,206,879 with B7 -> 8,858,482,573 with B8-B9 (7,787,840,584).
  - tmpfs: 8,190 -> 7,003 with B7 -> 3,912 us per commit (3,100); p99 16,972 -> 5,258.
  - The Intel 750's partition: 10,963 -> 6,316 us (5,308); the 970 Pro's: 9,458 (8,582).
  - The BlockMap after 1,000 such commits: 352,760 entries, 343,408 of them dead -> the
    dead IDs stay below a quarter, a commit's sweep removes about twice what it adds.
  - Test: `cow: the sweeps keep up with commits that free many IDs` (40 commits each
    freeing about 900 IDs): a mutant with B6's fixed 512 a commit leaves 17,394 entries for
    1,078 blocks and fails the bound.
- 2026-12-08, adversarial round 1:
  - A reservation counts the BlockMap's share of a new block as B8 pays it, the batch of
    the pending IDs (`blockmap_cost_for()`), not U a block: a full store refused to remove
    the tail of a map ("they need 191 4K blocks with the reserve, the pool holds 115").
  - A sweep window that has no room is skipped (the sweep may wait); the flush is not.
  - The crash gate never reached a sweep (its stores have tens of BlockMap entries, and its
    snapshots are persistent). `MEMORIA_COW_DEAD_IDS_MIN` and `MEMORIA_COW_DEAD_IDS_SHARE`
    lower the trigger; `SWMR crash gate: Cow's BlockMap sweeps and batches` runs with 8 and
    1/16, transient snapshots and a churned image: its last gated commit sweeps.
  - The flush point moved after the history's update (its new IDs go in the batch); a
    mutation keeps room for the commit's updates and, if it is not a removal, for a removal
    (docs/error-model.md, "Failed mutations and space"). A Cow snapshot refused an upsert
    could not commit ("they need 55 4K blocks with the reserve, the pool holds 35").
  - A store opened for inspection finds its dead IDs as a writer does: `check()` took the
    BlockMap's dead entries for lost ones ("The BlockMap has 187 IDs of no live block").

