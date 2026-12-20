# Working on Memoria

The entry point for anyone, human or agent, about to change Memoria. It says what you must
know before the first command and points at the documents that hold the detail. The idea
the code follows is in [docs/code-idea.md](docs/code-idea.md): knowledge about the code
lives in the machine; ask a tool before reading code.

## Before the first command

**The toolchain is GCC 16.2 with `-std=c++26 -freflection`**, from `MEMORIA_GCC_ROOT`, and
CMake 4 (the system CMake 3.28 does not know C++26). Writ comes from a Logos build
(`-DLogosWrit_DIR=<logos-build>`), any version from the minimum in
[cmake/LogosWrit.cmake](cmake/LogosWrit.cmake) on.
- A newer Logos feature is used behind a probe (a Logos feature macro or a
  requires-expression), not by raising the minimum.
- `scripts/check-logos-minimum.sh <logos-repo> <dir>` builds and tests Memoria against the
  minimum.

Details: [README.md](README.md), "Build and Run".

**In a configured build directory, run `ninja` and nothing else.** It reruns the right CMake
itself, and the test globs pick up new files (`CONFIGURE_DEPENDS`). A `cmake .` with
another CMake rewrites the cache and breaks the directory. If a reconfigure is really
needed, use the CMake recorded in the cache (`CMAKE_COMMAND` in `CMakeCache.txt`) with the
same `MEMORIA_GCC_ROOT`.

| Directory | Use |
|---|---|
| `build/dev` | everyday work and tests: `-O2 -g`, assertions and packed checks on |
| `build/release` | benchmarks and instruction counts: `-O3`, `NDEBUG`, no tests |
| `build/asan`, `build/tsan` | memory and thread checks |

**Never edit sources while a build runs, and never run two builds of one directory.** A
translation unit that started before the edit finishes with a newer mtime and the old
content; ninja then keeps it, and objects disagree on a class's layout (silent ODR
violations; they look like code bugs, e.g. segfaults). If it happened: `touch` the edited
headers and rebuild.

## Tests

```
cd build/dev && ninja && ctest -j16 --timeout 900
ctest -L golden          # one label (`ctest --print-labels`): unit, model, proto, packed, rides, golden, ...
ctest -R <regex>         # the change's own tests first
```

Run the change's own tests first, then the full suite before a commit. The `proto` tests
are the slow ones.

Tests keep their files in `TMPDIR`, which ctest sets to `MEMORIA_TEST_TMPDIR` (a CMake cache
variable, `/dev/shm` by default: the stores' `fdatasync` and FUA writes cost no disk
flushes there). `MEMORIA_TEST_TMPDIR=<dir> ctest ...` runs them elsewhere, e.g. on a real
disk.

Tests that need a raw partition (`[partition]`) use `MEMORIA_TEST_PARTITION` (a CMake cache
variable; default `/dev/disk/by-partlabel/memoria-raw-1` when it exists) and overwrite it;
they skip without one. Benchmarks take `memoria-raw-2` and `-3`.

**Golden snapshots** ([tests/golden](tests/golden/README.md)) hold type hashes, node
layouts, the factory's `describe` output, the rides' lowering and MBT's outputs. A diff in
them is a change of something on disk or generated: check that it is intended, then
`cmake --build --preset dev --target golden-update` and commit the snapshots with the change.

## Asking the code

