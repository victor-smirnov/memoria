```writ
{
  id: "store-introspection",
  title: "Looking inside a store: snapshots, containers, nodes and their checks",
  status: "works",
  reviewed: "2026-12-07",

  problem: "See what a Memoria store holds and whether it is sound, without writing to it: branches, snapshots, containers with their sizes and heights, node by node, and the findings of every check.",
  forces: ["read-only: the store may be live or damaged", "questions that change from one debugging session to the next", "an agent asks, not only a person"],

  use_when: [
    "a store misbehaves and its structure must be seen: which snapshots, which containers, which nodes",
    "a test or an agent needs to ask a store questions without code written for each",
    "a store from another process (or a broken one) is inspected while it stays untouched"
  ],
  avoid_when: [
    { if: "an application reads its own data",
      instead: "the container API (find, scan, chunks)",
      because: "datascope reads a store's structure for inspection; it is not the application's query layer" },
    { if: "the store is not a Memoria store",
      instead: "that store's own tools (sqlite3_analyzer, mdb_stat, ldb)",
      because: "datascope's relations are Memoria's structures" }
  ],

  anchors: {
    "tools.datascope.command_line": "63d1a6b13b583355",
    "tools.datascope.store_relations": "f97170777f852571"
  },
  stamped_at: "965f4cb9a",
  docs: ["docs/datascope-design.md", "tools/datascope/README.md"],
  examples: ["kb/examples/store-introspection/query_store.cpp"],
  related: ["versioned-kv", "embedded-ordered-store"]
}
```

# Looking inside a store

`datascope` (built as `build/<preset>/tools/datascope/datascope`) opens memory, SWMR, OLTP and LMDB
store files for inspection and answers SQL over relations of their structure: `stores`,
`branches`, `snapshots`, `containers`, `checks`, `edges`, `objects`, and the node relations
below them (tools/datascope/README.md). It never writes to a store; an SWMR store being
written can be inspected without a lock.

## How

The example `kb/examples/store-introspection/query_store.cpp` runs as a test. It writes a
memory store with two versions of a map, then asks:

```
datascope -f jsonl open s=words.mms \
  -e "SELECT kind FROM stores" \
  -e "SELECT c.size, c.height > 1 AS multilevel FROM snapshots s JOIN containers c
        ON c.store_id = s.store_id AND c.snapshot_id = s.snapshot_id
        WHERE s.is_head = 1 AND s.branch = 'master' AND c.system_kind IS NULL" \
  -e "SELECT count(*) AS findings FROM checks WHERE store_id = 's'"
```

and gets `{"kind":"memory"}`, `{"size":20000,"multilevel":1}`, `{"findings":0}`: no row of
`checks` means every node of every snapshot passed.

- Without `-e`, datascope is an SQL shell (`.tables`, `.schema <relation>` describe the
  columns).
- `datascope mcp` serves the same queries as an MCP server on stdio (`--http` on Streamable
  HTTP), so an agent queries a store directly. Rows come back as JSON with a default limit.
- `WITH RECURSIVE` over `edges` walks the hierarchy: store, snapshots, containers, nodes.
- `datascope dump <path> <block>` prints one node.
