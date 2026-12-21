# Datascope: store introspection as queries

Status: design, 2026-11-26.

Datascope opens a Memoria store without changing it and lets one query its whole structure: the
store file, superblocks, history and branches, snapshots, containers, B-tree nodes, the fields of
every packed structure inside a node, raw blocks, the allocation map and the block map. A query
can stop at any level, join across levels, and walk hierarchies recursively. The command-line
tool runs SQL; the same tool runs as an MCP server over stdio or HTTP, so an AI agent can inspect a
store.

Memoria's reflection has always been useful as a concept: it made bugs traceable by hand. Its API
was never good. The graph API in `core/graph` has no implementations, the old Qt datascope (now removed)
walked the stores through ad hoc calls, and the one part that works well, the dump of a node's data to text,
is reachable only through an `std::ostream`. This design replaces all of that with an
introspection API that is a set of queryable relations. SQLite is the first query engine over it;
Memoria's future Datalog is the second; a web interface, planned for later, will be a client of
either.


## Layers

1. **Inspection open.** Each store kind gets an open mode that reads the store as it is on disk and
   cannot write to it.
2. **Introspection relations** (`memoria::introspect`). An engine-neutral catalog of relations over
   the opened stores, each with a schema and access patterns, read through lazy cursors.
3. **Engine adapters.** SQLite virtual tables now; Datalog extensional predicates later. An adapter
   knows nothing about stores, only about relations.
4. **Front ends.** The `datascope` CLI and its MCP mode, on the SQLite adapter.


## 1. Inspection open

What exists does not work for inspection:

- `SWMRParams::open_read_only()` still opens the file `O_RDWR`, takes an exclusive `flock`, and maps
  the region read-write. A store in use by a writer cannot be inspected, and a file without write
  permission cannot be opened at all.
- If both superblocks have a null snapshot id, open calls `init_store()`, which writes.
- `close()` makes a consistency point and writes the superblock when history is not clean. Any
  non-read-only open of an unclean store changes it.
- In read-only mode the block counters are not loaded, so reference counts read as 0.

The new mode is `SWMRParams::inspect()`:

- open `O_RDONLY`; take `flock(LOCK_SH)` only if asked (default: no lock, so a live writer is not
  disturbed);
- map the file `MAP_PRIVATE` read-only, so no code path can write to it;
- never initialize, recover or flush; a store that would need recovery is reported as such, and
  its superblocks and history are still readable;
- read the block counters from the on-disk counter blocks when the store is clean, and mark them
  unavailable otherwise.

LMDB inspection uses `MDB_RDONLY | MDB_NOLOCK`. The memory store is loaded from its file into
memory, which does not touch the file.

Test: for every store kind, hash the file, read every relation fully, hash it again.


## 2. Introspection relations

### The model

The API is a catalog of relations. A relation has:

- a name and a one-line description;
- columns, each with a name, a type and a description; the types are a small closed set: null,
  integer (i64), real, text, bytes, and identifier (UID256, block id), which engines see as text in
  Memoria's canonical form;
