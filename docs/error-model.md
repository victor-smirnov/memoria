# Memoria error model

Status: accepted 2026-11-26 (ADR 0063 C4 in Logos; U1 = option (a), U2 = bottom up).

Memoria becomes exception-free. Recoverable failures are values of type `memoria::Expected<T>`;
programming errors terminate. This replaces three mechanisms that exist today side by side:
exceptions (`MEMORIA_MAKE_GENERIC_ERROR(...).do_throw()`, `MMA_THROW`, about 670 sites in the
product), Memoria's half-finished `Result<T>` (99 lines), and `logos::expected` at the Writ boundary.


## Types

```
namespace memoria {
using Error = logos::Err;                              // the Writ/C++ error, 8 bytes
template <typename T> using Expected = logos::expected<T, Error>;
}
```

`logos::Err` is one word: either a 63-bit code or a pointer to a heap `logos::ErrObj`. Writ/C++
returns it, so a Writ error passes through Memoria code unchanged; `core/tools/writ_bridge.hpp`,
which turns Writ errors into Memoria exceptions today, goes away.

Memoria's own errors are an `ErrObj` subclass, `memoria::ErrorInfo`:

- a category and a code (I/O, corrupt data, out of space, invalid argument, not found, conflict,
  unsupported, ...), so callers branch on the kind without parsing text;
- the message;
- the cause: another `Error`, so a failure keeps its chain as it travels up
  (`snapshot open failed` ← `block 42 is corrupt` ← `read past end of file`);
- the source location (`std::source_location`) of the place that created it;
- in debug builds, a `std::stacktrace`.

Creating an error is a function, not a macro where a function will do:
`make_error(ErrorCode::CORRUPT_DATA, "block {} has size {}", id, size)`, with
`.caused_by(err)` to chain.

