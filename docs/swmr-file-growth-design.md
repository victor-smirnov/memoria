# SWMR file growth

Status: accepted 2026-12-07 (the user: «да, делай растущий файл»), done: F1-F3 (2026-12-07).

## Why

An SWMR store's file has its full size from creation (`SWMRParams(file_size_mb)`), and the
allocation map covers all of it. docs/oltp-store-design.md, O6: a refill takes a map leaf's
largest free runs first, so allocation walks through the whole file before it reuses a freed
block.

- On ext4 every `fdatasync` of that first lap converts unwritten extents and commits the
  journal. A durable OLTP commit costs 6.4 ms on the first lap against 4.4 ms after it, and
  the first lap of a 4 GiB file is about 10,000 commits of 100 upserts.
- A file sized for the data it may hold some day takes that space from the start.

A file that starts small and grows when the store runs out of space keeps the written part
of the file about as large as the data. The first-lap cost is then paid only for space the
data grows into.

## Decisions

### G1. The superblock's `file_size` is the store's size

- A snapshot's superblock holds the size of the store as that snapshot sees it: the
  positions its allocation map covers. Growth changes it in the snapshot that grows; older
  snapshots keep theirs.
- The file may be larger than the head's `file_size`: a crash after the file grew and
  before the commit that grew the store. The extra space is unused, and a later growth
  takes it first (the device grow is then a no-op).
- `buffer_size()` stays the device's size. It is the bound of reads: a block must lie in
  the file.
- Format 5: the superblock gets the retired counters run (G4). `magic_buffer_` shrinks
  by 24 bytes to make room.

### G2. When and by how much

- Growth happens where the writer now fails with OUT_OF_SPACE, after a refill found
  nothing:
  - `allocate_ordinary_block()`;
  - `reserve_blocks()`, before a container mutation;
  - `ensure_leaf_update_budget()`, in prepare().

  These are the refill points, safe for an allocation map update. A store that cannot grow
  fails as before.
- The step is a quarter of the store's size, rounded up to the map's step of 2 MiB. It is
  at least 16 MiB and at least what the caller needs, and at most 1 GiB. Slots also bound
  it: the new range enters the pool as top-level extents of at most 255 MiB, one per free
  slot.
- `SWMRParams::max_file_size(mb)` bounds the size; there is no bound by default. The size
  given at creation is the initial size.
- Stores over a caller's buffer (lite raw) and the mmap-free device stores in tests can
  grow only if their device can. A RamDevice over a caller's region cannot, and the store
  fails with OUT_OF_SPACE as before.

### G3. The steps of a growth (`grow_store(needed)`, in the writer)

1. The device grows (`BlockDevice::grow`, `posix_fallocate` for a file: space, no writes).
   Out of space on the device is OUT_OF_SPACE, and the snapshot fails as before.
2. If the counters run is too small for the new size, a new run is carved from the start
   of the new range (G4).
