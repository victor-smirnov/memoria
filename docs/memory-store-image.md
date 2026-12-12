# The memory store's image file: a checksum

Status: accepted, implemented 2026-12-09 (review Q-R15, docs/sql-ctr-review.md).

## Problem

A memory store (`IMemoryStore`) is saved whole to a file and loaded whole from it: the SQL
engine's database file is one (`Database::open(path)`, `msql_open`), datascope reads them.
The image had no checksum: its "Checksum" record holds a count of records. Review Q-R15 found
that a damaged file

- truncated: crashed the loader in 49 of 64 truncation points (blocks deserialized from
  memory a short read left unwritten);
- with one bit flipped: opened silently with other values in 1488 of 2500 cases, crashed
  (heap overruns of the deserializers) in 77, allocated without bound in others (counts read
  from the file).

The deserializers trust their input; making each of them check every count against its
block is a large change and still lets a flipped value through.

## Decision

**Format 3 and 4 (2026-12-09, docs/merkle-design.md 2.6, review MR-2).** The Merkle tree
changed the history records and the blocks (sealed in their image form): byte 7 of the
signature is 3 as `do_store` writes it and 4 once the file is sealed (below, where the text
says 0 and 2). An image with 0, 1 or 2 is of before: `load` refuses it with `CORRUPT_DATA`
("saved before its blocks were sealed"), it is not parsed. An unsealed image (3, saved to a
stream) is not checked by a CRC; its blocks are still checked one by one (S3, E1).

The image file is sealed after it is written and verified before it is parsed.

- **Seal.** `seal_image_file(path)`: the file as `do_store` wrote it gets byte 7 of its
  signature set to 2 (it was 0, little-endian; 1, big-endian, was never written) and a
  trailer appended:

  | bytes | value |
  |---|---|
  | 8 | `MMAIMGC1`, the trailer's magic |
  | 8 | the image's length N in bytes, the trailer excluded (little-endian) |
  | 4 | CRC-32C (Castagnoli) of the image's N bytes, byte 7 already 2 |
  | 4 | zero |

- **Verify.** `verify_image_file(path)`: a file whose byte 7 is 2 must end with a trailer
  whose length is the file's less 24 and whose CRC matches; else `CORRUPT_DATA` ("the file
  is damaged"), before a byte of it is parsed. A file whose byte 7 is 0 is an image of
  before this change: loaded as before, unverified.
- **Where.** The file-level entry points: `ThreadsMemoryStoreImpl::store(const char*)`
  seals; its `load(path)` and `load_memory_store(path)` verify. A store saved to a caller's
  `OutputStreamHandler` is not sealed (no file to seal); the stream loader accepts both
  signatures and ignores bytes after the Checksum record, so a sealed file still loads
  through a stream.

## Laws

1. A sealed file loads to the store it was saved from.
2. A sealed file with any byte changed, cut short, or grown fails verification with
   `CORRUPT_DATA` (CRC-32C detects every burst of 32 bits or fewer and all odd-weight
   errors; others with probability 2^-32).
3. An unsealed file of before loads as before.

## Costs

Saving reads the written file back once to compute the CRC (the page cache's copy) and
writes 24 bytes; loading reads the file once more before parsing it. CRC-32C runs on the
SSE 4.2 instruction (`crc32q`, about 8 bytes a cycle a stream), a table where the CPU lacks
it. Against the save's and load's serialization these are small; not measured.

## Not covered

A crafted file (a valid CRC over chosen bytes) is still parsed by trusting deserializers:
the image is the user's own file, not untrusted input. The loader's short reads now fail the
stream (`FileInputStreamHandlerImpl::read`), and the counts it reads are bounded by the bytes
left, so an unsealed damaged file fails rather than allocating without bound; its blocks'
deserializers are not hardened.
