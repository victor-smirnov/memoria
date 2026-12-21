# The SWMR stores: a normative specification

Status: normative draft
Date: 2026-12-08

Purpose: one statement of what the SWMR block stores (profiles Cow, CowLite, and OLTP, which
is CowLite with QUEUE reclamation) MUST do, over every backend (file, raw partition, RAM
device, crash device) and driver (synchronous, io_uring). It is the basis for adversarial
review rounds: a round takes a law, finds an algorithm of Part B or a scenario of Part C that
could break it, and writes a test. The design documents hold the reasons and the costs; this
one holds the laws. Where the design documents and the code disagree, the law is the
documents' intent, followed by "Open: code does X". The index of those notes is in Part E.

Sources: docs/swmr-aio-design.md (A1-A11, S1-S6), docs/io-stack-design.md (Q1-Q8, I1-I3),
docs/swmr-file-growth-design.md (G1-G5), docs/allocation-pool.md, docs/cow-block-ids.md
(B1-B9), docs/oltp-store-design.md (P1-P10, O5, O7), docs/raw-device-design.md (R1-R6,
D1-D4), docs/error-model.md ("Failed mutations and space" and the round notes of
2026-12-08). The code is `stores/include/memoria/store/{swmr,device}/` and
`stores/common/{block_cache,io_queue,ring_driver,block_device}.cpp`.

## 0. Conventions and terms

- MUST, MUST NOT, MAY as in RFC 2119. A law is a numbered statement; a law that names an
  error code fixes the code.
- Three outcomes of a failure, and only three:
  - **recoverable**: an `Expected` error (or, while the store layer still throws, the error
    thrown), with a code: `OUT_OF_SPACE`, `CORRUPT_DATA`, `CONFLICT`, `INVALID_ARGUMENT`,
    `NOT_FOUND`, `UNSUPPORTED`, an I/O code. The store and its other snapshots stay usable
    unless the law says otherwise.
  - **poisoned snapshot**: the writable snapshot becomes FAILED; only `rollback()` (or its
    destruction) is accepted; the store stays usable.
  - **broken invariant**: a programming error; the process terminates (`panic`,
    `MEMORIA_ASSERT`). Data read from a device MUST NOT be able to cause this (ER3).
- **Position**: a byte offset on the device; positions of blocks are multiples of 4 KiB.
  **L0 block**: 4 KiB. **Level k**: a block or allocation unit of 2^k L0 blocks
  (k in [0, 8]; 9 levels). A block of level k starts at a multiple of its size.
- **Extent** (`AllocationMetadata`): (position in L0 blocks, size in units, level).
- **Header**: positions [0, 8 KiB): slot 0 at 0, slot 1 at 4 KiB.
- **Consistency point (CP)** with sequence c: a durable state of the store named by the
  header slot c % 2. **CP1**: the newest CP of this process (the history's
  `consistency_point1`); **CP2**: the one before (`consistency_point2`; never kept in QUEUE
  mode).
- **Head**: the last committed snapshot on any branch. **Writer**: the one active writable
  snapshot. **Reader**: a read-only snapshot.
- **Reclamation mode**: COUNTERS (SWMR Cow and CowLite: block reference counters, a history
  container, branches) or QUEUE (OLTP: one branch, an eviction queue, no counters). Chosen at
  create, kept in every superblock.
- **Reached**: a block is reached by a snapshot when a walk from the snapshot's superblock
  roots (directory, allocation map, history, BlockMap) arrives at it, or it is the
  snapshot's superblock. A header reaches what its superblock's snapshot reaches plus its
  counters area.
- **Openable header**: a slot that passes HS2; the store opens the openable slot of the
  higher CP sequence.

---

# Part A. Data structures

## A1. Devices

Representation: `BlockDevice` (block_device.hpp): `alignment()`, `size()`, `max_size()`,
`read`, `write`, `readv`, `writev(fua)`, `barrier()`, `grow(n)`, `discard(pos, len)`,
`limits()` {max_bytes, max_segments, native_fua, depth, discard}. Implementations:
`RamDevice` (own buffer or a caller's region), `FileDevice` (a file or a block device:
`pread`/`pwritev2`/`fdatasync`/`posix_fallocate`; O_DIRECT where taken, always on a
partition), `CrashDevice` (tests).

Laws:

- **L1 read after write.** `read(p, n)` returns the bytes of the last write covering them;
  bytes never written since `grow()` read as zero (except after L5).
- **L2 bounds.** A read or write past `size()` fails with `INVALID_ARGUMENT`. `size()`
  changes only by `grow()`, which never shrinks and keeps the bytes below the old size.
- **L3 durability.** A write followed by a completed `barrier()` survives a crash. A write
  not so followed may survive whole, torn at any 512-byte sector, or not at all.
- **L4 vectors and FUA.** `readv`/`writev` are the segments laid end to end; a `writev` with
  `fua` that completes is durable by itself. Without `native_fua` it is emulated as write
  then barrier (the default on files and partitions, O5 B1).
- **L5 discard is a hint.** After `discard(p, n)` a read of the range returns unspecified
  bytes until it is written (`RamDevice` and `CrashDevice`: `DISCARDED_BYTE`); a device
  that can't discard does nothing; a failure to discard is not an error of the store.
- **L6 growth bound.** `grow(n)` with `n > max_size()` fails with `OUT_OF_SPACE` and changes
  nothing; a partition's `max_size()` is its capacity (`BLKGETSIZE64`), a caller's region
  its length, a file's unbounded (the file system may still fail with `OUT_OF_SPACE`).
  `grow()` retries on `EINTR`.
- **L7 alignment.** Positions, sizes and buffer addresses are multiples of `alignment()`
  (the logical block size rounded up to 4 KiB); a violation is a programming error.
- **L8 ownership.** A writer's `FileDevice` on a partition is opened `O_EXCL`; a file store
  takes an exclusive file lock (a second writer: "already locked"); an inspection takes a
  shared lock that conflicts with a writer (when asked) and opens O_RDONLY.
- **L9 partitions.** `create` on a partition refuses a file-system signature in the first
  64 KiB unless `overwrite`; it does not truncate: it discards the partition and gives the
  device `initial_size`; an open gives the device the whole partition, and the store's own
  size comes from its header (FG1).

