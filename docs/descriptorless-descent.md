# A descent without block handles

Status: DRAFT, deferred; not implemented. The store layer is to be reworked first
(a per-operation epoch against eviction, pins only for what outlives an operation, a
MemStore of its own beside SWMR/OLTP); sections 4–5's `Addresses`/`Handles` capability
is to be rewritten on that model when the work resumes. The cost of a block handle, where a descent takes one,
what a borrowed node needs to be safe in each store, a staged plan and the expected gain.
The numbers are callgrind instruction counts of the `Map<BigInt, BigInt>` point-find probe
(docs/packed-performance.md 5.9: 4000 finds, `find` + `is_found` + `current_value`,
memory CoW store, release build) after 5.11 (the container keeps its root node).

## 1. What a handle costs

A node read from the store is a `CowSharedBlockPtr`: a pointer to a `PageShared`
descriptor that names the block. In the memory CoW store
(`stores/include/memoria/store/memory_cow/common/snapshot_base_cow.hpp`):

- `getBlock()` is virtual and wraps `get_block_legacy()` in `catch_as_error()`;
- `findBlock()` turns the id into the block's address (the id *is* the address,
  `IDValueHolderH::from_id()`), constructs a descriptor from the snapshot's
  `shared_pool_`, sets its mutable flag (the block's snapshot id against the snapshot's,
  a 32-byte compare) and raises the block's count (`ref_block()`, an atomic add: blocks
  are shared by snapshots on several threads);
- the handle's last release calls `releaseBlock()`: the atomic count down (the block is
  freed with its subtree's counts at zero) and the descriptor back to the pool.

| part, a read | instructions |
|---|---|
| `get_block_legacy()` (`findBlock()` inlined) | 63 |
| `getBlock()`, the virtual call and the adapter | 12 |
| `releaseBlock()` | 27 |
| `~expected()` | 6 |
| a read, the store's part | about 108 |

