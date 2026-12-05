```writ
{
  id: "structured-documents",
  title: "Structured documents as values in containers",
  status: "works",
  reviewed: "2026-12-04",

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
    "ctr.map_writ.upsert": "97a89c9d2d3a59d2",
    "ctr.map_writ.find": "2922944d40f46b35",
    "ctr.multimap_writ.upsert": "e6c4dd47ffb29968",
    "ctr.multimap_writ.find": "5b66f08cd5aa9fde",
    "core.writ_documents.read_kind": "e9a2c1748fcc8ec0",
    "core.writ_doc.view": "df25792c07df9557"
  },
  stamped_at: "4ccfbeed3",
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

A document read in place holds the leaf; in a writable snapshot an update of its key
changes it. Every image read from a store is checked (`writ_check_image()`) before it is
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
