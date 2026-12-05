# Memoria SQL: a row engine over containers

Status: accepted, 2026-12-04 (decisions D1–D6, section 12).

A fast, small, light and predictable data engine for batch, stream, CEP and reasoning workloads,
on Datalog and SQL. It is a local database in the manner of SQLite, and a basic building block
for more complex data architectures.

An embeddable query engine in the spirit of SQLite, over Memoria's containers and stores, with
streaming (incremental view maintenance) and a JIT: a SQL parser (separate), and an execution
engine (EE, separate) that runs over any data adapted to a light logical table model. The EE is
row-oriented. A columnar engine is another project; it shares the parser and the table model,
not the EE. The engine is part of Memoria's DSL Engine (`dsl-engine`), and Memoria itself is its
first user: datascope moves to it from SQLite.

The target language is PostgreSQL's SQL, a subset growing by stages, with extensions; the
engine's core is Datalog with the extensions SQL needs, and its incremental mode is DBSP.
The workloads are OLTP and complex event processing, not analytics: execution is sequential,
in one thread (D6). Incremental Datalog replaces RETE engines (Drools) for CEP.

## 1. What exists, and what it teaches

- **Datascope's relations** (`introspect/core`, docs/datascope-design.md): an engine-neutral
  catalog of relations with schemas, access patterns (bindable column sets with cost and row
  estimates), and lazy cursors; SQLite virtual tables over it. It is the logical table model in
  small: section 3 generalises it.
- **Frames** (docs/ctr-api-design.md, section 11): a container's leaf exported as typed columns
  through a C ABI, one virtual call a leaf, zero-copy. It is the data plane between containers
  and the EE, and what JIT code reads.
- **Writ datatypes are canonical** (`core/datatypes/catalog.hpp`): equality, order and hash of a
  datatype's values are Writ's; keys are only of `ORDERED` datatypes. SQL types map onto them.
- **Logos's Deem** (`<logos-repo>/docs/adr`): a Datalog engine in Logos with a DBSP translator,
  Soufflé as its oracle. Three of its ADRs are lessons for this one:
  - ADR 0031: the surface syntax reached the plan and the code generator, so bugs appeared on
    combinations of syntax (110 match arms on surface shapes). The fix was one normalised clause
    form between the surface and the plan. Here: SQL and Datalog both lower to one core
    (section 5) before anything else looks at them.
  - ADR 0033: incrementality first grew as a set of admitted query shapes, with 24 grounds to
    decline the rest; DBSP replaced it by a rewrite of the plan, operator by operator. Here:
    the core's operators are defined over Z-sets from the start, so the incremental mode is a
    rewrite of the same plans (section 8).
  - ADR 0025: ten physical data representations, each consumer branching on which one it holds;
    a per-row `next()` that re-descends the tree at a leaf boundary. Here: one logical
    representation, row batches over frames (section 3).

## 2. Layers

| Layer | What | Section |
|---|---|---|
| Values | SQL types as Writ datatypes; rows; NULL | 3.1 |
| Logical table model | relations: schema, keys, orders, access patterns, cursors, writes, deltas | 3 |
| Adapters | containers, datascope's relations, native table formats, functions | 3.5, 4 |
| Rows and headers | a row = a Writ document with a `Row`; a header = the table's metadata | 3.6 |
| Intermediate data | Writ and rows in memory when small, containers when large | 3.7 |
| Default table model | tables, indexes and the catalog as containers in a snapshot | 4 |
| Parser | SQL text → PostgreSQL's parse tree | 6 |
| Binder | names, types, PostgreSQL's semantics → core IR | 6 |
| Core IR | Datalog over Z-sets with SQL's extensions | 5 |
| Planner | rewrites, access patterns, join order, physical operators | 7 |
| Execution | push pipelines: an interpreter, then LLVM JIT | 7, 9 |
| Incremental | DBSP: deltas in, deltas out | 8 |

## 3. The logical table model

The model is a contract, light enough that a container, a store's introspection, a file format
or a function adapts to it in a few hundred lines. It describes what a source can do, so the
planner can use it; it does not prescribe a layout.

### 3.1 Values and rows

- A column's type is a Writ datatype (the catalog's descriptor: name, storage, capabilities, an
  `Ordered` flag), plus nullability. SQL's types map onto them: `bigint` → `BigInt`, `text` →
  `Varchar`, `uuid` → `UUID`, `timestamp` → the temporal user datatypes, `numeric` → `Decimal`,
  `jsonb` → a Writ document, arrays and composite types → Writ arrays and documents.
