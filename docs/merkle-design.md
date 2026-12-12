# Block hashes and the Merkle tree

Status: **accepted** 2026-12-09; **stages 1-4 done** 2026-12-09 (sections 6-10); stage 3 was
revised by the owner the same day (2.5: hashes at the write, W1-W3; section 9). It is steps 1-3 of
[block-format-design.md](block-format-design.md) (BlockFormat, ChildRef, HashRef) with the
owner's answers of 2026-12-09; that draft's Placement and DeviceSet stay deferred. Fanout is
not a concern (owner, 2026-12-09).

Owner's decisions (2026-12-09):

- the hash is **XXH3-128** (integrity and snapshot comparison, not authenticity);
- a child's hash lives **in its parent's reference**, in every profile (the fanout cost is
  accepted);
- a store with hashes is a **new format version**. Correction (stage 1): the block header
  grows, so the code reads no block of an older file; older files are refused at the open, as
  at every format change before (no migration: recreate the store);
- the tree's hashes are made **at the commit** of a snapshot; in SWMR and OLTP a block is
  hashed **before it is written** to the device. The memory store follows (stage 4).

Goal: a damaged block, or a block that is not the one its parent wrote (a stale or misplaced
write, a substituted file region), is refused when it is loaded: CORRUPT_DATA, never a crash
(ER3), never a wrong answer.

## 1. Today (survey of 2026-12-09)

- The block header `AbstractPage` (`profiles/common/block.hpp`) has no checksum; Cow's is 152
  bytes, CowLite's 104 (`tests/golden/layouts.txt`). Only the header slots are sealed (FNV-1a,
  `superblock.hpp`), the memory store's image by CRC-32C (`image_file.hpp`).
- A branch node's child IDs are an allocator element of their own after the dispatcher's
  streams (`branch_node.hpp`, `ValuesBlockIdx`), not a B-tree stream; fanout counts
  `sizeof(Types::ID)` per child.
- A load checks size, ID and type (`validate_loaded_block`); the parent's expectations (type,
  level, not a root) after the load (`ctr_get_node_child_into`). A writer skips validation of
  a block whose header says it is its own (E3), trusting a field of the bytes it read.
- The blocks a snapshot made are closed upward (CoW clones the path to the root first): every
  made node has a made parent, and each carries the snapshot's ID in its header.
- A commit that is not a consistency point writes nothing; a consistency point flushes the
  cache's dirty list and seals the header slot (FUA).
- The repository has no XXH3.

## 2. Concepts

### 2.1 `Hash128`

16 bytes, XXH3-128 of a block's canonical bytes (2.2) with the seed 0. `Hash128{}` (zero) is
"not yet known": a reference to a child made by the running snapshot, before the commit.

Dependency: xxHash 0.8 (BSD-2-Clause), the single header `xxhash.h`, vendored under
`core/third_party/xxhash/` with its licence and named in NOTICE (no new package for the
build). Hashing goes through one function, `block_hash(span) -> Hash128`, so the algorithm is
one place.

### 2.2 The block's seal

The header gains `Hash128 seal_` (`AbstractPage::VERSION` 2; Cow 168 bytes, CowLite 120).

The canonical bytes of a block are its `memory_block_size()` bytes with these zeroed: the seal
itself, `references_` (a run-time counter), the cache traits of `BasicBlockHeader`. Everything
else is hashed: the header's IDs, the node's header, the packed data, the children's IDs and
hashes.

Laws:

- **S1** `seal(b) == block_hash(canonical(b))`, computed when the block is sealed.
- **S2** a block is sealed before its bytes reach a device: every write path of the cache
  (flush, eviction write-back, the background controller) seals a dirty block first, or writes
  one already sealed whose bytes did not change since.
- **S3** a load of a block from a device verifies S1 before any other check: a mismatch is
  CORRUPT_DATA ("block X: its hash is H1, its bytes hash to H2"). In an inspection the failure
  is recorded and the block given only to `InspectRawReads` (store-spec ST5).
- **S4** a sealed block is not changed without being sealed again before its next write (a
  write of a block's bytes and a seal of other bytes is a bug: a debug check compares).

E3 changes: a writer's own block reloaded from the device is verified as any (its seal was
written with it, S2); the field `snapshot_id` decides only that the block is mutable again.

