# OLTPStore on the block I/O stack

Status: accepted 2026-12-07; implemented (T1-T6) 2026-12-07 (the user: P1-P6 as proposed; everything is SWMR's but the
reclamation of blocks, "OLTPStore is expected to be very fast on writes for the lack of
counters; the price is that long transactions delay the release of memory, a tradeoff";
consistency points as SWMRStore's; concurrency as SWMRStore's now, parallelism later
reactor-wide; `set_async()` and `copy_to()` stay, see P9). Revised the same day, before
code, by what reading SWMR showed (P1, P3, P4, P10, the stages): the store is SWMR's code
with a second reclamation mode, not a store of its own beside it. Roadmap item 4 (the user, 2026-11-30: "build OLTStore the same
way" as SWMRStore on AIO; started 2026-12-07). Model: Logos ADR 0040, the OLTPStore row
("one transient branch, truncated from the back; no counters: an LMDB-style freelist by
transaction id and oldest reader; fast") and its items C3 (reclamation by a transaction-id
queue and the oldest reader), D3/D4 (durability), G1-G6 and G9 (history operations), I1
(one small commit per tick plus checkpoints).

## Why

SWMRStore keeps every committed snapshot until it is removed: a history container, branches,
and block counters, so a block shared by many snapshots is freed when its last one goes.
That costs on every commit (the counters' churn, a snapshot superblock, the history entry)
and is what a versioned, read-mostly store needs (ADR 0040 I2).

An OLTP load (ADR 0040 I1: a commit per tick, small, frequent; readers of the last few
commits) needs none of it. The last commit is the state; an older one lives only while a
reader reads it; a block replaced by a commit is free as soon as no reader and no durable
image can reach it. LMDB works this way, and its commits cost a few page writes.

## The skeleton today

`stores/include/memoria/store/oltp/` (4,700 lines) is a 2020-2025 sketch over
`io::BlockIOProvider`, which nothing implements; `stores/oltp/oltp_store.cpp` only
instantiates it. Most store functions are empty (`open()`, `begin()`, `flush()`,
`modify()` return nothing). What it settles, and this design keeps:

- CowLite: physical block ids.
- A linear history of snapshot descriptors (`OLTPHistory`: head, tail, `trim_history()` while
  the tail has no users).
- The eviction queue: a `Vector<UBigInt>` container in the snapshot, per commit a marker with
  its sequence id and the ids of the blocks it freed; `oltp::scan_eviction_queue()` (tested)
  releases the prefix older than the oldest reader.
- Blocks born in the transaction (`my_blocks_`) freed at once when freed again, and on abort.
- Consistency points by thresholds (`cp_allocation_threshold_`, `cp_snapshots_threshold_`,
  `cp_timeout_`).
- `modify(fn)`: a writer as a function.

What goes: `io::BlockIOProvider` and the `BlockIO*` classes (a second I/O abstraction for
what the cache and the device do, P1), the commented-out SWMR remnants (branches, history
container, snapshot removal). `set_async()` and `copy_to()` stay (P9).

## Decisions

### P1. SWMRStore's code, a second reclamation mode

Everything is SWMR's except the reclamation of blocks (P3): the price of no counters is that
a long transaction delays the release of memory. So the OLTP store is SWMRStore's code
(`SWMRStoreBase`, its snapshots, `BlockSWMRStoreBase`, `FileSWMRStore`) in a mode chosen at
create and kept in the header: `Reclamation::COUNTERS` (SWMR) or `Reclamation::QUEUE`
(OLTP). The mode changes what the code does at the few places where SWMR counts: the
writer's references, the removal of a block, the eviction of a snapshot, the counters at a
consistency point and at open, the history container. Store, cache, device are SWMR's A1
unchanged: `BlockCache` over an `IoQueue` over a `FileDevice` or `RamDevice`, the thread's
ring, write-back (A4), growth (A8), readahead (I3), the header slots and the crash gate.
CowLite only: physical ids, no BlockMap.

`IOLTPStore` is the interface (`create_oltp_store()`, `open_oltp_store()`); the object behind
it is a `FileSWMRStore<CowLiteProfile>` in QUEUE mode, and an adapter forwards to it. The
skeleton's classes (`stores/include/memoria/store/oltp/`) go.

### P2. One branch, no persistent history

- A **commit** publishes a new head: SWMR's snapshot superblock (a cache block, written only
  by a consistency point) and descriptor. No history entry, no counters; a commit without a
  consistency point writes nothing (A4).
- A **reader** (`open()`) takes the head and holds it: its descriptor stays in the linear
  history until the reader goes. `begin()` opens a writer on the head; one writer at a time.
- **Snapshot ids** are the sequence ids (`IOLTPStore::SnapshotID`). There are no branches,
  named snapshots or removal; `IBasicSWMRStore` (open, begin, check, describe) is the
  interface, plus `flush()` and `modify(fn)`.
- After a restart the store is its last consistency point: commits after it are lost (ADR
  0040 D3). `ConsistencyPoint::YES` on every commit gives D4.

### P3. Reclamation: the eviction queue, two conditions

**Which blocks a commit frees.** The history is linear and nothing shares a subtree, so a
block that the head reaches has one parent; a commit S frees exactly the blocks of S - 1 it
replaced or removed. The B-tree tells the store so by its reference protocol (`ref_block`,
`unref_block`), which QUEUE mode answers without counters on disk and without a reference
per child:

- `cow_has_counters()` is false: a copied node does not reference its children.
- `content_moved_from(id)`, a new store hook (default: nothing), called by the B-tree where a
  node's children went to another node: a copy (`ctr_cow_clone_path`, the root's too), a
  resize (`ctr_resize_block`), a merge (the merged source).
