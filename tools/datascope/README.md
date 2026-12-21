# datascope

SQL over Memoria introspection relations (design: [docs/datascope-design.md](../../docs/datascope-design.md)).
The query engine is Memoria's SQL engine (`dsl-engine/sql`, PostgreSQL's dialect;
docs/sql-engine-design.md 6.5): every relation is a read-only external relation of the same name,
and `WITH RECURSIVE` walks hierarchies. A build of the core only (`BUILD_CORE_ONLY`) has no SQL
engine and uses SQLite, with the relations as virtual tables. Booleans come out as 1 and 0, an
integral numeric (a `sum` of integers) as an integer. Stores are opened for inspection, so nothing writes to their
files. `--demo` adds synthetic relations, for trying the tool without a store.

<!-- kb-anchor: tools.datascope.command_line -->
## Command line

```
datascope [options] [open <name>=<path> ...] -e <sql> [-e <sql> ...]   run queries, print results
datascope [options] [open <name>=<path> ...]                           interactive SQL shell
datascope dump <path> <block_id|block_uid> [<snapshot_id>]             the text dump of one node
datascope mcp [options]                                                MCP server on stdio
datascope mcp --http [http options] [options]                          MCP server on Streamable HTTP
```

`mcp --http` listens on `127.0.0.1:8765/mcp` by default; `datascope --help` lists its options
(`--listen`, `--token-file`, `--tls-cert`/`--tls-key`, `--allow-origin`, ...). It speaks MCP
2026-07-28 (stateless) and the handshake revisions 2025-11-25 to 2024-11-05 (with sessions);
see "MCP over HTTP" in the design for the headers, statuses and security checks.

Options: `-f table|jsonl|csv` (default `table`), `--lock` (open SWMR stores with a shared lock,
which fails while a writer has the store open; without it a live store can be inspected),
`--snapshot-cache=N` (open snapshots kept per store, default 32), `--demo`, `--demo-nodes=N`,
`--demo-roots=N`, `--demo-damage=K` (every K-th synthetic node carries an error). `dump` prints
one node's text dump (`node_dump`), named by its block id or its block UID (`nodes.block_uid`,
with or without `COW<...>`), read in the given snapshot or in the first snapshot of the history
that has the block. For a memory store, quote the UID: it is the same in every process.

