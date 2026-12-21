# Block formats and block providers

Status: **draft**, 2026-12-08. For the owner's review; nothing is implemented.

Memoria's stores keep their data structures intrusive: what protects a block lives in the block
and in the reference to it, and is checked by the read that brings the block in. There is no
layer beside the trees that adds integrity or redundancy to opaque blocks (no "sandwich"). This
document makes the block's format and the way a block reaches a device parameters of the store,
so that:

1. the open version gets per-block checksums, expectations from the parent and a Merkle tree
   (a child's hash in its reference), chosen by the profile;
2. a store can be given another block provider (a set of devices, another placement of blocks)
   without a fork of the tree code.

Format is chosen at compile time (profiles: it is on the read path and changes the layout of
nodes). Devices and drivers are chosen at run time (interfaces: a call per I/O, not per node).

## 1. What is there today

From the survey of 2026-12-08 (file references there are to the code of that date).

- Runtime seams exist: `BlockDevice` (Ram, File/partition, Crash), `IoDriver` (Sync, Ring),
  `IoQueue`, `BlockCache` (keyed by a byte position; a `Validator` per load, none on a hit; no
  hook on the write side). A store has one device: `device_`, `buffer_size()`, `grow_file()`,
  header slots at 0 and 4096, the allocation map one linear space of 4K units.
- The block header is `AbstractPage` (`profiles/common/block.hpp`): sizes, type hashes, the
  block's ID, its snapshot's ID, references, and no checksum. The profile's `block` slot is
  derived and fixed to it.
- Integrity on disk: only the header slots are sealed (FNV-1a). Nodes, counter blocks and
  eviction blocks carry none. A load checks the size, the block's own ID against the one asked
  and its type (`validate_loaded_block`); the parent's expectations (container type, level, not
  a root) are checked after the load by the container (`ctr_get_node_child_into`).
- A child reference in a branch node is the profile's `BlockID` (`Types::ID`), a packed array;
  its size sets the fanout.
- Placement: CowLite's ID is its position and level (UID64); Cow's ID goes through the
  placement cache and the BlockMap. The decode is repeated in four snapshot classes, which are
  specializations by profile name.

## 2. Concepts

### 2.1 `BlockFormat` (profile slot `format`)

What a block is on the medium: its header type and how it is sealed and checked.

Minimal complete definition:

```cpp
template <typename F>
concept BlockFormat = requires(std::span<uint8_t> bytes, std::span<const uint8_t> cbytes,
                               const typename F::Expect& expect) {
    typename F::Header;                     // the block header (AbstractPage today)
    typename F::Expect;                     // what a reference knows about its block
    { F::seal(bytes) } noexcept;            // the image as written: checksum etc.
    { F::verify(cbytes, expect) } -> std::same_as<Expected<void>>;
    { F::sealed_bytes } -> std::convertible_to<size_t>;   // the header bytes the seal reserves
};
```

Laws (the law suite runs them on every model):

- **F1 seal then verify**: for every block image `b` and the `Expect` its reference holds,
  `verify(seal(b), expect)` succeeds.
- **F2 detection**: a flip of any bit of a sealed image, or an `Expect` of another block,
  fails `verify` with CORRUPT_DATA (for a checksum of `k` bits: every 1-bit and 2-bit flip,
  and a random flip with probability at least `1 - 2^-k`).