- The writer keeps, for the blocks the transaction touches only, the references it added or
  dropped (SWMR's `counters_`, in memory, dropped at commit) over a base of 1 for a committed
  block (its one parent) and 0 for a block born in the transaction. The references of
  holders (a batch insertion's list of new leaves, a root split's old root) need them; a
  copied node costs two, not two per child.
- A block whose references reach zero: a block whose content moved goes alone; any other
  takes its subtree with it (its children dropped in turn, as SWMR's `on_zero` does).

**Where a freed block goes.** A block born in the transaction returns to the pool at once
(SWMR's path). Any committed block, the allocation map's too, goes to the eviction queue
under the commit's sequence id S, with the superblock of S - 1 (a commit replaces it). (The
first draft gave the map's blocks SWMR's path; the queue covers them as well: the writer
reads the head's and the last consistency point's maps, both live snapshots, and one path is
less to test. Map nodes the release itself copies are queued under S, so a release never
feeds itself.)

**When it returns.** At the commit's prepare, the entries with S <= the oldest live sequence
are released: freed in the allocation map, inside the committing snapshot, as SWMR frees an
evicted snapshot's blocks (`touch_allocation_map`, `setup_bits`). The oldest live sequence is
the least of the readers' snapshots, the head's and the last consistency point's. That
covers both conditions:

- **R-readers**: no reader holds a snapshot older than S;
- **R-durable**: the last consistency point is at S or later. Until then the durable header
  reaches the block; reusing it and crashing would corrupt the image a restart opens (ADR
  0040 B2). The consistency point counts once its header is written; the one before it is not
  kept (SWMR keeps it to roll back the last consistency point, which QUEUE mode cannot: its
  blocks may be reused).

**The queue on disk.** In memory the queue is a list of (S, blocks). A consistency point
writes the entries not yet released, its own included, into the counters area of its header
slot: QUEUE mode has no counters, and SWMR's two areas (A10) hold an entry for every block of
the file, so the queue always fits, its write allocates nothing, and the area the other
slot's header vouches for is never touched. (The first draft had a chain of allocated blocks;
allocating them in prepare() would change the allocation map, whose copies are queued
entries again.) Each entry is a block's raw allocation metadata; the header holds the
area's position and the number of entries. At open there are no readers and every entry is
at or before the consistency point opened: the first commit releases them all.

A long reader holds reclamation back (ADR 0040 B2): the queue and the file grow while it
reads. The store's stats show the queue's length and the oldest reader's age.

### P4. Allocation: SWMR's allocation map and pool

The allocation map container and the pool serialized in the superblock (`AllocationPoolData`)
as in SWMR CowLite, so the transactional allocator, its tests and its inspection are reused.
A rollback frees the transaction's born blocks into the pool and drops its map changes
(nothing was published). LMDB's alternative (a free list only, plus the end of the file)
would be a second allocator to test; the map is a CoW container that a commit updates in a
few blocks.

### P5. Consistency points

As SWMRStore's, the same code: A5's steps over the store's dirty list (the dirty blocks in
position order, a barrier, the header slot `cp_sequence % 2` with a check word, a barrier),
open takes the valid slot with the higher sequence; `ConsistencyPoint` AUTO / NO / YES / FULL
on commit, AUTO by SWMR's thresholds (`cp_allocation_threshold`, `cp_snapshots_threshold`,
`cp_timeout`, the same defaults and setters); `flush()` and clean close make one. What differs
is what the header holds (P10) and that no counters are stored.