`CrashDevice` model (the crash gate's): operation K (a write, barrier or discard) and all
after it fail; the survivor is, in **kill** mode, every write before K plus write K torn to
its first half (whole sectors); in **lose** mode, only writes followed by a completed
barrier. A discard before K is in the survivor in both modes, in its order among the
writes.

## A2. The I/O queue and its drivers

Representation: `IoQueue` (one per cache, so one per store), `IoRequest` {op READ | WRITE |
FLUSH | DISCARD, class SYNC_READ | CHECKPOINT | WRITEBACK | READAHEAD, flags PREFLUSH |
FUA, pos, buffer or length, done, context}, `IoTransfer` (merged requests), `IoDriver`
(`SyncDriver`, `RingDriver`, the tests' `SimDriver`/`FiberDeviceDriver`).

Laws (io_queue.hpp R1-R5, the scheduler's S1-S5):

- **IQ1 (R1)** A request completes exactly once, with its status, on the thread that
  completes its transfer.
- **IQ2 (R2, epochs)** Writes have no order among them, except: a FLUSH or a PREFLUSH write
  closes an epoch; it dispatches after every write of earlier epochs completed, and writes
  of later epochs dispatch after it completes. Reads are not ordered. A FUA write is not an
  ordering point and is never merged.
- **IQ3 (R3)** A write completed before a FLUSH (or PREFLUSH write) is submitted is durable
  when that request completes; a FUA write is durable when it completes.
- **IQ4 (R4)** Requests merged into one transfer complete with its status: the first part
  gets the driver's error, the others an error of the same code naming the transfer.
- **IQ5 (R5)** A DISCARD is ordered as a write, never merged, carries a length and no
  buffer; a write over its range is submitted only after it completes.
- **IQ6** Within one plug stretch (between ordering requests), overlapping READ/WRITE
  requests are a programming error (terminates).
- **IQ7 (S1)** A SYNC_READ submitted while lower classes wait is the next transfer.
- **IQ8 (S2)** Every request dispatches within its class deadline (SYNC_READ 50 ms,
  CHECKPOINT 500 ms, WRITEBACK 2 s, READAHEAD 200 ms) plus the service time of the transfers
  in flight.
- **IQ9 (S3, tags)** Transfers in flight ≤ `depth`; writes, flushes and discards ≤ `depth -
  read_reserve` (`depth / 4`).
- **IQ10 (S4)** A READAHEAD request is refused (REFUSED) at submission exactly when
  `readahead_max_queued` (64) requests are queued.
- **IQ11 (driver)** `RingDriver`: a PREFLUSH write is a linked `fdatasync` + `writev`; FUA is
  `RWF_DSYNC` when native, a linked `writev` + `fdatasync` otherwise; a short transfer is
  finished synchronously and its error is the transfer's; with no ring on the thread it
  behaves as `SyncDriver`. A discard on a partition goes as `BLOCK_URING_CMD_DISCARD` in
  batches (one started while others are in the kernel is held until they complete); a kernel
  that refuses the command switches the driver to a helper thread issuing `BLKDISCARD` that
  touches the device only; in a file, `fallocate(PUNCH_HOLE | KEEP_SIZE)`.
- **IQ12 (waiting)** A fiber waiting for its request suspends; the thread's main context
  over a ring waits by reaping. No wait blocks the thread on another fiber's work: with
  nothing in flight, a reaping context lets the other fibers run (`wait_some()`); blocked on
  a fiber primitive (a writer's mutex), it is reaped for by the scheduler's idle hook
  (`Scheduler::set_idle_hook()`, installed by `RingDriver`).

## A3. The block cache

Representation: `BlockCache`, one per store, keyed by position. `CacheEntry`: pos, an
aligned buffer of the block's size, `pins`, state LOADING | CLEAN | DIRTY | WRITING | FAILED,
`referenced` (CLOCK), `redirtied`, `discarded`, `prefetched`, `held`, `listed` (on the dirty
list), a wait list. `CachePin`: a move-only pin. Bound in bytes (`SWMRParams::cache_size`,
256 MiB by default; `MEMORIA_SWMR_CACHE_BOUND` overrides; 0 is the zero-bound oracle).
Write-back controller thresholds `dirty_background`, `dirty_limit` (0: off, the default).

Invariants (C1-C7 of block_cache.hpp, and the store's use of them):

- **BC1 (C1)** A pinned block's bytes are the last its holders wrote, or the device's when
  it was loaded.
- **BC2 (C2)** `get()` after any evictions returns the bytes last written to the block
  (through the cache or on the device) unless it was discarded.
- **BC3 (C3)** After `flush()` the device holds every non-held dirty block's latest bytes, and
  no non-held block is dirty.
- **BC4 (C4)** `resident_bytes() ≤ bound` after a shrink with nothing pinned or held (held
  blocks, BC14, stay until the commit or the rollback: at most the dirty set of the prepare); a shrink past
  the bound goes down to `bound - min(bound / 32, WRITE_BACK_BATCH blocks)` and writes its
  dirty victims in one plug (W3).
- **BC5 (C5)** A write that ends never makes CLEAN a block marked dirty after the write
  started (`redirtied`).
- **BC6 (C6)** With the controller on, after `create()` returns `dirty_bytes() ≤
  dirty_limit` unless the excess is pinned or its writes failed.
- **BC7 (C7)** A prefetched block, when first got, has the device's bytes and is validated
  then, as a loaded one; a failed or refused prefetch leaves nothing resident.
- **BC8 pins** A pinned entry is never evicted, never moved. A write-back started before a
  pin may carry bytes the holder changes during the transfer: the block is then dirty again
  (redirtied) and written whole later; the torn image is at a position free in CP1 (BC12).
  An entry that leaves the map while pinned (overlapped by `create()`, discarded, cleared) is
  **detached**: its holders keep its bytes, it is CLEAN for them and never written.
- **BC9 one write per position** At most one write of a position is in flight: a block is
  WRITING while any write of it is in flight; `create()` over a position waits out a write
  or load in flight there; `flush()` waits out a block's WRITING before writing it.
- **BC10 placement** A block's size is a power of two in [4 KiB, max_block_size], its
  position a multiple of its size; `create()` removes every resident block it overlaps
  (stale bytes are never written over the new block). A resident block asked for with
  another size is `CORRUPT_DATA` (not a panic): data, not the cache's invariant.
- **BC11 dirty list** DIRTY and WRITING non-discarded, non-held entries are on the dirty
  list, in the order they became dirty (a failed write, a released hold or a controller's
  write puts the block at the tail); `dirty_count()` and `dirty_bytes()` are its size and
  bytes. A dirty block is always listed unless held.
- **BC12 eviction safety (A4)** A dirty block MAY be written to its own position at any time
  before the next CP: its extent was free in CP1's map (it was allocated after CP1), so the
  write destroys nothing an openable header reaches (with HS5).
- **BC13 discard (R6)** `discard(pos)` forgets the block's bytes: never written back; a
  pinned one stays readable, CLEAN, to its holders. A block is discarded only when nothing
  reaches it (it is free in the head's map or was born and removed by the writer).
- **BC14 held (R6)** A block that a prepared commit frees is `held`: dirty, never written
  (not by `flush()`, an eviction or the controller), off the dirty list (not counted against
  the dirty limits); `commit()` discards it; `rollback()` releases it dirty and listed.
- **BC15 writer reloads** A block of the writer's own snapshot (and the writer's superblock)
  that is loaded again after an eviction is marked DIRTY at load: it is changed in place.
- **BC16 load validation** A miss validates the block (store validator, then the caller's)
  before it is visible; a failed load leaves nothing resident and fails the `get()` (a
  waiter retries the load and fails with the cause). An inspection records a failure and gives the block only to raw reads (ST5).
- **BC17 single thread** One thread uses the cache; its fibers switch only where they block;
  no locks and no atomics.
- **BC18 seals** (docs/merkle-design.md S1-S3) A block with a seal kind is sealed by the store's
  sealer before each of its writes (flush, eviction write-back, the controller; `copy_to`
  seals what it writes): a node in its header (XXH3-128 of its bytes, the cache traits, the
  reference counter and the seal hashed as zeros), a superblock copy by its check word, a
  counters or eviction queue block in its last 16 bytes. A load verifies the seal before any
  other check (BC16): a mismatch is CORRUPT_DATA. A writer's own block reloaded after an
  eviction is verified by its seal (it skips the rest of the validation, BC15) and by the seal
  its write was recorded with (W1; review MR-3: a block not the one written is CORRUPT_DATA). A
  block loaded by its ID alone (no reference to check it against) is checked against the
  first reference it is got through, by its seal (`CachePin::attested()`, review MR-1). A block the commit
  sealed (M1, `CachePin::mark_sealed()`) is not sealed again by its writes until it is marked
  dirty.

## A4. Store layout

- **LY1** [0, 8 KiB) are the header slots; no allocation lies there (the pool's
  extents and the map's allocations start at L0 block 2).
- **LY2** Every block a snapshot reaches lies in [8 KiB, that snapshot's `file_size`).
- **LY3** The allocation map of a snapshot covers exactly its `file_size` (FG2).
- **LY4** The counters run (CR1) and, when set, the retired run lie inside `file_size` and
  are allocated in the map.
- **LY5** A device's `size()` ≥ the openable CP's `file_size`; otherwise the store does not
  open (`CORRUPT_DATA`, "the file has been truncated or copied in part").

## A5. Header slots and consistency points

Representation: two 4 KiB slots, each a copy of a snapshot superblock (format 10) with
`check_word` = FNV-1a of the 4096 bytes with the check word zero (`seal()`). The slot of CP
c is c % 2. A slot is written only by `store_superblock()` (a FUA write, CHECKPOINT class)
and zeroed only by `invalidate_header_slot()` (a FUA write of zeros).

Invariants:

- **HS1** A slot is written only whole (one 4 KiB write) and sealed.
- **HS2 openable** A slot is openable iff its magic numbers, profile hash, `VERSION` (6) and
  check word match. A slot of another version is refused with a message naming it (no
  migration).
- **HS3** The store opens the openable slot with the higher CP sequence; if neither is
  openable it does not open (the error names both slots' problems); if one is openable it
  opens that one and CP2 is unknown.
- **HS4 write order (A5)** A CP's header is written only after every block the CP reaches
  (and its counters area or queue blocks) is durable: dirty blocks flushed, then a FLUSH
  completed (IQ3), then the FUA header write.
- **HS5 no regression** Once CP c's header is durable, no write may make a CP older than c
  openable again, nor make CP c unopenable before a CP newer than c is durable. In
  particular a durable newest header MUST NOT be rewritten in place.
  (Resolved, E-R1: close() makes a new consistency point into the other slot.)
- **HS6 the other slot** The slot that is not the newest CP's holds CP c-1, a zeroed
  (invalidated) slot, or the create-time slot; while the newest slot is openable, it is
  never chosen.
- **HS7 rollback invalidation** A rollback of a snapshot whose prepare reached the header
  write (`header_at_risk_`) zeroes that slot with a FUA write before the writer lock is
  released (B11). After it, the openable newest CP is CP1 of the process.
- **HS8 refusal** If that invalidation fails, the store refuses every new writer
  (`CONFLICT`, "The store takes no writers: ...") until it is opened again; readers go on.
- **HS9 CLEAN** A header with status CLEAN vouches for its own slot's counters area
  (COUNTERS) and its eviction-queue chain (QUEUE: always CLEAN). A header of a snapshot
  that changed counters after its last stored counters is UNCLEAN.
- **HS10 metadata** The header's metadata area holds the store's parameters document
  (`store_params_`), a Writ image with its length first, within 1536 bytes.

Durability: a CP is durable exactly when its header's FUA write completed. A commit
without a CP writes nothing to the header and is lost by a crash (P2, ADR 0040 D3).

## A6. Snapshot superblock

Representation (`SWMRSuperblock<Profile>`, ≤ 4 KiB, format 10): magic1/2, profile hash,
version, check word, `sequence_id`, `consistency_point_sequence_id`, `snapshot_id`,
`file_size`, `superblock_file_pos`, `superblock_size`, the counters run
(`global_block_counters_file_pos/size/blocks`), the roots (`history_root_id`,
`directory_root_id`, `allocator_root_id`, `blockmap_root_id`), `store_status`
(CLEAN/UNCLEAN), `reclamation`, the eviction queue (`evc_queue_file_pos/size`), the
retired runs (`retired_counters_pos/blocks/cp`, `retired_counters2_pos/blocks/cp`), Cow's `block_id_base` and
`next_block_id`, the pool (`AllocationPoolData<216>`), metadata (1536 bytes: the branch
name in a tiny map).

Who writes it: the writer creates its superblock at `init_snapshot()` (a cache block, from
the pool's reserve), changes it in place during the snapshot (it is pinned and DIRTY for the
snapshot's life, BC15) and stores the pool into it in prepare. Nothing changes a committed
snapshot's superblock. The header slot copy is made by `copy_superblock()` + metadata
document; the snapshot's own block is written by the CP's flush or by a write-back.

Invariants:

- **SB1 store-wide fields from the head** A new snapshot takes from the head: the history,
  allocation map and BlockMap roots, the sequence (+1) and CP sequence, `file_size`, the
  counters run, the retired run, the reclamation mode, the queue position, the ID base and
  counter, the pool. It takes the directory root from its parent. Status starts UNCLEAN.
- **SB2 sequences** `sequence_id` is strictly increasing over commits (one writer at a time);
  `consistency_point_sequence_id` is incremented exactly once by a prepare that makes a CP.
- **SB3** `superblock_file_pos` is the superblock's own position, a level-0 block allocated
  in the snapshot's map.
- **SB4 loaded data** A loaded superblock's IDs MUST be of an ID type (`id_problem()`), its
  metadata length in (0, 1536 - 8] and its image a valid Writ image; otherwise
  `CORRUPT_DATA`, never a panic.
- **SB5** `file_size` is a multiple of the allocation map step (2 MiB), at least one step.
- **SB6 (Cow, B3)** Every ID with the store's base that the snapshot's BlockMap holds is
  below `next_block_id`.
- **SB7** `snapshot_id` is random per snapshot (`make_random_snapshot_id`), unique in the
  history.

## A7. Snapshot descriptors, references, the eviction queue of snapshots

Representation (`SnapshotDescriptor`): `references_` (intrusive count, under the history
mutex), `uses_` (readers' count, for QUEUE), `superblock_ptr`, `transient`,
`system_snapshot`, `sequence_id`, `consistency_point_sequence_id`, `snapshot_id`, parent,
children, branch, `postponed_deallocations` (PD), the AUTO counters
(`allocated_basic_blocks`, `snapshots_since`, `t_start`, thresholds), status NEW |
ATTACHED, `evicting`. The history tree's `eviction_queue_` is an intrusive list of
descriptors.

Invariants:

- **SD1** An attached descriptor is held by the history map and by its parent's children
  (2 references); branch heads, `head_`, CP1, CP2, readers and writers add references.
- **SD2 queued for eviction** An attached transient descriptor with a parent is queued for
  eviction when its references drop to 2 (nothing but the history holds it).
- **SD3 held beyond history** A queued descriptor whose references exceed 2 or whose
  `uses_ > 0` (a reader opened it after it was queued, `open(id, true)`) is taken off the
  queue at the next `prepare_eviction()`; its release queues it again.
- **SD4 evicted set** A commit evicts exactly the descriptors in the queue at its
  `prepare_eviction()` (marked `evicting`); one queued later waits for the next commit.
  `cleanup_eviction_queue()` (under the history mutex, before attaching the new snapshot)
  removes exactly the evicting ones and reparents their children.
- **SD5** Reference counting and queueing run under the history mutex; a release that
  drops a NEW descriptor to 0 deletes it.
- **SD6** A descriptor copies the superblock fields it reads; it holds no pointer into a
  cache block (A6 of swmr-aio).

## A8. History tree, history container, branches

Representation: in memory `HistoryTree` (snapshots by ID, root, `head_`, CP1, CP2,
`branch_heads_`, the eviction queue); on disk, COUNTERS only, the history container: a map
SnapshotID → `SWMRSnapshotMetadata` {superblock position, parent ID, transient,
system_snapshot, removed_branch}, rooted in each superblock (store-wide, SB1).

Invariants:

- **HT1** Every snapshot the head's history container lists, and only those, is in the
  history tree after an open (plus CP1 itself; QUEUE: CP1, and CP2 when the other header
  slot is sound, cluster CL2; a read context: CP1 only).
- **HT2 parentage** The history is a tree; a snapshot's parent is the snapshot it began
  from (`branch_from`); eviction reparents children to the nearest non-evicted ancestor.
- **HT3 branch head** A branch's head is its snapshot with no child on the same branch; a
  snapshot marked `removed_branch` is no branch's head. `main` always exists (BR1).
- **HT4 head** `head_` is the last attached snapshot; `is_clean()` iff head = CP1.
- **HT5 CP1/CP2** Attaching a CP snapshot shifts CP1 to CP2, in both modes (cluster CL2,
  docs/msqld-cluster-design.md, 2026-12-16: QUEUE forgot CP2 at every commit; a read
  context's store still does). The store can then drop CP1 and open at CP2
  (`SWMRParams::rollback_last_consistency_point()`, an in-doubt head's abort).
- **HT6 transient** A transient snapshot lives while something holds it (SD1); a persistent
  one until removed (B13). A removal marks it transient in the writer's history container
  and in memory at commit.
- **HT7 container consistency** The history container of snapshot S lists S and every
  snapshot of the store not evicted by S's prepare (it is store-wide).
- **BR1** `remove_branch("main")` is refused; a writer cannot remove its own branch
  (`CONFLICT`); a removed branch's snapshots stay until evicted, and a crash before their
  eviction restores them, still marked removed.

## A9. Directory

- **DR1** The directory maps CtrID → root block ID of the snapshot's data containers; the
  system containers (history, allocation map, BlockMap) are not in it.
- **DR2** A snapshot's directory comes from its parent; a container root is referenced once
  by each directory that lists it (COUNTERS).
- **DR3** A container open in a snapshot (an object holding its root) is not replaced by an
  import (`CONFLICT`).

## A10. Allocation map

Representation: a CoW B+tree of bitmap leaves, 9 levels per leaf; a bit of level k covers an
aligned extent of 2^k L0 blocks and is set if any block under it is allocated; 4 KiB nodes;
store-wide (SB1).

Invariants:

- **AM1 coverage** The head's map covers exactly `file_size` (LY3).
- **AM2 exactness (check)** After a CP the head's map allocates exactly: the blocks of every
  snapshot in the history, their superblocks, the counters run (and retired run), the
  pool's extents, the head's postponed deallocations, and (QUEUE) the queued and young
  blocks. Between CPs, plus each snapshot's own frees postponed to its prepare.
- **AM3 no reentry** An update of the map never starts while another is in progress;
  its own node copies come from the reserve (AP4).
- **AM4** A refill or a prepare updates the map one leaf at a time, each leaf budgeted
  (AP5).
- **AM5** A block reached by CP1 is FREE in no map the writer can allocate from before the
  next CP is durable (PD2, EQ2).

## A11. Allocation pool and reserve

Representation: `AllocationPool` (store-wide, `SWMRStoreBase::allocation_pool_`), queues of
extents per level, `level0_total`, `reserve`, capacity = `AllocationPoolData<216>`
slots; serialized into each superblock at prepare. The writer copies it at start
(`pool_checkpoint_`).

Open: docs/allocation-pool.md says 220 slots; the code has 216 (`AllocationPoolData<216>`).
The law is the code's constant, whatever it is: AP7 depends on it.

Invariants:

- **AP1 structure** (`broken_invariant()`): every extent non-empty, in its level's queue,
  position a multiple of its level's unit; totals consistent; ≤ capacity extents; no
  overlaps; a loaded pool's extents lie in [L0 block 2, `file_size`). A loaded pool that
  breaks them fails the open with `CORRUPT_DATA`.
- **AP2 set and unused** Every pool block is allocated in the map of the snapshot holding the
  pool, and no snapshot reaches it.
- **AP3 reserve** `R = U + L` where `U` = BlockMap update for one new ID (`(2H+1)·B(BlockMap)`,
  0 in CowLite) and `L` = one map leaf update (`H_a·(B(AllocationMap) + U)`); recomputed
  when either map gets a new root. `allocate_one()` never leaves fewer than R blocks;
  `allocate_reserved()` may.
- **AP4 system allocations** Allocations for the allocation map, the BlockMap, during a
  refill or a map update come from the reserve and never refill; each lies inside the
  budget window opened by the last safe point (1 for a new superblock, U after an ordinary
  allocation, L per leaf, 0 after prepare's leaves are copied, a batch budget for Cow's
  appends and sweeps). Exceeding a window is a broken invariant (assertion); running out of
  the reserve fails the snapshot (`OUT_OF_SPACE`, "reserve is exhausted").
- **AP5 budgets** Before each map leaf update the pool holds R + L; after an ordinary
  allocation of level k it holds R; at the end of prepare it holds ≥ R + L (asserted before
  `store()`), so the next snapshot's superblock and first refill leaf are paid.
- **AP6 slots** While the pool has no free slot it holds ≥ capacity − LEVELS + 1 blocks;
  `R + L + LEVELS ≤ capacity` or the snapshot fails ("too small for this store").
- **AP7 ownership** The pool belongs to the store; the writer's changes to it are undone
  by restoring `pool_checkpoint_` on rollback.

## A12. Block counters, the counters run, the retired run

Representation (COUNTERS): `SWMRBlockCounters` in memory, BlockID → count of references from
snapshots' trees (roots from directories and system roots, children from nodes). The
writer's `counters_` holds its deltas, applied to the store's by `do_commit()`. On disk:
the counters run, two areas back to back, one per header slot, of 64 KiB counter blocks
(level 4) chained by `next_block_pos`; `global_block_counters_size` is the count stored.

Invariants:

- **CN1** The store's counters equal the counts a walk of every snapshot in the history
  computes (`check()` rebuilds and compares).
- **CN2** A counter going below zero, or a negative delta on a missing counter, is a
  broken invariant (`panic`); a stored counter ≤ 0 is `CORRUPT_DATA`.
- **CN3** A rollback leaves the store's counters untouched (the writer's deltas are dropped;
  a FULL CP stores the store's counters plus the writer's deltas without applying them).
- **CR1 areas** A CP (or close) writes counters (QUEUE: the eviction queue) only into the
  area of the slot its header goes to; the area the other slot's header vouches for is
  never written while that header is openable.
- **CR2 chain** A loaded chain stays in its slot's area, aligned to 64 KiB, each block once,
  sizes in (0, capacity], total equal to the header's count; otherwise `CORRUPT_DATA`.
- **CR3 run size** The run holds one entry per block of the store, for both areas
  (`counters_run_blocks`); a growth past its capacity carves a new run sized for twice the
  new size from the start of the new range (FG4).
- **CR4 retired runs** A retired run stays allocated until the prepare of CP
  `retired_counters_cp` (= next CP + 1 at the growth) frees it; a run carved since the last
  CP is freed at once instead of retired. Two slots: at most one run retired before the last
  CP (cp = last + 1) and one since (cp = last + 2), so a growth may always move the run
  (FG4, format 10). Only with both slots set (not reachable) does the step stay within the
  current run's capacity.
- **CN4 unclean open** An UNCLEAN header's counters are not read; they are rebuilt by
  walking every snapshot of the history.

## A13. Cow: block IDs, BlockMap, pending IDs, dead IDs, placement caches

Representation: an ID is `block_id_base` (random UID256, TYPE1) with atom 0 replaced by a
counter (`next_block_id`); the BlockMap (a CoW map ID → {position, level}) is store-wide;
its own blocks have TYPE3 IDs naming their position. A writer keeps `pending_ids_` (new IDs
in counter order, waiting for the flush point; level < 0: removed again) and `placements_`
(its lookups). The store keeps `dead_block_ids_` (sorted, in memory) and
`placement_cache_` (`BlockPlacementCache`: counter → position|level, bound ≥ 2^16 and 4
entries per cache block, cleared at the bound, at open and at detach).

Invariants:

- **ID1 (B3)** An ID the counter gives is greater than every ID a committed snapshot holds.
  After a crash the counter restarts from the CP opened; IDs given after it are reissued
  only because nothing the store opens holds them.
- **ID2** TYPE3 IDs and IDs of another base never collide with counter IDs (the base is
  random over atoms 1-3).
- **BM1** The head's BlockMap maps every live block ID of every snapshot (it is only added
  to, except sweeps) and the dead IDs the store keeps, nothing else (`check()`: "The BlockMap
  has N IDs of no live block ...").
- **BM2 flush point (B8)** Before prepare's flush point (after the containers are flushed,
  eviction ops applied and the history updated, before the allocation map's updates) new
  IDs wait in `pending_ids_`; the flush appends them in chunks of 32, each chunk a BlockMap
  update from the reserve with a safe point before it; after the flush point new IDs are
  upserted one by one.
- **BM3** A block made and removed before the flush point leaves the pending list; its ID
  never enters the BlockMap and is not a dead ID.
- **BM4 no nesting** A BlockMap update never starts inside another (a check fails the
  snapshot instead of corrupting the tree).
- **DI1 (B6)** A block whose last reference goes leaves its ID dead; the commit's list
  merges into the store's sorted list at `commit()`; a rollback drops it. The superblock's
  ID and TYPE3 IDs are never dead IDs.
- **DI2 (B6, B9)** When dead IDs ≥ `MEMORIA_COW_DEAD_IDS_MIN` (1024) and ≥ 1/4 of the
  BlockMap entries, prepare removes the smallest, at most max(512, 2 × added by the last
  commit) a commit (the work is bounded; the sweep outpaces the additions, so the share is
  reached over commits), in windows of ≤ 256 entries (removed by position, live ones
  reinserted as a batch), stopping early below the share. A window without room is skipped (the sweep may wait);
  the flush (BM2) is never skipped.
- **DI3** An open finds the dead IDs again: the head BlockMap's IDs with no counter (after
  counters are loaded or rebuilt), in inspection opens too.
- **PC1 (B7)** Only committed IDs enter the placement cache: a BlockMap lookup of an ID
  below the counter the snapshot started from, and at `commit()` the snapshot's pending and
  looked-up placements. A rollback publishes nothing.
- **PC2** An ID's position never changes in Cow; an entry is true while the ID lives; a sweep
  erases its IDs; a removed ID that an old reader puts back is harmless, as the counter never
  reissues it in this process (an open or a detach, which may reissue IDs after a crash,
  start the cache empty: ID1).
- **PC3** Lookup order: writer's pending list, writer's placements, store cache, BlockMap.

## A14. Postponed deallocations

Representation: per writer `postponed_deallocations_` (cleared in its prepare) and per head
descriptor `postponed_deallocations` (the CP-wide list), with
`head_cp_deallocations_at_start_`.

Invariants:

- **PD1 classification** A block freed by the writer (COUNTERS):
  - FREE in the head's map (born in this writer after a refill) → back to the pool now
    (or the writer's list if the pool has no slot), its cache bytes forgotten;
  - allocated in the head's map, FREE in CP1's map → the writer's list, freed in its
    prepare;
  - allocated in both → the head's CP-wide list, freed by the next CP.
  Open: code with head = CP1 sends "allocated in the head's map" blocks to the writer's
  list, not the CP-wide list (`remove_block`, the branch without a CP map). That is safe only
  because, in COUNTERS mode, a block can reach zero inside a writer only if no committed
  snapshot references it (every committed snapshot holds counts), i.e. only a block the
  writer itself took (from a pool extent set in the map). The law to keep: **a block a
  committed snapshot or CP1 reaches is never freed before the next CP** (PD2).
- **PD2** A block CP1 reaches is FREE in no map before the next CP's header is durable.
  Evicted snapshots' blocks obey the same rule (`allocated_in_consistency_point()`).
- **PD3** The CP-wide list moves to the new head at a commit without a CP
  (`transfer_postponed_deallocations_to`) and is cleared by a commit that made a CP (whose
  prepare cleared its bits); a rollback truncates it to its size at the writer's start.

## A15. QUEUE reclamation: the eviction queue

Representation: store `evc_queue_` (entries (S, blocks) in commit order: the committed
blocks commit S no longer reaches, plus the superblock of S−1), `evc_young_` (entries (S,
blocks, young_after C)), `born_since_cp_` (raw allocation metadata of blocks committed since
the last CP), `young_released_through_`. Writer: `queue_refs_` (deltas over a base of 1 for a
committed block, 0 for a born one; `moved` flag from `content_moved_from`), `evc_queued_`,
`evc_young_queued_`, `born_`, `evc_released_`, `evc_young_released_`. On disk: the entries
not yet released, in the counters area of the CP's slot (`evc_queue_file_pos/size`).

Invariants:

- **EQ1 one parent** A block the head reaches has exactly one parent; no subtree is shared
  (no branches, persistent snapshots, clones or imports in QUEUE: refused, `UNSUPPORTED`
  message "An OLTP store ... has one branch").
- **EQ2 R-durable + R-readers** An old entry S is released (freed in the map) only when S ≤
  the oldest live sequence: min(head, CP1, CP2 when there is one, every snapshot a reader
  uses). CP2's term (cluster CL2) keeps everything CP2 reaches, its superblock included, until a
  newer CP retires it, so the store can roll back to it; its cost is one CP interval's
  freed blocks held longer (a synchronous store: one commit's).
- **EQ3 young (Y1-Y3)** A committed block freed by S goes to the young entries iff it was
  committed after CP1 (in `born_since_cp_`); young entry S (after C) is released when the
  head is at S or later and no reader uses a snapshot in (C, S).
- **EQ4** A block born in the writer and freed by it returns to the pool at once.
  Open: code tests "born" by the head map's status, so a block taken from a pool extent the
  head's map already marks is queued (old queue, until a CP) instead of returned; not
  unsafe, a delay of reuse.
- **EQ5** The queue holds no block twice and none the head reaches (`check()`).
- **EQ6 fits** The queue written at a CP fits its area (one entry per store block); a queue
  that does not fit is a broken invariant (the area is sized for every block).
- **EQ7 open** After an open every loaded entry is old and at or before the CP opened; the
  first commit releases those at or before CP2 (all of them when there is no CP2); `young`
  is empty and `born_since_cp_` is empty.
- **EQ8 (Y5)** `open(id, true)` of a snapshot older than the oldest live sequence or than the
  last released young entry fails ("no longer readable").
- **EQ9** QUEUE headers are always CLEAN; CP2 is kept (cluster CL2), so a QUEUE store rolls back
  to its previous CP as a COUNTERS one does.
- **TP1 two-phase prepare (cluster CL2, docs/msqld-cluster-design.md)** `store::internal::prepare_two_phase(writer, mark)` is a CP
  whose parent is CP1 (CONFLICT otherwise) and whose header carries `mark`. An open of a
  marked head asks `SWMRParams::resolve_in_doubt()`: keep (the head, its mark until the
  next CP) or drop (as a rollback of the last CP); a writable open without one fails
  (CONFLICT, "in doubt"); an inspection reads CP2 (an abort presumed). A superblock never
  inherits the mark.

## A16. File growth and `max_file_size`

- **FG1 (G1)** A snapshot's `file_size` is the store's size as that snapshot sees it; the
  device may be larger (a crash after the device grew); `buffer_size()` (the device's size)
  is the bound of reads.
- **FG2** The map covers `file_size`; growth expands the map by the range and marks the new
  run and the pool's new extents allocated; the rest of the range stays FREE for refills.
- **FG3 step (G2)** A growth step is clamp(size/4, 16 MiB, 1 GiB), at least what the caller
  needs, plus a new counters run when needed, rounded up to 2 MiB; bounded by
  `max_file_size` (0: none; not persisted, an open gives it again; a value past what bytes
  can count is no bound) and by `device.max_size()` rounded down to 2 MiB. A step that can't
  cover the need is no growth.
  Open: code takes `max(clamp, 2 × needed)` with needed = (blocks + one top unit) × 4 KiB, so
  a bulk growth may exceed 1 GiB; the docs' "at most 1 GiB" holds only for small needs.
- **FG4** Growth happens only at the refill points (ordinary allocation, a reservation,
  `ensure_leaf_update_budget`, a BlockMap update window), never inside a growth or a store
  creation.
- **FG5** A device `OUT_OF_SPACE` from `grow()` is "can't grow" (the caller reports
  `OUT_OF_SPACE`, the snapshot stays ACTIVE when nothing changed yet); any other device error
  fails the snapshot.
- **FG6** A rollback discards the growth (map and superblock); the device stays larger, and
  the next growth reuses that space (the device grow is then a no-op).
- **FG7** A file smaller than one map step at create is rounded up to one step.

## A17. The trim record

Representation: `trim_` (`SWMRTrimPolicy` {mode AUTO|ON|OFF, min_run 1 MiB, after 64 MiB}),
`freed_since_trim_`, `trimmed_` (sorted runs the last pass discarded, memory only).

- **TR1 (D1)** A position is discarded only when it is FREE in the head's map or held by the
  pool, between write transactions (no active writer, or inside a CP's commit after attach
  and before the writer unlock), and only when the last durable CP does not reach it (its
  header durable: a manual `trim()` after commits without a CP discards what they freed of
  blocks allocated after CP1, which CP1 does not reach).
- **TR2** Nothing an openable header reaches is discarded.
- **TR3 (D2)** A discarded block is not read before it is written.
- **TR4 (D3)** A failed or skipped discard is a lost hint, never an error of the store's
  state; a crash loses pending discards.
- **TR5 (D4)** Every discard of a pass completes before the next writer starts.
- **TR6** AUTO trims a raw partition, not a file; RAM discards only when ON.

## A18. Store state, writer, readers

- **ST1 one writer** `writer_mutex_` (a fiber recursive mutex) is held from `begin()` to
  commit/rollback/destruction; `active_writer_` refuses a second writer ("Another writer
  snapshot is still active"); every creation path releases the lock on failure. The lock is
  the writer's, not its fiber's: prepare/commit/rollback on another fiber take it over
  (`recursive_mutex::adopt()`).
- **ST2 writable snapshot states** ACTIVE → PREPARED → COMMITTED; ACTIVE|PREPARED → FAILED;
  ACTIVE|PREPARED|FAILED → ROLLED_BACK. Only ACTIVE accepts mutations; only ACTIVE or
  PREPARED commits; a destroyed open snapshot is rolled back.
- **ST3 point of no return** A commit is irreversible once its snapshot is attached as the
  head (`do_commit` → `attach_snapshot`); nothing after it may fail the commit or give its
  blocks away (trim errors, dead IDs, placements are non-throwing).
- **ST4 closed** After `close()` no device remains; snapshots that outlive it fail reads with
  `CONFLICT` ("The store has been closed").
- **ST5 inspection** An inspection open writes nothing, reads the device (not a writer's
  cache), validates each block it loads, and a block that fails is CORRUPT_DATA to every read
  but those in an `InspectRawReads` scope (the introspection's node relations, which show it
  and validate what they show): the containers' code trusts what it loads (Q-R20). Placements
  are not checked against the file's size. Loads counters
  only from a CLEAN header, finds dead IDs as a writer does.
- **ST6 concurrency** One thread uses a store; readers and the writer are fibers of it; a
  reader never waits for the writer except on a block in I/O.

---

# Part B. Algorithms

Each algorithm: **Pre** (preconditions), **Steps**, **Post**, **Fail** (failure behaviour),
**With** (interactions).

## B1. Create

**Pre**: no store at the path (a file that exists is refused; a partition passes L9); size
given in MiB (rounded to ≥ one 2 MiB step).

**Steps**: lock (L8); `FileDevice::open(create, initial_size)` (a partition: discard all,
size = initial); attach the cache; set reclamation, `max_file_size`, trim policy;
`init_store()`: both slots get superblocks with null snapshot IDs (sequences 0 and 1),
written FUA; the init snapshot (`init_store_mode_`: the pool holds the whole file, no map
yet) creates the allocation map, the history (COUNTERS), the directory, the BlockMap (Cow),
the counters run, and commits a CP.

**Post**: an openable CP with one snapshot (`main`); map covers `file_size`; check() passes.

**Fail**: lock or device failure: recoverable, nothing created but possibly the file. A crash
before the first CP leaves both slots with null snapshot IDs: the next writable open
completes the initialization; an inspection open refuses ("partially initialized").

## B2. Open and recovery

**Pre**: an existing store; not locked by a writer (L8).

**Steps**:
1. Read both slots directly through the queue (not the cache); classify by HS2; choose by
   HS3.
2. Both snapshot IDs null: partial create → B1's initialization (writable) or refusal
   (inspection).
3. CP1 = the newer slot's snapshot; CP2 = the older's if both openable and set.
4. LY5: CP1's `file_size` > device size → `CORRUPT_DATA`.
5. QUEUE: history = CP1 only, branch `main`; load the queue chain (CR2) as one old entry;
   load the pool (writable). Done.
6. COUNTERS: read CP1's history container; load the history tree (HT1, parse branch
   heads, queue transient unheld snapshots for eviction); `needs_recovery = !CLEAN`.
7. Writable: load the pool (AP1, `CORRUPT_DATA`); CLEAN → read the counters chain of CP1's
   slot area (CR2); UNCLEAN → rebuild them by walking every snapshot (CN4); find dead IDs
   (DI3). Inspection: counters only when CLEAN; pool not loaded.

**Post**: the store is at CP1: every commit after it is gone, and the space they used is free
in CP1's map or pool. Placement cache empty. Writer refusal cleared (an open is how HS8 ends).

**Fail**: `CORRUPT_DATA` for damaged slots (both), superblocks (SB4), pools (AP1), chains
(CR2), counters (CN2), nodes (validation), a truncated file (LY5). Never a panic or a loop
on damaged data (ER3). I/O errors propagate. A rebuild that walks a snapshot whose blocks
were overwritten is a broken image (it MUST NOT happen: PD2, EQ2, TR2).

**With**: B8's eviction rule (a snapshot evicted after CP1 is in CP1's history and is evicted
again by the first commit); B12 (readers start at zero); B16 (the first trim pass after an
open discards every free run: `trimmed_` is empty).

## B3. Begin, branch_from, system snapshot

**Pre**: store open, writable (not inspection), no active writer (ST1), no refusal (HS8);
QUEUE: branch `main` only.

**Steps**: lock the writer mutex; create a descriptor (thresholds copied); `init_snapshot(CP1,
head, parent)`: parent = branch head (`begin`), main's head for a new branch, a persistent
snapshot (`branch_from(id)`); open the head's map (and CP1's if head ≠ CP1); allocate the
superblock from the reserve (window 1) and `init_from(head, parent)` (SB1); COUNTERS: ref
the system roots; open the system containers; copy the pool (`pool_checkpoint_`); record
`head_cp_deallocations_at_start_`.

**Post**: ACTIVE writer whose reads see the parent's data and the head's store-wide state.

**Fail**: a missing branch/snapshot (`NOT_FOUND`-like error), a transient source for
`branch_from(id)` ("not persistent"), a second writer, a refusal (`CONFLICT`): the lock is
released, nothing changed. `branch_from` of a removed (transient) or evicted snapshot is
refused.

## B4. Block reads

**Steps**: CowLite: the ID is {position, level}; `check_block_placement` bounds it; load
through the cache with validation (BC16). Cow: TYPE3 → its position; else PC3 order; a
non-TYPE3 ID without a BlockMap is `CORRUPT_DATA`. The writer's own blocks are not
validated (made in memory) but marked DIRTY on reload (BC15).

**Fail**: I/O error or `CORRUPT_DATA` to the caller; inside a writer's mutation, the mutation
fails and poisons the snapshot (B5). A read after close: `CONFLICT` (ST4).

## B5. Mutation with reservation

**Pre**: ACTIVE writer; arguments in range (a range removal out of [0, size()] or reversed
is `INVALID_ARGUMENT` and leaves the snapshot ACTIVE).

**Steps** (`ctr_mutate` / `ctr_mutate_freeing`):
1. `reserve_blocks(ctr, blocks, size)`: blocks = `paths × streams × (3H + 2)` of the root's
   size. Required L0 blocks = R + nodes·B + system + BlockMap share, where for a non-removal
   on a data container nodes = 3 × blocks and system = 2 × C (C = the commit's own history
   and directory paths, `commit_reserve_blocks`), for a removal (`reserve_blocks_to_free`)
   nodes = blocks and system = C; system containers and prepare-time mutations reserve
   nothing.
2. Refill until the pool holds it (and `blocks` units at the node's level); a refill that
   finds nothing → `grow_store(needed)` (B6); a full pool of extents leaves the rest to
   refills during the mutation.
3. Run the B-tree operation. Its allocations do not fail for space unless step 2 left a
   remainder.
4. On error: `mark_failed()` → FAILED.

**Post**: the mutation applied; the pool still holds C (and, for a non-removal, the room of a
removal of two paths plus C).

**Fail**: step 2 short → `OUT_OF_SPACE` with the snapshot ACTIVE (nothing changed); step 3
I/O, `CORRUPT_DATA` or an out-of-reserve → FAILED; a batch producer's own error removes the
batch's inserted part and leaves the snapshot ACTIVE; a batch that runs out of space after its
path's reservation → FAILED.

**With**: B6; B10 (a snapshot refused for space MUST still commit what it did: law RS1 below);
B13 (removals on a full store MUST fit: RS2).

- **RS1** After any `OUT_OF_SPACE` refusal of a reservation, the snapshot can commit.
- **RS2** After a refused insert into container X and its commit, a new writer can remove a
  range of X and commit (removals from another, taller container are not covered).

## B6. Allocation, refill, growth

**Ordinary allocation** (`allocate_ordinary_block(k)`, a safe point): set reserve R; if the pool
can't give a level-k block and keep R, refill (level k, needed = max(R, total) + 2^k); still
not → grow; take the block; open window U. Fails the snapshot only if still none
(`OUT_OF_SPACE` "No free space for a {}K block").

**System allocation**: from the reserve, counted against the window (AP4).

**Refill** (`refill_allocation_pool(level, needed)`, unbounded window, no reentry): if no slot
for the level, `return_small_extents` (paid from the blocks that stay); then
`populate_allocation_pool` takes free extents of the level and above leaf by leaf, from the
first leaf with a free unit, largest runs first, each leaf paid from the pool, until no slot
(or the test's refill target). Post: AP1 asserted.

**Growth** (`grow_store(needed)`, G3): not in init or inside a growth; compute the step
(FG3); if a run must move and a retired run waits, apply CR4; `device.grow(new)` (FG5); carve
the new run from the range start; add the rest to the pool as top-level extents while slots
last; `expand` the map; `setup_bits(taken, true)`; set `file_size`; move or retire the run.

**Fail**: as stated per step; a growth that fails after the device grew leaves the device
larger (FG6).

**With**: B8 (prepare's `ensure_leaf_update_budget` may grow); TR (the new range is free and
may be discarded after the CP).

## B7. Freeing a block

COUNTERS: `unref` to zero → `on_zero`: unref children, `remove_block` → `note_dead_block_id`
(Cow) and PD1's classification. Evicted snapshots' blocks come through the removing
consumer of B8. QUEUE: `queue_unref_block` (count = base + delta; < 0 panics); a moved block
goes alone, any other with its subtree; `remove_block`: allocated in head → queue (young or
old by `born_since_cp_`), else pool.

## B8. Prepare

**Pre**: ACTIVE writer (a PREPARED, FAILED or finished one is refused).

**Steps** (`prepare_active_snapshot`):
1. CP decision: `sync_commits` (OLTP synchronous) or AUTO thresholds (B14), or the explicit
   NO/YES/FULL. CP1's descriptor counts the snapshot.
2. Flush open containers.
3. `prepare_eviction()` (SD3, SD4). COUNTERS: remove the evicted snapshots' history entries,
   reparent their children; QUEUE: the ops are dropped.
4. COUNTERS: upsert the snapshot's history entry.
5. Cow: dead-ID sweep (DI2), then the flush point (BM2).
6. Evicted blocks: COUNTERS: open each evicted snapshot as a writer with a removing
   consumer: its blocks go to `evicting_blocks`, except, without a CP, blocks CP1's map
   allocates → the head's CP-wide list (PD2); each ID noted dead. QUEUE: queue the head's
   superblock; collect releasable old (EQ2) and young (EQ3) entries.
7. Retired run due (CR4) → `evicting_blocks`.
8. `touch_allocation_map(evicting_blocks)` (copies the leaves, budgeted; runs even when
   empty: its budget leaves R + L).
9. `do_postponed_deallocations(cp)`: touch the writer's list and, at a CP, the head's CP-wide
   list, repeating while touching adds entries; window 0; clear their bits; at a CP also
   clear the head's list's bits.
10. Clear `evicting_blocks`' bits. Every block freed in 9-10 is **held** (BC14), counted in
    `freed_blocks`.
11. Assert AP5 and AP1; store the pool into the superblock (≥ 1 block).
12. If CP: mark `header_at_risk_`, `prepared_header_slot = (cp_seq + 1) % 2`.
13. `do_prepare`: if CP: increment the CP sequence; QUEUE: store the queue (CR1) and set
    CLEAN; FULL (COUNTERS): store store-counters + writer deltas (CR1) and set CLEAN; build
    the description; `flush_data()` = cache `flush()` (CHECKPOINT plug; held blocks
    skipped) + a FLUSH; copy the superblock with the store params; `store_superblock` (FUA).
14. State PREPARED.

**Post**: the snapshot is fully built; at a CP its header is durable; nothing is attached.

**Fail**: any error in 2-13 → FAILED (prepare can't be repeated). An error after step 12
leaves the header possibly landed: B11 invalidates the slot. An out-of-space in 8-9 fails
with `OUT_OF_SPACE` (the commit room of RS1 should prevent it).

**With**: B12 (a reader may queue a snapshot during prepare: it waits for the next commit,
SD4); B16 (the freed blocks are what a trim may later find); B17 (the CP flush and evictions
share the queue; BC9).

## B9. The consistency point's write (detail of B8 step 13)

Order: (a) every dirty non-held block, sorted and merged, CHECKPOINT; (b) wait for all;
(c) FLUSH; (d) header slot FUA (emulated: write + fdatasync). Laws: HS4 (no header before (c)
completes), CR1 (the counters/queue go to the new slot's area as dirty blocks of (a)), BC12
(earlier write-backs went to free extents). A crash at any operation opens either the
previous CP or this one, never a mixture (the crash gate's prediction: the last header write
that survived whole; a torn header fails HS2).

## B10. Commit

**Pre**: ACTIVE (prepare runs) or PREPARED.

**Steps**: `forget_blocks(held)` (discard the dead copies); CP → clear the head's CP-wide
list, else transfer it to the new head (PD3); `do_commit`: QUEUE: drop released entries,
append the snapshot's queued and young entries, update `born_since_cp_` (cleared at a CP),
`young_released_through_`; COUNTERS: apply the writer's deltas to the store's counters;
under the history mutex: `cleanup_eviction_queue()`, `attach_snapshot` (head, branch head,
CP1/CP2), QUEUE forgets CP2, mark removed snapshots transient, remove removed branches.
**Point of no return** (ST3). Then: add `freed_blocks` to `freed_since_trim_`; at a CP with
trim enabled and `after` reached, a trim pass (errors ignored); unlock the writer; state
COMMITTED; merge dead IDs (DI1); publish placements (PC1).

**Post**: the snapshot is the head; readers can open it; its blocks are durable iff it made a
CP.

**Fail**: before attach, an error leaves the snapshot PREPARED or FAILED (rollback possible).
After attach nothing may fail (out of memory terminates).

## B11. Rollback

**Pre**: ACTIVE, PREPARED or FAILED.

**Steps**: release held blocks dirty (BC14); restore the pool from the checkpoint (AP7);
truncate the head's CP-wide list (PD3); state ROLLED_BACK; if `header_at_risk_`,
`invalidate_header_slot(prepared slot)` (zeros, FUA) **before** the writer unlock; on its
failure `refuse_writers(...)` (HS8), unlock, rethrow; unlock.

**Post**: the store is as before `begin()`: pool, counters, dead IDs, history unchanged;
the placement cache may have lost entries (a prepare's sweep erased them: misses only, PC2);
the blocks the writer created are not in the cache and leave the trimmed runs; the device may
be larger (FG6); the rolled-back CP's slot holds zeros, so the
openable newest CP is CP1 (HS7).

**Fail**: invalidation failure → HS8; rollback of a COMMITTED or ROLLED_BACK snapshot is
refused. Rollback in the destructor follows the same steps.

Open: `invalidate_header_slot()` uses the cache's queue without checking that the store is
still attached; a prepared CP snapshot rolled back after `close()` would dereference the
detached cache. The law: a rollback after close changes nothing on disk (the rolled-back CP
may then open; nothing reused its blocks) and MUST NOT crash.

## B12. Readers and reclamation

**Open** (`open()`, `open(branch)`, `open(id)`, `open(id, true)`): takes the descriptor
(references +1, and `uses_ + 1` for QUEUE readers, SD1); `open(id)` refuses transient
snapshots; `open(id, true)` checks before and after its open (no writer mutex: E-R5) and, in QUEUE, applies EQ8.
**Close**: references −1 under the history mutex; a transient snapshot no longer held is
queued (SD2).

**COUNTERS reclamation**: a snapshot's blocks are freed only when it is evicted (B8 step 6) and
their counts reach zero; a held snapshot is never evicted (SD3).

**QUEUE reclamation**: EQ2/EQ3 at each prepare.

- **RC1** No block a live reader's snapshot reaches is freed while the reader lives
  (COUNTERS and QUEUE, including a reader that opened a snapshot after it was queued).
- **RC2** A reader's reads never see a block of a later commit at a position its snapshot
  reaches (positions are reused only after RC1 lets them go).

## B13. Snapshot and branch removal

`remove_snapshot(id)` (COUNTERS): mark transient in the writer's history container; at
commit, in memory; the next prepare with no holder evicts it. The head of another branch is
refused (CONFLICT: the branch holds it; `remove_branch()` removes a branch); the head of the
writer's own branch is replaced by its commit. A snapshot is of a removed branch when its
branch's name has no head or the head does not descend from it (a removed branch's name may be
used again). `remove_branch(name)`: refuse
`main` and the writer's own; walk from the branch head up while on the branch and while
`visit_snapshot` says all children are visited: remove persistent snapshots, mark
`removed_branch`; then mark the rest of the branch below a fork. QUEUE: refused.

- **RM1** A removed snapshot with an open reader stays until the reader closes (SD3, RC1).
- **RM2** A crash between a removal's commit (without CP) and the eviction restores the
  history of CP1, where the snapshot is still listed; the first commit after the reopen evicts
  it again (if still transient).
- **RM3** Snapshots loaded at open that are removed in the same session are reclaimed in that
  session (HT6).

## B14. Consistency-point policy

AUTO makes a CP when, counted on CP1's descriptor, snapshots since ≥ `cp_snapshot_threshold`
(10,000), L0 blocks allocated since ≥ `cp_allocation_threshold` (100 MiB / 4 KiB; every
block taken, copies included), or `cp_timeout` (1 s; negative: never) has passed; QUEUE with
`set_async(false)`: every commit. NO/YES/FULL are explicit; FULL also stores counters.

Open: code counts at prepare and allocation, so rolled-back snapshots and their allocations
count toward the thresholds, and the timeout runs from the start (begin) of the snapshot
that became CP1, not from its commit; the docs say "commits since the last".

## B15. Flush and close

`flush()`: if history not clean, a system snapshot on the head's branch commits with YES.
`close()` (writer mutex): if no writer is active and the history or the CP1 header is not
clean, one system snapshot on the head's branch commits with FULL (COUNTERS: the counters stored, the
header CLEAN) or YES (QUEUE) as a new CP into the other slot (HS5: nothing is rewritten in
place); then `release_file()`: drop the cache (dirty blocks lost), the device,
the lock. With a writer active, close skips the CP: the store reopens at its last CP. The
destructor closes; a failing final CP releases the file without it.

- **CL1** After a successful `close()` with no writer, the reopened store is at the last
  commit and CLEAN (no counter rebuild).
- **CL2** A close that fails leaves a store that opens at its last durable CP.

## B16. Trim passes

**Pre**: TR1 (explicit `trim()`: no active writer, else "trim() runs between transactions").

**Steps**: free runs of the head's map + the pool's extents, merged; drop runs shorter than
`min_run`; subtract `trimmed_`; discard the rest in one plug and wait (TR5); `trimmed_` =
all runs; `freed_since_trim_ = 0`.

**Fail**: a read error of the map or a device error: returned (explicit) or ignored (at
commit, TR4).

## B17. Cache eviction, write-back, readahead

Eviction (CLOCK over unpinned CLEAN/DIRTY): clean → drop; dirty → WRITING, pinned, up to
`WRITE_BACK_BATCH` written in one WRITEBACK plug to their own positions (BC12), then
dropped if still unpinned. Controller (off by default): past `dirty_background` start
writes of the oldest dirty unpinned blocks; past `dirty_limit` `create()` waits.
Readahead: `prefetch` makes a LOADING unreferenced entry and a READAHEAD read; a cursor walk
asks for 4 windows of 16 children ahead across parents, only while `cold_reads()` grew;
no readahead with a bound under 128 blocks (twice the window); a read-ahead block has a second chance in the CLOCK sweep; refused/failed prefetches leave nothing (BC7).

- **WB1** A write-back failure leaves the block DIRTY (not lost) and the error is the
  caller's that triggered the eviction.
- **WB2** No write-back or readahead ever targets a position outside the device size.

## B18. Imports

`import_new_ctr_from(snapshot, name)` / `import_ctr_from` (COUNTERS only): the source MUST be a
snapshot of the same store (else `INVALID_ARGUMENT`), have the container (else
`NOT_FOUND`); `import_new` refuses an existing container (`CONFLICT`); replacing an open
container is refused (`CONFLICT`); the writer must be ACTIVE. The root is shared and its
count increments (`set_root_legacy`). QUEUE: refused (EQ1).

## B19. OLTP copy_to

Without compaction: every block the head reaches written at its position on a device of the
head's size, the head's superblock, the queue (old + young) in the slot area, two headers
(c and a fake c−1 without queue), barriers around them. With compaction: a new store, each
container's blocks re-allocated in a walk by levels. Either copy is durable before return,
written between the writer's steps.

## B20. Inspection and check()

`check()` (takes the writer mutex): walk every snapshot (check each, rebuild counters);
compare counters (CN1) and dead IDs (BM1) when counters are present; QUEUE laws (EQ1, EQ5);
allocations: map covers `file_size` (AM1), `file_size` ≤ device, map allocates exactly AM2's
set. Findings are reported, not thrown. Inspection opens (ST5) and datascope read the
device; damaged structures are rows with errors.

## B21. Errors (cross-cutting)

- **ER1** Recoverable at the API: I/O, `CORRUPT_DATA`, `OUT_OF_SPACE` (reservation, growth
  refused), `CONFLICT` (a call in the wrong state: second writer or writable open of a locked
  file, refusal, closed store, read-only open, a commit/prepare/rollback of a snapshot not
  ACTIVE/PREPARED, trim() under a writer, removal of `main` or the own branch, a snapshot not
  persistent or no longer readable, imports), `INVALID_ARGUMENT` (a create without a file
  size), `NOT_FOUND` (a snapshot ID, branch or container that is not there).
- **ER2** Poisoning: any error inside a mutation or a prepare.
- **ER3** Loaded data never panics: superblocks (SB4), slots (HS2), pools (AP1), chains (CR2),
  counters (CN2), nodes (level in [0, 64], types, sizes), a block size mismatch (BC10), an
  ID of no type prints as `{?type|atoms}`.
- **ER4** Panics are reserved for the store's own invariants: counters below zero, window
  overruns, overlapping plug requests, misaligned device calls, QUEUE negative references.

---

# Part C. Scenarios

Each line: the scenario → the expected outcome. "Kinds" means Cow, CowLite and OLTP unless
the line names some; "devices" means RAM, file (synchronous and ring) and partition. A crash
is the CrashDevice's (kill and lose) unless named otherwise.

## C1. Typical

- T1. Create 2 MiB store, one commit with YES, close, reopen → at that commit, CLEAN, no
  rebuild, check() clean.
- T2. 1,000 commits of 100 upserts, AUTO → a CP every 10,000 commits / 100 MiB / 1 s; a crash
  copy opens at the last of them.
- T3. Commits with NO, then `flush()` → one system snapshot, a CP; history clean.
- T4. FULL commit → the slot's counters area written, header CLEAN; a crash after it opens
  without a rebuild.
- T5. Reader opens the head, writer commits 100 times → the reader's reads are unchanged; its
  blocks are freed only after it closes (both modes).
- T6. `branch_from("main", "b")`, commits on b, `begin("main")` → main unchanged; b's head
  is b's last commit; both survive a reopen.
- T7. Persistent snapshot, `remove_snapshot` in a later writer, commit → evicted at the next
  prepare with no holder; its unique blocks back in the map.
- T8. A store that outgrows 2 MiB → grows by steps (≥ 16 MiB); the counters run moves past its
  capacity; check() after each commit.
- T9. Fill with `max_file_size` → `OUT_OF_SPACE` at a reservation, snapshot ACTIVE; commit;
  remove a range; commit → succeeds (RS1, RS2).
- T10. OLTP, synchronous (`set_async(false)`) → every commit a CP; queue drains as readers go.
- T11. OLTP with a long reader → the queue and the file grow; closing the reader releases
  everything at the next commit after a CP (old) or at once (young).
- T12. Trim AUTO on a partition → a pass every 64 MiB freed, runs ≥ 1 MiB; nothing it
  discards is read before written.
- T13. Cold scan on the ring → readahead keeps three windows in flight; every prefetch used.
- T14. Inspection open while a writer runs (shared lock not requested) → sees the last CP and
  write-backs since, never the writer's cache; writes nothing.
- T15. `copy_to(path, true)` (OLTP) → a new store from 2 MiB with the head's data, opens,
  checks, accepts commits.
- T16. Cow: 1,000 commits each freeing ~900 IDs → dead IDs stay below a quarter of the
  BlockMap (B9).
- T17. `check()` on a healthy store of every kind → no findings, returns the head sequence.

## C2. Edge

Space and reservation:

- E1. Full store: an insert refused (`OUT_OF_SPACE`) → snapshot ACTIVE; `commit()` succeeds;
  a new writer removes a range of that container and commits (RS1, RS2).
- E2. Full store: a batch insert runs out after its path reservation → FAILED; rollback; the
  store is as before; the next writer works.
- E3. Full Cow store: a refused upsert, then commit → the commit's BlockMap batch and history
  update fit (B8 pricing) (round 1).
- E4. Full Cow store whose dead IDs reach the sweep trigger → the sweep windows are skipped,
  the flush point is not; commit succeeds.
- E5. Range removal with `to < from`, or past `size()` → `INVALID_ARGUMENT`, snapshot ACTIVE.
- E6. Pool refill limit 0 (`set_pool_refill_limit(0)`) with nodes of 4 KiB-128 KiB → every
  budget exercised, no window overrun, no "reserve is exhausted".
- E7. A pool full of small extents and a request for a level-5 block → `return_small_extents`
  makes room; refill succeeds or the store grows.
- E8. A taller allocation map (multi-GiB store) → U and L recomputed on new roots; AP5
  holds.

Growth:

- E9. Growth at the `max_file_size` boundary (bound − size < 16 MiB) → the step shrinks to the
  bound if it covers the need; otherwise `OUT_OF_SPACE`, snapshot ACTIVE at a reservation.
- E10. RAM device over an 8 MiB region, store of 4 MiB → grows to 8 MiB, never asks for 22
  MiB; then `OUT_OF_SPACE` (round 1).
- E11. Device `grow()` fails with `OUT_OF_SPACE` (file system full) → "can't grow": a
  reservation reports `OUT_OF_SPACE`, the snapshot stays ACTIVE.
- E12. Device `grow()` fails with an I/O error → the snapshot fails (FAILED); rollback; the
  device may be larger; the next growth reuses it.
- E13. Crash after the device grew, before the commit → reopen at CP1 with the old
  `file_size`; device larger; the next growth's device grow is a no-op.
- E14. One transaction grows 2 MiB → 180 MiB, moving the counters run twice before a CP →
  the second move frees the first new run at once (carved in this snapshot), check() clean.
- E15. Growth while a retired run waits, the current run read by a CP header → the current
  run is retired into the second slot (cp = last + 2) and the run moves; each retired run is
  freed at the prepare of its own CP, never earlier. Two bulk transactions with a CP between
  them grow past the first new run's capacity (was OUT_OF_SPACE at format 9).
- E16. Crash between CP c+1 (new run, area A) and CP c+2 → slot of c+1 opens with the new
  run; slot c (old run) would also be readable; the retired run is still allocated.
- E17. Partition store at its partition's capacity → `grow()` past `capacity()` is
  `OUT_OF_SPACE` (L6).
- E18. Create with a size below 2 MiB → rounded up to one step; a `max_file_size` in MiB past
  2^64 bytes → no bound.

Crashes and durability:

- E19. Crash at every operation of a CP (writes of the data plug, the FLUSH, the header FUA
  and its emulated fdatasync) → opens CP1 or the new CP, as the device log predicts; check()
  passes; a FULL commit and reopen succeed.
- E20. Crash during a write-back between CPs → opens CP1 (the written extents were free in
  CP1's map, BC12).
- E21. Crash after a commit without CP that evicted a snapshot → CP1's history still lists it;
  its blocks were not reused (PD2); reopen rebuilds counters and evicts it again.
- E22. Crash after a removal's commit without CP → the removed snapshot is back, still
  marked; first commit evicts it (RM2).
- E23. Crash during the first CP of a new store → partial init detected (null IDs) → a
  writable open initializes; an inspection open refuses.
- E24. Crash with an UNCLEAN newest header → rebuild counters, dead IDs found, check() clean.
- E25. Torn header in kill mode → check word fails, the other slot opens.
- E26. Prepared CP then rollback, crash at every operation including the invalidating write
  → opens CP1 (or the rolled-back CP if the invalidation did not land and nothing reused its
  blocks yet).
- E27. Reopen after a rolled-back CP whose invalidation succeeded → the zeroed slot fails HS2;
  CP1 opens; the next CP writes that slot again.
- E28. Close of a store with an UNCLEAN newest CP, crash during close's CP (kill: torn)
  → MUST open at CP c (the torn slot is the other one, HS5).
- E29. Crash during a trim pass → discards lost or partly done; reopen unaffected (TR4).
- E30. QUEUE: crash after commits without CP while a reader held old snapshots → opens CP1;
  the loaded queue is released by the first commit; nothing CP1 reaches was reused.
- E31. QUEUE: crash copy between C and the head with young entries released → opens C; young
  blocks were never reached by C (Y1).
- E32. Header slot FUA write reports failure but landed → rollback invalidates the slot;
  crash later → CP1 opens.
- E33. Invalidation write fails → store refuses writers (`CONFLICT`), readers go on; reopen
  ends the refusal and opens whatever slot is newest and openable.

Readers, removal, branches:

- E34. Remove a snapshot while a reader has it open → kept until the reader closes; evicted by
  the first commit after (RM1).
- E35. Reader opens a transient snapshot after it was queued (`open(id, true)`) → it stays
  until the reader closes; the commit in between does not evict it (SD3).
- E36. `branch_from(id)` of a removed (transient) snapshot → refused ("not persistent");
  writer lock released.
- E37. `branch_from(id)` of an evicted snapshot → "does not exist"; lock released.
- E38. `remove_branch("main")` → refused; store still opens.
- E39. A writer on branch b removes b → `CONFLICT`; snapshot ACTIVE.
- E40. Remove a branch that other branches forked from → the fork point and below stay, marked;
  a reopen does not make them heads.
- E41. Reader held across 100 CPs (COUNTERS) → its snapshot is never evicted; its blocks stay
  allocated through every CP; reads correct; on close, freed by the next commit's prepare.
- E42. Reader held across many CPs (QUEUE) → old entries ≥ its sequence wait; the queue grows;
  its area still fits (EQ6); on close all release.
- E43. QUEUE `open(id, true)` of a snapshot older than the oldest live or the last released
  young → "no longer readable".
- E44. QUEUE: `begin("other")`, `branch_from`, `remove_snapshot`, imports → refused.
- E45. Reader of an old Cow snapshot across sweeps → reads through its own BlockMap; may put
  removed IDs back in the placement cache; never wrong.

Rollback and writer lifecycle:

- E46. Rollback after a refill and a growth → pool restored, growth discarded, file larger.
- E47. Rollback of a writer that freed blocks with CP-wide postponement → the head's list
  truncated to its start size; the restored pool does not hold those blocks twice.
- E48. Rollback after prepare without CP → nothing written to the header; held blocks
  released dirty; the head's blocks readable (R6).
- E49. Writable snapshot destroyed without commit/rollback → rolled back; lock released.
- E50. Second `begin()` while a writer is active → "Another writer snapshot is still active";
  the first writer unaffected.
- E51. Commit of a FAILED snapshot → refused; rollback works.
- E52. Prepare twice, commit after a failed prepare → refused (FAILED).
- E53. Close while a writer is active → no CP; reopen at the last CP; the writer's later
  operations fail with `CONFLICT` (closed).
- E54. Rollback of a prepared CP after close → MUST NOT crash; nothing written. Open (B11):
  code dereferences the detached cache.
- E55. Snapshots used after `close()` → reads fail with `CONFLICT`.

Devices and I/O:

- E56. Read error on a cache miss in a reader → the error to the reader; nothing cached; the
  next get retries.
- E57. Read error inside a mutation → FAILED; rollback.
- E58. Write error during the CP's data plug → prepare fails (FAILED); blocks stay DIRTY;
  rollback invalidates the (unwritten) slot; store usable.
- E59. Barrier (fdatasync) error before the header → no header write; FAILED; rollback; no
  writers until a reopen (a later barrier reports success over writes the failed one lost:
  the reopen starts from the last durable CP).
- E60. Write-back error during an eviction → the block stays DIRTY; the triggering call gets
  the error (WB1).
- E61. Discard error or unsupported discards (kernel without the command) → driver switches
  to the helper; a failed discard is ignored (TR4).
- E62. Short read/write on the ring → redone synchronously; its error is the transfer's.
- E63. Merged write transfer fails → every part fails with the transfer's code (IQ4).
- E64. Readahead under a full queue → refused, nothing resident; the later get loads it.
- E65. Cache bound 0 → every unpinned block evicted at once; the full suite and the crash gate
  pass.
- E66. Writer block evicted dirty and reloaded → reloaded DIRTY, change not lost (BC15).
- E67. `create()` over a position with a write-back in flight → waits it out; the old write
  never lands after the new block's.
- E68. Second writer process on the same file / partition → "already locked" / "busy".
- E69. Partition with an ext4 signature at create → refused unless `overwrite`.

Damaged images:

- E70. Both slots damaged → open fails, both slots' problems in the message (not a panic).
- E71. Slot of an older format (9 or before) → refused with the version named.
- E72. File truncated below CP1's `file_size` → `CORRUPT_DATA`.
- E73. Superblock with an ID of no type, or metadata length 0 / huge / wrapping →
  `CORRUPT_DATA`.
- E74. Counter chain looping (size 0, next = itself), out of its area, misaligned, over
  capacity → `CORRUPT_DATA`.
- E75. Stored counter ≤ 0 → `CORRUPT_DATA`.
- E76. Pool data overlapping, out of the file, in the header → `CORRUPT_DATA` at open.
- E77. A node with level > 64, a wrong size for its position, a Cow BlockMap root that is not
  a BlockMap node → `CORRUPT_DATA`.
- E78. Eviction queue chain damaged (QUEUE) → `CORRUPT_DATA`.
- E79. Inspection open of a damaged store → opens; damaged blocks appear as rows with errors.

Trim:

- E80. Trim pass at every CP with `min_run` 4 KiB (crash gate) → no reached block discarded;
  a mutant discarding one reached block fails.
- E81. `trim()` with a writer active → refused; no discard issued.
- E82. Trim right after an open → discards every free run (record empty); a second pass finds
  nothing.
- E83. Trim pass whose map read fails during a commit → the commit stands (ST3); hint lost.
- E84. Pool extents discarded, then allocated by the next writer → written before read; no
  `DISCARDED_BYTE` ever reaches validation.

Cow IDs:

- E85. Crash after commits that gave IDs n..m without a CP → reopen reissues IDs from the CP's
  counter; the placement cache starts empty; no stale placement used.
- E86. Block made and removed in one snapshot before the flush point → never in the BlockMap,
  not a dead ID.
- E87. Refill during the flush point's chunks → the refill's own new IDs join the end of the
  pending list and are appended.
- E88. Inspection open of a Cow store with dead IDs → check() does not report them as lost.

---

# Part D. Cross-reference: invariant → algorithms that must preserve it

| Invariant | Algorithms (Part B) |
|---|---|
| L1-L4, L7 | B9, B17, B16, B2 |
| L5 (discard hint) | B16, B1 (partition create), B17 |
| L6, FG3, FG5 | B6 (growth), B1 |
| L8, L9 | B1, B2, B15 |
| IQ1-IQ4 | B9, B17, B4, B16 |
| IQ5 (discard order) | B16, B17 |
| IQ6 | B9 (plug of the CP), B17 (eviction plugs) |
| IQ7-IQ10 | B17, B4, B9 |
| IQ11, IQ12 | every I/O path on a ring |
| BC1, BC2, BC8 | B4, B5, B17 |
| BC3, BC14 | B9, B10, B11 |
| BC4 | B17 |
| BC5, BC9 | B17, B9, B6 (create over a freed block) |
| BC10 | B4, B6, B2 (damaged IDs) |
| BC12 | B17, B9, B8 (postponed frees), B11 |
| BC13 | B7, B10 (forget at commit), B11 |
| BC15 | B4 (writer reloads), B17 |
| BC16 | B4, B2 |
| BC18 | B4, B2 |
| LY1-LY4 | B6, B8, B2, B20 |
| LY5 | B2 |
| HS1-HS4 | B9, B1, B15, B19 |
| HS5 | B15 (close), B11, B9, B19 |
| HS6, HS7 | B11, B9, B2 |
| HS8 | B11, B3, B2 |
| HS9 | B9 (FULL, QUEUE), B15, B2 |
| SB1, SB2 | B3, B8, B9 |
| SB3 | B3, B7 (superblock freed with its snapshot) |
| SB4 | B2, B4 |
| SB5 | B1, B6 |
| SB6, ID1, ID2 | B3, B6 (new IDs), B2 (after crash), B10 (publish) |
| SD1-SD3 | B12, B13, B8 (prepare_eviction) |
| SD4 | B8, B10 (cleanup) |
| SD5, SD6 | B12, B10 |
| HT1, HT2, HT3 | B2, B10, B13 |
| HT4, HT5 | B10, B15, B11 |
| HT6, HT7 | B8, B10, B13 |
| BR1 | B13, B3 |
| DR1-DR3 | B5, B18, B3 |
| AM1 | B6, B1, B20 |
| AM2 | B8, B7, B6, B10, B11, B20 |
| AM3, AM4 | B6, B8, B5 |
| AM5, PD1, PD2 | B7, B8 (evicted blocks), B10, B11 |
| PD3 | B10, B11 |
| AP1, AP2 | B6, B8, B11, B2, B7 |
| AP3-AP6 | B5, B6, B8 (budget windows), Cow flush and sweeps |
| AP7 | B11, B3 |
| CN1-CN3 | B10, B11, B9 (FULL), B2 (rebuild), B18 |
| CN4 | B2 |
| CR1 | B9, B15, B19 |
| CR2 | B2 |
| CR3, CR4 | B6 (growth), B8 (retired run freed) |
| BM1 | B8 (flush, sweep), B7, B10, B11, B20 |
| BM2, BM3, BM4 | B8, B6, B7 |
| DI1-DI3 | B7, B8, B10, B11, B2 |
| PC1-PC3 | B4, B10, B11, B8 (sweep erases), B2 |
| EQ1 | B3, B13, B18, B20 |
| EQ2, EQ3 | B8 (release), B12, B10 |
| EQ4 | B7 |
| EQ5, EQ6 | B9, B19, B20 |
| EQ7, EQ9 | B2, B10 |
| EQ8 | B12 |
| FG1, FG2 | B6, B2, B20, B19 |
| FG4 | B6, B5, B8 |
| FG6 | B11, B6 |
| FG7 | B1 |
| TR1-TR6 | B16, B10, B15 (HS5), B6 |
| ST1, ST2 | B3, B10, B11, B15 |
| ST3 | B10 |
| ST4 | B15, B4, B11 |
| ST5 | B2, B20 |
| ST6 | B12, B17 |
| RS1, RS2 | B5, B8 |
| RC1, RC2 | B12, B8, B13 |
| RM1-RM3 | B13, B8, B2 |
| CL1, CL2 | B15 |
| WB1, WB2 | B17 |
| ER1-ER4 | all |

---

# Part E. Docs/code disagreements (the "Open" notes)

1. **HS5, B15**: resolved in round 1 (E-R1): close makes a new CP into the other slot.
2. **B11**: rollback's `invalidate_header_slot()` does not check that the store is still
   attached; a prepared CP rolled back after `close()` would dereference the detached cache
   (E54).
3. **A11**: the pool's capacity is 216 slots in code (`AllocationPoolData<216>`), 220 in
   docs/allocation-pool.md.
4. **B14**: AUTO counts rolled-back snapshots and their allocations, and measures the timeout
   from the CP snapshot's begin, not from the CP's commit; docs speak of commits since the
   last CP.
5. **PD1**: with head = CP1, `remove_block()` (COUNTERS) puts blocks the head's map allocates
   on the writer's list (freed at its prepare), not on the CP-wide list as
   docs/allocation-pool.md "Frees" states; it is safe only because such a block can only be a
   block the writer itself took from the pool.
6. **EQ4**: QUEUE's `remove_block()` decides "born in this transaction" by the head map's
   status; a block the writer took from a pool extent already set in the head's map goes to
   the (old) eviction queue, waiting for a CP, not back to the pool (docs P3: "returns to
   the pool at once"). Not unsafe; delays reuse.
7. **FG3**: the growth step is `max(clamp(size/4, 16 MiB, 1 GiB), 2 × needed)` with needed
   including one top-level unit; the docs' "at most 1 GiB" does not hold for large needs.
8. docs/error-model.md says of OLTP "nothing to reserve yet, as in the memory store"; the
   OLTP store is SWMR's code in QUEUE mode and reserves as SWMR does (P7).

## E-R1. Resolved in review round 1 (2026-12-08)

- close() leaves the store clean by a FULL consistency point of a system snapshot, in the other
  header slot (it rewrote the last consistency point's header in place; a torn write lost it).
  Under a writer refusal (HS8) close() writes nothing and trim() refuses.
- A rollback after close() fails with CONFLICT ("The store has been closed"; it crashed).
- Imports take a source writer only once committed (CONFLICT; a rolled-back one's blocks were given
  back).
- A held snapshot leaving the eviction queue is no longer marked evicting (a rolled-back prepare
  marked it, and the next reparenting skipped it: the store did not reopen).
- branch_from(): UNSUPPORTED in QUEUE mode; a branch that exists continues from its head only
  (CONFLICT; two heads of one branch).
- create: the store takes whole allocation-map steps of the device; a device below one step is
  INVALID_ARGUMENT (bad_optional_access, assertions in the map).
- A growth the device fails reports the device's error code (it said OUT_OF_SPACE).
- Counter/eviction chain checks count the area in COUNTER_BLOCK_SIZE blocks; eviction blocks are
  bounded by their real capacity.

## E-R2. Resolved in review round 2 (2026-12-08)

- open(id, true) refuses a snapshot a prepared writer evicts (CONFLICT), and in QUEUE mode one
  older than the young entries a prepared writer releases; a rolled-back writer clears both marks.
  The reader read blocks the commit freed and reused.
- Readahead skips a block that overlaps a resident one, or one prefetched before in its batch: a
  damaged branch node naming overlapping children panicked the I/O queue (R2), not CORRUPT_DATA.
- RingDriver makes the device's checks (L2, L7, L8) on reads and writes: a write past the size grew
  the file under the ring and was refused by the synchronous driver.
- RamDevice::grow past the memory is OUT_OF_SPACE (FG5; it panicked).
- close() while another fiber is inside the cache (a get() waiting for its load) waits for it: the
  I/O queue was destroyed with the transfer in flight (panic). get() costs +2 instructions.
- remove_branch: children that go (removed by this writer, transient of a removed branch) don't hold
  a fork point, and the walk goes on into a removed branch it reaches: two removed branches that
  shared a fork point left its snapshots in the history forever.
- remove_snapshot of the history's root is CONFLICT (it was marked, never evicted).
- set_transient, remove_snapshot, remove_branch need an ACTIVE writer (ST2): after prepare the
  change was lost, after commit it acted on a snapshot already the history's.
- branch_from: a branch name is 1..1024 bytes (INVALID_ARGUMENT; a long one failed late, as a
  generic superblock error).
- L9 fails closed: a partition whose first bytes can't be read is not taken for an empty one.
- Open: IQ7 vs IQ8 (an expired write ahead of a SYNC_READ) is a conflict of the two laws; the
  write-back controller's scan limit behind pinned entries (BC6; the controller is off by default).

## E-R3. Resolved in review round 3 (2026-12-08)

- OLTP copy_to() without compaction wrote its header with the head's consistency point + 1:
  the copy's first consistency point rewrote that header in place (HS5; a torn write lost the
  copy). The header keeps the head's number; the queue is taken with the head, before anything
  suspends.
- The system containers' IDs are refused (INVALID_ARGUMENT) by create(), the imports, find() and
  drop_ctr() of a writer: create(BlockMapCtrID) on CowLite hit an assertion, drop_ctr(directory)
  failed the snapshot, find() handed out the directory and the allocation map for writing.
- ctr_type_name_for() of a container the snapshot does not have is empty (it loaded an unset ID:
  a Cow BlockMap miss, CowLite's header read as a node); find_or_create() for SWMR snapshots did
  not compile and now creates.
- drop_ctr() of containers that reference each other (or themselves) recursed without end.
- A container property or reference over a quarter of the largest block is INVALID_ARGUMENT
  before the mutation (the root grew past the largest block: OUT_OF_SPACE, snapshot failed); a
  node is never upsized past the largest block.
- OLTP modify(): a lambda that commits itself is done (modify() threw after the work); one that
  throws is rolled back unless committed. (modify() is gone since: write(fn),
  docs/write-transactions.md.)
- DI2's wording: the sweep removes at most max(512, 2 × added) a commit.
- Not confirmed (tests kept): check() under the fiber's own writer; RS1 with a prepare evicting
  hundreds of snapshots; copy_to() racing a commit.

## E-R4. Resolved in review round 4 (2026-12-08)

- A rollback drops the blocks the writer created from the cache (BC13): its dirty bytes were
  written back later to free positions, over ranges trim() had discarded since. A writer records
  its blocks in every mode (born_, a buffer kept by the store between writers: +144 Ir an
  allocation in swmr_io_bench commit cow, 0.66%).
- A commit drops from the last trim pass's runs those its allocations touch: a range reused and
  freed again was never discarded again.
- Error codes (ER1, ST4, B2, EQ1): a second writer and calls after close() are CONFLICT; neither
  header slot opening is CORRUPT_DATA; begin(other branch) in QUEUE mode is UNSUPPORTED (they were
  INTERNAL).
- LY5 is checked from the header before any snapshot superblock is read: a cut below one failed
  with the device's read error.
- check() reports a snapshot it cannot walk as a finding and skips the store-wide checks (it threw
  CORRUPT_DATA out and kept its allocation map).
- An inspection open validates what its own walks load (history, BlockMap, counters): a damaged
  node crashed the open. What is inspected after the open stays unvalidated (ST5).
- A prepared writer's commit after close() is CONFLICT (E53): it terminated in the commit's
  noexcept part. prepare() checks the store too.
- A rollback drops its blocks from the trimmed runs as a commit does: blocks written back before it
  were left undiscarded by the next trim().
- B14: a consistency point loaded at an open has no start time; its timeout counts from the open
  (every first AUTO commit after an open made a consistency point).
- Hardening, not reproduced: readahead's cold-read counter reads 0 after close() (the cache is
  detached; a reader's walk fails at its next load).
- Open: close() with an ACTIVE, PREPARED or FAILED writer makes no consistency point: commits since
  the last one are lost (E53 is normative, CL1 assumes no writer); system snapshots of close() and
  flush() stay in the history, open time grows with them; an inspection beside a live writer sees
  positions the writer reuses (T14 states no lifetime); the inspection open can race a growth
  (fstat before the header read).

## E-R5. Resolved in review round 5 (2026-12-08)

- check() reports a snapshot that does not open (its BlockMap or directory root damaged) and a
  head allocation map that does not load; it threw them (B20).
- The iterator's prefix check (asserts on) fails with CORRUPT_DATA: branch sums damaged on the
  device pass the load validation, and the mismatch terminated a read (ER3).
- B11's Post: a rollback can leave the placement cache with fewer entries.
- ST6: open(id, true) took the writer's mutex, held from begin() to the commit: a reader
  fiber waited for another fiber's whole transaction. It checks before and after its open.
- BC7: a readahead entry of another size than a later get asks (a damaged ID's level over a
  healthy block) is dropped and the block read as asked; it failed the healthy read with
  CORRUPT_DATA until evicted.
- B15, HS5's Open, E28 and Part E #1 described close() before E-R1; rewritten.
- FG3: a growth clamped to the bound planned the counters run of the unclamped step: a store
  with a 4 MB bound stayed at 2 MB. The run is planned again for the clamped step.
- E9 (from the code, not reproduced by a test): grow_store() took its callers' pool target
  as new space to add; it adds the shortfall.
- Not reproduced, open: a cache hit is not checked against the requested ID (a damaged ID naming
  a resident block of another ID or a superblock; a test of swapped child IDs found nothing a
  check would add); a damaged older snapshot's BlockMap feeding the store's placement cache
  (4000 bit flips, the head unaffected); a write-back in flight overtaking a trim's discard (the
  run stays listed as discarded: wear, not data); readahead of a damaged ID past the device
  (refused by the device; harmless after BC7).
- Open items of this round: resolved in E-R6.

## E-R6. The open items of E-R5 (2026-12-08)

- B19: a copy that fails (either kind) leaves nothing at its path: a file is removed, a
  partition's header slots are zeroed; the plain copy accepts a partition as the compacting one
  does; the plain copy grows its device to the head it takes (a commit between the size and the
  image failed it).
- B19, BC4: the compacting copy holds no copied block across its passes (it pinned the whole
  container): copies are made, released, got again (dirty, as the writer's own) and resolved.
- BC14: eviction and the write-back controller leave held blocks dirty and unwritten.
- FG3: create() refuses a file_size above max_file_size (INVALID_ARGUMENT).
- BC7: no readahead under 128 blocks (at 64 blocks a third of the prefetches was used); a
  read-ahead block gets a second chance in the CLOCK sweep (at 64 blocks used went from 33% to
  77% before the threshold; at 128 blocks and more, 90% and more).
- TR: a trim's discards wait out write-backs in flight (wait_writes()); the cache counts
  entries WRITING (an increment and a decrement per write-back, none on reads).
- WB2: readahead checks a placement's extent against the store (placement_in_store()).
- Part F: the law → tests table; SB1, SB3, SB7 and DR3 got tests.
- Still open (not reproduced): a cache hit is not checked against the requested ID; a damaged
  older snapshot feeding the placement cache.

## E-R7. Resolved in review round 6 (2026-12-08)

- B19 (a regression of E-R6): a copy refused at the start (a partition with a file system,
  an existing path) zeroed the partition's header slots or removed the file it refused to
  overwrite. Only what the copy itself created is cleaned up.
- BC14, BC5: held blocks stayed on the dirty list: the controller, at the list's head, found
  only held blocks and wrote nothing (dirty_bytes() counted them: the throttle never
  released). Held blocks are off the list and not counted; a release lists them again.
- BC11: a write that failed (or redirtied) after a hold and its release came during the
  transfer left the block DIRTY and off the list: flush() missed it. end_write lists it.
- BC10: create() that waited out a write let another fiber insert at a position it had
  scanned: the map and the ring disagreed (an eviction freed an entry the map kept). The scan
  is made again after a wait.
- CR2: a counters or eviction chain looping back (a block naming itself) opened when the area
  was longer than the loop: the block read twice, the rest lost. A chain goes forward.
- BC7: a prefetch batch is its fiber's: another fiber's prefetch joined a suspended fiber's
  plug and waited for it (two walks, each waiting on the other, hung).
- ER4: clear() let in a call that came while it waited for the background I/O and removed the
  call's entry under its load (a failed load then erased it twice: SIGSEGV).
- B19 (from the code, no test): the OLTP head copy marked the head in use after a load that
  may suspend; a commit meanwhile released and reused blocks only the head reached.
- BC4, BC8, BC11, BC14 rewritten: held blocks above the bound; a write-back of a block changed
  during the transfer (redirtied, the torn image at a position free in CP1); the list order.
- Open (low): the history mutex held across the eviction walk's I/O (a stall); two
  interleaved shrinks evict up to twice the slack; wait_writes() under steady eviction may
  wait long; is_oltp_store() of another VERSION answers false without a message.

## E-R8. Resolved in review round 7 (2026-12-08)

- B13: a removed branch's name used again: remove_branch()'s walk took the new branch's head as
  the old branch's and stopped at the old fork point: it stayed in the history for good, its
  blocks never freed. A snapshot's branch is gone when its head does not descend from it.
- B13: remove_snapshot() of another branch's head marked it transient; the branch held it, so
  it was never evicted and stayed the head after a reopen. Refused with CONFLICT.
- TR1 rewritten: what a manual trim() may discard (blocks the last durable CP does not reach).
- B3: begin(branch) decided "continue or start from main" before it waited for the writer's
  mutex: a branch made meanwhile by another fiber's writer failed it with CONFLICT (removed:
  NOT_FOUND). Decided under the mutex.
- ER1: missing snapshots, branches and containers were INTERNAL (NOT_FOUND now); misuse in the
  wrong state (double commit, commit after rollback, trim() under a writer, remove_branch
  ("main"), a locked file, a read-only open) was INTERNAL (CONFLICT now); a create without a
  file size threw std::bad_optional_access (INVALID_ARGUMENT); SB4's metadata length out of
  range was INTERNAL (CORRUPT_DATA, from the code).
- superblock_info() of a position near 2^64: its bound check wrapped (pos + 4096), the
  device's INVALID_ARGUMENT was thrown; empty now.
- ER3 (from the code, no test): a history entry's superblock position of 0 or 1 loaded a
  header slot as a snapshot superblock, one past the store was INVALID_ARGUMENT: CORRUPT_DATA.
  A block position not aligned to its level is CORRUPT_DATA at placement (an unaligned
  resident block escaped create()'s overlap scan; one AND on the read path, not measured).
- CR4 (hardening): store_counters() checks its slot's area end, as store_evictions() does.
- Not reproduced: a container whose new nodes are larger than its root reserving at the
  root's size (a full store gives OUT_OF_SPACE, the snapshot commits); a branch name of
  exactly 1024 bytes fits (test). Open (low): the init headers record the device's size, the
  init snapshot the rounded store size (a crash between them; no snapshot to lose).
- Not reproduced: open_oltp_store() of a counters store writing a consistency point before it
  refuses (a flushed, dropped store stays byte-identical); a create too small for the device
  overwriting an old store's header slots (the old store opens).
- Open (speculative, low): a reservation that fails after a growth has changed the pool
  (grow_store, return_small_extents) leaves the snapshot ACTIVE; it needs a failing load of the
  allocation map's root, which is normally held.

## E-R9. Resolved in review round 8 (2026-12-08)

- IQ7, S1: the write tags were counted with the reads in flight, and an expired write without
  a tag held every read: a read waited for a whole backlog of expired writes (197 of 200 in
  the test). Writes take at most depth - reserve tags among themselves; reads take the rest.
- E59 (fsyncgate): a failed barrier left the store taking writers; a later barrier succeeds
  over writes the failed one lost, and a CP's header reached them. Writers are refused until
  a reopen (refuse_writers()).
- ER1, L6: ENOSPC and EDQUOT are OUT_OF_SPACE (make_io_error(), the ring driver), not IO.
- IQ11 (from the code): the ring's submission queue full in the middle of a linked
  PREFLUSH/write/FUA chain submitted it split (the FUA's fdatasync unlinked): IoRing::reserve()
  makes room for the chain first. Not observable in a test.
- IQ1 (from the code): -EINTR and -EAGAIN completions on the ring are retried synchronously,
  as the file driver retries EINTR; they failed the transfer.
- FG3 (from the code, latent): the growth tested the counters run against the step before its
  rounding to the map's step (up to 1.5 MiB more): the file could outgrow the run's capacity by
  up to 511 blocks. The step is rounded first.
- Tests of injected failures (swmr_io_error_test.cpp) whose failure falls on a barrier reopen
  the store and expect the last durable CP (E59).
- B19 (from the code): the plain OLTP copy wrote its blocks over a partition whose old header
  slots it had not invalidated (the discard at the device's creation is a hint: unsupported,
  or not reading back zeros): a crash cut it short and the old store opened over the copied
  blocks. The slots are zeroed and made durable first.
- B19, HS (from the code): the copy's two slots were written unordered (one barrier after
  both): a crash could keep the stand-in alone (the copy opened at c - 1 with an empty queue,
  the head's queue blocks leaked). The copy's header first, a barrier, then the stand-in.
- B15 rewritten: close()'s system snapshot is of the head's branch.
- Open (low): a crash in the compacting copy after its init_store() leaves an empty store at
  the path (a retry fails with "exists"); a crash in the first CP of a store created on a
  partition re-initialises it at the partition's whole size (R1: start small). The crash gate
  covers neither, nor a crash inside copy_to, a double crash, branches in the rebuild, a
  rolled-back FULL CP, a write kept in part (a subset of the writes since a barrier).
- Open (low): a growth that frees the current run at once does not tell the trim pass (a
  discard hint lost); check()'s AP1 bounds pool extents by the device's size, not file_size.
- Open (low): one EINVAL of the ring's discard command moves discards to the helper for good
  (a refused range returns EINVAL too); the helper's bound check reads FileDevice::size_
  without synchronization (trim and growth are apart under the writer lock); posix_fallocate
  emulated by glibc writes every block (a file system without fallocate).

## E-R10. Resolved in review round 9 (2026-12-08)

- ST4: a rolled-back writer's containers read on, through positions the rollback freed
  (another writer's nodes; a reload of its own block marked dirty and written to free space).
  Refused with CONFLICT at block resolution.
- B5 Pre: a container used after drop_ctr() read a null block ID inside its mutation: INTERNAL,
  the snapshot FAILED. NOT_FOUND before anything changes, the snapshot ACTIVE.
- ER1: create() of a container this snapshot has open was INTERNAL; CONFLICT.
- BC15 (from the code): a committed writer kept as a reader marked its reloaded blocks dirty and
  rewrote, in place, blocks the durable CP reaches (identical bytes: wear, and A4 broken). A
  reload is mutable only while the writer is ACTIVE or PREPARED.
- Not reproduced: a committed OLTP writer kept as a reader losing its blocks to reuse (its
  descriptor is not counted in use; 80 rewrites of a 12 MB store with a 64 KB cache read the
  kept data intact). The test is kept, harder.
- Open: user callbacks (with_value(), batch producers) re-entering the container mid-mutation
  are not guarded; multimap key-range removals do not check from <= to; a handle of a
  read-only snapshot reads its pinned root after close() (ST4 says CONFLICT). (E-R12: resolved;
  the last not reproduced.)

Round 9, code against B4, B5, B17–B20:

- B18, RS1, CN1: an import refused for space (the directory's update) had counted the imported
  root already: the snapshot ACTIVE, the root's count one too high for good after the commit
  (check() reported the mismatch). The directory is updated first, the root counted after.
- B5, B15: an import's directory update reserved as the directory's own, without the commit's
  room; imports into a full store used it up, the commit went through and close() failed with
  OUT_OF_SPACE (CowLite). An import reserves the directory's path as a user mutation.
- B5 step 2: a container property or reference that grows the root (the root doubled until
  the entry fits) was reserved at the root's current size; a refill during the doubling failed
  the snapshot. The growth reserves two blocks of the final root size first; refused, the
  snapshot stays ACTIVE.
- ER1: drop_ctr() of a prepared or committed writer was INTERNAL; CONFLICT. clone_ctr() of a
  container the snapshot does not have was INTERNAL ("BlockId is null", or the BlockMap
  lookup); NOT_FOUND, and a type without clones is UNSUPPORTED.
- ER3 (from the code, reached by a damaged-image test): a Cow block ID not in the BlockMap
  was INTERNAL; CORRUPT_DATA. The writable snapshot checks for an open BlockMap as the
  read-only one does.
- Not reproduced: drop_ctr() in a full store failing the snapshot (the removal room covers
  it; the test is kept).

Round 9, edge cases at the container boundary:

- cleanup() of a container whose root grew for its properties panicked ("packed allocator is
  out of space"): the new root was made at the size for new nodes and the metadata copied
  into it. It is made at the old root's size, as ctr_remove_all_nodes() does.
- B5 Pre: properties or references that overflow the largest root only together (each within
  a quarter of it) failed the snapshot when the doubling reached the largest block. Refused
  with INVALID_ARGUMENT before anything changes (an estimate: the entry and an eighth more).
- A container reference to a system container's ID was accepted; drop() of the container
  then dropped the other referenced containers and failed on it, for good. set_ctr_reference()
  refuses it (IStore::check_ctr_reference(), INVALID_ARGUMENT); drop() checks every reference
  before it drops any.
- Open (not reproduced): ctr_downsize_node() shrinks a root below its children's node size,
  so the next split is reserved at the smaller size (needs a fragmented store); a root grown
  for properties makes every mutation reserve at its size (a design consequence: the
  reservation counts nodes at the root's size); create() reserves one 4K block whatever the
  type's root size; a create() refused in set_root() after its root is allocated leaks it;
  commit_reserve_ is computed once per snapshot while creates raise the directory's height.
  (E-R12: resolved, except the root grown for properties.)

## E-R11. Resolved in review round 10 (2026-12-08)

Store and fiber runtime:

- IQ12: the thread's main context over a ring getting a block another fiber was loading
  hung: its reap left the loader ready, the entry LOADING, and `wait_some()` then waited for
  a completion nobody would reap. With nothing in flight it yields to the other fibers.
- IQ12: the main context blocked on the writer's mutex while a fiber's read under it was on
  the ring: nothing reaped (a hang). The scheduler reaps the bound ring in its idle step.
- ST1: a writer begun on one fiber and committed, rolled back or dropped on another panicked
  ("unlocked by a context that does not own it"). The lock is taken over by the writer's
  operations.
- BC10: a get() waiting on a prefetched block that another fiber's create() replaced used the
  detached entry; refused by a validator, it erased the map's new entry (the created block's
  data lost, the old one counted twice). After a wait, the get() checks the map again.
- Not reproduced: begin() queued behind close() building a writer on the closed store (it
  fails with the store's closed error; the test is kept).
- HS6, E23: a store created over an old store's image wrote its new slot 0 over the old one
  and then slot 1: a crash between opened the old store from slot 1 (over blocks a partition
  create had discarded). Both slots are zeroed, durable, first; a partition create zeroes them
  before its discard.
- Cluster CL2 (2026-12-16): HT5's fix below made a QUEUE store unable to roll back to its previous CP,
  an omission against COUNTERS; EQ2 now holds CP2's blocks, QUEUE keeps CP2, format 11.
- HT5 (from the code): a QUEUE store's open read the other slot's snapshot superblock to make
  CP2, which QUEUE then drops; in QUEUE the queue released that block at the next CP and a
  commit may reuse it, so the open failed with CORRUPT_DATA. QUEUE skips CP2.
- BM1, DI3: a Cow file store took `reclamation(QUEUE)`; its open (QUEUE: no counters) never
  found the BlockMap's dead IDs again. UNSUPPORTED at create (QUEUE is the OLTP stores').
- HS3 (text): the open's error names both slots' problems (the text said the first's).
- B13: a removed branch's walk counted the child it came from once more: a fork point of one
  other branch (in its middle or at its head) was evicted with the branch, the other branch
  reparented to the snapshot before. The walk goes on past a snapshot only when none of its
  children stays (the visit counters are gone).
- A long persistent history torn down on a fiber overflowed the stack (a descriptor released
  its parent's children from its destructor, recursively, as deep as the chain: 20,000
  snapshots on a 1 MiB stack). The history cuts the tree's links before its descriptors go.
- Open (not reproduced): a remove_branch() refused for space halfway leaves the branch marked
  as removing, and a retry does not walk again; an unclean reopen (counters rebuild) and
  check() open every snapshot of the history at once (memory grows with the history);
  history_info() reads flags of snapshots after the last CP from CP1's history container.
  (All resolved in E-R12.)
- Open: `history_mutex_` is held across an eviction walk's reads (`for_all_evicting_snapshots`):
  a reader's open() or a descriptor's release waits for them (ST6 says readers wait only on a
  block in I/O); a prefetch batch whose BlockMap lookup waits on its own unsubmitted plug
  (damaged store, speculative); `RingDriver::finished` (noexcept) may construct the discard
  helper's thread. (E-R12: resolved.)

## E-R12. The open items of E-R10 and E-R11 (2026-12-09)

Reproduced and fixed:

- B5 Pre: a user function the container calls mid-operation (with_value()'s, a batch's
  producer) that changed the container ran on stale iterators: with_value() updated through a
  position the function's own inserts had moved (the value landed by another key, or the
  check failed), a producer's insert changed the tree under the half-built batch. A mutation
  started while another runs (`ctr_mutate_as()` marks the container) and a with_value() whose
  function mutated (the container's mutation count) are CONFLICT, before the operation
  changes anything; the snapshot stays ACTIVE.
- Multimap key-range removals with from > to: the cursors crossed and the removal aborted.
  An empty range (nothing removed).
- history_info() read the entries of CP1's history container: a snapshot committed after the
  last consistency point had no metadata. It reads the head's, as history_view() does.

From the code (not reproduced by a test; the fix is the code's argument):

- ctr_downsize_node() shrank a root to 8K whatever the container's node size: a root below its
  children, the next split reserved at the smaller size. Not below the root metadata's node
  size.
- create() reserved one 4K block for the root whatever the type's root size, and its directory
  update as the directory's own: a refill failed the snapshot, or a refused update left the
  allocated root unreferenced. It reserves the root at its size and the directory's path as a
  user mutation (as an import does) before the root is made.
- The commit's own room was computed once a snapshot; creates raise the directory's height.
  It is counted again after each directory update.
- A remove_branch() refused halfway (a history update refused for space) left the branch
  marked as removing; a retry returned at once and the unwalked snapshots stayed for good. The
  mark is undone on a failure; a retry walks again and passes what the first walk marked.
- An unclean reopen (the counters' rebuild) and check() opened every snapshot of the history at
  once. They open one at a time.
- ST6: `history_mutex_` was held across the eviction walk's block reads. The evicting
  descriptors are collected under it and walked without it (an evicting descriptor stays in
  the queue until this writer's commit or rollback, and readers refuse it).
- A prefetch batch's BlockMap lookups ran inside the batch: a lookup that read a node a
  previous prefetch of the batch had asked for waited on its own unsubmitted plug (a damaged
  store). The placements are looked up first, the batch made after.
- `RingDriver::finished()` (noexcept) started the discard helper's thread on a ring that
  refused discards: a failure to start it terminated. Then the discard runs synchronously.

Not reproduced: a read-only snapshot's container read after close() (it is CONFLICT; the
test is kept).

Open: a root grown for properties makes every mutation reserve at its size (the reservation
counts nodes at the root's size; a design consequence, to revisit with the reservation's
estimate).

---

# Part F. Conformance: law → tests (2026-12-08)

The tests that trigger a law's condition and check its outcome. "partial" names what is not
checked. Laws without a test are held by the code's own checks (listed after the table). A
change of a law changes its row; a new test of a law adds itself here.

| Law | Tests | Note |
|---|---|---|
| IQ1 | io_queue_test.cpp: "io queue: every part of a failed merged transfer fails (R1, R4)"; io_queue_test.cpp: "io queue: tags, epochs and completions on random submissions (S3, S5, R1)"; io_queue_test.cpp: "io queue: random plugs agree with a model (R1, R2)" | partial: the completing thread |
| IQ2 | io_queue_test.cpp: "io queue: flushes and PREFLUSH requests order a plug (R2)"; io_queue_test.cpp: "io queue: random plugs agree with a model (R1, R2)" | partial: FUA never merged |
| IQ3 | io_queue_test.cpp: "io queue: FLUSH, PREFLUSH and FUA make writes durable (R3)" | |
| IQ4 | io_queue_test.cpp: "io queue: every part of a failed merged transfer fails (R1, R4)" | partial: the first part's error vs the others' |
| IQ5 | io_queue_test.cpp: "io queue: discards are ordered as writes and not merged (R5)"; ring_driver_test.cpp: "ring driver: discards in a file, on the ring and by the helper" | partial: by read-back |
| IQ6 | io_queue_test.cpp: "io queue: overlapping requests in one plug terminate with a message (R2)" | |
| IQ7 | io_queue_test.cpp: "io queue: reads overtake queued writes, checkpoints overtake write-backs (S1)" | |
| IQ7 (reserve) | io_queue_test.cpp: "io queue: a read under a backlog of expired writes" | |
| E59 | swmr_io_error_test.cpp: "a failed barrier: no writers until a reopen" | |
| IQ8 | io_queue_test.cpp: "io queue: a write dispatches within its deadline under a stream of reads (S2)" | partial: WRITEBACK class only |
| IQ9 | io_queue_test.cpp: "io queue: tags, epochs and completions on random submissions (S3, S5, R1)" | |
| IQ10 | io_queue_test.cpp: "io queue: readahead is refused when the queue is full of it (S4)" | partial: a test limit, not the default |
| IQ11 | ring_driver_test.cpp: "ring driver: FUA writes, native and emulated"; ring_driver_test.cpp: "ring driver: discards in a file, on the ring and by the helper"; ring_driver_test.cpp: "ring driver: discards on a partition by the ring's command" | partial: the partition test needs one |
| IQ12 | ring_driver_test.cpp: "ring driver: fibers on a block cache while the event loop reaps"; ring_driver_test.cpp: "ring driver: the cache's controller from the main context"; ring_driver_test.cpp: "ring driver: the main context gets a block a fiber is loading"; swmr_readahead_test.cpp: "swmr: the main context's begin() behind a fiber's writer on a ring" | partial |
| BC1 | block_cache_test.cpp: "block cache: a random run against a model"; block_cache_test.cpp: "block cache: reader fibers while a writer fiber creates and evicts" | |
| BC2 | block_cache_test.cpp: "block cache: a random run against a model"; block_cache_test.cpp: "block cache: reader fibers while a writer fiber creates and evicts" | |
| BC3 | block_cache_test.cpp: "block cache: a random run against a model"; io_queue_test.cpp: "io queue: the cache's flush and write-backs are plugged and merged" | |
| BC4 | block_cache_test.cpp: "block cache: eviction writes back in batches (W3)"; swmr_misuse_test.cpp: "OLTP copy_to(compaction) within the cache bound" | |
| BC5 | block_cache_test.cpp: "block cache: the write-back controller (W2: C5, C6)"; ring_driver_test.cpp: "ring driver: the cache's controller from the main context" | |
| BC6 | block_cache_test.cpp: "block cache: the write-back controller (W2: C5, C6)" | |
| BC7 | block_cache_test.cpp: "block cache: prefetch (R1, C7)"; block_cache_test.cpp: "block cache: a prefetch batch of another fiber"; swmr_readahead_test.cpp: "swmr readahead: a cold scan reads the leaves ahead"; swmr_readahead_test.cpp: "swmr readahead: a cold scan under a cache of 128 blocks" | |
| BC8 | block_cache_test.cpp: "block cache: pinned blocks outlive the bound"; block_cache_test.cpp: "block cache: a pin outlives its cache" | partial: a write-back of a block changed in flight |
| BC9 | block_cache_test.cpp: "block cache: concurrent loads of one block load it once" | partial: create()/flush() waiting out a write |
| BC10 | block_cache_test.cpp: "block cache: a refused prefetched block create() replaced"; block_cache_test.cpp: "block cache: a larger block replaces the ones it covers"; block_cache_test.cpp: "block cache: create() over a block inserted while it waited"; swmr_damaged_image_test.cpp: "damaged images: superblock_info at every position" | partial: CORRUPT_DATA as no crash |
| BC11 | block_cache_test.cpp: "block cache: the write-back controller (W2: C5, C6)"; block_cache_test.cpp: "block cache: a failed write after a hold and its release is listed" | partial: the list's order |
| BC12 | swmr_io_error_test.cpp: "a write that lands and fails: a crash after the rollback opens the last good consistency point"; cow_blockmap_test.cpp: "stores: a crash after a rolled-back consistency point, small cache" | partial: by recovery |
| BC13 | swmr_misuse_test.cpp: "a rolled-back writer's blocks are not written later"; trim_test.cpp: "cache: freed blocks are forgotten" | |
| BC14 | block_cache_test.cpp: "block cache: eviction leaves held blocks unwritten (BC14)"; block_cache_test.cpp: "block cache: the controller writes past held blocks"; cow_blockmap_test.cpp: "stores: a rollback after prepare() keeps what prepare() freed" | |
| BC15 | swmr_io_error_test.cpp: "an I/O error in a read fails the snapshot; the store goes on after a rollback" | partial: DIRTY at reload not observed |
| BC16 | block_cache_test.cpp: "block cache: a failed validation caches nothing"; block_cache_test.cpp: "block cache: a per-call validator" | partial: a waiter's retry |
| BC17 | block_cache_test.cpp: "block cache: reader fibers while a writer fiber creates and evicts" | partial |
| BC18 | block_seal_test.cpp: "S2: every node an SWMR store wrote is sealed"; block_seal_test.cpp: "S3: a node whose bytes do not hash to its seal is CORRUPT_DATA when read"; swmr_damaged_image_test.cpp: "damaged images: counter blocks" | partial: superblock copies, write-back before the flush |
| LY1 | allocator_test.cpp: "AllocationPool: load() refuses a pool that breaks an invariant" | partial |
| LY2 | block_relations_test.cpp: "block_relations.allocation_map_runs_partition_the_file" | partial |
| LY3 | block_relations_test.cpp: "block_relations.allocation_map_runs_partition_the_file" | |
| LY4 | block_relations_test.cpp: "block_relations.allocated_space_is_blocks_superblocks_counters_and_pool" | partial: the retired run |
| LY5 | swmr_misuse_test.cpp: "a store cut short at any size"; swmr_misuse_test.cpp: "file stores: a truncated file does not open" | |
| HS1 | swmr_crash_test.cpp: "SWMR crash gate: every operation of a run, kill and lose"; swmr_io_error_test.cpp: "a torn write of close()'s header keeps the last consistency point" | partial |
| HS2 | swmr_damaged_image_test.cpp: "damaged images: an open fails with an error or opens, it does not crash"; swmr_misuse_test.cpp: "error codes of misuse and damage" | partial: another VERSION |
| HS3 | swmr_crash_test.cpp: "SWMR crash gate: every operation of a run, kill and lose" | |
| HS4 | swmr_crash_test.cpp: "SWMR crash gate: every operation of a run, kill and lose" | |
| HS5 | swmr_misuse_test.cpp: "OLTP copy_to(): the copy's first consistency point keeps its header"; swmr_io_error_test.cpp: "a torn write of close()'s header keeps the last consistency point" | |
| HS6 | swmr_misuse_test.cpp: "OLTP copy_to(): the copy's first consistency point keeps its header"; swmr_crash_test.cpp: "SWMR crash gate: a create over an old store's image" | partial |
| HS7 | cow_blockmap_test.cpp: "stores: a crash after a rolled-back consistency point"; swmr_io_error_test.cpp: "a write that lands and fails: a crash after the rollback opens the last good consistency point" | |
| HS8 | swmr_io_error_test.cpp: "a header that can't be invalidated: no writers until a reopen" | |
| HS9 | store_inspect_test.cpp: "SWMR inspection open of an unclean store reports it and changes nothing" | |
| HS10 | superblock_metadata_test.cpp: "SWMR superblock metadata: an oversized document is refused" | partial |
| SB1 | swmr_misuse_test.cpp: "snapshot superblocks: IDs, positions, sequences"; swmr_misuse_test.cpp: "the first AUTO commit after an open" | partial: sequences only |
| SB2 | swmr_misuse_test.cpp: "the first AUTO commit after an open" | partial |
| SB3 | swmr_misuse_test.cpp: "snapshot superblocks: IDs, positions, sequences" | |
| SB4 | swmr_damaged_image_test.cpp: "damaged images: a snapshot superblock's words set to huge values"; superblock_metadata_test.cpp: "SWMR superblock metadata: a bad length is refused on read" | |
| SB5 | swmr_misuse_test.cpp: "file stores: a size below one allocation step is rounded up"; swmr_misuse_test.cpp: "device stores of odd sizes" | partial |
| SB6 | cow_blockmap_test.cpp: "cow: IDs given again after rollbacks resolve to their new blocks" | partial |
| SB7 | swmr_misuse_test.cpp: "snapshot superblocks: IDs, positions, sequences" | |
| SD1 | model/swmr_store_model_test.cpp: "model.regress.swmr_reader_descriptor_refs" | partial |
| SD2 | swmr_misuse_test.cpp: "history: a reader of a snapshot waiting for eviction" | partial |
| SD3 | swmr_misuse_test.cpp: "history: a reader of a snapshot waiting for eviction"; swmr_misuse_test.cpp: "history: a rolled-back prepare, then a reader of a queued snapshot" | |
| SD4 | swmr_misuse_test.cpp: "history: a snapshot opened between prepare and commit" | |
| SD5 | model/swmr_store_model_test.cpp: "model.regress.swmr_reader_descriptor_refs" | partial |
| HT1 | swmr_branching_test.cpp: "SWMR branches recover after a writer with interleaved branch commits was killed"; model/swmr_store_model_test.cpp: "model.regress.swmr_reopen_forked_head" | |
| HT2 | swmr_branching_test.cpp: "SWMR begin(branch) continues an existing branch and starts a new one from main" | partial: reparenting |
| HT3 | model/swmr_store_model_test.cpp: "model.regress.swmr_reopen_forked_head"; model/swmr_store_model_test.cpp: "model.regress.swmr_removed_branch_after_crash" | |
| HT6 | swmr_misuse_test.cpp: "persistent snapshots removed at random"; swmr_misuse_test.cpp: "history: snapshots loaded at open are reclaimed when removed" | |
| HT7 | model/swmr_store_model_test.cpp: "model.regress.swmr_history_view_without_cp" | partial |
| BR1 | swmr_misuse_test.cpp: "history: a writer removing its own branch"; model/swmr_store_model_test.cpp: "model.regress.swmr_removed_branch_after_crash" | partial |
| DR1 | swmr_misuse_test.cpp: "containers with the system containers' IDs"; swmr_misuse_test.cpp: "drop and find of the system containers" | |
| DR2 | swmr_misuse_test.cpp: "container imports between snapshots and stores" | partial: by check() |
| DR3 | swmr_misuse_test.cpp: "an import over a container open in the snapshot" | |
| AM1 | block_relations_test.cpp: "block_relations.allocation_map_runs_partition_the_file"; model/swmr_growth_test.cpp: "model.store.growth.cow" | |
| AM2 | block_relations_test.cpp: "block_relations.allocated_space_is_blocks_superblocks_counters_and_pool"; model/pool_stress_test.cpp: "model.pool.stress.cow" | |
| AM4 | model/pool_stress_test.cpp: "model.pool.stress.cow" | partial |
| AM5 | model/pool_stress_test.cpp: "model.pool.crash_evicted.cow" | |
| AP1 | allocator_test.cpp: "AllocationPool: load() refuses a pool that breaks an invariant"; allocator_test.cpp: "AllocationPool: random operations keep the invariants" | |
| AP2 | model/pool_stress_test.cpp: "model.pool.stress.cow" | |
| AP3 | allocator_test.cpp: "AllocationPool: the reserve is kept for reserved allocations" | partial: R = U + L |
| AP4 | model/pool_stress_test.cpp: "model.pool.stress.cow"; cow_blockmap_test.cpp: "cow: out of space in the BlockMap's batches fails the snapshot, a rollback keeps the store" | |
| AP5 | model/pool_stress_test.cpp: "model.pool.quiet_commits.cow"; model/pool_stress_test.cpp: "model.pool.stress.cow" | |
| AP6 | allocator_test.cpp: "AllocationPool: borrowing never fills the pool past its capacity"; allocator_test.cpp: "AllocationPool: load() refuses data that does not fit" | partial: "too small for this store" |
| AP7 | cow_blockmap_test.cpp: "stores: a prepared snapshot rolled back"; model/pool_stress_test.cpp: "model.pool.rollback_deferred.cow" | |
| CN1 | store_inspect_test.cpp: "SWMR inspection open reads every snapshot and leaves the file unchanged" | |
| CN2 | swmr_counters_test.cpp: "swmr counters: deltas below zero terminate, stored counters below one fail the open" | |
| CN3 | cow_blockmap_test.cpp: "stores: a prepared snapshot rolled back" | partial |
| CN4 | swmr_branching_test.cpp: "SWMR main branch recovers after a killed writer" | |
| CR1 | swmr_io_error_test.cpp: "a torn write of close()'s header keeps the last consistency point" | partial |
| CR2 | swmr_damaged_image_test.cpp: "damaged images: counter blocks"; swmr_damaged_image_test.cpp: "damaged images: a counters chain looping back" | partial: no crash |
| CR3 | swmr_misuse_test.cpp: "file stores fill up to max_file_size"; swmr_misuse_test.cpp: "growth up to a small max_file_size" | |
| CR4 | model/swmr_growth_test.cpp: "model.store.growth.bulk" | partial |
| ID1 | cow_blockmap_test.cpp: "cow: IDs given again after rollbacks resolve to their new blocks" | |
| BM1 | block_relations_test.cpp: "block_relations.block_map_agrees_with_blocks" | |
| BM2 | cow_blockmap_test.cpp: "cow: out of space in the BlockMap's batches fails the snapshot, a rollback keeps the store" | partial |
| BM3 | cow_blockmap_test.cpp: "cow: the BlockMap's dead IDs are removed in sweeps" | partial |
| DI1 | cow_blockmap_test.cpp: "cow: the BlockMap's dead IDs are removed in sweeps" | |
| DI2 | cow_blockmap_test.cpp: "cow: the sweeps keep up with commits that free many IDs"; swmr_misuse_test.cpp: "a refused writer commits with dead-ID sweeps due" | |
| DI3 | cow_blockmap_test.cpp: "cow: an inspected store checks clean with dead IDs in its BlockMap"; swmr_misuse_test.cpp: "a Cow store with QUEUE reclamation" | |
| PC1 | cow_blockmap_test.cpp: "cow: IDs given again after rollbacks resolve to their new blocks" | |
| PC2 | cow_blockmap_test.cpp: "cow: the BlockMap's dead IDs are removed in sweeps" | partial |
| PC3 | swmr_misuse_test.cpp: "the head reads the same after check() walked a damaged older snapshot" | partial |
| PD1 | model/pool_stress_test.cpp: "model.pool.rollback_deferred.cow" | partial |
| PD2 | model/pool_stress_test.cpp: "model.pool.crash_evicted.cow" | |
| PD3 | model/pool_stress_test.cpp: "model.pool.rollback_deferred.cow" | partial |
| EQ1 | swmr_misuse_test.cpp: "error codes of misuse and damage"; model/oltp_store_model_test.cpp: "model.store.oltp.unsupported" | |
| EQ2 | swmr_misuse_test.cpp: "OLTP: a committed writer kept as a reader"; model/oltp_store_model_test.cpp: "model.store.oltp.reclamation" | |
| EQ3 | trim_test.cpp: "QUEUE: young blocks are released before the next consistency point"; model/oltp_store_model_test.cpp: "model.store.oltp.young" | |
| EQ4 | model/oltp_store_model_test.cpp: "model.store.oltp.reclamation" | partial |
| EQ5 | model/oltp_store_model_test.cpp: "model.store.oltp" | partial: by check() |
| EQ7 | swmr_readahead_test.cpp: "OLTP copy_to() while a writer commits" | partial |
| EQ8 | trim_test.cpp: "QUEUE: young blocks are released before the next consistency point" | |
| EQ9 | store_relations_test.cpp: "store_relations.oltp_store"; swmr_rollback_cp_test.cpp: "CL2: a store rolls back its last consistency point" | |
| TP1 | swmr_rollback_cp_test.cpp: "CL2: a two-phase prepare's head is in doubt until an open decides", "CL2: a two-phase prepare needs the last consistency point as its parent", "CL2: a second rollback in a row has nothing to return to" | |
| FG1 | swmr_crash_test.cpp: "SWMR crash gate: a store that grows" | partial |
| FG2 | model/swmr_growth_test.cpp: "model.store.growth.cow" | partial |
| FG3 | swmr_misuse_test.cpp: "growth up to a small max_file_size"; swmr_misuse_test.cpp: "create() with file_size above max_file_size"; swmr_misuse_test.cpp: "file stores: a huge max_file_size is no bound" | partial: the step's clamp |
| FG4 | model/swmr_growth_test.cpp: "model.store.growth.bulk" | partial |
| FG5 | swmr_io_error_test.cpp: "a growth the device fails is reported as its error"; swmr_misuse_test.cpp: "file stores bound by max_file_size: refused, committed, removed" | |
| FG6 | model/swmr_growth_test.cpp: "model.store.growth.bound" | partial |
| FG7 | swmr_misuse_test.cpp: "file stores: a size below one allocation step is rounded up" | partial |
| TR1 | trim_test.cpp: "trim: explicit passes discard free space only" | |
| TR2 | trim_test.cpp: "trim: discards among readers, transient commits and a small cache"; swmr_misuse_test.cpp: "trim() after a rollback that wrote back" | |
| TR3 | swmr_crash_test.cpp: "SWMR crash gate: trimming at every consistency point" | |
| TR4 | swmr_io_error_test.cpp: "an I/O error in a read fails the snapshot; the store goes on after a rollback" | partial: no failing discard |
| TR5 | trim_test.cpp: "trim: the policy's passes at consistency points"; block_cache_test.cpp: "block cache: wait_writes() waits out write-backs in flight" | partial |
| TR6 | trim_test.cpp: "trim: AUTO trims a partition, not a file" | partial |
| ST1 | swmr_misuse_test.cpp: "error codes of misuse and damage"; swmr_readahead_test.cpp: "swmr: a writer committed by another fiber"; swmr_readahead_test.cpp: "swmr: begin() queued behind close()" | partial |
| ST2 | swmr_misuse_test.cpp: "history changes of a writer that is not active"; cow_blockmap_test.cpp: "stores: a prepared snapshot rolled back" | |
| ST3 | swmr_io_error_test.cpp: "an I/O error in a read fails the snapshot; the store goes on after a rollback" | partial |
| ST4 | swmr_misuse_test.cpp: "error codes of misuse and damage"; swmr_misuse_test.cpp: "a prepared writer committed after close()" | |
| ST5 | store_inspect_test.cpp: "SWMR inspection open works beside a live writer"; swmr_damaged_image_test.cpp: "damaged images: inspection opens" | |
| ST6 | swmr_readahead_test.cpp: "open(id, true) beside another fiber's writer" | partial: open(id, true) only |
| RS1 | cow_blockmap_test.cpp: "stores: a snapshot refused a mutation for space commits what it did"; swmr_misuse_test.cpp: "a refused writer commits while evicting many snapshots" | |
| RS2 | cow_blockmap_test.cpp: "stores: a store refused an insert for space removes"; swmr_misuse_test.cpp: "file stores bound by max_file_size: refused, committed, removed" | |
| RC1 | swmr_misuse_test.cpp: "OLTP: a committed writer kept as a reader" | |
| RC2 | swmr_misuse_test.cpp: "history: a snapshot opened between prepare and commit" | |
| RM1 | swmr_misuse_test.cpp: "history: a reader of a snapshot waiting for eviction" | |
| RM2 | model/swmr_store_model_test.cpp: "model.regress.swmr_removed_branch_after_crash" | partial |
| RM3 | swmr_misuse_test.cpp: "history: snapshots loaded at open are reclaimed when removed" | |
| ER1 (codes) | swmr_misuse_test.cpp: "error codes of misuse, round 7"; swmr_misuse_test.cpp: "error codes of misuse and damage" | |
| SB (info) | swmr_misuse_test.cpp: "superblock_info() past the end of the address space"; swmr_misuse_test.cpp: "a branch name of the largest size" | |
| ST4 (rolled back) | swmr_misuse_test.cpp: "a rolled-back writer's container" | |
| B5 (dropped) | swmr_misuse_test.cpp: "a container used after drop_ctr()"; swmr_misuse_test.cpp: "create() of a container open in the snapshot" | |
| B5 (space) | swmr_misuse_test.cpp: "imports into a full store"; swmr_misuse_test.cpp: "a large container property in a full store"; swmr_misuse_test.cpp: "drop_ctr() in a full store" | |
| ER1 (round 9) | swmr_misuse_test.cpp: "error codes at the store/container boundary, round 9" | |
| B5 (root entries) | swmr_misuse_test.cpp: "container properties that together overflow the root"; swmr_misuse_test.cpp: "a container reference to a system container"; swmr_misuse_test.cpp: "cleanup() of a container with a large root" | |
| B3 (begin) | swmr_misuse_test.cpp: "begin(branch) waiting for another fiber's writer" | |
| B13 (removal) | swmr_misuse_test.cpp: "history: removing two branches that share a fork point"; swmr_misuse_test.cpp: "history: a removed branch's name used again"; swmr_misuse_test.cpp: "history: removing another branch's head"; swmr_misuse_test.cpp: "history: a removed branch's fork point of one other branch" | |
| HT (teardown) | swmr_misuse_test.cpp: "history: a long persistent history closed on a fiber" | |
| B5 (callbacks) | swmr_misuse_test.cpp: "a user function changing its own container" | |
| B5 (key ranges) | ctr_multimap_test.cpp: "multimap: remove_all() of a reversed key range" | |
| ST4 (closed reader) | swmr_misuse_test.cpp: "a reader of a one-node container after close()" | |
| HT (history_info) | swmr_misuse_test.cpp: "history_info() past the last consistency point" | |
| CL1 | swmr_branching_test.cpp: "SWMR branches are isolated across alternating commits, reopen and inspection" | |
| CL2 | swmr_io_error_test.cpp: "a torn write of close()'s header keeps the last consistency point" | |
| WB1 | swmr_io_error_test.cpp: "a write that lands and fails: a crash after the rollback opens the last good consistency point" | partial |
| ER1 | swmr_misuse_test.cpp: "error codes of misuse and damage"; failed_mutation_test.cpp: "a block that fails load-time validation is CORRUPT_DATA when it is read" | |
| ER2 | failed_mutation_test.cpp: "a read that fails halfway through a mutation fails the snapshot, and a rollback leaves the store as it was" | |
| ER3 | swmr_damaged_image_test.cpp: "damaged images: a Cow root ID not in the BlockMap"; swmr_damaged_image_test.cpp: "damaged images: node header words set to ~0"; swmr_misuse_test.cpp: "check() over damaged blocks reports findings"; swmr_misuse_test.cpp: "the head reads the same after check() walked a damaged older snapshot" | |
| ER4 | swmr_counters_test.cpp: "swmr counters: deltas below zero terminate, stored counters below one fail the open"; io_queue_test.cpp: "io queue: overlapping requests in one plug terminate with a message (R2)"; block_cache_test.cpp: "block cache: clear() and a call that came in meanwhile" | partial |

Held by the code, no test through the API: **SD6** (descriptors copy fields; structural),
**HT4**, **HT5** (the history's CP1/CP2 shift; internal state), **AM3** and **BM4** (no
reentry: the code's checks fail the snapshot), **ID2** (TYPE3 and counter IDs differ in
their base), **EQ6** (the queue's area is sized for every block: an assertion), **WB2**
(`placement_in_store()` refuses a readahead outside the store; the device refuses the rest).
