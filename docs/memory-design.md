# Memory management

Status: accepted 2026-11-27 (decisions below).

Memoria runs one reactor per CPU. Memory follows the same split, as in Seastar: each reactor CPU
has its own heap, an allocation on a reactor thread comes from that heap without locks, and a
block freed on another thread goes back to its owner. Code may also allocate from a global heap
when it has to.

The other memory users (Writ documents, fiber stacks, the reactor's messages, the thread pool,
containers and stores) take their memory from the same place. They don't keep allocators or pools
of their own.


## Requirements

1. **Local by default.** `malloc`, `operator new` and `std::pmr` default allocations on a reactor
   thread come from that CPU's heap. No locks, no atomics on the fast path.
2. **Global on request.** A global heap, thread-safe, for memory that has no natural owner CPU
   (process-wide registries, buffers shared by all CPUs, allocations on threads that are not
   reactors).
3. **Frees from anywhere.** A block may be freed on any thread. A free on the owner CPU is local;
   a free elsewhere is queued to the owner and done there.
4. **Integrated.** Writ's pooled documents, fiber stacks, reactor messages and the thread pool
   use the CPU heaps. Boost.Pool goes away.
5. **Accounted.** Each CPU heap knows its size, its use by size class, its pending remote frees
   and its limit. The numbers are visible to introspection (datascope relations).
6. **Checkable.** A heap can be walked and its invariants checked (free lists, span map,
   accounting), in tests and on demand. The allocator has a model-based test.
7. **Errors.** Running out of memory terminates, as the error model says. There are no
   `Expected` results from allocation.
8. **Sanitizers.** The ASan and TSan builds use the system allocator (the sanitizers replace
   `malloc` themselves); everything above still works there, without the per-CPU split.


## Layout

At startup the memory manager reserves one contiguous range of virtual address space per reactor
CPU (`--memory-per-cpu`, a limit; the reservation is larger and committed lazily). The owner of
any address is then found by arithmetic: `(addr - base) / range_size`. An address outside all
ranges belongs to the global heap or to the system allocator.

```
base                                                     base + N * range
| CPU 0 range        | CPU 1 range        | ... | CPU N-1 range      |
  spans of pages, small-object classes, fiber stacks
```

Inside a range:

- **Pages and spans.** The range is cut into pages (4 KiB). A span is a run of pages with one
  owner use: a small-object class, one large object, or a fiber stack. A per-range span map
  (one entry per page) says which span a page belongs to; it is how `free` finds a block's size
  without a header.
- **Small objects.** Size classes from 16 bytes to 16 KiB: multiples of 16 up to 256, then eight
  classes per doubling (64 classes). Above 112 bytes the rounding wastes less than 12% of a block;
  at and below it, at most 15 bytes, which the 16-byte alignment costs anyway. Each class has a
  free list per CPU: a local free pushes the block there and an allocation pops it. Behind it
  the class's spans keep free lists of their own. When the class's list grows past two spans'
  worth of blocks, half of it goes back to the spans, and a span that becomes empty returns to
  the free spans; an allocation that finds the class's list empty takes a block from the
  class's current span. Allocation and local free are a few instructions.
- **Large objects.** Above the largest class, a span of whole pages. Freed spans merge with
  free neighbours.
- **Commit.** Pages are committed on first use and may be returned to the kernel
  (`madvise(MADV_DONTNEED)`) when a CPU has more free committed pages than its target. Free pages
  stay reserved address space. A committed free span does not merge with a returned one, so the
  heap knows which free pages are charged to it.

NUMA binding of a range to the CPU's node is a later step; the layout allows it (`mbind` per
range).


## Remote frees

A free on a thread that is not the block's owner pushes the block onto the owner's remote-free
list: a lock-free multi-producer, single-consumer queue per owner CPU, linked through the
blocks' first 8 bytes. The owner's reactor drains the list on each event-loop iteration and frees
the blocks locally. Blocks are never touched by a non-owner after the push.