### P6. Concurrency

As SWMRStore's now (the user's model, 2026-12-06): one thread per store, concurrency only
between that thread's fibers, no locks in the hot path; parallelism comes later,
reactor-wide. The writer is a fiber mutex held from `begin()` to commit
or rollback; readers are fibers of the same thread and never wait for the writer. `modify(fn)`
runs `fn` on a writer and commits (or rolls back on failure): the form a reactor's request
uses (memory: swmr-writer-lambda).

### P7. Errors

`Expected` everywhere (docs/error-model.md); `reserve_blocks()` refills the pool as SWMR does
and fails with `OUT_OF_SPACE` only when the device cannot grow. A failed mutation leaves the
writer FAILED: only rollback.

### P8. Tests and costs

- The model test of the stores (`tests/model`) runs OLTP against the memory store: random
  containers and operations, commits with and without consistency points, readers kept and
  dropped, reopen.
- Laws of reclamation: a block reachable from a held reader or from the durable header is
  never reused (a checker walks both and the allocation map after every commit); the queue
  drains when the readers go and a consistency point passes.
- The crash gate (SWMR's A10, `CrashDevice`): a crash at every write of a consistency point
  opens the previous or the new one, and `check()` passes.
- Costs: `swmr_io_bench`'s commit and scan modes for OLTP, against SWMR CowLite (instructions
  per commit, callgrind) and LMDB, on the NVMe and on a CPU heap.

### P9. Durability mode and copies

- `set_async(bool)`: the store's default for `ConsistencyPoint::AUTO`. Asynchronous (the
  default): AUTO is SWMR's thresholds, a commit is durable at the next consistency point (ADR
  0040 D3). Synchronous: AUTO makes every commit a consistency point (D4). An explicit NO, YES
  or FULL is not changed.
- `copy_to(path, with_compaction)`: a new store file with the head's state, written from a
  reader's snapshot, so the writer goes on meanwhile. With compaction the blocks are placed
  anew, densely, in the order of a walk of each container (a scan of the copy reads forward);
  without it each block keeps its position (a file copy of the live blocks). The copy is made
  durable (a consistency point) before `copy_to()` returns.

### P10. The header

SWMR's superblock with two fields: the reclamation mode and the queue's position and length
(format 4, no migration, as formats 2 and 3). In QUEUE mode the history root and the BlockMap
root are unset; the counter areas hold the queue.

## Stages

- T1. The B-tree's side of P3: `content_moved_from()` at the copy, resize and merge sites
  (SWMR, memory and LMDB unchanged: their tests green, the write path's instructions
  unchanged).
- T2. QUEUE mode (P1-P3, P10): the writer's references and removals, the in-memory queue and
  its release, the history without a container, open; `create_oltp_store`,
  `open_oltp_store`, `IOLTPStore`; the model test against the memory store.
- T3. The queue on disk, `check()` in QUEUE mode and the laws' checker (every allocated block
  reachable from a live snapshot or queued; nothing reachable from a live snapshot or the
  last consistency point reused); the crash gate.
- T4. `flush()`, `modify(fn)`, the thresholds' tests.
- T5. Inspection (datascope relations as SWMR's), costs (P8). (The skeleton went in T2: its
  `IOLTPStore` was replaced.)
- T6. `set_async()`, `copy_to()` (P9).

## Costs