`ctr_get_node_child_into()` adds 86 of its own (the child's id read, the checks that join
two blocks: this container's, one level down, not a root; the handle moved into place).
Those checks stay whatever the handle is.

## 2. How many reads a point find does

With the root kept (5.11) a find reads every level below the root once:

| entries | height | reads a find | the store's part | of the find |
|---|---|---|---|---|
| 20K | 2 | 1 (the leaf) | 108 | 3602 |
| 1M | 3 | 2 (a branch, the leaf) | 216 | 4759 |

The leaf's handle is kept: the find returns an iterator, and the iterator holds its
path. So a descent without handles saves, on today's trees, **nothing at 20K entries and
about 110 instructions (2.3%) at 1M**: one branch level. Each further level of height
(about 100x the entries for 8-byte keys) adds one more saved read. This bounds the whole
design for iterator-returning reads; section 6 is where more is possible.

## 3. What handles do today

A handle does three jobs, and a replacement has to say who does each:

1. **Lifetime.** The block's count keeps it allocated while a handle exists. An iterator
   whose path holds handles stays memory-safe after a mutation of its snapshot frees the
   nodes it holds (a removal in a writable snapshot unrefs them; the handles hold them).
   Iterators are not versioned (`bt_iterator.hpp` has no mutation counter): the handles
   are the only thing that makes a stale iterator safe.
2. **Mutability.** The descriptor's `mutable_` flag says whether the block belongs to
   this snapshot and may be changed in place; `as_mutable()` checks it.
3. **Translation.** In stores where an id is not an address, the descriptor is the
   cache entry the id resolved to, and its count pins it against eviction.

| store | id → block | a block's lifetime without a handle |
|---|---|---|
| memory CoW | the id is the address | while a node above it is held and its snapshot does not change it |
| LMDB, read-only | a cache (`block_shared_cache_`) over the map; validated once, on entering the cache | the map's pages live as long as the transaction, but a block not in the cache is unvalidated |
| LMDB, writable | a cache of `malloc`'d copies | the transaction |
| SWMR, OLTP | `resolve_block()`: a cache over the file | none: an entry can be evicted when nothing holds it |

## 4. The invariant that makes a borrow safe

> A node reached from a held node, by child ids, in a snapshot that has not changed since
> the held node was taken, is allocated and unchanged.

It holds in the memory CoW store. A committed snapshot is immutable, and its root holds
the counts of everything below it. A writable snapshot is changed only by its own
container operations, on one thread. A parent's reference is one of its child's counts.
So the container's kept root (5.11) holds every node of the tree until a mutation of the
same snapshot. A mutation can then free a removed node or change a mutable one in place.

It does not hold in SWMR or OLTP, where eviction is not tied to reachability. LMDB's
read-only snapshot meets the lifetime half, but not the validation half.

So a borrow is a **store capability**, not a property of the profile. `CowProfile` is
used by the memory store and by the file stores alike.

## 5. Design

### 5.1. Store capability

`IStoreBase` gains a query, read once when a container attaches to its store and kept in
`CtrCore` next to `root_node_`:

```cpp
enum class BlockAddressing: uint8_t {
    Handles,    // a read goes through getBlock(); the handle is the lifetime
    Addresses,  // the id is the block's address; section 4's invariant holds
};
virtual BlockAddressing block_addressing() const noexcept { return BlockAddressing::Handles; }
```

Only the memory CoW snapshots return `Addresses`. Every other store keeps today's path,
unchanged. Its handles are needed there.

### 5.2. A borrowed node

```cpp
// A node read without a handle. Valid within one container operation, under the
// container's kept root, before any mutation of its snapshot (section 4). Never stored
// in an iterator, never carried across ctr_mutate().
template <typename BlockT>
class NodeBorrow {
    const BlockT* block_;
#ifndef NDEBUG
    const CtrCore* ctr_; uint64_t epoch_;   // the snapshot's mutation epoch when taken
#endif
public:
    const BlockT* operator->() const;       // asserts the epoch is unchanged
    const BlockID& id() const;
};
```

- **Child.** `ctr_borrow_child(const NodeBorrow&, idx) -> Expected<NodeBorrow>` reads the
  child's id and casts it (`from_id()`, inline, no call). It runs the same join checks as
  `ctr_get_node_child_into()`: present, this container's, one level down, not a root.
  Those checks are what load-time validation leaves to the reader. The memory store
  builds its blocks in-process, so nothing else is skipped.
- **Mutable flag.** Not part of a borrow. A borrow is read-only, and a handle made from
  it (5.3) computes the flag as `findBlock()` does today.
- **Debug epoch.** `CtrCore` gets a counter that `ctr_mutate()` raises on entry (one
  increment a mutation). A borrow asserts it unchanged on every dereference. This is
  how a borrow that outlived its operation is caught, together with the ASan runs of
  the model tests.

### 5.3. Making a handle from a borrow

What escapes the operation, such as the leaf of a returned iterator, becomes a handle:
`store().handle_of(const BlockType*)`. It is a virtual call, but a cheap one: no id
resolution, the descriptor from the pool, the count raised. It costs the same as today's
read minus the wrapper (about 90). It is taken once per escaping node, not per level.

### 5.4. The walker

`CompiledWalker` keeps a `TreePathT` and writes a handle per level (`set_path()`,
`run_into()`). With `Addresses` it walks with a fixed array of borrows instead (the
height is at most 32, as `BlockIterState::MaxPendingLevels`). At the end it hands over:

- the leaf as a handle (5.3), always;
- the root as the container's kept handle, copied (a non-atomic descriptor count);
- the branches as **pending levels**, below.

With `Handles` the walker is today's, through the same interface. The choice is a
runtime branch per ride on a flag the container already holds, not per level.

### 5.5. Pending branch levels in `BlockIterState`

The ride's chosen indexes are kept already: 5.10's `chosen_[]` holds them for the
pending prefix. They name the branch levels as well. Between the root and the leaf, the
state holds no handles, only these indexes, and fills the levels when they are needed:

- a non-const `path()` (every mutation and every move takes it) resolves them first,
  as it resolves the prefix now: from the root, a child by index per level, no search;
- moves that need a parent (to a sibling leaf) go through `path()`, so a scan pays once
  per ride, on its first leaf change, not per leaf;
- `iter_check_prefix` gets a sibling in debug, `iter_check_pending_path`, which checks
  that the resolved levels lead to the held leaf.

A stale iterator is no worse than now. It holds handles to the root and the leaf. A
mutation that changed the tree in between makes the resolution find another child, and
the debug check catches that. A release iterator resolves the levels of the new tree:
the same "a stale iterator reads a changed tree" that a held, mutable path gives today.

### 5.6. Reads that return no iterator

`Map::with_value()`, `ctr::get`, a `values_chunk` at a key and a `contains` need the
leaf only while the call runs. With `Addresses` they descend on borrows to the leaf,
read the value and return. There is no handle, no state from the pool and no path. This
is the only case where the leaf's read is saved as well. It is also the case where the
5.9 table's state and path costs (the state from its pool, `finish_ride()`, the path)
drop out.

## 6. Expected gain

| read | 20K | 1M | each further level |
|---|---|---|---|
| `find` returning an iterator (5.4, 5.5) | about 15 (the wrapper on the leaf) | about 125 | about 110 |
| a value read without an iterator (5.6) | to be measured: the leaf's 108 plus the state and the path (a few hundred by 5.9's table) | the above plus 110 | about 110 |