### 2.3 `HashRef`: the child reference

A branch node's reference to a child becomes `{BlockID id; Hash128 hash;}` (the profile slot
`child_ref`, block-format-design 2.2). The IDs array keeps its type; the hashes are a second
allocator element beside it (`ValuesBlockIdx + 1`, `Hash128[size]`), so that code reading an
ID does not change; the edits of the IDs array (insert, remove, merge, split, clone; the list
in the survey) move the hashes with the IDs. Fanout counts `sizeof(BlockID) + 16`: CowLite
24 bytes a child instead of 8, Cow 48 instead of 32. Leaves do not change.

Laws:

- **R1** a reference set to a new child (insert, `SetChildID` after a CoW clone, a split's new
  node) has the hash zero until the commit; a reference whose child did not change keeps its
  hash (a clone of a parent copies its children's hashes with their IDs).
- **R2** after the commit (M1) no reference in a block of the snapshot is zero.
- **R3** a reference's hash is the seal of the child it names: verified when the child is
  loaded through it (E1).

Roots: the directory's value becomes `HashRef` (the container `Map<CtrID, HashRef>`), and the
superblock gains `Hash128` for each of its four system roots (history, directory, allocator,
BlockMap); there is room (the superblock is ~2.7 KiB of its 4 KiB) (`SWMRSuperblock::VERSION`
8). The header slot's check word moved from FNV-1a to XXH3-128 in stage 1 (VERSION 7).

### 2.4 Verification on load

- **E1** a block loaded through a reference (`getBlock(const HashRef&)`; the container's
  `ctr_get_node_child_into`, a root from the directory or the superblock) is verified against
  the reference's hash after S3: a block that hashes right but is not the one the parent
  wrote (stale, misplaced) is CORRUPT_DATA. A zero hash (R1: the writer's own child) checks
  nothing more.
- **E2** a block loaded by ID only (Cow BlockMap's TYPE3 blocks reached from their own tree
  are references too; an inspection by position, `find_block`) is verified by S3 alone.
- **E3** only a load is verified (owner, 2026-12-09): a cache hit is neither hashed again nor
  compared with the reference's hash; reads of resident blocks cost what they cost before.
- The checks `ctr_get_node_child_into` makes after the load stay.

### 2.5 The hashes of a made tree: at the write, completed at the commit (W1-W3, M1-M3)

Owner, 2026-12-09: in SWMR and OLTP a block is hashed **when the cache writes it** (an
eviction, the controller, the flush), not by a pass at the commit that reads evicted blocks
back: such a pass reads, changes and writes again blocks that did not change (a reloaded own
block is dirty, BC15). The commit seals only what is still in the cache.

A block of the open snapshot written before the commit is in one of two states: its image on
the device is final for its subtree (no reference in it is zero), or it is not (a reference to
a child the snapshot made was zero when it was written). The writer keeps the seals of the
written ones:

- **W1** when the cache's sealer seals a node of the writer's open snapshot (header
  `snapshot_id`) for a write, the writer records `written_[id] = {seal, complete}`, where
  `complete` is "no reference in it is zero" (`for_each_child_ref`, read only). A later write
  of the same block replaces the record.
- **W2** a non-resident own block's bytes are those of its last write (BC2), so its record is
  its seal. A resident own block may have changed since its record: its record is not used
  (residency first, `BlockCache::resident()`).
- **W3** the records are dropped at the commit (after M1) and at the rollback. Records of
  blocks freed before the commit stay unread (nothing reaches them).

The commit:

- **M1** in `prepare_active_snapshot()` after the last change of the snapshot's trees (after
  the allocation map and pool, before `do_prepare`), at every commit: from each root the
  snapshot set (the directory's root, whose values are the user containers' roots, then
  history, allocator, BlockMap), a post-order walk. For a reference with the hash zero (R1):
  - the child is resident and the snapshot's own: it is walked (its zero references first),
    sealed in place and marked sealed in the cache (its write does not seal it again);
  - the child is not resident and has a complete record (W1): the record's seal; nothing
    is read;
  - the child is not resident and has an incomplete record: **M2**;
  - the child is resident and of an older snapshot: its seal (verified when it was loaded, or
    made by an older commit's M1);
  - the child is not resident and has no record: a block of an older snapshot (a root set to
    a shared tree, an imported container): it is read and its seal taken. An own block with
    neither residency nor a record is a bug (the debug build checks the header it reads).
  A reference with a hash is not entered: the child did not change (R1).
- **M2** an own block written before the commit with a zero reference (a branch evicted before
  a child it refers to) is read again (S3 verifies it), walked, sealed, and is dirty: written
  again. The re-reads are counted (`m2_rereads`). With CLOCK the upper nodes are hot and
  leave the cache after their children, and leaves (most of the blocks) have no references:
  M2 is expected to be the exception (to be measured), not every evicted block.
- **M3** a commit that is not a consistency point seals too (M1), and writes nothing (as
  today): the next consistency point's flush writes sealed blocks; their writes skip the
  sealer (they are marked sealed).
- A debug re-walk (builds without `NDEBUG`) checks R2, R3 and S1 over the resident own blocks
  and the records after M1.

Tests: a store larger than the cache (a small cache bound) commits a snapshot whose leaves
were evicted: no leaf is read by the commit (the cache's load count over `prepare()`), every
reference holds its child's seal (the read after reopen, E1), and `m2_rereads` counts only
branches; the same with the write-back controller on; a rollback after evictions drops the
records.

Each own block is hashed once per write, and written once, unless it changed after a write
(as before hashes) or M2 reads it again.

Memory: a record is the block's ID, 16 bytes of seal and a flag, in a hash map: about 36 bytes
for CowLite (an 8-byte ID), 72 for Cow (a 32-byte ID), per own block written before the commit:
0.9% and 1.8% of a 4 KiB block. A snapshot that writes 1 GiB of its blocks before its commit
holds 9-18 MiB of records until the commit. A record is made inside the cache's write path,
which does not fail: running out of memory there terminates.

Deferred (proposed 2026-12-09): a parent written after its children takes their records' seals
into its references and drops the records, so that the records are bounded by the cache, not
by the snapshot's writes. It breaks R1's meaning of a non-zero reference (it would no longer
mean "the child did not change"), so M1 would check every reference of a resident own block;
not done until a measurement shows the records' memory matters.

OLTP (QUEUE mode) is the same walk; its head superblock, queued for eviction, carries the root
hashes as any.

### 2.6 The memory store (stage 4)

Decided 2026-12-09 (open point 3). The memory store's IDs are block pointers and its blocks'
unused bytes are not defined (packed structures leave stale bytes; the image keeps only what
is used), so its raw bytes cannot be hashed. Its canonical form is the **image form**: the
block serialized as `store()` writes it (`IBlockOperations::serialize()` with the pointers
resolved to the blocks' `uid`s), the header's run-time fields as holes (the cache traits, the
first 2 bytes; the reference counter and the seal, 24 bytes after the header's IDs).

- The directory is `Map<CtrID, ChildRef<BlockID>>`, as in SWMR; a snapshot's `HistoryNode`
  keeps its directory root's hash (`root_hash`), zero when the root is set (R1), copied from
  the parent with the root.
- **M1** at `commit()`, after `flush_open_containers()`: a post-order walk from the directory
  root over the snapshot's blocks (header `snapshot_id`), as in SWMR without residency (all
  blocks are in memory): a zero reference names a block the snapshot set (its own, sealed
  after its children, or an older one, whose seal is taken); the root's seal goes into the
  history node. Each made block is serialized once into a scratch buffer and hashed.
- **S3 and E1 at the image's load**: a block's serialized bytes are hashed before they are
  deserialized (a mismatch, or a seal of zero, is CORRUPT_DATA); after all blocks are read,
  every reference's hash is checked against its child's seal, and every history node's root
  hash against its root's seal. `store()` saves only committed snapshots (it waits for the
  active ones), so every saved block is sealed. The file's CRC-32C stays (it covers the
  history and metadata records, and fails first on a damaged file).
- Nothing is verified on reads in memory (E3: a block is verified when it is loaded; the
  memory store loads only its image).
- The image's history record gains the root hash: an image of before is refused (its blocks'
  types changed in stage 2 too).

Costs: a serialization and a hash per made block per commit (`m1_sealed`); measured by a
memory store commit probe before and after.

## 3. Costs (stated before and after, named probes)

- XXH3-128 of a 4 KiB block: about 0.25 us on this machine (to be measured: `block_hash_bench`
  in `benchmarks/`); per load from a device (a miss), per sealed write, per made block per
  commit.
- Cache hit: E3's ID compare, `ctr_get_node_child_into` probe of `docs/packed-performance.md`
  before and after.
- Fanout and height: `layouts.txt` and a scan's leaves per branch (golden snapshots change on
  purpose); `swmr_io_bench` steady commit, OLTP commit latency (`oltp_bench`, O6 numbers in
  `memory/oltp-store`) before and after.