Measured 2026-12-07 with `benchmarks/swmr_io_bench.cpp` (kinds `lite`, `oltp`, `lmdb`; mode
`aged` new). The build is `build/release`. Times are medians of three runs on the NVMe
(Samsung 970 Pro, ext4, `O_DIRECT`). Memoria's stores run on the ring with a CPU
heap (`ring heap`). LMDB is the mmap store as it is; its page cache is dropped before a cold
scan. Map<BigInt, BigInt> throughout.

### Instructions per 100 commits of 100 random upserts (callgrind on `run_commits`, /dev/shm)

| consistency point | CowLite | OLTP | LMDB |
|---|---|---|---|
| none | 120,234,443 | 110,868,250 (−7.8%) | 102,987,655 |
| every commit | 130,880,235 | 134,645,638 (+2.9%) | 102,989,355 |

LMDB's sync costs no instructions; its durability is an `fdatasync` in the kernel.

### Commits on the NVMe, us per commit (300 commits of 100 upserts, a fresh map)

| consistency point | CowLite | OLTP | LMDB |
|---|---|---|---|
| every commit (LMDB: synchronous) | 7,687 | 7,204 | 4,787 |
| every 50th (LMDB: a sync every 50th) | 709 | 688 | 338 |
| none (LMDB: `MDB_NOSYNC`) | 465 | 431 | 234 |

A durable commit is two device barriers in both stores. SWMR's are A5's: an `fdatasync`
after the blocks, then the header with `RWF_DSYNC` (a FUA write, `O_DIRECT`). LMDB's are an
`fdatasync` after the pages, then the meta page through a second descriptor opened
`O_DSYNC` (buffered).

- **The first numbers were wrong (3,605 us for LMDB).** Memoria's LMDB store passed
  `MDB_CREATE` to `mdb_env_open()`. That is a flag of `mdb_dbi_open()`; its value,
  0x40000, is `MDB_NOMETASYNC` among the environment's flags. So a created store wrote its
  meta page unsynced, and the next commit's `fdatasync` made it durable: one barrier a
  commit, and a crash could lose the last commit. Fixed 2026-12-07; the table has the
  fixed numbers. A store opened by `open_lmdb_store()` was not affected.
- **The barriers on this drive** (Samsung 970 Pro: volatile write cache, FUA supported),
  means of 200, from a probe of the two patterns on the same file system:

  | | ms |
  |---|---|
  | `fdatasync` after 64 KiB written into blocks never written (`posix_fallocate`'s unwritten extents) | 3.65 |
  | the same into blocks written before | 1.20 |
  | the header: a 4 KiB `O_DIRECT` write with `RWF_DSYNC` (FUA) | 2.08 |
  | the header: the same write, then `fdatasync` | 1.15 |

  In the commits above: SWMR's `fdatasync` 4.07 ms, its header 2.15; LMDB's `fdatasync`
  3.32 ms (its file grows), its meta write 1.08.
- **What is left of the difference** is how SWMR places its barriers, not how many there are.
  - A fresh store writes into unwritten extents, and ext4 commits its journal at each
    `fdatasync` to convert them. Once every block has been written, that cost is gone, so
    it belongs to a fresh store.
  - A FUA write costs this drive twice a write and a flush.
  - Together that is about 3.5 of the 7.2 ms. O5 below.

### An aged store (`aged`: 2,000,000 entries appended, then 1,000 commits of 100 random upserts over twice the key range, a consistency point every 100th)

| | CowLite | OLTP | LMDB |
|---|---|---|---|
| commit, us | 2,910 | 1,394 | 1,194 |
| cold scan of a fresh map, ns per leaf (2,000,000 entries) | 1,689 | 1,677 | 4,521 |
| cold scan, aged, ns per leaf (16,924 leaves; LMDB 17,589) | 5,401 | 5,275 | 9,688 |
| `copy_to`, without compaction: time, ms | | 1,514 | 25.6 |
| its cold scan, ns per leaf | | 5,487 | 7,125 |
| `copy_to`, with compaction: time, ms | | 1,449 | 26.4 |
| its cold scan, ns per leaf | | 1,714 | 6,300 |
| the copy's file, MiB | | 4,096 | 74 / 71 |

- **Commits in a big tree.** OLTP's commit costs half of CowLite's here. CowLite's counters
  take a read-modify-write per child of every copied branch node, and in a tree of 17,000
  leaves a commit copies many of those nodes. OLTP's eviction queue held 17,019 blocks at
  the end. LMDB is 14% faster.
- **Scans.** A scan of a fresh map costs the same in both reclamation modes, at 37% of
  LMDB's. Aging scatters the leaves: three times the cost per leaf, as for LMDB, which
  stays at 1.8 times OLTP's.
- **The copy with compaction** reads forward. Its scan costs what a fresh map's does (1,714
  against 1,677), a third of the aged store's. The copy without compaction keeps the
  layout, as P9 says.