Propagation is `LOGOS_TRY(auto x, expr)` and `LOGOS_TRY_VOID(expr)`. Memoria adds
`MEMORIA_TRY_CONTEXT(auto x, expr, "while ...", args...)` and
`MEMORIA_TRY_VOID_CONTEXT(expr, "while ...", args...)`, which wrap the error in one more level
of the chain (the new level keeps the cause's code). The API is in `core/error.hpp`; the
temporary adapters for layers that still throw are in `core/error_adapters.hpp`.

`Expected<T>::get()` terminates on an error. It is for places that have proved the value is
present, not a way to ignore errors; review treats an unexplained `.get()` like an unchecked
`throw`.


## What is an error and what terminates

1. **Programming errors terminate.** A broken invariant of a structure the code itself built,
   a precondition the caller violated, unreachable code: `MEMORIA_ASSERT` → `std::terminate()`.
   The tests-rr terminate handler saves the memory-store dump and the stack, so the failure is
   reproducible.
2. **Out of memory terminates**, as in Rust. `std::bad_alloc` is not caught anywhere.
3. **Recoverable failures are `Expected`:** I/O errors; data read from a store or a file that
   fails validation; a store out of space; invalid arguments at an API boundary; a missing
   container or snapshot; a conflict (writer already active).

Data read from a store is validated when it is loaded (block header, sizes, packed-structure
bounds, tree levels), and validation fails as `ErrorCode::CORRUPT_DATA`. After validation the
container code may assert on the same properties, because a failure then is a programming error.
Until a read path has load-time validation, introspection and `check()` run under a scoped mode in
which `MEMORIA_ASSERT` throws `AssertionFailure` instead of terminating; that mode is temporary and
goes away layer by layer as validation lands.

Where validation runs. A store validates a block once, where it enters memory, not on a hit in its
block cache: `validate_loaded_block()` (`profiles/common/metadata.hpp`) checks that the header's
`memory_block_size` is the size the store has for the block and its ID the one it was read by, that
the block type is a known node type, and then the node's own validation (packed structures, the
node header: a leaf at level 0, root metadata only on the root; a branch holds an entry per child in
every stream and no null child ID; a leaf's substreams hold as many entries as their stream). The
SWMR block stores validate on a cache miss (both profiles, through the block cache);
LMDB when a block is read from the database; OLTP once per block and snapshot; the memory
store when it loads a dump. Blocks a writable snapshot made itself are not validated. What joins two
blocks is checked when the B-tree reads a child (`ctr_get_node_child()`: a node of the same
container, one level down, not a root) and the root (`ctr_get_root_node()`).

Inspection opens (`SWMRParams::inspect()`, `inspect_lmdb_store()`) read blocks unvalidated: their
purpose is to show a corrupt node, and introspection validates every node it shows. Their reads stay
under the `AssertionScope` until introspection gets a raw read of its own.

`noexcept` is kept only where nothing below can fail. A function that can return an error returns
`Expected`; one that can only terminate may stay `noexcept`.


## Constructors that can fail

A constructor has no return value, and with `-fno-exceptions` it cannot throw. Two forms are used.

**`create()`, for simple classes.** The constructor is private and cannot fail: it takes the
parts that are already made. A `static Expected<T> create(...)` (or `Expected<SharedPtr<T>>`)
does the fallible work first, then constructs the object from the results.

**An error holder, for stores, snapshots and other objects with long initialization**, where a
part of it needs `this` or `shared_from_this()`:

```
class FileSWMRStore {
    friend struct memoria::Construct;
    FileSWMRStore(Error& err, U8String file, const SWMRParams& params);
public:
    Expected<void> post_init();   // the part that needs shared_from_this()
};

LOGOS_TRY(auto store, make_shared_init<FileSWMRStore>(file, params));
```

- The holder is an `Error`; it is empty when the constructor starts.
- `make_shared_init<T>(args...)` (and `make_unique_init`, `snp_make_shared_init`) constructs `T`
  with the holder; if the holder is set, it releases the object and returns the error, otherwise it
  calls `post_init()` and returns `Expected<SharedPtr<T>>`.
- The holder constructor is private, and `memoria::Construct` is its friend, so the object cannot
  be made without its error being checked.
- In the constructor body, `MEMORIA_CTOR_TRY(err, decl, expr)` and
  `MEMORIA_CTOR_TRY_VOID(err, expr)` store the error in the holder and return.

The constructor returns normally after a failure, so the object's destructor runs, not only the
destructors of the members built so far, as it would after an exception. The destructor must
therefore accept any partial state. Each resource is held by a member that has an empty state
(a file with `fd = -1`, `unique_ptr`, `optional`, a mapping wrapper), so the destructor does not
need to know which step failed.

This replaces the old `MaybeError` / `snp_make_shared_init` protocol, which ended in `do_throw()`
(deleted in 43e9503a8; the stores' constructors throw until the store layer is converted).


## Failed mutations and space

**A failed mutation poisons the snapshot.** When a mutating container operation returns an
error, the writable snapshot becomes FAILED, and the only operation left on it is rollback.
Container code therefore does not need to leave a tree consistent after an error, and nothing
is undone step by step.

**Space is reserved before a mutation.** A mutating operation reserves the blocks it may need in
the worst case (a function of the tree height and the number of streams) before it changes
anything, so out of space is returned before the first change. After the reservation,
`createBlock` and `cloneBlock` do not fail for lack of space. SWMR's budgeted reserve is the
model; it becomes part of the store contract. What is left fallible inside the B-tree code is
reading a block: I/O and `CORRUPT_DATA` from load-time validation.

How it is done (step 3). Every mutation of the container API goes through `ctr_mutate()`
(`bt_c_tools.hpp`): it calls `IStoreBase::reserve_blocks(ctr, blocks, block_size)` with
`ctr_reserve_for_update()`, which is `paths * streams * (3H + 2)` blocks of the root's size for a
tree of height H (an update of a path copies its H nodes, splits each once and adds a root, and a
merge copies a sibling's path), then runs the B-tree operation, and on an error calls
`IStoreBase::mark_failed()` before the error leaves as an exception (the container API still
throws). What reservation means per store:

- SWMR: the pool is refilled until it holds the reserve R plus `blocks * (B + U)` L0 blocks, with
  `blocks` of them at the node's level or above, so the mutation's allocations need no refill.
  The allocations of the allocation map and the BlockMap are paid from R and reserve nothing.
  A mutation of a data container also keeps room for its snapshot's commit, C: an insert into the
  history and into the directory (2H + 1 nodes of each), so a snapshot refused for space commits
  what it did. A mutation that is not a removal (`ctr_mutate()`) keeps the room of removals as
  well, two more of its paths and one more C: a store refused an insert commits, and then a
  removal of a range of that container (`ctr_mutate_freeing()`, through
  `IStoreBase::reserve_blocks_to_free()`, two paths) fits and commits. Copy on write makes a
  removal cost space too; the room is what lets a full store be emptied. Removals from another,
  taller container are not covered. (2026-12-08; tests "stores: a snapshot refused a mutation for
  space commits what it did", "stores: a store refused an insert for space removes".)
  A pool full of extents before it holds the whole reservation leaves the rest to refills during
  the mutation. A refill that fails during a mutation fails the snapshot (`fail_snapshot()`,
  `OUT_OF_SPACE`).
- Memory store: no fixed capacity, blocks come from the heap and out of memory terminates;
  `reserves_space()` is false, and the reservation (with no blocks, and without the root read the
  count needs) only checks that the snapshot is writable and has not failed.
- LMDB: blocks are written by LMDB when they leave the block cache and at commit, so
  `createBlock()` never fails for space. The reservation checks that the map beyond its last used
  page holds the changed blocks and the new ones, twice over for LMDB's own pages; it does not count
  free pages of old transactions, so it errs toward `OUT_OF_SPACE`. `MDB_MAP_FULL` at commit is an
  error of `commit()`, and nothing of the snapshot is stored.
- OLTP (unfinished): the device grows on demand; nothing to reserve yet, as in the memory store.

A batch (`append`, `insert` of many entries) creates leaves as it goes: the reservation covers a
path, and running out of space later fails the snapshot.

Snapshots that outlive their store's `close()` fail their reads with `CONFLICT` ("The store has
been closed"); before 2026-12-08 they read through the detached device (a crash).
`remove_branch("main")` is refused: the store opens and begins on it (before, the removal made the
store unopenable). Container imports (`import_new_ctr_from`, `import_ctr_from`) take a container
of another snapshot of the same store, its tree shared: a snapshot of another store, a container
already present (`import_new_ctr_from`) or open in the snapshot are refused (before, an import
cast the source to a writer's type and crashed, and the checks were inverted).

A commit is past its point of no return once its snapshot is attached as the head: what follows
(a trim pass, the dead-ID list, the placement cache) does not throw, and a trim pass's read error
is a lost hint (before 2026-12-08 such an error rolled back a committed snapshot, giving its blocks
away). A consistency point's header write that fails may still have landed: the rollback
invalidates the slot whenever the header was attempted. If that invalidation fails, the store
takes no writers until it is opened again (`CONFLICT` "The store takes no writers"); readers go
on. A block counter going below zero, or missing for a negative delta, is a programming error
(`panic`); a stored counter of zero or less is `CORRUPT_DATA`.

A store file shorter than its last consistency point's `file_size` does not open
(`CORRUPT_DATA`; before 2026-12-08 it opened, and a growth filled the lost blocks with zeros). A
file size below one allocation-map step is rounded up to one step (it was rounded down to an
empty file), and a `max_file_size` past what bytes can count is no bound (it wrapped). A writer
can't remove its own branch (`CONFLICT`: the committed snapshot brought the branch back on a
reopen). A snapshot a reader opens after it was queued for eviction (`open(id, true)`) stays until
the reader is gone (before, OLTP's next commits gave its blocks away under the reader), and
snapshots loaded at open are reclaimed when removed in the same session.

Loaded data that is not sealed (snapshot superblocks, counter and eviction blocks, nodes) fails
with `CORRUPT_DATA`, not a crash (round 5, 2026-12-08): a superblock's metadata document is
checked as a Writ image before it is read, and its length without wrapping; its block IDs are of
an ID type, a BlockMap root a BlockMap node's; a node's level lies in [0, 64]; a chain of counter
or eviction blocks stays in its slot's area, aligned, each block once, with entries within its
capacity (a size of 0 with the block as its own next looped forever). An ID of no type prints as
`{?type|atoms}` (it panicked inside the error that reported it), and a position read as a block
of another size than the cache holds there is `CORRUPT_DATA` (it panicked). An inspection open
still reads blocks unvalidated, by design.

Arguments are checked before the reservation too: a range removal (`remove(from, to)`,
`remove_from`, `remove_up_to`) out of `[0, size()]`, or ending before it starts, is
`INVALID_ARGUMENT` and leaves the snapshot usable (before 2026-12-08 such a range failed the
snapshot, and `remove_up_to()` past the end or below 0 removed what it found).

**A failing producer fails the batch, not the snapshot.** A batch's producer runs while the batch
is inserted, so what it throws (a value its input buffer refuses, such as a Writ key not of the
container's key type, or its own error) comes after earlier buffers are in the tree. The batch
input (`CtrBatchInputProvider`) catches it and ends the input there: the insertion completes with
what was inserted before, and the tree is consistent. `ctr_insert_batch()` then removes that part
by positions in stream 0 (`ctr_remove_positions()`: entries, or a BTFL container's keys with their
values), not by keys, since a batch's keys may be out of order and a search would not find them,
and rethrows the error past `ctr_mutate()`: the snapshot stays usable, the container as before the
batch. A Multimap's `upsert()` inserts the new entry after the old one and removes the old one
after, so a failing producer leaves the old entry.

A failed snapshot is `is_failed()` (`IROStoreWritableSnapshotCtrOps`): updates and commit are
refused, rollback (`rollback()`, or `drop()` for the memory store) works. SWMR and OLTP use their
`FAILED` state, the memory store and LMDB a flag.


## Order of conversion

Bottom up along the call graph, one layer at a time; a layer is converted completely before the
layer above starts, so no layer catches what a lower layer still throws. The order follows calls,
not directories: the B-tree code reads blocks through the store's block interface (`IStoreBase`:
`getBlock`, `createBlock`, `cloneBlock`, `setRoot`), so that interface is converted together with
the B-tree prototypes, and the store implementations wrap what they still throw at that boundary
until their own turn.

1. core (tools, lib, strings, memory, datatypes, ssrle, writ, flat_map, regexp, types); the graph
   API in `core/graph` is deleted rather than converted. Done.
2. Packed structures, `Result<T>` with them, load-time `validate()`. Done.
3. The store block interface and the B-tree prototypes: `ctr_get_block` and `getBlock` return
   `Expected`, nodes are validated when loaded, the reservation before a mutation, the poisoned
   snapshot. Done, but for the `AssertionScope`: inspection opens read unvalidated blocks, so it
   stays (see "What is an error and what terminates"). The stores implement the interface by
   catching what their internals still throw (`*_legacy` methods).
4. The container types and their APIs; then the store implementations: memory store, SWMR,
   OLTP, LMDB; stores-api; the error holder in the stores' constructors.
5. MBT, introspect, datascope; the temporary adapters and `AssertionScope` are removed.

The runtimes (fibers, reactor, HRPC) do not call the containers or the stores, so they are
converted in parallel with steps 3 and 4. HRPC goes after the reactor. Fibers, the reactor and
HRPC are done and build with `-fno-exceptions`. HRPC's interfaces (`hrpc.hpp`) return
`Expected`; a closed session or channel is `ErrorCode::CLOSED`, a malformed message from the
peer `PARSE_ERROR`, a call that a draining peer did not run `REFUSED` (it may be retried), and a handler's error goes to the caller as a `MemoriaError` response with
its code (`docs/hrpc-transport.md`). One HRPC source is built with exceptions:
`hrpc_impl_handler.cpp`, the TEMPORARY catch that turns the exception of a handler that still
throws into an error response.

Tests may keep exceptions inside the test framework for test assertions.

A layer is done when its library target builds with `-fno-exceptions`; the census counts what
is left, the compiler checks that nothing is. Each layer's change records the throw-site census
before and after (`scripts/throw_census.py`) and a benchmark of its hot paths before and after.
Correctness comes first: a moderate slowdown does not block a layer once its likely cause is
named. It goes on the list below for a later performance round over the whole code base; a
large or unexplained slowdown still blocks.


## Known costs, for the performance round

Measured on a quiet machine, the old and the new build run alternately ten times, one pinned
core (the reactor on four).

- **The B-tree (step 3):** mutations 4 to 6% slower, the memory-store leaf scan 9%, SWMR find
  5%. Each mutation enters through `ctr_mutate()`, two virtual calls into the store before the
  operation (about half of the mutations' cost, measured by removing it); the block handle now
  travels in `Expected<SharedBlockConstPtr>` and is moved again into
  `Expected<TreeNodeConstPtr>` at every tree level and leaf step. The descent already fills
  the node in place (`ctr_get_node_child_into()`); the insert, update and leaf-scan paths do
  not. The SWMR find figure is not explained by this and may be code placement; without a
  profiler or instruction counts the two can't be separated.
- **The reactor's buffered file round trip:** 27% slower when the reactor and its thread-pool
  worker run on different physical cores, equal on one core or on two SMT siblings of one
  core. The work is not more expensive; the worker crosses a threshold at which it parks on
  its futex and is woken from another core. The fix is in the thread pool's handoff (a short
  spin before parking), and it would speed up the old build too.
- **HRPC over TCP (`benchmarks/hrpc_bench`, client and server in one process on four pinned
  cores):** a call round trip 6% slower (10.9 against 10.3 us), a message pushed through a
  channel 8% (1.67 against 1.54 us). The cause is the validation of what the peer sends: every
  received document's image is checked (`logos::writ::check_image()`) before it is read, and the
  records HRPC reads (the request, the response, the session start) are validated. With the
  image check removed the call is 2% slower than before and the channel push the same, so the
  image check is most of it. It is the price of not trusting the peer; a cheaper check of
  small messages, or one pass that checks and reads, would win it back.
