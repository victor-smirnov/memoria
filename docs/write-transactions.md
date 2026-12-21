# Write transactions as lambdas

Status: accepted 2026-12-10 (the user: «Пишущая транзакция должна выполняться в лямбде,
которая и вызовет commit() если всё хорошо, или rollback — если плохо. Лямбда может получать
TxnCtx … Наружу prepare/commit/rollback видны быть не должны.»). Scope decided the same day:
all stores (SWMR, OLTP, LMDB, memory); interactive SQL transactions and crash tests go
through an internal handle; the memory store's snapshot is split («Да, разделяй снапшот,
делай WT1»). WT1 done 2026-12-10; WT2–WT4 done 2026-12-10 (see "Plan, as done").

## Why

A writable snapshot today is an object the user holds: `begin()` / `branch_from()` /
`branch()` return it, and the user calls `prepare()`, `commit()`, `rollback()` on it. Every
defect class below comes from the handle outliving, or being shared beyond, the code that
writes through it:

- M-R19 (docs/memoria-review.md): a container mutation suspended on one fiber while another
  fiber commits or rolls back the same writer. The state is ACTIVE for both, so the store
  cannot tell the commit's own work from a foreign mutation. M-R19 refuses a second
  prepare/commit/rollback and mutations in other states; the ACTIVE overlap stays open.
- M-R17: the memory store's `store()` with `wait 0` hangs when the calling thread holds an
  active snapshot; an OLTP writer kept after its commit as a reader is not counted in use.
- 2026-11-30 (swmr writer mutex): a writer committed on another thread unlocked a mutex the
  thread did not own.

If the writable snapshot exists only for the duration of a call, and the call itself commits
or rolls back when the user's code returns, none of these can be expressed.

## The public API

```c++
// SWMR, OLTP, LMDB (IBasicSWMRStore and its derived interfaces)
template <typename Fn> auto write(Fn&& fn);                       // the main branch
template <typename Fn> auto write(U8StringView branch, Fn&& fn);  // ISWMRStore only
template <typename Fn> auto write_branch_from(U8StringView source, U8StringView new_branch, Fn&& fn);
template <typename Fn> auto write_branch_from(const SnapshotID& source, U8StringView new_branch, Fn&& fn);

// Memory store: a child of a committed snapshot
template <typename Fn> auto IMemorySnapshot::write(Fn&& fn);
template <typename Fn> auto IMemoryStore::write(Fn&& fn);         // = master()->write(fn)
```

`fn` is called once, on the calling fiber, as `fn(TxnCtx<Profile>& ctx)`. Its result decides
the transaction:

| `fn` | the transaction | `write()` returns |
|---|---|---|
| returns `void` or a value `R` | committed | `Expected<R>` with the value |
| returns `Expected<R>` with a value | committed | that value |
| returns `Expected<R>` with an error | rolled back | the error |
| throws | rolled back | rethrows the exception unchanged |
| calls `ctx.abort(error)` and returns | rolled back | the error |

A commit that fails returns its error (the store's rules for a failed commit apply as now:
docs/store-spec.md). `write()` returns `Expected` because a commit can fail recoverably
(OUT_OF_SPACE, CONFLICT); it does not convert the user's exceptions (docs/error-model.md: no
new exceptions, and none swallowed).

The non-template entry is one virtual per store, `do_write(FnRef<Expected<void>(TxnCtx&)>)`;
the template wrappers carry `R` through a local `Optional<R>`.

### TxnCtx

`TxnCtx<Profile>` is a reference type made by `write()` and valid until `fn` returns. It is
not copyable or movable (`= delete("a transaction context lives in its write() call")`).

- The container operations of a writable snapshot: `create`, `find`, `drop_ctr`,
  `clone_ctr`, `import_ctr_from`, `import_new_ctr_from`, `container_names`, `check`; the free
  functions `create<CtrName>(ctx, ...)`, `find<CtrName>(ctx, ...)`,
  `find_or_create<CtrName>(ctx, ...)` take it (namespace-scope templates: they are found
  qualified, `memoria::create(ctx, ...)`, as well as by ADL).