- **`copy_to` is slow: 1.5 s against LMDB's 26 ms.** The copy walks the tree a block at a
  time through the cache, by synchronous `preadv` (41,206 calls for both copies), with no
  readahead. The copy without compaction then writes every block with a `pwrite` of its own
  (17,131 calls).
- **The copy's size.** The copy has the size of the source's file: the head's image needs
  every position, and the compacted copy is created at the same size. LMDB's copy is the
  used part.
- O3 and O4 below are about those last two.

## O5: cheaper barriers (2026-12-07)

The two barriers of a durable commit stay. What changes is how a file device makes them.

- **B1. FUA is a write followed by `fdatasync` by default.**
  - `FileDevice::limits().native_fua` is false unless `FileDeviceOptions::native_fua` asks
    for it, or the environment sets `MEMORIA_DEVICE_FUA=native` (for drives where a FUA
    write is cheap: power-loss protection).
  - The synchronous driver already emulates a FUA write when the device has no native FUA
    (`execute_transfer`).
  - The ring driver did not: it always set `RWF_DSYNC`. Now, without native FUA, it links
    the write to an `fdatasync`. A transfer is then up to three linked operations:
    `fdatasync` for PREFLUSH, the write, `fdatasync` for FUA. The short-transfer check
    applies to the write's completion only.
  - The law R3 is unchanged (a FUA write is durable when it completes). The CrashDevice has
    no native FUA, so the crash gate has always checked this path.
- **B2, withdrawn 2026-12-07.** It was: a new file's space written with zeros once, so that
  a commit's `fdatasync` has no unwritten extents to convert. The user: «Не надо нулями на
  SSD забивать, наверное. Это же лишний wear leveling.»
  - It costs a write of the whole file, wear the store gains nothing from.
  - The cause it treated is elsewhere. Counted with `strace` over 2,000 durable commits,
    a commit writes 114 blocks (OLTP; CowLite 128), and 97 (98) of them go to positions
    never written before. The writes walk through the file: 1.26 GiB after 3,000 commits.
  - So the extents stay unwritten not because the file is fresh. Allocation does not
    reuse the blocks the commits free. That is O6.
