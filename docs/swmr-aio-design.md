# SWMRStore on asynchronous block I/O, without mmap

Status: accepted, 2026-12-06 (the user chose: io_uring for the asynchronous device (A9); the
synchronous device, cache and store first, S1-S4, then io_uring and fibers, S5; the format's
one change without migration (A5, A11)). Roadmap item 3 (the user, 2026-11-30: "move SWMRStore to AIO and
remove mmap entirely"; OLTPStore is to follow the same way). The model is Logos's
block level (ADR 0040, its notes B2-B5, and ADR 0018: "SWMR is built directly on fibers,
without mmap"), carried into the C++ store.

## Why

Every block, superblock and counter block of SWMRStore is a pointer into a shared file
mapping (`MappedSWMRStoreBase::buffer_`). That gives reads for free and makes three things
impossible or vague:

- **Bounded memory and asynchronous I/O.** A block not in RAM has no representation; a page
  fault blocks the thread (and with it every fiber of a reactor).
- **Durability.** A commit point is `msync` of the whole data area (cost of the file, not of
  the change), then the header; there is no `fsync`, no check word in the header, and
  the kernel may write any dirty page at any time.
- **Growth.** The file's size is fixed at create (`SWMRParams.file_size`); a full file is
  `OUT_OF_SPACE`.

## The store today (what changes)

- Ids. CowLite: a physical id, `{position in 4K units, level}`; `resolve_block` is
  `buffer_.data() + id * 4096`, a new handle (`PageShared`) per resolve, validation once per
  snapshot. Cow: a random UID256 translated by a per-snapshot `BlockMap` container into a
  position, the handle cached in a per-snapshot `SimpleTwoQueueCache` (whose Am queue
  never evicts).
- Handles. `PageShared`: a non-atomic reference count (snapshots are single-threaded); the
  last release calls `releaseBlock` (Cow: back into the 2Q cache).
- Writes. `allocate_block` takes a position from the allocation pool and builds the block
  in the mapping; a CoW copy is a `memcpy` inside the mapping; the writer mutates its blocks
  in place.
- Commit. `prepare_active_snapshot` then `do_prepare`: msync of the data area, the snapshot's
  superblock copied into the header slot `cp_sequence % 2` (two 4K slots), msync of the
  header. A commit without a consistency point writes nothing.
- Readers in other threads read the shared mapping, including blocks of commits made
  without a consistency point (they live in the page cache only).
- Raw pointers outlive operations: the snapshot superblock is held and mutated through a
  pointer for the snapshot's life; the counter blocks and the header slots are
  read-modify-written in place (`SharedSBPtr::flush()` exists and is a no-op).
- The reactor has Linux AIO (`DMAFile`, `io_submit` with an eventfd) that nothing uses: its
  tests are not built (`BUILD_TESTS_REACTOR` is never set), `process_batch` has no user,
  the alignment is 512 by hard code, and `IOPoller::read_eventfd()` never drains the eventfd
  (`return true; // for now`), so after the first completion epoll stays readable.
- The OLTP store (`BlockIOOLTPStore`) is a skeleton over `io::BlockIOProvider` that nothing
  implements; it has no cache.

## Decisions

### A1. Three layers: store, cache, device

As ADR 0040's layers 3-5. The **store** keeps everything it has now (ids, the
transactional allocator, the history, the counters, publication by the two header slots).
The **cache** holds resident copies of blocks. The **device** moves bytes and orders them.
The store reaches blocks only through the cache; nothing holds an address into the file.

### A2. The device: four operations and their laws

```
read(pos, span)        // pos, size: multiples of the device's alignment (4096)
write(pos, span)
barrier()              // the writes before it are durable when it returns
grow(new_size)         // the device's size; reads past it are errors
```

Laws: a read returns the last write to those bytes; after `barrier()` returns, a write
before it survives a crash; a write not followed by a completed barrier may survive
whole, torn at any 512-byte sector, or not at all (the crash tests' model, as Logos's
`kill` and `lose` modes). Implementations:

- `RamDevice`: a buffer (today's `lite_raw` store becomes a store over it; `barrier` does
  nothing).
- `FileDevice`: a file with `pread`/`pwrite`/`fdatasync`/`fallocate`, `O_DIRECT` when the file
  system takes it (not on tmpfs: then buffered, and the cache is the only cache that
  matters). Synchronous: it runs on the calling thread.
- `UringFileDevice` (A9): the same through io_uring on a reactor, the calling fiber
  suspended until completion.

### A3. The cache: one per store, shared by the writer and the readers

- An entry: a block's position, an aligned buffer of the block's size, an atomic pin
  count, a state (loading, clean, dirty), a reference bit for replacement.
- Keyed by position (the physical id), a concurrent hash table: readers in other threads
  look up and pin without the writer's lock. Loading a missing block: one loader, the
  others wait on the entry (a latch: a futex in A2's synchronous mode, a fiber wait in A9's).
- Bounded in bytes (`SWMRParams::cache_size`); replacement by CLOCK over unpinned entries;
  a pinned entry is never evicted. The bound may be exceeded while everything is pinned.
- A `PageShared` handle pins its entry while it lives (its own count stays non-atomic: a
  handle belongs to one snapshot, one thread); the last release unpins. So the handle
  keeps its meaning (ADR 0025's leaf pin is this pin), and the store's other uses of a
  block pointer (superblock, counter blocks) become handles too.
- Validation (docs/error-model.md) moves to the load: a block is validated when it enters
  the cache from the device, once per load, for every profile.

Cost: a hit is a hash lookup and an atomic increment, where CowLite's mmap resolve is an
addition. The per-snapshot handle reuse of Cow's 2Q cache is kept as a per-snapshot map
position → handle in front of the shared cache (no shared lookup on a repeated read), and
the read path is measured (`block_read_bench`, callgrind) before and after; the 2Q cache
itself goes (its Am defect with it).

### A4. Dirty blocks and write-back

A block allocated since the last consistency point is dirty in the cache. Its extent was
free at the last consistency point, so writing it there is crash-safe at any time (ADR 0040
B4). Eviction of a dirty unpinned block writes it to its extent first; the writer modifies a
block only through a handle, so a pinned block is never written half-updated. A commit
without a consistency point writes nothing (as now): its blocks stay in the cache, dirty, or
on the device after write-back, and readers in other threads find them there.

### A5. The consistency point

1. The store's dirty blocks (the cache keeps them on a list) are written, in position
   order, batched.
2. `barrier()`.
3. The header slot `cp_sequence % 2` is written: the snapshot's superblock with a check word
   (a 64-bit hash of the slot, new field; `Superblock::VERSION` 2).
4. `barrier()`.

Open takes the valid slot (magic, version, profile hash, check word) with the higher
sequence; a torn slot fails its check word and the other one stands. The counter blocks are
written at a FULL consistency point and at clean close, as now, through the same steps. A
consistency point costs the change, not the file.

The counter blocks have two areas back to back, one per header slot (format 3, found by the
crash gate, A10): a consistency point stores them into the area of the slot its header goes
to, and a CLEAN header vouches for its own slot's area. With one area a FULL consistency
point (or close()) rewrote the counters that the other slot's CLEAN header vouched for; a
crash before its own header landed opened that header as clean, over the new counters.
The areas double the counters' space (about 0.6% of the store to 1.2%); a counter block is
now 64 KiB (an allocation unit of level 4, it was a top-level unit of 1 MiB), so that both
areas fit a store of 2 MiB, and the counters take one unit of the least level that holds
them.

### A6. Superblocks and counter blocks are cache blocks

The snapshot superblock, the header slots and the counter blocks are read and written
through cache handles (`SharedSBPtr` holds a pinned entry; its `flush()` marks it for the
next write). The snapshot's own superblock stays pinned for the snapshot's life, as its
pointer is held now. `SWMRSnapshotDescriptor` copies the fields it reads instead of keeping
a `Superblock*`.

### A7. Both profiles over the cache

CowLite resolves a physical id to a cache entry directly. Cow translates through its
BlockMap (whose own blocks have physical ids) and then resolves the position. ADR 0040 D3
chose physical ids for Logos; Memoria keeps Cow because it is `create_swmr_store`'s default
and costs nothing in the cache: the translation stays above it.

### A8. Growth

The device grows by `fallocate` in steps (default: 1/8 of the size, at least 64 MiB); the
allocation map and the pool's bound follow (as the OLTP skeleton's `enlarge_file`).
`SWMRParams.file_size` becomes the initial size. `buffer_size()`'s uses (validation bounds,
the inspection cursors, `pool.load`) read the device's size.