- access patterns: the sets of columns a caller may bind on input, each with a cost estimate and a
  row estimate. `nodes` can be read with `block_id` bound (one row), with `parent_block_id` bound
  (one node's children), with `ctr_id` bound (one container), or with nothing bound (a full scan);
- `open(bindings) -> Cursor`. The cursor is lazy and forward-only: `next()`, then typed column
  reads. It walks only what the bindings select.

This is what both target engines need. SQLite's `xBestIndex` picks an access pattern from the
query's equality constraints; a Datalog engine picks one from a predicate's binding pattern (the
bound and free arguments of a goal). The relation implementation does not know which engine asked.

```
struct ColumnInfo   { std::string_view name; ValueType type; std::string_view doc; };
struct AccessPattern{ ColumnSet bound; double cost; std::uint64_t rows; };

class Relation {
public:
    virtual std::string_view name() const = 0;
    virtual std::span<const ColumnInfo> columns() const = 0;
    virtual std::span<const AccessPattern> access_patterns() const = 0;
    virtual std::unique_ptr<Cursor> open(const Bindings& b) const = 0;
};

class Cursor {
public:
    virtual bool next() = 0;                 // false at the end
    virtual Value column(std::size_t i) const = 0;
};

class Catalog;                               // the relations over a set of opened stores
```

Errors inside a cursor (a corrupt block, an unreadable page) are values, not exceptions that
abort the query: the row carries them in an `error` column where the relation has one, and the
`checks` relation collects them. A query over a damaged store returns what is readable.

Container code checks its invariants with `MEMORIA_ASSERT`, which prints the failure and calls
`std::terminate()`: tests and production stop at the first broken invariant, and the tests-rr
terminate handler saves the test's state. On a corrupt store that would end datascope and the
MCP session with it. The assertion mode is therefore per thread (`core/tools/assert.hpp`): inside
an `AssertionScope` a failed `MEMORIA_ASSERT`, and `memoria::terminate()`, throw
`AssertionFailure` (file, line, function, expression, message, stack trace) instead.
`Relation::open()` and every step of the cursor it returns run inside a scope, and so do
`Registry::open()` and each MCP request, so the relations catch the failure like any other error:
`checks` gives a row "check failed: ASSERT FAILURE: pos < size Values: 9 9 at
containers/.../packed_ssrle_seq_so.hpp:1534", the other containers and snapshots read on. The
failure path is out of line and tests the mode only after the assertion failed, so the passing
path is the comparison alone.

What still ends the process: an `AssertionFailure` that leaves a `noexcept` function (the
asserting `noexcept` functions in container code are write paths: `PackedSizedStruct`
`insert_space`, `split_to`, `commit_insert`, `commit_update`, `PackedMultisequence::remove`;
`memoria::terminate()` is also called from the `noexcept` `PackedAllocatable::allocator()` and
`unref_block()`), and memory errors such as a segfault on a node whose sizes point outside it. For
those, `datascope mcp` installs a terminate handler and fatal signal handlers that write a JSON-RPC
error response to the request in flight and a line to stderr before the process dies.

### Hierarchy

Everything in a store is a tree of objects: store, snapshot (itself a tree, the history), container,
node (a B-tree), packed structure, field. Hierarchical queries need two things, and the catalog
has both:

- every relation for a level carries its parent's key, so `WITH RECURSIVE` over `nodes` follows
  `parent_block_id`, and over `snapshots` follows `parent_id`; with that column bound, each
  recursive step is a point lookup, not a scan;
- one generic relation, `edges(store_id, parent_kind, parent_id, child_kind, child_id, ord)`, links
  every object to its children across levels, with both `parent_id` and `child_id` bindable. A
  recursive query or a Datalog rule over `edges` walks from any object down (or up) to any depth
  without knowing the level structure. `objects(store_id, kind, id, label)` names every object.

SQL with `WITH RECURSIVE` is the reference query language for this design: the relations are shaped
so that the useful questions (the path from a block to its root, a subtree of the history, all
nodes shared between two snapshots) are short recursive queries. Datalog gets the same relations as
extensional predicates and expresses the same questions as rules.

### Relations

```
stores          (store_id, path, kind, profile, file_size, block_size, clean, needs_recovery,
                 has_block_counters, shared_lock)
superblocks     (store_id, file_pos, snapshot_id, sequence_id, cp_sequence_id, status, version,
                 profile_hash, history_root, directory_root, allocator_root, blockmap_root,
                 counters_pos, counters_size, metadata)
branches        (store_id, name, head_snapshot_id)
snapshots       (store_id, snapshot_id, parent_id, branch, sequence_id, superblock_pos,
                 transient, system, timestamp, ttl, flags, is_head)
containers      (store_id, snapshot_id, ctr_id, system_kind, type_name, datatype, type_hash,
                 root_block_id, height, size, branch_nodes, leaf_nodes, bytes, error)
ctr_properties  (store_id, snapshot_id, ctr_id, key, value)
ctr_references  (store_id, snapshot_id, ctr_id, key, ref_ctr_id)
nodes           (store_id, snapshot_id, ctr_id, block_id, parent_block_id, child_idx, level,
                 is_leaf, is_root, block_size, next_leaf_id, refcount, shared, error, block_uid)
packed_structs  (store_id, snapshot_id, ctr_id, block_id, slot, struct_type, offset, size,
                 elements, error, block_uid)
block_fields    (store_id, snapshot_id, ctr_id, block_id, seq, parent_seq, path, depth, kind,
                 name, type, idx, value, text, slot, error, block_uid)
                                       -- block_id, block_uid or ctr_id must be bound
node_dump       (store_id, snapshot_id, ctr_id, block_id, text, error, block_uid)
blocks          (store_id, snapshot_id, block_id, file_pos, alloc_level, size, ctr_id,
                 system_kind, ctr_type_hash, block_type_hash, header_snapshot_id, refcount,
                 error, block_uid)                             -- SWMR and memory stores
block_map       (store_id, snapshot_id, block_id, file_pos, alloc_level, error)  -- Cow
allocation_map  (store_id, snapshot_id, level, position, size, status, file_pos, bytes, error)
allocation_pool (store_id, snapshot_id, position, size, level, file_pos, bytes, error)
block_counters  (store_id, block_id, refcount)
raw_bytes       (store_id, file_pos, length, offset, hex, bytes, ascii, error)
                                                               -- file_pos and length must be bound
checks          (store_id, snapshot_id, ctr_id, block_id, severity, message)
edges           (store_id, parent_kind, parent_id, child_kind, child_id, ord)
objects         (store_id, kind, id, label)
```

`block_fields` is itself a tree (`parent_seq`): groups, lines and structs nest, so a recursive query
can pull one subtree of a node's dump.

Several stores can be open at once (`store_id` names them), so a query can compare two stores or
two snapshots of one.

### Hooks in the store and container code

The relations are built on these, each small:

- `CtrBlock::generate_data_events(IBlockDataEventHandler&)`: the dispatch `ctr_dump_node()` does
  today, to any handler. The text dump (`TextBlockDumper`, kept) is one handler; the `block_fields`
  cursor is another. `IBlockDataEventHandler` stays: it is already a structured event stream.
- `CtrBlock`: `level()`, `is_root()`, `size_bytes()`, `next_leaf_id()`, child index.
- `PackedAllocator`: walk its elements (slot, offset, size, type).
- `CtrReferenceable::stats()`: size, root id, height, branch and leaf node counts, bytes.
- Store inspector: both superblocks, history descriptors, the counter area, reading a byte range
  at a file position, `BASIC_BLOCK_SIZE`, and lookup of the four system containers by their real
  ids (the old Qt datascope hard-coded stale ones).
- Block inspection (`store_inspect_api.hpp`): lazy cursors over a snapshot's blocks (SWMR and
  memory snapshots), the block map (Cow), the allocation map's runs and the allocation pool;
  on the SWMR store, the block counters and a bounds-checked byte range.