The name of a store is its `store_id` in every relation; several stores can be open at once. The
kind is detected from the file: an SWMR store by the superblock magic numbers at offset 0 and the
profile hash after them (`swmr-cow` for CowProfile, `swmr-cowlite` for CowLiteProfile, `oltp`
for an OLTP store: CowLiteProfile with an eviction queue instead of block counters, one branch,
the head's snapshot only), an LMDB
store by the meta page magic at offset 16 (`lmdb`; open the data file, the lock file is not
needed), a memory store dump by its `MEMORIA` signature (`memory`).

The shell reads statements ending with `;` (they may span lines) and these commands: `.help`,
`.tables`, `.schema [name]`, `.mode table|jsonl|csv`, `.stores`, `.open [--lock] <name> <path>`,
`.close <name>`, `.quit`; `open <name>=<path> ...` and `close <name>` do the same as `.open` and
`.close`. It prints prompts only when stdin is a terminal, so it also runs scripts.

`EXPLAIN <query>` shows the plan and the access pattern each relation is read with:
`External containers by (store_id, snapshot_id)` binds those columns once, a `Bind Join (per row)`
above it opens the relation per row of what it is joined to, `External Scan edges` reads all of
it. Equalities of a relation's columns to constants, parameters or the columns of what is joined
before it choose the pattern (SQLite's `EXPLAIN QUERY PLAN` in a core-only build).

<!-- kb-anchor: tools.datascope.store_relations -->
## Store relations

| Relation | Access patterns (beside `{}`, a scan of every open store) |
|---|---|
| `stores(store_id, path, kind, profile, file_size, block_size, clean, needs_recovery, has_block_counters, shared_lock)` | `{store_id}` |
| `superblocks(store_id, file_pos, snapshot_id, sequence_id, cp_sequence_id, status, version, profile_hash, history_root, directory_root, allocator_root, blockmap_root, counters_pos, counters_size, metadata, role, valid, ...)` | `{store_id}`, `{store_id, file_pos}` |
| `branches(store_id, name, head_snapshot_id)` | `{store_id}`, `{store_id, name}` |
| `snapshots(store_id, snapshot_id, parent_id, branch, sequence_id, superblock_pos, transient, system, timestamp, ttl, flags, is_head, child_idx, cp_sequence_id)` | `{store_id}`, `{store_id, snapshot_id}`, `{store_id, parent_id}` |
| `containers(store_id, snapshot_id, ctr_id, system_kind, type_name, datatype, type_hash, root_block_id, height, size, branch_nodes, leaf_nodes, bytes, error)` | `{store_id}`, `{store_id, snapshot_id}`, `{store_id, snapshot_id, ctr_id}` |
| `ctr_properties(store_id, snapshot_id, ctr_id, key, value)` | as containers |
| `ctr_references(store_id, snapshot_id, ctr_id, key, ref_ctr_id)` | as containers |
| `checks(store_id, snapshot_id, ctr_id, block_id, severity, message)` | as containers |
| `edges(store_id, parent_kind, parent_id, child_kind, child_id, ord)` | `{store_id}`, `{store_id, parent_id}`, `{store_id, parent_kind, parent_id}`, `{store_id, child_id}`, `{store_id, child_kind, child_id}` |
| `objects(store_id, kind, id, label)` | `{store_id}`, `{store_id, kind}`, `{store_id, id}`, `{store_id, kind, id}` |

`.schema <name>` and the MCP `schema` tool give every column's type and description.

- Superblocks are SWMR only: the two header slots (`role = 'header'`, at 0 and 4096) and each
  snapshot's own superblock (`role = 'snapshot'`, `file_pos = snapshots.superblock_pos`).
- Containers include the SWMR system containers by their real ids (`system_kind` directory,
  allocator, history, blockmap). `branch_nodes`, `leaf_nodes` and `bytes` walk the container's tree
  when one of them is read; the other columns come from the root node.
- Errors are values: a snapshot that cannot be opened gives one `containers` row with `ctr_id` NULL
  and the `error`; a failing check is a `checks` row. A container assertion (`MEMORIA_ASSERT`)
  that fails on corrupt data is an error too, not the end of the process: the relations read
  inside an `AssertionScope`, so the check of a broken node gives a row like `check failed:
  ASSERT FAILURE: pos < size Values: 9 9 at containers/.../packed_ssrle_seq_so.hpp:1534`.
- `checks` rows are findings; no rows means the checks passed. Binding `ctr_id` checks one
  container, `snapshot_id` one snapshot (rows with `ctr_id` NULL are the snapshot as a whole), only
  `store_id` the whole store (rows with `snapshot_id` NULL are the store as a whole: block counters,
  allocation map).
- `edges` and `objects`: object ids are the store name (kind `store`), the snapshot id (`snapshot`)
  and `<snapshot_id>/<ctr_id>` (`container`). The levels: store to its root snapshots,
  snapshot to child snapshot, snapshot to container; the node levels below (see Node relations).
- Ids are text in Memoria's canonical form (`{1|...}` for UID256, `COW<{1|...}>` for a Cow block id).

Useful queries:

```sql
-- The history as a tree, each step a point lookup on parent_id
WITH RECURSIVE t(id, depth) AS (
    SELECT snapshot_id, 0 FROM snapshots WHERE store_id = 's' AND parent_id IS NULL
  UNION ALL
    SELECT c.snapshot_id, t.depth + 1 FROM snapshots c JOIN t ON c.store_id = 's' AND c.parent_id = t.id)
SELECT t.depth, s.snapshot_id, s.branch, s.sequence_id, s.is_head
FROM t JOIN snapshots s ON s.store_id = 's' AND s.snapshot_id = t.id ORDER BY s.sequence_id;

-- The containers at the head of each branch
SELECT b.name, c.ctr_id, c.datatype, c.size, c.height
FROM branches b JOIN containers c ON c.store_id = b.store_id AND c.snapshot_id = b.head_snapshot_id
WHERE b.store_id = 's' AND c.system_kind IS NULL ORDER BY b.name, c.ctr_id;

-- How a container grew along a branch: its size in each snapshot from the head to the root
WITH RECURSIVE p(id) AS (
    SELECT head_snapshot_id FROM branches WHERE store_id = 's' AND name = 'main'
  UNION ALL
    SELECT s.parent_id FROM snapshots s JOIN p ON s.store_id = 's' AND s.snapshot_id = p.id WHERE s.parent_id IS NOT NULL)
SELECT s.sequence_id, c.size, c.leaf_nodes FROM p
JOIN snapshots s ON s.store_id = 's' AND s.snapshot_id = p.id
JOIN containers c ON c.store_id = 's' AND c.snapshot_id = p.id AND c.ctr_id = '{1|...}'
ORDER BY s.sequence_id;

-- Everything below the store, any depth, through the generic edges
WITH RECURSIVE w(kind, id, depth) AS (
    SELECT 'store', 's', 0
  UNION ALL
    SELECT e.child_kind, e.child_id, w.depth + 1
    FROM w JOIN edges e ON e.store_id = 's' AND e.parent_kind = w.kind AND e.parent_id = w.id)
SELECT w.depth, w.kind, o.label FROM w JOIN objects o ON o.store_id = 's' AND o.kind = w.kind AND o.id = w.id;

-- Two stores: the same containers at the heads of main, side by side
SELECT a.ctr_id, a.size, b.size FROM branches ba
JOIN containers a ON a.store_id = 'x' AND a.snapshot_id = ba.head_snapshot_id
JOIN branches bb ON bb.store_id = 'y' AND bb.name = 'main'
JOIN containers b ON b.store_id = 'y' AND b.snapshot_id = bb.head_snapshot_id AND b.ctr_id = a.ctr_id
WHERE ba.store_id = 'x' AND ba.name = 'main' AND a.system_kind IS NULL;

-- Which header slot is current, and is it clean
SELECT file_pos, snapshot_id, cp_sequence_id, status FROM superblocks
WHERE store_id = 's' AND role = 'header' ORDER BY cp_sequence_id DESC;

-- Check one snapshot
SELECT ctr_id, message FROM checks WHERE store_id = 's' AND snapshot_id = '{1|...}';
```

## Node relations

| Relation | Access patterns |
|---|---|
| `nodes(store_id, snapshot_id, ctr_id, block_id, parent_block_id, child_idx, level, is_leaf, is_root, block_size, next_leaf_id, refcount, shared, error, block_uid)` | `{store_id, snapshot_id, block_id}`, `{store_id, snapshot_id, parent_block_id}`, `{store_id, snapshot_id, ctr_id}`, `{store_id, block_id}`, `{store_id, snapshot_id, block_uid}`, `{store_id, block_uid}`, `{store_id, snapshot_id}`, `{store_id}`, `{}` |
| `packed_structs(store_id, snapshot_id, ctr_id, block_id, slot, struct_type, offset, size, elements, error, block_uid)` | `{store_id, snapshot_id, block_id}`, `{store_id, snapshot_id, block_uid}`, `{store_id, block_uid}`, `{store_id, snapshot_id, ctr_id}`, `{store_id, snapshot_id}`, `{store_id}`, `{}` |
| `block_fields(store_id, snapshot_id, ctr_id, block_id, seq, parent_seq, path, depth, kind, name, type, idx, value, text, slot, error, block_uid)` | `{store_id, snapshot_id, block_id}`, `{store_id, snapshot_id, block_uid}`, `{store_id, block_uid}`, `{store_id, snapshot_id, ctr_id}` only |
| `node_dump(store_id, snapshot_id, ctr_id, block_id, text, error, block_uid)` | `{store_id, snapshot_id, block_id}`, `{store_id, block_id}`, `{store_id, snapshot_id, block_uid}`, `{store_id, block_uid}`, `{store_id, snapshot_id, ctr_id}` |

They work the same on every store kind; a memory store dump (the files tests leave behind on a
failure) gives the same node-level detail as an SWMR store.

What a block id and a block UID (`block_uid`, the UID in the block's header) name:

| Store kind | `block_id` | `block_uid` |
|---|---|---|
| memory | the block's address in memory (`COW<{2\|...\|0\|address}>`), assigned when the file is loaded: valid within one datascope session only | a new UID for every version of a block (copy-on-write gives the copy a new one), kept in the file: the same in every load. Quote this one across processes. |
| swmr-cow | a new id for every version, the same in every open | copied to the new version on copy-on-write: one UID names all versions of a block across snapshots, so it is unique only within a snapshot |
| swmr-cowlite, oltp | the block's position, the same in every open | as swmr-cow |
| lmdb | the block id | equal to the block id |

Lookups by `block_uid` go through a per-snapshot UID index, built on the first such lookup by
reading every node of the snapshot once. On the memory store, the node-level ids of `edges`
and `objects` use the UID in place of the block id, and `node_dump` and `block_fields` show a
node as the store's file has it: block ids in the node (its ID, children, next leaf) are written
as the file writes them (the UIDs), and the header field `REFERENCES` is left out, because it
counts the handles open on the block in this process besides its references (reading the node
opens one). So a memory store node's dump and fields are the same in every read and every load;
`blocks.refcount` has the count, `CtrBlock::describe()` the raw dump.

- `nodes`: the B-tree of every container in preorder, children in `child_idx` order. A root has
  `parent_block_id` and `child_idx` NULL; binding `parent_block_id IS NULL` gives the roots of a
  snapshot. `block_id` and `parent_block_id` lookups go through the snapshot's node index (block
  id to container, parent and child index), built on the first such lookup from the branch nodes
  (leaves are named by their parents, not read) and kept while the snapshot is open. With
  `snapshot_id` free, `block_id` gives one row for each snapshot that has the block.
- `nodes.shared`: 1 when the parent snapshot has the same block (copy-on-write sharing), 0 when
  the block is new or the snapshot is a root; it reads the parent snapshot's node index once.
  On SWMR stores the blocks with `shared = 0` are those `traverse()` reports first.
- `nodes.refcount`: SWMR block counters (NULL when the store was not closed cleanly); NULL on the
  memory store and LMDB. The memory store's own count, the `REFERENCES` field of a block header
  (`blocks.refcount`), counts open handles too, so it changes while the block is read.
- `packed_structs`: the non-empty slots of the node's allocator. Slots 0 to 4 are the root
  metadata (only a root has them), the streams follow. `offset` is from the start of the block,
  `size` what the allocator gives the slot, `elements` the structure's `size()`.
- `block_fields`: the node's `IBlockDataEventHandler` stream, the same one the text dump
  renders, one row per event in stream order. `kind` block, group, line, struct and slot rows
  open a level (`parent_seq` of the rows inside it, `depth` + 1); value and array rows are
  leaves. A slot row (`idx` = the slot) brackets the events of one packed structure, and every
  row inside has that `slot`. A value event of n elements gives n rows (`idx` 0 to n-1); byte
  arrays, symbol sequences and `as_uint8_array` are one `array` row with the elements as text
  (bytes as hex), so big bitmaps stay one row. `value` is the integer when it fits i64 (a
  group's element count), `text` the value as the dump prints it. `path` names the row from the
  top, e.g. `slot[5]/struct/DATA_TYPE_BUFFER/DATA/VALUES[17]`. A stream that throws ends with
  an `error` row.
- `node_dump`: `TextBlockDumper` over the same stream; `datascope dump` and the MCP `dump_block`
  print it.
- `edges` and `objects` levels: `node` (`<snapshot_id>/<block_id>`), `packed_struct`
  (`<snapshot_id>/<block_id>/<slot>`), `field` (`<snapshot_id>/<block_id>/<seq>`, seq as in
  `block_fields`), with the `block_uid` in place of the `block_id` on the memory store. Edges: container to its root node, node to child node, node to packed_struct,
  node to field (the node header, outside any slot), packed_struct to field (the top level of
  its slot; the slot row itself is the packed_struct), field to field (`parent_seq`).

The invariants the tests check (`tests/unit/node_relations_test.cpp`): `nodes` equals a direct
walk over `CtrBlock::children()` per container (parents, child indices, levels, leaf flags,
sizes) and the containers' heights and node counts; the blocks `traverse()` reports in a
snapshot are its nodes, and those it reports first are the nodes with `shared = 0`; a
`WITH RECURSIVE` over `parent_block_id` gives the direct walk and runs on the parent pattern;
`block_fields` gives the event sequence an independent handler records, its names and values
appear in `node_dump` in stream order, and `node_dump` is `CtrBlock::describe()`; packed
structures lie inside their blocks without overlap, and their slots are the slot rows of
`block_fields`; every access pattern returns the rows a filtered scan returns; reading leaves
the store files byte-identical.

```sql
-- The path from a block to its container's root, each step a point lookup
WITH RECURSIVE p(id, n) AS (
    SELECT 'COW<{1|...}>', 0
  UNION ALL
    SELECT x.parent_block_id, p.n + 1 FROM nodes x
    JOIN p ON x.store_id = 's' AND x.snapshot_id = '{1|...}' AND x.block_id = p.id
    WHERE x.parent_block_id IS NOT NULL)
SELECT p.n, n.block_id, n.level, n.child_idx FROM p
JOIN nodes n ON n.store_id = 's' AND n.snapshot_id = '{1|...}' AND n.block_id = p.id ORDER BY p.n;

-- All leaves of a container with the fill of their streams
SELECT n.block_id, n.block_size, ps.slot, ps.elements, ps.size FROM nodes n
JOIN packed_structs ps ON ps.store_id = n.store_id AND ps.snapshot_id = n.snapshot_id AND ps.block_id = n.block_id
WHERE n.store_id = 's' AND n.snapshot_id = '{1|...}' AND n.ctr_id = '{1|...}' AND n.is_leaf = 1 AND ps.slot >= 5;

-- A container's tree from the root by WITH RECURSIVE (pattern {store_id, snapshot_id, parent_block_id})
WITH RECURSIVE t(id, depth) AS (
    SELECT root_block_id, 0 FROM containers WHERE store_id = 's' AND snapshot_id = '{1|...}' AND ctr_id = '{1|...}'
  UNION ALL
    SELECT n.block_id, t.depth + 1 FROM nodes n JOIN t ON n.store_id = 's' AND n.snapshot_id = '{1|...}' AND n.parent_block_id = t.id)
SELECT depth, count(*) FROM t GROUP BY depth;

-- Nodes two snapshots share (here a snapshot and its parent; any two work)
SELECT x.ctr_id, count(*) AS shared_nodes FROM nodes x
JOIN nodes y ON y.store_id = 's' AND y.snapshot_id = '{1|parent...}' AND y.block_id = x.block_id
WHERE x.store_id = 's' AND x.snapshot_id = '{1|child...}' GROUP BY x.ctr_id;

-- How much of each snapshot is new
SELECT snapshot_id, count(*) FILTER (WHERE shared = 0) AS new_nodes, sum(shared) AS shared_nodes FROM nodes
WHERE store_id = 's' GROUP BY snapshot_id;

-- The fields of one packed struct (slot 5 of a node), as a tree
SELECT seq, parent_seq, depth, path, type, idx, coalesce(value::text, text) FROM block_fields
WHERE store_id = 's' AND snapshot_id = '{1|...}' AND block_id = 'COW<{1|...}>' AND slot = 5 ORDER BY seq;

-- One subtree of a node's fields, from a group row down
WITH RECURSIVE f(seq) AS (SELECT 12 UNION ALL
    SELECT b.seq FROM block_fields b JOIN f ON b.parent_seq = f.seq
    WHERE b.store_id = 's' AND b.snapshot_id = '{1|...}' AND b.block_id = 'COW<{1|...}>')
SELECT b.path, b.text FROM f JOIN block_fields b ON b.seq = f.seq
WHERE b.store_id = 's' AND b.snapshot_id = '{1|...}' AND b.block_id = 'COW<{1|...}>';
```

## Block relations

| Relation | Access patterns |
|---|---|
| `blocks(store_id, snapshot_id, block_id, file_pos, alloc_level, size, ctr_id, system_kind, ctr_type_hash, block_type_hash, header_snapshot_id, refcount, error, block_uid)` | `{store_id, snapshot_id, block_id}`, `{store_id, snapshot_id, block_uid}`, `{store_id, block_uid}`, `{store_id, snapshot_id, ctr_id}`, `{store_id, snapshot_id}`, `{store_id}`, `{}` |
| `block_map(store_id, snapshot_id, block_id, file_pos, alloc_level, error)` | `{store_id, snapshot_id}`, `{store_id}`, `{}` |
| `allocation_map(store_id, snapshot_id, level, position, size, status, file_pos, bytes, error)` | `{store_id, snapshot_id, level}`, `{store_id, snapshot_id}`, `{store_id}`, `{}` |
| `allocation_pool(store_id, snapshot_id, position, size, level, file_pos, bytes, error)` | `{store_id, snapshot_id}`, `{store_id}`, `{}` |
| `block_counters(store_id, block_id, refcount)` | `{store_id, block_id}`, `{store_id}`, `{}` |
| `raw_bytes(store_id, file_pos, length, offset, hex, bytes, ascii, error)` | `{store_id, file_pos, length}`, `{file_pos, length}` only |

- `blocks`: every block reachable in a snapshot, each once, system containers included,
  with the owning container (`ctr_id`, `system_kind`), the header fields and where the store
  keeps the block. SWMR (Cow, CowLite) and memory stores; LMDB has no rows. For the memory
  store `file_pos` and `alloc_level` are NULL, `refcount` is the block's own reference count,
  and the root map's blocks have `ctr_id` NULL and `system_kind` directory. For SWMR
  `refcount` is the store's block counter (NULL when the store has none). A point lookup on
  `block_id` walks the snapshot once and keeps an index while the snapshot stays in the
  snapshot cache.
- `block_map`: Cow only. The block map's own blocks are not in it (their ids hold their
  positions). The writer carries one block map forward across branches, so a snapshot's map
  also holds blocks of snapshots committed before it on other branches; every entry is a
  block of some snapshot, at the position `blocks` gives. CowLite has no block map: a block
  id is its position, and `blocks.file_pos` has it.
- `allocation_map`: runs of one status at each level 0..8, positions and sizes in basic
  blocks (4 KiB). At level 0 the runs partition the file. At level L a unit is 2^L blocks
  and is `allocated` when any of its blocks is.
- `allocation_pool`: the extents in the snapshot's superblock that the writer took from the
  allocation map and had not used yet. They are `allocated` in the map and hold no block of
  the snapshot. The writer keeps most unused space here, so a store can have no free run
  in its map at all.
- `block_counters`: the counters read from the on-disk counter area. A store that was not
  closed cleanly has none (`stores.has_block_counters = 0`), and then the relation has no
  rows. Other kinds have none.
- `raw_bytes`: 16 bytes a row. `file_pos` and `length` must be bound (at most 16 MiB); a
  query that leaves them free has no plan and fails. SWMR stores are read through their
  read-only mapping, other kinds from the file. A range past the end of the file gives the
  bytes up to the end and a row with the `error`.

The invariants the tests check (`tests/unit/block_relations_test.cpp`): the blocks of a
snapshot are the blocks `traverse()` reaches from its containers' roots, and a container's
blocks are its nodes (`branch_nodes + leaf_nodes`, `bytes`); file positions are aligned and
inside the file; a block was written by its snapshot or an ancestor; `block_counters` equals
the counters `traverse()` passes; every block lies in an allocated run of its snapshot's
map; the last snapshot's map has allocated exactly the blocks of all snapshots, every
snapshot's superblock, the two header blocks, the counter area and its pool (the store's
own allocation check); raw bytes at a block's `file_pos` give its header (size at 0, the
container and block type hashes at 8 and 16).