- A row in flight is a tuple of slots; a slot is a view (the datatype's view type) borrowed
  from a frame or a buffer, or a null. Values are owned (`DTValue`) only where an operator keeps
  them (a hash table, a sort, a result).
- NULL is SQL's: three-valued logic in conditions, `IS [NOT] DISTINCT FROM`, nulls in keys of
  unique indexes per PostgreSQL. In Datalog rules a null is a value equal to itself (as
  PostgreSQL's `IS NOT DISTINCT FROM`); the binder lowers SQL's comparisons to the three-valued
  operators explicitly.

### 3.2 A relation

```
Relation:
  schema        columns (name, datatype, nullable); keys (unique column sets)
  orders        the orders the relation can give its rows in (a column sequence each)
  access        access patterns: bound columns (eq), a range on the next column of an
                order, the order the result comes in, cost and row estimates
  open(access, bindings) -> Cursor
  [writes]      insert, delete, update by key or by position; their errors
  [deltas]      the changes between two versions, as Z-set batches (section 8)
  [versions]    a snapshot to read at; a version to diff against
```

- **Order is a fact**, not a physical accident: an ordered container declares its order, and
  the planner uses it for merge joins, `ORDER BY`, `GROUP BY` and `LIMIT` without a sort
  (ADR 0025's `order by` lesson).
- **Access patterns** are datascope's, extended with ranges and the order of the result. A
  B-tree map gives: a full scan in key order, an eq on the key (one row), a range on the key; a
  multimap gives the same on its key, each key's values in order.
- **A cursor gives row batches**, not a row a call: a batch is the rows of one frame (or of a
  buffer), with its columns typed. The per-row path is a loop over a batch, inside the
  operator, without virtual calls; the JIT compiles that loop. Row-oriented means that operators
  consume a row at a time inside the loop, not that the source is called per row.
- Capabilities are declared; what a relation does not declare, the engine does not ask for
  (no writes, no deltas: a read-only relation; no order: the engine sorts).

### 3.3 Laws

Every adapter passes one law suite (as the containers' API laws, docs/ctr-api-design.md,
section 5): a scan is the model; each access pattern gives exactly the rows of the scan that
match its bindings, in its declared order; declared keys are unique; writes change the scan as
the model changes; the deltas between two versions, applied to the first version's scan, give
the second's.

### 3.4 Functions and objects

Non-relational APIs are functions, not relations (point 4 of the brief):

- **Table-valued functions**: `queue_peek(q, n)`, `seq_select(s, symbol, rank)`; a relation
  whose access pattern requires its arguments bound (a function is a relation with a mandatory
  binding, which is how Datalog sees it too).
- **Scalar functions and procedures**: `queue_push(q, row)`, `ctr_size(c)`; procedures run in
  a statement's write transaction.
- **Objects**: a container is a value of an object type (its handle); methods are functions of
  it, so `select * from queue_peek($q, 10)` and `call queue_push($q, ...)` work over a container
  named in the catalog or passed as a parameter.

### 3.5 Adapters

- Memoria containers, by frames: `Map<K, V>` is a relation `(key, value)` with key `key` and
  its order; `Multimap<K, V>` is `(key, value)` grouped, with the key's order and each run's
  order; `Set<K>`, `Vector<T>` (a position column). Point reads use the containers' point reads
  (`ctr::get`, `find`), scans their frames.
- Datascope's relations: the introspection catalog as it is; SQLite's adapter stays as an
  oracle in tests.
- Native table formats (no size fits all): any format that can give frames of rows, an order
  and access patterns; the default table model (section 4) is one of them.

### 3.6 Rows and headers

The table model's default representation of a row is a pair: a **Writ document whose root is a
`Row`**, and a **header**, a Writ document with the table's metadata. The adapter of 3.2 is
written once, over the pair; every source that stores or produces such rows (the default
table model, intermediates, files, messages) is a table by giving a header and row documents.

**`Row`** is Writ's (`logos/writ/row.hpp`, type code 97; Logos ADR 0027 D3), the same bytes in
Logos and in C++: atom 0 holds 48 presence bits and the row's span (the highest present column
+ 1), further atoms 64 presence bits each, then the present columns' `AnyVal`s compacted in
column order. A column's slot is a popcount of the presence bits below it, so reading a column
does not decode the ones before it (projection is cheap). An `AnyVal` is one word: a scalar of
up to 56 bits inline with its type code, or a self-relative reference to a tagged object in
the document's arena (a string, a wider number, an array, a map, a nested `Row`). A row is
readable without its header; the header gives names, declared types and meaning.

**The header** is ours. Logos's `TableMetadata` (`stdlib/mem/core/writ/table.logos`) is a
column list with coarse types (`Int`, `Bool`, `Float`, `String`, `Array`, `Map`, `Row`) and no
element or field types (ADR 0027 leaves them open); SQL needs them. A header holds:

- **columns**: an id, a name, a type, nullability, liveness, a default. Ids are monotone and
  never reused; a dropped column stays as dead; a change of a column's type allocates a new id
  (ADR 0027 D3's rule, which makes schema evolution free: a row written before a column
  existed has no bit for it).
- **types**: a type is a scalar (a datatype of the catalog, `core/datatypes/catalog.hpp`, by
  its `TypeHash`), or a constructor over types: `array<T>`, `map<K, V>`, `row<R>` (a composite
  type, `R` a row type of this header's `types` table, with its own columns, ids and rules),
  `relation<R>` (a nested collection of rows of `R`), `any` (an untyped Writ value: `jsonb`).
  Row types are named entries of the header, so a type used twice is declared once and a
  recursive type is expressible.
- **keys and orders**: the primary key (column ids and directions), unique keys, the orders
  the source gives its rows in; indexes (columns, uniqueness, the container that holds it).
- **the source's facts**: the next row id of a heap table, statistics for the planner (row
  count, distinct estimates), the format version.

**Absent and null** are distinct in the format: a cleared presence bit is a column absent from
the row (written before the column existed: it reads as the column's default), a present null
`AnyVal` is SQL's NULL. A column that is neither nullable nor defaulted is checked on write.

**Nested collections** follow the hybrid rule of intermediates (3.7):

- `array<T>`: a Writ array (a typed array for scalars);
- `map<K, V>`: a Writ map;
- `row<R>`: a nested `Row` object in the same document, read with the row type `R`;
- `relation<R>`: small, an array of nested `Row`s in the document; past a bound, a container
  of its own (a table of the default model, keyed by the parent's key and a position or the
  nested key), the value holding its id. A query reads both as a relation of `R`
  (`unnest`, a lateral join), and the conversion is the store's, invisible to the query.

**Keys** of a stored table live in the container's key (an order-preserving encoding of the
key columns), not again in the row: the adapter gives them as columns, from the frame's key
column, and the row holds the other columns.

**Provenance** (ADR 0027 D11): a row read where it lies in a leaf is borrowed (`RowRef`: the
frame's holder keeps the leaf), a row assembled across leaves or built by an operator is owned
(`RowBuf`: its arena); a borrowed row converts to an owned one explicitly.

In C++: `TableHeader` (a view of the header document and a builder), `RowView` (a `Row` with
its header: typed column reads by id or name), `RowBuilder` (writes a row into an arena,
checked against the header), and the relation adapter over a source of row documents.

### 3.7 Intermediate data

What operators keep between pipelines (hash tables of joins and aggregates, sorts, materialised
CTEs and subqueries, recursion's relations and deltas, DBSP's state) is hybrid:

- **Small: Writ and rows in memory.** Rows as Writ `Row` documents (3.6) in an arena, with the
  intermediate's header, indexed by a hash table or kept sorted; no store, no snapshot, no
  B-tree. Most queries' intermediates are small, and this tier is the fast path
  the JIT works on.
- **Large: Memoria containers.** Past a bound (bytes or rows, per operator and per statement),
  the intermediate converts to containers in a temporary memory store (or a spill store on
  disk): a sort becomes a `Map<SortKey, Row>` or `Multimap` (a B-tree insert by batches is the
  sort), a hash table becomes a `Multimap<HashOrKey, Row>`, a materialised relation a table of
  the default model (section 4). The conversion is one batch insert of the buffered rows.
- **One interface for both**: an intermediate is a relation of section 3 (schema, order,
  access patterns, cursors of row batches), so the operators and the planner see one thing,
  and the conversion is invisible to them except in cost. The law suite of 3.3 runs on both
  tiers and across a conversion.
- DBSP's state is an intermediate that lives across steps: in containers it can also live in
  the store, so a materialised view's state survives a restart.

## 4. The default table model

What `CREATE TABLE` makes when nothing else is asked for, built only of Memoria containers so it
adapts to section 3 directly:

- **A table** is a `Map<RowKey, Writ>`: the key is the primary key (or a hidden row id, the
  heap table of ADR 0027 D1), the value a row document (3.6) of the other columns. `RowKey` is
  a tuple of ordered datatypes in an order-preserving byte encoding (a composite `WritKey`).
  The header is the container's metadata document. A frame-shaped multi-column leaf (a column
  per table column) is a second native format, when a benchmark asks for one.
- **A secondary index** is a `Map<IndexKey, RowKey>` (unique) or `Multimap<IndexKey, RowKey>`:
  the index's columns, then the primary key.
- **The catalog** is containers in the same snapshot: tables, columns, indexes, views and
  functions as rows of system tables (`pg_class`-like, as small as PostgreSQL's clients need).
- **Transactions are snapshots**: a read statement reads one snapshot; a write transaction is
  a branch's writer (SWMR: one writer, readers on committed snapshots), committed as one
  snapshot. Savepoints are nested snapshots where the store has them.

## 5. The core IR: Datalog over Z-sets

One normalised form between the surfaces (SQL, Datalog text) and the planner (ADR 0031's lesson):

- **A program** is strata of rules over relations: extensional (adapters, section 3) and
  intensional (rules, views, CTEs).
- **A rule** is `head(terms) :- body` with one clause form: atoms (a relation and its terms,
  each a variable or an expression), conditions (expressions over bound variables), negated
  atoms (stratified), aggregates (a group of a body, with its functions), function atoms
  (section 3.4).
- **Semantics over Z-sets**: a relation is a map from rows to integer weights. SQL's bags are
  Z-sets with positive weights (`UNION ALL` adds, `DISTINCT` clips to 1), sets are Datalog's;
  one algebra serves both, and it is DBSP's, so the incremental mode needs no second semantics.
- **What SQL needs beyond Datalog**, each a core construct with laws, not a surface shape:
  outer joins (an atom marked outer: a join plus an anti join), `ORDER BY`/`LIMIT`/`OFFSET`
  (an order and a bound on a rule's output, top level or under a window), window functions (an
  aggregate over an ordered partition), scalar and `EXISTS`/`IN` subqueries (decorrelated into
  joins and anti joins by the binder), recursive CTEs (recursive rules; PostgreSQL's `UNION`
  vs `UNION ALL` semantics of the recursion), `VALUES`, set operations.
- **Expressions** are typed by the binder (PostgreSQL's resolution of operators and implicit
  casts), with Writ datatypes' semantics; functions come from a registry, scalar functions are
  pure or marked.

### 5.1 The Datalog surface: Soufflé's syntax

The Datalog front end speaks Soufflé's language (2.5, `~/sandbox/souffle`, its grammar in
`src/parser/parser.yy`), a subset growing by stages, with our extensions; it lowers to the same
core as SQL. Soufflé is then the oracle on the same text: a program runs in both, and the
results are compared, with no translation between them to get wrong.

- **The subset, first**: `.decl` with typed attributes (`number`, `unsigned`, `float`,
  `symbol`), `.type` (subtypes, unions; records and ADTs later), rules with negation and
  inequalities, stratification, recursion, the aggregates `count`, `sum`, `min`, `max`,
  `mean`, arithmetic and string functors, facts inline, `.input` and `.output`.
- **Later**: records and ADTs (onto `row<R>` and Writ documents), components (`.comp`,
  `.init`), `choice-domain`, subsumption, `eqrel`, user-defined functors, `.plan`.
- **Extensions**:
  - relations bound to the table model: `.input r(source="memoria", ctr="…")` names a
    container, a table, datascope's relation or a function of 3.4 as the relation's source;
    `.output` to a table, a container or a subscriber;
  - Writ datatypes as attribute types (`uuid`, `timestamp`, `decimal`, `varchar`, the
    catalog's names), and `row<R>`/`array<T>` attributes over 3.6's headers;
  - functions and objects (3.4) as functor and relation atoms with mandatory bindings;
  - an incremental mode for a program's outputs (section 8), as a directive.
- **The corpus**: Soufflé's tests (`tests/evaluation`, 150 programs, and `tests/example`, `tests/semantic`, `tests/syntactic`, with their expected
  outputs) for the subset each stage claims.

The parser is our own (a hand-written recursive descent over the subset, extended as it
grows), not Soufflé's bison grammar: the subset is small, the extensions need syntax, and the
error messages are ours.

## 6. The parser and the binder

The parser is a separate component, our own (D1): a hand-written recursive descent with
precedence climbing for expressions, over PostgreSQL's grammar as the reference, the subset
growing by stages. Its output is our AST, close to PostgreSQL's parse tree in shape (a
`SelectStmt` with its clauses, expressions as nodes), so the binder follows PostgreSQL's
analysis rules node for node. Extensions are syntax of their own where they need it, marked as
ours in the grammar's document (a statement, a clause or an operator PostgreSQL does not have).

The dialect drifts from PostgreSQL unless something stops it; three checks do:

- **acceptance against PostgreSQL's grammar**: in tests only, libpg_query (PostgreSQL's
  parser as a C library) parses the same corpus; a statement of the claimed subset is accepted
  by both or refused by both, and our AST, printed back to SQL, parses in libpg_query to the
  same tree as the original (a round trip through PostgreSQL's parser). Our extensions are
  listed and excluded;
- **results against PostgreSQL**: the differential runs of section 10 execute the corpus in a
  PostgreSQL server and in the engine;
- **the subset is written down**: the grammar's document lists what each stage accepts, with
  PostgreSQL's documentation section for each construct.

The binder resolves names against the catalog, types expressions by PostgreSQL's rules
(operator and function resolution, implicit casts), and lowers to the core.

## 7. Planning and execution

- **Rewrites** on the core: predicate and projection pushdown, decorrelation, magic sets for
  recursive rules with bound arguments (Datalog's demand), constant folding.
- **Physical choices**: an access pattern per atom (index lookup, range, scan); join order by
  costs and row estimates from the relations (dynamic programming for small joins, greedy past
  a bound); join algorithms: index nested loop (a seek per row of the outer side, natural over
  B-trees), hash join, merge join over declared orders; aggregation by hash or over an order;
  recursion by semi-naive evaluation.
- **Execution is push-based pipelines** (HyPer's produce/consume): a pipeline runs from a source
  (a cursor's batches, a hash table's scan) through filters, projections and probes to a sink
  (a hash table's build, an aggregate, a sort, the result). It is the model a JIT compiles
  directly (one loop per pipeline, the row's slots in registers), so the interpreter and the JIT
  run the same plans.
- **The interpreter** comes first: operators as objects over row batches, expressions as a
  small bytecode or closures. It is the reference for the JIT and the tier for short queries.
- **The API** is SQLite's shape: `prepare(sql) -> Statement`, `bind`, `step` over rows,
  `reset`; parameters typed; a statement is reusable, and its plan (and JIT code) is cached.

## 8. Incremental mode: DBSP

- A query is a circuit of the core's operators over Z-sets; its incremental form is DBSP's
  rewrite, `Q^Δ = D ∘ Q ∘ I`, per operator: linear operators (filter, project, union) are their
  own deltas; joins are bilinear (`Δ(A ⋈ B) = ΔA ⋈ B + A ⋈ ΔB + ΔA ⋈ ΔB`); distinct, antijoins
  and aggregates keep state; recursion is a nested circuit.
- **Deltas come from the sources**: an adapter that declares `deltas` gives the changes between
  two versions as Z-set batches. Memoria's copy-on-write snapshots make that a diff of two
  trees that skips shared subtrees; a write path may also log its changes.
- **Outputs are deltas** to subscribers (a materialised view, a queue, a client stream), per
  commit of the source's snapshot.
- What the batch engine needs for this from the start: Z-set weights in the core and in the
  operators' contracts, and state (hash tables, aggregates) behind an interface that an
  incremental operator can keep across steps. Nothing else in the batch path depends on it.

### 8.1 Complex event processing

Incremental Datalog is the engine's answer to rule engines of the RETE family (Drools): a
rule set is a Datalog program, events are insertions (and retractions) into its input
relations, and the rules' consequences are the deltas of its outputs. Where RETE keeps
partial matches per rule network node, DBSP keeps the operators' state (join indexes,
aggregates), and the same program also runs in batch for a check or a replay.

- **Events**: an input relation fed per event or per batch of events (a queue container, a
  client stream); a time window is a relation's retention, expressed as a rule over a
  timestamp column and a clock relation.
- **Actions**: an output's deltas go to a subscriber: a queue, a table (a materialised
  view), a procedure (3.4) called per delta row.
- **Rule language**: Datalog in Soufflé's syntax (5.1) with the CEP extensions; SQL views over
  the same inputs maintained incrementally.
- **Latency over throughput**: an event's step runs to completion in one thread (D6); the
  state is in memory while small and in containers when large (3.7), so a rule set's state
  survives a restart where its store does.

## 9. JIT

- LLVM ORC (LLVM 15–20 are installed; the version is pinned at the step), a pipeline compiled to
  one function: the batch loop, expressions inlined, calls to the runtime for hash tables,
  sorts and container access.
- The data plane is frames: compiled code reads a frame's columns through the frame ABI (plain
  data: column kinds, pointers, sizes), with no virtual call inside the loop.
- Tiering: interpret first, compile a pipeline when its estimated or observed work passes a
  bound (Umbra's adaptive execution); compiled code is cached with the statement.
- For OLTP and CEP the unit of compilation is the prepared statement and the rule set: a
  statement executed many times with new parameters, a rule set stepped per event. Compiled
  once, run per execution, so the compile time is spread over the executions and the tier
  decision counts them.

## 10. Testing

- **Conformance**: sqllogictest (SQLite's corpus format: a statement, the expected rows), for the
  PostgreSQL subset each stage claims; differential runs against PostgreSQL and SQLite on the
  same data.
- **Datalog**: Soufflé as the oracle (as Deem's) on the same program text (5.1): Soufflé's own
  tests for the claimed subset, and generated programs and data.
- **Laws**: the relation law suite on every adapter (3.3); the core's algebra laws; DBSP's
  equality, `batch(D ⊕ Δ) == incremental(batch(D), Δ)`, on every query of the corpus.
- **Interpreter against JIT**: every corpus query in both tiers, equal results.

## 11. Stages

| Stage | Content | Done when |
|---|---|---|
| Q0 | this document, decisions D1–D6 | accepted 2026-12-04 |
| Q1 | values and the relation model (section 3), generalised from datascope's; adapters for Map, Multimap, Set, Vector and the introspection catalog; the law suite | laws green on every adapter |
| Q2 | the core IR, the interpreter, semi-naive recursion, stratified negation, aggregates; the Datalog front end in Soufflé's syntax (5.1), its first subset | Soufflé differential green on the subset of Soufflé's tests |
| Q3 | the parser and the binder; SQL: `SELECT`/`FROM`/`WHERE`/joins/`GROUP BY`/`HAVING`/`ORDER BY`/`LIMIT`/`WITH [RECURSIVE]`/set operations; the default table model with DDL and DML; the `prepare`/`step` API | sqllogictest subset green, PostgreSQL differential green |
| Q4 | LLVM JIT of pipelines; tiering | the corpus equal in both tiers, a stated speedup on a named benchmark |
| Q5 | DBSP: deltas from snapshots and event inputs, the incremental rewrite, subscriptions; CEP (8.1) | DBSP equality on the corpus; a CEP benchmark against Drools on a named rule set |
| Q6 | datascope on the engine; more SQL: outer joins, window functions, correlated subqueries, more of PostgreSQL's functions and types | as each feature lands |

## 12. Decisions for review

- **D1. The parser** (taken 2026-12-04): our own, extensible; the dialect's drift is checked
  against PostgreSQL in tests (section 6). The same for Datalog (5.1).
- **D2. Rows and headers** (taken 2026-12-04): a row is a Writ document with a `Row`, with a
  header document (section 3.6): simpler, and a schema change is cheap. Within it, as
  recommended unless revisited: (a) the header is a schema-tagged Writ map whose column types
  are type documents; (b) it is ours alone (D3: no compatibility with Logos), Logos's
  `TableMetadata` read by an adapter if ever needed; (c) a `relation<R>` value moves to its own
  container at the intermediates' bound.
- **D3. Relation to Deem** (taken 2026-12-04): independent engines. Ideas and their
  implementations may be taken from Deem; compatibility is not a goal. The goal here is the
  interpreter, the JIT and SQL on top, and incremental Datalog as the engine of complex event
  processing (section 8.1).
- **D4. Expressions in the interpreter** (taken 2026-12-04): closures first (Q2); a bytecode
  only if the interpreter's tier is measured to matter beside the JIT.
- **D5. Where the engine lives** (taken 2026-12-04): `dsl-engine/sql` (the parsers and the
  binder), `dsl-engine/ee` (core, planner, interpreter, JIT), `dsl-engine/tables` (the table
  model and the adapters); a library each, the JIT optional at build time.
- **D6. Execution** (taken 2026-12-04): strictly sequential, one thread, no parallelism: the
  engine is for OLTP and CEP, not analytics. Any optimisation of a query's plan is welcome; none
  may need a second thread. A statement runs to completion in its fiber; the incremental mode
  runs per commit of the source snapshot, or per event batch.