### A9. Asynchronous I/O: io_uring on the reactor

The second device: io_uring (liburing; the kernel here is 6.8), one ring per reactor, its
completions reaped by the reactor's poller (an eventfd registered with the ring, in the
epoll set). A read suspends the calling fiber; a consistency point submits its writes as
one batch and its barriers as `IORING_OP_FSYNC` with `IOSQE_IO_DRAIN` (or linked).

Why io_uring and not the reactor's Linux AIO: Linux AIO is asynchronous only with
`O_DIRECT` (buffered reads block in `io_submit`), its fsync is not dependable, and nothing
uses or tests it now; io_uring has buffered and direct reads, fsync, fallocate, and Logos's
std already does its file I/O through it. The Linux AIO code stays until a later cleanup
(its eventfd defect gets a fix and a test when the poller is touched).

A store opened on `UringFileDevice` must be used from fibers of reactors; the writer's
snapshot stays on the reactor where it began (fibers do not migrate, docs/fibers-design.md).
The locks a writer holds across a suspension (`writer_mutex_`, `history_mutex_`) become
fiber-aware there. A store opened on `FileDevice` needs no reactor, as now (the tests,
datascope, kb examples, benchmarks).

### A10. Inspection and crash tests

A read-only open (datascope's `inspect`) reads through `pread`: it sees what is on the
device, the last consistency point and whatever was written back since, not the
writer's page cache. The model tests' crash simulation (copying a live writer's file)
keeps working and becomes truer. A new crash gate follows Logos's
`logos_09_store_file_device_crash`: a device that stops at its K-th write or barrier, in
`kill` and `lose` modes, for every K of a consistency point; a fresh open must find the
consistency point the device log predicts.

As built (tests/unit/swmr_crash_test.cpp, `[crash]`): `create_device_swmr_store` /
`open_device_swmr_store` (store/swmr/device_swmr_store.hpp) put a store of either profile
over any device; the raw store is the same class (`DeviceSWMRStore`) over a `RamDevice`. A
workload of five commits (YES, FULL, NO, FULL, NO) and close() runs once logging every
device operation and, for each header slot write, the content it vouches for; then once per
operation K, crashing there, kill and lose. The survivor must open at the content of the
last header write that survived whole (a header write torn in kill may also stand: the
superblock lies in the slot's first half, so the half that lands is the whole of it), pass
`check()` (counters rebuilt from the snapshots against the loaded ones), take a FULL commit
and close, and reopen clean with it. Both profiles; 60 (Cow) and 54 (CowLite) operations a
run. With one counter area the gate fails at 4 K's per profile, kill and lose. At cache bound 0
(`MEMORIA_SWMR_CACHE_BOUND=0`: write-backs between the consistency points) it is green too,
in 11 minutes, so it runs there by hand.

### A11. What is removed

`MappedSWMRStoreBase`, `MappedSWMRStore` and its Boost.Interprocess mapping, the
`swmr_mapped` and `swmr_lite_mapped` mapped implementations (their profiles stay, over the
cache), `SimpleTwoQueueCache` in the stores, the `ptr_cast`s into the file. The on-disk
format changes once (A5's check word): files of version 1 are refused with a message
naming the version (no migration: nothing keeps SWMR files yet).

## Stages

| stage | content | acceptance |
|---|---|---|
| S1 | the device contract, `RamDevice`, `FileDevice` (sync, `O_DIRECT` when possible), their law suite | the laws on both devices; a crash-logging device for S4 |
| S2 | the cache: pins, loading latch, CLOCK, dirty list, write-back | a unit and a multi-threaded stress test (readers pinning while a writer allocates and a tiny bound evicts) |
| S3 | the store over cache and device, both profiles, A5's consistency point, A6, A8; mmap removed | every SWMR test (unit, model, reactor suite, pool stress) green unchanged, and again with the cache bound at one block (the zero-bound oracle of Logos B4) |
| I1-I2 | the block I/O stack under the cache: requests, plug and merge, classes, deadlines, tags (docs/io-stack-design.md, added 2026-12-06) | that document's acceptance |
| S4 | the crash gate (A10), inspection by `pread`, datascope; over the stack's consistency point | every K of a consistency point recovers as predicted; datascope's SWMR tests green |
| S5 | `UringFileDevice` on the reactor, fiber waits, fiber-aware writer locks | the S3 suite on reactor fibers with the async device; read path and commit costs measured |
| I3 | write-back controller, readahead (docs/io-stack-design.md) | that document's acceptance |
| S6 | costs | `block_read_bench` and the model test's commit path, instructions before and after, in the document |

## S5: the design (2026-12-06)

Under A9, with the user's hybrid (O4): the ring is the reactor's, its completions reach the
reactor through epoll.

- D0. The concurrency model (the user, 2026-12-06): how a reactor spreads work over its
  threads, and the SWMR store's locking for it, are a separate design, of the whole
  reactor; the reactor's model is not "threads". For S5 a store is used from one thread,
  concurrently only by that thread's fibers. Nothing here promises more.
- D1. No locks. One thread uses a store, its cache and its queue, concurrently by its
  fibers (D0), which switch only where they block. So the cache and the queue have no
  mutexes and no atomics: one map and one CLOCK ring instead of 64 locked shards, plain
  pin counts and states. Fibers of one thread must still not block the thread on each
  other's work: a fiber that finds a block loading or being written back waits on the
  block (`fibers::wait_list`, in the entry), the fiber that started it wakes it; a fiber
  waiting for its I/O request suspends (`IoRequest::q_waiter_`), the completion resumes
  it. The thread's main context waits as a fiber does (it is one of the scheduler's
  contexts). Stores link FibersLib (it depends on Core only).
- D2. The store's `writer_mutex_` and `history_mutex_` become `fibers::recursive_mutex`
  (owned by a context; a `std::recursive_mutex` let two fibers of one thread in as one
  owner: two writers at once). The tests that ran readers and writers in threads (the
  model tests, the cache's stress test) run them in fibers of one thread; the cache's
  over `FiberDeviceDriver` (tests/unit), a driver that completes transfers later, out of
  order, on a fiber of the thread (`IoTransfer::complete_async`), so the fibers wait on
  loads and write-backs in flight.
- D3. `IoRing` (core/io/io_ring.hpp, liburing): one per reactor thread, `IoRing::current()`
  for the thread, an eventfd registered with the ring; operations carry a completion
  object. The reactor creates it when its loop starts, adds the eventfd to its epoll set
  and reaps the ring when the eventfd is readable (the AIO eventfd's defect, read never,
  is fixed in the same place).
- D4. `RingDriver` (store/device/ring_driver.hpp), the store's driver over a `FileDevice`:
  `start()` puts a transfer on the current thread's ring (`readv`, `writev` with
  `RWF_DSYNC` for FUA, `fsync(DATASYNC)` for FLUSH) and returns; with no ring it runs the
  transfer synchronously (as `SyncDriver`). A completion finishes the transfer on the
  ring's thread (the store's, D0) and dispatches what the queue holds. The thread's main
  context, not a fiber, waits by reaping the ring. `FileSWMRStore` takes `RingDriver` by
  default: synchronous where there is no ring, as now.
- D5. Tests: the fiber primitives (`recursive_mutex`, `wait_list`); the cache's fibers over
  `FiberDeviceDriver`; the queue's model over `RingDriver` on a ring reaped by a test
  thread; the reactor suite's SWMR tests
  (fibers of reactors) on the ring; costs of a miss and of a consistency point, device
  direct and through the ring.


### S5 as built (2026-12-06)

- `io::IoRing` (core/io/io_ring.hpp, Core links liburing): `readv`, `writev` with rw flags,
  `fdatasync`, each with an optional link to the next; `submit()`; `reap(wait)` calls each
  operation's `RingOp::complete(result)` once; an eventfd registered with the ring.
  `IoRing::Binding` makes it the thread's (`IoRing::current()`).
- The reactor: `IOPoller` makes a ring (none if the kernel refuses: file I/O is then
  synchronous), puts its eventfd in the epoll set and reaps in `dispatch()`; the event loop
  binds the ring to its thread. The AIO eventfd's counter is read now (it was never read,
  so after the first AIO completion every `epoll_wait` returned at once); completions the
  buffer has no room for are counted back into the eventfd.
- `RingDriver` (store/device/ring_driver.hpp): a transfer is one ring operation, a PREFLUSH
  write a linked `fdatasync` + `writev`; FUA is `RWF_DSYNC` when the device's FUA is
  native, a linked `writev` + `fdatasync` otherwise (the default since
  docs/oltp-store-design.md, O5 B1). The queue's dispatch submits
  what it started at once (`IoDriver::flush_starts()`). A short transfer is done again
  synchronously (the error it ends with, e.g. the file's end, is the transfer's). On the
  thread's main context a waiter reaps; a fiber suspends and the event loop reaps. The block
  SWMR stores over a `FileDevice` use it; on a thread with no ring it is `SyncDriver`.
- Tests: tests/unit/ring_driver_test.cpp (the ring, linked failures, the eventfd; the queue
  over the driver with and without a ring; fibers on a cache while an event loop reaps),
  on tmpfs and on the NVMe with `O_DIRECT`. The reactor suite's SWMR tests (tests-rr.stores)
  run on the reactors' rings: 2.3 M `io_uring_enter` calls, no `preadv`/`pwritev2`.
- Costs (`io_queue_bench`, build/release, callgrind on `run_file_probe`, user space only,
  the difference of 40,000 and 20,000 blocks): a 4 KiB cache miss on a file on tmpfs is
  7,248 instructions through `SyncDriver`-like synchronous I/O and 7,655 through the ring
  (+407: the operation, its submit and the reap). The kernel's side, and wall time on the
  NVMe, are S6's.

## S6: costs (2026-12-06)

"Before" is the mmap store, c02822c2e^ (the commit before S3), built in a copy with the same
compiler and flags (build/release: `-O3`, `NDEBUG`), running the same benchmark source;
"after" is this commit. Instructions are callgrind's, user space only; times are the
NVMe's (Samsung 970 Pro, ext4, `O_DIRECT`; the mmap store's page cache dropped with
`posix_fadvise(DONTNEED)` before a cold scan). New: benchmarks/swmr_io_bench.cpp (commits,
cold scans; `ring` runs on the thread's io_uring, `MEMORIA_SWMR_READAHEAD=0` turns readahead
off) and `ISWMRStore::cache_stats()`.