```sql
-- Fragmentation of the last snapshot: free runs by size, then the pool
SELECT status, size, count(*) AS runs FROM allocation_map
WHERE store_id = 's' AND level = 0
  AND snapshot_id = (SELECT snapshot_id FROM snapshots WHERE store_id = 's' ORDER BY sequence_id DESC LIMIT 1)
GROUP BY status, size ORDER BY status, size DESC;
SELECT level, size, position FROM allocation_pool
WHERE store_id = 's' AND snapshot_id = (SELECT snapshot_id FROM snapshots WHERE store_id = 's' ORDER BY sequence_id DESC LIMIT 1)
ORDER BY size DESC;

-- Which container owns most blocks at the head of main
SELECT coalesce(b.system_kind, c.datatype) AS what, b.ctr_id, count(*) AS blocks, sum(b.size) AS bytes
FROM branches h JOIN blocks b ON b.store_id = h.store_id AND b.snapshot_id = h.head_snapshot_id
LEFT JOIN containers c ON c.store_id = b.store_id AND c.snapshot_id = b.snapshot_id AND c.ctr_id = b.ctr_id
WHERE h.store_id = 's' AND h.name = 'main' GROUP BY b.ctr_id, b.system_kind, c.datatype ORDER BY blocks DESC;

-- Blocks of each snapshot not shared with its parent
SELECT s.sequence_id, s.branch, count(*) AS new_blocks
FROM snapshots s JOIN blocks b ON b.store_id = s.store_id AND b.snapshot_id = s.snapshot_id
WHERE s.store_id = 's' AND s.parent_id IS NOT NULL
  AND NOT EXISTS (SELECT 1 FROM blocks p WHERE p.store_id = 's' AND p.snapshot_id = s.parent_id AND p.block_id = b.block_id)
GROUP BY s.snapshot_id, s.sequence_id, s.branch ORDER BY s.sequence_id;

-- Hex of the first header superblock
SELECT "offset", hex, ascii FROM raw_bytes WHERE store_id = 's' AND file_pos = 0 AND length = 256;

-- The first 16 bytes of every directory block at the head of main (a join binds file_pos)
SELECT b.block_id, r.hex FROM blocks b
JOIN raw_bytes r ON r.store_id = b.store_id AND r.file_pos = b.file_pos AND r.length = 16
WHERE b.store_id = 's' AND b.system_kind = 'directory'
  AND b.snapshot_id = (SELECT head_snapshot_id FROM branches WHERE store_id = 's' AND name = 'main');
```