The graph API in `core/graph` is removed.


## 3. Engine adapters

**SQLite.** One eponymous virtual table per relation, so the tables exist without `CREATE VIRTUAL
TABLE`. `xBestIndex` matches the query's usable equality constraints against the relation's access
patterns and reports the cheapest; `xFilter` passes the bound values to `open()`. Columns map to
SQLite types (identifier to text). A relation is not tied to SQLite: the adapter is generic over
`Relation`.

**Memoria's SQL engine** (docs/sql-engine-design.md 6.5, R3–R4), datascope's engine since
2026-12-05: each relation is an external relation of the engine through the table model
(`tables::introspect_relation`); the binder chooses the pattern from the equalities of the
relation's columns to constants and parameters, or to the columns of what is joined before it
(a bind join, opening the relation per row, as SQLite's nested loop over a virtual table did).
SQLite stays the engine of a core-only build.

**Datalog (later).** Each relation becomes an extensional predicate; a goal's bound arguments
select the access pattern, and the cursor's rows are its facts. The access patterns and cost
estimates are what a Datalog planner needs for join ordering, so nothing in layer 2 changes.

**Native C++.** Code that wants one relation, a test for instance, opens it directly with bindings.


## 4. Front ends

```
datascope open <name>=<path> ...  -e "<sql>"     run one query, print a table
datascope open <name>=<path> ...                 interactive SQL shell
datascope dump <path> <block_id>                 the text dump of one node
datascope mcp                                    MCP server on stdio
datascope mcp --http [--listen addr:port] ...    MCP server on Streamable HTTP (see "MCP over HTTP")
```

Output: aligned table (default), JSON lines, CSV.

The MCP mode is JSON-RPC 2.0 with `initialize`, `tools/list` and `tools/call`. Tools:

- `open_store(name, path)`, `close_store(name)`, `list_stores()`;
- `query(sql, limit)`: rows as JSON, with a default row limit so a full scan cannot flood the agent;
- `schema()`: relations, columns, access patterns and descriptions, straight from the catalog;
- `dump_block(store, block_id)`: the text dump;
- `check(store, snapshot_id?, ctr_id?)`.

When Datalog exists, a `datalog(program)` tool goes beside `query`.

JSON: requests are parsed with Writ's `text_parse` (a JSON superset), responses are written by a
small JSON writer. No new library.

The project gets an `.mcp.json` entry so Claude Code can start `datascope mcp` from the build tree.


## MCP over HTTP

Status: built, 2026-11-27.

`datascope mcp --http` serves the same tools over the MCP Streamable HTTP transport, on Memoria's
own HTTP server (`runtimes/http`). The stdio mode stays, and both transports call one protocol
layer (`mcp.hpp`: `parse_mcp_body()`, `McpServer::dispatch()`), which knows no transport. The
HTTP transport is `mcp_http.hpp` (`McpHttpServer`, `run_mcp_http()`), in the library
`DatascopeHttp`, built when `runtimes/http` is.

### Protocol revisions

The current MCP revision is 2026-07-28. It made the protocol stateless: there is no `initialize`,
no session and no GET stream; every request carries its protocol version and the client's
capabilities in `params._meta`. Clients of the revisions before it (2025-11-25 back to 2024-11-05)
still need `initialize` and, on HTTP, `Mcp-Session-Id`. Datascope is dual-era, as the
specification's "Backward Compatibility with Initialization-Based Versions" allows, on both
transports:

- A request whose `_meta` has `io.modelcontextprotocol/protocolVersion` with a version that is not
  a legacy one is modern (2026-07-28). On HTTP, an `MCP-Protocol-Version` header naming 2026-07-28
  also makes a request modern. Modern methods: `server/discover`, `tools/list`, `tools/call`.
  Results have `resultType: "complete"` and the server's identity in
  `_meta["io.modelcontextprotocol/serverInfo"]`; `server/discover` and `tools/list` have `ttlMs`
  (one hour: the tool set is fixed for the life of the process) and `cacheScope: "private"`. A
  version the server does not speak is error -32022 with `data: {supported, requested}`; missing
  `clientCapabilities` is -32602; `initialize` and `ping` are not modern methods (-32601).
- Every other message is legacy. `initialize` negotiates the version (2025-11-25, 2025-06-18,
  2025-03-26 or 2024-11-05; an unknown one gets 2025-11-25), as before. JSON-RPC batches are
  answered only in a conversation that negotiated 2025-03-26, the one revision that has them;
  elsewhere a batch is -32600.

Modern requests have no session, so their state is named in the requests: every modern request,
from any client, works on one shared datascope Session, and the stores in it are named by the
`name` and `store` arguments of the tools (the "Stateful Tools" pattern of the tools page, with
the store name as the handle). A legacy HTTP session has a datascope Session of its own, with its
own stores, closed when the session ends.

### Endpoint

One path, `/mcp` by default (`--path`).

| Request | Answer |
|---|---|
| POST, a request | 200 `application/json` with the response. Datascope never streams: it sends nothing but the answer to a request, so no response is `text/event-stream`. |
| POST, a notification or a client's response | 202 with no body |
| POST, a batch | 200 with the array of responses, 202 when there are none (2025-03-26 sessions only; otherwise 400) |
| GET | 405 with `Allow: POST, DELETE`: there is no SSE stream for server-initiated messages |
| DELETE with `Mcp-Session-Id` | 204; the session ends (400 without the header, 404 for an unknown one) |

Statuses of a POST that the transport decides: 400 for a body that is not JSON (-32700) or not
JSON-RPC 2.0 (-32600), for a malformed modern request (-32602, -32022, -32020), for a legacy
request without `Mcp-Session-Id` and for an `MCP-Protocol-Version` header the server does not
speak; 404 for an unknown modern method (-32601) and for an unknown or expired session; 406 when
`Accept` does not list both `application/json` and `text/event-stream` (wildcards count); 415 when
the body is not `application/json`; 413 over the body limit (`--max-body-bytes`, 4 MiB by
default; the HTTP server answers it before the body is read when `Content-Length` says so); 503
when every session slot is busy. Errors the transport makes itself carry a JSON-RPC error
without `id`.

### Headers

- `MCP-Protocol-Version`. Modern requests must have it, equal to the version in `_meta`, or they
  get 400 with -32020 (HeaderMismatch). A legacy request may omit it (the server then assumes
  2025-03-26, as the 2025-11-25 transport says); a value that is not a legacy version is 400.
- `Mcp-Method` and `Mcp-Name` (2026-07-28). Required on modern requests and compared with
  `method` and `params.name` (`params.uri` for `resources/read`); `Mcp-Name` may be
  `=?base64?...?=` and is decoded before the comparison. A missing or different value is 400
  with -32020. No datascope tool marks a parameter with `x-mcp-header`, so no `Mcp-Param-*`
  header is required; others are ignored.
- `Mcp-Session-Id` (legacy). Minted on a successful `initialize` (128 random bits from
  `getrandom`, 32 hex digits), sent with its result, required on every later legacy request.
  An `initialize` that carries one is 400. Modern requests ignore the header and never get one.

Sessions expire after `--session-idle` seconds without a request (3600 by default); at most
`--max-sessions` exist (64), and an `initialize` past the limit ends the least recently used idle
session, or is 503 when every session has a request running.

### Security

- The listener is IPv4 `127.0.0.1:8765` by default (`--listen`; port 0 takes a free one, printed
  on stderr). Another address needs `--allow-remote`, and then a token as well.
- `Origin` is checked on every request (POST, GET, DELETE), against DNS rebinding: a request
  without one passes (it is not from a browser); one with the listener's own origin
  (`http://127.0.0.1:<port>`, `http://localhost:<port>` and `http://[::1]:<port>` on loopback,
  `https://` with TLS) or one given with `--allow-origin` passes; any other, `null` included, is
  403. On a loopback listener the `Host` header must also be one of the listener's names with its
  port (or an `--allow-host` value), else 403, which stops a rebound name even from a client that
  sends no Origin.
- A bearer token, when set, is required as `Authorization: Bearer <token>` on every request; a
  missing or wrong one is 401 with `WWW-Authenticate: Bearer realm="datascope"`. The token comes
  from `--token-file` (trailing whitespace dropped) or from `DATASCOPE_MCP_TOKEN`; the command line
  does not take it, since other users can read a process's arguments. The comparison is of
  SHA-256 digests with `CRYPTO_memcmp`, so its time does not depend on where the token differs or
  on its length.
- TLS with `--tls-cert` and `--tls-key` (PEM): HTTP/1.1 and HTTP/2 by ALPN. Without TLS the
  server speaks HTTP/1.1 and h2c with prior knowledge. HTTP/3 is not offered.
- Order of the checks: Origin and Host (403), the token (401), Accept and Content-Type (406,
  415), then the body.

### Where the work runs

The HTTP server runs on one reactor CPU (`run_mcp_http()` starts an `Application` with one
thread); its handlers run in fibers. Datascope's work (SQLite, the store reads, making and
closing a datascope Session) blocks the thread it runs on, and the stdio mode runs it on a plain
thread without a reactor. The HTTP mode keeps it that way: one worker thread, not a reactor
thread, runs every call, in arrival order. A handler posts its call to the worker with a
`fibers::promise` and waits on the future, which blocks only its own fiber; the worker sets the
promise, and the scheduler wakes the fiber on the reactor thread. The reactor never waits for
SQLite (a test runs a 300 ms query and checks that a GET is answered and the reactor's timers
stay on time meanwhile).