### Reads, warm (`block_read_bench 200000 1`, a read-only snapshot)

| probe | mmap | cache | |
|---|---|---|---|
| point lookup, SWMR (per lookup) | 2,549 | 2,934 | +15% |
| point lookup, memory store | 2,522 | 2,525 | |
| leaf step, SWMR (per leaf, 866 leaves) | 1,048 | 1,270 | +21% |
| leaf step, memory store (411 leaves) | 1,044 | 1,065 | |

A3 said it: a hit is a hash lookup and a pin per tree level where mmap added an offset. The
leaf step's 222 include the readahead hook's 19 (docs/io-stack-design.md, I3 step 2).

### Commits (`swmr_io_bench commit`, 100 commits of 100 random upserts, per commit)

| profile, consistency point | mmap | cache, as S5/I3 left it | cache, after S6 |
|---|---|---|---|
| Cow, none | 2,054,843 | 3,558,315 | 2,359,052 (+15%) |
| Cow, every commit | 2,010,061 | 3,764,737 | 2,501,319 (+24%) |
| CowLite, none | 1,221,068 | 1,748,438 | 1,200,373 (−2%) |
| CowLite, every commit | 1,190,899 | 1,881,605 | 1,307,274 (+10%) |

The profile of the middle column, and what S6 changed:

