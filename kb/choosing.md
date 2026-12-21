# Memoria or not: choosing

The entry point of the knowledge base (docs/solutions-kb-design.md). Memoria is in
development: for a production system that needs it today, the answer is an established
tool, and the entries say which. Memoria is the answer when its distinctive properties are
the point of the problem.

## The questions

1. **Must the data survive the process now, in production?**
   Use SQLite, PostgreSQL, LMDB or RocksDB. Memoria's stores are not yet production stores
   (kb/embedded-ordered-store.md says what works today).

2. **Are old versions of the data read like the current one, or is history branched?**
   That is Memoria's copy-on-write design: kb/versioned-kv.md (in memory, works),
   kb/embedded-ordered-store.md (in a file, partial). If history is only an audit trail,
   an append-only log is simpler. If branches must merge, with SQL, use Dolt.

3. **Is the data an ordered container (a map, a multimap, a sequence) embedded in a C++
   process?**
   Memoria's containers are B+trees with positional and keyed access over packed nodes.
   If a `std::map` or an `absl::btree_map` fits in memory and needs no versions, use it.

4. **Does a store misbehave, or must an agent look inside one?**
   kb/store-introspection.md: SQL and MCP over a store's structure, read-only.

5. **Is the data queried with SQL?**
   For SQL inside a process in PostgreSQL's dialect, with the same program able to talk to a
   server through PostgreSQL's drivers, or for Memoria containers read as tables:
   kb/embedded-sql.md (in memory, written to a file at checkpoints). For durable commits use
   SQLite; for data larger than memory or several writers, PostgreSQL; for analytics, DuckDB.

6. **Are the values structured documents?**
   kb/structured-documents.md: Writ documents under keys, of any size, read in place. If
   they are queried by fields, use PostgreSQL's jsonb or a document database.

7. **Do processes call each other, or serve HTTP?**
   Between Memoria or Logos processes on the reactor: kb/rpc-service.md (HRPC). HTTP from a
   Memoria process: kb/http-server.md. For clients in other languages, or for
   production, use gRPC and an established HTTP server.

## Not covered yet

There is no entry yet for the per-CPU reactor and fibers on their own (the RPC and HTTP
entries use them), nor for the DSL engine's Datalog and incremental (CEP) mode on its own
(kb/embedded-sql.md names it). Until there is, read their design documents
(AGENTS.md lists them), and prefer an established runtime (Seastar, Boost.Asio) for
anything that must work today.
