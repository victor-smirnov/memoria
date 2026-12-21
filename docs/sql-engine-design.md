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
  sort), a materialised relation a table of the default model (section 4). The conversion is
  one batch insert of the buffered rows.
- **A hash join's table is always in memory** (decided 2026-12-04): an in-memory hash map
  built on the smaller side. The planner knows or computes the sides' sizes (a container's
  size, a pattern's row estimate, an intermediate's count) and picks the build side; when
  neither side is small, it plans a merge join over ordered inputs (a container's order, a
  sort into a container) instead of a hash table on disk. Grouping and `DISTINCT` follow the
  same rule: a hash map when the groups are few, a sort otherwise.
- **One interface for both**: an intermediate is a relation of section 3 (schema, order,
  access patterns, cursors of row batches), so the operators and the planner see one thing,
  and the conversion is invisible to them except in cost. The law suite of 3.3 runs on both
  tiers and across a conversion.
- DBSP's state is an intermediate that lives across steps: in containers it can also live in
  the store, so a materialised view's state survives a restart.

### 3.8 The C++ API (stage Q1)

`dsl-engine/tables`, namespace `memoria::tables`, library `MemoriaTables`; the container
adapters are header-only templates over the containers' API concepts (`Chunked`,
`Searchable`, `Paired`, `Grouped`; docs/ctr-api-design.md).