- `snapshot_id()` read the superblock: a cache lookup, a pin and a heap handle per call,
  160,603 calls in 100 commits (12.6% of Cow's). It returns the descriptor's copy now.
- A copied block (`allocate_block_from`, a COW clone) was zeroed by `create()` before the copy
  overwrote it: 5,028 memsets of 4 KiB. `create(pos, size, zero = false)` for copies.
- `mark_dirty()` (339,133 calls: a mutable block is marked at every resolve) entered the
  write-back controller even when it was off; it tests the threshold first now.
- The controller is off by default (the next table).

### On the NVMe

| | mmap | sync | sync + readahead | ring | ring + readahead |
|---|---|---|---|---|---|
| cold scan, Cow, ns per leaf (2,000,000 entries, 8,659 leaves) | 4,617 | 22,174 | 13,196 | 23,705 | 10,304 |
| cold scan, CowLite (8,475 leaves) | 1,830 | 19,150 | 9,298 | 19,586 | 6,710 |

| commits (300 of 100 upserts), us per commit | mmap | cache |
|---|---|---|
| Cow, a consistency point every commit | 7,744 | 8,780 |
| CowLite, every commit | 6,383 | 7,672 |
| Cow, a consistency point every 50th | 1,277 | 1,337 |
| CowLite, every 50th | 708 | 719 |

- A consistency point is the device's durability: one `fdatasync` (median 3.8 ms on this
  drive, which has no power-loss protection) and one `RWF_DSYNC` write (2.1 ms), A5's two
  barriers; the ring changes nothing there (8,277 vs 8,420 us for Cow).