- **Laws and tests.**
  - The io_queue tests: a file device's default limits, and a FUA write through the ring
    driver with and without native FUA is durable and reads back. The latter is checked
    on a real file: the bytes, and the completion count.
  - The crash gate and the full suite as they are.
  - Costs: the commit table again, and `strace -T` on a commit (the barriers' times).
- **Results.** Medians of three runs on the NVMe, 300 commits of 100 upserts, us per commit,
  a consistency point every commit:

  | | CowLite | OLTP | LMDB |
  |---|---|---|---|
  | before O5 | 7,687 | 7,204 | 4,787 |
  | B1 (emulated FUA) | 6,720 | 6,359 | |
  | B1 + B2, for reference (B2 withdrawn) | 4,435 | 4,108 | |

  B1 saves the FUA write's extra (about 0.9 ms). The rest of the difference to LMDB is the
  `fdatasync` over first-written extents: the first lap of a fresh file (O6). In the steady
  state a durable OLTP commit is 4.4 ms against LMDB's 5.7.

## O7: young blocks (2026-12-07)

**The problem.** A consistency point of the aged store (docs/raw-device-design.md, P4)
wrote 17,000 blocks of OLTP, 7,800 of CowLite: OLTP wrote the copies that later commits
had replaced, dead, because P3's R-durable held them in the queue, and so in the cache,
until the consistency point. That is 2.2x the bytes on the SSD.

**The rule.** R-durable is needed for a block the durable header reaches: one born at or
before the last consistency point C. A block born after C, in a commit C < B, and freed by
commit S is reached by the snapshots in [B, S) only, never by a header the store may open
(the next consistency point is S or later and doesn't reach it). So:

- **Y1.** A committed block a commit S frees goes to the *young* entries when it was born
  after the last consistency point C; to the queue of P3 otherwise. Young entry S records
  C.
- **Y2.** Young entry S, young after C, is released when the head is at S or later and no
  reader holds a snapshot in (C, S). No consistency point is waited for.
- **Y3.** Born after C means: allocated by a commit after C. The store keeps the blocks
  committed since the last consistency point (their raw allocation metadata, superblocks
  included), from the writer's allocations at commit, and clears them at a consistency
  point; after an open it is empty and every block is old. The consistency point's
  allocation map can't tell: a position it has allocated may have been freed and hold a
  new block (a first version used the map, and its pool, and was wrong both ways: unsafe
  when a reader older than a later consistency point held a young block, useless in a
  store that reuses its positions).
- **Y4.** A consistency point writes the young entries into its header's area with the
  others; after an open they are old entries. `copy_to` writes both. `check()` and
  `eviction_queue_blocks()` count both.
- **Y5.** A snapshot older than the last young entry released is not readable
  (`ISWMRStore::open(id)` over QUEUE: "no longer readable"); the store drops such
  snapshots from its history already, so this is a guard.

**Laws and tests.** `model.store.oltp.young`: commits without consistency points don't grow
the queue, a reader between C and the head reads its snapshot while commits replace it,
then its blocks are released; a crash copy opens at C. "QUEUE: young blocks are released
before the next consistency point" (`trim_test.cpp`): `open(id)` while held, refused after.
`check()` has the law (Y1): every block the last consistency point reaches is reached by
the head or waits in the queue of P3, never in the young entries. A mutant that calls every
block young fails `model.store.oltp`, `model.store.oltp.young`, `model.store.growth.oltp`
and the trim tests' checks; the crash gate alone did not catch it (it reuses no position
between consistency points, and a reopened image has no young entries).
`model.store.oltp` ran 60 seeds.

**Costs.**

- The aged store (`aged oltp ... 2000000 1000 100 ring`), us per commit, and the device's
  bytes written by the run: on the partition 1092 → 893 from 2 MiB (636 → 357 MiB), 1123 →
  1027 from 1 GiB; on tmpfs 911 → 779 and 738 → 688. The eviction queue at the end: 16,896
  → 7,788 blocks.
- Durable commits (`commit oltp ... 3000 100 yes mb=2`, partition): 4,486 → 4,523 us, the
  same.
- Instructions (callgrind, `commit oltp /dev/shm/... 300 100 <mode> mb=64`, run_commits
  inclusive, O7 off → on): `every10` 494,976,786 → 485,701,203 (-1.9%); `no` 440,091,026 →
  476,433,912 (+8.2%): without consistency points nothing was released before, the work
  piled up in the queue; now each commit frees what the one before replaced.

## Open

- O1. A write-ahead log for durable commits cheaper than a consistency point (D4 at the cost
  of a log append and one barrier instead of a header and two). **Closed 2026-12-11, not
  needed** (the user: «Там CoW, который выполняет функции WAL. Отдельный WAL не нужен»).
  - Copy-on-write with an atomic header switch already does what a log does. A separate WAL
    would write the data twice and add replay, truncation and a recovery path of its own.
  - After O5 and O6 a steady durable commit costs 4.4 ms, LMDB's (also shadow paging, no
    WAL) 5.7 ms.
  - Frequent small commits take the non-durable commits with a periodic consistency point
    (AUTO and its threshold).
- O2. A reader in another thread (ADR 0040 B3): waits for the reactor-wide parallelism
  design.
- O3. A faster `copy_to`: the walk by levels reading a level's blocks in batches, ahead of
  the copy (the readahead of a scan, docs/io-stack-design.md I3), and the copy's blocks
  written in runs. Costs: the Costs section, 1.5 s for 2,000,000 entries against LMDB's 26 ms.