## SQL database relations

A database of Memoria's SQL engine (`msql --db PATH`, `sql::Database::open(path)`) is a memory
store's image; opened as a store, each snapshot that has the engine's catalog is a database, read
with the engine's own catalog and rows (`memoria/sql/inspect.hpp`; docs/sql-tables-design.md, T-i).
A build with the SQL engine and the stores.

| Relation | Access patterns |
|---|---|
| `sql_relations(store_id, snapshot_id, oid, schema, name, kind, table_name, clustered, ctr_ids, sql)` | `{store_id, snapshot_id}`, `{store_id}`, `{}` |
| `sql_columns(store_id, snapshot_id, table_oid, ordinal, name, type, not_null)` | `{store_id, snapshot_id, table_oid}`, `{store_id, snapshot_id}`, `{store_id}`, `{}` |
| `sql_rows(store_id, snapshot_id, table_oid, rid, row)` | `{store_id, snapshot_id, table_oid}`, `{store_id, table_oid}`, `{}` |

`kind` is `table`, `view` or `index`; `ctr_ids` are the relation's containers (a table's rows,
its unique keys' indexes, its large values), the ids `containers` has. `row` is the row as a JSON
object of its columns (numbers and booleans as JSON's, the rest as their SQL texts, NULL as
`null`), large values read whole; `rid` is the row's id (a clustered table's: its key).