A reactor message is not used for a single free: a push is cheaper than a message, and a free
must not allocate. Frees on reactor threads travel in batches over the reactors' SPSC matrix
instead (below); a batch is one slot of a ring, not a message, so that allocates nothing either.

As built (step 3, `core/lib/memory/remote_free.hpp`):

- The heaps see the queue through four operations: `push(block)` on any thread, `drain(fn)` and
  `empty()` on the thread that holds the owner's heap, and `maybe_pending()` on any thread.
- It is Vyukov's intrusive MPSC queue. A push is two atomic exchanges: one on the queue's
  tail, one that links the block (sequentially consistent, see "Shutdown"). The consumer never
  waits: a push that is half done stops a drain, and the next drain takes the block.
- The owner drains in `memory::drain_remote_frees()` (the reactor calls it at the top of each
  event-loop iteration; two loads when the queue is empty) and when its thread binds or unbinds.
- Threads that are not reactors (thread-pool workers, test threads) push the same way.
- `check_heap()` checks that the queue holds blocks in use, each once. The statistics count the
  pending, drained and adopted remote frees.

Batches over the matrix (reactor-queues step 4, Seastar's scheme; `heaps.hpp`,
`start_remote_batches()` and the functions after it):

- A thread with an event loop and a transport to the other CPUs calls
  `start_remote_batches(send, context)`; the reactors do when their event loops start. From
  then on its frees of other CPUs' blocks go to a local list per owner, linked through the
  blocks' first 8 bytes. A list of `REMOTE_BATCH` (64) blocks is offered to `send` at once;
  `flush_remote_batches()` (the end of each event-loop iteration) offers every list. `send`
  puts the batch into the reactor's ring to the owner, or returns false when the ring is full;
  the list then keeps growing and is offered again at the next flush.
- The owner frees a batch with `free_remote_batch(batch)` when it reads the ring slot. On any
  other thread the same call takes the owner's heap if nobody holds it, or queues the blocks to
  the owner; the reactor uses that for batches to CPUs whose event loops have ended, and for
  batches left in the rings after all reactors stopped.
- `stop_remote_batches()` (the end of the event loop) sends what is still batched through the
  owners' queues; later frees on that thread take the queue path, as on other threads.
- Accounting: the owner's heap counts the blocks handed to a sender (`batched_sent`, an atomic
  on a line of its own, added before the send so that the count never goes below the blocks
  freed) and the blocks freed from batches. `remote_pending` includes the difference,
  `remote_drained` the blocks freed from batches, and `remote_batches` and `remote_batched`
  count the batches and their blocks. `check_heap()` checks that no more were freed than sent
  and that the blocks on their way fit in the heap's blocks in use. A block in a sender's local
  list, not yet handed over, is counted nowhere but in use.
- `drain_remote_frees()` takes only the queue: batches arrive with the messages. A test that
  wants no remote frees pending runs the event loop until `remote_pending` is 0.

This covers what Writ's pool contract requires: a sealed document released on another reactor
thread calls the resource it was made with, and the resource queues the free to the owner.


## Objects owned by one CPU

Freeing memory remotely is safe; running a destructor remotely may not be, when the destructor
touches CPU-local state (a reactor's registrations, a CPU's caches). For those objects there is
an owning pointer that remembers its CPU, like Seastar's `foreign_ptr`: when it is released on
another CPU, the release is sent to the owner as a reactor message and the destructor runs
there. This replaces the unfinished `MemoryObject` / `MemoryObjectList` mechanism in
`core/memory/shared_ptr.hpp` ("FIXME: needs reworking in new Reactor build").

