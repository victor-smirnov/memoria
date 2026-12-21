# The block I/O stack

Status: accepted for I1 and I2 (implemented 2026-12-06), I3 implemented (2026-12-06, below Q7). The user, the same day: once Memoria keeps its own block
cache and writes past the kernel's page cache (O_DIRECT, then io_uring), it needs the
layer the kernel has between the page cache and a driver: requests, queues, merging,
scheduling. Part of docs/swmr-aio-design.md (its stages I1-I3); OLTPStore uses it too.

## Why

After S3 the store's cache calls `BlockDevice::write()` once per block, synchronously:
one test run of 188 consistency points made 32,679 `pwrite` calls of 4 KiB and 188
`fdatasync`s. There is no merging of adjacent blocks, no difference between a reader
waiting for a block and a background write-back, no bound on what is in flight, and the
writer blocks on every eviction of a dirty block. With an asynchronous driver (io_uring,
docs/swmr-aio-design.md A9) all of this has to be decided somewhere; the kernel's block
layer (blk-mq) is the model, cut to what a single-writer store needs.

The stores API has `io::BlockIOProvider` (a graph of READ/WRITE/MOVE commands in sequential
and parallel groups). Nothing implements it; the OLTP skeleton names it. The stack below
replaces it: ordering is expressed by completions and flushes, as in the kernel, not by a
command graph.

## Layers

```
BlockCache            residency, pins, dirty state        (page cache)
  └─ IoQueue          requests, plug, merge, scheduler,   (blk-mq: ctx, elevator,
       │              tags, completion                       hctx, tags)
       └─ IoDriver    bytes in and out, its limits        (a driver)
            sync: pread/pwritev/fdatasync on the calling thread
            uring: io_uring on a reactor (S5)
            ram, crash (tests)
```

`BlockDevice` (S1) becomes the synchronous driver's interface plus its queue limits; its
laws stay the driver's laws.

## Decisions (proposed)

### Q1. The request

```
IoRequest {
    op:        Read | Write | Flush
    pos, size: device bytes, aligned to the driver's alignment
    segments:  buffers (cache blocks, pinned while the request lives), in position order
    flags:     PREFLUSH (writes completed before this request's submission are durable
               before it runs), FUA (durable when it completes)
    class:     SyncRead | Checkpoint | Writeback | Readahead
    done:      completion(status), run in the submitter's context
}
```