3. The rest of the range goes into the pool as top-level extents.
4. The allocation map is expanded by the range (`expand()`, its new leaves' bits free).
   Then the whole range is marked allocated (`setup_bits(range, true)`), because the pool
   holds it: the pool's law that its extents are set in the map. The new counters run is
   set too. The blocks these updates copy come from the pool, which now has the new
   space. The updates run in an unbounded window, as a refill's do.
5. The snapshot's superblock gets the new `file_size`.

A rollback discards the snapshot's map and superblock, and with them the growth. The file
stays larger: the next growth reuses that space (G1).

### G4. The counters run

- The counters run (two areas, one per header slot, docs/swmr-aio-design.md A10) holds the
  counters of every block of the store in COUNTERS mode, and the eviction queue in QUEUE
  mode. It is sized for the store's blocks.
- When growth makes the store larger than the run holds, a new run is sized for twice the
  new size and carved contiguous from the new range. The snapshot's superblock points to
  it, and the old run becomes the retired run (`retired_counters_pos/blocks`) with
  `retired_counters_cp`, the consistency point sequence at which it may be freed.
- Each header uses its own superblock's run, so headers of older consistency points still
  read the old run.
- The first consistency point c after the growth writes its slot's area of the new run.
  The other slot's header (c − 1) still points to the old run. Consistency point c + 1
  writes the new run's other area. Once it is durable, no header points to the old run.
- So `retired_counters_cp` = (the next consistency point's sequence) + 1, and the
  prepare() of that consistency point frees the old run in its map (`setup_bits(run,
  false)`, budgeted as the deallocations are) and clears the field.
- A crash before that leaves a header whose superblock still holds the field, and the run
  is freed later.
- **Two retired runs (format 10, 2026-12-13).** A run retired before consistency point c
  waits until the prepare of c + 1. So at most two runs wait at once: one retired before the
  last consistency point (its cp = last + 1) and one retired since (its cp = last + 2). A
  growth that needs a new run:
  - frees the current run at once if it was carved since the last consistency point (no
    header read it; a retired run with cp = last + 2 shows a replacement since);
  - otherwise retires it into the free slot with cp = last + 2. A slot is free, because the
    other one, if set, has cp = last + 1.

  Formats 5 to 9 had one slot, and a growth while a run was retired was bounded by the current
  run's capacity. Two large transactions in a row, with a consistency point between them,
  then failed with OUT_OF_SPACE: in msqld, the second INSERT of 500,000 rows into an OLTP
  database at 132 MiB, the capacity of its first new run (2026-12-13). If both slots are ever
  set, the old bound stays as the fallback (it does not happen by the argument above).

### G5. check()

- The allocation map covers exactly `file_size` blocks of the head, and `file_size` ≤ the
  device's size.
- The retired run, when set, counts as allocated, as the current run does.
- datascope's superblock relation gets the retired run's columns.

## Stages

- F1. Format 5 and the size laws (G1, G5): `file_size` as the store's size, the retired run
  fields, check(). No growth yet; the full suite.
- F2. Growth (G2-G4): `grow_store()`, `SWMRParams::max_file_size`, the counters run
  relocation and freeing. Tests:
  - the model tests of SWMR and OLTP from a small file (the minimum), so that every run
    grows many times;
  - the crash gate with growth (CrashDevice grows);
  - a unit test of the run's relocation across consistency points and a crash between
    them;
  - check() after each.
- F3. Costs: durable commits from a small file against the 4 GiB file (the first lap), the
  file's size after a run, LMDB alongside; and how refills behave once the store is full
  of holes. docs/oltp-store-design.md O6 updated.

## Open

- A store full of holes writes a commit in more, smaller writes (F3). Closed 2026-12-07
  (docs/raw-device-design.md, P4): the cost was `swmr_io_bench`'s. Its `aged` mode bound
  the ring for the scan only, so a consistency point's writes went one at a time; with
  the ring bound the small writes are in flight together, and a store grown from 2 MiB
  commits as fast as one created at 1 GiB. No allocation policy is needed.
- Shrinking a file: not planned.

## Progress

- 2026-12-13: format 10 (`SWMRSuperblock::VERSION`), two retired slots (G4). The first slot reuses format 5's fields; the
  second (`retired_counters2_pos/blocks/cp`) takes 24 bytes of `magic_buffer_` (376 → 352).
  Files of format 9 are refused (no migration: recreate the store), as format 5's were. Test:
  `model.store.growth.retired_twice`: two bulk transactions with a consistency point between
  them, crash copies after each, both retired runs freed by the consistency points after.

- F1, 2026-12-07: format 5 (`retired_counters_pos/blocks/cp`, `magic_buffer_` 480 bytes),
  `file_size` documented as the store's size. check() reports a head map that does not cover
  `file_size`, and a `file_size` past the file's end; the retired run counts as allocated.
  `SWMRSuperblockInfo` and datascope's `superblocks` relation have the retired run's
  columns.
- F2, 2026-12-07: growth in the writer (`grow_store()`, G2-G4) at the three refill points;
  `SWMRParams::max_file_size(mb)`, not kept in the file (an open gives it again). The counters
  run moves on the first growth past what it holds; the retired run is freed at the prepare of
  the consistency point after next, or at once when it was carved in this same snapshot.
  Tests that fill a store to OUT_OF_SPACE bound it by its initial size (failed_mutation,
  pool_stress, the reactor's SWMRStores, oltp reclamation). New tests:
  - `model.store.growth.{cow,cowlite,oltp}`: from 2 MiB to tens of MiB in commits of random
    upserts, crash copies, check() and reopens;
  - `model.store.growth.bulk`: one transaction grows the store 2 MiB → 180 MiB, moving the
    counters run twice before a consistency point;
  - `model.store.growth.bound`: growth stops at `max_file_size`, OUT_OF_SPACE, rollback;
  - the crash gate "a store that grows" (CowLite, OLTP): a crash at every operation of a
    run that grows and moves the counters run. Cow is not in it: its random block IDs make
    the BlockMap's splits, and so the operations, differ between runs.

  Found on the way, not fixed: a `Set<Varchar>` with 2000-byte keys in 4 KiB blocks recurses
  in `ctr_update_path` until the stack overflows (with or without growth).
- F3, 2026-12-07: costs on the 970 Pro (`swmr_io_bench`, ext4, emulated FUA).
  - Durable commits (`commit <kind> ... 3000 100 yes`, the file created at `mb=`):

    | | from 4 GiB | from 2 MiB | file after |
    |---|---|---|---|
    | OLTP | 6.5-6.6 ms | 4.6 ms | 20 MiB |
    | CowLite | 6.9-7.1 ms | 5.0 ms | 20 MiB |
    | LMDB | 5.6-5.8 ms | | 9.4 MiB |

    The first lap of a large file (docs/oltp-store-design.md, O6) is gone: a small store's
    commits write to positions written before.
  - A store full of holes (`aged <kind> ... 2000000 1000 100 ring`: 2M entries appended, then
    1000 commits of 100 random upserts, a consistency point every 100): OLTP 2.0 ms from 2
    MiB against 1.55 ms from 4 GiB; CowLite 2.2 against 3.1. On tmpfs OLTP is 0.89 against
    0.88 ms: the CPU, the refills included, is the same. The disk's counters
    (`/proc/diskstats`, the 1000 commits): the same 766 MiB written in 75,000 writes from 2
    MiB, 14,500 from 4 GiB. The grown store's free space is holes, and a commit's blocks
    don't coalesce. Open above.
  - `copy_to`: the plain copy has the head's store size (162 MiB, was the device's 4 GiB),
    the compacted copy starts at 2 MiB and grows (68 MiB); O4 of docs/oltp-store-design.md.
  - `swmr_io_bench`: `aged` and `scan` take `mb=`; `commit` prints the file's size.
- 2026-12-08, adversarial round 1 (a full store in a RAM region of 8 MiB):
  - The growth's bound is `max_file_size()` and what the device can reach
    (`BlockDevice::max_size()`: a partition's capacity, a caller's region). A store of 4 MiB
    in a region of 8 MiB asked for 22 MiB (the step's minimum is 16 MiB) and never used the
    other 4.
  - A device out of space (`OUT_OF_SPACE` from `grow()`) is a store that can't grow:
    `grow_store()` returns false, and a reservation reports `OUT_OF_SPACE` with the
    snapshot usable. It failed the snapshot, also in the reservation before a mutation
    (docs/error-model.md: nothing has changed there).

