```writ
{
  id: "structured-documents",
  title: "Structured documents as values in containers",
  status: "works",
  reviewed: "2026-12-11",

  problem: "Keep schema-free structured documents (maps, arrays, numbers, strings) under keys in a versioned store, small ones read without a copy, large ones of any size.",
  forces: ["documents of any size", "reads without parsing or copying", "documents checked when read from a store", "versions of the store"],

  use_when: [
    "the documents are Writ already (Logos programs, HRPC messages), or a typed binary form is wanted over JSON text",
    "documents are fetched whole by key, from any version of the store",
    "reads must not copy or parse: a document is read over the leaf's memory"
  ],
  avoid_when: [
    { if: "documents are queried by their fields",
      instead: "PostgreSQL with jsonb, SQLite with JSON functions, or a document database",
      because: "there are no indexes over a document's fields: a document is a value under a key" },
    { if: "the documents are exchanged with systems outside Memoria and Logos",
      instead: "JSON, CBOR or Protocol Buffers",
      because: "Writ is Memoria's and Logos's format; other ecosystems do not read it" },
    { if: "the values are opaque blobs (images, archives)",
      instead: "files or an object store, with keys in a database",
      because: "a document image is checked on every read; a blob gains nothing from it" }
  ],
  alternatives: [
    { name: "PostgreSQL jsonb", try_first_if: "documents are queried and indexed by fields",
      fails_when: "old versions of the whole collection must be read like the current one" },
    { name: "LMDB with CBOR values", try_first_if: "one current state and an embedded store are enough",
      fails_when: "values larger than memory pages are read often, or versions are needed" }
  ],

  anchors: {
    "ctr.map_writ.upsert": "fe8ff93758302342",
    "ctr.map_writ.find": "43f4ea3b32e4a668",
    "ctr.multimap_writ.upsert": "c5f0db2d919cae2a",
    "ctr.multimap_writ.find": "b02a987c1854b509",
    "core.writ_documents.read_kind": "e9a2c1748fcc8ec0",
    "core.writ_documents.borrowed_read_only": "a8cb96f7d712bae9",
    "core.writ_documents.image_mode": "64258dff783360f3",
    "core.writ_doc.view": "df25792c07df9557"
  },
  stamped_at: "878ebe47c",
  examples: ["kb/examples/structured-documents/documents.cpp"],
  related: ["versioned-kv", "embedded-ordered-store", "rpc-service"]
}
```

# Structured documents as values in containers

A Writ document (Logos's data format: typed maps, arrays and scalars in a relocatable
image) is stored as its image, the single chunk `writ_image()` makes. Two containers take
documents, with the same two calls, `writ_upsert(ctr, key, doc)` and
`writ_find(ctr, key, &how)` (both return `Expected`):

| Container | A document | Read |
|---|---|---|
| `Map<Key, WritDoc>` (BTSS) | in one leaf; one larger than a leaf is refused before any change | always in place |
| `Multimap<Key, UBigInt>` or `<Key, UTinyInt>` (BTFL) | any size, over as many leaves as it takes | in place when in one leaf, else copied out |

A document in one chunk is written as its arena, together with what an edit left behind
(values overwritten or removed). `writ_upsert(ctr, key, doc, WritImageMode::COMPACT)` writes
only what the root reaches, so data removed by an edit does not reach the store. It costs a
copy of the document: an edited 640-byte order takes 41.8 thousand instructions per upsert
into a Map instead of 30.4 (`benchmarks/writ_upsert_bench`). The default, `AS_IS`, is the
cheaper one, as SQLite's `secure_delete` is off by default.

A document read in place holds and borrows its leaf: it must not live through a change of that leaf in a writable snapshot: an update of its key, an
insert or removal of another key in the leaf. MEMORIA_PKD_CHECKS panics at the change ("zones
shift while ... view(s) of the block are borrowed"), without the checks the document reads
shifted bytes (Q-R18). It must not be modified either: `set_root()` and an object's setters
write into the store's block, under its seal and shared by other snapshots
(docs/writ-read-only-design.md); a Logos that defines `LOGOS_WRIT_BORROWED_READ_ONLY`
(0.191.0 on) refuses such writes: an object's `put` / `push_back` fail with `read_only`,
`set_root()` and a view's `set` / `pop_back` terminate (`memoria::writ_borrowed_read_only`).
With an older Logos it is read-only by convention only. Copy it out (writ_load_image() of its bytes) to keep it across
writes or to edit it. Every image read from a store is checked (`writ_check_image()`) before it is
loaded: a damaged one is `CORRUPT_DATA`, not a crash.

## How

The example `kb/examples/structured-documents/documents.cpp` runs as a test: it parses
documents from Writ text (`logos::writ::text_parse`), puts a small one in a
`Map<BigInt, WritDoc>` and reads it in place, sees a 200 000-number document refused by
the Map, and puts that one in a `Multimap<UBigInt, UBigInt>`, where it spans leaves and is
read back whole.

The model tests run the same operations against a reference model on the memory, SWMR,
CoW-file and LMDB stores (`tests/model/writ_model_test.cpp`).

## Limits

- Built instances: `Map<BigInt, WritDoc>`, `Map<WritKey, WritDoc>`, `Multimap<UBigInt, UBigInt>`,
  `Multimap<WritKey, UBigInt>`, `Multimap<BigInt, UTinyInt>`, `Multimap<UUID, UTinyInt>`
  (`containers-api/include/memoria/generator/registry.hpp`). Another key type is another
  instance there.
- A Map's leaves do not grow for a large value: a Map's document is limited by a leaf.
- No indexes over document fields.
