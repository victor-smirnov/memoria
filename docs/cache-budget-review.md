# Series 8: adversarial review of the cache budget (B1)

Status: done, 2026-12-13. Subject: docs/msqld-cache-budget-design.md (B1, bb76c706d).
Five rounds, each looking for a way to break what B1 promises: its laws (C1–C6), its
inputs, its concurrency with the server's other work, and the memory bound itself.

## B-R1. Inputs

- **Defect 1:** `--cache-budget -5` was accepted. Boost reads `-5` as a `uint64_t` by
  wrapping it, and the shift gave nonsense bounds (5.9e18 bytes, negative in `msql_caches`).
  `--cache-budget 17592186044416` (2^44 MiB) shifted to 0, so the server silently used the
  default. **Fix:** the option is read as `int64_t`; a value outside 0..2^30 MiB (1 PiB) is
  refused with exit code 2 and a message in the user's terms (tested).
- **Defect 2:** the least bounds of each cache (writer 2 MiB; domain and reader 1 MiB each)
  were added on top of the share. With 8 threads a 4 MiB share became 10.8 MiB of bounds,
  which broke C5 for the bounds. **Fix:** the least bounds are now 1 MiB, 256 KiB and
  64 KiB, and the floor is at least their sum (with the server's threads and domains). Below
  one store's sum, the bounds run in step from the least bounds to the defaults, so their sum
  is the share. At or above that sum they are the defaults scaled by share / sum, so C6
  still holds. The test checks writer + domain x D + reader x T <= share, with D and T taken
  from `msql_workers`.
- Held: `MEMORIA_SWMR_CACHE_BOUND=0` (the writer bound stays 0 and is outside the division);
  a bound smaller than a block (the cache keeps nothing and reads stay correct; 50,000 rows
  read under a 1 MiB budget).

## B-R2. Concurrency

The setup: two threads running CREATE, fill, RENAME and DROP WITH (FORCE) in a loop; two
databases reading and updating under load; `msql_set_domains` switching between numa and l3;
`msql_caches` checked against C5 every 200 ms. It ran for 40 s on build/dev and 60 s on
build/tsan, with 6 threads and a 48 MiB budget.

- **Defect 3:** a new store, from CREATE or the target of a RENAME, entered `dbs_` before
  the division. Until the division, its sessions ran on today's default caches (a 256 MiB
  writer cache, past the budget), and `msql_caches` showed its share as 0. **Fix:**
  `divide_caches(joining)` counts the hosted store before it is served.
- **Defect 4:** shares were written one at a time under separate takes of the lock, so a
  reader of `msql_caches` saw some old and some new and their sum passed the budget (seen
  under TSan's slowdown). Bounds were also set in the stores' order, so a rise in one store
  before a fall in another passed the budget for a moment. And a fall in a share of up to a
  sixteenth kept its bounds, which stayed above the share. **Fix:** all shares are written
  under one take of the lock. Bounds are set falls first. A fall is always set; a rise is
  set only when it is more than a sixteenth.
- TSan: no reports. The laws held after the fixes, on both builds.

## B-R3. Does the bound hold in memory?

The setup: six databases of 150,000 rows each (664 MB of files), 4 threads, two clients
per database doing full scans and 200-key point lookups for 25 s. Peak RSS:

| budget | peak RSS | caches' bytes (`resident`) |
|---|---|---|
| 1 MiB (the floors: 28 MiB) | 169 MiB | |
| 64 MiB | 214 MiB | |
| 256 MiB | 504–511 MiB | 230–273 MiB, about 255 MiB on average |
| none (one store's sum: 896 MiB) | 1137 MiB | |
| 2000 MiB | 1594 MiB | (all the data fits) |

Before B1, six stores could hold 6 x 896 MiB.

- Not a defect, and not B1's: glibc's `aligned_alloc(4096, 4096)` takes 8 KiB per block
  (515 MiB of RSS for 256 MiB of blocks). msqld does not pay this, because its reactor
  threads send malloc to Memoria's CPU heaps (264 MiB for the same 256 MiB, measured with
  `start_heaps` + `bind_thread(MALLOC)`).
- Where the rest of the 256 MiB run goes, from the heaps' statistics (a temporary dump):
  - the CPU heaps had about 410 MiB committed;
  - of that, about 327 MiB were small blocks handed out, against 255 MiB of cache payload.
    The difference is the cache entries' metadata and the engine's own memory;
  - about 50 MiB were free pages the heaps keep;
  - about 80 MiB of the RSS was outside the heaps (the binary, stacks, rings).
- So the budget bounds the caches' bytes, not the process. Resident went at most 7% past
  the shares, for two reasons: blocks pinned by open snapshots, and each context's count is
  as of its last `apply_cache_bounds()`.
- **Added:** `msql_caches.resident`, the bytes the store's caches hold (its own, its
  domains', and its contexts' as last reported). `IOLTPStore::cache_resident_bytes()` and
  `OLTPReaderHub::resident_bytes()` back it. The test checks it against the share.

## B-R4. Correctness while bounds change

- Unit test (`oltp read context: bounds changed under readers and inside a write`): 49
  commits. In the middle of each write, the store's own cache is shrunk to 64 KiB..1 MiB,
  so its dirty blocks are written back before the commit. After each commit, random
  writer, domain and reader bounds are set (down to 4 KiB). Three readers on two domains
  call `apply_cache_bounds()` between two reads of one snapshot. Every snapshot was one
  commit's and none changed under a new bound; the last commit read whole through 64 KiB
  caches. Three runs passed.
- msqld: three databases of 60,000 accounts each, 4 writers making transfers in
  transactions and 4 readers checking the sum, with 80% of the load on a database that
  changes every 3 s. 45 s with a 48 MiB budget and 6 threads (and once with 16 MiB, all
  floors). The sum held in every read; no errors; the shares followed the load
  (a=17 b=17 c=8 … a=13 b=13 c=17).
- No defects.

## B-R5. Stops, crashes, sanitizers

- ASan: the B-R4 msqld workload for 45 s and again for 15 s. The only reports are the
  known, deliberate 32 bytes per thread of `the_statement_lock` (series 7). One of those
  threads now runs `Database::set_cache_bounds`. Nothing else.
- kill -9 at a random moment, 1 to 4 s into a load of transfers and scans across two
  databases, with a CREATE DATABASE racing every other cycle; 6 cycles. After each restart
  the sums held and `msql_caches` listed every store, with the shares summing to the
  budget. The bounds are not persisted: a start divides them again.
- SIGTERM at the end of every run of rounds 2–5 exited 0. A tick's division and the stop's
  `close_all` both take the DDL lock on the main thread.
- `msqld.protocol_threads` failed once in the first full run after B1 (27 s, an early
  exit). It passed 2 runs in parallel with the other msqld tests, 1 under a unit-test load,
  and 6 in a row. The full run at the end of the series passed all 2053 tests. The cause was not found;
  it is left to the next full runs.
- **Defect 5:** with `--db FILE`, the one database's row in `msql_caches` had an empty
  `datname`. **Fix:** it takes the name its sessions give (`current_database()`, the file's
  stem). Tested.

## Summary

5 rounds, 5 defects fixed:
1. The budget's range was not checked.
2. The least bounds were added on top of the share.
3. A new store was served before it was divided.
4. Shares were updated one at a time, rises could be set before falls, and small falls were
   not set.
5. `--db`'s database had an empty name in `msql_caches`.

Added: `msql_caches.resident`. Measured: the budget bounds the caches' bytes, which held
within about 7% of the shares. RSS is the budget plus the caches' metadata, the engine's
memory, the free pages the heaps keep, and a base outside the heaps.