As built (step 3): `memory::CpuOwnedPtr<T, Deleter>` in `core/memory/cpu_owned_ptr.hpp`, made with
`memory::make_cpu_owned<T>(args...)` or from a `T*` (owned by the calling thread's CPU, or by a
CPU given). It is move-only. `reset()` (and the destructor) deletes the object at once on the
owner CPU; elsewhere it sends the deletion to the owner with `memory::send_cpu_task()`. The
deleter must be stateless, as only the pointer travels. Core does not know the reactor: the
reactor's `Application` installs the sender (`set_cpu_task_sender()`), which sends a one-way
message run in the owner's event loop. Where there is no sender, or the owner's event loop is not
running (before startup, after shutdown), the object is deleted on the releasing thread. A
reactor thread never waits for room in a full ring, since the target may be waiting for room in
its own: what does not fit waits in the reactor's overflow list (docs/reactor-queues.md, "Full
queues"). A thread-pool worker sends through the owner's queue for other threads and waits only
while that queue holds 4096 messages.

`MemoryObject`, `MemoryObjectList`, `MemoryMessage` and `Reactor::handle_memory_objects` are gone.
The list never linked anything, so every one-way message leaked; a one-way message is now deleted
by the CPU that ran it (`Message::dispose()`), which is a remote free to its sender.


## The global heap

The global heap is the system allocator (glibc) to begin with. It is used:

- on threads that are not reactor CPUs: the reactor's thread-pool workers, threads that tests or
  tools start, the main thread before the reactors start and after they stop;
- explicitly, through `memoria::memory::global_resource()` (a `std::pmr::memory_resource`) and
  `global_new<T>()`.

A block from the global heap may be freed on any thread. The global heap stays glibc for now;
whether it later becomes an allocator of our own (a locked arena, or a CPU heap with a lock) is
decided after measurements, and the interface does not change.

The replacement counts what goes through the global path (`malloc_usable_size` of each block,
one atomic add per allocation and free), so the global heap has a size and takes part in the
process-wide limit.

As built (step 2): with the replacement in, the global heap calls glibc's `__libc_malloc`,
`__libc_calloc`, `__libc_realloc`, `__libc_memalign` and `__libc_free`. glibc exports them for
allocators that wrap it; they are not interposed, so there is no recursion, and they need no
`dlsym`, so they work from the first allocation of the process, before any constructor runs.
glibc exports no such entry point for `malloc_usable_size`, so the count is the size of glibc's
chunk, read from its header (the word before the block); it does not change while the block
lives, so the charge and the refund agree. `malloc_usable_size()` of a glibc block, and `realloc`
of one into a CPU heap, which must copy exactly the usable bytes, ask glibc's own function,
looked up once with `dlvsym(RTLD_NEXT, ...)` on first use (never during startup). A test
compares the two. Without the replacement (the sanitizer builds) the global heap calls `malloc`
itself, so that the sanitizers see it.


## Replacing malloc

To make "local by default" hold for all code, including libraries (ICU, SQLite, fmt, Writ), the
memory manager replaces the C allocator: `malloc`, `free`, `calloc`, `realloc`, `posix_memalign`,
`aligned_alloc`, `memalign`, `malloc_usable_size`, and the C++ `operator new` / `delete` family.

- On a reactor CPU after the manager has started, an allocation goes to that CPU's heap.
- Everywhere else it goes to the global heap.
- A free looks at the address: inside a CPU range it is a local or a remote free; otherwise it
  goes to the system allocator (`__libc_free`), which covers blocks allocated before the manager
  started.
- The replacement is a build option, on by default, off in the ASan and TSan presets.

Shutdown: the ranges stay mapped until the process exits, so a late free (a static destructor,
a thread that outlives the reactors) still lands in a valid range. After a CPU's reactor stops,
remote frees to it are drained by the thread that stops the memory manager.

As built (steps 2 and 3):

- The replacement is `core/lib/memory/malloc.cpp`, built when the CMake option
  `MEMORIA_REPLACE_MALLOC` is on (the default; off in the `asan` and `tsan` presets, and forced
  off whenever `USE_ASAN` or `USE_TSAN` is on). It defines `malloc`, `free`, `calloc`,
  `realloc`, `reallocarray`, `posix_memalign`, `aligned_alloc`, `memalign`, `valloc`,
  `pvalloc`, `malloc_usable_size`, C23's `free_sized` and `free_aligned_sized` (glibc 2.43
  exports them), and every `operator new` / `delete` (plain, array, sized, aligned, nothrow).
  `malloc_trim`, `mallinfo2` and `mallopt` stay glibc's and see the global heap only.