Laws (an oracle and a law suite, as the device's):

- R1 a request completes exactly once, with its status;
- R2 between requests in flight there is no order: a read submitted after a write to the
  same bytes is the cache's to prevent (a block being written stays resident, WRITING);
- R3 a write completed before a Flush (or a PREFLUSH request) is submitted is durable when
  that request completes; a FUA write is durable when it completes;
- R4 a merged request completes each of its parts with the merged status; a split one
  completes when its last piece does.

### Q2. Plugging and merging

An operation that submits many requests (a consistency point, a batch of evictions, a
readahead window) holds a plug: requests collect in it unsorted, and at unplug they are
sorted by position and merged when adjacent, of one op and class, within the driver's
limits (`max_bytes`, `max_segments`). A merged write is one `pwritev` (sync) or one SQE
with an iovec (io_uring). Requests queued but not dispatched merge too (back and front),
as the kernel's elevator merge.

### Q3. Scheduling: classes and deadlines

One queue per device and submitting context (a reactor, or the threads of a synchronous
store), mq-deadline's policy:

- SyncRead first: someone waits for it (a cache miss);
- Checkpoint next: the writer waits for the whole batch;
- Writeback after them, with a starvation bound (a write-back older than its deadline goes
  first) so that evictions keep making progress;
- Readahead last, and dropped when the queue is deep: it is a hint.

Within a class, by position from the last dispatched one (one sweep), merged.

### Q4. Tags: the depth in flight

The driver declares its depth (io_uring's ring entries, the device's queue). A request
dispatches only with a free tag; without one the submitter waits (a fiber wait on a
reactor, a condition variable in a synchronous store). Reads keep a reserve of tags so that
a burst of write-backs never starves a waiting reader (the kernel's reserved tags).

### Q5. A consistency point over the stack

1. the dirty blocks of the cache, Checkpoint class, under one plug: merged runs;
2. wait for their completion;
3. the header slot: one Write, PREFLUSH | FUA.

A driver with FUA (io_uring: `RWF_DSYNC`; a file opened `O_DSYNC` per request) makes step
3 one request; without it the queue emulates it: Flush, Write, Flush. The two barriers of
docs/swmr-aio-design.md A5 are R3 instances; the crash gate (S4) checks this path.

### Q6. Completions

A completion runs where its transfer completes: on the dispatching thread for the synchronous
driver (I2: the submitter or another dispatcher); for
io_uring, reaped by the reactor's poller and run on the submitting reactor (fibers do not
migrate). Completing a cache read sets the entry CLEAN and wakes its waiters; completing a
write-back drops or keeps the entry (block_cache.hpp's rules), now asynchronously.

### Q7. Write-back and readahead (I3)

- A write-back controller per cache, as the kernel's dirty thresholds: past
  `dirty_background` bytes it writes the oldest dirty unpinned blocks (Writeback class) in
  the background; past `dirty` the writer itself waits. A consistency point then finds most
  of its blocks written. Every write-back goes to the block's own extent (A4).
- Readahead: a cursor that walks leaves in order asks for the next ones (their ids are in
  the parent branch node it holds); the cache creates LOADING entries and submits
  Readahead reads. A miss on a LOADING entry raises its request to SyncRead.

#### I3: the design (2026-12-06)

Under the concurrency model of docs/swmr-aio-design.md S5 (one thread per store, its fibers;
the queue and the cache have no locks). Two steps.

- W1. The cache's own costs. A load does not zero the buffer it reads into (an
  `AlignedBuffer` made uninitialized; `create()` still zeroes: its contract). The blocks
  not yet written (DIRTY, WRITING) are on an intrusive list in the order they became dirty,
  with their byte count: `flush()` takes them from the list, not from a walk of every
  resident block; `dirty_count()`/`dirty_bytes()` are O(1).
- W2. The write-back controller, per cache, as the kernel's dirty thresholds:
  `dirty_background` and `dirty_limit`, in bytes (0 turns the controller off; off by
  default since S6, see "I3 step 1 as built"). After a call that made a block dirty (`create()`,
  `mark_dirty()`), past `dirty_background` the cache starts writing the oldest dirty
  unpinned blocks, WRITEBACK class, without waiting: their requests complete later (on a
  ring, from the event loop) and make the blocks CLEAN, unless changed meanwhile. Past
  `dirty_limit` the caller waits for those writes (the writer is throttled, not the
  readers). Every write goes to the block's own extent, as an eviction's (A4: crash-safe).
  A consistency point then finds most of its blocks written; `flush()` waits for the
  background writes in flight and writes the rest.
  The controller's writes are at most `WRITE_BACK_BATCH` blocks per start, plugged.
- W3 (2026-12-07). Eviction down to a low mark. `shrink()` evicted until the cache was at
  its bound again: a cache at its bound evicted one block per block created, and a dirty
  victim was a 4 KiB write waited for alone (`write_back()` of one), never the plug of
  `WRITE_BACK_BATCH`. A store whose dirty blocks outgrow the cache between consistency
  points (1,000 commits of 1,000 random keys, a consistency point every 100th: 400 MiB
  dirty against 256 MiB) wrote ~195,000 blocks so. Now a shrink of a cache past its bound
  goes down to `bound - min(bound / 32, WRITE_BACK_BATCH blocks)` (one within the bound
  evicts nothing, as before): the victims of one shrink are written in one plug, and the
  next shrink comes after that many bytes. `write_back_batches` counts the plugs. Law
  (block_cache_test): blocks created past the bound are written back in batches of the
  slack. Measured on the Intel 750 (`swmr_io_bench commit <kind> intel-raw-2 1000 1000
  every100 ring heap`), us per commit (p90): CowLite 14,150 (23,271) before, 6,431 (5,435)
  after; Cow 29,030 (43,538) before, 13,301 (15,861) after; a slack of 4x as many blocks
  gained nothing (6,703). Durable commits (no eviction) unchanged: 5,457 and 11,016. What
  remains of the gap is the misses: evicted blocks read again (17,150 for CowLite), the
  cache smaller than the working set.
- R1. Readahead in the cache: `prefetch(pos, size, validator)` makes a LOADING entry,
  unpinned, and submits a READAHEAD read that nobody waits for; its completion validates the
  block and makes it CLEAN, or drops it (a failure, or the queue refused it under depth,
  Q4: a readahead is a hint). A `get()` that finds it LOADING waits for it, as for any load
  (the raise to SYNC_READ is left out: on the queue, a readahead waits at most its deadline).
  Prefetched and never used blocks leave by CLOCK as any clean block; the stats count them.
- R2. The store: `IStoreBase::prefetch(BlockID)` (default: nothing), the SWMR snapshots
  resolve the placement if it is known without I/O and prefetch. The cursor hook (a leaf
  walk asks for the next leaves of the parent it holds) is the second step's.

Laws added to block_cache_test: C5 a write-back of the controller never makes a block
clean that was changed after it started (C2 holds over it); C6 `dirty_bytes()` stays at or
under `dirty_limit` after each call that dirtied a block, while unpinned dirty blocks exist;
C7 a prefetched block, when got, has the device's bytes (C2), and a failed or refused
prefetch leaves nothing resident.

#### I3 step 1 as built (2026-12-06): W1, W2

- `AlignedBuffer(size, Uninitialized)`; the cache's entries use it, `create()` zeroes.
- The dirty list (intrusive, `CacheEntry::dirty_prev/next`): DIRTY and WRITING entries, not
  discarded ones; `dirty_count()`, `dirty_bytes()` O(1); `flush()` takes its blocks from it.
- A block is WRITING for as long as any write of it is in flight (an eviction's, `flush()`'s,
  the controller's); `mark_dirty()` then sets `redirtied`, `discard()` sets `discarded`, and
  the write's end (`end_write`) makes it DIRTY, or CLEAN. Before, `mark_dirty()` made a
  WRITING block DIRTY at once, so `flush()` could write it while the older write was still in
  flight (two writes of one position, either order) — possible only with an asynchronous
  driver, which S5 brought.
- The controller: `set_dirty_thresholds(background, limit)` (off by default: S6 measured the
  SWMR store's commits on the NVMe, 1,000 commits of 100 upserts with a consistency point
  every 50th, Cow: 3,090 us per commit with the controller at a tenth and a quarter of the
  bound, 1,770 without; the writes are the same in number (187,638 vs 187,676 blocks), but
  the controller's are scattered 4 KiB writes of the oldest blocks, the consistency point's
  are sorted and merged; and on a synchronous driver the writer waits for them), `start_background()` after `create()` and `mark_dirty()`,
  `throttle()` in `create()`; its writes are `IoQueue::Plug::start()` (new: enters and
  dispatches without waiting). `IoQueue::wait_some()` waits for any completion (the cache's
  waits for its background writes), and a cache wait in a context that waits by reaping
  (the thread's main context over a ring) reaps instead of suspending.
- Tests: block_cache_test's model run with the controller off and on; C5, C6 and a discard
  during a write over `FiberDeviceDriver`; ring_driver_test's main context throttled over
  the ring. The SWMR model, crash and reactor suites pass with `MEMORIA_SWMR_CACHE_BOUND`
  of 1 MiB (the controller writing all the time) as with the defaults.
- Costs (`io_queue_bench`, build/release, callgrind, per block, 40,000 minus 20,000):

  | probe | I2 | S5 step 1 + I3 step 1 |
  |---|---|---|
  | `cache`: a miss, bound 0 | 16,563 | 3,256 |
  | `flush`: a dirty block in a 64-block plug | — | 8,084 |

  Of the miss's 13,300 fewer: 4,113 are the load's zeroing (measured by putting it back:
  7,369), the rest the 64 locked shards and the mutexes S5 step 1 removed.

#### I3 step 2 as built (2026-12-06): R1, R2

- `BlockCache::prefetch(pos, size)`: a LOADING entry pinned by the prefetch, a READAHEAD
  read submitted without waiting; its end makes the block CLEAN and unreferenced (the first
  a CLOCK sweep takes), or drops it (failed, refused). The first `get()` validates it (the
  cache's validator and its own: a validator may not outlive the call that gave it, so
  none is kept for later). No readahead in a cache whose bound is under 64 such blocks.
  `BlockCache::PrefetchBatch`: the prefetches made while it lives go in one plug, so
  adjacent blocks are one read. Stats: `prefetches`, `prefetch_hits`; `cold_reads()` =
  misses + prefetch hits.
- `IStoreBase::prefetch(BlockID)`, `prefetch(span<BlockID>)` and `reads_ahead()` (defaults:
  nothing, one by one, false). The SWMR read-only snapshots implement them: CowLite from
  the ID, Cow by the BlockMap (the placement is remembered for the `getBlock()` that
  follows); a span is one batch. `reads_ahead()` is true only while the cache's
  `cold_reads()` grew since the snapshot last asked: a walk over resident blocks asks
  nothing more (the kernel's rule: read ahead on misses and on hits of read-ahead pages).
  `MEMORIA_SWMR_READAHEAD=0` turns it off, for measurements.
- The walk: `ctr_get_next_node()` at the leaf level and the level above, at every 32nd child
  of a parent (`READAHEAD_LEAVES`) and at a new parent's first, prefetches the next 64
  children in one batch: the window being entered is resident from the last time, so the
  reads go a window ahead of the walk (the kernel's asynchronous readahead). Step 3 changed
  the sizes and crosses parents.
- `ISWMRStore::cache_stats()` (new, Q8): the cache's counters.
- `FileDevice::grow()` asks again on EINTR: tmpfs's fallocate is interrupted by task work the
  kernel has for the thread (an io_uring's), and failed a store's create.
- Tests: block_cache_test (prefetch: waiting, validation once, a failed validation, a failed
  prefetch, a small cache); tests/unit/swmr_readahead_test.cpp: a cold scan of a
  60,000-entry map in a reopened store, Cow and CowLite, synchronous and on a ring: 476 and
  470 prefetches, every one used.
- Costs of the hook on a warm walk (`block_read_bench 200000 1`, build/release, callgrind on
  `next_chunk`; the memory phase has 411 leaves, the SWMR phase 866; the hook compiled out
  vs in):

  | store | without | with | per leaf |
  |---|---|---|---|
  | memory (`reads_ahead()` false) | 430,931 | 437,785 | +17 |
  | SWMR, warm (`reads_ahead()` gated) | 1,083,520 | 1,100,191 | +19 |
  | SWMR, warm, ungated (the first version, a window of 8) | 1,082,377 | 1,226,848 | +167 |

  A cold scan's gain is latency: docs/swmr-aio-design.md, S6.

#### I3 step 3, design (2026-12-06): readahead across parents (docs/swmr-aio-design.md, O5)

S6 left a cold scan at 2.2 (Cow) and 3.7 (CowLite) times the mmap store's time. The walk
stalls at every parent: the window ends at the parent's last child, so the next parent's
first leaves are read when the walk gets there.

- R3. The window does not stop at the parent's end. At the leaf level, when the window
  passes the parent's last child, it goes on in the next parent's first children: the next
  parent is the grandparent's next child, read ahead by the level above (R2 at level 1), so
  getting it costs a hit, not a read. A parent that is its grandparent's last child ends the
  window there (once in a fanout's square of leaves).
- R4. The window's size is chosen again once the stalls are gone (S6 tried 32 and 64 with
  them); the prefetch stays a hint: a failed get of the next parent prefetches nothing.
- Cost: nothing more on a warm walk (the same `reads_ahead()` gate), a hit on the next parent
  twice per parent on a cold one.

#### I3 step 3 as built (2026-12-06): R3, R4

- `ctr_read_ahead(path, level, idx)`: the window goes on past the parent's end into the
  next parent's first children (R3). Every `READAHEAD_LEAVES` (16) children it asks for the
  next `READAHEAD_WINDOWS` (4) windows in one batch: 64 leaves (256 KiB) ahead, one new
  window's read starting, three in flight.
- R4, the sizes, on the NVMe (2,000,000 entries, a cold scan on the ring, the thread on a CPU
  heap, ns per leaf; two runs each):

  | window x windows | 16 x 4 | 16 x 8 | 32 x 2 | 32 x 4 | 64 x 4 |
  |---|---|---|---|---|---|
  | Cow | 3,824 / 3,772 | 3,643 / 3,720 | 4,133 / 4,356 | 3,876 / 3,915 | 4,725 / 4,533 |
  | CowLite | 1,686 / 1,681 | 1,649 / 1,670 | 2,047 / 2,049 | 1,898 / 1,901 | 2,533 / 2,523 |

  16 x 4: 16 x 8 holds twice the memory in flight for 2%. Larger windows are slower: the
  walk waits for a larger first read of each window.
- What the scan waited for was not the device. The SWMR store's thread in the benchmark
  allocated from glibc (the global heap): two page faults per block read (`ru_minflt`),
  3.5 us of system time per leaf, more than the reads. On a CPU heap (docs/memory-design.md,
  as a reactor's thread allocates) there are none: the cache's buffers reuse the heap's
  committed pages. `swmr_io_bench ... heap` binds the thread so.
- The test (`[readahead]`): 504 and 491 prefetches, every one used; the misses fell from 74 and
  50 to 46 and 29 (the next parents' first leaves).
- Cost on a warm walk: unchanged (`block_read_bench 200000 1`: memory 436,284, SWMR 1,097,849
  instructions for the scan).

### Q8. Accounting

Per class: requests, merges, bytes, queue depth, latency histograms (submit to dispatch,
dispatch to completion). Exposed to the cache's stats and, later, to datascope. These are
the numbers S6 reports.

## I1 as built

- `stores/include/memoria/store/device/io_queue.hpp`: `IoRequest` (op, class, flags, position,
  one buffer, a completion function and its context: no allocation per request), `IoQueue`
  (`submit`, `Plug`, synchronous `read`/`write`/`flush`, `stats`). A plug splits at every
  FLUSH and PREFLUSH/FUA request; each stretch between them is sorted by position, checked
  for overlap (a programming error: it terminates, with a test) and merged into transfers
  within `DeviceLimits{max_bytes, max_segments}`.
- Errors are move-only (`logos::Err`): the first part of a failed merged transfer gets the
  driver's error; every other part gets an error of the same code that names the transfer
  (R4).
- The driver: `BlockDevice::readv`/`writev(…, fua)` and `limits()`; the defaults go a segment
  at a time and emulate FUA by a barrier (RAM, crash device); `FileDevice` uses
  `preadv`/`pwritev2`, FUA as `RWF_DSYNC`, 4 MiB and `IOV_MAX` segments.
- The queue is the cache's (`BlockCache::queue()`, one per device: O1 settled for I1).
  `flush()` writes every dirty block in one plug (CHECKPOINT); an eviction collects up to
  256 dirty victims and writes them in one plug (WRITEBACK); a load is one SYNC_READ.
- The consistency point: the cache's plug, a FLUSH (`flush_data`), then the header slot as
  one FUA write (`store_superblock`); `flush_header` has nothing left to do. The commit
  path wrote its header slot twice (the snapshot's superblock, then a reread copy with the
  metadata); it writes it once now (`copy_superblock`). Q5's PREFLUSH|FUA header is the same
  order with the barrier kept in `flush_data`, which `do_flush` also uses alone.
- Measured (`strace -c`, `model.store.swmr.cow`, the same seed, the dev build):

  | | S3 | I1 |
  |---|---|---|
  | data writes | 19,562 `pwrite64` | 1,858 `pwritev2` |
  | `fdatasync` | 294 | 147 |
  | reads | 72,924 `pread64` (4 KiB) | 72,807 `preadv` (4 KiB) |

  Reads are untouched by I1: one block per miss (readahead is I3).

## I2: the design (2026-12-06)

I1's queue sends a request to the device as it comes. I2 makes it a scheduler: requests
wait in the queue, a dispatcher sends them to a driver within its tags, and the driver
completes them later and in any order. Classes, deadlines and tags mean something only
then.

### The driver

```
IoDriver {
    limits():          DeviceLimits (+ depth: transfers in flight at most)
    now_ns():          the clock of deadlines (steady_clock; virtual in the simulator)
    start(transfer):   the driver completes it once, before or after start() returns
    reap(wait):        delivers completions of started transfers (asynchronous drivers)
    completes_inline(): start() completes before it returns
}
```

- `SyncDriver` over a `BlockDevice`: `start()` runs `readv`/`writev`/`barrier` on the calling
  thread and completes inline. Concurrency is the number of threads dispatching, bounded by
  the depth (32). FUA without native support: the write, then a barrier, in one transfer.
- `SimDriver` (tests): a RAM device, a virtual clock, a service time per transfer (a base per
  op plus bytes over a bandwidth, with seeded jitter), up to `depth` in flight; `reap()`
  advances the clock to the next completion. Completions reorder.
- The io_uring driver (S5) is the third: `start()` is an SQE, `reap()` the CQ.

A transfer is the queue's: one op, one position, the merged requests' buffers as segments,
flags. An `IoQueue` built over a `BlockDevice` owns a `SyncDriver` (the cache's case).

### The queue

- Per class, the queued requests sorted by position and in arrival order (an intrusive
  list for the deadline). Classes in priority: SYNC_READ, CHECKPOINT, WRITEBACK, READAHEAD.
- Deadlines (`IoSchedulerParams`, ns after submission): SYNC_READ 50 ms, CHECKPOINT
  500 ms, WRITEBACK 2 s, READAHEAD 200 ms.
- Picking the next transfer: if a request has passed its deadline, the one with the earliest
  deadline; otherwise the highest class with a dispatchable request, from the position after
  the class's last dispatched one (a sweep that wraps). The transfer extends forward over
  adjacent requests of the class (same op, no flags, dispatchable, within the limits).
- Tags: `depth` transfers in flight; writes and flushes only while fewer than
  `depth - read_reserve` are in flight (`read_reserve` = depth / 4; 0 at depth 1). While an
  expired write waits for a tag, reads also stop at `depth - read_reserve`, so that it gets
  one: a write waits at most its deadline plus the reads in flight then.
- Ordering (R2, R3): a FLUSH or a PREFLUSH write closes an epoch. It dispatches when every
  write of earlier epochs has completed; writes of later epochs dispatch after it completes.
  Reads are not ordered by epochs (the cache never has a read and a write of one block in
  flight together). A FUA write is not an ordering point; it is never merged.
- Readahead is dropped at submission when `readahead_max_queued` (64) requests are queued:
  it completes with REFUSED.
- Who dispatches: the thread that submits, and the one that completes a transfer, until
  nothing is dispatchable (the kernel's submitter-context dispatch). With the synchronous
  driver a transfer runs on the thread that picked it, outside the queue's lock.
- Completion: the part's `done` runs outside the lock; then, under it, the request is marked
  complete and waiters wake (one condition variable per queue: a waiter never reads a
  request after it is marked, so it may free it at once).
- Waiting: `Plug::submit()` and the helpers enqueue, dispatch and wait for their own
  requests: on the condition variable with an inline driver, by `reap(true)` with an
  asynchronous one. A plug's requests enter the queue in plug order (epochs as in I1); the
  overlap check of a plug's stretches stays.

### The scheduler's laws (tests/unit/io_queue_test.cpp, on the simulator)

- S1 reads overtake: with requests of lower classes queued, a SYNC_READ submitted later is
  the next transfer to dispatch;
- S2 no starvation: under a stream of reads, every write dispatches within its deadline
  plus the service time of the reads in flight;
- S3 tags: transfers in flight never exceed `depth`, writes and flushes never exceed
  `depth - read_reserve`;
- S4 readahead is dropped (REFUSED) when the queue is full of it, and never otherwise;
- S5 epochs: a FLUSH dispatches after every earlier write completed, and no later write
  dispatches before it completes;
- and R1-R4 on random runs with reordered completions, against the model.

## I2 as built

- `io_queue.hpp`: `IoDriver` (`limits`, `now_ns`, `start`, `reap`, `completes_inline`),
  `SyncDriver`, `IoTransfer`, `IoSchedulerParams`; the queue as designed above. The
  simulator is the test's (`SimDriver` in tests/unit/io_queue_test.cpp).
- Tests `[ioqueue]`: R1-R4 and the I1 cases on the synchronous driver; the model on both
  drivers (reordered completions); S1; S2 with a control (a deadline past the run: the
  write-backs never start under the stream of reads); S3 and S5 on random submissions of
  four seeds; S4. A TSan run of the cache over the queue (six readers missing and pinning,
  a writer creating and flushing, a bound of 64 blocks: up to 7 transfers in flight, 5,056
  write-backs from every thread) is clean.
- Costs (`benchmarks/io_queue_bench.cpp`, `build/release`, callgrind, instructions per 4 KiB
  block; I1 is the same probe built against I1's sources):

  | probe | I1 | I2 |
  |---|---|---|
  | `device`: `RamDevice::read` | 461 | 461 |
  | `queue`: `IoQueue::read` | 821 | 1,900 |
  | `cache`: a miss, bound 0 | 15,486 | 16,563 |

  The queue's ~1,100 over I1: a `multimap` node, six mutex acquisitions, two clock reads,
  the pick. Completed transfers are reused (that took 417 off). Against a device read
  (10-80 us on NVMe) it is noise; a bypass for an empty queue would take most of it, later.
- Found on the way, the cache's own costs (for I3): a load zeroes its 4 KiB buffer before
  the read overwrites it (`AlignedBuffer`), a quarter of a miss; `flush()` walks every
  resident block to find the dirty ones (I3's write-back needs a dirty list anyway); at
  bound 0 every `get()` runs `shrink()` over all 64 shards.

## Stages

| stage | content | acceptance |
|---|---|---|
| I1 | IoRequest, IoQueue with plug and merge, the synchronous driver (`preadv`/`pwritev`/`fdatasync`, `RWF_DSYNC` for FUA), the cache over it, the consistency point as Q5 | the request laws on every driver; the SWMR suite unchanged (default and zero cache bound); a consistency point's write count drops to its runs (measured) |
| I2 | classes, deadlines, tags with a read reserve; a simulated driver with a latency model for the tests | a law suite of the scheduler: reads overtake queued write-backs, no write-back waits past its deadline, depth never exceeds the tags, readahead dropped under depth |
| I3 | write-back controller, readahead from cursors | the SWMR suite; a scan's misses wait less (instructions and latency, S6) |

The io_uring driver (docs/swmr-aio-design.md S5) is the second driver under I1-I2.

## Open

- O1. One queue per device and reactor, or one per device with a lock: the first is
  blk-mq's; the second is enough while there is one writer. I1 has one per device, owned by
  the cache; I1's queue holds no lock (a plug is its submitter's, the synchronous driver is
  thread-safe).
- O2. Whether `io::BlockIOProvider` and the OLTP skeleton's uses of it go in I1 or with
  OLTPStore (roadmap item 4).