A dedicated thread and not the reactor's thread pool, because:

- the datascope code runs exactly as in the stdio mode: on a thread with no reactor engine, one
  call at a time, so the store code sees no change, and the last-gasp handlers' one in-flight slot
  stays correct;
- several sessions could otherwise open, read and close stores on different threads at once,
  and nothing has shown that the store open paths and SQLite's configuration are safe for that;
- the reactor's queues are being reworked; a `fibers::promise` set from another thread is the
  one cross-thread path used here, and it is the fibers library's documented one.

The cost: a long query in one session delays the requests of every other session until it ends.
For an inspection tool on one machine that is acceptable; a pool of workers, each owning some
sessions, is the change if it stops being so. Closing the connection does not stop a query that
is running (2026-07-28 treats the close as a cancellation); the answer is dropped.

The terminate and fatal-signal handlers write a line naming the request in flight to stderr in
the HTTP mode; stdout is not a message channel there.

### Claude Code

The repository's `.mcp.json` starts `datascope mcp` over stdio. For a server started by hand,
`datascope mcp --http --token-file ~/.config/datascope/token`, an entry is:

```json
{
  "mcpServers": {
    "datascope-http": {
      "type": "http",
      "url": "http://127.0.0.1:8765/mcp",
      "headers": {"Authorization": "Bearer ${DATASCOPE_MCP_TOKEN}"}
    }
  }
}
```