- Core is a static archive, and the linker takes an object out of an archive only if something
  asks for one of its symbols. Core's link interface carries `--undefined=memoria_malloc_replacement`,
  a symbol of `malloc.cpp`, so every program that links Core gets the whole replacement, whatever
  its link order.
- What a thread's `malloc` uses is chosen when it binds: `bind_thread(cpu, Routing::MALLOC)` (the
  reactors) sends malloc and `operator new` to the CPU's heap; `Routing::EXPLICIT` (the default;
  tests and tools that start and stop the heaps) leaves them on the global heap and gives the
  heap to `local_allocate()` and `local_resource()` only. Once a thread has bound with
  `Routing::MALLOC`, `stop_heaps()` terminates: blocks of the ranges may then be anywhere.
- Following glibc: `malloc(0)` returns a block of its own; `realloc(p, 0)` frees `p` and returns
  null; a request above `PTRDIFF_MAX`, a `calloc` or `reallocarray` whose size overflows, and
  `posix_memalign` / `aligned_alloc` with a bad alignment fail with `ENOMEM` or `EINVAL`;
  `memalign` rounds an alignment up to a power of two. `operator new` calls the new handler and
  throws `std::bad_alloc` for those. Every other failure is a limit overrun and terminates.
- `realloc` keeps a block in place when the new size fits it and uses at least half of it, on any
  thread. Otherwise it allocates on the calling thread's path (its CPU's heap, or the global
  heap), copies and frees the old block, locally or remotely. A glibc block reallocated on a
  reactor thread so moves into the CPU's heap.
- free() of an address outside the ranges goes to `__libc_free`, so blocks from before the
  heaps started, and blocks of the global heap, are freed on any thread.
- Without the replacement (the sanitizer builds) the heaps still start and the reactors still
  bind to them: the explicit API, remote frees and the CPU-owned pointer run there, while malloc
  and `operator new` stay the sanitizer's.

Shutdown, as built: each heap has a holder, one of no thread, the thread bound to it, or a thread
that took it for a moment. A free on a thread that is not bound to the block's CPU pushes the
block when the owner's heap has a holder; when it has none (the reactor stopped, or never ran),
the freeing thread takes the heap, frees the block and the queued ones, and gives it back. So
late frees are done by the threads that make them, not by a thread that stops the memory
manager; the reactors never stop it. A thread that gives a heap up drains the queue first, then
looks at it again after giving it up; a pusher looks at the holder after its push. Sequentially
consistent operations on both sides make one of the two see the other, so no block stays queued
to a heap that nobody holds. A reactor binds its thread when its event loop starts and unbinds it
when the loop ends, so frees from the reactor thread's own `thread_local` destructors and from
static destructors take this path too.


## Users

**Writ documents.** Each reactor thread installs a `DocumentPool` whose `resource()` is the CPU
heap and whose `size_class()` rounds a request up to the heap's size class, so a pooled document
may use the whole block. Writ's own `ThreadCachedPool` is then not used on reactor threads; it
stays Writ's default for other embedders.

**Fiber stacks.** Stacks are spans in the CPU's range, with the guard page made inaccessible
(`mprotect`) once, when the span is first used for a stack. The scheduler's stack cache keeps
them; a stack span is not returned to the small-object heap, so its guard page is set up once.
The stack-overflow handler's check (`in_guard_page`) is unchanged.

**Reactor messages.** `boost::object_pool<MessageImpl>` in `message.hpp` becomes a plain
allocation on the sending CPU's heap; the message is freed on that CPU when it returns, and a
one-way message freed elsewhere is a remote free. Done early, in step 3, for the one-way
messages: their per-thread pool (`MessagePool`) could not take a block back on another thread,
and a one-way message is now deleted where it runs. `MessagePool` is gone.