These are estimates from section 1's parts, not measurements. Stage 0 measures the
second row before anything is built.

## 7. Risks

- **A borrow that outlives its operation.** This is a use-after-free in release builds,
  not an exception. It is mitigated by the debug epoch (5.2), by `NodeBorrow` being
  non-storable (no default constructor, not a member of an iterator; a `static_assert`
  in `BlockIterState`), and by the model tests under ASan.
- **Two walkers.** Two paths through the rides make two places to keep correct. The
  `Handles` path must stay tested; the fault-injection store (`tests/proto/test_store.hpp`)
  is a `Handles` store, so the fault tests keep covering it. The proto tests need a run
  with an `Addresses` test store too.
- **Failure accounting.** A borrowed read cannot fail in the store; only the join checks
  can (CORRUPT_DATA). The fault test that counts reads (5.11) counts handle reads only.
  It keeps its meaning for `Handles` stores, which is where read faults happen.

## 8. Alternatives considered

- **A cheaper handle for everyone.** The atomic count is needed because blocks are
  shared across threads, and the pool descriptor is what carries the mutable flag and
  the cache entry. Making both optional per store is this design's capability again,
  only spread over every handle.
- **Pointer swizzling** (child addresses written into branch nodes in memory, as LeanStore
  does). It is the answer for a caching file store, where translation is the cost and a
  borrow saves nothing. It belongs to the SWMR-on-AIO store's design (roadmap), not here.
- **Leaving the store alone.** The `find` row of section 6 is 0–3% at today's heights.

## 9. Plan

0. **Measure** a value read without an iterator: a probe of `with_value()` (or a direct
   `ctr_ride_root` + leaf read) against `find` + `current_value`. This decides 1.
1. **Borrowed value reads** (5.1, 5.2, 5.6) for `Addresses` stores: the capability, the
   borrow with its debug epoch, a descent to the leaf, and `with_value()` / `ctr::get`
   on it. This is self-contained: no iterator, the walker unchanged.
2. **Pending branch levels** (5.5): useful with `Handles` stores too, because they make
   fewer reads. It reuses `chosen_[]`.
3. **The walker on borrows** (5.3, 5.4). It is the last step, since its gain is the
   smallest (section 2).

Recommendation: do stage 0. Do stage 1 only if value reads without iterators save
hundreds of instructions, and only where a caller uses them. Stages 2 and 3 are worth
little at today's heights and should wait for the stores where reads cost more.
