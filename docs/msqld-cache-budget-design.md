# msqld: one cache budget for a server's databases

Status: B1 accepted and implemented 2026-12-13 (the user: "B1, by your recommendation").
Origin: series 7, A-R7 / A-R15 (docs/recent-features-review.md). B2 not taken.

## Why

A store's caches are bounded per store (docs/swmr-aio-design.md A3, docs/msqld-parallelism-design.md
P3.3):

| cache | default bound | of |
|---|---|---|
| a writer's block cache | 256 MiB (`SWMRParams::cache_size`, `MEMORIA_SWMR_CACHE_BOUND`) | each store |
| a domain's second level | 512 MiB (`MEMORIA_SQL_DOMAIN_CACHE`) | each store, each domain |
| a thread's first level | 32 MiB (`MEMORIA_SQL_READER_CACHE`) | each store, each thread |

With `--data DIR` a server hosts N stores, so without a budget its bound is N times a
store's: 30 busy databases on 8 threads, one domain, may hold 30 x (256 + 512 + 8 x 32) MiB
= 30 GiB. A server's operator could not bound its memory, as PostgreSQL's `shared_buffers`
does.

## Choices

### B1. Bounds divided among the hosted stores (taken)

Each store keeps its own caches and eviction: no shared structure, no lock between the
stores' threads (docs/concurrency-model.md). The server divides one budget among them.

### B2. One pool the stores share (not taken)

One block cache keyed by (store, block): best use of memory, but a shared structure on every
miss and eviction across the stores' threads, and the caches are of different kinds. A
rework of the caches; B1 gets the bound with a slower adaptation (a tick).

## B1 as built

### Decisions (the open questions)

1. **The default budget** is one store's sum now: writer + domain x D + reader x T (D the
   server's domains, T its threads; each from its environment variable or default). One
   database behaves as before; `--cache-budget MiB` sets it.
2. **The interval** is the main thread's one-second tick (the checkpoint tick); a CREATE,
   DROP, RENAME and the start divide at once. A tick that finds the DDL lock taken skips.
3. **A memory store** is outside the budget: its image is the database, it has no block cache.
   `msql_caches` does not list it.

### Store API (stores-api/.../swmr_store_api.hpp)

