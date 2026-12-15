# A writer's per-block state by position (CowLite)

Status: done 2026-12-15 (SS6b's open item, docs/session-store-design.md 7.3.1).
`PerBlock` in stores/include/memoria/store/swmr/common/per_block.hpp.

## The problem

A writable SWMR snapshot keeps two hash maps keyed by block ID
(swmr_store_writable_snapshot_base.hpp):

- `queue_refs_` (QUEUE mode, the OLTP store): for a block this snapshot touched, its
  references added and dropped, whether it was born here, whether its content moved;
- `written_`: for a block of this snapshot the cache wrote back, its seal and whether
  every reference in it had its hash (Merkle M1, the reload check MR-3).

A long snapshot that makes and frees many blocks (a session's results store: its writer
is begun once and never committed, SS6d; a large transaction) keeps an entry for each
block alive. Measured (SS6b, 2026-12-14): a sort of 10M `md5` rows spilled at 4MB has
some 210,000 blocks alive at its peak; both maps reach 2^20 buckets (ska's maximal load
is 0.5, an entry 40 and 24 bytes, a rehash holds both tables): 80% of the sort's page
faults, about 5% of the spill alive.

## The design

In CowLite (the OLTP store's profile) a block's ID is its position in 4 KiB units and its
level: `CowBlockID<UID64>`, `value()` the position, `metadata()` the level. Two blocks
alive never share a position. So the state can be an array by position:

- `PerBlock<V>`: pages of 2^14 entries, made at the first write to one; an entry holds the
  block's ID and `V`. An entry whose ID is not the one asked for is absent: a dead block's
  stale entry is overwritten by the next block at its position.
- Operations as the maps' used: `find(id)` (a pointer or null), `operator[](id)` (made
  with `V{}`), `erase(id)`, `empty()`, `clear()`. No iteration is used.
- Other profiles (Cow: IDs are not positions) keep the ska map behind the same interface.

Memory: an entry is 16 bytes (`queue_refs_`) and 32 (`written_`) a position of a page
touched: for the sort above, the file's 340,000 positions at most, 5.4 and 10.9 MB,
against the maps' 2^20 buckets each (and twice that during a rehash).

## Laws

- L1. For every sequence of the operations, `PerBlock` gives the answers of a map keyed
  by ID, as long as no two blocks alive share a position (an invariant of the
  allocator), and no dead block is asked about.
- L2. Memory grows with the pages touched, not with the operations.

## Tests and costs

- A model test: random operations on `PerBlock` and on a `std::map`, IDs of random
  positions and levels, no two alive at one position; equal answers.
- The store's tests (tests/unit, tests/model: pool stress, OLTP) run with it.
- Costs: the sort's peak RSS before and after; instruction counts of the spilled sort and
  of a temporary table's insert-delete rounds (SS6b's probes), before and after.

## As built (2026-12-15)

- `queue_refs_` and `written_` are `PerBlock`s; the code that used the maps' iterators
  uses `find()`'s pointer.
- Test: tests/unit/per_block_test.cpp, 400,000 random operations over 200,000 positions
  against a map (L1, with the map's stale entries modelled: a dead block's entry kept
  until a block of another ID is born at its position).
- Costs, msql in build/release, three runs each, `perf stat -e instructions:u` (with the
  reactor's spin) and the peak RSS:

  | probe | instructions before | after | peak RSS before | after |
  |---|---|---|---|---|
  | a sort of 10M `md5` rows at 4MB | 142.2–144.7 G | 140.4–143.4 G | 216 MB | 122 MB |
  | a temporary table, 100 rounds of 5,000 rows inserted and deleted | 32.64–32.71 G | 32.59–32.68 G | 108 MB | 109 MB |

  The sort in build/dev: 24.4 s, 213 MB before; 16.3 to 16.5 s, 115 MB after (msql alone
  is about 76 MB).