- **F3 no allocation, no I/O**: `seal` and `verify` touch the image and the expectation only.
- **F4 idempotence**: `seal(seal(b)) == seal(b)`.
- **F5 the null model**: `NoSeal` (today's format) seals nothing and verifies today's checks
  (`validate_loaded_block`): a store of a profile with `NoSeal` writes the bytes it writes
  today (golden layouts unchanged).

Models: `NoSeal` (today), `Crc32cSeal` (a 4-byte checksum in the header), `Xxh3Seal` (8 or 16
bytes). The algorithm and width are a profile's choice; the open default is one of the sealing
ones (open question 1).

Derived: `verify_loaded(bytes, id)` (today's `validate_loaded_block` with `Expect{id}`).

### 2.2 `ChildRef` (profile slot `child_ref`)

What a branch node stores per child. Today it is the `BlockID`; a profile may add to it.

```cpp
template <typename R, typename F>
concept ChildRef = requires(const R& r, typename R::BlockID id) {
    typename R::BlockID;
    { r.id() } -> std::same_as<typename R::BlockID>;
    { r.expect() } -> std::same_as<typename F::Expect>;
    { R::of(id) } -> std::same_as<R>;          // a reference before its block is sealed
};
```

Laws:

- **R1** `R::of(id).id() == id`.
- **R2** the default model `R = BlockID` has `sizeof(R) == sizeof(BlockID)`, `expect()` holds
  the ID only: today's branch layout and fanout.
- **R3** a reference whose `expect()` carries more than the ID (a hash, a level, a generation)
  is completed before its parent is sealed (see 2.4): a sealed parent never holds an
  incomplete reference.

Models: `BlockID` (today); `IdLevelRef` (ID plus level and container type: the checks
`ctr_get_node_child_into` makes after the load move into the load's `verify`); `HashRef<H>`
(plus the child's hash `H` of 8, 16 or 32 bytes: the Merkle tree, 2.4).

Cost: fanout. A UID64 reference is 8 bytes; with a 16-byte hash it is 24, a third of today's
children per branch node of the same size. Leaves do not change.

### 2.3 Parent's expectation on the read path

`IStoreBase::getBlock(id)` gains `getBlock(const ChildRef&)`; `resolve_block` passes
`ref.expect()` into the load's validator, which calls `F::verify`. The root's expectation comes
from the snapshot's superblock (2.5).

- **E1** a block is verified when it is loaded (a miss, or the first get of a prefetched
  block), against the reference it was asked by.
- **E2** a cache hit is checked against the reference's ID (an equality of the header's ID,
  a few instructions): a damaged ID naming a resident block of another ID is CORRUPT_DATA. The
  full `verify` on a hit is not made (cost).
- **E3** a block of the writer's own snapshot, made in memory, is not verified on a reload
  (as today): it is sealed only when written.

### 2.4 The Merkle tree (open version)

With `HashRef`, a branch node holds its children's hashes, the snapshot's superblock its roots'
hashes, and the header slot the superblock's: a snapshot is verified from the header down, and
two snapshots compare by hashes (a subtree of equal hash is equal).

Where hashes are computed: a writer changes its own nodes in place until it commits, so a hash
is computed once, at the commit, bottom up over the blocks the snapshot made:

- **M1** at the prepare, before the data flush: every block of the snapshot that is dirty is
  sealed after its children are, and its hash written into its parent's reference.
- **M2** a block written back before M1 (an eviction, the controller) is written again if its
  bytes changed by M1 (its references' hashes): the write-back stays a hint (BC12), the image
  of the consistency point is the one after M1.
- **M3** a reader verifies a node against its parent's reference (E1).

Needs: the snapshot's made blocks in child-before-parent order. The cache's dirty list is not
in that order and does not know parents; the tree walk of the snapshot's made nodes from its
roots is (it visits only nodes of this snapshot: their IDs or `snapshot_id`). Cost: one hash
per made block per commit, plus the walk; the re-writes of M2 are bounded by the blocks evicted
early (measured with the controller on and off).

In Cow the hash may instead live in the BlockMap's entry beside the placement (the BlockMap
becomes the Merkle tree; the trees' branch nodes do not change). Open question 3.

### 2.5 `Placement` (store policy; its on-disk part a profile slot)

Where a block is: today two schemes (CowLite: the ID is the position; Cow: the BlockMap).

```cpp
template <typename P>
concept Placement = requires(P& p, const typename P::BlockID& id, int level) {
    { p.resolve(id) } -> std::same_as<Expected<BlockExtent>>;     // {device, pos, level}
    { p.assign(level) } -> std::same_as<Expected<BlockExtent>>;   // for a new block
    { p.in_store(BlockExtent{}) } -> std::same_as<bool>;
};
```

- **P1** `resolve(id)` of a block assigned in this or an earlier committed snapshot returns
  the extent it was written to.
- **P2** an extent is aligned to its level and inside the store (`check_block_placement`).
- **P3** two live blocks' extents do not overlap.

The four snapshot classes' decodes become two models (`IdIsPosition`, `MappedPlacement`); the
specializations by profile name go.

### 2.6 `DeviceSet` (runtime interface)

The devices a store is on: today one.

```cpp
class DeviceSet {
public:
    virtual size_t devices() const noexcept = 0;
    virtual BlockDevice& device(size_t) = 0;
    virtual IoDriver& driver(size_t) = 0;
    virtual ~DeviceSet() = default;
};
```

`BlockExtent` carries the device's index; `IoQueue` and `BlockCache` are per device or keyed by
`(device, pos)` (open question 5). A store of one device is a set of one: the code paths of
today, an index of 0.

- **D1** a barrier of the store (a consistency point's data barrier) is a barrier of every
  device that took writes since the last one.
- **D2** the header is written after D1 (as today for one device).

What a set of several devices does with a block (copies, columns) is the provider's: this
document defines the seam, not a provider of several devices.

### 2.7 Chain blocks and header slots

Counter and eviction chain blocks get a sealed header (the format's seal, the chain's
sequence): their damage is CORRUPT_DATA by the checksum, not by the shape checks of CR2 alone.
The header slot's layout (slot size, positions, check word) comes from the format; the check
word of today (FNV-1a) is the `NoSeal` model's.

## 3. Costs to measure (before and after, from named probes)

- Read path, cache hit: `ctr_get_node_child_into` + `getBlock` (E2 adds an ID compare).
- Read path, miss: `F::verify` over the block (crc32c, xxh3: hundreds of cycles per 4K against
  ~16.5K instructions of a miss today).
- Commit: M1 (the walk and a hash per made block), M2 re-writes.
- Fanout and tree height with `HashRef` (layouts.txt; a scan's leaves per branch).

## 4. Order of work

1. `BlockFormat` with `NoSeal` and one sealing model; the seal on the cache's write side; the
   verify on loads; chain blocks sealed. Format version 7 for a sealing profile.
2. `ChildRef` with the default model; `getBlock(ref)`; E2 on hits; `IdLevelRef` moves the
   container's after-load checks into the load.
3. `HashRef` and the commit's M1/M2: the Merkle tree.
4. `Placement` over the two existing schemes; the profile-name specializations go.
5. `DeviceSet` with the set of one device.

Each step: the law suite on every model, golden snapshots updated on purpose, instruction
counts before and after.

## 5. Open questions (for the owner)

1. The open default: which checksum (crc32c in hardware, xxh3-64, xxh3-128) and whether every
   profile seals, or a non-sealing profile stays (NoSeal for benchmarks and old stores).
2. The hash of the Merkle tree: a cryptographic one (BLAKE3: authenticity, a verified root
   for clients and replicas) or a fast one (xxh3-128: integrity and snapshot diffs only); its
   width in the reference (16 or 32 bytes) against fanout.
3. Cow: the child hash in the trees' references or in the BlockMap's entries.
4. E2's check on hits (an ID compare per hit) by default, or only in a validating mode.
5. `DeviceSet`: one `IoQueue`/`BlockCache` per device, or one keyed by `(device, pos)`.
6. Old stores: opened read-only, converted by `copy_to`, or kept writable with `NoSeal`.