**Values.** A cell is a `logos::writ::AnyVal`. Equality, order and hash are Writ's
(`writ_equal`, `writ_order`, `writ_hash`; the catalog's `dt_compare` for an ordered scalar
datatype), with a null equal to a null and ordered first (Datalog's reading, 3.1). Boxed
values live in an arena that the holder of the cell keeps: a batch, a row document.

**Types.** `ColType` is a scalar (`const DatatypeDescr*` of the catalog), `array<T>`,
`map<K, V>`, `row<R>`, `relation<R>` (`R` an index into the header's row types) or `any`.
`holds(type, header, v)` is the membership check: `dt_holds` for a scalar, a Writ array of
holding elements, a `Row` whose columns hold, and so on.

**Headers.** `RowType` (a name, `Column`s: id, name, type, nullable, live, default; the next
id), `TableHeader` (the table's row type, the named row types, the primary key and the
unique keys as column ids, the declared orders, the facts: a row count, the format version).
`encode(header) -> WritCtr` and `decode(WritCtr) -> Expected<TableHeader>` round-trip; the
document is a string-keyed Writ map with the schema tag `memoria.table.v1`, a type is a
small array (`["scalar", type_hash]`, `["array", T]`, `["map", K, V]`, `["row", r]`,
`["relation", r]`, `["any"]`). A schema change is a header operation: `add_column`,
`drop_column` (the column stays, dead), `change_type` (a new id).

**Rows.** `RowView(header-row-type, const Row*)`: `get(id)` (absent → the default, present
null → null), `is_present(id)`, by name. `RowBuilder(row type, arena)`: `set(id, v)`,
`build() -> Expected<Row*>`, refusing a value its column's type does not hold, a missing
non-nullable column without a default, a dead or unknown column.

**Relations.**

```
struct Column     { name; ColType type; bool nullable; }
struct SortKey    { column; bool desc; }
struct Schema     { columns; keys: vector<ColumnSet>; orders: vector<vector<SortKey>>; }
struct AccessPattern {
  ColumnSet eq;                    // columns bound by equality
  optional<size_t> range;          // a column with a range [lo, hi), each bound optional
  optional<size_t> order;          // the index of the order the rows come in
  double cost; uint64_t rows;      // relative cost; estimated rows
}
struct Bound      { AnyVal value; bool inclusive; }
struct Bindings   { eq values by column; optional<Bound> lo, hi on the range column; }
class RowBatch    { arity; rows; cells (row-major AnyVal); arena; }
class Cursor      { virtual bool next(RowBatch&) = 0; }   // false: no more rows
class Relation    { schema(); patterns(); open(pattern, bindings) -> unique_ptr<Cursor>; }
```

A cursor fills a batch (up to its capacity, or the rest of one leaf) and returns whether it
gave rows; the batch is cleared by the cursor. A pattern's bindings must be exactly its `eq`
columns and at most the bounds of its `range`; anything else is a programming error.

**Adapters of Q1.**

- `ctr_relation(ctr)`: Map `(key, value)`, Multimap `(key, value)` (a row per value, the
  key's order; no key: a multimap may hold a value twice), Set `(key)`, Vector
  `(pos, value)`. Patterns: a scan in the key's (the position's) order; an eq on the key or
  the position; a range on the key or the position. Scans give a leaf a batch.
- `row_table(header, rows)`: row documents in memory (the small tier of 3.7), a scan, with the
  orders it is declared to be sorted by (checked by the laws).
- `introspect_relation(r)`: datascope's relations with their eq patterns and no order;
  `ValueType` maps to `BigInt`, `Double`, `Varchar`, `any` (bytes).

**Laws** (`tables/laws.hpp`, framework-neutral: a list of violations): (L0) the scan gives the
model, when the test has one; (L1) every cell holds its column's type and nullability; (L2)
each pattern, for bindings drawn from the rows and between them (an integer + 1, a string with
a byte appended; ranges open, closed and half-open, empty ones too), gives exactly the bag of
the rows that match; (L3) in its declared order; (L4) a declared key is unique; (L5) a header
round-trips through its document. A relation with no scan (a function) is checked against a
model. The suite has tests of its own: a relation with a fault switched on (an eq pattern that
ignores its binding, a cell of another type, a wrong order, a repeated key, a scan that is not
the model) fails the law that names the fault.

**State of Q1** (2026-12-04): done as above, in `dsl-engine/tables`, tests in
`tests/unit/tables_test.cpp` (the laws on every adapter: Map of `BigInt` and of `Varchar`,
Set, Multimap with runs longer than a batch, Vector, row documents, datascope's synthetic
relations; headers; rows; schema evolution), clean under memcheck. Known costs, left to the
stages that measure them: a container's cursor converts each cell to an `AnyVal` (a boxed
`BigInt` above 56 bits, a copied string) in the batch's arena, and a batch makes a fresh arena
when it is cleared; the frame-direct path (cells as views into the leaf's frame) is the JIT's
(Q4). `row_table` has only its scan; its eq and range patterns come with the hash and sort
intermediates (Q2).

## 4. The default table model

Replaced (2026-12-05) by [sql-tables-design.md](sql-tables-design.md): heap and clustered
tables, stable and monotone row ids, dense keys and rows, large values. What follows is the
model as first written; the code (6.1) has a heap `Map<BigInt, WritDoc>` and indexes of
`WritKey` tuples until that design's stages land.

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

The parser is our own, not Soufflé's bison grammar: a PEG grammar of the subset (with the
extensions) that Logos's `peg_gen_cpp` turns into C++ at build time, as the reactor's IPv4
grammar is (`runtimes/reactor/reactor/CMakeLists.txt`); the subset grows in the grammar, and
the error messages are ours.

### 5.2 The C++ API (stage Q2)

`dsl-engine/ee` (namespace `memoria::ee`, library `MemoriaEE`): the core IR, the analysis
and the interpreter; `dsl-engine/sql` (namespace `memoria::sql`, library `MemoriaSql`): the
front ends, now the Datalog one, a PEG grammar (`datalog.peg`) that `peg_gen_cpp` generates in
value mode. A tool, `mdatalog`, runs a program as `souffle` does (`-F` facts, `-D` outputs).

**Values in the interpreter.** A cell is a 64-bit word of its column's kind: `number` (i64),
`unsigned` (u64), `float` (f64 bits), `symbol` (an id of the program's symbol table, interned
on input; a constraint's value is a `boolean` word). A tuple is a span of words; hashing and
equality are over words (a float's `-0.0` is stored as `0.0`), and a symbol's order, where one
is asked for, is its text's. The table model's `AnyVal` is the boundary: an input relation of
3.2 converts once, an output converts back (`BigInt`, `UBigInt`, `Double`, `Varchar`); in Q2
tuples come from `.facts` files and `Interpreter::add_tuple`, the bridge to 3.2 is Q3's.

**The IR.** `Program`: relation declarations (name, attributes with kinds, input and output
directives), facts, rules. `Rule`: heads (several heads are several rules) and a body of
literals: a positive atom, a negated atom, a constraint (an expression of kind bool), each
argument a term: a variable, `_`, a constant, a functor over terms, an aggregate
(`count`, `sum`, `min`, `max`, `mean` over a body of its own, with a target term). A
disjunction in a body is split into rules. Variables are numbered per rule.

**Checks, each an error in the program's terms with its line**: an undeclared relation, an
arity, a type (a variable's kind from its atoms, a functor's from its operands), an
ungrounded variable (in a head, under a negation, in a constraint, an aggregate's target), a
negation or an aggregate inside a recursion (the cycle's relations are named).

**Evaluation.** Strata are the strongly connected components of the dependency graph in
topological order; a component evaluates semi-naively (a rule with recursive atoms runs once
per recursive atom, that atom over the last round's delta, the others over the full relation),
the others once. A rule's plan orders its literals greedily: a ready constraint, assignment or
negation first, then the atom with the most bound columns (the delta atom first); an atom is a
hash-index lookup on its bound columns (an index per relation and column set, built on first
use) or a scan. Relations are sets (Datalog's Z-sets of weight 1); weights come with SQL's bags
(Q3) and DBSP (Q5). The interpreter is closures (D4) over an environment of words.

**Functors and aggregates follow Soufflé's semantics**: arithmetic, bit and logical
operators per kind; comparisons; `cat`, `strlen`, `substr` (out of range gives `""`), `ord`,
`to_string` (a float as `%f`), `to_number`/`to_unsigned`/`to_float` (a failed conversion
fails the tuple), `match` (ECMAScript; a malformed pattern fails the tuple, negated or not),
`contains`, `min`/`max` of several, `autoinc()`, `range(from, to[, step])` (a generator,
only as `X = range(...)`), `+` on symbols (Soufflé's deprecated concatenation). A division by
zero fails the tuple. `count` and `sum` of nothing are 0; `min`, `max`, `mean` of nothing give
no tuple. A variable of an aggregate's body used nowhere else in the rule is its own; such a
variable of `min` or `max` that the head reads is a witness, bound from a tuple that gives the
extremum (the first one met).

**Corpus.** Soufflé's tests that the subset passes are copied, with their expected outputs,
into `tests/datalog/souffle/` (UPL), and a CTest per test (label `datalog`) runs `mdatalog
--expect` and compares the outputs as sets of lines. The list grows with the subset.

**State of Q2** (2026-12-04): done as above. 111 of Soufflé 2.5's 149 evaluation tests pass
and are in the corpus; unit tests in `tests/unit/datalog_test.cpp` (diagnostics, the
semi-naive round count, negation, aggregates, functors). Left out, each a later stage's:

- components (`.comp`, `.init`; 13 tests), records and ADTs (`[a, b]`, `.type T = A {...}`;
  14), `choice-domain` (4), user functors (`.functor`, 1): the surface grows with Q3's binder;
- `eqrel` (3): an equivalence relation's store (a union-find), with the stores of Q3;
- the floating-point functors (`sin`, `log`, ...; the `math` test);
- a witness that reaches the head through an enclosing `count` (one case of
  `aggregate_witnesses`): Soufflé's scoping there is accidental, ours is the rule above;
- `magic_samegen`: without the magic-set rewrite (an optimiser's, Q4) it derives some 10^8
  tuples. `.pragma` is accepted and ignored.

### 5.2.1 The rest of Soufflé's surface (V7)

Status: accepted, 2026-12-11 (docs/sql-testing-plan.md, V7). 37 of Soufflé 2.5's evaluation tests
are left out (5.2's list). They go in by features, a stage each:

- **V7.1 Components** (14 tests). `.comp C<T, ...> : B<...>, ... { items }`, `.init x = C<...>`,
  `.override r`, the `overridable` qualifier, components defined inside components. Qualified
  names `x.y.r` are allowed where a relation is named (atoms, `.input`/`.output`). The reader
  expands them before analysis, as Soufflé's instantiation does:
  - **Names.** An instance's relations are named with its path (`London.train.edge`; the output
    file `London.train.edge.csv`). An instance declares its component's relations, its bases',
    and its nested instances' (under their names). A name in an instance's clause, `.input` or
    `.output` resolves to its own declared relation, else to the enclosing instance's, else to
    the global one.
  - **Inheritance and overrides.** An instance has its bases' clauses and its own.
    `.override r` in a component drops the clauses of `r` that it inherits.
  - **Type parameters.** They are replaced in declarations' types and in the arguments of
    nested components.
  - **Types.** A component's `.type`s are its instances', named as their relations are.

  The C preprocessor's object-like `#define NAME text`, which Soufflé runs its programs
  through, is replaced token by token outside strings. Other directives are an error.
- **V7.2 Records** (11). `.type R = [a: T, ...]`, `[e, ...]`, `nil`, record patterns in atoms and
  in `=`. A record is a number referring to an interned tuple (Soufflé's representation), kept
  in the program's state (`DlState`); its fields' types come from the declared type. Output
  writes it as `[a, b]`, recursively.
- **V7.3 ADTs** (3). `.type T = A {x: T1} | B {}` and `$A(e)`: a branch and a record, written as
  `$A(e)`; `.functor` declarations (user functors) are refused with a message.
- **V7.4 eqrel** (3): an equivalence relation, as the reflexive, symmetric and transitive
  closure of what is inserted (rules the reader adds).
- **V7.5 choice-domain** (4): a relation's functional dependencies; a tuple whose key a tuple
  already has is dropped, the first derived wins (Soufflé's; the order of derivation is the
  engine's, so a test's expected output is compared where Soufflé's is order-free).
- **V7.6 Subsumption** (1): `r(a) <= r(b) :- body`, the dominated tuple removed.
- **V7.7 Floating-point functors** (`math`).
- Left as stated in 5.2: `aggregate_witnesses` (a scoping difference) and `magic_samegen` (the
  magic-set rewrite, Q4).

Then random programs against Soufflé (~/sandbox/souffle) and the DBSP law over random updates.

Progress:
- 2026-12-11, V7.1: components and `#define` in the reader (lib/datalog.cpp). 12 tests added:
  components, components1–3, comp-override1–3, empty_relations, magic_components, magic_dfa,
  magic_dominance, magic_strategies (the corpus: 125 tests). components_generic
  waits for records.
- 2026-12-11, V7.2: records. The reader lowers them before analysis: a record in a positive
  atom is a fresh variable whose fields `@rf(r, i)` reads (failing on nil), elsewhere
  `@pack(f, ...)` interns one in the run's table (DlState, `0` nil, the first one 1); `v = [...]`
  reads when the rest of the body binds v, else packs. Records are written and read as Soufflé
  does (`[a, [b, nil]]`). A record is a reference into its engine's table, so the DBSP check
  carries tuples with records between engines as text (`DatalogEngine::parse_tuple`,
  `field_text`) and compares the relations' lines as sets. 12 tests added: count, rec_lists,
  rec_lists2, rec_underscore, inline_records, magic_records4, unpacking, magic_string_substr,
  aliases, inline_nqueens, subsumption (records only; it has no subsumptive clauses),
  components_generic (the corpus: 137 tests).
- 2026-12-11, V7.3: ADTs. A branch `B {f: T, ...}` is the record type `$B` of its tag (the
  branch's index among the ADT's names, sorted, as Soufflé numbers them) and its fields; an ADT
  whose branches have no fields (an enumeration) is its tag, so enumerations order as Soufflé's.
  Constructors `$B(...)`, `$B` lower as records; values are written and read as `$B(f, ...)`.
  2 tests added: adt-binary-constraint, adt-enum (the corpus: 139). issue2508 stays out: it
  needs user functors (`.functor`, C++ loaded at run time).
- 2026-12-11, V7.4: eqrel. A binary relation of one type; the reader adds the closure's rules
  over it (`e(x, x) :- e(x, _)`, `e(y, x) :- e(x, y)`, `e(x, z) :- e(x, y), e(y, z)`), so it is
  stored whole, quadratic in a class's size, where Soufflé keeps a union-find. A union-find
  store is the optimisation if a program's classes grow large. 3 tests added: eqrel_inc,
  eqrel_mod, eqrel_reachable (the corpus: 142).
- 2026-12-11, V7.5: choice-domain. A relation's keys (an attribute, or a tuple of them); a tuple
  whose values of a key another tuple already has does not go in, the first stays, as in
  Soufflé (which one is first is the evaluation's order, so only properties of the choice are
  tested). Not incremental: a step of a program with one is refused (a deletion would have to
  choose again), and the DBSP check skips it. `mdatalog --expect` now also checks `.printsize`
  against Soufflé's `<program>.out`, so the tests that only print sizes test something. 4 tests
  added: choice_advisor, choice_colourable, choice_highest_mark, choice_total_order (the
  corpus: 146).
- 2026-12-11, V7.6 and V7.7 need nothing more: the `subsumption` test has no subsumptive
  clauses (records were enough, V7.2), and `math` is disabled in Soufflé itself (its parser
  takes no `sin(...)`; issue 298 in its tests' CMakeLists). Left out for good: issue2508
  (`.functor`, C++ loaded at run time), aggregate_witnesses (the rule above), magic_samegen
  (needs the magic-set rewrite).
- 2026-12-11, random programs: tests/datalog/dldiff.py. A seed makes base facts and groups of
  derived relations (stratified by construction: a group reads its own and lower groups'
  positively, lower groups' through negation and aggregates) of numbers, unsigned, floats,
  symbols and records, eqrel among them, with joins, constraints, arithmetic, bitwise and
  string functors, `match`, count/sum/min/max/mean. Soufflé and mdatalog run it and the
  outputs are compared; mdatalog checks the DBSP law on it. 1500 programs: one kind of
  difference, a mean of floats in the DBSP check (the incremental run's rows in another
  order, the sum's last bit). Decided: Datalog's float sums are exact (Shewchuk's partials,
  correctly rounded), independent of the rows' order, which the incremental mode and the
  parallel evaluation to come both change. Soufflé sums in its order, so its result can
  differ in the last bit: dldiff compares floats to 1e-12 relative. ctest's `dldiff` runs 200
  seeds (with `souffle` on the path).
- 2026-12-12, review Q-R28: the partials are long doubles (15 bits of exponent: no partial
  overflows where only the doubles' running sum would, `1e308 + 9e307 - 1e308` is 9e307, not
  inf), split into doubles for the correctly rounded result; non-finite inputs are summed apart
  (Python's special_sum); a mean whose sum is beyond the doubles' range divides in long double.
  The same instructions as before (1.02 G for 200,000 sums and means in 100 groups).

### 5.3 The executor's memory model: batches as Writ documents

Status: draft, 2026-12-04. It replaces Q2's words and `Store` (5.2) in Q3, and makes 3.7
concrete.

**A batch is a Writ document.** The unit of storage is a batch: a consolidated set of tuples of
one schema with their weights (a Z-set of DBSP, weight 1 under set semantics). A batch is
built in a document's arena (`MultiChunk`) and sealed by `compactify` into a single-segment
image. Writ gives what the engine would otherwise write: the arena, the document as the unit of
lifetime (a `MemHolder` reference count, no count per value), garbage collection by copying the
live part (`compactify`), pooled documents for small batches (a CEP event, a round's delta)
without `malloc`, an image that is the storage format (spilled or checkpointed as bytes, loaded
by `from_bytes`), `stringify` for debugging, the same bytes in Logos.

**A relation is a spine of batches**, as an arrangement of Differential Dataflow: new batches
are merged with older ones by a geometric rule of sizes, as in an LSM tree. The merge is the
only place where memory is reclaimed: tuples whose weights sum to zero are not copied, and the
old documents are released whole. A tuple is copied O(log n) times in its life; there is no
other collector and no pause. Semi-naive evaluation is this shape: a round's delta is a new
batch, the full relation is the spine.

**Two formats, one model.** A batch is in rows or in columns; the format is a physical property
of a batch, as its order is:

- **Rows** (`RowBlock`): a layout derived from the schema and its version (`RowLayout`, shared
  by ID): fixed-size datatypes at their own width (`BigInt` 8 bytes, `UUID` and `Decimal` 16,
  `Boolean` 1), ordered by alignment; a variable-size value (`Varchar`, `bytes`, a document,
  `row<R>`, `array<T>`) as its index in the batch's value table and its hash (5.4, W3); a null
  bitmap of the nullable fixed columns in the row's tail padding. A single row (a point read, a result row,
  an object) is a `RowBlock` of one tuple.
- **Columns**: an array per column, from Writ's types as they are: `TypedArray<T>` of a fixed
  datatype, the value-table indexes and hashes of a variable one, a `TypedArray<u64>` null bitmap of a nullable fixed column. A column missing from a
  batch (the batch predates it) reads as the header's default or null.
- **Shared**: the schema and its layout, the value table (an `ObjectArray` of the batch's
  variable-size values, each once), the values' representation (a fixed value at its width, a
  variable one an index and a hash), the weights (`TypedArray<i64>`), the null
  semantics. Hashing and equality do not depend on the format, so tuples of the two join
  without a cast.

**NULL.** A variable-size value's null is a reserved index of the value table: no bit. A nullable fixed column
has a bitmap, and a null's value bytes are 0, so equal tuples are equal bytes; a column that is
`NOT NULL` has no bitmap and no checks. Equality of keys is "the validity bits agree and the
present values are equal" (a null equals a null in rules, 3.1), the hash mixes the validity bit
in. No sentinel values: a datatype's domain is all of it. The optimiser drops checks where it
proves a value present (`NOT NULL`, after `IS NOT NULL`, a join's key).

**Which format where.** Rows for what is taken a tuple at a time: point queries returning a
row, an object or a document; CEP events, small deltas, single inserts; a hash join's build
side (a probe reads one cache line). Columns for what is taken a column at a time: wide tuples
of which a query reads a few columns, large batches being sorted, consolidated or aggregated;
containers stored by columns (Map, Multimap, ...). A table's container stores rows (a column
table is a property of the table, later); reading it gives rows without a transposition. The
spine is mixed, as in HTAP stores (SAP HANA's delta and main stores, SQL Server's delta
rowgroups): young small levels are rows, and the merge into a large level, which copies anyway,
turns it into columns.

**Conversion** is an operator the planner places where an input's format is not the one an
operator takes, as it places a sort before a merge join; the cost decides between converting
and reading through the slower access. Within one document it moves slots only, by `memcpy`: the
value table is shared. At run time a
batch past a size converts at its next merge; a row taken from a column batch is a one-tuple
`RowBlock`.

**Access is chosen when a plan is compiled**: reading a tuple's column is a closure (code, in
the JIT) for the batch's format; there is no switch per value. An environment holds values in
their physical form: an i64 or an f64 as it is, a variable-size value as a resolved pointer and
its hash (the input batches are sealed while the plan runs, so the pointers hold).

**References by ID.** A column of type `ref<Object>` holds a u64 ID resolved through a
directory `u64 → (document, object)`; Writ's `ExternalRef` Pod (arena 24 bits, object 32) is
such an ID, copied verbatim by `clone` and `compactify`. Facts that are objects (a CEP event, an
entity) stay documents, and a rule reads their fields by a functor; large shared values are not
copied by merges. A sealed batch lists the documents it refers to, and releases them when it is
released: lifetimes are counted per batch, not traced.

**Spilling to containers.** A large intermediate or result goes into Memoria's containers
(3.7), in one of two ways:

- **Dynamically**: an operator that accumulates (a result, a materialised CTE, a sort's run, a
  spine's upper level) has a memory budget (per operator and per statement, about 1 MB by
  default); past it, the sealed batch goes into a container and accumulation goes on. A hash
  table never spills (3.7): a build side past the budget turns the join into a merge join, both
  sides sorted into containers.
- **Statically**: when the estimates (C2) say an intermediate is large, the planner places the
  container's operator at once: an external sort, a materialisation into a container, a merge
  join.

  The container depends on what follows. A spill read once in order (a sort's runs, a result
  streamed out) keeps sealed batch images as they are, `byte[]` values of a multimap keyed by
  run and sequence (no conversion either way). An intermediate that is queried (looked up by
  key, read by ranges, DBSP's state that outlives a step) goes into a table of the default model
  (section 4) or a container ordered by its key, by C7's sorted batch insert. Spill containers
  live in a temporary store or branch dropped with the statement: no WAL, no commit.

**Order of work (Q3).** Both formats over Writ's types as they are (`ee/batch.hpp`, the
prototype of 5.4: rows a `TypedArray` of slots, columns a `TypedArray` each, a value table);
layouts of the catalog's datatypes with nulls; the access closures per format; Q2's `Store`
replaced by batches, spines and the batch index (the corpus is the check); spilling with C8,
C9. `RowBlock` as a Writ type of its own (a layout `stringify` and `check_image` read) is
Logos's, with W1–W4.

**Decided 2026-12-04.** (1) The formats are the engine's to choose: `Row`, or its own Writ
types; the aim is Writ, with Memoria's containers, for intermediate data, and Writ may change in
some respects by what this work finds (a change is proposed here, then made in Logos). (2)
`RowBlock` and the other types the engine needs are specified here first and moved to Logos
later, cross-platform. (3) The defaults wait for the measures: instructions per tuple on the
corpus (Q2's words, column batches, row batches), the cost of `compactify` in a merge, the
share of variable-size comparisons the hash decides; they are in 5.4.

### 5.4 Measures: Q2's words against batches

2026-12-04, `benchmarks/batch_bench` (build/release, callgrind instructions per tuple, n =
100,000 per side; times the best of 5 on a loaded machine, indicative). The tuples: `i64 a`,
`i64 b` uniform in `[0, n/4)`, a string `s` of 8..24 bytes from 2,000 distinct ones. Three
forms: Q2's `Store` (rows of words, strings interned for the program, hash buckets
`unordered_map<u64, vector<u32>>`), and the prototype batches of 5.3 (`ee/batch.hpp`) in rows
and in columns: a variable-size cell is its index in the batch's value table (`ObjectArray`,
each value once) and its 32-bit hash, so a batch's tuples are plain bytes; an open-addressing
index chains a column's rows.

| Operation | Store | Row batch | Column batch | Store ns | Rows ns | Columns ns |
|---|---|---|---|---|---|---|
| build: n tuples in (a batch sorted, consolidated, written) | 1,552 | 3,881 | 4,001 | 71 | 162 | 177 |
| scan: the sum of `b` | 5.0 | 5.0 | 1.0 | 0.4 | 0.3 | 0.1 |
| probe: `B.b = A.a, A.s = B.s`, index built included | 511 | 141 | 137 | 97 | 35 | 35 |
| merge: B into A (per tuple of B) | 314 | 593 | 604 | 45 | 93 | 103 |
| compactify a sealed batch | | 145 | 145 | | 6.1 | 5.0 |

Bytes: 24 per tuple in the Store's words (its hash slots and the program's symbols not
counted); 32.5 per tuple in either batch (24 of slots, 8 of weight, the value table).

What follows:

- **The probe is 3.6 times cheaper in batches**, and the layout is not why: the Store's
  buckets (a node map of vectors) are. A chained open-addressing index over a sealed batch is
  the engine's join index. Rows and columns probe alike at three narrow columns (141, 137).
- **Variable-size equality across batches is decided by the hash**: of 3,995,550 comparisons
  3,993,590 differed in the hash, and the 1,960 others were equal values: no false positive.
  Interning within a batch and a hash per cell take the place of the program-wide symbol table
  without its unbounded growth.
- **Columns scan 5 times cheaper** (the loop vectorises); rows and words alike.
- **A batch costs 2.5 times a Store to build**: the sort is 46% (an indirect sort through a
  generic per-column comparator), interning 21% (two hashes of each string: `std::hash` in the
  map and the cell's own), zeroing 5%. This is the price of sorted, consolidated batches (they
  give merges, ranges, merge joins and DBSP's consolidation); a comparator compiled for the
  layout (templates now, the JIT later), a radix sort of fixed-width keys, one hash per string
  are the remedies. Young levels that are only probed can stay unsorted (a hash-consolidated
  batch), sorted by the merge that makes them large.
- **A merge costs 296 instructions per tuple out**, near the Store's insert (314 per tuple in),
  of which zeroing is 22%.
- **`compactify` copies 4.5 instructions per byte** (about 5 GB/s); 45% of it is zeroing the
  destination before the copy overwrites it.

Findings on Writ, proposed for Logos (5.3, decided (1)):

- **W1. A bulk fill of `TypedArray`**: an append of n elements, or a size set after a write into
  the capacity; the prototype writes the `WArray` header's size itself (`batch.cpp`).
- **W2. Uninitialised allocation for regions written whole.** The arena zeroes every region it
  hands out; a copy that overwrites all of it (`compactify`, a batch written from a buffer) pays
  for it twice: 45% of `compactify`, 22% of a merge.
- **W3. A `Ref` cannot live in a byte array**: a self-relative reference moved by `memcpy`
  (`TypedArray<u8>`, `compactify` of plain arrays) breaks. The prototype's answer is the value
  table and an index per cell, which needs no change in Writ and interns within the batch; a
  `RowBlock` with `Ref` slots needs a layout `clone` knows. The value table is the default.
- **W4. Weights are optional**: under set semantics every weight is 1; a batch without a weight
  array (or with i32) saves a quarter of its bytes.

**Measured again with Logos 0.172.1** (2026-12-04; W1 and W2 done in Logos, ADR 0062 U21:
`TypedArray::create_from`, `extend_uninit`, an arena's uninitialised allocation; `clone` and
`compactify` copy a typed array with one `memcpy`). `batch.cpp` lost its `ArrayHead` and
writes a column in place, without a buffer. Instructions per tuple, callgrind, before → after:

| Operation | Row batch | Column batch |
|---|---|---|
| build | 3,881 → 3,689 (−5%) | 4,001 → 3,712 (−7%) |
| merge (per tuple of B) | 593 → 464 (−22%) | 604 → 454 (−25%) |
| compactify | 145 → 19.8 (−86%) | 145 → 41.1 (−72%) |

Times: compactify 6.1 → 1.3 ns a tuple (rows), 5.0 → 1.4 (columns); merge 93 → 81, 103 → 85.
Probe, scan and the Store are unchanged, as expected. compactify is now 79% `memcpy`, about
0.6 instructions a byte (it was 4.5): a copying collector at the speed of a copy. The build's
cost is what 5.4 said it is: the indirect sort is 49% of it, interning 13%; zeroing is gone
from it and from the merge. W3 (`RowBlock` with `Ref` slots) is not done: it waits for a
specification here and a decision (it pays only if a batch needs `Ref`s that the value table
does not give).

### 5.5 Datalog on the core

Status: accepted 2026-12-05 (the user's request: "переводи Datalog на новое ядро и пачки").
Q2's interpreter (5.2) has its own executor: closures over an environment of words, relations
in `Store`s (vectors of words, hash buckets in node maps), a program-wide symbol table. The
SQL executor of Q3 (6.1, 6.3) is the core: plans of relational operators over rows of
`Value`s, intermediates in Writ batches. This section puts Datalog on that core; Q2's
executor and `Store` go.

**What the core lacks.** A SQL statement runs a plan once over tables that do not change; a
hash join builds its table each run. A Datalog stratum runs its rules round after round over
relations that grow; Q2 reads an atom by its bound columns through an index kept across
rounds and caught up as the relation grows (an index nested-loop join), so a round costs its
delta, not its relations. Rebuilding a hash table of a relation each round would cost the
relation. The core gets three things:

- **A relation** (`Relation`): a set of tuples in a `Rows` (6.3), appended only, its own
  `RowSet` index deciding membership; indexes by column sets (a `RowIndex` each) made on the
  first lookup that needs them and caught up on each lookup. Rows are numbered in order of
  insertion, so a version of the relation is a prefix and a delta a range: no separate delta
  and "fresh" stores, no merge.
- **A lookup** (`PK::lookup`): for each input row, the key's values (expressions over the
  row) looked up in a relation's index, restricted to a range of row numbers; the matched
  row's needed columns appended to the input row (repeated variables checked). Two variants:
  a semi-join (the input row once if any row matches: an atom whose variables nothing else
  reads, `r(_, x)` with `x` bound) and an anti-join (the input row if none matches: a
  negation). The SQL planner will use it to read tables through their indexes.
- **Operators of a rule's body**: `extend` (computed columns appended: `x = expr`), `range`
  (`x = range(a, b[, s])`: a row per value), `apply` (a subquery per input row, its row
  appended: an aggregate's body, correlated by the variables it reads from the rule).

**Values.** A Soufflé kind is a type of the core: `number` is `bigint` (64 bits, as Q2),
`unsigned` is a new `ubigint` (compared unsigned; Datalog's only), `float` is `double
precision`, `symbol` is `text`. A symbol is its text in a batch's value table: no program-wide
symbol table, no unbounded growth (5.4). Functors keep Soufflé's semantics (wrapping
arithmetic, C division, `cat`, `substr`, `match`, `to_number`, ...): a `BK::dl` call with
its own evaluator, beside SQL's functions. A functor that fails (division by zero, a
malformed pattern, an unparsable number, an empty `min`) gives NULL, and a NULL drops the
tuple wherever it appears: Datalog has no NULLs, so the core's NULL is the failure Q2
signalled by `false`. Aggregates are `AggFn`s with Soufflé's semantics (`count` and `sum` of
nothing are 0; `min`, `max`, `mean` of nothing fail) and witnesses (`min`/`max`'s locals that
the head reads, taken from the row of the extremum).

**Rounds.** A stratum's relations have a mark per relation: rows below it are known to the
rules, rows from it on are a delta. The base rules run over the relations as they are (each
read limited to the rows present when the round starts); then, while a delta is not empty,
each rule runs once per atom of the stratum, that atom reading its delta `[mark, end)` and
the others `[0, end)`, and new tuples go to the end of their relations. Semi-naive as Q2's,
without copying a tuple between stores.

**Compilation.** A rule is compiled per variant into a left-deep plan: `one`, then the
literals in Q2's greedy order (the delta's atom first, then the atom with the most bound
columns; constraints and assignments as soon as their variables are bound; a negation when
its arguments are), the head's tuple inserted into its relation by the sink. A variable is a
column of the pipeline's row. An aggregate in an expression is hoisted into an `apply`
before the expression; its body is a plan that starts with the outer variables it reads
(taken from the correlation frame), so aggregates nest.

**Where it lives.** The core is in `dsl-engine/sql/lib` (the executor of Q3), so is the
Datalog runtime (`datalog_engine.cpp`, the class `sql::DatalogEngine`); `dsl-engine/ee`
keeps the IR and the analysis. D5's split (the core in `ee`) is a move of files, later.

**Measures** against Q2 (`benchmarks/datalog_bench`: transitive closures over numbers and
symbols, a join with a negation and aggregates per group) and the corpus' times are in 5.6.
Done 2026-12-05: Q2's interpreter and its store's use by Datalog are gone (the store stays
for `batch_bench`'s measures of 5.4).

### 5.6 Measures: Datalog on the core against Q2

Status: measured 2026-12-05, `build/release`, callgrind instructions of the run
(`benchmarks/datalog_bench`, the function `q_run`: compilation, evaluation, the output's
lines); the same programs and data for both.

| Program | Tuples | Q2 | the core | |
|---|---:|---:|---:|---:|
| `tc_chain` (600-chain) | 180,300 | 208.2 M | 275.1 M | +32% |
| `tc_random` (1000 nodes, 1400 edges) | 271,242 | 363.5 M | 503.9 M | +39% |
| `tc_symbols` (300-chain of names) | 45,150 | 52.4 M | 96.0 M | +83% |
| `emp` (50,000 facts, negation, aggregates) | 1,000 | 232.2 M | 199.4 M | −14% |

Soufflé's corpus (111 programs, `mdatalog --expect`): 16.4 s → 1.0 s, all equal. The
whole difference is `existential`, 15.7 s → 0.004 s: its atoms whose variables nothing reads
are semi-joins now, where Q2 enumerated their product. The others are within 2–4 ms of Q2,
the slowest `cprog4` (0.029 → 0.114 s) and `magic_factoring` (0.059 → 0.111 s).

What it says:

- **The recursion is dearer by a third.** Q2's closures moved words; the core moves
  `Value`s through `std::function` sinks, decodes a matched row's cells (`Rows::cell`) and
  hashes values one at a time for the dedup and the indexes. That is the interpreter's
  cost per value, the same in SQL (6.4), and what Q4's compiled pipelines remove: the
  numbers above are Q4's baseline for Datalog.
- **Symbols cost more than numbers** (+83%): a symbol is its text in each batch (no
  program-wide table), so the dedup hashes and compares bytes where Q2 compared ids. The
  price of having no unbounded symbol table (5.4); a batch's interning keeps the bytes once.
- **Two defects found by measuring**, fixed: the value table's string hash mixed the last
  word only by a multiplication, so short texts that differ in their high bytes
  (`node17`, `node18`) took the same slot and the probe turned into a run of `memcmp`
  (`tc_symbols` 242 M → 96 M); and a fact was compiled as a rule, a plan per fact (`emp`
  556 M → 199 M): a rule without a body and with constants in the head is inserted as it is.

## 6. The parser and the binder

The parser is a separate component, our own (D1): a PEG grammar generated into C++ by Logos's
`peg_gen_cpp` (the toolchain the reactor already uses), over PostgreSQL's grammar as the
reference, the subset growing by stages; an extension is a rule added to the grammar. Its output is our AST, close to PostgreSQL's parse tree in shape (a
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

### 6.1 Stage Q3: decisions

Status: draft, 2026-12-04 (taken autonomously within the accepted design; to be reviewed).

**The subset.** Statements: `CREATE TABLE [IF NOT EXISTS]` (columns with a type, `NOT NULL`,
`PRIMARY KEY`, `UNIQUE`, `DEFAULT`; table constraints `PRIMARY KEY (...)`, `UNIQUE (...)`),
`DROP TABLE [IF EXISTS]`, `CREATE [UNIQUE] INDEX`, `DROP INDEX`, `CREATE VIEW`, `DROP VIEW`,
`INSERT ... VALUES | query`, `UPDATE ... SET ... [WHERE]`, `DELETE ... [WHERE]`, `BEGIN`,
`COMMIT`, `ROLLBACK`, and queries: `WITH [RECURSIVE]`, `SELECT [DISTINCT]`, `FROM` (tables,
subqueries, `[INNER] JOIN ... ON | USING`, `CROSS JOIN`, commas), `WHERE`, `GROUP BY`,
`HAVING`, `UNION`/`INTERSECT`/`EXCEPT [ALL]`, `ORDER BY ... [ASC|DESC] [NULLS FIRST|LAST]`,
`LIMIT`, `OFFSET`, `VALUES`. Expressions: PostgreSQL's operators and precedence, three-valued
logic, `IS [NOT] NULL`, `IS [NOT] DISTINCT FROM`, `BETWEEN`, `[NOT] IN` (a list or a query),
`[NOT] LIKE`, `EXISTS`, scalar subqueries (correlated ones too), `CASE`, `CAST` and `::`,
`COALESCE`, `NULLIF`, the aggregates `count`, `sum`, `avg`, `min`, `max` (with `DISTINCT`), and
the scalar functions the corpus needs (`abs`, `length`, `lower`, `upper`, `substr`, ...).
Outer joins, window functions and decorrelation stay Q6's.

**Types.** `boolean`, `smallint`, `integer`, `bigint` (checked for overflow at their widths,
as PostgreSQL), `real`, `double precision`, `numeric` (a decimal: a 128-bit coefficient and a
scale, PostgreSQL's rules for the scale of each operation and its text; out of range is an
error, not a wrong digit), `text`, `varchar(n)`, `char(n)`; an untyped literal is `unknown`
until the binder resolves it, as PostgreSQL. A type maps to a datatype of the catalog for
storage (`BigInt`, `Double`, `Varchar`, `Boolean`, `Decimal`).

**Storage, the default model (section 4) as it can be today.** A table is a heap:
`Map<BigInt, WritDoc>`, a hidden row id to a `Row` document (3.6, Q1's `RowBuilder`). An
index (a primary key and a `UNIQUE` among them) is a `Set<WritKey>` of `WritTuple` keys
`[v1, ..., vn, rowid]`, of any number of columns (12.1, C10 and C14; a `Multimap<WritKey,
UBigInt>` of one column until 2026-12-05); uniqueness is checked on write. The catalog is a
`Map<WritKey, WritDoc>` of Varchar keys (`Map<Varchar, WritDoc>` is not an instance of the
profile): an object's name to its SQL text and its container's number, read back by parsing,
as SQLite's `sqlite_schema`. A statement
outside a transaction is a branch committed at its end; `BEGIN` opens one branch for the
transaction, `ROLLBACK` drops it. The store is Memoria's memory store; the engine takes any
store of the profile.

**Execution.** The binder produces a plan of relational operators over Z-sets (a Datalog
rule's body is a join with filters and a projection, so the core of section 5 and this plan
are one algebra; the Datalog front end moves onto it after Q3). The interpreter runs a plan as
push-based pipelines of closures (7) into sinks; intermediates are to be the batches of 5.3,
as Writ documents (in Q3 they are rows of values in memory; "State of Q3"). A correlated subquery is evaluated per outer row (apply), with its result
cached by the values of its outer references; decorrelation into joins is Q6's optimisation,
not a semantics.

**API.** `Database::open(store)`, `Database::prepare(sql) -> Statement`, `bind(i, value)`,
`step() -> row | done`, `column(i)`, `reset()`, `exec(sql)`; errors as `Expected` with
PostgreSQL's SQLSTATE and its message where one is defined.

**Tests.** sqllogictest's format, our runner (`sqllogictest` tool): a subset of SQLite's corpus
(`select1`-`select5`, `index/*` as the subset allows), copied into `tests/sql/slt` with the
queries the subset does not cover listed, not deleted. The PostgreSQL differential: the same
files run in a private PostgreSQL server (`initdb` in a temporary directory, a Unix socket) by
`tests/sql/pg-oracle.sh`, whose results are committed as expectations; CTest compares the
engine's against them without a server, and the script reruns the oracle when a file changes.

### 6.2 State of Q3

Status: 2026-12-04. Done as 6.1 says, with the differences below.

**The corpus.** `tests/sql/slt` (README there): SQLite's `select1`–`select5` (10 706 records)
and one file of each kind of `test/index` (between, commute, delete, in, orderby,
orderby_nosort, random, view; 60 756 records), with PostgreSQL 18.7's outcomes written by
`tests/sql/pg-oracle.sh`, and `features.test` (109 records: outer joins, recursive CTEs,
INTERSECT/EXCEPT [ALL], DISTINCT ON, transactions, NULLs, the texts of numeric and float, the
errors). All green; no record of the subset is excluded. PostgreSQL's outcomes equal SQLite's
except on 30 records (a view that another reads is not dropped, 2BP01). The corpus runs in
about 40 s in `build/dev`. `tests/unit/sql_test.cpp`: the API, the parser, numeric and the
values, transactions, and the errors' messages with their SQLSTATEs.

**The pieces.** `dsl-engine/sql`: `grammars/sql.peg` (peg_gen_cpp, keywords without case),
`ast.hpp`, `types`, `numeric` (a 128-bit coefficient and a scale, PostgreSQL's scales of
division, its rounding), `value` (PostgreSQL's input and output functions and casts),
`lib/binder.cpp`, `lib/eval.cpp`, `lib/exec.cpp`, `lib/storage.cpp`, `lib/database.cpp`,
`database.hpp` (the API). Tools: `msql` (a shell), `sqllogictest` (the runner, and with
libpq the oracle).

**The binder.** A name not in its query's scope is looked up outward and becomes a
correlation: an expression of the enclosing scope that the subquery reads from its frame; a
subquery's result is cached by its frame's values, an uncorrelated one computed once. The
inner joins and the WHERE are one pool of conjuncts over units (a table, a subquery, an outer
join): units are joined greedily, each by the equalities between it and what is joined (hash
keys), each conjunct applied as soon as its slots are there. Grouping matches the select
list's expressions against the groups by a canonical key, as PostgreSQL's
`check_ungrouped_columns`. ORDER BY takes an output column's number or name, or an
expression carried as a hidden column.

**Differences from 6.1 and PostgreSQL**, each a later step's:

- A query's rows are produced on its first `step` and handed out one by one. (Q3 kept the
  intermediates as rows of `Value`s in C++ vectors; they are Writ batches since 6.3.)
- The Datalog front end still runs on Q2's interpreter.
- A failed statement inside `BEGIN` does not undo its own changes and does not abort the
  transaction: it needs a savepoint (C12).
- UPDATE checks unique keys against the state after the statement, not row by row
  (PostgreSQL can fail `UPDATE t SET k = k + 1` midway; we do not).
- An index is maintained on every write, and used for unique checks; the planner does not
  read through indexes yet (a point lookup by a key of an index is the first use).
- numeric is stored as its text (C11); an index of a numeric column orders by that text, so
  it serves equality only.
- Not in the subset: ALTER, window functions, LATERAL, `ANY`/`ALL` of subqueries, row
  values, date and time types, `ORDER BY`/`LIMIT` on VALUES.

**Measures** (`build/dev`, -O2 with the packed checks on; `msql`): an INSERT of 100 000 rows
of four columns from a recursive CTE, with a primary key, takes 2.2 s, about 22 µs a row:
the row's document, its upsert into the heap, the key's lookup and its upsert into the index,
each a descent (C14, C15); a scan with a count of the 100 000 rows, a hash join of two such
tables, a grouping into 100 groups each take 0.1–0.2 s. The memory store kept every
statement's snapshot (513 MB for the 10 000-row view file); the engine now drops the master
before the one it commits (62 MB, C13).

### 6.3 The SQL executor's intermediates as batches

Status: done 2026-12-05 (the user's request of 2026-12-04: "переводи промежуточные данные SQL
на Writ-пачки"); it makes 5.3 concrete for SQL. Q3 kept every intermediate as `std::vector<Value>`
rows in C++ containers: a vector a row, a hash node a row, a copy of every scanned string
into the statement's `TextPool`. This section moves them into Writ documents.

**What is an intermediate.** Every place where the executor keeps rows longer than a call of
a sink: the build side of a hash join; the groups of an aggregate and a `DISTINCT`
aggregate's seen values; a sort's input; the seen rows of `DISTINCT`, `UNION` and recursion;
the right side of `INTERSECT`/`EXCEPT`; a recursive CTE's work tables; a subquery's results
and its cache keys; the rows a DML statement reads before it writes; a query's result for
`step`. A row that only passes through (a scan into a filter into a projection into a
count) is not kept and is not copied.

**The layout.** A plan's column types give a `RowLayout`: a row is a run of 64-bit words, the
null bitmap first (a word per 64 columns), then a slot per column: one word for `boolean`,
the integers, the floats (an `f64`), and the strings; three for `numeric` (the coefficient's
two halves and the scale). A string's slot is its index in the batch's value table (below,
"Strings"). Every type is fixed-width in the row: a row is copied and read without a branch
on its contents beyond the strings.

**A batch** is a Writ document: an `ObjectArray` root of the row words (`TypedArray<u64>`,
`rows × stride`) and the value table (`ObjectArray` of `ArenaString`s, each string once in
its batch). A batch holds a fixed number of rows, a power of two chosen so that its words are
about 64 KB. The first batch of a materialization starts at 16 rows and grows (a work
table of a row, a subquery's few values must not cost 64 KB of zeroed words); the next ones
are made whole, so they are never reallocated and their arenas keep no dead copies. The
documents are pooled (`make_pooled_doc`): a warm thread makes a batch without `malloc`. Writ objects never move, so a string's view stays valid as
long as its batch: decoding a row into `Value`s copies no bytes.

**`Rows`, the spine.** A materialization is a sequence of batches of one layout: `append`
(a row of `Value`s in, its number out), `decode(i)` into a `Value` buffer, `cell(i, c)`. A row
number is the batch's number and the row within it (a shift and a mask); `drop_before(i)`
releases the whole batches below row i, numbers kept, so a `Rows` is also a queue. A
recursive CTE is one such log: an iteration reads the rows the previous one appended and
appends after them, the batches read are released (a `Rows` an iteration cost a document an
iteration: 5 times slower on a one-row work table). No merges: SQL's
intermediates are bags, built once and read; DBSP's spine with consolidation (5.3) is the
incremental mode's, Q5.

**Hash indexes.** `RowIndex`: open addressing over row numbers, chained, with the row's
64-bit hash kept per row (a probe compares hashes before it decodes a cell); it grows by
rehashing. A join's build side, groups, seen sets and subquery results are a `Rows` and a
`RowIndex`; an equality is `same()` on the decoded cells, the hash checked first.

**Scans stream.** A query's scan hands each row to its consumer with views into the row's
document, valid during the call; whatever keeps a row copies it into a batch (a min or max
string of an aggregate, a subquery's scalar into the statement's pool). A DML statement's
scan materializes into `Rows` first (it writes to the table it reads).

**Columns** stay the format of 5.3's large levels and the JIT's vectorised pipelines; this
interpreter goes a row at a time, so its intermediates are rows.

**Strings.** A string column's slot is the string's index in its batch's value table.
Interning (each string once a batch) is on while it pays: a batch whose first 512 lookups
find fewer than 1 in 8 strings already there stores the rest as they come (a sort of
distinct names pays 9% of its instructions for an interning that saves nothing). Equality
and order go through the cells' values (`same`, `compare`); a sort compares the slots of
integers and the bytes of strings without making `Value`s.

**Keys that are columns.** A sort's key, or a join's right key, that is a column of the row
is read from it; only the computed ones are appended after the row's columns.

### 6.4 Measures: Q3's rows against batches

2026-12-05, `benchmarks/sql_bench` (build/release, Writ 0.172.1; n = 100,000 rows in each of
`a(id, g, v, s)` and `b(id, w)`). Callgrind instructions a row of `a` inside the query's
steps (`--toggle-collect=*q_run*`), before (Q3's rows of `Value`s in C++ containers, scans
copying every string into the statement's pool) and after (6.3); peak RSS of the whole run
(the tables, then every query five times).

| Query | Before | After | |
|---|---|---|---|
| scan: `count(*)` | 2,569 | 1,919 | −25% |
| filter: `LIKE 'row9%'` | 3,044 | 2,398 | −21% |
| hash join, a filter on the build side | 7,378 | 4,618 | −37% |
| group by `g`: count, sum, max of a string | 3,095 | 2,418 | −22% |
| sort by a string, LIMIT 10 | 4,853 | 4,060 | −16% |
| DISTINCT of an expression | 3,839 | 2,682 | −30% |
| EXCEPT ALL | 5,760 | 3,976 | −31% |
| recursive CTE, 100,000 iterations of a row | 2,871 | 2,638 | −8% |
| `IN` of a subquery | 5,262 | 4,097 | −22% |
| 100,000 rows stepped out (two columns) | 3,177 | 2,665 | −16% |

Peak RSS: 117 MB → 70 MB. The times move alike (scan 230 → 150 ns a row, join 793 → 445),
on a loaded machine.

What follows:

- **The gain is the streaming scan and the end of a node per row**: a scan copied each row
  into a vector and each string into the pool; a hash table of `Row`s made a node, a vector
  and its values per entry. Batches are a few documents for 100,000 rows.
- **A scan is now a third `malloc`**: `WritCtr::over_bytes` per row document (C16).
- **A document is not free**: a materialization that lives an iteration (a recursive CTE's
  work table as a `Rows` of its own) made a document an iteration and was 5 times slower
  (939 ns a row against 189); a log with a window and `drop_before` is the shape. Writ has
  no way to reset an array or an arena for reuse; a `TypedArray` that can shrink to 0 would
  let a batch be reused in place.
- **The comparator decides a sort**: a comparator that made two `Value`s per comparison cost
  more than the copies the batches saved (5,527); slots compared in place, 4,060.

### 6.5 Stage Q6: decisions

Status: accepted 2026-12-05 (the user: "делай подряд Q4–Q6, решения принимай сам").

**R1. Window functions** as PostgreSQL's: `row_number`, `rank`, `dense_rank`, `percent_rank`,
`cume_dist`, `ntile`, `lag`, `lead`, `first_value`, `last_value`, `nth_value`, and the
aggregates over a window; `PARTITION BY`, `ORDER BY`, frames `ROWS`, `RANGE` (offsets on a
numeric order key) and `GROUPS`, the default frame PostgreSQL's (`RANGE UNBOUNDED PRECEDING`
to the current row's last peer with an order, the partition without). The binder collects the
calls of the select list, ORDER BY and DISTINCT ON (a `BK::window` each, an error elsewhere
with PostgreSQL's message), binds their arguments in the query's scope (aggregates there are
the grouping's: `sum(sum(x)) OVER ()`), and a `PK::window` node above the grouping and HAVING
appends a column per call. The node materializes its input, sorts the rows' numbers by each
call's partition and order (keys and arguments evaluated once, beside the rows), and walks
the partitions: a running state for frames from the partition's start (the frame's end only
grows), a fresh one per row otherwise. Not done: `EXCLUDE`, named windows (`WINDOW w AS`),
`FILTER` on a window aggregate.

**R2. Aggregates' `FILTER (WHERE ...)`**: the rows the condition is not true for are not
accumulated (datascope's queries use it).

**R3. External relations.** A relation of the table model (3.2, `tables::Relation`: a schema,
access patterns, `open(pattern, bindings)`) is attached to a database by name
(`Database::attach`) and read by queries as a table: no writes, no indexes of ours. The binder
chooses its access pattern: equalities of its columns to what does not depend on the FROM's
row (constants, parameters, outer references) are bindings of the open (the cheapest pattern
they cover, by the pattern's cost); when the relation is joined after units that its pattern's
columns equal, the join is a nested loop that opens the relation per left row with those
values (`PK::bind_join`; SQLite's `xBestIndex` did this for datascope). The equalities stay as
filters too (a binding of NULL is `IS NULL` in the table model). Cells convert by the column's
type: integers to `bigint`, reals to `double precision`, strings and identifiers to `text`,
bytes to `bytea`.

**R4. datascope on the engine.** datascope's `Database` (run, stream, the statement's
completeness, the catalog) is the engine's with the introspection relations attached (R3); the
SQLite adapter (`introspect/sqlite`) stays as a library for whoever wants it, datascope does not
link it. The dialect is PostgreSQL's: datascope's queries were the common subset but for
booleans (a comparison's value is `true`, which datascope prints as 1, as before) and
SQLite's functions (`printf`, `ifnull`, `group_concat`), which are not datascope's contract.
`EXPLAIN QUERY PLAN` is replaced by the engine's `EXPLAIN` (the plan's tree with the chosen
access patterns).

**R5. Types**: `bytea` (R3), `date`, `time`, `timestamp`, `timestamptz` (UTC only: no time
zones database), `interval`, with PostgreSQL's input and output (ISO), comparisons, the
arithmetic of dates, times and intervals, `extract`/`date_part`, `date_trunc`, `now()`,
`current_date`, `current_timestamp` (the statement's start, as PostgreSQL's).

**R6. More SQL**: `LATERAL` (a `PK::apply`, which Q3 has for correlated table expressions),
`ANY`/`ALL`/`SOME` of subqueries and arrays-free lists, row values (`(a, b) = (c, d)`,
`(a, b) IN (SELECT ...)`, `(a, b) < (c, d)`), and the functions of PostgreSQL that the corpus
and datascope reach (strings: `concat`, `concat_ws`, `split_part`, `left`, `right`, `repeat`,
`reverse`, `starts_with`, `strpos`, `lpad`, `rpad`, `ltrim`, `rtrim`, `btrim`, `initcap`,
`md5`, `to_hex`; numbers: `div`, `mod`, `power`, `sqrt`, `exp`, `ln`, `log`, `trunc`,
`sign`, `pi`, `greatest`, `least`; aggregates: `string_agg`, `bool_and`, `bool_or`, `every`,
`stddev`, `variance`), each with a record in `tests/sql/slt/q6.test` from PostgreSQL.

**R7. Correlated subqueries** stay evaluated per distinct frame, cached (6.2); decorrelation
into joins is an optimisation for when a measure asks for it.

**State** (2026-12-05): R1, R2 done (`tests/sql/slt/q6.test`); R3 done
(`Database::attach`, `PK::external`, `PK::bind_join`, `tests/unit/sql_test.cpp` "external
relations": a recursive walk to the root opens `tnodes` by `{id}` per step and never scans);
R4 done: datascope's tests pass on the engine, their goldens changed only in the dialect's name
and an error's text (`relation "missing" does not exist`); `CREATE TEMP TABLE` is taken
(every table is the session's). Bytes are read as their hex text until `bytea` (R5).
R6 done: the functions above (`concat` takes any value as its output's text, `true` is `t`),
the aggregates with `ORDER BY` inside the call (`string_agg(x, ',' ORDER BY y)`: the rows kept
per aggregate, sorted after the input, then accumulated); variances of floats by
Youngs-Cramer as PostgreSQL's `float8_accum`, of integers and numerics exactly
(`(N*Sxx - Sx^2) / (N*(N-1))` in numeric, the root at the quotient's scale, rounded);
`op ANY|SOME|ALL (subquery)` (`= ANY` is `IN`, `<> ALL` is `NOT IN`, the others compare with
each value, three-valued); row values compared item by item (`=` an AND, `<>` an OR, an order
lexicographic, as PostgreSQL's rewrite) and in `IN (list)` and `IN (SELECT a, b ...)` (rows
with NULLs kept aside: three-valued equality of rows); `LATERAL` subqueries as units of the
FROM joined per row of what they refer to (`PK::lateral`, inner or left; never a hash join;
RIGHT and FULL refused as PostgreSQL's). A row value as a result (`SELECT (1, 2)`, type
`record`) is not taken.
R5 done (`memoria/sql/datetime.hpp`, `tests/sql/slt/datetime.test`, 64 records from
PostgreSQL with `TimeZone=UTC`, `DateStyle=ISO`, which `pg-oracle.sh` now sets): a date is
days from 2000-01-01, a time and a timestamp microseconds (an int64 in `Value::i`, rows'
integer cells, tables' `BigInt` columns and index keys); an interval is months, days and
microseconds (`Value::iv` over a numeric's coefficient: rows keep it as a numeric's cells;
tables as text, its index key the span in fixed-width digits, so `'1 mon' = '30 days'` is one
key as PostgreSQL's equality); bytea is its bytes (tables: the hex text). Input as
PostgreSQL's ISO forms (`T`, zones `Z`/`±hh[:mm]`, `BC`, `epoch`; intervals in `postgres`
words with fractions spilled as PostgreSQL's, `h:m:s`, `ago`, ISO 8601 `P...`), output as its
ISO and `postgres` styles; `timestamp(p)`, `time(p)`, `interval(p)` round. Operators: date ±
integer, date − date, timestamp ± interval (months, then days, then time; the day clamped to
the month's end), timestamp − timestamp (`justify_hours`), date + time, time ± interval,
interval ± * / ; date < timestamp < timestamptz in comparisons; `timestamp + unknown` is an
interval and `date + unknown` not unique, as PostgreSQL's resolution. Functions: `extract`
(numeric, PostgreSQL 14's scales), `date_part` (float8), `date_trunc`, `now()` and the
niladic `current_date`, `current_timestamp`, `localtimestamp` (the statement's first call),
`make_date`, `make_time`, `make_timestamp(tz)`, `to_timestamp`, `age`, `justify_*`;
`encode`/`decode` (hex, base64, escape), `get_byte`, `length`/`octet_length`/`md5` of bytes,
`||`. Not taken: time zones other than UTC, `timetz`, infinite intervals, `to_char`, the interval
field qualifiers (`INTERVAL '1' DAY`). External relations' `any` columns stay text (bytes
there print as bytea's `\x...`); the catalog's temporal datatypes are not mapped yet (C18).

Infinite dates and timestamps (2026-12-06, V4 of docs/sql-testing-plan.md): `infinity` and
`-infinity` of `date`, `timestamp`, `timestamptz` as PostgreSQL's: the type's extremes
(`INT32_MIN`/`INT32_MAX` days, `INT64_MIN`/`INT64_MAX` microseconds), so ordering, hashing and
the binary protocol need nothing (PostgreSQL sends the same numbers; asyncpg writes `date.min`
as `-infinity`). The rules are PostgreSQL's: `±` an interval or days keeps an infinite value,
casts between the three keep it (to `time`: NULL), `date_trunc` keeps it, `to_timestamp(±inf)`
makes it; a difference with one (`date - date`, `timestamp - timestamp`, `age`) is an error
22008 (PostgreSQL 17 gives an infinite interval; intervals stay finite here); `extract` of
`epoch`, `julian`, `year`, `decade`, `century`, `millennium`, `isoyear` is `±Infinity` from
`date_part` and an error from `extract` (numeric has no infinity), of another field NULL;
`generate_series` refuses an infinite start or stop. The catalog's representation (C18, from
1970) keeps the two values as they are. A binary value outside the type's range is refused
(22008), as PostgreSQL's `date_recv`/`timestamp_recv`.

### 6.6 DML and DDL as PostgreSQL's (2026-12-05)

Status: accepted (stage C, by the standing instruction to decide); the items below are
done (tests `returning`, `on_conflict`, `check_constraints`, `truncate`, `sql_forms`, all
with PostgreSQL's results). On the way: `INSERT` without a column list takes the first N
columns (N the rows' width) as PostgreSQL's; and the Datalog parser's `OpRhs` is now
`DlOpRhs` (two classes of one name in `memoria::sql` broke the unit tests, which link both
parsers: an ODR violation).

A probe of common statements found the writes' surface short of what an SQLite-like
engine is used for. Each item takes PostgreSQL's semantics and error codes, and its tests
carry PostgreSQL's results (`pg-oracle.sh`).

- **RETURNING** (`INSERT`, `UPDATE`, `DELETE`): the statement's result rows. The list binds
  over the target table as written (its alias; `*` and `t.*` expand to its columns); the
  rows are the new rows of `INSERT` and `UPDATE`, the old rows of `DELETE`, the inserted or
  updated rows of `ON CONFLICT`. A DML statement binds at its run, so its columns are known
  after the first `step` (as before, its `changes`).
- **INSERT ... ON CONFLICT** `[(cols) | ON CONSTRAINT name] DO NOTHING | DO UPDATE SET ...
  [WHERE ...]`. The arbiters: the unique key whose columns are the set given, the named
  one, or (`DO NOTHING` without a target) every key; none matching is 42P10, `DO UPDATE`
  without a target 42601. The proposed rows go one at a time against the table's state
  (the rows of the statement written before them included): a conflict on an arbiter
  skips the row or updates the row in the way; a conflict on another key is 23505. `SET`
  and `WHERE` see the row in the way (the table's name or alias) and the proposed one
  (`excluded`). A row inserted or updated by the statement met again is 21000 ("cannot
  affect row a second time"). The NOT NULL and CHECK constraints of the proposed row come
  first, as PostgreSQL's `ExecConstraints` before the speculative insertion. A key without
  an index (C10) is looked up in a set of the table's keys with their row ids, kept as the
  statement writes.
- **CHECK** constraints, of a column and of a table (`CONSTRAINT name CHECK (...)` or
  unnamed: `<table>_<column>_check`, `<table>_check`, numbered when taken): bound over the
  table's row when the table is created (no subqueries, aggregates or window functions:
  0A000, 42803, 42P20), evaluated on each new row of `INSERT` and `UPDATE` after NOT NULL; a
  false result is 23514, NULL passes. The catalog keeps them in the `CREATE TABLE` text.
- **TRUNCATE** `[TABLE] t [, ...]`: every row removed (`changes` 0, as PostgreSQL's
  command tag), the indexes emptied; transactional as any write (a store branch).
- Small forms of the grammar: `FETCH FIRST|NEXT [n] ROW|ROWS ONLY` (= `LIMIT`, `OFFSET n
  ROWS`), `substring(s FROM a [FOR b])`, `position(a IN s)`, `trim([LEADING|TRAILING|BOTH]
  [chars] FROM s)`, and the POSIX regular expressions `~ ~* !~ !~*` (std::regex ECMAScript
  as the approximation of PostgreSQL's ARE; the tests stay in the common subset).

Next, by their own design: `ALTER TABLE` (`ADD`/`DROP`/`RENAME COLUMN`, `RENAME TO`: a
row's Writ document is positional, so `DROP COLUMN` rewrites the heap or keeps a dropped
slot as PostgreSQL's `attisdropped`), sequences with `serial`/identity columns (a
sequence's value outside transactions as PostgreSQL's: a store entry written past the
branch), `REFERENCES` (foreign keys), `array_agg` and arrays (Writ arrays as values).

### 6.7 The parsers' output as Writ TOM: one grammar for Memoria and Logos (2026-12-05)

Status: accepted (the user's request, 2026-12-05: "the parser returns its AST as Writ TOM,
as Logos's does, so that both systems can use one grammar"); done for `sql.peg` and
`datalog.peg` (Logos 0.176.0, peg_gen_cpp cff61e75b).

**Before.** `sql.peg` was generated in peg_gen's value mode: its actions were C++ calling
the parser's state (`SqlState`), which built `ast::Stmt` directly. Such a grammar is
Memoria's alone: Logos's generator (peg_gen_logos) cannot read C++ actions, and a grammar
with them is not a description of the language but a program over one engine's AST.

**Decision.** `sql.peg` and `datalog.peg` are written in peg_gen's AST mode, in the
numeric dialect of `logos.peg`: `%fields` (keys of a node, 0..51 of a `TinyObjectMap`) and
`%nodes` (node codes), actions of the form `=> { CODE: SELECT, WHERE: $5 }` with no target
language in them. The generated parser returns a `logos::writ::Writ` document whose nodes
are tiny object maps: `CODE` (also the map's `schema_type_code`, `schema::ast(code)`),
the fields the action names, `SRC_LINE`, and `SRC_SPAN` (key 51, the node's first byte
offset `<< 23 |` its length, stamped by peg_gen). A token captured is an interned string of
its text as written (`SELECT`, `'it''s'`, `"Name"`), a repetition an array, an absent
option null. The grammar is the whole contract of the syntax: the same file generates the
C++ parser here and a Logos parser there, and the same tree comes out of both (peg_gen's
oracles check this byte for byte for `logos.peg`).

The grammar keeps syntax only. What the old actions did beyond building nodes is
semantics, and moves to a reader on the engine's side, `lower_sql` (`lib/sql_lower.cpp`):
TOM → `ast::Stmt`. It:

- spells names (an unquoted one in lower case, a quoted one unquoted with `""` as `"`)
  and literals (a string's quotes and `''` removed; booleans; a number's text kept);
- numbers `?` parameters by their place in the script;
- folds `-` before a number into the literal, as PostgreSQL's;
- reads SQL's call forms: `substring(s FROM a FOR b)` as `substring(s, a, b)`,
  `position(a IN s)` as `strpos(s, a)`, `trim(LEADING c FROM s)` as `ltrim(s, c)`,
  `current_date` and its kin as calls;
- gathers a table's constraints in their order: keys (the primary first), a `CONSTRAINT
  name` naming the constraint after it, CHECKs;
- makes a parenthesised query with its own `ORDER BY`/`LIMIT`/`WITH` a subquery of a new
  block when clauses are added outside;
- cuts each statement's text out of the script by its `SRC_SPAN` (the catalog keeps a
  table's `CREATE TABLE` text and parses it again on load).

The binder is unchanged: it reads `ast::Stmt` as before. Reading TOM in the binder itself
would drop one tree, but the binder is 3.7k lines over `ast::`, and the lowering is one
linear walk. Measures decide later whether that is worth it.

**The tree's shape** is written in `sql.peg` (`%nodes`, each with a comment on its fields)
and emitted by peg_gen as constants in the parser's header (`sql_grammar::sql_ast`,
`datalog_grammar::datalog_ast`, `logos::NamedCode`). Its rules:
the operators keep their tokens' text (`OP` of `BINOP` is `+`, `OR`, `!=` as written; the
reader normalises); one node code per construct, not per spelling (`IS` carries `NULL`,
`TRUE`, `FALSE` or `DISTINCT` in `OP`). A list is either a `LIST` node (`ITEMS`) or a
repetition's array.

**Requirement L1 to Logos** (sent to the Logos session, 2026-12-05). peg_gen_cpp's AST mode
lexes only the token shapes it knows (an identifier, a Rust number, a Rust string,
comments, ...): it refuses the rest, so SQL's tokens (keywords without case
`/[sS][eE][lL][eE][cC][tT]/`, `'...'` with `''`, `"..."`, `$1`, `--` comments) cannot be
generated in it. Value mode already has a general lexer, one DFA over all tokens
(`lexer_dfa.cpp`). L1: the DFA lexer in AST mode too, the rest of AST mode as it is; the
same in peg_gen_logos for Logos to use the grammar. Done in peg_gen_cpp (cff61e75b) as an
explicit `%meta lexer: "dfa"`: the longest match wins, at equal length a literal beats a
pattern and an earlier pattern a later one (so `select` in any case is `KW_SELECT`,
`select1` an `IDENT`; Datalog's `lor` a keyword, `lorry` an `IDENT`).

**Datalog.** `datalog.peg` is converted the same way; its reader is in `lib/datalog.cpp`
(`Reader`: items into `DatalogState`, a body's disjunctions split into rules, DNF). The
old grammar told Soufflé's operator words (`lor`, `band`, `match`, `count`, ...) from
names in C++ checks; now they are keyword tokens, as in Soufflé's own lexer (none of the
Soufflé test corpus uses one as a name).

**Costs.** The parse builds a Writ tree and then the `ast::` tree; the old one built only
the latter. The parse is not on the hot path of a prepared statement (`sql_bench`'s
probes count `q_run` only). Measured on a probe outside the tree (`build/release` flags,
callgrind, `--toggle-collect` on the call of `parse_sql`/`parse_datalog`, 20 parses):
the old parser built from 2195d23d1 against the new one. The corpus: 23 SQL statements
of 1,698 bytes (DDL, DML with `ON CONFLICT`/`RETURNING`, `sql_bench`'s queries, windows,
`CASE`, SQL's call forms, `LATERAL`); Soufflé's `magic_turing1.dl` (3,741 bytes).

| parse, 20 times | before (value mode) | after (TOM + reader) |
|---|---|---|
| SQL corpus | 29,467,901 | 31,186,765 (+6%) |
| Datalog `magic_turing1.dl` | 73,561,201 | 36,743,495 (−50%) |
| SQL, nesting 72 deep (5 statements), one parse | 4,734,542 | 4,281,604 (−10%) |

The DFA lexer of AST mode is cheaper than value mode's (the old SQL parse spent 41% in
`lex_one_raw`); the reader of the tree costs about as much as that saves. `%memo` is
chosen by measure: each memoised rule is a table of `MemoCell`s as long as the source,
filled in the parser's constructor. All 15 rules of the first version cost +26% on the
corpus (the constructor alone 15%); none costs +7% and grows faster than linearly with
nesting (`(SELECT (SELECT ...))`, `((...))`); `{ query expr primary name }` is linear
and the cheapest. Datalog: `{ expr atom }`.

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

### 8.2 Stage Q5: decisions

Status: accepted 2026-12-05 (the user: "делай подряд Q4–Q6, решения принимай сам").

- **I1. Z-sets at the boundary, sets inside.** A Datalog relation stays a set (Soufflé's
  semantics). A step's input is a Z-set per input relation (a tuple with +1 is inserted,
  with −1 deleted; an insertion of a present tuple or a deletion of an absent one is no
  change); a step's output is a Z-set per relation: the tuples that appeared (+1) and
  disappeared (−1). `batch(D ⊕ Δ) == incremental(batch(D), Δ)` for every relation (I5).
- **I2. Rows are never moved, deletions are tombstones.** A relation keeps its append-only
  rows (5.5); a row has an alive bit, and during a step a second bit, its membership after
  the step: a read of the old state sees the first, of the new state the second. A deleted
  tuple inserted again is its old row revived. A step's delta of a relation is the list of
  rows whose two bits differ. Compaction (rows rebuilt without the dead) is for later, when
  the dead are more than the live.
- **I3. Three ways per stratum**, chosen per step by what changed below it:
  - *Counting* for a stratum without recursion (Gupta–Mumick): a derived tuple keeps the
    number of its derivations; a rule's delta is the sum, over each body literal whose
    relation changed, of the term with that literal read from the delta (its weight; a
    negated literal's weight negated), the literals before it from the new state and those
    after it from the old (DBSP's bilinear rule, generalised to n atoms). A tuple is in the
    relation while its count is positive. Such terms compile without semi-joins (a
    semi-join hides derivations). The counts are made on the first step by a full pass.
  - *Semi-naive continuation* for a recursive stratum when only insertions reached it and
    none through a negation or an aggregate: the rules' variants with a changed relation's
    new rows as the delta, then the rounds of 5.5.
  - *Recomputation* otherwise (a deletion into a recursion, an aggregate or a recursion over a
    changed relation): the stratum's relations rebuilt from its rules over the new state,
    and the difference with the old applied as the stratum's delta. DRed (delete and
    rederive) is the refinement for later.
- **I4. Subscriptions**: `DatalogEngine::step(changes)` returns the outputs' Z-sets, and a
  subscriber of a relation is called with its delta per step.
- **I5. The law on the corpus**: `mdatalog --dbsp-check SEED` loads a part of the facts, runs
  in batch, then applies the rest as steps of insertions and deletions of a part of what
  was loaded, and after each step compares every relation with a batch run over the facts
  of that moment. CTest label `datalog-dbsp`, every program of the corpus.
- **I6. CEP against Drools** (8.1): a named rule set (`benchmarks/cep`: alerts over
  transactions in a sliding window: a filter, a self-join in the window, a negation over a
  static list), events stepped one at a time and in batches, the window's expiry as
  deletions. Drools 10 runs the same rules with `insertLogical` (its truth maintenance is the
  counting of I3); the final facts are compared as sets to show the same work is done; the
  measure is events per second and the time per event.
- **I7. Deltas of stores** (snapshot diffs that skip shared subtrees) are a requirement of
  the containers' API (C17, section 12): the Datalog runtime takes Z-sets from its caller.
  SQL's incremental views follow the same operators and are part of Q6's growth.

### 8.3 Measures of Q5

Status: measured 2026-12-05.

**The law** (I5): `mdatalog --dbsp-check SEED` on the 111 programs of the corpus, seeds 1–10:
all equal. 83 programs have facts the check changes (14,340 facts at seed 1): four steps of
insertions, deletions of 15% of what is there and reinsertions of deleted facts; the others
have none it may change (the facts of relations read negated stay, as programs bound their
generators with them; programs with `ord`, `autoinc` or an aggregate's witness are skipped:
their results depend on the order of the facts). Every way of I3 runs: counting,
continuation, recomputation. The fuzzing found one defect: counting terms without
semi-joins enumerated the products of atoms whose variables nothing reads (`existential`,
66 s); such an atom is now a lookup that multiplies the weight by its matches
(`LookupMode::count`), 0.02 s.

**CEP against Drools** (I6), `benchmarks/cep_bench` and `benchmarks/cep/drools`
(Drools 10.2.0, OpenJDK 25, the session warmed by a first run), 200,000 transactions, 100
accounts, a 60 s window of about 1,200 events, the same final 69 alerts (as sets) on both:

| Batch | Memoria, interpreter | Memoria, JIT (`auto`) | Drools |
|---:|---:|---:|---:|
| 1 event per step | 7.59 µs/event | 3.07 µs/event | 3.53 µs/event |
| 100 events per step | — | 2.27 µs/event | 2.67 µs/event |

A step's work is the counting terms of the changed relations: the rules' terms are compiled
at their 64th use. Neither side spends on the window's deletions more than on the
insertions: counting is Drools' truth maintenance.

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

### 9.1 Stage Q4: decisions

Status: accepted 2026-12-05 (the user: "делай подряд Q4–Q6, решения принимай сам").

- **J1. LLVM 20 through its C API.** `llvm-c/Core.h`, `llvm-c/LLJIT.h` (ORC), the `default<O2>`
  pipeline through `LLVMRunPasses`. The C API keeps LLVM's C++ headers out of our
  translation units (GCC 16, `-std=c++26 -freflection`) and libLLVM's C++ ABI out of ours.
  One process-wide `LLJIT`; a plan's code is a module with its own resource tracker, freed
  with the plan. The build has the JIT when LLVM 20 is found (`MEMORIA_SQL_JIT`), else only
  the interpreter; the interpreter is always there and is the reference.
- **J2. The unit is a push fragment.** A maximal chain of row-at-a-time operators
  (`filter`, `project`, `extend`, `lookup` in its three modes) compiled into one function
  `int f(Env*, const Value* in)`: the input row in, the rows out to the fragment's sink.
  What feeds the chain (a scan, `one`, an aggregate, an `apply`, a join) stays interpreted
  and calls the function per row; a breaker's own input is another fragment. So every plan
  compiles by parts, and an operator the JIT does not know is a boundary, not a failure.
- **J3. Rows in the compiled code are `Value` arrays on its stack**; a column the fragment
  appends is written in place, so the row is always whole. Expressions of `boolean`, the
  integers (`ubigint` unsigned) and `double precision` compile to native code (comparisons,
  wrapping or overflow-checked arithmetic, 3-valued AND/OR/NOT, Datalog's bit and logic
  functors, `IS NULL`); any other expression calls the interpreter's `eval` on the row
  (`rt_eval`), so each expression compiles and the semantics of the rest stay in one place.
  An overflow or a division by zero branches to `rt_eval` of the same expression, which
  makes the error the interpreter makes.
- **J4. A lookup is a runtime call per probe** (`rt_probe_open`, `rt_probe_next`,
  `rt_probe_any`): the index's chain, the key's check and the repeated variables' check are
  the runtime's; the loop over the matches and everything after it are compiled.
- **J5. Tiering.** `MEMORIA_SQL_JIT` = `off` | `on` | `auto` (the default), also an option of
  the API. Datalog in `auto`: a recursive stratum's delta variants are compiled once the
  stratum has run 3 rounds over at least 4096 tuples; a base rule when the relations it reads
  hold 65536 tuples. SQL in `auto`: a prepared statement from its second execution, or the
  first when a table it scans holds 10,000 rows. `on` compiles everything (the tests).
- **J6. Both tiers are tested**: the Datalog corpus and the sqllogictest files run again with
  `MEMORIA_SQL_JIT=on` (CTest labels `datalog-jit`, `sql-jit`), equal results required.

### 9.2 Measures of Q4

Status: measured 2026-12-05, `build/release`, callgrind; the compilation is inside the
measure (the whole `q_run`), with LLVM's `default<O1>` passes and its fast instruction
selection (`LLVMCodeGenLevelNone`: half the compile time of `Default`, the same code here).

| Benchmark | Interpreter | JIT (`on`) | |
|---|---:|---:|---:|
| `datalog_bench tc_chain` | 283.1 M | 209.6 M | −26% |
| `datalog_bench tc_random` | 515.9 M | 366.5 M | −29% |
| `datalog_bench tc_symbols` | 98.0 M | 117.7 M | +20% |
| `datalog_bench emp` | 199.3 M | 209.3 M | +5% |
| `sql_bench recursive` (per row) | 2674 | 1485 | −44% |
| `sql_bench` scan … rows (per row) | 1937 … 4094 | 2025 … 4228 | +1…5% |
| `cep_bench` 200,000 events (time per event) | 7.59 µs | 3.07 µs | −60% |

- Of `tc_chain`'s 209.6 M, LLVM is 24 M (nine plans, one module); the code itself costs
  35% less than the interpreter's. `tc_symbols` and `emp` are too short for the compile
  to pay: `auto` (the default) does not compile them (4096 tuples, 65536 reads), and runs as
  the interpreter.
- SQL's fragments over a scan are a projection or a filter of the storage's stream: what the
  code saves is small beside the scan, and the compile (about 0.1 M per plan) is spread
  over 100,000 rows. The recursive CTE runs its fragment per iteration: −44%.
- What remains is the data's: `Rows::cell` for strings, the dedup's hashing of `Value`s,
  `Rows::append`. A relation's insertion from slots (no `Value`) is the next step for both
  tiers.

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
| Q3 | the parser and the binder; SQL: `SELECT`/`FROM`/`WHERE`/joins/`GROUP BY`/`HAVING`/`ORDER BY`/`LIMIT`/`WITH [RECURSIVE]`/set operations; the default table model with DDL and DML; the `prepare`/`step` API | sqllogictest subset green, PostgreSQL differential green (done 2026-12-04, 6.2) |
| Q4 | LLVM JIT of pipelines; tiering | the corpus equal in both tiers, a stated speedup on a named benchmark (done 2026-12-05, 9.1–9.2) |
| Q5 | DBSP: deltas from snapshots and event inputs, the incremental rewrite, subscriptions; CEP (8.1) | DBSP equality on the corpus (ours against ours: `batch(D ⊕ Δ) == incremental(batch(D), Δ)`); a CEP benchmark against Drools on a named rule set: speed only, on rules whose outcome does not depend on RETE's firing order (pure derivations, `insertLogical` in Drools), the final facts compared as sets to show it is the same work (done 2026-12-05, 8.2–8.3) |
| Q6 | datascope on the engine; more SQL: outer joins, window functions, correlated subqueries, more of PostgreSQL's functions and types | as each feature lands (6.5) |

## 12. The engine as the customer of the containers' API

The DSL Engine's first purpose now is to direct the design of the containers' and stores'
API: without a demanding user, that design floats in the abstract. The engine is that user.
What it needs and does not get is recorded here as a requirement on the API, with the stage
that met it; a requirement is met in the containers' API (docs/ctr-api-design.md), not worked
around in an adapter, unless the API's document says why not.

Found in Q1 (the adapters of 3.5):

- **C1. Batches of a range as columns.** An adapter reads a leaf entry by entry through
  `Cursor` and converts each cell; the engine needs a key range `[lo, hi)` (and a position
  range) as frames of columns, ending where the range ends, so a batch is a leaf's columns
  without a per-entry step.
- **C2. Cardinalities.** The planner needs, cheaply: a multimap's count of values beside its
  count of keys, the rows of a key range (a positions difference is exact for a map, not for a
  multimap's values), and a distinct-count estimate; today only `size()` is there.
- **C3. Bounds of both kinds.** An exclusive lower bound is a `lower_bound` and a skip of the
  equal keys; a range read wants `lower_bound`/`upper_bound` and a stop at either, by key and
  by position, as one operation.
- **C4. Values to and from Writ.** Bindings arrive as `AnyVal`s and cells leave as them; the
  conversion (`to_writ`, `from_writ`) per cell is the adapter's; a container's leaf column as
  Writ values (or the engine's reading of view types directly) belongs to the API.

Found in Q2 (the interpreter keeps its relations in memory, a `Store` of words with hash
indexes; a relation that lives in a store asks for the following):

- **C5. Lookups by any column set** (met for tables, 12.1). A rule reads a relation by whichever columns are bound
  at that point; a container is ordered by one key. The engine needs the relation's other
  orders (secondary indexes: more containers kept in step, 3.2's `orders`) chosen by the
  bound columns, and their maintenance on insert as one operation of the relation.
- **C6. Insert-if-absent, telling whether it was new** (met, 12.1). Set semantics and the semi-naive
  delta need `insert` to report "was already there" in the same descent, not a `contains`
  and an `insert`.
- **C7. A sorted batch merged into a relation** (met, 12.1). A round's delta goes into the full relation
  as a batch; a sorted run inserted in one pass over the leaves (F5's batch insert) is the
  operation, with C6's report per tuple or a count.

Found in the memory model (5.3):

- **C8. Temporary containers.** Spills and an intermediate's containers live as long as a
  statement: a store or a branch without a WAL and a commit, dropped whole, cheap to create.
- **C9. Appending sealed images.** A spill writes batch images (`byte[]` of tens of KB to MBs)
  in order and reads them back in order or by run: an append to a multimap's key and a
  sequential read of its values, without a per-value descent; a read into one contiguous buffer
  that `from_bytes` takes.

Found in Q3 (the default table model, 6.1 and 6.2):

- **C10. Composite keys** (met, 12.1). A primary key, a `UNIQUE` or an index of several columns needs a
  key of several values (a Writ tuple key ordered column by column); `WritKey` is one value of
  one declared type. Until then such keys are checked by a scan of the heap.
- **C11. A decimal datatype.** numeric is a 128-bit coefficient and a scale; the catalog has
  no such datatype, so a numeric column is stored as its text, and its index orders by text.
- **C12. Savepoints** (met, 12.1). A statement inside a transaction must be undone alone when it fails:
  a branch of an uncommitted snapshot merged back, or a cheap rollback to a mark.
- **C13. A store's history.** The memory store keeps every committed snapshot; an engine that
  commits a statement at a time drops the master before the one it commits. A history policy
  (none, the last N, named ones) is the store's option, not each client's code.
- **C14. A key's values** (met by C10, 12.1). An index is a `Multimap<WritKey, UBigInt>` of row ids; adding or
  removing one row id reads the key's values and upserts them all. Needed: append a value to a
  key, remove one value of a key, and a key's values as one span when they fit a leaf.
- **C15. Rows in order** (met, 12.1). An `INSERT ... SELECT` writes row ids in increasing order: an append
  of a sorted run (F5's batch insert) instead of an upsert a row; likewise the index's keys,
  sorted, merged as one batch (C7).
- **C16. A document's image read in place** (met, 12.1). A scan makes a `WritCtr::over_bytes` per row to
  read its `Row`: an arena, a `MemHolder` and a chunk table a row, freed after it (a third of
  a scan's instructions are `malloc` and `free` once intermediates are batches, 6.4). A
  read-only view of an image (its root and its objects, no arena), or a cursor that hands out
  such views, is the operation. (Met 2026-12-05 without a Writ change, 12.1.)
- **C17. Deltas of snapshots.** Incremental Datalog (8.2) and SQL's incremental views take
  Z-sets: the rows added and removed between two snapshots of a container. A diff of two
  snapshots that skips the subtrees they share (by block identity) is the operation; today the
  caller keeps its own log of changes.
- **C18. Temporal datatypes in the table model** (met, 12.1). The catalog has `Date`, `Time`, `Timestamp`,
  `TimestampWithTZ` (an int64 each, `DTUserRepr`); the engine's tables keep dates and times as
  `BigInt` columns because a `ColType` of a user datatype has no maker of its cells nor a
  `WritKey` (R5). Columns of those datatypes, with their cells made and read as int64, let
  the tables say what a column holds and let external relations of such containers map them
  to `date` and `timestamp`.
- **C19. Opening a container cheaply** (met, 12.1). A statement is a branch, and its containers are found
  in it again (`find<CtrName>(snapshot, id)`): a heap's and an index's open costs ~200,000
  instructions each, most of it the type signature made and parsed again
  (`make_datatype_signature`, `TypeSignature::make_normalized`, Writ's `Datatype::parse`)
  and the branch ~230,000; a point read by an index is ~30,000 of a statement's ~650,000
  (12.1). Needed: a container's handle that survives into a new snapshot of its branch
  (re-rooted, not re-found), or a find that checks a cached type hash instead of a parsed
  declaration. (Met 2026-12-05 by the second's spirit, 12.1.)

### 12.1 State of the requirements (2026-12-05)

Met, and how:

- **C10. Composite keys** (met). The catalog has `WritTuple` (`TypeHash` 45,
  `WritForm::TUPLE`, ORDERED): a Writ array whose elements Writ orders (no map at any
  depth), ordered element by element, null first and a prefix before its extensions
  (`writ_order` on arrays). A container keys it as a `WritKey` declared of `WritTuple`; a
  tuple key's image is the compactified array. Laws in `datatype_catalog_test` ("tuples are
  arrays of ordered values"). The engine's unique keys and indexes of any number of columns
  are containers now; the scan of the heap is left for no key.
- **C14. A key's values** (met by C10, no new operation). An index is a `Set<WritKey>` of
  tuples `[v1, ..., vn, rowid]`: adding or removing a row id is one `upsert` or one `remove`
  of its tuple, and a key's row ids are the keys from the tuple `[v1, ..., vn]` on (a prefix
  orders before its extensions) while they extend it, read leaf by leaf by the cursor. The
  cells of a tuple: integers, dates and times as integers, floats as doubles (`-0` as `0`),
  booleans, numerics as a text ordered as the numbers (below, C5), strings
  (`char(n)` without its pad), bytes as their hex, an interval as its span's digits. A NULL
  value is not indexed. The store's format of indexes changed with it (a database of the
  older format is not read).
- **C6. Insert-if-absent** (met by the API): `Set::upsert` reports whether the key was there,
  in one descent.
- **C5. Lookups by any column set** (met for tables). The planner reads a table by an index
  when conjuncts `column = value` bind its leading columns: a value over no slot of the FROM
  makes an index scan (`PK::scan` with `index`, EXPLAIN's `Index Scan t (cols)`); a value over
  the units joined before makes an index nested loop (`PK::bind_join` whose `in2` is that
  scan, its values over the left row), taken when the left side's estimate is at most an
  eighth of the table's rows (else a hash join). Of the indexes, the one of the fewest rows
  estimated: a unique key bound whole is 1, a prefix of k columns the table's rows / 10k (the
  rows are the row ids given out; there are no statistics yet, C2). The value must be of the
  column's type (integers of any width); a cast column is not the column. The ids are read
  in key order, sorted, and the rows fetched in row-id order: a scan's order. The
  equalities stay conjuncts, checked again. A range (`<`, `<=`, `>`, `>=`, `BETWEEN`, the
  column on either side) of the column after the equalities reads the keys from
  `[eq..., lo]` while they begin with `eq` and their next cell is within `hi` (EXPLAIN:
  `Index Scan t (x; range of s)`); its estimate is a third of the rows bound by the
  equalities, a tenth with both bounds. `column IN (values)` of the column after the
  equalities, the values over no slot, is a lookup a value (`Index Scan t (x; s of 3
  values)`), the ids joined, sorted, without repeats; `NOT IN` is a filter. For ranges, a key's cells order as the values: a
  numeric is a text whose bytes order as the numbers (`'B'` zero; `'C'`, the decimal
  exponent + 50 in two digits and the digits without trailing zeros; `'A'` and both
  complemented, then `'~'`, for a negative), text bytewise (the C collation, as the
  oracle's), floats by Writ (NaN highest, as PostgreSQL), an interval by its span. `UPDATE` and `DELETE` read the rows an
  index finds by WHERE's equalities (the rows read before the writes, as the whole table
  is otherwise). A read by an index counts no rows for the JIT's threshold (9.1).

  Costs (`sql_bench`, 100,000 rows, callgrind's instructions in `q_run`, `build/release`):

  | Query | By a scan (the plan before) | By the index |
  |---|---|---|
  | `point`: `WHERE id = 54321` | 198,862,803 | 629,390 |
  | `ixjoin`: 1,000 rows of `c` joined to `a` by `a.id` | 328,775,273 (hash join) | 28,191,647 |
  | `range`: `id BETWEEN 50000 AND 50999` | 204,414,172 | 7,501,861 |

  Of a point read's ~630,000, the lookup and the fetch were ~30,000; the rest was the
  statement's branch and its containers opened again (C19: now 64,197 in all). An index join's ~28,000 a row
  is the key (~4,500, built in place), the descent of the index, and the heap's. The
  keys are built by `WritKeyBuilder` (core, `writ_keys.hpp`): the tuple made in a
  one-chunk document reused, its image the document's bytes; through `writ_key_image`
  (a scratch document and a compaction a key) the point read was ~1,000,000 more and an
  `INSERT` of 100,000 rows into a table of a primary key and an index
  12,001,774,949 (120,000 a row, half of it making keys), now 7,385,590,897 (73,900 a
  row, −38%). Of an `INSERT` of 10,000 rows (63,700 a row): the index's upsert ~19,000 a key, a third of it the container's
  check of the key (`writ_key_check`: the image's and the tuple's, which the builder
  checked already), the heap's upsert ~8,000, the key ~4,500.

- **C19. Opening a container cheaply** (met). A type's signature is made once
  (`make_datatype_signature<T>()` keeps it; the name was demangled and parsed each time),
  and a declaration's text is parsed once a thread (`type_declaration_forms`, a bounded
  cache behind `TypeSignature::make_normalized`, both forms from one parse). A point read
  by an index (`sql_bench point`, the whole statement) went 629,957 → 64,197 instructions;
  the branch a statement 228,000 → 23,700. The handle that survives into the next
  snapshot is not needed for that.

- **C16. A document's image read in place** (met, no Writ change). An image's references
  are relative, so its root read from its header (`writ_image_root`, core's
  `writ_documents.hpp`) is the document read where it is, as `writ_key_value` reads a key:
  no arena, holder or chunk table a row. A leaf's words may be misaligned
  (`writ_image_aligned` copies those). The heap's scan and fetch read rows so
  (`RowView::row_of(AnyVal)`). `sql_bench`, 100,000 rows, instructions in `q_run`:

  | Query | Before | After | |
  |---|---|---|---|
  | scan: `count(*)` | 218,481,016 | 119,579,974 | −45% |
  | filter: `LIKE 'row9%'` | 262,756,258 | 163,855,312 | −38% |
  | hash join, a filter on the build side | 488,726,534 | 290,625,145 | −41% |
  | group by `g` | 283,168,898 | 184,269,879 | −35% |
  | 100,000 rows stepped out | 274,754,185 | 175,852,768 | −36% |

- **C12. Savepoints** (met). `SAVEPOINT name` commits the transaction's snapshot and
  branches it again: the committed snapshot is the mark. `ROLLBACK TO name` drops the
  branch and branches the mark anew (the catalog read again); later savepoints go,
  this one stays; `RELEASE name` forgets it and the later ones. The marks are not
  masters: dropped when the transaction ends, by COMMIT (with the master before) or
  ROLLBACK. A statement that fails in a transaction aborts it, as PostgreSQL's: until
  `ROLLBACK` or `ROLLBACK TO`, statements fail with 25P02, and `COMMIT` rolls back
  (25P01 for a savepoint outside a transaction, 3B001 for a name not there). The
  statement's own writes need no undo then: the transaction or the savepoint discards
  them. A savepoint costs a snapshot's commit and a branch, as a statement outside a
  transaction does; a store's undo to a mark inside one snapshot is not needed for it.
  Tests: `tests/sql/slt/savepoints.test` (PostgreSQL's results), `sql_test`
  ("savepoints and aborted transactions").

- **C15, C7. Rows in order; a sorted batch merged** (met). The containers' API has
  `ctr::upsert_sorted(c, src)` (L4, docs/ctr-api-design.md 7.4): a source sorted by key cut
  into runs at the container's keys, a run one batch insert. `INSERT` of 64 rows or more
  (`Storage::append_rows`) writes the heap as one `append` (row ids after its last) and
  each index's keys sorted and merged; `CREATE INDEX` builds its index so. Fewer rows go a
  row at a time (a run costs a find). The sort made key comparisons the cost:
  `WritKeyView::compare` and `dt_holds` of a tuple compare integers and strings in place
  (`writ_tuple_order`, core; the same order as `writ_order`, checked on random tuples).
  `sql_bench`, 100,000 rows, instructions in `q_run`:

  | Query | Before | After |
  |---|---|---|
  | `INSERT INTO d SELECT ...` (a key, an index) | 7,274,104,082 | 3,122,914,961 |
  | point read by the key | 62,284 | 56,238 |
  | index nested loop, 1,000 rows | 27,741,934 | 18,717,859 |
  | range of 1,000 rows | 6,935,991 | 5,896,454 |

  Left in INSERT: the sort's comparisons (a third), the container's check of each key's
  image (`writ_key_check`: `check_image` and `dt_holds`, a fifth; the keys are the
  builder's, checked already), the unique keys' lookups.

- **C18. Temporal datatypes in the table model** (met). Their units were nowhere said;
  they are Arrow's and Parquet's now (`catalog.hpp`, `DTUserRepr`): a `Date` is days from
  1970-01-01, a `Time` microseconds from midnight (its view widened from `int32_t` to
  `int64_t`, as `TimeWithTZ`'s; its Writ form was an int64 already), a `Timestamp`
  microseconds from 1970-01-01 (`TimestampWithTZ` of UTC). The engine's columns of `date`,
  `time`, `timestamp`, `timestamptz` are of those datatypes, their cells Writ user values
  made and read by `to_writ`'s bridge (`temporal_cells.hpp`; the engine counts from
  2000-01-01 as PostgreSQL, an add at the boundary). External relations map those
  datatypes (and `Integer`, `SmallInt`, `Boolean`) to SQL's types. Index keys keep the
  engine's int64 (a key's order is the same). With it, PostgreSQL's assignment casts of
  dates and times (a date to a timestamp, a timestamp to the other kind, to a date, to a
  time). Tests: `tests/sql/slt/temporal_assign.test`, `sql_test` ("dates and timestamps of
  the catalog's datatypes").

- **C5. Ranges and `IN` lists of the rows joined before** (met). An index nested loop's key
  is the equalities, then the next column's `IN` list or range, to values of the rows
  joined before and constants (`column_ranges` takes the slots a bound may read). A join
  `ON a.id BETWEEN c.k AND c.k + 9` of 1,000 rows (`sql_bench` `ixrange`): 16,378,677
  instructions against 9,812,915,885 for the nested loop (`ixrange-scan`, the same query
  with `a.id + 0`) at 10,000 rows; 77,428,724 at 100,000. A `LEFT JOIN` of a table has the
  bind join's outer form (`Bind Left Join`: a left row without a match padded with NULLs, the
  whole `ON` checked after the read), taken when there is no hash key or the left side is a
  table few beside the right: `ixleft` 16,839,256 against 9,813,348,383.

- **Columns read** (2026-12-05; found looking at C1). A scan's cost was its rows' decoding
  into values, not the container's walk (the heap's cursor is not in the profile's top):
  frames of columns (C1) would not change it. A table scan's plan has the columns the query
  reads (`Plan::cols_used`, shared with the scope's `Rel`; the binder marks a column as it
  resolves a name, `*`, `USING` or `NATURAL`), and the others are not decoded.
  `tests/sql/slt/columns_read.test` reads columns in each of those ways (PostgreSQL's
  results). `sql_bench`, 100,000 rows:

  | Query | Before | After | |
  |---|---|---|---|
  | scan: `count(*)` | 118,192,479 | 69,697,654 | −41% |
  | filter: `LIKE 'row9%'` | 163,855,312 | 124,967,474 | −24% |
  | hash join | 290,625,145 | 256,037,467 | −12% |
  | group by `g` | 184,269,879 | 172,883,758 | −6% |
  | 100,000 rows stepped out | 175,852,768 | 150,975,945 | −14% |

  Seen on the way and added (2026-12-05): `CREATE TABLE ... AS` (the catalog keeps a
  `CREATE TABLE` of the query's columns, not the query: a load does not run it;
  `create_table_as.test`), and `generate_series(start, stop[, step])` of integers and
  numerics in `FROM`, LATERAL as PostgreSQL's (its arguments bound as a LATERAL subquery's
  body; `PK::range` with `series`: `stop` included; `generate_series.test`).

Open, in the order they are taken:

1. **C1, C3.** The API has them (frames of a key range: `ctr::chunks`, `key_range`); the
   engine's heap scan moves to them. A key image checked once (the builder's) and not again
   by the container.
2. **C11.** The catalog's `Decimal` is Writ's (a 64-bit coefficient and a scale); numeric's
   is 128 bits (38 digits) or PostgreSQL's base-10000 digits (docs/sql-numeric-design.md,
   2026-12-11). Index keys no longer need it (numeric_key's text orders); a
   numeric column's cells are still its text. A 128-bit coefficient is a Writ change
   (proposed to Logos as W5).
3. **C13, C8.** A store's history policy and temporary containers: store work.
4. **C2, C9, C17, C4.** Cardinalities, sealed images, snapshot deltas and Writ leaf
   columns: designs first.
5. **C20, C21, C22** (2026-12-05, [sql-tables-design.md](sql-tables-design.md), section 4):
   a `Multimap` whose entries' weights the container sets (heap tables' row ids), keys of 64-bit words compared by
   state the container binds at open (dense keys), a key's values by position (large
   values). And Logos's L2: a Writ view of a scalar over raw memory.

## 13. Decisions for review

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