(Without `--token-file` and `DATASCOPE_MCP_TOKEN`, drop `headers`.)

### Tests

- `tests/unit/datascope_test.cpp`: the protocol layer, modern requests (`server/discover`,
  `resultType`, -32022, missing capabilities, the era rules) and 2025-03-26 batches over stdio.
- `tools/datascope/tests/mcp_http_test.cpp` (`datascope_http_tests NAME`, one CTest test per
  name, on the HTTP tests' harness): a legacy session (initialize and its id, 202 for
  notifications, tools/list, a query of the memory-store fixture, 400 and 404 for a missing and
  an unknown session, DELETE, GET 405); modern requests and every header mismatch; Origin, Host,
  token, Accept, Content-Type, 413 and bad JSON; batches; six sessions in parallel with their own
  stores, and the slow query beside the reactor; the session limit and idle expiry; TLS with
  HTTP/2 and HTTP/1.1; option errors; the `datascope` binary itself with the token from the
  environment, stopped by SIGTERM.
- Conformance, 2026-11-27: the official MCP Python SDK (`mcp` 2.3.0, its Streamable HTTP client)
  against `datascope mcp --http --token-file ...`, in its three connect modes: `auto` (probes
  `server/discover`, stays modern), `2026-07-28` and `legacy` (initialize, a session, DELETE at
  the end). In each, `list_tools`, `open_store` of the memory-store fixture, a query and a bad
  query (`is_error`) gave the expected results; a wrong token was refused.


## Tests

- Inspection open leaves every store file byte-identical (hash before and after).
- A fixture builds small stores of each kind with known content (several containers, snapshots and
  branches, multi-level trees), and Catch2 tests check the relations against it: counts, parent
  links, that `nodes` reaches every block `traverse` reports, that `block_fields` reproduces the
  text dump, that recursive queries over `nodes`, `snapshots` and `edges` give the same subtrees as
  direct walks.
- Each relation's access patterns are tested for equivalence: a bound read returns exactly the rows
  a full scan filtered on the same values returns.
- The MCP mode is tested by feeding it JSON-RPC requests on stdin.


## Order of work

1. Inspection open for SWMR (Cow and CowLite), LMDB and the memory store, with the hash test.
2. The relation model (`Relation`, `Cursor`, `Catalog`, values, access patterns) and the SQLite
   adapter, tested with a synthetic relation.
3. Store, superblock, branch, snapshot and container relations; `edges` and `objects` for those
   levels; the CLI.
4. Nodes, packed structures, fields and the structured dump hook.
5. Blocks, block map, allocation map and pool, counters, raw bytes, checks.
6. MCP mode and `.mcp.json`.
7. Remove `core/graph`.
