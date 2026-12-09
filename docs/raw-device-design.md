# Stores on raw partitions

Status: accepted 2026-12-07 (the user partitioned the drive: «Разметил, начинай P1»); P1-P4 done.

## The goal

The user, 2026-12-07: «хорошенько отладить, оптимизировать и оттестировать блочный уровень +
аллокатор, во всех режимах», so that the rest of the stack is built on it. Raw partitions
are one part of that work. All modes means:

- the devices: file (ext4), raw partition, RAM, the crash device;
- the drivers: synchronous, io_uring;
- the stores: SWMR Cow, CowLite, OLTP;
- the allocator: the allocation map, the pool, refills, growth, reclamation by counters and by
  the eviction queue, and now discards.

Every one of them gets its laws tested, its crash behaviour gated and its costs measured.

The user, 2026-12-07: correctness and speed together, for the three block stores (SWMR Cow,
CowLite, OLTP). On the test SSD, partitions without a file system that the stores use
directly, as a second engine beside files, with the same API. TRIM and the other commands
are then the store's to issue. Concurrency (one thread, fibers), not parallelism; the cache
stays simple and single-threaded (it is: docs/swmr-aio-design.md, S5 D0).

## Why

- A file system costs a durable commit more than the device does: ext4 converts unwritten
  extents and commits its journal on the `fdatasync` of a first write (docs/oltp-store-design.md,
  O6). File growth (docs/swmr-file-growth-design.md) made it rarer, not gone.
- On a partition a write goes to the device as it is: no extents, no journal, no page cache.
  The barrier is the device's flush, or FUA.
- What the file system did for us the store does itself: it tells the device which blocks
  hold nothing (TRIM), and it knows the partition's size.

## The device

The 970 Pro (954 GiB): logical and physical sector 512 B, volatile write cache
(`write back`), native FUA (`fua` = 1), discard granularity 512 B, up to 2 TiB per discard,
write zeroes up to 128 KiB. Kernel 6.8: io_uring has no discard operation (6.12 adds one).

## Decisions

### R1. One device class, two kinds of target