- O5. The commit's barriers (Costs, commits). Accepted and done 2026-12-07 (the user: «да,
  делай O5»). See "O5: cheaper barriers".
- O6. Why commits write to never-written positions. Explained 2026-12-07; no change.
  - **The refill policy.** A refill (`PkdAllocationMap::populate_allocation_pool()`)
    starts at the first map leaf that has a free unit of the requested level. Within that
    leaf it takes the free runs from the top level down: the largest first. The pool's
    slots fill with big extents of space never used, and the blocks the commits free,
    single 4 KiB holes, wait in the map until that space runs out. So allocation walks
    through the file once.
  - **What the policy buys.** A commit's blocks are contiguous: 2 to 4 transfers per
    commit, not one per block (about 100).
  - **What it costs.** On ext4 only the first lap costs extra: each `fdatasync` converts
    unwritten extents and commits the journal. On a 256 MiB file (`swmr_io_bench ...
    mb=256`), an OLTP commit's `fdatasync` takes 2.6-2.8 ms for the first ~900 commits,
    then 1.76 ms.
  - **The steady state.** Durable commits 1,000-4,000 on that file, us per commit, by the
    difference of a 1,000-commit and a 4,000-commit run:

    | | CowLite | OLTP | LMDB |
    |---|---|---|---|
    | the steady state | 4,937 | 4,383 | 5,725 |

    LMDB grows slower with the tree: its `fdatasync` writes its buffered pages (3.1 →
    3.8 ms over 3,000 commits).
  - **The tables above measured the first lap of a 4 GiB file,** which lasts about 10,000
    commits of 100 upserts.
  - Not taken:
    - Zeros over a new file (O5 B2): wear.
    - Allocation below a high-water mark first: the first lap's cost goes, but a commit's
      writes scatter into the holes.
  - A file that grows with its data, instead of being created at its full size, would
    make the first lap as long as the data's growth. That is for when SWMR files grow.
  - Done by SWMR file growth (docs/swmr-file-growth-design.md, F3): 3,000 durable commits
    of 100 upserts from a 2 MiB file cost OLTP 4.6 ms (6.5 from a 4 GiB file), CowLite 5.0
    (6.9); LMDB 5.7. The file ends at 20 MiB, LMDB's at 9.4 MiB.
- O7. Young blocks. Accepted and done 2026-12-07 (autonomous work on the user's plan:
  «давай P4 и дальше работай автономно по своему плану»). See "O7: young blocks".
- O4. Done with SWMR file growth: the compacted copy starts at the smallest store and grows
  to its data (68 MiB for the aged 2M-entry map, which was 4 GiB), and the plain copy has
  the head's store size (162 MiB for the same store grown from 2 MiB).

## Progress