- The write-back controller at a tenth and a quarter of the bound made Cow's commits with a
  consistency point every 50th 1.75 times slower (3,090 vs 1,770 us for 1,000 commits): as
  many blocks written, but scattered and, on a synchronous driver, waited for by the writer.
  Off by default.
- A cold scan: the cache reads a block per miss, the mmap store has the kernel's readahead
  (large reads, several in flight). Readahead of a walk (I3 R2) takes the cache from 4.4
  times to 2.2 times the mmap store's time for Cow, and from 10.5 to 3.7 times for CowLite,
  on the ring; on the synchronous driver its batches still help (adjacent leaves are one
  read). What remains: the walk stalls at every parent (its branch node and first window
  are read when the walk gets there), and one window is in flight at a time. A readahead
  that crosses parents and keeps several windows in flight is the next step (O5).

## Open

- O1. The swmr-writer-lambda change (`write(branch, fn)`, the writer mutex scoped to a call)
  fits S5, where the writer's locks become fiber-aware; agreed on 2026-11-30 to be done later.
- O2. Persisted cold counters (Logos B5) would spare the traversal at an unclean open; not
  in this plan.
- O3. OLTPStore on the same cache and devices (roadmap item 4) after S5.
- O4. The whole reactor on io_uring (its poller by multishot `IORING_OP_POLL_ADD`, then the
  network's own operations), epoll and Linux AIO removed: discussed 2026-12-06, the user
  chose A9's hybrid for S5 and the full migration later. So S5 makes the ring the
  reactor's (a member of its poller, not the device's), for the migration to extend it.
  Open then: whether an epoll fallback stays for hosts with io_uring disabled
  (`kernel.io_uring_disabled`, container seccomp profiles).
