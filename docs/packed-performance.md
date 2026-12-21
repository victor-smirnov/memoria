# The packed level: performance

Status (2026-12-02): P1 findings in section 4; P2 for SSRLE writes done (section 5).

The packed structures (`containers/include/memoria/core/packed`) hold a B-tree node's data:
a `PackedAllocator` block of structs, each a column store with its own index. Every
container operation ends in them; the write side of frames (docs/ctr-api-design.md,
section 11, "Write side") measured that a container's batch insert is spent there, not in
the API above it: of a `Multimap<UBigInt, UBigInt>` clone, after F5.2, 78% is the leaf's
SSRLE insert. This document is the work on the whole level: what each operation costs, why,
and what gcc makes of it.

## 1. What is measured

Structures, as the containers use them (the instances of the library,
`generator/registry.hpp`):

| Structure | File | Used as |
|---|---|---|
| `PackedDataTypeBuffer`, fixed-size, indexed SUM | `datatype_buffer/` | stream sizes in branches; Vector values |
| ... fixed-size, indexed MAX | | keys of Map, Set, Multimap (BigInt, UBigInt, UUID, UID256) |
| ... fixed-size, unordered | | values of Map, Multimap (BigInt, UBigInt, UTinyInt, UID64) |
| ... variable-size (Varchar), MAX / unordered | | Varchar keys / values |
| `PackedDataTypeOptBuffer` | `datatype_buffer/` | optional values |
| `PackedSSRLESeq<2>` | `sseq/` | a multimap's structure stream |
| `PackedSSRLESeq<N>` | `sseq/` | Sequence |
| `PackedAllocationMap` | `sseq/` | the stores' allocation map |
| `PackedSizedStruct`, `PackedEmptyStruct` | `misc/` | stream sizes in leaves; no index |
| `PackedAllocator` | `tools/` | the node's block: resize, enlarge, shift of the structs |

Operations, each on blocks of a node's size (the leaf and branch sizes of the stores):

- read: `access`, iteration (export of a column: what frames read), `sum` / prefix,
  `find_*` (SUM and MAX), `rank` / `select` (SSRLE, allocation map);
