```writ
{
  id: "versioned-kv",
  title: "An ordered key-value map with snapshots and branches",
  status: "works",
  reviewed: "2026-12-10",

  problem: "Keep an ordered map whose every committed state stays readable, and branch it into independent lines of history.",
  forces: ["reads of old states", "named branches", "point reads and range scans", "the data fits in memory"],

  use_when: [
    "history and branches are part of the data model, not a backup feature",
    "old states are read as often as the current one, and must cost no copy",
    "the whole data set fits in memory, and saving it to a file now and then is enough"
  ],
  avoid_when: [
    { if: "a production system needs durable data today",
      instead: "SQLite or PostgreSQL with history tables, or LMDB",
      because: "Memoria is in development, and the memory store writes its file in place: a crash during store() leaves a broken file" },
    { if: "history is only for audit or undo",
      instead: "an append-only log or temporal tables beside any store",
      because: "a log costs one write a change; snapshots of a tree are for reading old states as fast as the current one" },
    { if: "branches must be merged, with SQL over them",
      instead: "Dolt",
      because: "Memoria's branches do not merge: a change is carried over by copying a whole container (copy_ctr_from)" },
    { if: "the data does not fit in memory",
      instead: "the SWMR store (kb/embedded-ordered-store.md) or a disk database",
      because: "the memory store keeps every block of every version in memory" }
  ],
  alternatives: [
    { name: "LMDB", try_first_if: "one current state is enough, with read transactions as snapshots",
      fails_when: "old states must stay readable after later commits, or branches are needed" },
    { name: "XTDB or Datomic", try_first_if: "the need is queries as of a past time over records",
      fails_when: "the structure is an ordered container read by position or key range, embedded in a C++ process" },
    { name: "Git", try_first_if: "the versioned data is a few files",
      fails_when: "the data is large, structured, and read by key" }
  ],

  anchors: {
    "store.memory.create": "fddc1d025200531e",
    "store.memory.write": "95e68217bea144c5",
    "store.memory.snapshot_write": "5828c6f8624e34c3",
    "store.memory.find_branch": "bc4b9bbf6fe4e103",
    "store.memory.load": "0a00228a1fb028dd",
    "store.memory_cow.save_file": "83c5758023373415",
    "ctr.map.find": "9bc356449fe3a82d"
  },
  stamped_at: "51d37406d",
  docs: ["docs/ctr-api-design.md", "docs/packed-performance.md#5.14. The walker's state: C++26's zeroed locals; the paths it did not need"],
  examples: ["kb/examples/versioned-kv/branches.cpp"],
  evidence: [
    { name: "find-20k", probe: "map-find", args: ["20000"], metric: "instructions",
      value: 2026, unit: "instructions a find (Map<BigInt, BigInt>, 20K entries, release build)",
      measured: "2026-12-03", anchors: ["ctr.map.find"] },
    { name: "find-1m", probe: "map-find", args: ["1000000"], metric: "instructions",
      value: 2686, unit: "instructions a find (1M entries)",
      measured: "2026-12-03", anchors: ["ctr.map.find"] }
  ],
  related: ["embedded-ordered-store", "store-introspection"]
}
```

# An ordered key-value map with snapshots and branches

The memory store (`create_memory_store()`) keeps containers in copy-on-write B+trees. A
snapshot is a version of every container in the store. A new version is a write transaction
on a child of a committed snapshot, `write([&](auto& ctx) { ... })`: it commits when the
lambda returns, and is rolled back when the lambda returns an error or throws
(docs/write-transactions.md). A committed version is read-only for good and stays readable
as long as the store holds it, whatever is committed after it. A new version shares every
node it did not change with its parent, so a version costs the nodes it changed, not a copy.

## How

The example `kb/examples/versioned-kv/branches.cpp` runs as a test:

1. `store->write([&](auto& v1) { ... })` writes a child of the master (the empty one at
   first). `create(v1, Map<Varchar, Varchar>(), id)` makes a container in it; `upsert_key`,
   `remove_key` change it. `v1.set_as_master()` moves the master to it at the commit;
   `v1.snapshot_id()` is its ID.
2. The next `store->write(...)` starts from the new master; `find<Map<...>>(ctx, id)` opens
   the container in it.
3. A branch: `snapshot->write(...)` from any committed snapshot, named at its commit with
   `ctx.set_as_branch("what-if")`. `store->find_branch("what-if")` opens its head.
4. An old version: `store->find(id)`; a committed snapshot's containers are const.
5. `store->store("file")` writes every version to a file; `load_memory_store("file")` reads it
   back, branches included. `store()` first waits until no snapshot is being written (from
   inside a write transaction it is refused). The
   file is sealed with a CRC-32C trailer and verified before it is parsed: a damaged or cut
   file is `CORRUPT_DATA`, not a crash (docs/memory-store-image.md).

A point find in a map of 20K entries costs [ev:find-20k], of 1M entries [ev:find-1m]
(callgrind, docs/packed-performance.md, 5.14).

## Limits

- Everything is in memory; the file is a dump, written in place, not a journal. Write to a
  file of your own and rename it over the old one (the SQL engine's `Database` does) to keep
  the old file through a crash.
- Branches do not merge.
- A writable snapshot is written by one thread at a time.
- The container API throws on errors today; docs/error-model.md moves it to `Expected`.