| Question | Tool |
|---|---|
| why an instance or header exists | `build/<preset>/mbt-explicit/mbt --explain <file>` |
| what a container is made of | `tests/golden/describe.txt`, `rides.txt`, `layouts.txt` |
| what is in a store | `tools/datascope` (SQL; also an MCP server, docs/datascope-design.md) |
| what a read costs | `scripts/perf-probe.sh` on a `build/release` benchmark (`benchmarks/`; perf's instruction counter around the query), `valgrind --tool=callgrind` for where they go; count instructions, not wall time |

## The solutions knowledge base

`kb/` holds entries by problem: how to use Memoria for it, and when not to
([docs/solutions-kb-design.md](docs/solutions-kb-design.md)). An entry names the code it
relies on by anchors, `// kb-anchor: area.component.thing` before a declaration. The tool is
`build/dev/tools/kb/kb`:

```
kb check                 # also ctest -L kb
kb who FILE:LINE         # which entries describe the code here
kb diff ID; kb stamp ID  # an entry made stale by a change: see what changed, review, stamp
kb new ID                # a new entry's skeleton
```

A change that makes an entry stale (K4) reviews and stamps it in the same commit.

## Rules of the code

- **Errors**: recoverable failures are `Expected<T>`; programming errors terminate. No new
  exceptions. [docs/error-model.md](docs/error-model.md).
- **Design first.** A new concept or a change of a contract starts as a document in `docs/`
  with a status and a date. The bar is Boost.Hana: a minimal complete definition, laws,
  derived operations, a law suite on every model ([docs/ctr-api-design.md](docs/ctr-api-design.md)).
- **Diagnostics are part of the API**: a misuse fails with a message in the user's terms
  (`static_assert` with a computed message, `= delete("...")`, a named concept), and the
  message has a test.
- **Costs are stated**: a change on a hot path gives instruction counts before and after,
  from a named probe ([docs/packed-performance.md](docs/packed-performance.md)).
- **C++26 zeroes partly uninitialized locals** (erroneous behaviour, P2795): a local with
  deliberately unwritten members costs a `memset`. Use `[[indeterminate]]` or construct in
  place (docs/packed-performance.md 5.14).
- Stage files by name; do not commit files you did not create or change.

## Documents

| Area | Document |
|---|---|
| the idea of the code | [docs/code-idea.md](docs/code-idea.md) |
| the solutions knowledge base | [docs/solutions-kb-design.md](docs/solutions-kb-design.md) |
| container API | [docs/ctr-api-design.md](docs/ctr-api-design.md) |
| profiles, factories, MBT | [docs/metaprogramming-design.md](docs/metaprogramming-design.md) |
| walks over trees | [docs/btfl-rides-design.md](docs/btfl-rides-design.md) |
| packed structures, read path | [docs/packed-performance.md](docs/packed-performance.md), [docs/performance-round.md](docs/performance-round.md) |
| errors | [docs/error-model.md](docs/error-model.md) |
| stores | [docs/raw-device-design.md](docs/raw-device-design.md) (raw partitions, TRIM), [docs/swmr-file-growth-design.md](docs/swmr-file-growth-design.md), [docs/allocation-pool.md](docs/allocation-pool.md), [docs/datascope-design.md](docs/datascope-design.md), [docs/memory-store-image.md](docs/memory-store-image.md) (the memory store's file, its checksum), [docs/descriptorless-descent.md](docs/descriptorless-descent.md) (draft, deferred), [docs/writer-block-state.md](docs/writer-block-state.md) (a writer's per-block state by position) |
| memory, reactor, fibers | [docs/memory-design.md](docs/memory-design.md), [docs/reactor-queues.md](docs/reactor-queues.md), [docs/fibers-design.md](docs/fibers-design.md) |
| msqld on many cores | [docs/msqld-parallelism-design.md](docs/msqld-parallelism-design.md) (draft: workers, the writer's queue, the balancer) |
| msqld's databases | [docs/msqld-databases-design.md](docs/msqld-databases-design.md) (`--data DIR`, CREATE / DROP / ALTER DATABASE) |
| msqld's concurrent transactions | [docs/msqld-concurrency-design.md](docs/msqld-concurrency-design.md) (draft: CC1 built, a COMMIT never waits for another session's transaction; CC2 built, the waits-for graph; CC4 built, a locking SELECT and pg_advisory_xact_lock take the writer, no row locks; CC8 built, the memory store's readers do not wait; CC3, isolation levels, cancelled) |
| msqld's cluster | [docs/msqld-cluster-design.md](docs/msqld-cluster-design.md) (built CL1–CL8: the system database, roles across databases, two-phase commit, pg_hba.conf, predefined roles, a directory made before migrated) |
| a statement's memory | [docs/sql-work-mem.md](docs/sql-work-mem.md) (work_mem: strings released per row, spills) |
| a session's store | [docs/session-store-design.md](docs/session-store-design.md) (approved: temporary relations and, SS6, spills in a per-session OLTP store; cursors as fibers) |
| extensions, pg_trgm, full text search, partitions | [docs/sql-fts-extensions-design.md](docs/sql-fts-extensions-design.md) (draft: CREATE EXTENSION turns a built-in on; pg_trgm and FTS ported from PostgreSQL 19; PARTITION BY a no-op) |
| pg-boss on msqld | [docs/sql-pgboss-design.md](docs/sql-pgboss-design.md) (draft: column definition lists, json_to_record, sha224, bit types, INCLUDE, REINDEX, pg_stat views; pg-boss end to end) |
| pg_dump on msqld | [docs/sql-pg-dump-design.md](docs/sql-pg-dump-design.md) (built: pg_dump 17+, pg_restore, pg_dumpall; int2vector and oidvector; a public type qualified off the search path) |
| a sort under a LIMIT | [docs/sql-top-n.md](docs/sql-top-n.md) (top-N: LIMIT + OFFSET rows kept) |
| foreign keys | [docs/sql-foreign-keys-design.md](docs/sql-foreign-keys-design.md) (FK1 built: checks at the statement's end, objects by RID and attnum) |
| user functions | [docs/sql-functions-design.md](docs/sql-functions-design.md) (F1 built: SQL functions and procedures, CALL; F2: PL/pgSQL and DO; F3: C++ functions linked into msqld, `MEMORIA_SQL_FUNCTION`; F4: EXCEPTION blocks, savepoints on OLTP by an undo log; F5: triggers, INSTEAD OF on views; F6: PL/pgSQL cursors, COMMIT/ROLLBACK in procedures; F7: polymorphic types, VARIADIC) |
| a query's rows streamed | [docs/sql-streaming-results.md](docs/sql-streaming-results.md) (`Statement::stream`, msqld's Query and Execute) |
| msqld's cache budget | [docs/msqld-cache-budget-design.md](docs/msqld-cache-budget-design.md) (B1: one `--cache-budget` divided among the stores by their device reads) |
| network | [docs/hrpc-transport.md](docs/hrpc-transport.md), [docs/hrpc-quic.md](docs/hrpc-quic.md), [docs/http-design.md](docs/http-design.md) |
