# SQL tables: dense rows, words as keys, row ids, large values

Status: accepted (the user's decisions, 2026-12-05); not started. Replaces the default table
model of [sql-engine-design.md](sql-engine-design.md), section 4, and its 6.1 storage
(`dsl-engine/sql/lib/storage.cpp`). The engine's other layers (binder, executor, JIT,
Datalog) keep their contracts; external relations and intermediates stay Writ.

## 1. Why

The concern is volume and the formats a table can hold, not speed. Measured on the model as
it is (a heap `Map<BigInt, WritDoc>` of Writ `Row` documents, a primary key's index
`Set<WritKey>` of `[id, rowid]` tuples, 8 KiB leaves, 100,000 rows of `sql_bench`'s table
`a(id int PRIMARY KEY, g int, v float8, s text)`; a probe outside the tree, the containers'
blocks counted by `inspect_blocks`):

| Data in a row | Writ `Row` image | Heap, a row at a time | Heap, appended | Primary key's index |
|---|---|---|---|---|
| 24 B | 88 B | 218 B a row | 108 B | 129 B a row |
| 216 B | 280 B | 638 B | 318 B | |
| 3 KB | 3.1 KB | 8.3 KB (a row a leaf) | 4.1 KB (two a leaf) | |
| 9 KB and more | 9.1 KB | refused: "does not fit a leaf of 8192 bytes" | refused | |

- A narrow row stores 14 times its data: the Writ image's header, a tagged word a column,
  boxed floats and strings (88 B for 24 B), the leaves' fill, and the key kept twice (in
  the row and in the primary key's index, which addresses the row by a row id).