```
datascope open db=app.mdb -e "SELECT d.rid, d.row FROM sql_relations r JOIN sql_rows d
  ON d.store_id = r.store_id AND d.snapshot_id = r.snapshot_id AND d.table_oid = r.oid
  WHERE r.name = 'orders' ORDER BY d.rid LIMIT 10"
```

## Synthetic relations (`--demo`)

| Relation | Columns | Access patterns |
|---|---|---|
| `tnodes` | `id, parent_id, depth, child_idx, label, error` | `{id}`, `{parent_id}` (`IS NULL` gives the roots), `{}` |
| `tedges` | `parent_kind, parent_id, child_kind, child_id, ord` | `{child_id}`, `{parent_id}`, `{}` |
| `trange` | `start, count, value` | `{start, count}` only: a query that does not bind both fails |

`tedges` (the generic edges shape, named so beside the store `edges`) ids are identifiers: `forest`
for the forest object, `n<id>` for a node.

```
$ datascope --demo -e "WITH RECURSIVE p(id) AS (SELECT 37 UNION ALL
      SELECT t.parent_id FROM tnodes t JOIN p ON t.id = p.id WHERE t.parent_id IS NOT NULL)
    SELECT n.id, n.depth, n.label FROM p JOIN tnodes n ON n.id = p.id ORDER BY n.depth"
```