**OpenSSL.** The HTTP spikes install counting functions with `CRYPTO_set_mem_functions`; they call
`malloc` and `free`, so with the replacement OpenSSL's memory on a reactor thread comes from that
CPU's heap, a buffer OpenSSL frees on another thread is a remote free, and the spikes' counts
are unchanged. Without the hooks, OpenSSL calls `malloc` directly, with the same result.

**The thread pool.** Workers are not reactor CPUs, so what they allocate is global. A buffer a
fiber hands to a worker stays the fiber's; the worker does not free it.

**Containers and stores.** `boost::object_pool` in the SWMR block cache and superblock pointers
becomes plain allocation. In `core/memory/object_pool.hpp`, `SimpleObjectPool` (raw memory
through `boost::object_pool`) goes; `HeavyObjectPool`, which reuses constructed objects through
their `reset()` and `init()`, stays and moves onto the CPU heap (see "Pools").


## Pools

Three things go by this name. Two stay, as separate mechanisms.

- **Raw memory per type.** With a per-CPU allocator whose small-object path is a free-list pop,
  a pool of raw memory per type is the same free list kept apart. These pools go
  (`boost::object_pool`, `SimpleObjectPool`); each removal is a commit with a benchmark before
  and after.
- **Object caches** stay: a CPU-local cache of constructed objects that are expensive to build
  (an object with buffers of its own, a container instance), handed out after `init()` and taken
  back after `reset()`. `HeavyObjectPool` is the current form. A cache is per CPU, holds its
  objects' memory in the CPU heap, and reports its size to the heap statistics, so that a cache
  is visible as a memory user. An object released on another CPU returns to its owner's cache
  through the CPU-owned pointer (see "Objects owned by one CPU").
- **Arenas** stay: a group of allocations freed at once (a Writ document's chunks, a request in
  the HTTP server or HRPC). An arena takes chunks from the CPU heap and returns them in one
  step. `std::pmr::monotonic_buffer_resource` over the CPU heap is the first version.


## Introspection and checks

- Per-CPU statistics: reserved, committed, used by size class, large spans, stack spans,
  remote frees pending and drained, limit, high-water mark. Datascope gets relations over them,
  like the store relations.
- `check_heap(cpu)` walks the span map and the free lists and checks that every page belongs to
  exactly one span, free lists hold only free blocks of their class, and the counts add up.
  Tests run it after each scenario.
- A model-based test drives random allocations, frees and cross-CPU frees against a reference
  model, with the seed recorded as in tests-rr.


## Configuration

There are two limits, and exceeding either terminates with the heaps' statistics in the
message:

- `--memory`: the process-wide limit, over the CPU heaps and the global heap together. It is
  checked when a CPU heap commits pages and when the global path allocates, not on every small
  allocation: a CPU heap takes pages from the process budget in batches (an atomic counter), so
  the fast path stays local.
- `--memory-per-cpu`: the limit of each CPU heap. By default it is the process limit, less a
  share kept for the global heap (an eighth), divided by the number of CPUs.
- `--memory-reserve`: address space reserved per CPU (default: much larger than the limit).
- The build option that turns the `malloc` replacement off.

As built: `Application` has the three options (sizes in bytes or with K, M, G or T, binary) and
starts the heaps, one per `--threads`, before it starts the reactors. With no `--memory` there is
no process limit and the per-CPU limit is the reserve. The reserve defaults to 64 GiB, or four
times the per-CPU limit when that is larger. A size that does not parse, a per-CPU limit above
the process limit or above the reserve, or a reserve above 8 TiB is an error before anything
starts. The build option is `MEMORIA_REPLACE_MALLOC`.


## Measurements (steps 2 and 3)

`benchmarks/heaps_bench`, best of 5, ns per allocation and free, with the replacement on:

| pattern | heap | malloc, CPU thread | malloc, other thread | glibc |
|---|---|---|---|---|
| lifo, 64 bytes | 3.7 | 4.0 | 17.7 | 11.8 |
| random churn, 16..512 bytes | 6.8 | 6.6 | 13.6 | 8.8 |
| random churn, 512..16384 bytes | 10.3 | 10.3 | 113.9 | 107.6 |
| produce 1M then free, 64 bytes | 16.9 | 17.0 | 32.6 | 22.1 |