- M1: the walk per commit, proportional to the resident made nodes; M2 re-reads (a store
  larger than the cache: `m2_rereads`, the records' memory).

## 4. Stages

1. `Hash128`, vendored XXH3, `block_hash`; the header's seal (AbstractPage VERSION 2); S2 on
   every write path of the cache; S3 on every load; E3 changed. Golden layouts and type hashes
   updated. Laws S1-S4 as tests (a flipped byte in each region of a block is refused; a block
   written without a seal cannot be produced: a debug check on the write path).
2. `HashRef` in branch nodes (the hashes element, every edit path, fanout), the directory's
   `HashRef` values, the superblock's root hashes (SWMR VERSION 8); E1 on
   `ctr_get_node_child_into` and the roots. Laws R1-R3 as tests over every container's model
   tests.
3. W1-W3 and M1/M2 at the commit (SWMR Cow and CowLite, OLTP); the debug re-walk; a test that a stale
   copy of a block (an older snapshot's bytes written at its place) is refused by E1, and that
   two snapshots with equal trees have equal root hashes.
4. The memory store.

Each stage: the law suite, golden snapshots updated on purpose, instruction counts before and
after, the full ctest, kb entries reviewed (a format change makes entries about stores stale).

## 5. Open points

1. The seal covers the whole block (`memory_block_size()`), including its unused tail: a write
   of a block is its whole size today, so the tail is defined; if a store ever writes less,
   the canonical bytes end at the allocator's end.
2. Old stores: closed. An older file is refused (the header changed; see the decisions).
3. Closed (2.6): the memory store hashes the image form (a serialization per made block per
   commit); its raw bytes have undefined unused regions and pointers.
4. `next_leaf_id_` and other IDs in nodes are hashed as they are (positional), and so is the
   header's `snapshot_id` (a random ID per snapshot): equal trees in two stores, or made by
   two snapshots of one store, never have equal hashes (stage 3 found it: its test of equal
   trees compares a container one snapshot did not change, which keeps its root). Within a
   store an unchanged subtree keeps its hash. A content-only hash (IDs and snapshot IDs
   excluded) would make `copy_to` and equal content keep root hashes; not proposed now.

## 6. Stage 1, as done (2026-12-09)

- `Hash128`, `block_hash()` (one pass, and with holes hashed as zeros) in
  `core/tools/block_hash.hpp`; xxHash 0.8.3 vendored in `core/lib/third_party/xxhash/` (BSD-2,
  NOTICE), compiled into `core/lib/block_hash.cpp` only.
- `AbstractPage::VERSION` 2: `seal_` (16 bytes) last in the header (Cow 168 bytes, CowLite
  120); `seal_hash()`, `seal_block()`, `seal_matches()`; serialized by the field-wise
  serializers too. LMDB and the memory store carry the field and do not seal (stage 4 for the
  memory store).
- The block cache: a seal kind per entry and the store's sealer, called before every write
  (BC18 in docs/store-spec.md); `BlockCacheStats::sealed`.
- SWMR (Cow, CowLite) and OLTP: nodes sealed in the header; a snapshot's superblock copy by its
  check word; counters and eviction queue blocks in their last 16 bytes (their capacity is 16
  bytes less); `copy_to` seals what it writes. `SWMRSuperblock::VERSION` 7, and the header
  slots' check word is XXH3-128's low half instead of FNV-1a. Stage 2 makes it 8.
  Format 9 (review M-R12, 2026-12-10) adds the consistency point to each counters and
  eviction-queue block, after its capacity. A seal alone does not tie a chain block to its
  header: a lost write could leave a sealed block two consistency points old in the slot's
  area. A read refuses a block whose consistency point is not its header's
  (`check_chain_cp`).
- Loads verify the seal first (S3); a writer's own block reloaded after an eviction is
  verified by its seal (it skipped all validation); an inspection records a seal failure as
  any (ST5).
- Tests: `block_seal_test.cpp` (S1-S3, Cow and CowLite); the tests that damage blocks to reach
  the checks behind the seal seal the damaged bytes again (a writer's bug).
- Costs (build/release, `block_hash_bench`): a 4 KiB block 77-123 ns in one pass, 105-190 ns
  with the node's three holes; callgrind about 1,300 instructions a 4 KiB block in one pass,
  1,450 with the holes (against about 16,500 of a miss: +9%); a hit costs nothing more. A
  write costs the same per block; a 64 KiB counters block about 1 us.

## 7. Stage 2, as done (2026-12-09)

- `ChildRef<ID>` (`profiles/common/child_ref.hpp`): `{ID id; Hash128 hash;}`, laws R1-R3 in
  its comment. A deviation from 2.3: the reference is **one element** of the branch's child
  array (the array's type is `ChildRef<ID>`), not a second array beside the IDs. Every edit of
  the array (insert, remove, merge, split, CoW clone) moves a child's hash with its ID with
  no change to those paths; R1 is the conversion `ID -> ChildRef` (hash zero), used by every
  path that sets a new child. Fanout is the same as in 2.3 (Cow 48 bytes a child, CowLite 24).
  `ChildRef` converts to its ID, so the code that reads a child's ID did not change; a child is
  found by comparing with an ID (`find_child_idx(const ChildID&)`), not with a reference made
  of one (that compared the hashes too: a bug the E1 test found).
- Every profile carries it (the NoCow profile and the memory store too; zero until stage 3, 4).
- The directory of SWMR and OLTP is `Map<UID256, ChildRef<BlockID>>` (a fixed-size datatype;
  the profile rule last in `service_containers`). The memory store and LMDB keep
  `Map<CtrID, BlockID>` (stage 4). The leaf walks that treat values as block references
  (CoW ref/unref, root IDs, the counters' traverse, CoW serialization and ID resolution)
  take either form (`CowBlockRefValue`, `block_id_of()`, `with_block_id()`).
- `SWMRSuperblock::VERSION` 8: a `Hash128` per system root, zeroed in `set_root_legacy` (R1);
  the description buffer is 64 bytes shorter (376).
- E1 at the load only: `IStore::getChildBlock(id, expected_seal)` (the default ignores the
  hash); SWMR passes it to the cache's per-call validator, which runs on a miss
  (`verify_block_seal`); roots from the superblock and the directory the same way.
- Until stage 3 every hash is zero, so E1 checks nothing in a store the code wrote; the test
  (`block_seal_test.cpp`, "E1") writes a reference's hash into a parent, seals the parent
  again, and reads: the child's own seal reads, another hash is CORRUPT_DATA.
- Costs (build/release, callgrind of `block_read_bench 100000 1`, against the build before
  stage 1): the run 610.8 M instructions before, 627.2 M after (+2.7%). Per step down the tree
  on a resident block: `ctr_get_node_child_into` +7.5 (the 48-byte reference), the snapshot's
  `resolve_block` +7.9 (the expected seal to the validator), `getChildBlock` +1. The validator
  must stay within `std::function`'s own buffer (two words, `LoadAsk`): a third captured
  reference allocated per call (+60 M, 10%; found by this probe). `ctr_get_root_node` costs
  26 more a call with no change to its source (code generation; not analysed). Hashing on
  the loads is 0.1% here (the store is resident after its first reads).

## 8. Stage 3, the first version (2026-12-09, revised: see 2.5)

The owner's review: M1 read every own block evicted before the commit to take its seal, and a
reloaded own block is dirty (BC15): every evicted leaf was read and written again. Section 2.5
replaces it (W1-W3); what follows is the first version, kept for its findings and costs.

- M1 is `seal_snapshot()` in `prepare_active_snapshot()`, after the allocation pool is stored
  and before `do_prepare()`, at every commit (M3). A reference whose hash is zero names a
  block this snapshot set there (R1): an own block is sealed after its children
  (`seal_tree()`, post-order), an older one gives its seal. A reference with a hash is not
  entered. The directory's values are references, so the directory's walk seals the user
  containers; then history, allocator, BlockMap; the roots' seals go to the superblock.
- The walk is store-level and container-agnostic: `IBlockOperations::for_each_child_ref()`
  (a branch's children, a leaf's `ChildRef` values) may change a reference's hash.
- M2 needs no code of its own: an own block written back before M1 is reloaded by the walk,
  verified by its seal and marked dirty (BC15), and its next write has the new seal. It is
  not counted separately (`m1_sealed()` counts every block M1 sealed).
- The debug re-walk (`check_sealed()`, builds without `NDEBUG`) checks after M1 that every
  own block's seal matches its bytes and every reference in it is its child's seal (R2, R3).
- A block M1 sealed is marked in the cache (`CachePin::mark_sealed()`); its writes skip the
  sealer until it is marked dirty again (BC18). The hash of a made block moved from its write
  to the commit; it is computed once.
- `import_compacted()` copies a container's blocks under new IDs: the copies' references
  were the originals' hashes, now zeroed (R1), M1 seals the copies.
- Open point 4 corrected: the header's `snapshot_id` is hashed, so equal trees in two stores
  never hash equal. The test of root hashes compares a container that a snapshot did not
  change (the same root, the same hash) with one it changed.
- Tests (`block_seal_test.cpp`): a parent's reference holds its child's seal after the
  commit; an older snapshot's leaf written over the head's leaf is refused by E1; an
  unchanged container keeps its root hash, a changed value changes it. A test that damaged a
  leaf and sealed it again to reach the checks behind S3 (`failed_mutation_test.cpp`) now
  meets E1 first: the parent's reference holds the old seal.
- Costs (build/release, callgrind of `swmr_io_bench commit <kind> 200 100 yes`, the probe
  `--toggle-collect='*seal_snapshot*'`, `seal_snapshot` not inlined for it): M1 27.4 M
  instructions over 200 commits for CowLite (8.4% of `run_commits`, 326 M), 31.1 M for Cow
  (7.9% of 395 M), 26.8 M for OLTP (7.7% of 348 M); about 48 blocks a commit, 72% of M1 is
  the hash (about 2,000 instructions a block). The writes no longer hash these blocks (the
  sealer's skip: `block_hash` in `run_commits` 64.7 M with the debug re-walk and no skip, 22 M
  now), so the commit's added cost is the walk, about 8 M of the 27 M (an estimate from the
  profile: the build before stage 3 was not measured).

## 9. Stage 3, as revised (2026-12-09)

- W1: the cache's sealer (`attach_device()`) calls the store's `seal_recorder_`, the open
  writer (`start_recording()` in `init_snapshot()` and `init_store_snapshot()`;
  `stop_recording()` after M1, at the rollback, in the destructor), which records
  `written_[id] = {seal, complete}` for a node of its snapshot (`record_written()`).
- M1 (`child_seal()`): a non-resident block with a complete record gives its seal and is not
  read; with an incomplete one it is read again (M2, `m2_rereads`); otherwise it is got. A
  block M1 seals has its record brought up to date: marked sealed, its next write skips the
  sealer and makes no record (the debug re-walk found the stale record of a block read by
  M2 and written again during M1).
- The debug re-walk reads nothing: a non-resident child's record must hold the reference's
  hash and be complete; a child neither resident nor recorded is an older snapshot's.
- `SWMRCacheStats` carries `m1_sealed` and `m2_rereads` (totals since the open).
- The write-back controller has no public switch; its writes go through the same sealer, so
  W1 covers them, but no test turns it on.
- Tests (`block_seal_test.cpp`): a store of 200,000 entries with a 1 MiB cache, one snapshot:
  about 1,500 blocks written back before the commit, the commit reads 36 (Cow) and 60
  (CowLite) blocks, of them 33 and 58 M2 re-reads; the reopened store reads whole (E1 on
  every load) and checks clean. A rollback after write-backs, then a commit: clean.
- Costs (build/release, callgrind, `run_commits`):
  - `swmr_io_bench commit <kind> 200 100 yes`, the default cache: M1 27.5 M (CowLite, 8.4%),
    32.8 M (Cow, 8.3%), as in section 8; with `MEMORIA_SWMR_CACHE_BOUND=1048576` the same M1
    (27.5 M, 32.7 M): no block is read back.
  - `swmr_io_bench commit lite 1 200000 yes`, `MEMORIA_SWMR_CACHE_BOUND=1048576`: the sealer
    ran 95,084 times (blocks written back, many of them again after a change: the eviction's
    own cost), 219.6 M instructions, of them 199.1 M the hash (S2, stage 1) and 20.5 M the
    record (about 216 a write: the block's operations, the reference check, the map); M1 at
    the commit 0.79 M. The first version's M1 would have read back every block written
    before the commit (not measured: inferred from its code).

## 10. Stage 4, as done (2026-12-09)

- `MemoryImageSeal<Profile>` (`store/memory_cow/common/image_seal.hpp`): a block's image form
  (`IBlockOperations::serialize()`, references resolved to uids), hashed with the serialized
  header's cache traits, reference counter and seal as holes; the debug build checks at each
  seal that the counter and the seal are at the offsets assumed. `AbstractPage::set_seal()`.
- The memory store's directory is `Map<CtrID, ChildRef<BlockID>>`; `HistoryNode` keeps
  `root_hash` (copied from the parent, zero when the root is set), written into the image's
  history record after the root's ID.
- M1 (`SnapshotBase::seal_snapshot()`) in `commit()` after `flush_open_containers()`; the
  debug re-walk serializes every own block again and compares.
- The image's load: S3 on every block record before it is deserialized (a seal of zero is
  refused too), E1 over every reference before the IDs are resolved, and each history node's
  root hash against its root's seal.
- Tests (`block_seal_test.cpp`): an image loads whole without its CRC trailer (the seals alone
  vouch); a value changed in the image: S3; changed and its block sealed again: E1 (its
  parent's reference); a loaded image changed, committed, saved and loaded again.
- Costs (build/release, callgrind, `memory_commit_bench 100000 200 100`, a new probe: 200
  commits of 100 random upserts into a Map of 100,000 entries): `run_commits` 290.1 M
  instructions, M1 (`--toggle-collect='*seal_snapshot*'`) 69.2 M of them, **24%**, about
  346,000 a commit, about 3,100 a made block: the hash 46% of M1, the serialization's copies
  17%, the serialization and the walk the rest. Wall time 1.02 ms a commit.
- Kept as it is (owner, 2026-12-09). Deferred: hashing the image form while it is serialized,
  with no scratch copy (about a third of M1), or sealing at `store()` instead of the commit.

## 11. Adversarial review (2026-12-09)

- **MR-1** (E1 bypass through the cache). A block loaded by its ID alone (`ctr_type_name_for()`,
  `from_root_id()`, the walks, a next-leaf hint) went into the cache unchecked; a later load
  through its parent's reference was a hit, and hits are not checked (E3): a container's root
  changed and sealed again was read through `find()` after `ctr_type_name_for()`. Now a cache
  entry remembers it was checked against a reference (`CacheEntry::attested`); the first get
  through a reference of an entry that was not compares the block's seal with the
  reference's hash. On a hit: one test of a flag (inlined; the first check out of line).
  Cost (build/release, callgrind `--toggle-collect='*resolve_block*'`, `block_read_bench
  200000 1 <file>`): 124.66 M instructions before, 125.52 M after, +0.7%, under one
  instruction a `resolve_block()`. corrupt_store_test: the Multimap's own check of the node
  damaged and sealed again now reports E1 (its parent holds the seal of before).
- **MR-2** (memory image format). Stage 4 changed the history records and the blocks of the
  image, the signature kept its byte 7: an older image was parsed in the new layout. Byte 7
  is now 3 (written) and 4 (sealed); 0..2 are refused with CORRUPT_DATA, "saved before its
  blocks were sealed" (docs/memory-store-image.md).
- **MR-3** (a writer's own block reloaded). An own block written back and loaded again was
  checked by S3 only (its parent's reference has no hash before M1, R1): another sealed block
  at its place, of this snapshot or an older one (a lost write; a CowLite position reused),
  was taken, and M1 then sealed it into the tree. Now the load checks it against the seal its
  write was recorded with (W1): one hash-map lookup a miss in the writer.

Tests: block_seal_test.cpp, "E1: a block loaded first by its ID is checked when got through its
parent", "memory store: an image of before the sealed blocks is refused by its format", "W1: a
block of the open snapshot read back is the one it wrote".