## MCP mode

`datascope mcp` speaks JSON-RPC 2.0 over stdio, one message per line (MCP protocol versions
2025-11-25 back to 2024-11-05). Tools:

- `open_store(name, path, lock = false)`: opens a store; returns its name, path, kind and profile.
- `close_store(name)`, `list_stores()`.
- `query(sql, limit = 200)`: returns `{columns, rows, row_count, truncated}` as JSON text; rows
  are arrays in column order; at most 10000 rows.
- `schema(relation?)`: relations, columns with types and docs, access patterns.
- `check(store, snapshot_id?, ctr_id?)`: the `checks` relation with those bound; returns
  `{store, snapshot_id, ctr_id, findings, count, truncated}`.
- `dump_block(store, block_id, snapshot_id?)`: the text dump of one node (`node_dump`), after a
  line naming the block, its UID, its snapshot and container. `block_id` is a block id or a block
  UID; without `snapshot_id`, the first snapshot of the history that has the block.

Errors from SQL or bad arguments are tool results with `isError: true`; protocol errors are
JSON-RPC errors. If the process dies during a request anyway (a segfault on a node whose sizes
point outside it, `std::terminate()` from a `noexcept` path), it first writes a JSON-RPC error
response to that request (code -32603, "datascope is terminating while handling this request:
signal SIGSEGV") and a line to stderr. Claude Code picks the server up from the repository's `.mcp.json`
(`build/dev/tools/datascope/datascope mcp`, relative to the repository root); add `"--demo"` to
its `args` to get the synthetic relations.

## Code

- `introspect/core`: the relation model (`memoria::introspect`: `Value`, `Relation`, `Cursor`,
  `Catalog`, `RowRelation` for relations over C++ ranges) and the synthetic relations.
- `introspect/sqlite`: the SQLite adapter (`register_catalog`, `Database`), datascope's engine in a
  core-only build.
- `tools/datascope/lib/sql`: datascope's SQL (`SqlDatabase`): the relations attached to Memoria's
  SQL engine through the table model (`dsl-engine/tables/introspect_relation.hpp`), or SQLite.
- `introspect/store`: the store registry (`Registry`, `InspectedStore`, kind detection, the
  snapshot cache) and the store relations (`make_store_catalog`, the `Levels` of edges and objects;
  `nodes.cpp` for the node relations, over `CtrBlock` in
  `containers-api/include/memoria/core/container/ctr_referenceable.hpp`;
  `block_relations.cpp` for the block relations, over the stores' inspection hooks in
  `stores-api/include/memoria/api/store/store_inspect_api.hpp`).
- `tools/datascope`: JSON, output formats, the shell, the MCP server and `main`.
- Tests: `tests/unit/introspect_test.cpp`, `tests/unit/datascope_test.cpp`,
  `tests/unit/store_relations_test.cpp`, `tests/unit/block_relations_test.cpp`,
  `tests/unit/node_relations_test.cpp` over the fixture
  stores of `tests/unit/fixtures` (ctest `unit.introspect.*`, `unit.datascope.*`,
  `unit.store_relations.*`, `unit.block_relations.*`, `unit.node_relations.*`) and `tools/datascope/tests`
  (ctest `datascope.*`, the binary on recorded sessions and on a generated store).