- `IOLTPStore::set_cache_bounds(OLTPCacheBounds{writer, domain, reader})`, on the store's
  thread; 0 leaves a bound as it is.
  - C2a: the store's own cache gets `writer` and evicts down to it at once (dirty blocks
    written back).
  - C2b: every domain cache of its contexts gets `domain` at once
    (`DomainCache::set_bound`: each shard evicts to its share under its lock; D2 holds on
    return), and so does a domain made later.
  - C2c: each read context gets `reader` at its next `apply_cache_bounds()`, on its own
    thread. `open()` calls it, and so does `Storage::release_thread_reads()` (a server
    thread's idle call, once a second): the context's cache is its thread's alone, so no
    other thread touches it.
- `IOLTPStore::device_reads()` (C3) is the store's own cache's misses plus the misses its
  contexts reported (`apply_cache_bounds()` adds the difference to the hub's counter).
  Domain hits are not device reads.
- `IOLTPStore::cache_stats()`, and `SWMRCacheStats::bound`.
- SQL: `Database::set_cache_bounds`, `Database::device_reads`,
  `Database::default_cache_bounds`; the relation `msql_caches` (datname, share,
  writer_bound, domain_bound, reader_bound, device_reads, resident).

### The division (msqld `Server::divide_caches`)

- C1: a store's share S gives it the bounds default x f, with f = S / (one store's sum).
  Each bound has a least value (writer 1 MiB, domain 256 KiB, reader 64 KiB). The floor is at
  least their sum over the server's domains and threads. Below one store's sum the bounds
  run in step from the least values to the defaults, so their sum is the share (B-R1).
- C4: shares are a 4 MiB floor each, plus the rest of the budget divided by a decayed rate
  of device reads (rate = rate x 7/8 + reads since the last division; one added to each, so
  stores that read nothing get equal parts). The new share is halfway between the old one
  and that target. A division in which no store read from the device, and no store came or
  went, keeps the shares: an idle server evicts nothing.
- Bounds are set only when one moves by more than a sixteenth, since an eviction costs.

### Laws (tested: tests/unit/domain_cache_test.cpp, oltp_read_context_test.cpp; tests/msqld/msqld_test.py `cache_budget`)

- C5: the sum of the shares is at most max(budget, N x floor); each share is at least the floor.
- C1: a store's bounds are in proportion to its share.
- C4: a store that reads from the device gets the larger part; a dropped store has none.
- C6: with one store and no budget given, its bounds are today's.
- C2: after `set_cache_bounds` each cache is within its new bound (the store's and the
  domains' at once, a context's after its `apply_cache_bounds()`); D2 holds for a domain
  cache after `set_bound`.

### What the budget bounds

The caches' bytes. A process holds more than that: each cache entry's metadata, the
engine's memory, the free pages the CPU heaps keep, and a base outside the heaps. B-R3
measured a 256 MiB budget at about 505 MiB of RSS, against 169 MiB with the budget at its
floors. `msql_caches.resident` shows each store's caches' bytes. They can pass the share
for a moment: a pinned block cannot be evicted, and a context reports its bytes at its
`apply_cache_bounds()`.

### A server's memory: measurements (2026-12-13, build/release, /dev/shm)

Scripts: one OLTP database per row unless said otherwise; RSS from /proc; a peak is VmHWM
after clear_refs. A delta measured on a warm server is a lower bound: the CPU heaps reuse
the free pages they keep.

| what | measured |
|---|---|
| idle server, 1 / 4 / 16 / 32 threads | 74 / 75 / 78 / 83 MiB (about 0.3 MiB a thread) |
| an idle session (16 threads; 250..2000 sessions) | 41–73 KiB each, 46 KiB at 2000 |
| a session after catalog queries (`pg_class`, `information_schema`) | about 37 KiB more |
| an idle OLTP database (100..1000) | 250–320 KiB each; about 370 KiB once used (a table, a row, a read) |
| an idle memory-store database (100..1000) | 210–570 KiB each |
| 100 databases x 16 sessions open (1600 sessions, read contexts on all threads) | +95 MiB, of which about 72 MiB is the sessions |
| an empty OLTP database's file | 4 MiB (1000 databases: 4 GiB on disk) |
| caches (6 databases, 664 MB of data, 4 threads, scans and point reads) | RSS = 175 MiB at a budget of 1 MiB; 501 at 256; 1123 at 896; 1582 at 2000 |
| a memory store's image (a 113 MB file, 1M rows) | about 200 MiB resident (1.8 x the file) |

The caches fit **RSS ≈ base + 1.05 x (budget - floors) + about 70 MiB** of the heaps' free
pages (256 MiB: 175 + 239 + 70 = 484, measured 501; 896 MiB: 1156, measured 1123).

A statement's working memory (1M rows of about 100 B, 142 MB file), peak over the server
before it:

| statement | OLTP | memory store |
|---|---|---|
| `count(*)`, `GROUP BY` 1000 groups | 0 | 0 |
| `ORDER BY` text, the whole result | 118 MiB | 66 MiB |
| `ORDER BY ... LIMIT 10` | 72 MiB (a full sort: the plan has no top-N) | 68 MiB |
| `GROUP BY` 1M groups | 552 MiB | 557 MiB |
| `count(DISTINCT s)` | 96 MiB | 96 MiB |
| hash join 1M x 1M on text | 97 MiB | 99 MiB |
| join on an int key | 56 MiB | 64 MiB |
| `array_agg` of 1M | 181 MiB | 186 MiB |
| four hash joins at once, four sessions | 556 MiB (in parallel: they add up) | 102 MiB (one at a time) |
| `SELECT *` of 1M / 3M rows | 68 / 314 MiB | 75 MiB (1M) |

Findings:
- **A statement's result is held whole in the server.** Fixed 2026-12-13 for Query and
  Execute without a row limit (docs/sql-streaming-results.md: rows streamed; a client that
  does not read now costs +0.1 MiB).
  Before: `SELECT *` of 3M rows took
  +314 MiB with a fast client (psql to /dev/null) and the same with a client that does not
  read. A session's memory is the size of its result. PostgreSQL sends rows as they come and
  waits on the socket.
- **No bound on a statement's working memory.** Sorts, groups, hash joins and aggregates are
  in memory without spilling, at 1–5.5 x the data they hold (a 1M-group `GROUP BY` of 100 MB
  took 552 MiB). On OLTP stores, sessions on different threads run in parallel and add up.
  There is no `work_mem`.
- **`ORDER BY ... LIMIT n` sorts everything**: the plan is Sort and then Limit, with no top-N.
- **The floors with many databases.** 1000 databases at 4 MiB each make 4 GiB of floors,
  above the default budget. The bound is then max(budget, N x floor). Idle databases do not
  fill their floors: 1000 used once took about 370 MiB.
- Found on the way, not memory: inserting 500,000 rows in one transaction into an OLTP
  database that already holds 500,000 fails with `OUT_OF_SPACE` ("No free space for 42
  blocks ... the allocation map has no more"), with or without a budget. Batches of 200,000
  pass. This is a defect in the store's growth inside a transaction. Fixed 2026-12-13
  (docs/swmr-file-growth-design.md, G4, format 10: two retired counters runs).

**Estimate for planning:**

RSS ≈ 80 MiB + 0.3 MiB x threads + 1.05 x cache budget + 70 MiB
    + 0.4 MiB x databases + 50 KiB x sessions
    + the memory stores' images (about 1.8 x their files)
    + the largest statements running at once (results and working memory, unbounded)

For example: 16 threads, the default budget of 1280 MiB, 100 OLTP databases and 500
sessions come to about 85 + 1344 + 70 + 40 + 25 ≈ 1.56 GiB, before the statements.

### Costs

`apply_cache_bounds()` on a context's `open()` costs one acquire load and a compare; when
nothing changed, it also copies the cache's counters (`BlockCache::stats()`, a dozen loads)
and compares the misses. That is a few dozen instructions against an `open()` that takes the
hub's mutex and pins a head. No callgrind count was taken (the run was stopped). The read
path through blocks is unchanged: the bound is read where it was. Measured on msqld (four
databases, 1 MiB first level, 8 clients doing point reads in one of them): its share went
from 192 MiB to 747 MiB within a few ticks, while the idle ones went down to their floors.