- `FileDevice::open()` takes a block device path as it takes a file (`S_ISBLK` after open).
  The stores' API is the same: `create_swmr_store("/dev/disk/by-partlabel/memoria-raw-1",
  ...)`. `describe()` says `partition:`.
- A partition's capacity is fixed (`BLKGETSIZE64`, `FileDevice::capacity()`). The device's
  `size()` is the store's extent: `create` gives it the initial size, `grow(n)` extends it
  within the capacity (past it, OUT_OF_SPACE), an open gives the whole partition and the
  store takes its own size from its header (G1 of file growth). So the store starts small,
  its first lap of positions is short and its data stay at the partition's start. (Fixed in
  P3: P1 gave a new store the whole partition, and its allocation map 64 GiB.)
- `create` does not truncate: it discards the store's initial range (R3), and the header
  slots are written as for a file.
- O_DIRECT always. `alignment()` is the device's logical block size rounded up to
  `DEVICE_ALIGNMENT` (4 KiB).
- Ownership: opening a partition takes `O_EXCL` (the kernel refuses a second exclusive open
  and a mounted partition). A partition with a file system signature at its start is
  refused by `create` unless the caller says `overwrite`; the check reads the first 64 KiB.

### R2. Barriers

- On a partition `fdatasync` is the device's flush, with no file system work. FUA
  (`RWF_DSYNC` on a block device) is a FUA write.
- Measured in P1 on a raw partition of the 970 Pro: a FUA write of 4 KiB costs 2.7 ms, a
  write and a flush 1.19 ms, an empty flush 0.5 ms. So FUA stays emulated by default, as on
  ext4 (O5 B1); `DeviceLimits::native_fua` stays the switch.
- A commit's shape (data, flush, header, flush) costs 1.6 ms with no data, 4.3 ms with 64
  KiB, 5.5 ms with 512 KiB: the flush that makes the data durable pays for the drive
  writing its cache to flash. Two barriers a commit are the floor without a log (O1 of the
  OLTP design).

### R3. TRIM

A discard tells the drive's FTL that a range holds nothing; it keeps fewer pages to move
when it erases, and a later write there is as fast as to a new drive. The laws:

- **D1. A position is discarded only when it is free in the head's allocation map, between
  write transactions, after a consistency point's header is durable.** Free in the head's
  map means: no live snapshot reaches it, and no header the store may open reaches it. A
  position the pool holds is set in the map but reached by nothing either, and is written
  before it is read: it is discarded too (most of a store's free space is in the pool after
  a refill takes a leaf's largest runs). The map frees a block that the last durable consistency point reaches only in the map of the
  next consistency point (the head's postponed deallocations), and the pool's extents are
  set in the map. So the store already reuses such a position at once, and a discard is no
  stronger than a reuse: both destroy what is there, and nothing that is still needed is
  there. (Revised 2026-12-07: the first draft held freed runs in a quarantine until the
  consistency point after next; the store's own reuse rule makes it unnecessary.)
- **D2. Discarded blocks are not read** before they are written: they are not reached (D1).
  The crash gate checks it: the crash device reads a discarded range as `DISCARDED_BYTE`, so
  a recovery that reads one fails.
- **D3. A discard is a hint.** A failed or skipped discard is not an error; the store's
  state does not depend on it. A crash loses pending discards, and that is fine.
- **D4. Discards complete before the next writer starts.** The queue does not order a
  discard against a later write to the same range (R2), and the next writer may allocate a
  discarded position at once.

What is discarded:

- At `create` on a partition: the whole partition (P1).
- A trim pass (`trim()`, the `fstrim` of a store): the runs of at least `min_run` free in the
  head's map, except those the last pass discarded (kept in memory; a position allocated
  since is not free now, so the record needs no other update; after an open the first pass
  discards every run). Explicitly, or automatically at the end of a consistency point's
  commit once `after` bytes were freed since the last pass.
- The policy (`SWMRParams::trim()`, `ISWMRStore::set_trim()`): `AUTO` (the default) trims a
  partition and not a file: in a file on ext4 a hole makes the next write there convert an
  extent again, the first-lap cost of docs/oltp-store-design.md O6. `ON`, `OFF`. `min_run`
  1 MiB and `after` 64 MiB by default: a scattered single block that will soon be written
  again gains nothing from a discard, and a pass costs about 0.4 ms per run.

The drive runs discards one at a time: 64 discards of 64 KiB or 1 MiB cost 0.8-0.9 ms
each from 1, 4 or 16 threads alike (P3). A pass's cost is its number of runs, so the
default policy keeps runs long and passes rare; `min_run` 4 KiB at every consistency point
(the tests' policy) costs 50-70 ms a commit.

How it is issued: `BLKDISCARD` is synchronous and blocks the thread for its duration. On
kernel 6.8 io_uring has no discard; `fallocate(FALLOC_FL_PUNCH_HOLE)` on a block device
writes zeros. Measured in P1:

| range | `BLKDISCARD` | `PUNCH_HOLE` |
|---|---|---|
| 64 KiB | 0.37 ms | 0.10 ms |
| 1 MiB | 0.37 ms | 0.95 ms |
| 16 MiB | 0.43 ms | 19 ms |
| 256 MiB | 1.4 ms | 334 ms |
| 64 GiB (the partition) | 52 ms | |

So a discard is `BLKDISCARD`, issued by a helper thread of the `RingDriver` that signals an
eventfd the ring reads: the completion arrives on the ring's thread like any other, and the
fiber waits on it as on an I/O. That is I/O offload, not parallelism of the store: the
helper touches the device only. Without a ring (`SyncDriver`), the ioctl runs on the
caller's thread.

**P5 (2026-12-07): discards on io_uring.** Kernel 6.12 added `BLOCK_URING_CMD_DISCARD`
(`IORING_OP_URING_CMD` on a block device: `addr` the position, `addr3` the length); the
host now runs 7.0. Measured on the 970 Pro (`memoria-raw-2`), 1 MiB discards:

| how | `submit` | 64 discards |
|---|---|---|
| `BLKDISCARD`, one after another | | 0.77-0.82 ms each |
| `URING_CMD`, all 64 in one submit | 0.07-0.1 ms | 0.45-0.66 ms each |
| `URING_CMD` with `IOSQE_ASYNC` | 0.1 ms | 0.77-0.85 ms each |
| `URING_CMD`, 16 in flight, one more per completion | **up to 10 ms each, 30 ms in all** | 0.69-0.88 ms each |

The inline path (`REQ_NOWAIT`) does not keep its promise when discards are already in the
device: a submit then blocks the ring's thread, the store's. Reads submitted while 64
discards run do not block (0.02 ms at most). So:

- A discard prepared while none of the driver's discards is in the kernel goes inline;
  the trim pass prepares all its runs before one submit, the fast case above.
- One prepared while others are in the kernel is held, and the held ones go inline
  together once those all complete: batches. The queue keeps at most 24 writes and
  discards in flight (depth 32 less the read reserve), so a pass of hundreds of runs
  arrives one by one as tags free up; `IOSQE_ASYNC` for those would run them serially.
  The probe, 600 discards of 4 KiB at 24 in flight: batches 0.45-0.47 ms each, `ASYNC`
  refills 0.71 ms, submits 0.05 ms at most either way.
- In a file: `IORING_OP_FALLOCATE` with `PUNCH_HOLE | KEEP_SIZE` (kernel 5.6; io-wq runs it).
- A kernel without the command fails it (`-EOPNOTSUPP`, `-EINVAL`): the driver then
  issues that discard and every later one by the helper thread above (`BLKDISCARD`); a
  device without discards fails that too, and the hint is lost as before (D3).

The store (`swmr_io_bench commit <kind> <partition> 1000 1000 yes trim=... ring heap`), ms
per durable commit (p99), the helper thread against the ring's batches:

| drive, kind | `trim=every`: helper | batches | `trim=auto`: helper | batches | `trim=off` |
|---|---|---|---|---|---|
| 970 Pro, CowLite | 464 | 144 | 8.78 (40) | 8.47 (25) | |
| 970 Pro, Cow | 501 | 159 | 13.5 (23) | 13.6 (25) | |
| Intel 750, CowLite | 107 (255) | 12.7 (45) | 5.10 (13.8) | 4.69 (8.8) | 5.42 (10.4) |
| Intel 750, Cow | 121 (274) | 19.2 (53) | 11.4 (21) | 11.0 (20) | 10.8 (20) |

A trim pass of every free run (`every`, the tests' policy) costs 3.2x less on the 970 Pro
and 6-8x less on the Intel 750; with the default policy the passes are rare and the
difference is within the noise, except CowLite's tail. (`IOSQE_ASYNC` refills instead of
batches gained 5% only: 440 and 476 ms on the 970 Pro.) The Intel 750 (power-loss
protection, write-through: flushes cost nothing) writes 700-800 MB/s in these runs, 4 MiB
of copied leaves per commit of 1000 random keys, two thirds of its channel.

A pass's CPU (`swmr_io_bench trim`: a store of 10^6 entries aged by 1000 commits of 1000
random keys, then explicit passes with `min_run` 4 KiB; a repeat discards nothing, so it
costs the CPU only: the head map's free runs, the pool's, the difference with the last
pass), 970 Pro:

| kind, store | first pass | repeat |
|---|---|---|
| CowLite, 1 GiB | 1.5 s, 46 MiB discarded | 0.77 ms |
| CowLite, 4 GiB | 4.4 s, 421 MiB | 3.2 ms |
| CowLite, 16 GiB | 4.4 s, 420 MiB | 3.3 ms |
| CowLite, 60 GiB | 4.4 s, 420 MiB | 3.3 ms |
| Cow, 16 GiB | 11.6 s, 2634 MiB | 7.8 ms |

The cost follows the free runs (the fragmentation), not the store's size: a store grows
from its initial size (R1), and a free region is one run however long. The default policy
passes once per 64 MiB freed (about every 16th commit of this workload): 0.2-0.5 ms a
commit on average, the pass on one commit. Not worth an incremental record of the runs
yet.

### R6. The cache forgets freed blocks

Found in P3. A block freed in the map (the postponed deallocations of the commit before,
the head's at a consistency point, the evicted blocks of the queue) or born in a writer and
removed by it is reached by nothing; the store reuses it at once (D1). Its cached bytes are
dead, and the cache dropped them only by LRU: dirty ones were written at the next
consistency point, and in a store larger than its data (commits write to new positions)
the dead copies filled the cache and pushed live blocks out. Now the snapshot hands the
extents to `forget_blocks()`, which drops every cached block that starts in them
(`BlockCache::discard()`: a pinned one stays readable to its holders, clean). It is no
stronger than the reuse the store already does.

Fixed 2026-12-07 (found by `cow_blockmap_test.cpp`, the first test of a rollback after
`prepare()`): the blocks `prepare()` frees (the postponed deallocations, the head's at a
consistency point, the evicted snapshots' and the queue's) were forgotten in `prepare()`. A
rollback after it keeps those snapshots and the head, and a forgotten dirty block had never
been written: the store read garbage (a crash in `check()`, all three kinds). Now
`prepare()` *holds* them (`BlockCache::hold()`: `flush()` leaves a held block dirty, so the
consistency point of `prepare()` does not write the dead copies), `commit()` forgets them,
and `rollback()` releases them dirty. Forgetting them in `commit()` instead, without the
hold, cost the bytes R6 had saved (CowLite's durable commits 2.50M sectors -> 3.16M).

### R4. Correctness

- The crash gate (`swmr_crash_test.cpp`) gets discards: `CrashDevice` logs a discard as an
  operation and, after it, returns `DISCARDED_BYTE` for the discarded range until it is
  written. The gate runs with a trim pass at every consistency point over every free run, so
  a read of a discarded block that a durable header reaches fails it (D1, D2).
- The model tests run with the same aggressive policy over RAM and files.
- The model tests run on a partition when `MEMORIA_TEST_PARTITION` names one, and skip
  otherwise. The same code runs over a regular file in `/dev/shm` with discards emulated by
  `FALLOC_FL_PUNCH_HOLE`, so the full suite exercises it without a partition.

### R5. Speed

For each of Cow, CowLite and OLTP, on a file (ext4) and on a partition, with
`swmr_io_bench` and instruction counts on the hot paths:

- durable commits (`commit ... yes`), and commits with a consistency point every N;
- the aged store (`aged`): commits into a store full of holes, where a grown store issues 5x
  more writes (file growth, F3);
- cold scans;
- the cost of discards: the latency of a consistency point with a trim pass and without.

LMDB on the ext4 partition alongside, as the reference.

## The partitions

The drive's ext4 file system holds nothing (28 KiB). Proposed: a new GPT layout,
the whole drive discarded first.

| Partition | Size | Use |
|---|---|---|
| 1, label `memoria-files` | 256 GiB | ext4, file stores and LMDB |
| 2..4, labels `memoria-raw-1..3` | 64 GiB each | raw stores: three, so that an aged store can stay while others run |
| unpartitioned | ~500 GiB | the drive's spare area: never written, it helps the FTL |

A udev rule gives the user the raw partitions (by GPT name), so that tests and benchmarks
run without root.

The second drive (2026-12-07), an Intel SSD 750 1.2 TB (`SSDPEDMW012T4`, power-loss
protection: the kernel sees its cache as write-through, so a flush or FUA costs nothing),
the same layout: `intel-files` (ext4, 256 GiB), `intel-raw-1..3` (64 GiB
each, the same udev rule), ~650 GiB unpartitioned.

### The stores on the Intel 750

`swmr_io_bench <mode> <kind> <path> ... ring heap`, release build, kernel 7.0, after P5
(discards on the ring) and W3 (docs/io-stack-design.md: eviction in plugs). `commit`:
commits of 1000 random keys, us per commit (p99); `every100`: 2000 commits, a consistency
point every 100th; `scan`: a cold scan of 10^6 entries, ns per leaf; `aged`: 10^6 entries,
then 1000 commits of 1000 keys (a consistency point every 100th), us per commit, and the
aged store's cold scan.

| | durable | every100 | scan | aged | aged scan |
|---|---|---|---|---|---|
| Cow, partition | 6,316 (10,945) | 11,752 (86,687) | 33,948 | 15,346 | 6,623 |
| CowLite, partition | 5,354 (10,396) | 9,877 (80,163) | 28,394 | 12,460 | 5,708 |
| OLTP, partition | 5,349 (9,762) | 3,241 (16,100) | 33,135 | 3,472 | 5,461 |
| Cow, ext4 | 5,770 (9,288) | 11,816 (98,827) | 6,704 | 15,533 | 7,317 |
| CowLite, ext4 | 4,546 (7,741) | 9,838 (100,504) | 6,208 | 12,349 | 6,159 |
| OLTP, ext4 | 4,648 (7,561) | 3,346 (6,642) | 6,964 | 3,755 | 6,141 |
| LMDB, ext4 | 9,350 (12,659) | 7,480 (10,422) | 11,405 | 8,487 | 20,780 |

- A durable commit costs about half the 970 Pro's (CowLite 5.4 against 8.5 ms on a
  partition): the drive's flush is free. The drive writes 700-800 MB/s in these runs, two
  thirds of its channel: the commits are bound by the device.
- Cow and CowLite with a consistency point every 100th cost more per commit than durable
  ones: 400 MiB of copied leaves between consistency points outgrow the 256 MiB cache, and
  the evicted blocks are read again (91,000-108,000 misses in 2000 commits, synchronous).
  W3 took the write-backs from single 4 KiB writes to plugs (before it: 29,030 and 14,150 us
  on the partition, aged 36,809 and 18,484). OLTP reuses its young blocks in the cache
  (O7) and does not grow its working set so.
- The `scan` column is noisy on this drive: 6,000-36,000 ns per leaf for the same store,
  partition or file alike, by how soon after the fill the scan runs. The drive acknowledges
  a write at once (power-loss protection) and programs the flash after; reads right after
  the fill (17 MiB written, closed, reopened) wait behind that: CowLite on the partition,
  without readahead, 97,930 ns per leaf at once, 36,182 after 10 s, 36,829 after 60 s
  (`settle=<ms>`); with readahead 33,676 at once, 6,627 after 60 s. An idle drive reads a
  random 4 KiB in 14-17 us (the 970 Pro: 19-26 us), and the 970 Pro scans at once in 2,500
  ns per leaf. The `aged scan` column comes after 1000 commits and is steady.
- OLTP and LMDB: OLTP's commits are 2x faster durable and every100, its aged scan 3.4x.

## Stages

- P0. The partitions (the user, with root).
- P1. `FileDevice` on a block device (R1), barriers and discards measured (R2, R3's
  mechanism); the crash device's discards (R4). Tests over `/dev/shm` files and, when given,
  a partition. Done 2026-12-07 (Progress).
- P2. TRIM in the stores (R3): the policy, `trim()`, the pass at consistency points; the
  crash gate and the model tests with aggressive trimming.
- P3. Speed (R5): the three stores on a file and on a partition; what P2 costs. Then the
  fragmented writes of a grown store (file growth, Open), now measurable without a file
  system in the way.

## Open

- An allocation policy for a partition: closed by P4, not needed (Progress).
- Cow's durable commits cost 1.5-2x CowLite's (7.4 against 4.8 ms on a partition): its
  block map's writes. Not of this design. Closed 2026-12-08 (docs/cow-block-ids.md, B7-B9):
  the cost was the CPU of the BlockMap's lookups and single-key updates, and sweeps that
  fell behind; Cow is now 1.1-1.2x CowLite (the Cow rows of the Intel table are after it;
  before: durable 10,963 and 9,952, every100 25,106 and 26,814, aged 29,520 and 29,850).
- Several stores on one partition: not planned; one store per partition.

## Progress

- P0, 2026-12-07: the user repartitioned the 970 Pro: `memoria-files` (ext4, 256 GiB),
  `memoria-raw-1..3` (64 GiB each, owned by the user through a udev rule),
  ~500 GiB unpartitioned.
- P1, 2026-12-07:
  - `BlockDevice::discard()` (L5: a hint; the default does nothing),
    `DeviceLimits::discard`. `RamDevice` fills the range with `DISCARDED_BYTE`, a file gets
    a hole, a partition `BLKDISCARD`.
  - `FileDevice` on a block device: `is_block_device_path()`, the partition's size
    (`BLKGETSIZE64`), O_DIRECT, O_EXCL for a writer (a mounted partition or a second
    writer: "busy"), `grow()` within it does nothing and past it is OUT_OF_SPACE; `create`
    refuses a file system's signature (ext2/3/4, XFS, Btrfs, LUKS, swap, NTFS, FAT32)
    unless `FileDeviceOptions::overwrite`, and discards the partition; `describe()` is
    `partition:<path>`.
  - `IoOp::DISCARD` in the queue (R5: ordered as a write, never merged, `length` instead of
    a buffer; `IoQueue::discard()`; stats `discards`, `bytes_discarded`); `RingDriver`'s
    helper thread and eventfd.
  - `CrashDevice::discard()`: one operation; the range reads `DISCARDED_BYTE`; a survivor
    has every discard done before the crash, in both modes. The crash gate's device
    forwards discards.
  - The SWMR file store (Cow, CowLite) and the OLTP store open and create a partition by
    its path: no "already exists" for a partition; the size is the device's.
  - Tests: "block device: discard", "crash device: discards in the survivors", "block
    device: a raw partition", "io queue: discards are ordered as writes and not merged
    (R5)", "ring driver: discards on the helper thread", "stores on a raw partition: Cow,
    CowLite, OLTP". The partition tests run when `MEMORIA_TEST_PARTITION` (a CMake cache
    variable, default `/dev/disk/by-partlabel/memoria-raw-1` when it exists) names one, one
    at a time across builds (a lock in `/dev/shm`), and skip otherwise.
- P2, 2026-12-07:
  - `SWMRTrimPolicy` (`mode` AUTO/ON/OFF, `min_run`, `after`) in `SWMRParams::trim()`;
    `ISWMRStore`/`IOLTPStore::set_trim()` and `trim(min_run)`. `trim()` with a writer active
    fails: "trim() runs between transactions".
  - The pass (`SWMRStoreBase::trim_pass`): the head's free runs (`free_runs()` over the
    allocation map's `scan`) and the pool's extents, merged; the runs of the last pass
    subtracted; the rest discarded in one plug of the cache's queue and waited for (D4).
    Automatically at the end of a consistency point's commit, before the writer unlocks,
    once the blocks freed in `prepare()` (`freed_blocks()`) reach `after`.
  - AUTO: `BlockSWMRStoreBase::trims_by_default()`, a partition. A RAM device discards
    when the policy is ON.
  - First pass without the pool found nothing to discard: after a refill most free space
    sits in the pool, so the pool's extents are part of the pass (D1).
  - Tests: "SWMR crash gate: trimming at every consistency point" (Cow, CowLite, OLTP;
    a mutant that discards one reached block fails it), `trim_test.cpp` (explicit passes,
    a second pass finds nothing, the refusal, a dropped container, reopen; the policy's
    passes; AUTO on a file and on a partition), the growth model tests with a pass at
    every consistency point.
- P3, 2026-12-07: costs on the 970 Pro (`swmr_io_bench`, `build/release`; partition
  `memoria-raw-2`, ext4 alongside; emulated FUA). The bench takes a partition as its path,
  `trim=<auto|on|off|every>`, `copy=<path>`, and prints commit latency percentiles.
  - Fixed on the way: a store created on a partition took the whole partition (the device's
    `size()` was the partition's, R1), and its allocation map was 64 GiB; the first trim
    pass discarded 63.5 GiB (62 ms). `FileDevice::capacity()` now.
  - Durable commits (`commit <kind> <path> 3000 100 yes mb=2`), us per commit:

    | | ext4 | partition, AUTO | partition, trim off | partition, trim every CP |
    |---|---|---|---|---|
    | Cow | 9829 | 8097 | 7417 | 191575 |
    | CowLite | 4925 | 4864 | 4839 | 52922 |
    | OLTP | 4581 | 4486 | 4501 | 52425 |
    | LMDB | 5588 | | | |

    The partition gains little over ext4 for a store that starts small (file growth took
    the file system's first-lap cost away, F3); the barriers are the floor (R2). AUTO's
    passes find no run of 1 MiB in a 20 MiB store: no cost, max latency 13 ms as with
    trim off.
  - The aged store (`aged <kind> <path> 2000000 1000 100 ring`), us per commit:

    | | ext4, from 2 MiB | partition, from 2 MiB | partition, from 4 GiB | after R6, from 2 MiB | after R6, from 4 GiB |
    |---|---|---|---|---|---|
    | CowLite | 2146 | 2040 | 3154 | 2056 | 2308 |
    | OLTP | 1908 | 1802 | 1641 | 1823 | 1106 |

    The fragmented writes of a grown store are the allocator's, not ext4's: the same
    45,000 device writes a run on both. A large store's commits write to long free runs.
    CowLite from 4 GiB was slower because of the cache (R6): 19,768 misses, 194,000 blocks
    flushed against 114,000; after R6 no misses and 91,000 blocks flushed, for both sizes.
    On tmpfs (the CPU) after R6: CowLite 1400/1488 us, OLTP 891/761 us (from 2 MiB / 4 GiB),
    was 1503/1531 and 938/865.
  - R6's instructions (callgrind, `commit <kind> /dev/shm/... 300 100 no mb=64`, run_commits
    inclusive): CowLite 499.6M before, 500.4M after (+0.15%; 17,214 discards of about 910
    instructions, nearly paid back by `create()`s that no longer evict dead entries); OLTP
    432.5M both.
  - Tests: "cache: freed blocks are forgotten" (Cow, CowLite, OLTP: the cache stays under 16
    MiB in a 256 MiB store over 300 commits; without R6 60-118 MiB), the partition test
    checks a new store's first pass discards less than its 16 MiB.
- P4, 2026-12-07: the allocation policy, decided against with numbers (the user: «давай P4
  и дальше работай автономно по своему плану»).
  - The aged store on the partition by initial size (`aged <kind> ... ring mb=<N>`, us per
    commit, device writes per run): OLTP 1841 (66k) from 2 MiB, 1185 (17k) from 512 MiB,
    1113 (6k) from 1 GiB; CowLite 2112 (49k) to 2336 (56k), no better with size.
  - Two allocation experiments changed nothing for CowLite: freed blocks to the map
    instead of the pool, and refills taking the map's top-level units first. The flush
    showed why: a consistency point wrote 7,800 live blocks of CowLite in 5,500 runs
    (the live copies among the forgotten dead ones, R6), 17,000 blocks of OLTP in 3 runs
    (its dead copies too). Positions were not the cause.
  - The cause: `aged` bound the io_uring for its scan only, so the commits' writes went one
    at a time (15 us each: 83 ms for a consistency point's 5,500 writes). Bound for the
    commits too, a consistency point's writes are in flight together: 25-29 ms. Then, us
    per commit: CowLite 1582 from 2 MiB, 1655 from 1 GiB; OLTP 1092 and 1123. A grown
    store costs what a large one does; no allocation policy, no change of the contract.
  - What the flush showed about OLTP (its dead copies written at every consistency point)
    is docs/oltp-store-design.md O7.