- A value larger than a leaf cannot be stored at all: no `text`, `bytea` or document over
  about 8 KB (PostgreSQL's limit is 1 GB). `bytea` is kept as its hex text
  (`format_bytea`), twice its bytes, so its limit is about 4 KB; the catalog has no bytes
  datatype. `interval` is a text parsed by `sscanf` on each read, `numeric` its digits.
- `Multimap<BigInt, UTinyInt>` (BTFL) holds a document of any size over as many leaves as
  it takes, 12-17% over the image at every size (112 B a row for the 88 B image, 10.2 KB for
  9 KB, 114 KB for 100 KB): the store for rows of any size exists.

Writ is the right format for documents exchanged between Memoria and Logos. A table's
cells are not: the column's type is known for the whole column, so a tag in every cell, an
image header in every row and a self-describing key are paid for and never needed.

## 2. Decisions

### T1. Two kinds of tables

- **A heap table** (no `PRIMARY KEY`, or `WITH (heap)`): rows in the order they were
  inserted, addressed by a row id (RID) the container assigns (T2). Its container is a
  `Multimap` with a SUM stream of its entries' weights (C20): an entry a row, the row's
  bytes its values; the weights are set by the container, not by the caller, and read
  only as RIDs.
- **A clustered table** (a `PRIMARY KEY`, or `CLUSTER BY (cols)`): rows in the order of
  their key, the key in the container's key (a dense key, T3) and not again in the row.
  Its container is a `Multimap<DenseKey, UTinyInt>`. A unique key is the key as declared;
  a key not unique is the key and a sequence number, `(key, seq)` (T2).

A table's unique keys other than the clustering one, and its indexes, are `Set<DenseKey>`s
of `[columns..., the RID's columns]`, as the indexes of `[columns..., rowid]` are now (C10,
C14). A clustered table needs no index for its primary key: the table is that index.

### T2. Row ids

A RID is what an index, a large value (T6) or a client holds to come back to a row.

**Guarantees.** (1) Stable: a row's RID does not change while the row exists, whatever
else changes in the table (inserts, updates, deletes of other rows, of this row's other
columns). (2) Monotone, the stronger guarantee: a RID is never given twice in a table, and
a heap table's RIDs increase in the order of insertion.

**A heap table.** The RIDs are the container's (C20): the engine appends rows and is given
their RIDs, finds, updates, deletes and scans by RID, and never sees a weight. Each entry
has a weight, an integer greater than 0 in a SUM stream (the tree sums it in its
branches), and an entry's RID is the sum of the weights of the entries before it and its
own. A RID is therefore at least 1, and **RID 0 is NULL**: no row (a reference to no row,
a large value that is not there).

- an append goes at the end with weight 1 plus the container's tail gap (below), and the
  tail gap becomes 0;
- a delete of an entry adds its weight to the next entry's: the next entry's sum, its RID,
  is unchanged, and so are all the later ones. A range deleted adds the range's sum;
- a delete of the last entries has no next entry: their weights' sum is added to the tail
  gap, kept in the container's metadata (its root), committed with its tree. So the next
  append's RID is the sum of all the weights and the tail gap, plus 1: no RID is given
  twice;
- the entry with RID `r` is found by one descent on the sums (the first entry whose running
  sum is at least `r`, if it is `r`); a scan gives the entries in RID order with their
  RIDs, the running sums.

**The tail gap is a terminal entry** (decided at T-b, 2026-12-05; it replaces "the tail gap
in the root's metadata" above). A non-empty container ends with one entry that is not a
row: no values, its weight the tail gap plus 1. Its RID is therefore `next_rid()`, and the
rules above need no exception for the last rows: a delete of the last rows adds their
weights to the next entry, the terminal one. An append of `k` rows inserts at the end, after
the terminal entry: the first row's values into the terminal entry's run (it becomes the
row, its weight kept: its RID is the old `next_rid()`), then `k - 1` rows of weight 1, then
a new terminal entry of weight 1. One batch insert, no update of a weight; nothing in the
root's metadata (whose layout is every container's), and the gap is versioned with the
tree as any entry is. `next_rid()` is the sum of all the weights (1 for an empty
container), a read of the root.

(The model as it is reuses row ids: `next_rowid` is the heap's last key + 1 at load, so a
deleted last row's id is given again after a reload.)

The weights, their sums, the tail gap and their maintenance are the container's: no
operation of its API takes or gives a weight. A weight is a fixed-width integer (the packed
SUM buffer takes fixed widths only: `packed_datatype_buffer_so.hpp`), 8 bytes a row, as the
row id is now; a run-length coding of the weights (nearly all of them 1) is the
container's later work (open question 3).

**A clustered table of a unique key.** The RID is the key's value. The key's columns are
not updatable in place: an `UPDATE` that changes them is a delete and an insert, and the
row's RID changes as its identity does (PostgreSQL's and SQLite's semantics of such an
update are the same as far as a client can see).

**A clustered table of a key not unique.** The container's key is `(key, seq)`, `seq` the
table's sequence counter (T7) at the insert, incremented: unique, never given twice, so
the RID `(key, seq)` keeps both guarantees. It costs 8 bytes a row, in such tables only.
Whether the clustered container assigns `seq` itself, as the heap's container assigns RIDs,
is open question 6.

**As built (T-f, 2026-12-05).** A table whose primary key is one column of an integer type
is clustered: a `Multimap<BigInt, UTinyInt>`, the key the entry's, the row (without the key)
its values; the RID is the key, so the secondary indexes hold the key; the primary key has
no index (its unique key's container is the table's, `lookup` reads the table). Keys of
other types and of several columns, and `CLUSTER BY` of a key not unique (`(key, seq)`),
keep a heap and an index: their RIDs would not be integers, and the engine's row ids are
(open question 10). `Storage::insert` gives the RID; an `UPDATE` that changes keys removes
those rows first, then inserts them (`SET id = id - 1` moves every row onto its
neighbour's key). Unique keys are checked against the statement's end state, not a row at
a time: `SET id = id + 1`, which PostgreSQL refuses (its heap order), is accepted.
Scans go a leaf at a time over the leaves' frames (the heap's `rid_scan` in the container,
the clustered table's by `ctr::Cursor`), not by an entry's `values_chunk()`, a descent each.
`tests/sql/slt/clustered.test`.

Measured, section 1's table `a` (`id int PRIMARY KEY`, 100,000 rows) and `sql_bench`
(`build/release`, callgrind, `q_run`):

| | Heap and index (T-e) | Clustered (T-f) |
|---|---|---|
| table and indexes per row, appended / a row at a time | 89.9 B / 93.8 B | 68.1 B / 62.7 B |
| a scan per row (`count(*) ... WHERE g = 7`) | 5,318 (heap, entry by entry) | 682 (645 a heap's, by frames) |
| `scan` | — | 92.3 M |
| `insert` | 1,497 M | 828 M |
| `point` | 67,561 | 57,034 |
| `range` | 12.23 M | 9.60 M |
| `ixjoin` | 19.80 M | 16.31 M |

### T3. Dense keys

A key is an array of 64-bit words (`DenseKey`, its view a `std::span<const uint64_t>`):
the key's columns one after another, each in its type's dense form (T4): a scalar in one
word, a variable-length value in its Writ layout without its tag (a string's: the varint of
its length, then its bytes), padded to 8.
The words are 8-aligned (the containers' leaves keep `WritKey`'s words so already) and read
in place.

The key's type is a tuple of the catalog's type hashes, kept in the container's metadata
(its type name, as `WritKey`'s declared type is now: `WritKeys::configure` from the type
name into the nodes' ext data). When a container is opened, the tuple is bound to the
types' operations (T4); the comparison of two keys is the column-by-column comparison of
those operations. Layouts that are common (one int64, `[int64, int64]`, `[text, int64]`) get a
comparison compiled for them; any other layout a loop over the columns. That binding is
the containers' part (C21): a key datatype whose comparison reads state the container
binds at open, from the nodes' ext data.

The order of a type's dense form is SQL's order of the type in the C collation, as the
index keys' order is now: integers and dates numerically, floats with `-0` as `0` and NaN
highest (PostgreSQL), text and bytes bytewise and then by length, numerics by value, an
interval by its span. Keys of a container are never compared across types.

**Revised at T-e (2026-12-05): ordered bytes, not words bound at open.** A key is bytes
whose order *is* the bytewise order (`memcmp`, then the shorter first): the container
compares keys knowing nothing of their types, and C21 is not needed for the engine's types.
The containers keep `Set<Varchar>` (a core instance) as an index; the comparison is the
string's. Each column, in the column's type, is:

| Values | Bytes |
|---|---|
| integers, booleans, dates, times, timestamps; an interval's span (in µs, months of 30 days) | a byte `0x80 + n` then the value's `n` bytes big-endian (a negative: `0x80 - n` then the complement of its magnitude's), `n` the fewest: 0 for 0 |
| `real`, `double` | `0x30`, then the double's bits big-endian, the sign flipped (a negative: all bits), `-0` as `0`, NaN one value above `+inf` (PostgreSQL's order) |
| `numeric` | `0x40`, the floor as an integer (above), then `0x00` for no fraction or `0x01` and the fraction times 10^38 in 16 bytes: equal values one key whatever their scales |
| `text`, `varchar`, `char(n)` (without its pad), `bytea` | `0x20`, the bytes with `0x00` as `0x00 0xFF`, then `0x00 0x00` |
| NULL (any type; since T-h) | `0xF0`: after every value (PostgreSQL's `NULLS LAST`) |

Every row is in an index, NULLs or not (T-h fixed T-e's skipping of a row with a NULL in
any of the index's columns: a lookup by the leading columns then missed it). No equality
finds a NULL, and a bounded range stops at the first.

Each column is self-delimiting, so a key of fewer columns is a prefix of the keys that
extend it (C14's lookups: `lower_bound` of the prefix, then the keys that begin with its
bytes), and a column's bound compares as the key's bytes against the bound's. The row's
RID is the last column, an integer. A key of `[int4, RID]` is 4 to 8 bytes; a string of
`k` bytes `k + 3`. Equal SQL values give equal bytes, so equality and hashing are the
bytes'. The catalog's reverse references (T7) are such keys too.

**As built (T-e, 2026-12-05).** `memoria/sql/dense_key.hpp`; the indexes and the unique
keys are `Set<Varchar>` of these keys, and so is the catalog's set of reverse references;
`tests/sql/slt/index_keys.test` reads by an index over every key type. Measured, the
primary key of section 1's table `a` and `sql_bench` (`build/release`, callgrind, the
instructions of `q_run`):

| | Before (Writ tuples) | After |
|---|---|---|
| index per row, appended / a row at a time | 64.2 B / 129.4 B | 11.6 B / 21.3 B |
| `insert` (100,000 rows into `d`, its primary key and an index on `g`) | 3,454 M (34.5 K a row) | 1,497 M (15.0 K a row) |
| `point` (`id = 54321`) | 75,915 | 67,561 |
| `range` (1,000 ids) | 12.51 M | 12.23 M |
| `ixjoin` (1,000 lookups) | 27.22 M | 19.80 M |

An index of `text` (`'row' || i`, 100,000 rows, appended): 19.7 B a row.

The laws (`tests/unit/sql_dense_key_test.cpp`): for random values of every indexed type
and their edges (0, ±1, the ranges' ends, `-0`, `±inf`, NaN, empty strings, strings with
`0x00` and `0xFF`, numerics of every scale), the bytes' order is SQL's order of the values
and equal values give equal bytes, column by column and for tuples; a prefix orders before
its extensions; the RID reads back; NULL orders after every value, in a tuple too.

**Decided (2026-12-05): which types key an index.** Ordered bytes bound the types an index
can have: a type keys one if it has an encoding whose bytewise order is its order. The
engine's types all have one (above); so do arrays and composites (their elements' codes
and a terminator), a `DESC` column (the bytes complemented), and a collation's strings (ICU's
sort keys, `ucol_getSortKey`: such a key does not read back, the value comes from the row);
an unbounded `numeric` takes a variable-length code (CockroachDB's). A user datatype whose
order is only a comparison (T4's `Ordered` without the encoding) does not. So:

- `Ordered` of a datatype (T4) has two models: **ordered bytes** (`key_append` of the type,
  with the law "the bytes' order is the type's order, equal values equal bytes", checked
  by the law suite of `sql_dense_key_test.cpp` run over the type), and **compared** (a
  comparison only, with the order's laws).
- An index whose columns are all of the first kind is a `Set<Varchar>` of ordered bytes (as
  now). One with a column of the second kind is a typed container whose comparison is the
  key tuple's, bound at open: C21, kept as the fallback and made when such a type first
  keys an index.

### T4. A datatype's operations over words (the catalog)

Memoria's catalog of datatypes (`core/datatypes/catalog.hpp`, `DatatypeDescr` by type
hash) gains, for each type, its operations over the words of its dense form:

```cpp
struct DatatypeOps {
    size_t   (*words)(const uint64_t* p) noexcept;              // the value's words at p
    int      (*compare)(const uint64_t* a, const uint64_t* b) noexcept;   // ORDERED types
    bool     (*equal)(const uint64_t* a, const uint64_t* b) noexcept;
    uint64_t (*hash)(const uint64_t* p) noexcept;
    // To Writ, for code that wants Writ values (datascope, adapters): made in `arena`.
    Expected<logos::writ::AnyVal> (*to_writ)(logos::writ::Arena& arena, const uint64_t* p);
    // From Writ: the value's dense form appended to `out` (dt_convert's rules first).
    Expected<void> (*from_writ)(logos::writ::AnyVal v, std::vector<uint64_t>& out);
};
const DatatypeOps* datatype_ops(uint64_t type_hash) noexcept;
```

The registry is Memoria's: Writ is not asked to know Memoria's storage. The engine reads
and writes the dense forms of its own types directly (`int64_t`, `double`, a
`std::string_view` over the bytes); `to_writ` and `from_writ` are the bridges for the code
that speaks Writ.

New datatypes in the catalog: `Binary` (bytes; ORDERED bytewise, then by length; Writ form
`ArrayU8`, code 2101), `Interval` (months, days, microseconds; a Writ user datatype of 16
bytes, ORDERED and equal by the span, a month as 30 days, as PostgreSQL's), and
`Decimal128` when Writ's decimal is widened (C11, Logos's W5), until then `numeric` as two
words of its own (below).

Done (stage T-a, 2026-12-05): `core/writ/datatype_ops.cpp`, `datatype_ops(type_hash)`; the
laws in `tests/unit/datatype_ops_test.cpp` (41,290 checks over every type with a dense
form: edge values and random ones). Found on the way and decided:

- Writ does not order typed arrays (`ARRAY_U8..F64` are of its unordered class,
  `writ_order` gives nothing): `dt_compare` orders `Binary` itself.
- A typed array's body is not its bytes: `{size, capacity, a relative pointer}` to a
  buffer of its own, 24 bytes before the data. `Binary`'s dense form is therefore a Writ
  string's body (the varint of the length, then the bytes), as `Varchar`'s: one or a few
  bytes of length, not 24. Its Writ form stays `ArrayU8`; `to_writ` copies into one.
- `from_writ` takes values of the type (`dt_holds`), no conversion: a caller converts
  first (`dt_convert`), as a container's input does.
- `Decimal`, `WritDoc` and `WritTuple` have no dense form: the first until C11 (its order
  needs a bignum over Writ's scales), the others are documents.

Writ's value types and structures of them do not refer to their tag or to their document:
their bodies can sit in any memory, and the dense forms of variable-length values are
those bodies as they are (T5). A string's view is its body's (`ArenaString::view()` over the
bytes: the varint of the length, then the bytes; the tag is the arena's, outside the
body); a typed array's likewise. What has no view without a document is a scalar as an
`AnyVal`: that view, given the tag from metadata, is asked of Logos (requirement L2,
section 5). Until then `to_writ` makes a scalar in an arena, as the engine's `row_doc` does
now.

### T5. Dense rows: `DenseSQLRow` and `DenseSQLRowHeader`

A row's bytes (a container's value; its length is the container's, not repeated in the
row), all 8-aligned:

```
word 0:     [16 bits: n, the row's number of columns][48 bits: non-null map, columns 0..47]
words 1..k: the non-null map continued, 64 bits a word; k = ceil((n - 48) / 64), when n > 48
slots:      a word for each non-null column, in column order:
            a value of a fixed width (its type in the metadata: the whole 64 bits are its)
            or a reference into the extension
extension:  the values of variable length, each 8-aligned; it ends where the row ends
```

A value in the extension is the body of its Writ type, without the tag (the column's type
in the metadata gives it): a string is an `ArenaString`'s body, bytes the same body (T4:
a typed array's body is not contiguous), an array of scalars a typed array's. The structural Writ types are taken as they are, with no
format of our own to define, read or convert; their length is their own. A value of
`AnyVal`s (an `any` column's document, an array of mixed values) refers to tagged objects
and is a Writ image, read in place by `writ_image_root`.

A reference is `[32 bits: offset from the extension's start, in words][1 bit: external]`,
the other bits reserved. An external value (T6) has, at its offset, a descriptor: the
large value's RID in the table's large-value table, its length, and its first bytes (up to
24, for prefix comparisons and `LIKE 'abc%'` without a read).

Reading column `c` of a row of `n` columns:

- `c >= n`: the column was added after the row was written; its value is the column's
  default in the metadata (`ADD COLUMN` rewrites no row, as PostgreSQL 11's
  `attmissingval`);
- the map's bit `c` clear: NULL;
- else the slot is the popcount of the map's bits below `c` (one instruction for up to 48
  columns; a sum over the map's words beyond).

`DenseSQLRowHeader` is the table's columns by position: a name, a type hash, nullability,
a default (in its dense form), dropped or not. A position is never reused: `DROP COLUMN`
marks it dropped and no new row sets its bit; the old rows' values stay until a rewrite. A
change of a column's type is a new position (the old one dropped), as Logos's ADR 0027 D3.
The metadata is a Writ document in the catalog: it is the table's description, read once
at load, where Writ belongs.

The engine's types in a dense row:

| SQL type | Where | Form |
|---|---|---|
| boolean | slot | 0 or 1 |
| smallint, integer, bigint | slot | int64 |
| real, double precision | slot | the float's bits (real as a float, widened on read) |
| date, time, timestamp, timestamptz | slot | int64 in the catalog's units (C18) |
| numeric | extension, 2 words | the 128-bit coefficient; the scale in the reference's length field's place is not taken: a third word holds it |
| interval | extension, 2 words | months and days (two int32), microseconds |
| text, varchar, char(n) | extension | an `ArenaString`'s body (char(n) without its pad) |
| bytea | extension | a Writ string's body: the varint of the length, then the bytes (T4) |
| `any` (jsonb) | extension | a Writ image (`writ_image_root` reads it in place) |

`sql_bench`'s row of 24 bytes of data is 8 (the header and the map) + 32 (four slots) + 16
(`'row54321'`: a byte of length and 8 of text, padded) = 56 bytes, against 88; in a
clustered table the key `id` is not in the row: 48 bytes.

**As built (T-d, 2026-12-05).** `memoria/sql/dense_row.hpp` (`dense::encode`,
`dense::decode`; the laws in `tests/unit/sql_dense_row_test.cpp`: every stored type, 0 to
140 columns across the map's words, unaligned reads, the columns not used, defaults of
columns added later). A heap table is a `Multimap<RowId, UTinyInt>` of these rows; the
engine's row ids are the heap's RIDs (`Table::next_rowid` is `next_rid()`: an insert is
an append whose RID the indexes were given, an update keeps the RID, `TRUNCATE` removes
the rows and keeps the heap, so no RID is given again). A row is read in place, or
gathered when it spans leaves; its strings are views into it during the scan's call.
`real` is a float's bits; `numeric` three words (the coefficient's two, the scale);
`char(n)` as the engine holds it. The Writ row documents, their `TableHeader` and the
hex text of `bytea` are gone from tables (index keys keep their Writ form till T-e).

Measured (`pg_relation_size`, `pg_indexes_size`, PostgreSQL's functions, added for it:
the bytes of the containers' blocks), the table of section 1:

| Data in a row | Heap before, a row at a time / appended | Heap now, a row at a time / appended |
|---|---|---|
| 24 B (`a`, 100,000 rows) | 218 B / 108 B | 72.5 B / 78.3 B |
| 216 B | 638 B / 318 B | — / 279 B |
| 3 KB | 8.3 KB / 4.1 KB | — / 3.47 KB |
| 9 KB | refused | — / 10.3 KB |

The primary key's index is unchanged (129 B a row a row at a time, 64 B appended): T-e.

### T6. Large values

A table has a large-value table, made at its first large value: a heap table (T1, T2)
whose rows are a value's bytes, nothing else. A row whose dense form is larger than a
threshold has its largest values of the extension moved out, largest first, until it is
within the threshold; a moved value is an external reference (T5) to its RID there. The
threshold is chosen by measure (open question 1); PostgreSQL's is about 2 KB.

- A large value is written once: an `UPDATE` that changes it writes a new one and deletes
  the old (the old one lives on in the snapshots before). Deleting a row deletes its large
  values. No vacuum: the store's snapshots are the versions.
- The executor carries a large value as a reference (the table, the RID, the length, the
  first bytes); its bytes are read where they are needed: `length` and `octet_length` from
  the reference, `substring` and `get_byte` by a range read, `=`, `<` and `LIKE` by a
  streaming comparison that stops at the first difference, the result's text when a client
  asks for it.
- The API gives large values in parts, as SQLite's `sqlite3_blob_*`:
  `Statement::column_blob(i)` is a reader (`size()`, `read(offset, span)`), valid until the
  next `step`; `bind_blob(i, size, source)` takes a value from a source of bytes.
- A CLOB is a large `text`: its offsets are bytes. A `substring` by characters reads from
  the start (open question 4).

The range reads, an append to a key's values and the replacement of a range of them are
the containers' part (C22).

**Made at T-g (2026-12-05).** The large-value table is a `Multimap<RowId, UTinyInt>`, made
at a table's first large value, its container the last of the table's object's (T7). A
row whose dense form is above 2 KB has its largest strings and bytes moved out, largest
first, until it is within 2 KB or none is left above 64 bytes; a moved value's slot is a
reference with bit 32 set to two words of the extension, the value's RID in the
large-value table and its length. A row read gives the moved values read whole from the
large-value table, unless the scan does not use the column: a scan of the other columns
reads no large value. An `UPDATE` writes the row's large values anew and deletes the old
ones; a `DELETE` deletes them; `TRUNCATE` empties the large-value table. Not made: the
executor's references to large values (their reads where needed, `length` from the
reference) and the streaming API (`column_blob`, `bind_blob`): values are whole in the
executor (open question 11).
Laws: `tests/unit/sql_dense_row_test.cpp` ("large values moved out read the same");
SQL: `tests/sql/slt/large_values.test` (1 MB `text` and `bytea`); `memoria_large_values(t)`
counts a table's large values (no leaks after `UPDATE`, `DELETE`, a key moved,
`TRUNCATE`); `pg_table_size` counts the large-value table, `pg_relation_size` does not
(PostgreSQL's TOAST). C22 was not needed: a value is one entry of the large-value table,
read whole.

### T7. The system catalog

The catalog is three containers in the store, beside the tables and in the same snapshot
(so DDL is transactional, as PostgreSQL's: a `CREATE`, `ALTER` or `DROP` in a transaction
rolls back with its data):

- **The catalog proper, RID → Writ**: a heap table (the weighted `Multimap` of T2, C20)
  whose rows are Writ documents, an object a row: a table, an index, a view, a sequence, a
  schema, a tablespace, a database. **An object's OID is its row's RID**: stable while the
  object exists, monotone, never given twice, and OID 0 is NULL (no object: an optional
  reference, "the default tablespace"). Every reference between objects is an OID: an
  index to its table, a table to its schema and tablespace, a view to what it reads. An
  object's document holds its kind, its name, its schema's and tablespace's OIDs, its
  containers, its constraints, and, for a table, its `DenseSQLRowHeader` (T5: a
  plain Writ structure) and its counters (a clustered table's `seq`, T2).
- **The symbolic entries, String → Writ** (a `Multimap`): a qualified name,
  `<schema OID>/<name class>/<name>`, to a small Writ document of the object's OID and
  kind. The value is a document and not an OID because a name may lead to several
  objects (overloaded functions, whose names carry their signatures; a type and a table
  written alike live in different name classes). Relations (tables, indexes, views,
  sequences) share one name class a schema, as PostgreSQL's. `RENAME` changes this index
  only; nothing refers to an object by its name.
- **The reverse references, a `Set` of dense keys `[referenced OID, referencing OID]`**:
  who refers to an object, for `DROP ... RESTRICT` (refused while referenced) and
  `CASCADE` (the referencing objects dropped first), as PostgreSQL's `pg_depend`. The
  forward references are in the objects' documents; objects are made rarely, so the third
  index costs nothing that matters.

Names resolve as PostgreSQL's: a database, then a schema, then the object; an unqualified
name by the `search_path`; a session's temporary schema (`pg_temp`) holds its temporary
objects in the session's temporary containers (C8). The catalog is read by SQL as the
system tables of `pg_catalog` and `information_schema`: external relations over these
containers (6.5, R3), no mechanism of their own.

**Bootstrap.** The three containers have fixed ids. When a store is made, its first RIDs
are the system objects (the database, the schemas `pg_catalog` and `public`, the default
tablespace), as PostgreSQL's system objects have fixed OIDs.

**Containers are given, not computed.** Making an object makes its containers with fresh
ids and records them in its document as `(tablespace OID, container id)`; the ids computed
from a number (`ctr_id(n)`, blocks of 64) go.

**Tablespaces** (the user's decision, 2026-12-05). For now every tablespace maps to the one
store (a name, a policy, an account of volume), and everything is made so that a
tablespace can be moved to a store of its own (a file, a device) later: a container's
reference names its tablespace from the start, `(tablespace OID, container id)`, and
nothing finds a container but through it. A transaction writing two stores commits by the
stores' two- or three-phase commit (the stores have it), the system store the
coordinator.

**Databases** (the user's decision, 2026-12-05). A store is one database now; a cluster or
federation of databases comes later, over the stores' distributed commit. The database is
an object of the catalog from the start (its first RID), so a name's database level is a
lookup to add, not a format to change.

**Privileges and roles** are not made now; an object's document has no owner or ACL until
they are designed.

**As built, step T-c1 (2026-12-05).** T-c is four steps, each with the corpus green: c1 the
catalog on the three containers (this), c2 `DROP ... RESTRICT/CASCADE` over the reverse
references and `ALTER ... RENAME TO`, c3 schemas (`CREATE`/`DROP SCHEMA`, qualified names,
`search_path`), c4 the relations of `pg_catalog` and `information_schema`.

- The containers, of fixed ids: 1, the objects, `Multimap<RowId, UTinyInt>` (C20) whose
  rows are Writ images; 2, the names, `Map<WritKey, WritDoc>` of `Varchar` keys; 3, the
  reverse references, `Set<WritKey>` of `WritTuple` keys `[referenced, referencing]`
  (dense keys at T-e). The tables' containers are numbered from 4, given when an object is
  made and recorded in its document; the next number is the largest recorded plus one.
- The bootstrap, when a store is made: OID 1 the database `memoria` (its name in the
  catalog; `pg_database.datname` and `current_database()` give the file's name, `memory` in
  memory, P-b), 2 the tablespace
  `pg_default`, 3 the schema `pg_catalog`, 4 the schema `public`, 5 the schema
  `information_schema` (T-c4) (a schema refers to the database).
- An object's document, a Writ map: `kind` (`database`, `tablespace`, `schema`, `table`,
  `index`, `view`), `name`, `schema` and `tablespace` (OIDs, 0 for none), `refs` (the OIDs
  it refers to: the forward references, whose reverse entries are in container 3),
  `containers` (a table's heap then its unique keys' indexes, 0 for a key without one; an
  index's), `sql` (the definition, for what is still an expression: defaults, checks,
  views' queries; a table's columns become fields with T-d's `DenseSQLRowHeader`).
- A name's key: `<schema OID>/<class>/<name>`, the class `r` for relations (tables,
  indexes, views: one class, as PostgreSQL's `pg_class`), `n` for schemas and `t` for
  tablespaces under OID 0; its value the map `{oid, kind}`.
- The catalog is read back by the objects in OID order, the order they were made in: what
  an object refers to was made before it, so no sort by kind.

**As built, step T-c2 (2026-12-05).** `DROP TABLE | VIEW | INDEX ... [CASCADE | RESTRICT]`
and `ALTER TABLE | VIEW | INDEX [IF EXISTS] name RENAME TO new`; records in
`tests/sql/slt/catalog.test`, PostgreSQL's.

- The views that read a relation are its reverse references (container 3), not a scan of
  the views' texts. `RESTRICT` (the default) refuses with 2BP01 while a view not dropped by
  the same statement reads it; `CASCADE` drops those views and the views that read them,
  the later made first (by OID, descending), then the relations named.
- A rename rewrites the object's document and its name's key; the OID and the references
  stay. As PostgreSQL's, `ALTER TABLE` and `ALTER INDEX` rename any relation and
  `ALTER VIEW` only a view (42809 otherwise).
- PostgreSQL's views refer to relations by OID; ours still keep their query as SQL text
  (till the views' definitions become trees). A rename rewrites the text of each view that
  reads the relation: each reference `old` becomes `new old`, the old name its alias, so
  the view's qualified columns (`old.col`) read as before; a reference with its own alias
  becomes `new`. A name that is the view's CTE there is left as it is.
- A table's and an index's name are their documents', not their SQL's: an index finds its
  table by the last of its references (the table's OID), so a renamed table's indexes and
  keys load with it.

**As built, step T-c3 (2026-12-05).** Schemas, PostgreSQL's: `CREATE SCHEMA [IF NOT
EXISTS]`, `DROP SCHEMA [IF EXISTS] ... [CASCADE | RESTRICT]`, `schema.name` wherever a
relation is named (FROM, DML's targets, DDL), `schema.table.column` and `schema.table.*`,
`SET search_path TO | = ...`, `SET ... TO DEFAULT`, `RESET`, `SHOW search_path`; records in
`tests/sql/slt/schemas.test`.

- The engine's catalog keys a relation by its schema's OID and its name (`rel_key`,
  never shown); `Storage::resolve(schema, name)` gives the key of a qualified name, or of
  a name by the search path: pg_catalog first unless the path names it, then the path's
  schemas that exist (`"$user"`: the schema of the session's user's name, its
  `session_authorization`, when there is one; for creation too. Until V8, 2026-12-11, only
  `current_schema` read it so, and names and creation skipped it). Tables, views, indexes and
  external relations share one namespace a schema, as `pg_class`.
- A relation is made in the named schema or the first of the path that exists (3F000
  otherwise); an index in its table's schema. The search path is the session's; a
  `ROLLBACK` (`ROLLBACK TO`) restores it as it was at `BEGIN` (the savepoint).
- A view's SQL is stored with its references qualified (`"s"."t"`), so that it reads
  what its names named when it was made, whatever the path later; the renames of T-c2
  match those qualified references.
- `DROP SCHEMA` refuses while the schema has relations (2BP01), and `pg_catalog`
  always; `CASCADE` drops its relations and, as `DROP ... CASCADE`, the views elsewhere
  that read them. `public` can be dropped and made again (another OID).
- External relations (`Database::attach`) are `pg_catalog`'s: found first by their
  names alone; a table of the same name is made in another schema and read qualified.

**As built, step T-c4 (2026-12-05).** The catalog as relations, PostgreSQL's names and
columns, a subset (`dsl-engine/sql/lib/catalog_relations.cpp`; records in
`tests/sql/slt/pg_catalog.test`, PostgreSQL's):

| relation | columns |
|---|---|
| `pg_namespace` | oid, nspname |
| `pg_class` | oid, relname, relnamespace, relkind (`r`, `v`, `i`), relnatts, relhasindex |
| `pg_attribute` | attrelid, attname, attnum, attnotnull, atthasdef, attisdropped |
| `pg_tables` | schemaname, tablename, tablespace, hasindexes, hasrules, hastriggers, rowsecurity |
| `pg_views` | schemaname, viewname, definition |
| `pg_indexes` | schemaname, tablename, indexname, tablespace, indexdef |
| `information_schema.schemata` | catalog_name, schema_name |
| `information_schema.tables` | table_catalog, table_schema, table_name, table_type |
| `information_schema.columns` | table_catalog, table_schema, table_name, column_name, ordinal_position, is_nullable, data_type, character_maximum_length, numeric_precision, numeric_scale |
| `information_schema.views` | table_catalog, table_schema, table_name, view_definition |

- They are external relations (6.5, R3) attached when a store is made, one scan pattern
  each; their rows are the catalog's as it is when they are opened (in a transaction, its
  own DDL included), so the planner's filters and joins apply as to any relation.
- A unique key is an index, as PostgreSQL's (`<table>_pkey`, `<table>_<cols>_key`), in
  `pg_class` and `pg_indexes`; it is part of its table's object. (T-c4 gave it no OID;
  P-d gave keys OIDs of their own, docs/sql-pg-compat-design.md.) A view's columns are its
  query's, bound when the relation is read.
- The relations and columns above are T-c4's; P-d added `pg_type`, `pg_index`,
  `pg_constraint`, `pg_attrdef` and the columns drivers read (docs/sql-pg-compat-design.md,
  "P-d as built"), and the defaults' texts and the indexes' attributes in `pg_attribute`.
  Not there yet: owners and ACLs (`pg_roles` and `pg_user` have the one user); `definition`
  is the view's stored query text (its references qualified, T-c3), not PostgreSQL's
  deparsed one.

### T8. What stays Writ

External relations (the introspection catalog, datascope's), the executor's intermediates
(5.3, 6.3), messages, and `any` columns' values. Datascope and the relation adapters read a
dense table through `DenseSQLRowHeader` and `to_writ`.

## 3. Laws and their tests

- **The RIDs' laws** (the containers' law suite, as the other containers' in
  docs/ctr-api-design.md), against a model (a vector of RIDs and rows), random sequences of
  appends, updates, deletes of single rows, of ranges and of the last rows, commits and
  reopens: every row's RID is the model's (stable); each new RID is greater than every RID
  given before by the container (monotone, across reopens); `find(rid)` is the row for a
  live RID and nothing for a deleted or never given one; a scan gives the live rows in
  increasing RID order; an update keeps the RID; `next_rid()` is the sum of the weights and
  the tail gap, plus 1; no RID is 0, and `find(0)` is nothing.
- **Clustered RIDs**: `(key, seq)` unique and never given twice under the same sequences;
  a unique key's RID is the key.
- **Datatype operations**, for every type with them, on random values and the edge values
  (zeros, -0, NaN, the ranges' ends, empty and long strings): `from_writ` then `to_writ` is
  the identity; `compare(from_writ(a), from_writ(b))` is `dt_compare(a, b)` and SQL's order
  of the engine's values; `equal` agrees with `compare == 0`; equal values hash equal;
  `words` is the length `from_writ` wrote.
- **Dense keys**: the order of a tuple's dense key is the lexicographic order of its
  columns'; a prefix orders before its extensions (C14's lookups by a prefix).
- **Dense rows**: writing a row then reading every column gives the values written (NULLs
  included); a row written before an `ADD COLUMN` reads the default; a dropped column is not
  read; values in the extension and external values read the same.
- **Large values**: a value of every size from 0 to several leaves reads back whole and by
  any range; the threshold moves values out and the row reads the same; `UPDATE` and
  `DELETE` leave no large value of the table without its row (a check over the table).
- **SQL**: the slt corpus and the PostgreSQL oracle (`pg-oracle.sh`) unchanged, plus tests of
  `bytea` and `text` values of 1 KB, 10 KB, 1 MB, `ALTER TABLE ... ADD COLUMN ... DEFAULT`.

## 4. Requirements to the containers

- **C20. A `Multimap` of entries weighted by the container.** A SUM stream of the entries'
  weights beside the key and value streams; in an ordinary `Multimap` an entry's data are
  given by the caller, here the weights (each greater than 0) are set by the container
  itself and read from outside only as RIDs, the sum of the weights up to and including the
  entry; RID 0 is NULL. The customisation is the container's: an append's weight 1 plus the
  tail gap, a delete's weight moved to the next entry (or to the tail gap, for the last
  entries), the tail gap in the root's metadata, versioned with the tree. Its API in RIDs:

  ```cpp
  Rid  append(std::span<const uint8_t> row);          // at the end; the RID given
  Rid  append(source of rows);                       // a batch; the first RID given
  std::optional<EntryChunk> find(Rid rid) const;     // nothing for 0, a deleted or a never given RID
  bool update(Rid rid, std::span<const uint8_t> row); // the RID kept
  bool remove(Rid rid);
  void remove(Rid from, Rid to);                     // [from, to)
  EntryChunk scan(Rid from = 1) const;               // live entries in RID order, with their RIDs
  Rid  next_rid() const;                             // the sum of the weights + the tail gap + 1
  ```

  The packed layer has SUM buffers (`DTOrdering::SUM`, `find_ge_fw_sum`) and branch
  structures for them (`IdxSearchType<PkdSearchType::SUM>`); no container's stream uses them
  yet.

  **As built (T-b).** `Multimap<RowId, Value>`: a `Multimap` whose key is the datatype
  `RowId` (a tag; type hash 48), specialised in its factory, its API and its input. Stream 0
  is `[StreamSize, PackedDataTypeBuffer<UBigInt, SUM>]` (the weights), stream 1 the values.
  `Value` is of fixed size (a row's bytes: `UTinyInt`); a row is given to the caller as one
  span of its values: in place when it is in one leaf, gathered when it spans leaves. The API (`containers-api/.../multimap/rowid_multimap_api.hpp`):

  ```cpp
  using Rid = uint64_t;                                        // 0: NULL
  CtrSizeT size() const;                                       // the rows
  Rid  next_rid() const;
  Rid  append(Span<const ValueView> row);                      // the RID given
  Rid  append_rows(CtrBatchInputFn<CtrInputBuffer> producer);  // buff.add_row(...); the first RID
  bool read(Rid rid, RowFn fn) const;                          // fn(row): its values, contiguous
  bool contains(Rid rid) const;
  bool update(Rid rid, Span<const ValueView> row);             // the RID kept
  bool remove(Rid rid);
  CtrSizeT remove(Rid from, Rid to);                           // the live rows of [from, to)
  CtrSizeT scan(Rid from, ScanFn fn) const;                    // fn(rid, row) until false
  ```

  Each operation is one descent by the sums (`ge(sum(path(0, 1)))`: the first entry whose
  sum up to and including it reaches the target) and, for a change, one batch insert or one
  removal and one update of a weight in place (`ctr_try_update_stream_entry`). The laws are
  `tests/unit/ctr_rowid_multimap_test.cpp` (162 thousand checks: appends single and in
  batches over several calls of the producer, updates, removals of rows, of ranges and of the
  last rows, RIDs never given and 0, rows across leaves, commits and reopens, three seeds of
  600 operations). The tail gap is the terminal entry's (T2), not in the root's metadata.
- **C21. Keys of words compared by state bound at open.** *(Not needed for the engine's
  types: T-e's keys are ordered bytes, T3. The fallback for a datatype ordered only by a
  comparison: T3's "Decided".)* A key datatype of 64-bit words
  (as `WritKey`'s storage) whose comparison is not static: the container binds, when it
  is opened, the comparison of the key's type tuple from its type name (the nodes' ext
  data, as `WritKeyExtData` is), and the packed key buffers compare through it. No check of
  a key's image against the type beyond its length in words (the engine builds keys from
  values of the type; `writ_key_check` was a fifth of an `INSERT`, 12.1).
- **C22. An entry's values by position.** For a `Multimap` entry (heap and clustered
  tables, large values): a descent to an offset in its bytes; a read of a range of them; an
  append to them; a replacement of a range. `values_chunk(idx)` selects a key, not an
  offset; the tree has the counts for it.

## 5. Requirement to Logos

- **L2. A Writ view of a scalar over raw memory.** An `AnyVal`-compatible view of a value
  given its type tag (from metadata) and the memory of its bytes, with no `WritCtr`:
  non-owning (valid while the memory is) and owning (with a holder of the memory). Strings
  and typed arrays need nothing: their bodies are their views (T4, T5). Without L2,
  `to_writ` copies a scalar into an arena.

## 6. Stages

| Stage | Content | Done when |
|---|---|---|
| T-a | the datatype catalog: `Binary`, `Interval`; `DatatypeOps` for the engine's types; their laws | the laws green on every type (done 2026-12-05, T4) |
| T-b | the weighted `Multimap` (C20) and the RIDs' laws | the laws green; monotone RIDs across reopens (done 2026-12-05, `Multimap<RowId, Value>`) |
| T-c | the system catalog (T7): the three containers, OIDs, bootstrap, names, dependencies; `pg_catalog`'s tables the engine needs | the SQL corpus green on it; `DROP ... RESTRICT/CASCADE` and renames with PostgreSQL's results (done 2026-12-05: c1 containers, c2 DROP/RENAME, c3 schemas, c4 `pg_catalog`/`information_schema`) |
| T-d | heap tables of `DenseSQLRow`s on the weighted `Multimap`; `bytea` as bytes | the corpus green; volume measured (the probe of section 1) (done 2026-12-05, T5's "As built") |
| T-e | dense keys for indexes (C21) | the corpus green; index volume and `INSERT`'s instructions measured (done 2026-12-05: ordered bytes, C21 not needed; T3's "As built") |
| T-f | clustered tables (unique, `(key, seq)`); no index for the primary key | the corpus green; volume measured (done 2026-12-05 for integer keys, T2's "As built"; other keys: open question 10) |
| T-g | large values (C22): the large-value table, references, the streaming API | large values' laws green; `text`/`bytea` of 1 MB in the slt corpus (done 2026-12-05 without the executor's references and the streaming API: T6's "Made at T-g", open question 11) |
| T-h | `ALTER TABLE` (`ADD`/`DROP`/`RENAME COLUMN`, `RENAME TO`) on the catalog | PostgreSQL's results in slt (done 2026-12-05: "T-h as built" below) |
| T-i | datascope and the relation adapters over dense tables | datascope's tests green (done 2026-12-05: "T-i as built" below) |

**T-h as built (2026-12-05).** `ALTER TABLE [IF EXISTS] t ADD [COLUMN] [IF NOT EXISTS]
def`, `DROP [COLUMN] [IF EXISTS] c [CASCADE | RESTRICT]`, `RENAME [COLUMN] c TO d`
(`RENAME TO` was T-c2's). A table's SQL in the catalog (T7) is its `CREATE TABLE` and the
`ALTER TABLE`s since, applied in turn when the catalog is read (`apply_alter`).

- `RENAME COLUMN` and `ADD COLUMN` without a default (or with one on an empty table)
  change the definition only: a row written before reads the new column as NULL (T5's
  rows carry their column count). The indexes' SQL is written again with the new names.
- `ADD COLUMN` with a default (evaluated a row at a time, as PostgreSQL's volatile
  defaults are), `NOT NULL` on rows there, or a `CHECK`, and `DROP COLUMN` make the table
  again: its rows read, its containers dropped and made of the new definition (clustered
  or not anew: the primary key's column dropped makes a heap), the rows appended, the
  indexes on a column dropped gone, the others refilled. Large values are read and moved
  out again.
- A key, a check that reads a dropped column goes with it (PostgreSQL's). `ADD COLUMN`
  with `PRIMARY KEY` or `UNIQUE` is refused (0A000): `CREATE UNIQUE INDEX` after it.
- A view that reads the column (by its name in the view's SQL): `DROP COLUMN` refuses
  (2BP01) or with `CASCADE` drops it; `RENAME COLUMN` refuses (0A000). PostgreSQL renames
  under a view (its views keep column numbers); ours keep SQL text.

`tests/sql/slt/alter_columns.test` (58 records, PostgreSQL's results): heap and clustered
tables, indexes kept and dropped, defaults, `NOT NULL`, checks, a rollback (the catalog
read again with the `ALTER`s), views, large values.

**T-i as built (2026-12-05).** Two parts: a database that outlives its process, and a
reader of a database that is not the engine's.

- **A database in a file.** `Database::open(path)` (`msql --db PATH`): a memory store's image,
  read whole when the file is there, made when it is not. It is written (aside, then renamed
  over the file) by `Database::checkpoint()` and the statement `CHECKPOINT`, and when the
  database closes, a transaction open then rolled back; not at each commit. So a process that
  dies loses the commits since the last write: the durability of a document saved by an
  editor, the interim until the engine runs on a store of its own durability (SWMR, the
  roadmap). The store keeps no history (a commit drops the master before), so the image is
  the database's blocks.
- **Inspection** (`memoria/sql/inspect.hpp`): the database of a memory store's snapshot, read
  only, by the engine's own catalog and rows (the dense rows decoded as the engine's scans
  decode them, large values read whole): `relations()` (tables, views, indexes; columns, SQL,
  containers) and `rows(oid, fn)` (RID and the row as a JSON object). This is T8's adapter:
  the engine's code, not a second reader of `DenseSQLRow`, so a change of the row format has
  one reader to change.
- **datascope**: `sql_relations`, `sql_columns`, `sql_rows` over the open stores (README,
  "SQL database relations"); the inspection is kept with the snapshot (`Snapshot::cached`).
  `datascope.sql_database` makes a database with `msql` (clustered and heap tables, an index,
  NULLs, escapes in JSON, a 30 KB value, a view, an `ALTER`) and reads it.

Costs are stated at each stage as in the rest of the engine: volume by the probe of
section 1 (bytes a row, by container), and `sql_bench`'s instructions before and after.
Expected for `sql_bench`'s table `a`: the table about 70 bytes a row (a 48-byte row, its
8-byte key, the multimap's own ~16) and no primary key's index, against 218 + 129 now (a
row at a time) or 108 + the index (appended).

## 7. Open questions

1. The threshold of large values (T6), and whether a short string goes in its slot (a
   string of up to 7 bytes costs a slot and 8 or 16 bytes of extension), by measures on
   the corpus.
2. Slots of 8 bytes for `boolean`, `smallint`, `integer`: a packed form of narrow columns,
   if narrow tables of integers turn out to matter; the slot's popcount address is the
   price.
3. A run-length coding of the weights (C20), nearly all 1s: 8 bytes a row now.
4. A CLOB's character offsets: counts of characters in the tree's nodes (a container's
   part) or a read from the start.
5. `numeric`'s width: two words of the engine's own until Writ's decimal is 128 bits (C11).
6. `seq` of a clustered table of a key not unique: the engine's counter in the catalog
   (T7), or the clustered container's own, as the heap's RIDs are.
7. When tablespaces move to stores of their own (T7: one store now, the addressing ready).
8. The cluster or federation of databases (T7: a store a database now).
9. Privileges and roles: not made now (T7).
10. Clustered tables of keys not integers (text, several columns) and of keys not unique
    (`(key, seq)`): the engine's row ids are int64 (scans, indexes, DML), so such a table's
    RID would be its key's bytes, a change of the engine's row ids throughout (T-f made
    integer keys only).
11. Large values in the executor as references (T6): read where needed, `length` from the
    reference, compared as streams; the API's `column_blob`/`bind_blob` over them. Until
    then a large value is read whole when its column is used (T-g).
