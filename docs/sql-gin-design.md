# SQL: jsonb and arrays in keys, GIN indexes (J5)

Status: accepted 2026-12-11, decided under the standing instruction to follow PostgreSQL's
behaviour (the user: «продолжай по плану автономно ... На развилках действуй по своей
рекомендации»). Stage J5 of docs/sql-json-design.md; it builds on docs/sql-tables-design.md
(T3 dense keys, its decision "which types key an index").

## 1. What PostgreSQL has

- **btree over jsonb and arrays.** `jsonb_ops` (btree) orders jsonb as `compareJsonbContainers`
  does. `array_ops` orders arrays element by element (a NULL element after every value), then by
  the number of elements, the number of dimensions, the dimensions and the lower bounds
  (`array_cmp`). Primary keys, unique constraints, `CREATE INDEX` and `ORDER BY` use them.
- **GIN.** An inverted index: every value of the column yields a set of *entries* (the
  opclass's `extractValue`); the index maps an entry to the rows that have it. A query yields
  entries too (`extractQuery`) and a strategy: the rows having all of them (AND) or any (OR).
  The rows found are *rechecked*: the operator is evaluated on the row (`recheck` true for
  every jsonb and array operator but `?`; the result is the same either way).
  - `jsonb_ops` (the default): an entry per object key and per array string element (a key
    flag: `?` finds them), and one per scalar value (flagged by type: null, bool, number in
    its normalized text, string). Operators `@>`, `?`, `?|`, `?&`, `@?`, `@@`.
  - `jsonb_path_ops`: an entry per scalar, the hash of its path's keys and its value.
    Operators `@>`, `@?`, `@@`.
  - `array_ops`: an entry per distinct non-NULL element. Operators `&&` (any), `@>` (all),
    `<@`, `=` (all, and arrays with no entries: an empty array's rows are found by a special
    entry).
  - `@?` and `@@` extract entries from the jsonpath's equality filters and accessor chains
    (`gin_extract_jsonb_query` with a jsonpath: a tree of AND and OR nodes); a path with
    nothing to extract is a full scan.
- An index is chosen by the planner by cost; `enable_seqscan = off` makes it prefer one.

## 2. Decisions

### G1. Key encodings of jsonb and arrays (ordered bytes)

T3's codes take two more types; each code is self-delimiting and its bytes order as the
type's order (the law of T3).

- **jsonb**: `0x60`, then the tokens of `compareJsonbContainers`' walk, in its order, each
  ordered as that comparison orders it:
  - an array's begin: `0x90`, its number of elements as an integer key, then `0x00` for a raw
    scalar (a top-level scalar), `0x01` for an array. The count first: PostgreSQL reassigns
    the result by the count after comparing the raw flag, so the count decides first (an empty
    top-level array sorts before `null`).
  - an object's begin: `0x91`, its number of pairs.
  - a key: `0x82`, the string's bytes as T3's strings (escaped, terminated).
  - a scalar: its type's rank byte (null `0x80`, string `0x82`, number `0x83`, boolean
    `0x84`), then the value: nothing, T3's string, T3's numeric (`1.0` and `1` the same
    bytes), `0x00`/`0x01`.
  - the ends are not written: the counts delimit the containers.
  A scalar's rank byte is below a container's (`0x80`–`0x84` < `0x90` < `0x91`), as
  `type_rank` orders a scalar before a container at the same place. Strings compare bytewise
  (the engine's collation is C, R3).
- **arrays**: `0x50`, each element's T3 key (NULL `0xF0`, after every value), then `0x00`.
  Element codes are all above `0x00`, so a shorter array whose elements are a prefix of a
  longer one's sorts first, as `array_cmp`'s count does. The engine's arrays have one
  dimension and lower bound 1 (array.hpp), so `array_cmp`'s dimensions and bounds, compared
  after the count, never differ and are not written.
- `key_column_size` skips both (a jsonb by its tokens, an array to its `0x00` and the ints).
- jsonb and arrays then key primary keys, unique constraints and btree indexes; `json` and
  `jsonpath` keep their refusal (no btree opclass in PostgreSQL either).

Laws (tests/unit/sql_dense_key_test.cpp, the suite run over the new types): for random jsonb
documents and arrays (nested, with NULLs, numbers of every scale, empty containers, raw
scalars), the bytes' order is `jsonb_compare`'s and `array_cmp`'s, equal values give equal
bytes, a key's columns are skipped exactly.

### G2. GIN indexes

- `CREATE INDEX name ON t USING gin (col [opclass])`: `Index` gains `method` (btree, gin) and
  `opclass`. One column (PostgreSQL's GIN takes several; one is what its uses need). Opclasses:
  `jsonb_ops` (jsonb's default), `jsonb_path_ops`, `array_ops` (arrays' default). Another
  type: PostgreSQL's 42704 "data type %s has no default operator class for access method
  "gin"". The catalog: `pg_am` gains gin (2742), `pg_opclass` the three, `pg_indexes` the
  statement's text.
- **The container** is T3's `Set<Varchar>`: a key per (entry, row), the entry's bytes, then
  the RID's (an integer key). The entry's bytes are self-delimiting (a T3 string of the
  entry), so the RIDs of an entry are the keys after its prefix, in RID order. A row's
  entries are deduplicated before they are written; an update removes the old row's and
  writes the new row's; `TRUNCATE`, `DROP` as for btree indexes.
- **Entries** are PostgreSQL's, as bytes:
  - `jsonb_ops`: a flag byte (`K` key, `N` null, `T` bool, `D` number, `S` string), then the
    text: a key's or string's bytes, a bool's `t`/`f`, a number's normalized text
    (`numeric_normalize`: no trailing zeros, so `1.0` and `1` are one entry). A key's or a
    string's text longer than 1717 bytes is its 8-byte FNV-1a hash after the flag ORed with
    0x10 (PostgreSQL's `JGINFLAG_HASHED`, which hashes past 125 bytes; here past the
    length no index key could hold before, so stored entries kept their form; Q-R25).
  - `jsonb_path_ops`: 4 bytes, PostgreSQL's hash of the path's keys and the value.
  - `array_ops`: the element's T3 key; a NULL element none (no operator's match needs one).
    An element's key longer than 1718 bytes is `0xFF` and its 8-byte hash (Q-R25).
    An array of no element has no entry: `=` and `@>` of a query with none read every row
    (the table's scan, below), so no entry for empty arrays is needed.

### G3. The planner

A conjunct of the WHERE (or a join's ON over one table) of the form `col OP x`, `col` a
GIN-indexed column, `x` an expression of no column of the table (a constant, a parameter, an
outer column), `OP` one of the opclass's operators, makes an index read:

| opclass | operator | entries of `x` | strategy |
|---|---|---|---|
| jsonb_ops | `@>` | keys and values of `x` | all |
| jsonb_ops | `?` | the key `x` | all |
| jsonb_ops | `?|`, `?&` | the keys of the text array `x` | any / all |
| jsonb_ops, jsonb_path_ops | `@?`, `@@` | the jsonpath's (J5.3) | its AND/OR tree |
| jsonb_path_ops | `@>` | the hashes of `x`'s paths | all |
| array_ops | `&&` | `x`'s elements | any |
| array_ops | `@>` | `x`'s elements | all |
| array_ops | `=` | `x`'s elements | all |

- `x`'s entries are made at run time (a parameter's, an outer row's value). An `all` with no
  entries (`col @> '{}'`, `@> '[]'`) reads every row: PostgreSQL's full-index scan, here the
  table's scan.
- The read is a node over the table: for each entry, its RIDs (sorted, a prefix's keys);
  their intersection (all) or union (any); the rows fetched by RID in RID order. The
  conjunct stays as the filter above it (the recheck): the results are the scan's results.
- The choice: a table no btree index reads for takes a GIN read when a conjunct allows one
  (its estimate rows / 10). The recheck makes the rows the scan's, in RID order as a scan
  gives them, so the choice changes no result. EXPLAIN's line is
  `Bitmap Heap Scan t (gin index: col op)`.
- `<@` (array_ops) and `@>` with no entries are not index reads (PostgreSQL's `<@` scans the
  index whole).

### G4. Laws and tests

- For random tables of jsonb documents and arrays and random queries of each operator, the
  rows with the GIN index are the rows without it (as sets; ordered by RID they are the same
  list), after inserts, updates, deletes and a rollback.
- pgdiff: jsonb.sql's and arrays.sql's GIN sections (`CREATE INDEX ... USING gin`, the
  queries with `enable_seqscan = off`, their counts), `gin.sql` where it is jsonb's and
  arrays'.

### G5. Costs

The containment query `SELECT count(*) FROM t WHERE j @> '{"k": v}'` over 100,000 rows, with
and without the index (build/release, callgrind), and an insert's cost with the index: the
instruction counts in the progress entry.

## 3. Stages

- **J5.1** G1: jsonb and arrays as keys (primary keys, unique, btree indexes, `ORDER BY`
  through the index), the laws.
- **J5.2** G2–G3 for `jsonb_ops` and `array_ops` (`@>`, `?`, `?|`, `?&`, `&&`, `=`), G4's laws,
  catalog, EXPLAIN, pgdiff.
- **J5.3** `jsonb_path_ops`, the jsonpath operators `@?`, `@@` (the AND/OR tree), costs (G5).

## 4. Progress

- **J5.3 done** 2026-12-11: `@?` and `@@` by `jsonb_ops` and `jsonb_path_ops`: lib/gin.cpp's
  `JpExtract`, a port of jsonb_gin.c's extract_jsp_query (an equality's path keys and value,
  a lax string as a key's or a value's entry, filters and EXISTS, De Morgan through `!`, an
  and's unsupported arm left to the recheck, an or's making the whole a scan). The query is a
  tree (`GinQuery::Mode::tree`), `Storage::gin_lookup` intersects and unites its entries' RIDs.
  The law's predicates now include random jsonpaths (paths of keys, `[*]`, `[0]`, `.*`, `.**`;
  `==`, `!=`, `&&`, `||`, `!`, `exists`, filters; lax and strict), 1200 per run.
  G5 costs (build/release, callgrind on `benchmarks/sql_bench 100000 <probe>`, instructions
  of the query; e(id, j) with j = {"k": n % 1000, "g": n % 100, "t": ["x" || n % 3]}):

  | probe | by the index | without (the scan) |
  |---|---|---|
  | `j @> '{"k": 7}'` (100 rows) | 38.9 M | 4730 M |
  | `j @@ '$.k == 7'` | 58.0 M | 6733 M |
  | 100,000 rows inserted | 3717 M (37.2 K/row) | 1475 M (14.8 K/row) |

  A GIN index of jsonb_ops costs an insert 2.5 times its cost without (6 entries a row).

- **J5.2 done** 2026-12-11: G2–G3 for `jsonb_ops`, `jsonb_path_ops` (`@>`) and `array_ops`.
  lib/gin.hpp (the opclasses' entries and queries); `Index::gin`, `opclass` (the catalog's SQL
  keeps `USING gin (col opclass)`, a table rewritten too); storage.cpp's `gin_cols`, the writes'
  entries (one row, batches, updates, deletes, CREATE INDEX), `gin_lookup` (entries' RIDs
  intersected or united); the binder's `gin_read` for a table's conjunct; `run_index_scan`'s
  GIN path. Catalog: `pg_am` gin, `pg_opclass` the three, `pg_indexes`' `USING gin`. `CREATE
  INDEX CONCURRENTLY` accepted. The laws (tests/unit/sql_gin_test.cpp): 800 random predicates
  of every operator over 340 random rows, the rows by the index the rows without it, after
  updates, deletes, inserts and a rollback; PostgreSQL's messages. Open: indexes over
  expressions (`USING gin ((j->'array'))`), GIN under UPDATE/DELETE's own row choice, J5.3.

- **J5.1 done** 2026-12-11: G1 (dense_key.cpp's `ArrayCode`, `JsonbCode`; json.hpp's
  `jsonb_key_append`, the tokens of jsonb.cpp's walker; `key_column_size` skips both). jsonb and
  arrays key primary keys, unique constraints and indexes (database.cpp's refusal gone). The
  laws (sql_dense_key_test.cpp): 20,000 random pairs each of jsonb documents and of int4 and
  text arrays with NULLs, the bytes' order `compare()`'s, the columns skipped exactly.