- T1, 2026-12-07: `ICowStore::content_moved_from()` (default nothing) and
  `ctr_content_moved_from()` (the CoW part calls the store, the no-CoW part nothing) at the
  copy (the root's too), resize and the two merges. SWMR's commits (`swmr_io_bench commit
  <cow|lite> ... 100 100 no`, callgrind on `run_commits`, 100 commits): Cow 235,905,191 ->
  236,410,720 (+0.2%), CowLite 120,037,335 -> 120,065,480 (+0.02%).
- T2, 2026-12-07, with T3's queue on disk and `check()`:
  - `SWMRReclamation` (`SWMRParams::reclamation()`), superblock format 4; the writer's
    `queue_refs_` (references over the base of P3), `remove_block()` to the pool or the
    queue, the release in prepare(); the store's queue, written at every consistency point
    and read at open; the history tree's `oldest_live_sequence()` (readers count their uses
    of a descriptor), CP2 forgotten; branches, persistent snapshots, clones and imports
    refused in QUEUE mode; `check()` over the live snapshots, the queued blocks allocated.
  - `IOLTPStore` (`create_oltp_store`, `open_oltp_store`, `is_oltp_store`) over
    `FileSWMRStore<CowLiteProfile>`; `set_async()` and `modify()` too; `copy_to()` waits for
    T6. The skeleton (`stores/include/memoria/store/oltp/` but `eviction_queue_scan.hpp`, and
    `stores/oltp/`) removed.
  - Tests: `model.store.oltp` (writes, rollbacks, held readers, reopen, crash copies with the
    last consistency point's content, sync/async, check every 8 steps),
    `model.store.oltp.reclamation` (3,000 commits in a 16 MiB file; a held reader's blocks wait
    and return), `model.store.oltp.unsupported`.
  - Costs (`swmr_io_bench commit <lite|oltp> ... 100 100 <no|yes>`, callgrind on
    `run_commits`, 100 commits of 100 upserts): no consistency point, CowLite 120,508,185,
    OLTP 111,137,060 (-7.8%); a consistency point each, 131,170,656 and 134,901,121 (+2.8%,
    the queue's write). SWMR unchanged: Cow 235,583,135, CowLite 120,511,373.
- T3, 2026-12-07: `check()` in QUEUE mode adds the laws of P3: a block the head reaches has
  one parent; the queue holds no block twice and none the head reaches (with T2's: every
  block the head's map holds is reached by a live snapshot or queued). The crash gate
  (`swmr_crash_test.cpp`) runs on `SWMRProfileKind::OLTP` too: every device operation of the
  workload, kill and lose, opens at the predicted consistency point, checks and commits.
  A mutation (entries released one sequence early) fails `model.store.oltp` at step 120.
- T4, 2026-12-07: `IOLTPStore::set_cp_snapshot_threshold()`, `set_cp_allocation_threshold()`,
  `set_cp_timeout()` (SWMR's thresholds); `model.store.oltp.thresholds`: a copy of the file
  (a crash) has the content of the last consistency point the thresholds made (every 4th
  commit; a commit allocating past 200 blocks; a timeout of 0; every commit when
  synchronous), and `modify()` rolls back on a throw.
- T5, 2026-12-07: datascope detects an OLTP store (`is_oltp_store()`, kind `oltp`) and reads
  it as SWMR's CowLite: the head's snapshot, its containers and nodes, `checks`; the
  `superblocks` relation has `reclamation`, `eviction_queue_pos`, `eviction_queue_size`
  (`SWMRSuperblockInfo` too). `store_relations.oltp_store` over the fixture's OLTP store. The
  costs are T2's (P8).
- T6, 2026-12-07: `set_async()` (T2: `sync_commits`, AUTO makes every commit a consistency
  point) and `copy_to(path, with_compaction)`. Without compaction,
  `BlockSWMRStoreBase::write_head_image()`: every block the head reaches at its position, read
  through the cache, the head's superblock, its eviction queue in the slot's area, and a header
  that is a consistency point of the head; the copy's first commit frees what the head's map
  holds and the head does not reach. With compaction, a new store: each container's blocks
  copied by `SWMRStoreWritableSnapshotBase::import_compacted()` in the order of a walk by
  levels (the leaves last, left to right, allocated in that order from the new store's pool),
  their children's ids resolved to the copies (`cow_resolve_ids`). Both are written while the
  writer may hold an open snapshot (one thread: the copy is taken between its steps).
  `model.store.oltp` copies the head both ways, opens, checks, commits into the copy and checks
  again. With T6 the stages are done; O2 stays open (O1 closed 2026-12-11: CoW does a log's
  work).
- Costs, 2026-12-07: the section above. The LMDB store's environment flags fixed
  (`MDB_CREATE` was `MDB_NOMETASYNC`); the commit table and the barriers analysis are after
  the fix. `swmr_io_bench` got the kinds `oltp` (through
  `IOLTPStore`) and `lmdb`, and the mode `aged`.
- O5, 2026-12-07: FUA emulated by default (`FileDeviceOptions::native_fua`,
  `MEMORIA_DEVICE_FUA=native`; the ring driver links the write to an `fdatasync`). B2 (a new
  file prewritten with zeros) was withdrawn the same day. A durable commit: 7.2 → 6.4 ms
  (OLTP), 7.7 → 6.7 ms (CowLite). O6 opened.
- O6, 2026-12-07: explained, not changed. The pool takes a map leaf's largest free runs
  first, so the first lap of a file writes never-written extents. Steady state: a durable
  commit is OLTP 4.4 ms, CowLite 4.9, LMDB 5.7. `swmr_io_bench` got `mb=<N>`.