- O5. Done 2026-12-06 (docs/io-stack-design.md, I3 step 3): readahead crosses parents and
  keeps three windows in flight. A cold scan on the ring, ns per leaf (the mmap store's:
  Cow 4,617, CowLite 1,830):

  | | glibc heap, sync | glibc, ring | CPU heap, sync | CPU heap, ring | CPU heap, ring, no readahead |
  |---|---|---|---|---|---|
  | Cow | 9,786 | 7,297 | 5,771 | 3,718 | 19,655 |
  | CowLite | 6,639 | 4,846 | 3,448 | 1,678 | 17,434 |

  On glibc's heap the cache's buffers cost two page faults per block (3.5 us of system time
  per leaf); a reactor's thread allocates from its CPU heap, where there are none. There the
  cache store scans faster than the mmap store. Growing windows (the kernel's ramp-up) were
  not needed: fixed 16 x 4 is within 2% of the best tried. Commits on the CPU heap, a
  consistency point every 50th (300 of 100 upserts): Cow 1,083 us, CowLite 622 (1,337 and
  719 on glibc's).
- O6. Once, a store create that failed (the EINTR of `FileDevice::grow()`, fixed) was
  followed in the same process by "already locked" for another file (tmpfs reuses inode
  numbers; a lock left by the failed create?). Not reproduced.

## Progress

- S1-S2, 2026-12-06: `stores/include/memoria/store/device/` (block_device.hpp,
  block_cache.hpp), tests `[device]`, `[cache]`.
- O5, 2026-12-06: readahead across parents, three windows in flight; the cold scan's cost
  was glibc's page faults (on a CPU heap: none); `SWMRCacheStats` has the queue's reads.
- S6, 2026-12-06: the costs (below "S5: the design"); the commit path's three fixes; the
  write-back controller off by default; readahead batched, a window ahead, at the branch
  level too.
- S5 step 2, 2026-12-06: the thread's io_uring, the reactor's epoll reaps it, `RingDriver`
  for the file stores, the AIO eventfd fixed (D3-D5).
- S5 step 1, 2026-12-06: no locks (D0-D2): the cache and the queue single-threaded, the
  store's locks fiber mutexes, the threaded tests in fibers.
- S4, 2026-12-06: the crash gate (A10, tests/unit/swmr_crash_test.cpp); it found the
  counters' one area (A5, format 3: an area per header slot, 64 KiB counter blocks) and a
  CrashDevice defect (writes after the crash were logged as surviving). Inspection reads
  through the device (`pread`) since S3; datascope's SWMR tests are green.
- S3, 2026-12-06: `BlockSWMRStoreBase` (swmr/common/block_swmr_store_base.hpp);
  `FileSWMRStore` over `FileDevice`, the raw store over `RamDevice`; the snapshots
  (swmr/block/) pin cache blocks for their handles' life; Cow's 2Q block cache is a map of
  placements in front of the BlockMap; header slots of format 2 with a check word. The
  zero-bound oracle (`MEMORIA_SWMR_CACHE_BOUND=0`) found one defect: a block of the
  writable snapshot evicted dirty and reloaded came back CLEAN and was changed in place, so
  its next eviction dropped the change; such a block (and the snapshot's own superblock) is
  marked dirty when loaded. A temporary quarantine (dropped entries mprotected) found no
  view held past its pin. Every test green at the default bound; at bound 0 the unit, model
  and pool tests are green, and the reactor suite's `testSWMRLite` and `testSWMRFull` take
  hours (every block is one 4 KiB `pwrite`; merging is I1): they were still running,
  without a failure, at the commit.