- `inspect_blocks(ctr)`: the transaction's blocks, a cursor valid within it (SWMR, memory).
- `operator->` returns the context itself, so code written for snapshot pointers
  (`snp->drop_ctr(id)`) takes it.
- `snapshot_id()`: the ID the transaction commits as.
- `set_consistency_point(ConsistencyPoint)`: applied at the commit (default AUTO). SWMR,
  OLTP.
- `set_transient(bool)`, `remove_snapshot(id)`, `remove_branch(name)`: SWMR.
- Memory store: `set_metadata(text)`; `set_as_master()`, `set_as_branch(name)`: applied
  atomically with the commit.
- `abort(Error)`: the transaction is rolled back when `fn` returns, and `write()` returns the
  error. Further mutations in it are refused.
- `is_failed()`: a mutation failed (docs/error-model.md, "Failed mutations and space"); the
  commit will be refused, `fn` should return.

Nothing in `TxnCtx` commits, prepares or rolls back.

## Laws

Every store models them; the law suite runs on each (tests/unit/write_txn_law_test.cpp).

- **W1 atomicity.** After `write(fn)` returns a value, a reader opened afterwards sees all of
  `fn`'s changes; after it returns an error or throws, none: the head (each branch head)
  equals what it was before the call.
- **W2 confinement.** A container handle or a reference obtained through `ctx` and used after
  `write()` returned is refused with CONFLICT ("the transaction ... has ended"), never
  applied. (M-R19 made mutations of a non-ACTIVE snapshot refuse; W2 is that rule made
  part of the contract.)
- **W3 one fiber.** A mutation of the transaction from a fiber other than the one running
  `fn` is refused with CONFLICT. (The writer records its fiber at `write()`; this closes the
  M-R19 open item: no foreign fiber's mutation can overlap the commit, and the commit runs
  only after `fn` returned on its own fiber.)
- **W4 no nesting.** A `write()` on the same SWMR/OLTP/LMDB store from inside `fn` (same
  fiber) is refused with CONFLICT, not deadlocked. On the memory store, where writers are
  concurrent, a nested `write()` of another snapshot is allowed; `store()` and `pack()` from
  inside `fn` on the same thread are refused with CONFLICT (the M-R17 hang).
- **W5 result.** `write()` returns what `fn` returned (the table above); the commit happens
  iff the result is a value.
- **W6 single writer** (SWMR, OLTP): `write()` on another fiber while one runs waits for it,
  as `begin()` does; on a store closed meanwhile it returns the store's error. LMDB's writer
  lock belongs to the thread: a second `write()` on the same thread, on any fiber, is refused
  with CONFLICT (W4), and one on another thread waits.

## Internal handle

`memoria::store::internal` (stores/include/memoria/store/internal/writer.hpp, not in
stores-api) gives explicit `begin`, `branch`, `branch_from`, `prepare`, `commit`, `rollback`
for code that needs them. They go through `WriterAccess` (stores-api, txn_ctx.hpp), the one
class the interfaces let call their writers' commit and rollback after WT4:

- the SQL engine (dsl-engine/sql/lib/storage.cpp): an interactive BEGIN…COMMIT spans
  messages; a savepoint is a committed snapshot and a branch from it;
- the crash and recovery tests: a prepared, uncommitted writer (swmr_crash_test.cpp,
  cow_blockmap_test.cpp);
