```writ
{
  id: "embedded-ordered-store",
  title: "An embedded, persistent store of ordered containers",
  status: "partial",
  reviewed: "2026-12-10",

  problem: "Keep ordered maps and other containers in a file inside a C++ process, durable across crashes, with snapshots that readers keep while one writer goes on.",
  forces: ["durability across a crash", "one writer, many readers", "snapshots and branches on disk", "data larger than memory"],

  use_when: [
    "the data are Memoria containers, and they must survive the process",
    "one writer at a time is enough, and readers must not block it",
    "snapshots and named branches must persist, not only the current state"
  ],
  avoid_when: [
    { if: "a production system needs it today",
      instead: "SQLite, LMDB or RocksDB",
      because: "the SWMR store is being debugged; its file format may change between versions" },
    { if: "several writers change the data at once",
      instead: "RocksDB, or PostgreSQL",
      because: "the store has one writer at a time by design" },
    { if: "the data are queried with SQL",
      instead: "kb/embedded-sql.md (its tables are containers of a memory store), or SQLite",
      because: "the SWMR store's containers have a C++ API; the SQL engine runs over the memory store, not over this one yet" },
    { if: "every commit must be durable on its own at a low latency",
      instead: "a store with a write-ahead log (SQLite in WAL mode, RocksDB)",
      because: "a commit is durable only at a consistency point; making one on every commit writes a superblock and syncs each time" }
  ],
  alternatives: [
    { name: "LMDB", try_first_if: "a single current state and key-value access are enough",
      fails_when: "snapshots or branches must persist, or values are Memoria containers" },
    { name: "RocksDB", try_first_if: "the load is write-heavy, from several writers",
      fails_when: "readers need whole versions of structured containers" }
  ],

  anchors: {
    "store.swmr.create": "7262f2860854d63a",
    "store.swmr.open": "9193c065bf032ee2",
    "store.swmr.write": "285b07e4f99030d5",
    "store.swmr.needs_recovery": "bb7c7d376ac77fb8",
    "store.common.consistency_point": "c4d09590af74fc17",
    "tests.swmr.killed_writer": "f8fe4775bdf18177"
  },
  stamped_at: "51d37406d",
  docs: ["docs/allocation-pool.md"],
  examples: ["kb/examples/embedded-ordered-store/file_store.cpp"],
  related: ["versioned-kv", "store-introspection", "embedded-sql"]
}
```

# An embedded, persistent store of ordered containers

The SWMR store (single writer, multiple readers) keeps copy-on-write B+trees in one file.
`create_swmr_store(path, SWMRParams(size_mb))` makes the file, `open_swmr_store(path)` opens
it. A write is a transaction in a lambda, `store->write([&](auto& ctx) { ... })` (one at a
time): it commits when the lambda returns a value and rolls back when it returns an error or
throws (docs/write-transactions.md). `open()` is a read-only snapshot of the last commit;
`write(branch, fn)`, `open(branch)` and `write_branch_from(source, name, fn)` do the same on
named branches.

## How

The example `kb/examples/embedded-ordered-store/file_store.cpp` runs as a test: it fills a
`Map<Varchar, Varchar>` in a write transaction committed with `ConsistencyPoint::YES`
(`ctx.set_consistency_point()`), closes the store, opens it again and reads.

**Durability.** A commit is durable when it, or a later commit on any branch, made a
consistency point: a transaction with `ConsistencyPoint::YES` or `FULL` always makes one; `AUTO` (the
default) makes one by thresholds of time, number of snapshots and allocated space; `NO`
never. After a crash the store opens at its last consistency point (`needs_recovery()` is
true, and a writable open rebuilds the block counters). This is what the test of a killed
writer checks (`check_killed_writer` in `tests/unit/swmr_branching_test.cpp`). `FULL` also
stores the block counters, so the next open needs no recovery.

A live store can be inspected from another process without stopping the writer: see
kb/store-introspection.md.

## Why partial

The store passes its tests, including the killed-writer ones, but it is being debugged
(the allocation pool: docs/allocation-pool.md), and no file format is promised across
versions. There are no throughput numbers for it yet.