- write: `prepare_*` / `commit_*` of insert by one element, insert of a batch from the
  input buffer (`*_io_substream`, the path of L0's `ctr_insert_batch`) at the end and in
  the middle, update, remove of a range, `reindex`, `split_to`, `merge_with`, and the
  allocator's `resize_block` under them.

Distributions: what the containers see (sorted keys; random values; a structure stream of
runs geometric with means 1 and 64).

## 2. How

- `benchmarks/packed_bench.cpp` (it measures single-element inserts and reads now) gets
  the batch inserts, removes, splits, merges and iteration, per structure, ns per element
  and per byte. The container-level numbers stay in `frames_write_bench` and
  `frames_bench`: a packed change is judged by both.
- Counts: `scripts/perf-probe.sh BENCH PROBE` (2026-12-19; `perf_event_paranoid` is 1
  now): perf stat's `instructions:u` around sql_bench's `q_run` only (its control
  FIFOs, as callgrind's `--toggle-collect=*q_run*`), the median of 5 runs, spread
  under 0.05 %; a probe's series in seconds, callgrind's in tens of minutes. Its
  counts are not callgrind's (keyed-insert 730.3 M against 743.2 M): a before and
  an after by the same tool.
- Profiles: callgrind for where the instructions go (`callgrind_annotate
  --inclusive=no`), when a count moved; the cache simulation when a loop's memory
  matters.
- The code gcc makes: `objdump -d` of the hot functions of `build/release` (`-O3
  -march=native`, `NDEBUG`, no `MEMORIA_PKD_CHECKS`), read for: calls left in loops
  (`std::function`, virtual calls, `operator new`), loops not vectorized where they could
  be (`-fopt-info-vec-missed` on the TU), divisions and modulo in loops, bounds or
  assertion checks left in release, copies through `std::vector` where a span would do,
  and code size of the dispatchers (`packed_dispatcher`, `packed_stateful_dispatcher`).
  Findings are written down with the function, the instruction pattern and the fix.

## 3. What is known already

- SSRLE insert (`PackedSSRLESeqSO::prepare_insert` / `commit_insert`): the whole sequence
  is decoded into a `std::vector` of runs, split at the place, the new runs and the right
  part appended, compacted, sized, then written back and reindexed — per prepare, and L0's
  leaf fill prepares at every size it tries (a binary search). `split_to` already writes
  from a unit offset (`write_segments_to(..., unit_idx)`): the code units before the place
  stay as they are. An insert can do the same: decode from the segment of the place, keep
  the prefix.
- `PackedDataTypeBuffer::commit_insert*` reindexes the whole struct after every insert.
- L0's leaf fill (`CtrBatchInputProvider::fill_variable`, `insert_buffer`) tries the whole
  batch, then halves: up to log2(batch) prepares of every substream per leaf.
- Before F5.2 the input buffer's `rank_to()` was a scan (45% of a multimap's insert); it is
  an index now.

## 4. Findings of P1

Numbers: `build/release`, best of 5, ns per element, a machine with load 30–50 (the spread
between runs is up to 30%).

### 4.1. L0 asked fixed-size columns for sizeof(T) times their room

`BatchDTBuffer<DT, FixedSizeDataTypeTag>::data_lengths()` returned bytes
(`size * sizeof(DTSpanStorage<DT>)`), and the fixed-size dimension of
`PackedDataTypeBuffer` takes elements (`compute_dimension_size_for_insert` multiplies by
`sizeof(T)` itself). A prepare asked 8 times the room of a `UBigInt` batch: a leaf took a
batch only when it was an eighth full, L0's binary search ran to small chunks, and a batch of
256 did not fit an empty 8K block at all. The data were right (the commit takes the size).
Fixed: elements.

| | before | after |
|---|---|---|
| dtbuf `UBigInt` io end x1 | 54 | 41 |
| dtbuf `UBigInt` io end x16 | 6.6 | 4.9 |
| dtbuf `UBigInt` io end x256 | does not fit | 3.6 |
| `Multimap<UBigInt>` geo64, clone entries (frames_write_bench) | 114 | 31 |
| `Map<BigInt,BigInt>`, clone entries | not measured | 24 |

### 4.2. Every access walks the allocator chain from the top

A struct's SO holds a `PkdRef`: the top block and the slots down to the struct. `data()`
resolves it on every call, and gcc does not hoist it out of a loop: `access(0, i)` of a
fixed-size column in a loop is, per element, the chain walk unrolled for depth 1..6 (for each
level two loads of the element's layout and the slot's offset, three adds) and then the load
of the value — about 12 instructions and a chain of dependent loads for one 8-byte read
(`objdump` of `bench_dtbuf_rest`, "read all": 1.4–1.8 ns per element). Fix: the bulk
reads (iteration, export of a column to a frame, `sum` over a range) resolve the struct once
and run over a span; the single `access` stays as it is.

### 4.3. SSRLE access and rank: a linear decode of up to a whole index block

The size and sum indexes of `PkdSSRLESeq` have an entry per block of `256 * BitsPerSymbol`
bytes; code units are 16-bit and a run of a one-symbol pattern is one unit. So `access`,
`rank` and `select` find the block by the index and then decode run by run, up to 128 runs
(alphabet 2, the multimap's structure stream) or 256 (alphabet 4), each run a full decode
(`decode_unit_to`: the code word assembled from units in a loop, pattern, length).
callgrind, alphabet 4, 64-bit sizes, a full 8K block of short runs: `do_access` is 67% of
the program, about 4300 instructions per access; `rank_eq` about 7500. `packed_bench`:
access 1.3 µs, rank_eq 1.4 µs, select 1.8 µs; the structure stream's rank_eq, 0.6 µs.
Fix, to measure: a finer index (smaller blocks: the index is small next to the data), and a
scan that reads only the run length and, for rank, the pattern's count, not the whole run.

### 4.4. Release code: checks left on the paths

`commit_insert_io_substream` of the fixed and variable buffers keeps two
`MEMORIA_ASSERT`s in release (`assertion_failed` with `format_u8` on their cold paths).
They cost a compare each; the formatting is out of line. Left as they are unless a profile
shows them.

### 4.5. The SSRLE index is not checked

`ssrleseq::ReindexFn::check()` compares the size and sum indexes with the runs under
`if (false && ...)`: the structural check of `PkdSSRLESeq` (the number of index rows, the
total size) runs, the rows themselves are not compared. Turned on in P2 (5.3).

## 5. Done in P2

### 5.1. SSRLE insert from the place

`prepare_insert` decoded the whole sequence into a vector, split it, appended, compacted and
`commit_insert` wrote it all back from unit 0 and reindexed it from a fresh decode. Now:
the run that holds the symbol before the place is found by the index (`find_run(idx - 1)`);
the units before it stay; the runs from it on are decoded, joined with the new ones,
compacted and written from its unit (`write_segments_to(..., unit_start)`, as `split_to`
does). From the run before the place, not from the place: the new runs can join it, an
append at the end too.

### 5.2. The SSRLE index from the block of the change

`ReindexFn::rebuild_index(seq, from_unit)`: the rows of the blocks before the one holding
`from_unit` are taken from the old index, the blocks from it on are decoded (runs do not
cross a block's boundary). The rows are gathered in two local vectors, not in
`AlphabetSize + 1` shared vectors from the thread-local pool. `reindex()` (a full one) is the
same code from unit 0.

| `packed_bench`, ns per symbol | before | 5.1 | 5.1 + 5.2 |
|---|---|---|---|
| SSRLE<2> geo1, io end x1 | 42 000 | 9 900 | 975 |
| SSRLE<2> geo1, io end x16 | 2 600 | 597 | 71 |
| SSRLE<2> geo1, io end x256 | 148 | 58 | 11.5 |
| SSRLE<2> geo1, io mid x256 | | 121 | 69 |
| SSRLE<2> geo64, io end x1 | 1 500 | 330 | 37.5 |
| SSRLE<2> geo64, io end x256 | 5.9 | 1.8 | 0.5 |
| SSRLE<4>, fill 8K by one at random places, per block | 136 000 | 37 000 | 19 900 |

| `frames_write_bench`, clone entries, ns per value | after 4.1 | 5.1 | 5.1 + 5.2 |
|---|---|---|---|
| `Multimap<UBigInt>` geo1 | 128 | 116 | 67 |
| `Multimap<UBigInt>` geo64 | 31 | 28 | 15 |
| `Multimap<Varchar>` geo1 | 205 | 201 | 112 |

The numbers are of one run on a machine with load 30–45; a later run at load 45 gave up to 1.7
times more for the same code (callgrind: the same number of instructions within 0.02%).

An insert in the middle still decodes and rewrites everything after the place: the units move.

### 5.3. SSRLE remove and update from the place; the index checked

Insert, update and remove are one operation now, `edit_tail(start, end, runs)`: the runs from
the one before `start` with symbols `[start, end)` replaced by `runs`, compacted; written from
its unit, the index rebuilt from its block. `remove_block()` went.

`ReindexFn::check()` compares every row of the size and sum indexes with the runs (it was off).
Under `MEMORIA_PKD_CHECKS` it runs on every check of a leaf: the incremental index is checked
by the whole test suite.

A test changed its meaning. "remove: one element at each position of a leaf filled to the last
byte" (tests/proto) required that some removal split the leaf. Those splits came from the old
remove, which re-encoded the whole structure stream: compacting it again from unit 0 can come
out larger than the stream it was (seen: up to 8 units more where the removal alone needs
none). With the stream rewritten from the place, the removed element's own data (8 bytes of a
key or a number; a string and its offset) pays for the cut run in every leaf and width tried
(leaves 1–6, widths 1–8, fill strings of 1, 5, 9 letters). The test checks the data at each
position; the removal that needs room, and the leaf split at the runs it touches, is covered
by `model.sequence.pattern_removals` (symbols only, nothing freed but the symbols: 7 such
splits at its seed, the same with the old remove).

### 5.4. SSRLE reads: the run decode, the index scans

Measured in instructions per operation (callgrind; the machine's load made times unreliable),
`PkdSSRLESeqT<2, 256, true>` (the structure stream's type) in an 8K block, runs geometric with
mean 1 and 64, random positions:

| instr/op | geo1 before | geo1 after | geo64 before | geo64 after |
|---|---|---|---|---|
| access | 1563 | 1036 | 3487 | 2862 |
| rank_eq | 2088 | 1439 | 4489 | 3418 |
| select_fw_eq | 2420 | 1511 | 5237 | 3679 |

("Before": the headers of the commit before, compiled into the same probe.)

- `SymbolsRunIterator::get()` read a run unit by unit through `decode_unit_to(const
  CodeUnitT*)`, a call with a loop, not inlined. Now one 8-byte load masked to the run's
  units (the slow path near the end of the span), and `get()` and the word decoder are
  `always_inline`. The scan loop is about 40 instructions per run (25 of them the decode).
  The old unit-by-unit read, inlined too, takes fewer instructions on runs of one unit
  (geo64: access 2619 against 2862) and more on mixed ones (geo1: 1180 against 1036), but
  its branch on the run's units mispredicts: callgrind's branch simulation, geo64 access,
  about 10 mispredicted branches per operation against 2 with the masked load. At 15–20
  cycles each that outweighs the instructions; the load stays.
- The size and sum indexes are `PackedDataTypeBuffer`s; their scans (`find_gt_fw_sum`,
  `find_ge_fw_sum`, `sum_sum`, `sum_gen`) read rows through an iterator that resolved the
  block's chain of allocators per row (4.2): about 60 instructions per row of 8 bytes. A
  column of numbers is now resolved once and scanned as a span (`ScanBySpan`).

What is left, geo64 rank (3418): the scan of the runs of one index block, about 2450 (56 runs
on average: a block of 256 bytes holds up to 128 runs of one unit); building the
`size_index()` and `sum_index()` SOs, 420 (`PkdRef` finds the chain of allocators up from the
struct, `find_element` per level); the index lookups, about 500.

The index block's size is the lever for the first: the runs scanned are half a block's.
Measured, the same distributions:

| index block | geo64 runs in 8K | access | rank | select | geo1 rank |
|---|---|---|---|---|---|
| 256 (now) | 3215 | 2862 | 3418 | 3679 | 1439 |
| 128 | 2893 (−10%) | 2133 | 3043 | 3162 | 1197 |
| 64 | 2497 (−22%) | 1595 | 2455 | 2501 | 1942 |

The index rows (a size and `AlphabetSize` sums, 8 bytes each, and their own index) take the
room of runs. The owner's decision (2026-12-02): a parameter, not a new default. A spec sets
the structure stream's block with `.structure_index_block(bytes)`
(`ContainerSpec::structure_index_block`, default `DefaultStructureIndexBlock`, 256; a power
of two, 64 or more: a block is whole 64-byte segments of runs, which `PkdSSRLESeq` asserts).
Sequence's block is `SequenceIndexBlock` in its spec. The library's containers keep 256; the
test container TestFL takes 64 (the proto tests run a block other than the default).

How often a read meets a symbol index (a temporary counter in `rank_fn`, `select_fw_fn`,
`do_access` and `find_run`, by the sequence's length in index blocks; release, 1M values,
`frames_bench` for reads and `frames_write_bench` for writes; the index exists from two
blocks on):

| container | rank: no index / 2 blocks / 3–4 | select: no index / 2 / 3–4 |
|---|---|---|
| `Multimap<Varchar>` geo1, geo64 (reads and writes) | 100% / 0 / 0 | 100% / 0 / 0 |
| `Multimap<UBigInt>` geo64 (reads and writes) | 100% / 0 / 0 | 100% / 0 / 0 |
| `Multimap<UBigInt>` geo1, reads | 0.2% / 83% / 17% | 22% / 65% / 13% |
| `Multimap<UBigInt>` geo1, writes | 49% / 42% / 9% | 74% / 22% / 5% |

A multimap's leaf has a structure stream of at most four blocks, and most have none: the
data streams take the leaf. Without an index a read scans the whole stream (up to one block's
runs, 128 units); with one, the runs of one block. So the leaf's index block decides little:
a smaller one would give more leaves an index of 2–4 rows and halve a scan that is short
already. The 8K blocks of pure symbols measured above are Sequence's and the input buffer's:
half of the `find_run` calls (the input side, `symbol_runs()` of `IOSSRLEBuffer`) met
sequences of 5 to 9+ blocks. The multimaps keep 256.

The counts themselves say where reads go: `frames_bench` on 1M values made 1.7–3.3M ranks
and 2.6–6.2M selects, two to six per value read; the structure stream's scan is the reads'
cost, more than its index.

### 5.5. Fewer ranks and selects per value read

Where they came from (`frames_bench`, `Multimap<UBigInt>` geo1, 200K values, callgrind):
`MultimapKeysChunkImpl::values_chunk(idx)` made two selects (the key, the next key) and a
rank, then `MultimapValuesChunkImpl::configure()` set the values chunk's position by
`iter_set_leaf_position()`: a select and a rank more, for positions values_chunk() already
knew. Every key a ride found (`ctr_ride_root<find_key>`, `ctr::get`) took a select for the
positions of the other streams, which the values chunk then computed again.

- `iter_set_leaf_position()` with two data streams: the count of one stream before a place
  is the place minus the count of the other; no rank.
- `values_chunk()` passes the positions after the key (idx + 1 keys, key_ss − idx values,
  key_ss + 1) to a new `configure(at, off, size, positions)`; the branch whose values
  start in the ride's final leaf passes them too.
- `PackedSSRLESeqSO::select_fw_eq_pair(rank, symbol)`: the rank-th match and the next one by
  one search (the index once, the scan on from the first). The `SSRleSeq.Select.*`
  `testSelectEqPair` tests check it against two selects, the last ranks too.
- `BlockIterState`: a data stream's position set alone leaves the others to their first
  read (`iter_resolve_positions()`); every change of the path counts them first, in the
  leaf they belong to (non-const `path()`, `set_path()`, `iter_copy_path()`,
  `reset_state()`). A key found by a ride does no select unless something reads its other
  streams.

| frames_bench, 200K values, all lines | instructions before | after |
|---|---|---|
| `Multimap<UBigInt>` geo1 | 9.47G | 5.31G (−44%) |
| `Multimap<UBigInt>` geo64 | 2.31G | 1.94G (−16%) |
| `Multimap<Varchar>` geo1 | 7.03G | 4.82G (−31%) |
| `Multimap<Varchar>` geo64 | 2.99G | 2.76G (−8%) |

On `Multimap<UBigInt>` geo1 the calls of `select_fw_fn` and `rank_fn` went from 1.09M and
0.62M to 0.24M and 0.01M, with 0.24M pair selects inlined into `values_chunk()`. Time per
op (1M values, the machine at load 20–40, so ±15%): `get chunks` 4771 → 3153 ns on
UBigInt geo1, 5991 → 4569 on Varchar geo1; the geo64 lines within the noise or faster.
`frames_write_bench` unchanged (instructions within 0.4%).

### 5.6. The run scan: short patterns as literals; sub-structures without a chain walk

After 5.5, `values_chunk()` of `Multimap<UBigInt>` geo1 cost 3070 instructions a call:
about 45 a run, 59 runs a call (no index in the leaf: the scan starts at the stream's
start). The leaf's structure stream (a temporary counter) held 824 symbols in 232 runs of
one code unit: 3.5 symbols a run. `RunTraits::merge()` joined two different patterns into
one literal only when both had run length 1, and the values of a key are a repeat
(`1^2`, `1^3`): every repeat ended the literal, and a key with one value began a new one.

`merge()` now writes a repeat out as a literal when the two runs fit one literal and the
literal takes no more code units than the two runs (`written_out()`, `append_literal()`):
fewer runs, never more room. Padding and empty runs are not merged. With one bit a
symbol, rank and select in a literal are a popcount and a bit select.

| leaf's structure stream, frames_bench | runs | code units | symbols | runs scanned a call |
|---|---|---|---|---|
| `Multimap<UBigInt>` geo1, before | 232 | 245 | 824 | 59 |
| after | 18 | 70 | 896 | 9.4 |
| `Multimap<UBigInt>` geo64, before | 29 | 31 | 903 | 18 |
| after | 20 | 26 | 905 | 12.5 |
| `Multimap<Varchar>` geo1, before | 76 | 81 | 271 | 39 |
| after | 6 | 22 | 276 | 3.6 |

The stream takes 3.5 times less room in a UBigInt geo1 leaf, so the leaves hold more
entries (the corrupt-store test's Multimap root went from 10 children to 8; the test reads
the count from the store now).

The SOs of sub-structures (`size_index()` and `sum_index()` of the SSRLE sequence,
`index()` of `PackedDataTypeBuffer`, `bitmap()` and `array()` of the optional buffer,
`PackedMap`'s keys and values) were made from a raw pointer, and `PkdRef(T*)` walked the
allocators up from it (`set_chain()`: a `find_element()` a level), about 200 instructions
a call. They take `data_.child<T>(slot)` now: the parent's chain and one slot more.
`set_chain()` in `frames_bench` UBigInt geo1 went from about 485M instructions to 90M.

| frames_bench, 200K values, all lines | after 5.5 | after 5.6 |
|---|---|---|
| `Multimap<UBigInt>` geo1 | 5.31G | 2.90G |
| `Multimap<UBigInt>` geo64 | 1.94G | 1.57G |
| `Multimap<Varchar>` geo1 | 4.82G | 3.73G |
| `Multimap<Varchar>` geo64 | 2.76G | 2.36G |

| frames_write_bench, 200K values | before | after |
|---|---|---|
| `Multimap<UBigInt>` geo1 | 2.96G | 2.26G (−24%) |
| `Multimap<UBigInt>` geo64 | 286M | 283M |
| `Multimap<Varchar>` geo1 | 5.65G | 5.00G (−11%) |

The 8K SSRLE probe (section 5.4; its runs do not change): access, rank, select 1036, 1439,
1511 → 846, 1078, 1172 instructions on geo1, 2862, 3418, 3679 → 2547, 2919, 3188 on geo64.

Time per op against 5.4's state (both 5.5 and 5.6; 1M values, load 17–30): UBigInt geo1
`get chunks` 5019 → 2484 ns, `frames/select` 6157 → 3326, `scan chunks` 964 → 96,
`keys walk` 2.7 → 1.1; Varchar geo1 `get chunks` 4492 → 3017; geo64 lines 1.1–1.4x.
`ctr::get` on UBigInt geo1 did not move (6435 → 6661): its cost is elsewhere.

What the reads spend now (UBigInt geo1, 2.90G): the frames API's own runs
(`Frame::runs_at<1>()` 504M, `SymbolSpan::rank/select` 298M) more than the packed level;
`values_chunk()` is 630 instructions a call.

### 5.7. The frames API: a run read alone; runs by their ranks, not symbol by symbol

`ctr::get` (a `RunRange`) and the entries' scan read a key's run by `Frame::runs_at<1>()`:
the runs of the whole frame, derived symbol by symbol (`Run::operator[]`, a modulo and a
pattern read a symbol) — about 12,600 instructions a lookup on UBigInt geo1, for one run.
`SymbolSpan`'s `rank()` and `select()` counted a literal symbol by symbol too: since 5.6
most of a leaf's structure is literals.

- `SymbolSpan::Run::count()` and a new `Run::select()` are the SSRLE run's own
  `rank_eq()` and `select_fw_eq()` (with one bit a symbol, a popcount and a bit select);
  `SymbolSpan::select()` takes the run's select.
- `Frame::derive_runs()` takes a literal's parents by the run's select and the child's
  entries before each by its rank.
- `Frame::run<N>(entry)` / `run_at<child>(entry)`: one parent's run, `{runs[entry],
  runs[entry + 1]}`; `head<N>()` / `head_at<child>()`: `runs[0]`. The first of them read
  in a frame is a pass over the structure's runs that stops at the run
  (`entries_before()`); a second derives the runs of the frame, so a scan that reads a
  frame's runs one by one does not pass the structure once a run. `RunRange` and
  `FrameSource`'s heads read them; a frame's last entry is `entry + 1 == size`.
- Tests: the frames tests encode leaves and symbol spans merged as a sequence merges
  them (literals) too; `run()` and `head()`, first in a frame and after, against `runs()`;
  `select()` of a subspan that starts inside a run.

| frames_bench, 200K values, all lines | after 5.6 | after 5.7 |
|---|---|---|
| `Multimap<UBigInt>` geo1 | 2.90G | 2.27G (−22%) |
| `Multimap<UBigInt>` geo64 | 1.57G | 1.47G |
| `Multimap<Varchar>` geo1 | 3.73G | 3.37G (−10%) |
| `Multimap<Varchar>` geo64 | 2.36G | 2.29G |

On UBigInt geo1 `runs_at<1>()` (504M) is now `derive_runs()` 24M and
`SymbolSpan::rank/select` 298M → 123M. Time per op against 5.4's state (`ad4cdf201`;
200K values, load 18–36): UBigInt geo1 `get ctr::get` 4555 → 1807 ns (it was 5312
before 5.7: now as fast as `get chunks`, 1683), `get frames/select` 4413 → 1884,
`run size ctr::get` 4534 → 1681, `scan entries` 21.4 → 18.4; Varchar geo1 `get
ctr::get` 3169 → 1965, `run size ctr::get` 3789 → 2499.

### 5.8. values_chunk(): the iterator states' pools

`values_chunk(idx)` of `Multimap<UBigInt>` geo1 cost about 1640 instructions a call in
`scan chunks` (callgrind, inclusive). A third of it was taking the values chunk's state from
its pool (`make_block_iterator_state()`, 630 a call):

- `ObjectPools::get_instance()` found the pool in an `unordered_map<std::type_index>`:
  `typeid(...).hash_code()` hashes the type's mangled name, hundreds of characters for a
  container's chunk — about 400 instructions a take. A pool type now has a dense number,
  given on its first use (`detail::pool_type_id<P>()`, a function-local static over one
  atomic counter), and an `ObjectPools` keeps its pools in a vector by that number.
- A pooled object's descriptor held its pool as a `boost::local_shared_ptr` made from
  `shared_from_this()`, a `boost::shared_ptr`: each conversion allocated a local count
  (`operator new` once a take). The descriptors of `SimpleObjectPool` and `HeavyObjectPool`
  hold a `boost::shared_ptr` now.

`values_chunk()` went to about 1100 instructions a call; `make_block_iterator_state()`
from 630 to 98. What is left is the leaf's work: the select of the key and the next one in
the structure stream (about 400), the copy of the path into the values chunk (113), the
substream dispatch (130). Every chunk and ride takes a state from a pool, so all lines gain:

| frames_bench, 200K values, all lines | after 5.7 | after 5.8 |
|---|---|---|
| `Multimap<UBigInt>` geo1 | 2.27G | 2.03G (−11%) |
| `Multimap<UBigInt>` geo64 | 1.47G | 1.35G (−8%) |
| `Multimap<Varchar>` geo1 | 3.37G | 3.04G (−10%) |
| `Multimap<Varchar>` geo64 | 2.29G | 2.07G (−10%) |

### 5.9. Against Memoria/Logos: a point find

Logos's ordered map (`<logos-repo>`, `stdlib/mem/bt`) gates its point read
(`tests/logos/ctr_point_parity_gate.sh`, ADR 0020 §10): 20K `u64 -> u64` entries, 4000
finds, `find` 10.1M instructions, about 2500 a find. The same in C++ (`Map<BigInt,
BigInt>`, keys `2i`, `find` + `is_found` + `current_value`, a probe beside
`frames_bench`'s build): 4624 a find at 20K entries, 6153 at 1M. Per root ride
(`ctr_ride_root<find_key>`, 3467 instructions, upserts' rides included):

| part | instructions a ride |
|---|---|
| the walk (`rides::walk`, the branches' and the leaf's searches) | 1560 |
| the walker's `set_path()`, the path vector | 500 |
| `memcpy` / `memset` (3 and 4 a ride: the walker's state) | 430 |
| the leaf prefix: `BranchPrefixFn` a level (`sum_sum`) | 260 |
| the root node, the state from its pool, `finish_ride()` | 290 |

Logos made two changes C++ has not:

- The point landing descends unranked (Logos d31702c32): no sum of the left siblings' sizes
  on the way down; the ordinal is resolved only when a read asks for it (2139 → 970
  instructions over `find` in its gate). C++ `ctr_ride_root()` sums `BranchPrefixFn` on
  every level for `iter_leaf_prefix()`, which a `find` / `values_chunk` / `ctr::get` does
  not read. `BlockIterState` already resolves an invalid prefix on a read, but by an uptree
  ride that searches every parent for the child's id; the ride's chosen indexes kept in the
  state would make the deferred prefix as cheap as the eager one.
- Binary search in the leaf and in the branches (Logos 167e3ab79, 4.8x on `find`): C++'s
  packed searches already are.

So the C++ excess is the walker's machinery (its state copied and cleared: 430; the path:
500) and the eager prefix (260), not the searches.

### 5.10. The ride from the root: the prefix pending; the walker's indexes and path

Three changes to `ctr_ride_root()` and the compiled walker (`rides/driver.hpp`), after 5.9:

- The prefix pending. `BlockIterState::iter_set_prefix_pending(chosen)` keeps the child
  the ride took at every level of the path (32-bit, up to 32 levels; deeper paths are
  summed at once); the prefix is summed from them (`BranchPrefixFn`, as the ride did) at
  its first read (`iter_leaf_prefix()`) or at the first change of the path (non-const
  `path()`), so it is always counted on the path it was taken on. `iter_prefix_valid()`
  is true for pending prefixes (they are known without a search for a child); a copy of
  the state (`iter_copy_path()`, the copy constructor) copies them pending;
  `set_path()`, `iter_invalidate_prefix()`, `reset_state()` drop them. With asserts
  on, the sum is checked against an uptree ride, as a stored prefix is. A point read
  (`find`, `values_chunk()`, `ctr::get`) sums none.
- The walker's indexes (`RideIndexes`): two arrays of 32 `size_t`, zeroed at the walker's
  construction and copied whole three times a ride (into the result, the `Expected`, out
  of it). The indexes are `uint32_t` now, not initialized; a copy copies the levels whose
  bit is set (the tree's height).
- The path. The walker built its path in a vector of its own, which the state then took
  by a move (the pooled state's vector freed, the walker's allocated). `rides::run_into()`
  builds the ride's path in a given one: `ctr_ride_root()` passes the state's, whose
  storage a pooled state keeps.

`Map<BigInt, BigInt>`, 20K entries, a `find` + `is_found` + `current_value` (the probe of
5.9): 4624 → 3737 instructions, at 1M entries 6153 → 4894. A root ride
(`ctr_ride_root<find_key>`) 3467 → 2653. What is left of it is the walk itself: a child
node a level (`ctr_get_node_child`, about 160), the root node (`ctr_get_root_node`, 147),
the binary searches through `access_data()`, the substream dispatches.

| frames_bench, 200K values, all lines | after 5.8 | after 5.10 |
|---|---|---|
| `Multimap<UBigInt>` geo1 | 2.03G | 1.91G (−6%) |
| `Multimap<UBigInt>` geo64 | 1.35G | 1.24G (−8%) |
| `Multimap<Varchar>` geo1 | 3.04G | 2.92G (−4%) |
| `Multimap<Varchar>` geo64 | 2.07G | 1.99G (−4%) |

### 5.11. The root node cached; a child node

`ctr_get_root_node()` took the root from the store on every ride from the root
(`store().getBlock(root_)`: a virtual call, a block handle from the snapshot's pool, the
block's count raised) and checked it (a root, of this container): 147 instructions. The
container keeps the checked root's handle now (`CtrCore::root_node_`) and returns it
while its id is the container's root: `set_root()` and `set_root_id()` drop it, and so
does `internal_detouch_from_store()`; a container without its store's holder (the
snapshot's root map) does not keep one, since a handle is the store's and is released
after it. The handle is declared after the store's holder, so released before it. A live
container holds its root block's count one higher, as an iterator holds its path's. The
kept root is checked as a read one is (a root, of this container: a block can change in
place under a handle; `corrupt: a root not marked root` does that), and dropped when it
fails the check.

With the root kept, a mutation reads fewer blocks, and the fault test that fails the n-th
read (`faults: a failed read in a mutation fails it and the snapshot`) put its failure
in `ctr_check_path_in_tree()`, the debug check after a removal. It read the nodes by
`value_or_throw()`: the error left the mutation as an exception past
`mutation_value_or_throw()`, and the snapshot was not failed. It returns `Expected<void>`
now; a read's error goes the mutation's way, a mismatch is still a panic.

`Map<BigInt, BigInt>` find (5.9's probe), 20K entries: 3737 → 3602 instructions; 1M:
4894 → 4759. `frames_bench` UBigInt geo1 1.91G → 1.90G (its point reads are fewer than
its scans).

A child node (`ctr_get_node_child_into()`, about 175 a level) is left as it is: 86 of
it is the function itself, straight-line (the child's 32-byte id read, the checks that
join two blocks: this container's, one level down, not a root); 75 is the store's
`getBlock()` (the virtual call and the handle from the snapshot's pool), a change of the
store interface.

The store's part of a read is about 108 (the handle's construction, the atomic count, its
release). A find with the root kept reads one block at 20K entries (the leaf, which the
iterator keeps) and two at 1M. A descent without handles is designed, not built:
docs/descriptorless-descent.md.

### 5.12. The key search over a resolved column (4.2)

The key search of a node (`find_gt_fw_max()` / `find_ge_fw_max()` of
`PackedDataTypeBuffer`, the MAX ordering: the keys of a `Map` leaf and of the branches,
through `MaxBufferQuery::max_search()`; the optional buffer of a `Multimap` branch searches
its array the same way) was `std::upper_bound` / `std::lower_bound` over the column's
iterator. Each probe was an `access()`, and each `access()` resolved the block's chain of
allocators (4.2): `access_data()` was the largest single function of a `Map` find, 526
instructions of 3602. A column of numbers is searched over its span now (`ScanBySpan`, as
the sums of 5.4); other columns (`Varchar`) by `bound_resolved()`, a binary search over the
struct resolved once, a row's view made from its dimensions at the struct's address.

| | 5.11 | 5.12 |
|---|---|---|
| `Map<BigInt, BigInt>` find, 20K entries | 3602 | 2639 |
| `Map<BigInt, BigInt>` find, 1M entries | 4759 | 3406 |
| `frames_bench` UBigInt geo1 (all lines) | 1.896G | 1.791G |
| `frames_bench` UBigInt geo64 | 1.225G | 1.147G |
| `frames_bench` Varchar geo1 | 2.908G | 2.765G |
| `frames_bench` Varchar geo64 | 1.971G | 1.859G |

The rest of 4.2 needs nothing more: the scans and sums of numbers went over spans in 5.4,
the sub-structures' SOs take their parent's chain in 5.6, and what still calls `access()` is
a single read (a chunk's current key and value) or a maintenance loop. `packed_bench` "read
all" (an `access()` per element) is 0.8 ns now (1.4–1.8 in P1).

### 5.13. A structure's reference from a top-level allocator

A node dispatcher makes each substream's SO from the node's allocator and the slot
(`PkdRef(alloc, idx)`), and that constructor called `set_chain()`: out of line, a zeroed
array for the slots up, the walk up to the top allocator. A tree node's allocator is the
top one, so the walk did nothing, and the call cost about 29 instructions, 9 or 10 times a
`Map` find (the leaf's keys, values and sizes; a branch's keys and sizes). The constructor
takes a top-level allocator inline now (the chain is the slot); `set_chain()` is the
nested case's, out of line.

| | 5.12 | 5.13 |
|---|---|---|
| `Map<BigInt, BigInt>` find, 20K entries | 2639 | 2354 |
| `Map<BigInt, BigInt>` find, 1M entries | 3406 | 3021 |
| `frames_bench` UBigInt geo1 | 1.791G | 1.695G |
| `frames_bench` UBigInt geo64 | 1.147G | 1.062G |
| `frames_bench` Varchar geo1 | 2.765G | 2.656G |
| `frames_bench` Varchar geo64 | 1.859G | 1.745G |

### 5.14. The walker's state: C++26's zeroed locals; the paths it did not need

GCC 16 in C++26 mode implements erroneous behaviour (P2795): an automatic variable that its
initialization leaves partly unwritten is zeroed first. `RideIndexes` keeps its arrays
unwritten on purpose (a bit a level says which entries are set, 5.10), so every local that
held one was zeroed whole by a call to `memset`: the walker in `run_into()` / `run_at()`
(360 bytes), the `CompiledResult` built from an aggregate temporary (368), the result
`LOGOS_TRY` took in `ctr_ride_root()` and `ctr_ride_from()` (its declared copy). Three
`memset` calls a find, about 220 instructions with the copies. A minimal case
(`struct W { void* p; Idx idx; }` with `Idx` user-constructed and unwritten): `W w(q)` calls
`memset`, `W w [[indeterminate]] (q)` does not; an aggregate temporary of a class with a
non-trivial member is zeroed too, `std::in_place` construction is not.

- The walkers are `[[indeterminate]]`; the results are built in place
  (`Expected<...>(std::in_place, ...)`); the rides' results in `bt_c_find.hpp` are read in
  place, `[[indeterminate]]`, without `LOGOS_TRY`'s copy.
- A ride from the root copied its empty start path into the state's (`path_ =
  start_path_`: the vector's elements destroyed, then constructed again by the resize). It
  empties the path in place now (`take_start_path()`).
- The walker kept a path of its own even when it built the ride's in an iterator's
  (`run_into()`); `run_into()`'s result had an empty path too, and `ctr_ride_root()` an
  empty start path: three vectors made and destroyed a find. The walker builds its path in
  the one it is given (`run_at()` gives its local); `run_into()` returns a `RideOutcome`
  (the result and the indexes); the empty start path is a static.

| | 5.13 | 5.14 |
|---|---|---|
| `Map<BigInt, BigInt>` find, 20K entries | 2354 | 2026 |
| `Map<BigInt, BigInt>` find, 1M entries | 3021 | 2686 |
| `frames_bench` UBigInt geo1 | 1.695G | 1.654G |
| `frames_bench` UBigInt geo64 | 1.062G | 1.020G |
| `frames_bench` Varchar geo1 | 2.656G | 2.611G |
| `frames_bench` Varchar geo64 | 1.745G | 1.694G |

Other locals with unwritten members are zeroed the same way wherever they are; a profile
shows them as `memset` called from the function that declares them.

### 5.15. The batch input's structure stream as runs (F5.2)

`IOSSRLEBuffer`, the structure stream of a BTFL batch input, was a packed SSRLE sequence. A
producer's runs were gathered in a vector, encoded into the sequence at the end of every
batch (`reindex()`: `prepare_insert` and `commit_insert` of the whole batch), decoded again
for the rank index (`build_index()`), and decoded once more for every slice a leaf took
(`symbol_runs()`, at every size the leaf fill tried). Nothing read the packed form itself.
Now the buffer is the runs: merged as they are appended (`SSRLERun::merge`, as a leaf's
compaction merges them), indexed by where each ends and the ranks before it, sliced by a
binary search. `reindex()` does nothing; `symbol()`, `rank_to()` and `symbol_runs()` need no
reindex. Laws against a model of the symbols: `tests/unit/ssrle_buffer_test.cpp`.

Merging only the cheap cases (the same pattern, two literals) was tried: it left more runs,
and the leaf's compaction paid more than the buffer saved (`Multimap<UBigInt>` geo 1, a
clone: 380 against 352 instructions per value).

The probe: `frames_write_bench 100000 1 "<line>"` under callgrind with
`--collect-atstart=no`; the benchmark counts only the line's operation
(`CALLGRIND_TOGGLE_COLLECT` around it). Subtracting a run of no line from a run of one does not
isolate it: the runs before it leave the heap in another state, and `malloc_consolidate`
moved by up to 110 instructions per element between them. Instructions per value of the
input (10^5 values; a multimap's keys are counted in the elements, not here):

| `frames_write_bench` | before | after | |
|---|---|---|---|
| `Multimap<UBigInt>` geo1, build range | 428 | 344 | -20% |
| `Multimap<UBigInt>` geo1, clone entries | 1007 | 951 | -6% |
| `Multimap<UBigInt>` geo1, clone source | 441 | 351 | -20% |
| `Multimap<UBigInt>` geo1, merge source | 1149 | 1094 | -5% |
| `Multimap<UBigInt>` geo64, build range | 103 | 91 | -12% |
| `Multimap<UBigInt>` geo64, clone source | 107 | 95 | -11% |
| `Multimap<UBigInt>` geo64, merge source | 122 | 110 | -9% |
| `Multimap<Varchar>` geo1, build range | 1064 | 900 | -15% |
| `Multimap<Varchar>` geo1, clone entries | 1730 | 1655 | -4% |
| `Multimap<Varchar>` geo1, clone source | 917 | 833 | -9% |
| `Multimap<Varchar>` geo1, merge source | 2014 | 1939 | -4% |
| `Multimap<Varchar>` geo64, build range | 395 | 326 | -18% |
| `Multimap<Varchar>` geo64, clone source | 332 | 307 | -7% |
| `Multimap<Varchar>` geo64, merge source | 360 | 335 | -7% |

(Merges by I and by B blocks cost the same within 0.1%: a merge does not copy column slices
yet, F5.4.)

The leaf fill's sizes, the other half of F5.2 as written: before this change the tries
(`try_insert_buffer`, its prepares and commits) were 4% of a whole run of the UBigInt geo 1
lines; trying fewer sizes is not worth its code now. What a clone of UBigInt geo 1 costs
after it: the source's `GroupSource::fill` and the frames' `derive_runs` (F5.3, F5.4), the
leaf's SSRLE `edit_tail` with its compaction, and `PackedAllocator::resize_block`.

### 5.16. Sources of frames and merges by slices (F5.3, F5.4)

`FrameSource<C>` (one source for every schema of one stream, or of a root and a stream in
its runs) replaced `ChunkSource` and `GroupSource`: a batch takes each column as slices of
the source frames' columns (`BatchDTBuffer::append(DTColumn)`, a column's bytes at once)
and a multimap's structure as slices of the frames' structure columns as they are
(`IOSSRLEBuffer::append(SymbolSpan)`), with no runs derived from it and re-encoded.

Merges (`set_union`, `set_intersection`, `set_difference`) were generators of entries, and a
batch from them put entry by entry. `MergeSource` copies a range of one side below the
other's next key as slices of its frame. Searching for the range at every key was most of
what keys interleaved one by one cost (Map<BigInt, BigInt> 316 instructions per entry
against 173 before), and a range of fewer than 8 entries by slices cost more than by
entries; the merge is now timsort's: entry by entry until one side has given 8 in a row,
then a galloping search. Instructions per value (a map's: per entry), the probe of 5.15;
merge/I is two sides' keys interleaved one by one, merge/B in blocks:

| `frames_write_bench` | before | after | |
|---|---|---|---|
| `Multimap<UBigInt>` geo1, clone source | 351 | 239 | -32% |
| `Multimap<UBigInt>` geo1, merge/I source | 1094 | 1003 | -8% |
| `Multimap<UBigInt>` geo1, merge/B source | 1094 | 232 | -79% |
| `Multimap<UBigInt>` geo64, clone source | 95 | 96 | +1% |
| `Multimap<UBigInt>` geo64, merge/B source | 110 | 97 | -12% |
| `Multimap<Varchar>` geo1, clone source | 833 | 707 | -15% |
| `Multimap<Varchar>` geo1, merge/I source | 1939 | 1872 | -3% |
| `Multimap<Varchar>` geo1, merge/B source | 1938 | 710 | -63% |
| `Multimap<Varchar>` geo64, merge/B source | 334 | 316 | -5% |
| `Map<BigInt>`, clone source | 68 | 69 | +2% |
| `Map<BigInt>`, merge/I source | 173 | 142 | -18% |
| `Map<BigInt>`, merge/B source | 173 | 70 | -59% |
| `Map<Varchar>`, clone source | 397 | 402 | +1% |
| `Map<Varchar>`, merge/I source | 894 | 877 | -2% |
| `Map<Varchar>`, merge/B source | 892 | 416 | -53% |

A merge by blocks now costs about what a clone does. A map's clone lost 1–2%: the old
`ChunkSource` read the chunk's spans, `FrameSource` a frame loaded with every column
(`request_all()`); left as it is.

### 5.17. The batch insert into leaves (L0)

After F5 the leaf's SSRLE insert itself (`prepare_insert`, `commit_insert`, `edit_tail`) was
9% of a clone of `Multimap<UBigInt>` geo 1: it already edits from the run before the place
on. The rest of the batch insert was elsewhere, and five changes took it:

- A branch node's insert reindexed its sums by removing the index block, allocating it
  again and inserting every sum (`PackedDataTypeBufferSO::reindex_sum`): 14% of the clone.
  An index of as many spans is now written in place, from the span of the inserted row on
  (`reindex_sum(from_row)`, called by `commit_insert`).
- The source read a frame's runs by `run_at()`, which derives the runs of the whole frame
  at its second read: 17%. `Frame::runs_span_at<child>(first, last)` gives where the runs
  of a range of entries start and end in one pass over the structure, deriving nothing.
- The input buffer's structure index (`IOSSRLEBuffer`, 5.15) was rebuilt from all its runs
  at every fill; it is extended from the first run the appends changed, at the first query
  after them, and a pattern's ranks of two symbols are a `popcount`. Kept at every append it
  cost more: a literal that grows by a symbol an append was counted again each time (Multimap
  UBigInt geo 1 build: 669 instructions per value).
- `BatchDTBuffer::append` of a fixed-size column slice pushed its values one by one; it
  inserts them at once (a variable-size column's offsets too).
- The leaf fill tried sizes by a binary search, and every try that fit was committed: about
  ten inserts a leaf, of half, a quarter, ... of the batch, each editing the leaf's SSRLE tail
  and resizing its blocks. Now the size is guessed from the leaf's free bytes over the bytes
  an element took (the inserts of the fill so far); a guess that does not fit is halved, and
  the whole batch is not tried when the guess says it does not fit (a failed prepare of a
  batch costs as a successful one). Aiming at the free-space threshold instead of the whole
  free space left a tenth of the room each time: 4597 inserts instead of 2074, and 26% more
  instructions.

Instructions per value (a map's: per entry), the probe of 5.15, before (5.16) and after:

| `frames_write_bench` | before | after | |
|---|---|---|---|
| `Multimap<UBigInt>` geo1, build range | 349 | 307 | -12% |
| `Multimap<UBigInt>` geo1, clone source | 239 | 130 | -45% |
| `Multimap<UBigInt>` geo1, merge/B source | 232 | 158 | -32% |
| `Multimap<UBigInt>` geo64, build range | 91 | 67 | -26% |
| `Multimap<UBigInt>` geo64, clone source | 96 | 64 | -34% |
| `Multimap<Varchar>` geo1, build range | 923 | 769 | -17% |
| `Multimap<Varchar>` geo1, clone source | 707 | 487 | -31% |
| `Multimap<Varchar>` geo64, build range | 325 | 245 | -25% |
| `Multimap<Varchar>` geo64, clone source | 308 | 221 | -28% |
| `Map<BigInt>`, build range | 83 | 83 | 0% |
| `Map<BigInt>`, clone source | 69 | 51 | -26% |
| `Map<BigInt>`, merge/B source | 70 | 52 | -26% |
| `Map<Varchar>`, build range | 552 | 491 | -11% |
| `Map<Varchar>`, clone source | 402 | 323 | -20% |
| `Map<Varchar>`, merge/B source | 416 | 338 | -19% |

(`Map<BigInt>` build: a leaf of fixed-size entries is filled by `fill_fixed`, untouched.)

What a clone of UBigInt geo 1 costs now: the leaf inserts (`try_insert_buffer`) 21%, a new
node's block (`createNonRootNode`, most of it the `calloc` that zeroes it) 19%, the source's
copy 15%, `PackedAllocator::resize_block` 14%.

### 5.18. `resize_block`: a branch node's children in groups

Status: done, 2026-12-04.

Of the 14% of `PackedAllocator::resize_block` in a clone of UBigInt geo 1, half came from
branch nodes: the batch insert put a node's children in one by one
(`ctr_insert_subtree` of variable-size branches), and each child grew every stream of the
node (the keys' optional buffer, both sums and their indexes, the values) and so moved the
node's blocks after it: 908 inserts, about 2750 instructions each. Three changes:

- `BranchNodeSO::insert_entries(idx, n, keys(i), value(i))` inserts n entries: all of them
  or none (a FAILURE is decided by the prepare steps, before anything changes). Each stream
  grows once and reindexes once.
- `ctr_insert_subtree` of variable-size branches puts children that are leaves in groups.
  As the leaf fill (5.17): the first child alone, then a group of the node's free bytes
  over the bytes a child took so far, 95% of it; a group that does not fit is halved, and
  the node is full when one child does not. The children made and not taken go back to the
  provider (its checkpoint before the first of them). Subtrees still go one by one: one is
  built when it is made, and building one that does not fit costs. (Fixed-size branches
  took groups of 32 already.)
- `PackedDataTypeOptBufferSO::prepare_insert`/`commit_insert` of more than one row took the
  array's values by `select(row_at + i)` of the bitmap: right only for a single row or rows
  all set and not at the end. Their array's i-th value is now the i-th set one of the rows
  (a test: `packed_opt_buffer_test.cpp`, rows set and empty at the start, the middle, the
  end).

And `PackedAllocator::move_elements_up/down` move the elements after the resized one by one
`memmove` (they are contiguous) instead of one an element: the calls went from 25394 to
8216, the instructions did not change (the bytes moved are the cost).

The probe of 5.15, before (5.17) and after:

| `frames_write_bench` | before | after | |
|---|---|---|---|
| `Multimap<UBigInt>` geo1, build range | 307 | 282 | -8% |
| `Multimap<UBigInt>` geo1, clone source | 131 | 106 | -19% |
| `Multimap<UBigInt>` geo1, merge/B source | 159 | 134 | -16% |
| `Multimap<UBigInt>` geo64, build range | 68 | 55 | -18% |
| `Multimap<UBigInt>` geo64, clone source | 64 | 52 | -19% |
| `Multimap<Varchar>` geo1, build range | 770 | 690 | -10% |
| `Multimap<Varchar>` geo1, clone source | 488 | 408 | -16% |
| `Multimap<Varchar>` geo64, build range | 245 | 203 | -17% |
| `Multimap<Varchar>` geo64, clone source | 221 | 180 | -19% |
| `Map<BigInt>`, build range | 84 | 84 | 0% |
| `Map<BigInt>`, clone source | 51 | 52 | 0% |
| `Map<BigInt>`, merge/B source | 52 | 53 | 0% |
| `Map<Varchar>`, build range | 491 | 476 | -3% |
| `Map<Varchar>`, clone source | 324 | 309 | -5% |
| `Map<Varchar>`, merge/B source | 338 | 321 | -5% |

(`Map<BigInt>`: fixed-size branches.) In time the gain is larger: a clone of Varchar geo 1
went from 37.7 to 22.1 ns a value, of UBigInt geo 1 from 10.8 to 9.7.

`resize_block` is now 7.5% of the clone (0.79 M instructions of 1.81 M), from the leaf
inserts; the branch inserts of the batch went from 3.47 M to 0.96 M. A new block's zeroing
stays: a new block in a known state is the store's contract, and it is done once (the
`calloc`); with the header alone zeroed the clone took 112 instructions a value instead of
131, the time did not change measurably.

### 5.19. The leaf insert's structure stream

Status: done, 2026-12-04.

Of a clone of UBigInt geo 1 after 5.18, the leaf inserts (`try_insert_buffer`) took a
quarter: 2.69 M instructions in 1262 inserts (882 leaves, the guess of 5.17 fills one in
1.4 inserts), and two thirds of them were the structure stream's, not the data's. An insert
of a slice of the batch's runs (about 120 symbols in 12.5 runs) went through four vectors:
the slice (`IOSSRLEBuffer::symbol_runs`, grown by `push_back`), the leaf's decoded tail, its
two halves, and the result the runs were copied into once more; the result was compacted
with two merges tried for every run. Three changes:

- `IOSSRLEBuffer::symbol_runs_to(out, start, size)` appends the slice to a vector, its room
  reserved once (the runs it touches, and the pieces of the cut ones).
  `PackedSSRLESeqSO::edit_tail_by(start, end, append_runs)` cuts the decoded tail in place:
  the part before the place stays in the vector the result is built in, the part after it
  is kept aside (none at a leaf's end, the fill's case), and `append_runs` writes the new
  runs into it. `prepare_insert_io_substream` passes the buffer's slice so: one vector.
- `SSRLERunTraits::compactify_runs` merges the last run backwards only after a merge: a run
  that did not merge would try the pair that has just failed, and a failed merge changes
  nothing. The result is the same; the merges tried are half.
- A leaf's entry for its parent (`leaf_max_entry`) asked an SSRLE sequence for the count of
  each symbol by `sum(s)`: a scan of the runs for each symbol where the sequence has no
  index. `PackedSSRLESeqSO::sums(out)` counts them all in one pass (`ranks(size())`), and the
  adapter uses it where a struct has it.

A test against a model: `ssrle_seq_insert_test.cpp`, slices of a buffer cut inside runs
inserted at the start, the middle and the end, with `sums()` and `rank(size(), s)` checked
after each.

The leaf inserts went from 2.69 M to 2.09 M instructions, their structure stream from 1.70 M
to 1.13 M; the leaf entries' counts from 0.39 M to 0.18 M. The probe of 5.15, before (5.18)
and after:

| `frames_write_bench` | before | after | |
|---|---|---|---|
| `Multimap<UBigInt>` geo1, build range | 282 | 275 | -3% |
| `Multimap<UBigInt>` geo1, clone source | 106 | 98 | -8% |
| `Multimap<UBigInt>` geo1, merge/B source | 134 | 126 | -6% |
| `Multimap<UBigInt>` geo64, build range | 55 | 50 | -8% |
| `Multimap<UBigInt>` geo64, clone source | 52 | 47 | -10% |
| `Multimap<Varchar>` geo1, build range | 690 | 677 | -2% |
| `Multimap<Varchar>` geo1, clone source | 408 | 395 | -3% |
| `Multimap<Varchar>` geo64, build range | 203 | 195 | -4% |
| `Multimap<Varchar>` geo64, clone source | 180 | 172 | -5% |
| `Map<BigInt>`, build range | 84 | 84 | 0% |
| `Map<BigInt>`, clone source | 52 | 52 | 0% |
| `Map<BigInt>`, merge/B source | 53 | 53 | 0% |
| `Map<Varchar>`, build range | 476 | 476 | 0% |
| `Map<Varchar>`, clone source | 309 | 309 | 0% |
| `Map<Varchar>`, merge/B source | 321 | 321 | 0% |

(Maps have no structure stream.) In time the change is within the noise of a loaded machine
(load 21): a clone of UBigInt geo 1 took 9.1 ns a value instead of 9.2, of Varchar geo 1
23.4 instead of 23.4.

What is left of a leaf insert is linear in what it inserts: the runs decoded, sized
(`compute_size`) and written (`write_segments_to`), about 70 instructions a run; the data
copied; and `resize_block` of the leaf's three blocks (0.45 M), each moving the blocks
after it.

### 5.20. The batch's structure stream from frames

Status: done, 2026-12-04.

A clone (and a merge by slices) builds the batch's structure stream from the frames'
structure columns: `IOSSRLEBuffer::append(SymbolSpan)` of a slice of a frame, about 9 of a
source leaf's runs of some 50 symbols each, 425 times in a clone of UBigInt geo 1. It took
7.5% of the clone (0.74 M instructions), and counting a frame's runs of entries
(`SymbolSpan::Run::count`) 2.8% more. Three changes:

- The span's whole runs after its first are taken as they are (`append_as_is`): they come
  compacted from a leaf, and merging them tried pairs that do not merge. The first one, and
  the pieces of a run the span cuts, are merged as before: they meet the buffer's last run,
  or a piece of their own run. Any runs are a valid buffer; merging is for fewer of them.
- `IOSSRLEBuffer::append(run)` merges backwards only after a merge, as `compactify_runs`
  does (5.19); it is `always_inline`: a producer's `append_run` folds the merge to the
  branch its runs take, and called, `append(run)` cost a build of UBigInt geo 1 20
  instructions a value.
- `SSRLERunCommonTraitsBase::rank_eq` of a repeated pattern counted the pattern by this
  class's `pattern_rank`, symbol by symbol, not the traits' (a popcount of two symbols,
  `ssrle_1bps.hpp`). A test: `ssrle_run_rank_test.cpp`, `rank_eq(i, s)` of every `i` and
  `full_rank_eq` against the symbols, of 1, 2 and 4 bits a symbol.

`append(SymbolSpan)` went from 0.74 M to 0.43 M instructions, `Run::count` from 0.27 M to
0.18 M. The probe of 5.15, before (5.19) and after:

| `frames_write_bench` | before | after | |
|---|---|---|---|
| `Multimap<UBigInt>` geo1, build range | 275 | 271 | -1% |
| `Multimap<UBigInt>` geo1, clone source | 98 | 92 | -6% |
| `Multimap<UBigInt>` geo1, merge/B source | 126 | 115 | -9% |
| `Multimap<UBigInt>` geo64, build range | 50 | 48 | -5% |
| `Multimap<UBigInt>` geo64, clone source | 47 | 41 | -12% |
| `Multimap<Varchar>` geo1, build range | 677 | 652 | -4% |
| `Multimap<Varchar>` geo1, clone source | 395 | 389 | -1% |
| `Multimap<Varchar>` geo64, build range | 195 | 193 | -1% |
| `Multimap<Varchar>` geo64, clone source | 172 | 166 | -3% |
| `Map<BigInt>`, build range | 84 | 84 | 0% |
| `Map<BigInt>`, clone source | 52 | 52 | 0% |
| `Map<BigInt>`, merge/B source | 53 | 53 | 0% |
| `Map<Varchar>`, build range | 476 | 476 | 0% |
| `Map<Varchar>`, clone source | 309 | 309 | 0% |
| `Map<Varchar>`, merge/B source | 321 | 321 | 0% |

In time, ns a value (three runs, load about 11): a clone of UBigInt geo 1 8.33 → 8.17, of geo
64 7.60 → 7.22, a merge/B of geo 1 8.59 → 8.29.

A frame's structure is still read three times by a copy of its entries: for the runs'
bounds (`runs_span_at`), for the slice (`subspan`) and by the append; one pass a frame, not
one an entry (313 copies of 425 frames), about 4% of the clone.

### 5.21. The order check of keyed batches

Status: done, 2026-12-04.

`ordered_batches()` (docs/ctr-api-design.md, section 5) checks each batch of a keyed
container: its keys strictly increasing, after the key before the batch's place, before
the key after it. It checked a key a step: the key before it got again, the comparison,
then the upper bound. 10% of a clone of UBigInt geo 1 (1.0 M instructions, 10 a key). Now:

- The first key out of order is looked for first (`first_not_increasing`). Where the keys
  are contiguous (`BatchDTBuffer::span()` of a fixed-size datatype), all pairs are compared
  without an exit, a loop the compiler vectorizes, and the first bad pair is searched for
  only when there is one. A search that stops at the first (`std::adjacent_find`) took 7
  instructions a key: its vector form needs the keys 32-byte aligned and fell back to the
  scalar loop. Otherwise a key a step, the one before it kept.
- The upper bound: the keys before the first out of order increase, so only the last of
  them is compared with it; the first not before it is looked for when that one is not.

The error is the one the key-by-key check found first, at the same key. A test against it:
`ordered_batches_test.cpp`, batches of BigInt and Varchar keys with keys repeated, swapped
and out of bounds, the messages compared, and the next batch checked after the last key.

The check went from 1.0 M to 0.23 M instructions (2.3 a key); of Varchar keys from 3.7 M
to 2.9 M (the comparisons of strings stay). The probe of 5.15, before (5.20) and after:

| `frames_write_bench` | before | after | |
|---|---|---|---|
| `Multimap<UBigInt>` geo1, build range | 271 | 264 | -3% |
| `Multimap<UBigInt>` geo1, clone source | 92 | 84 | -8% |
| `Multimap<UBigInt>` geo1, merge/B source | 115 | 107 | -7% |
| `Multimap<UBigInt>` geo64, build range | 48 | 48 | 0% |
| `Multimap<UBigInt>` geo64, clone source | 41 | 41 | 0% |
| `Multimap<Varchar>` geo1, build range | 652 | 644 | -1% |
| `Multimap<Varchar>` geo1, clone source | 389 | 381 | -2% |
| `Multimap<Varchar>` geo64, build range | 193 | 193 | 0% |
| `Multimap<Varchar>` geo64, clone source | 166 | 166 | 0% |
| `Map<BigInt>`, build range | 84 | 75 | -11% |
| `Map<BigInt>`, clone source | 52 | 43 | -17% |
| `Map<BigInt>`, merge/B source | 53 | 44 | -17% |
| `Map<Varchar>`, build range | 476 | 468 | -2% |
| `Map<Varchar>`, clone source | 309 | 301 | -3% |
| `Map<Varchar>`, merge/B source | 321 | 313 | -2% |

(geo 64: few keys.) In time, on a loaded machine (load 30–37, three runs; the absolute
numbers are high), ns a value: a clone of Map<BigInt> 18.4 → 17.7, of Multimap<UBigInt> geo 1
14.2 → 13.5.

### 5.22. Copying a source: the runs' bounds, a child's place, the bytes of a batch

Status: done, 2026-12-04.

A clone's copy of its source (`put_batches` of a `FrameSource`) took a quarter of the
clone of UBigInt geo 1 (2.09 M instructions); the data's bytes were 0.17 M of it. Three
changes, and one found on the way:

- `Frame::runs_span_at(first, last)` of a range to the frame's end (`last` the parent's
  entries of the frame): its end is the child's entries of the frame (`streams_[child].size`),
  and the scan of the structure stops at `first`. A copy takes its frames whole mostly
  (313 copies of 425 frames), and the scan went over all of the structure for the end: 4709
  runs decoded, 9309 counts, now 1531 and 3371. A debug build checks the end against the
  scan.
- `UID256::operator==` compares the atoms from the first, which tells blocks apart (a
  random id's, the value of a typed one), and stops at the first unequal: a search of a
  child in its parent (`find_child_idx`, the next leaf's path) rejected a child in four
  compares, 12 instructions. `ctr_get_child_idx` went from 0.12 M to about 0.06 M.
- `BatchDTBuffer` of a variable-size datatype keeps its bytes in a room that grows by
  doubling and is kept by a clear, with their size apart, and appends by a copy into it.
  It appended by `vector::insert` at the end, the general range insert, out of line; with
  the change above the compiler stopped inlining the append into a producer's loop, and a
  build of Multimap<Varchar> geo 1 went from 644 to 657 (an `always_inline` made it 690:
  the range insert went out of line twice). With the room, a build of Map<Varchar> went
  from 468 to 370.

The probe of 5.15, before (5.21) and after:

| `frames_write_bench` | before | after | |
|---|---|---|---|
| `Multimap<UBigInt>` geo1, build range | 264 | 264 | 0% |
| `Multimap<UBigInt>` geo1, clone source | 84 | 80 | -6% |
| `Multimap<UBigInt>` geo1, merge/B source | 107 | 103 | -4% |
| `Multimap<UBigInt>` geo64, build range | 48 | 48 | 0% |
| `Multimap<UBigInt>` geo64, clone source | 41 | 39 | -6% |
| `Multimap<Varchar>` geo1, build range | 644 | 594 | -8% |
| `Multimap<Varchar>` geo1, clone source | 381 | 374 | -2% |
| `Multimap<Varchar>` geo64, build range | 193 | 190 | -2% |
| `Multimap<Varchar>` geo64, clone source | 166 | 163 | -2% |
| `Map<BigInt>`, build range | 75 | 75 | 0% |
| `Map<BigInt>`, clone source | 43 | 42 | -2% |
| `Map<BigInt>`, merge/B source | 44 | 43 | -2% |
| `Map<Varchar>`, build range | 468 | 370 | -21% |
| `Map<Varchar>`, clone source | 301 | 298 | -1% |
| `Map<Varchar>`, merge/B source | 313 | 309 | -1% |

In time, ns a value, three runs on a loaded machine (load from 34 down to 8 during the
runs, so roughly): a build of Map<Varchar> 207 → 160, a clone of Multimap<UBigInt> geo 1
9.8 → 7.6, a build of Multimap<Varchar> geo 1 104 → 105 (no change).

What is left of the copy (1.62 M) is mostly the work itself: the structure's runs decoded
and appended (0.43 M, about 90 instructions a run, spread over the decoding), the columns'
bytes (0.17 M), loading the frames (0.23 M) and the next leaf's path (0.14 M; a child's
index in its parent is still searched for, a path does not keep it).

### 5.23. The next leaf's path: a child's index from a hint

Status: done, 2026-12-04.

`ctr_get_next_node` (and `ctr_get_prev_node`) searched the parent's children for the
node's id at every step, though the walk had put the node there itself one step before.
A `TreePath` now keeps, per level, the index a walk put its node at
(`child_idx_hint`, an array in place for 16 levels: a vector of them was an allocation at
every copy of a path, and a chunk's iterator copies one a leaf). The hint is a hint only:
the nodes of a path are set through `operator[]` by any code, so
`ctr_get_child_idx_in_path` checks the child's id at the hinted index
(`find_child_idx(id, hint)` of a branch) and searches when it is not there. The uptree
prefix of an iterator (`level_prefix`) and the walk over a stream's nonempty subtrees
(`ctr_get_next_node_in`) take the index the same way.

Indexes were once kept in a path and taken out: keeping them right through inserts and
removals (splits, merges, a node's copy on write) was the hard part. A hint does not have
to be kept right. Nothing but the walks writes one, and an insert or a removal that moves
a path's nodes leaves the hints as they were. A hint is taken only where the parent holds
the child at it, and a child is in its parent once, so a taken hint is the index the
search gives; a stale one is a search. A debug build checks it: the index from the hint
against the search's, at every call. The container tests (unit, model, rides: 478) went
through it 23.5 M times: 4.3 M with no hint, 15.7 M with a right one, 3.5 M with a stale
one that was rejected, and no disagreement.

In a clone of Multimap<UBigInt> geo 1 (100000 values, about 220 leaves),
`ctr_get_next_node` went from 141 K to 95 K instructions and `next_chunk` from 282 K
to 240 K: 0.4 instructions a value (79.5 → 79.2). The rest of the probe is unchanged
(within 0.5%). The step is small because a leaf holds hundreds of values; what remains of
the next leaf's path is the child's fetch from the store (`ctr_get_node_child_into`, 40 K)
and the iterator's path copy (33 K).

## 6. Steps

- P1. The benchmark and the baseline: `packed_bench` extended (section 1); profiles; the
  code of the hot functions read. The findings, with numbers, here.
- P2. Fixes, one structure at a time, each measured by `packed_bench` and by the container
  benchmarks: SSRLE insert from the place; incremental reindex where the index allows it;
  the allocator; what the code reading finds.
- P3. L0's leaf fill: a capacity estimate before the tries (the structs can say how much
  of a batch fits), fewer prepares.