- the tests of the writer's own state machine, which the public API no longer exposes:
  swmr_misuse_test.cpp (prepare twice, a commit after close(), a writer kept across
  close()), a commit and a rollback on two fibers (swmr_readahead_test.cpp), a rollback's own
  failure (swmr_io_error_test.cpp: write() does not report it over the commit's error), a
  writer dropped without an end (lmdb_store_model_test.cpp); the laws of write() itself are
  write_txn_law_test.cpp's;
- fixtures that hold a writer across test steps (the reactor and proto fixtures,
  tests/model/model_support.hpp);
- the store's own tools (datascope, copy_to).

The handle keeps W2 and W3 (fiber recorded at begin) but not W1's scoping: its owner commits
or rolls back. `adopt(writer)` (2026-12-14, the SQL engine's producer fibers,
docs/session-store-design.md 7.3.3) makes the current fiber the writer's owner: W3 then
refuses the fiber it was taken from. The fibers it moves between must not mutate it at once. It is reached by an include outside stores-api and a function taking the
public store pointer; user code is not expected to name it.

## Diagnostics

The removed members stay as deleted non-virtual overloads on the public interfaces with a
message, and each message has a compile-fail test (tests/write_txn, `ctest -R
write_txn.errors`; `write_txn.errors.none` compiles the uses that are the way):

- `begin()`, `branch_from()`, `IMemorySnapshot::branch()`: "a write transaction is a lambda:
  store->write([&](auto& ctx) { ... })".
- `commit()`, `prepare()`, `rollback()` on a snapshot: "a write transaction commits when its
  write() lambda returns a value, and rolls back on an error, ctx.abort() or an exception".
- A copy of the context: "a transaction context lives in its write() call".

## Costs

W3 adds a comparison of the current fiber with the writer's to the mutation check
(`check_updates_allowed_legacy`, once per block cloned or created; `reserve_blocks`, once per
mutation). `write()` adds one indirect call per transaction.

Measured with WT1 (build/release, callgrind, the check on and off; 200 commits of 100 random
upserts into Map<BigInt, BigInt>):

| probe | without W3 | with W3 | per upsert |
|---|---|---|---|
| `memory_commit_bench 100000 200 100`, `run_commits` | 291,340,427 | 292,387,018 | +52 (+0.36%) |
| `swmr_io_bench commit cow <shm> 200 100 no mb=256`, `run_commits` | 390,186,379 | 391,430,005 | +62 (+0.32%) |

The check reads the thread's id and the running fiber's (a thread-local scheduler); it runs
per mutation and per block cloned or created.

## Plan

1. **WT1.** `TxnCtx`, `write()` on every store next to the old API; the internal handle;
   the law suite W1–W6.
2. **WT2.** The SQL engine, datascope and the stores' tools on the internal handle; kb
   examples, examples and benchmarks on `write()`; kb entries reviewed and stamped.
3. **WT3.** The tests on `write()`, the stores' mechanics included (the user, 2026-12-10:
   «Тесты механики тоже переводи на write()»); the internal handle only where a writer is
   kept prepared and uncommitted (the crash tests). Tests that pin the old API are rewritten
   (no API contract yet, 2026-12-10).
4. **WT4.** `begin`, `branch_from`, `branch`, `prepare`, `commit`, `rollback` leave the
   public interfaces; the deleted overloads and their diagnostics tests.

## The memory store's snapshots

`IMemorySnapshot` is a committed snapshot, read: its containers are const (as an SWMR
reader's), and it has the history operations (`parent`, `set_as_master`, `set_as_branch`,
`drop`, `memory_stat`, `inspect_blocks`) and `write(fn)`. `IMemoryWritableSnapshot` is the
writer, an active child: the writable container operations, `set_snapshot_metadata`,
`lock_data_for_import`, `copy_ctr_from`, `rollback` (its drop; refused for a committed
snapshot). Done in WT1: `master()`, `find()`, `find_branch()`, `parent()` return the read
type; `branch()` (WT1-WT3 only) returned the writer.

## Plan, as done

- WT2–WT4 went as one change: the interfaces flipped first, and every use was converted
  with the compiler's errors as the list. Examples, kb examples and benchmarks write through
  `write()`; kb entries versioned-kv, embedded-ordered-store and embedded-sql reviewed and
  stamped (anchors `store.memory.write`, `store.memory.snapshot_write`, `store.swmr.write`).
- `IOLTPStore::modify(fn)` is gone: it was a lambda writer that gave the lambda the writer
  pointer (and let it commit itself); `write(fn)` is that, with the laws.
- Tests are on `write()`; the internal handle stays where the list in "Internal handle"
  says. A test of the old misuse ("a container used after its snapshot's commit") is a
  test of the internal handle now, since W2 keeps the same refusal for it.
- What a test's begin-probe returned changed: a writer that can't begin is write()'s error,
  not an exception (e.g. the store refusing writers after a failed barrier).