malloc on a reactor thread costs what the heap costs, a few tenths of a nanosecond for the
routing. malloc on any other thread is glibc plus the global heap's count, one atomic add on
allocation and one atomic subtract on free: about 6 ns more than glibc per pair at small sizes.
That is the cost of "Accounted" for the global heap; programs that do not start the heaps (the
store tools, most tests) pay it on every allocation.

Allocated on one thread and freed on another, in batches of 256 (the heap's frees are remote
frees, drained by the owner after each batch): 16..256 bytes 31 ns against glibc's 121;
64 bytes 23 against 105; 512..16384 bytes 46 against 595. These vary by up to a factor of three
between runs with the threads' placement; the numbers are the best seen.

Whole programs, replacement on against off, same build otherwise, best of three runs on a
machine with other load: `reactor_bench` (socket ping-pong 4.5 against 4.6 µs, file round trip
5.1 against 4.8 µs), `hrpc_bench` (call round trip 9.5 against 10.8 µs, channel push 0.96 against
1.58 µs), `fibers_bench`, `packed_bench` and `block_read_bench` (no line differs by more than the
spread between runs of one build, about 5% for most and up to 30% for the packed searches,
which do not allocate). The replacement neither gains nor loses measurably in these programs;
their hot paths allocate little.


## Decisions

Answered by the owner on 2026-11-27:

1. The global heap is glibc for now; an allocator of our own may come later, after
   measurements.
2. There is a process-wide limit as well as the per-CPU ones (see "Configuration").
3. No reclaim under pressure in the first version (caches dropping entries when a heap nears its
   limit); it comes when the stores need it.
4. Huge pages for the ranges (`MADV_HUGEPAGE`) wait for measurements.
5. Object caches (`HeavyObjectPool`) and arenas stay; raw-memory pools go.
6. The checks on free (block boundary, below the bump pointer, not the head of its class list)
   stay on in every build, release included: they catch bad pointers where nothing else would.
   Their cost is a slower case where glibc stays in its thread cache (small sizes freed in
   allocation order: 6.4 ns against 4.6 ns).


## Order of work

1. The CPU heaps and the global heap behind `std::pmr` resources, with statistics, `check_heap`
   and the model-based test. No `malloc` replacement yet. Done: `core/memory/heaps.hpp`, in Core,
   which every Memoria binary links and whose pools (`HeavyObjectPool`) move onto the heaps in
   step 5. A thread picks its CPU with `bind_thread()` until the reactor does it (step 4); a free
   on another thread is detected and terminates until step 3 queues it.
2. The `malloc` / `operator new` replacement, the build option, the presets. Done:
   `core/lib/memory/malloc.cpp`; the reactors bind their threads with `Routing::MALLOC` and
   `Application` starts the heaps (see "Replacing malloc" and "Configuration").
3. Remote frees and the CPU-owned pointer; the `MemoryObject` mechanism goes. Done:
   `core/lib/memory/remote_free.hpp`, `core/memory/cpu_owned_ptr.hpp` (see "Remote frees" and
   "Objects owned by one CPU"). Tests: `tests/unit/heaps_remote_test.cpp`,
   `cpu_owned_ptr_test.cpp`, the MBT with cross-CPU frees, `tests/unit/malloc/` (its own
   program) and `tests/reactor/memory/reactor_memory_test.cpp` (four reactors). Later, with
   step 4 of docs/reactor-queues.md, frees on reactor threads travel in batches over the
   reactors' matrix; the queue stays for other threads.
4. Writ's `DocumentPool` on the CPU heaps; fiber stacks from the ranges.
5. Boost.Pool out: reactor messages, SWMR caches, `SimpleObjectPool`, each with a benchmark;
   `HeavyObjectPool` onto the CPU heap as an object cache; arenas over the CPU heap.
6. Datascope relations over the heap statistics.
