# pg-boss on msqld

Status: draft, 2026-12-19. The CRM report's last partition item (P1d in
docs/sql-fts-extensions-design.md): pg-boss's install and queues end to end on
msqld, its `postgres` backend profile (no compatibility flag set: partitions,
deferrable constraints, covering indexes, advisory locks, LISTEN / NOTIFY,
REINDEX CONCURRENTLY, the statistics views).

## What pg-boss 12 needs that msqld lacks

Found by its install script (`plans.create`, schema version 49) and its API run
against msqld 2026-12-19, each with a probe against PostgreSQL 19:

| Gap | Where pg-boss uses it |
|---|---|
| a column definition list, `f(...) AS t(a int, ...)`, for a function returning `record` (F1 open in plpgsql_regress, plpgsql_record) | `json_to_recordset($1::json) AS x (id uuid, ...)`: every send, insert, flow |
| `json[b]_to_record[set]`, `json[b]_populate_record[set]` (in pg_proc, not implemented) | the same |
| `sha224(bytea)` (also `sha384`, `sha512`; `sha256` is there) | a queue's partition name `'j' \|\| encode(sha224(name::bytea), 'hex')`; the schema's lock key |
| the `bit` and `bit varying` types, `B'...'` and `X'...'` literals | the advisory lock key: `('x' \|\| encode(...))::bit(64)::bigint` |
| `INCLUDE (...)` of an index and of a UNIQUE / PRIMARY KEY | `job_i5`, `job_i10`, `queue_stats_i1` |
| `REINDEX INDEX` of a key's index (42P01 now), `REINDEX ... CONCURRENTLY` (42601) | BAM's index maintenance |
| `pg_stat_user_tables`, `pg_stat_all_indexes`, `pg_stat_progress_create_index`, `pg_stat_replication` | the monitor, BAM's liveness, the bloat check |

## Stages

- **PB1, column definition lists and the json-to-record functions.**
  - Grammar (PostgreSQL's func_alias_clause): `f(...) [AS] t (c type [COLLATE x], ...)`,
    `f(...) AS (c type, ...)`; `TableRef::col_defs`.
  - A function in FROM returning `record` with no OUT parameters (a user function
    `RETURNS [SETOF] record`, `json[b]_to_record[set]`) needs one: 42601 "a column
    definition list is required for functions returning \"record\"". A function of
    known columns given one: 42601 "a column definition list is only allowed for
    functions returning \"record\"" (OUT parameters: "a column definition list is
    redundant for a function with OUT parameters"). Its columns are the list's.
  - A user function's rows are checked against the list as PostgreSQL's
    (tupdesc_match / the SQL function's result check): another count of attributes
    42804 "function return row and query-specified return row do not match" (DETAIL
    "Returned row contains N attributes, but query expects M."), another type at a
    position 42804 (DETAIL "Returned type X at ordinal position N, but query expects
    Y.").
  - `json[b]_to_record(json)`, `json[b]_to_recordset(json)`,
    `json[b]_populate_record(base anyelement, json)`, `json[b]_populate_recordset`:
    PostgreSQL's jsonfuncs.c populate_record: a column by its key; JSON null or no
    key: NULL (populate_record: the base's value); a string: the type's input of
    it; a number or boolean: the input of its text; json / jsonb columns: the value
    as is; an array column from a JSON array (nested arrays as dimensions, 22P02
    "malformed array literal" / "expected JSON array" as PostgreSQL's); a composite
    or a table's row type from an object, recursively; a domain checked. In the
    select list (a function returning one record) and in FROM.
  - Tests: the corpus units marked "F1 open" in plpgsql_regress and plpgsql_record;
    PostgreSQL 19's json.sql and jsonb.sql populate parts as a new pgdiff input; a
    law: a random row of random column types (scalars, arrays, composites, json)
    through `to_json` then `json_populate_record` / `json_to_record` back is the
    row.
  - *As built* (2026-12-19). The grammar's `table_alias` takes a `coldef_list`
    (`TableRef::col_defs`, `has_col_defs`, `col_defs_pos`); a table's or a
    subquery's 42601 at the first type as PostgreSQL's syntax error. A user
    function `RETURNS [SETOF] record` without OUT parameters is made
    (`anonymous_record`); a call with a list binds a copy of it
    (`Binder::col_defs_applied`: its `cols` the list's, `col_defs`, its own plan
    cache key), checked as it runs: an SQL function's last statement by
    `sql_call_result_check` (check_sql_fn_retval's 42P13 with CONTEXT "SQL
    function "f" statement N"; one column of a composite type is the row,
    check_sql_stmt_retval's, its fields matched by `row_shape_matched`, 42804),
    PL/pgSQL's RETURN, RETURN NEXT and RETURN QUERY by convert_tuples_by_position's
    order (the types of the columns both have, then the count). Without a list
    such a function in the select list returns its record; in a context of
    several rows without one 0A000 "materialize mode required".
    `json[b]_populate_record` in the select list is a json function
    (`JsonFn::populate_record`, not strict: a NULL json is the base);
    `json[b]_populate_recordset` there an SRF of the base's records; in FROM the
    four are `SrfCall::Kind::json_record` (one generation for a FROM's columns,
    `json_record_rows` out of the project_set loop). `json_populate`
    (lib/json_ops.cpp) is jsonfuncs.c's populate_record_field: a jsonb input as
    its text, arrays by populate_array_dim_jsonb's rules and messages,
    composites recursively over a base. A base of no type (`ROW(...)`,
    `NULL::record`) needs a list in FROM (42601), its fields' names and types
    matched against it (`row_shape_matched`: DETAILs of tupledesc_match); in the
    select list `NULL::record` 0A000 "could not determine row type" with
    PostgreSQL's HINT; a column of `ROW(...)`s of several shapes takes each
    value's (`record_value_fields`). `jsonb_populate_record_valid`:
    `Fn::valid_or_false` (a 22xxx error is false). A table's or a view's name as
    a cast's type is its row type (`Binder::cast_type_named`; casts only: a column
    of a row type is not had). `data` may name a relation (`bare_kw`).
  - Tests: `tests/unit/sql_pgboss_test.cpp` [pb1] (the law over 60 random tables
    of 1 to 6 columns of 15 types, json and jsonb, populate and to_record, record
    and set, SQL and PL/pgSQL functions of SETOF record with their lists and a
    column too many; the lists' errors); pgdiff regress_json_populate (new) 286 of
    328 (the rest: domains over composite types, a composite's domain attributes
    not checked, a dotted date's message); plpgsql_regress and plpgsql_record lost
    34 known differences.
  - Costs (sql_bench, callgrind, 100000 rows; before: P1c4's build with the new
    probes): srf-series 316.36 M -> 318.76 M (+0.76 %: run's project_set, one
    kind's test a generator's start and its code's layout; 319.16 M with it in
    the user functions' branch, 318.66 M with the population inline), json-populate
    1975.84 M (new: json_agg of the rows, their parse and population; 19.8 K a
    row), scan-rows 112.16 M -> 112.16 M, join 292.02 M -> 292.42 M (+0.14 %),
    group 187.65 M -> 187.64 M, insert 1228.26 M -> 1231.75 M (+0.28 %: all of
    it malloc's, _int_malloc and malloc_consolidate, the heap's layout).
- **PB2, `sha224`, `sha384`, `sha512`** (bytea -> bytea, PostgreSQL's
  cryptohashfuncs.c; the digests from the one SHA-2 implementation there).
  - *As built* (2026-12-19). core/tools/sha2.hpp: `Sha224` (Sha256's
    computation from SHA-224's initial state, `Sha256`'s new constructor; its
    digest the first 28 bytes), `Sha512` and `Sha384` (`detail::Sha512Core`, 64-bit
    words, 80 rounds, a 128-byte block and a 128-bit length); constexpr, as
    `Sha256`. In SQL `Fn::sha224`, `sha384`, `sha512` beside `sha256` (bytea, an
    unknown literal bytea's input, strict; another type 42883). Tests:
    tests/unit/sha2_test.cpp (FIPS 180-4's messages and ones about the padding's
    block boundaries, digests by Python's hashlib; the law: any split of a message
    through update() is its digest; static_asserts of constant evaluation),
    sql_pgboss_test.cpp [pb2]. Costs: none on a path of another statement (one
    case of eval's switch).
- **PB3, `bit(n)` and `bit varying(n)`**, PostgreSQL 19's varbit.c ported as
  pg_trgm's was (lib/pg_varbit.cpp includes lib/pg_port/adt/varbit.c, compiled
  as C++ against the port's stand-ins; its typmod and planner-support functions
  are the engine's, marked MEMORIA in it).
  - Types: `TypeId::bit`, `TypeId::varbit` (pg_type 1560 and 1562, arrays 1561
    and 1563, category V, varbit preferred); `SqlType::mod` the length (-1
    none). A value's bytes (`Value::s`) are PostgreSQL's VarBit without its
    varlena header (the bit length, int32, then the bits, the last byte's unused
    ones 0): equal values are equal bytes (hashing and GROUP BY by them).
  - Names: `bit` (`bit(1)` without a length, as a column's or a cast's type),
    `bit(n)`, `bit varying`, `bit varying(n)`, `varbit[(n)]`; format_type's
    names. Literals `B'0101'` and `X'1F'` (scan.l's xb and xh constants): a
    `bit` of their length (typmod -1); their errors bit_in's (22P02 "\"2\" is not
    a valid binary digit").
  - Input (`bit_in`, `varbit_in`: `'0101'`, `'b0101'`, `'x1F'`), output (native:
    the digits), binary send / receive; a column's or a cast's length as
    PostgreSQL's coercions (`bit(bit, int4, bool)`, `varbit(...)`): an
    assignment of another length 22026 "bit string length 3 does not match type
    bit(4)", "bit string too long for type bit varying(2)"; an explicit cast pads
    with zeros or truncates. Casts: text and unknown both ways, bit <-> varbit,
    int4 and int8 to `bit(n)` (the low bits; `bit` without a length the lowest),
    `bit` to int4 and int8 (22003 past 32 or 64 bits).
  - Operators: `=`, `<>`, `<`, `<=`, `>`, `>=` (bitcmp: the bytes, then the
    length; native), `&`, `|`, `#` (22026 "cannot AND bit strings of different
    sizes"), `~`, `<<`, `>>` (int4), `||` (varbit). Functions: `length`,
    `bit_length`, `octet_length`, `bit_count`, `get_bit`, `set_bit`,
    `position(a IN b)`, `substring(b FROM i [FOR n])`, `overlay(b PLACING c FROM i [FOR
    n])`, `bitcmp`, `bit_and`, `bit_or`, `bit_xor` aggregates. Btree keys
    (dense code of the bytes, escaped, then the length: bitcmp's order).
  - pgdiff: PostgreSQL 19's bit.sql; a law: random bit strings through input,
    output, the operators and casts against a model of bit vectors; order and
    an index's reads against bitcmp.
  - *As built* (2026-12-19). varbit_types.hpp (the light interface value.cpp,
    the codecs and the keys use: input, output, coerce, from_int / to_int, send /
    recv, compare, key, bitwise) and pg_varbit.hpp (`varbit::Op`, `Fn::bit_fn`'s
    first argument, as FTS's `Fn::ts_fn`); `varbit::call` runs varbit.c's
    functions in the port's arena, an `ereport` its error. The grammar: `BSTRING`,
    `XSTRING` (`LIT_BIT`, `ast::Lit::bitstr`), `name VARYING type_mods?` (bit
    varying), `overlay(s PLACING r FROM a [FOR b])` (`KW_PLACING`, reserved as
    PostgreSQL's). The binder: `Binder::bit_binop` (an unknown side the other's
    type, `&` `|` `#` bit's, `||` varbit's; bit against varbit both varbit, as
    pg_cast's implicit casts), `Binder::bit_func`; `implicit_cast`, assignments and
    `common_type` (varbit, category V's preferred) take both; a literal's explicit
    cast to `bit(n)` is input of any length then the cast (coerce_type's typmod
    -1: `'0'::bit(3)` is `000`, an assignment's 22026). `min` / `max` of bit
    strings 42883 (PostgreSQL has none). Keys: `BitCode` 0x64 (dense_key.cpp),
    bitcmp's order, not `bytes_order` (rows.cpp). The aggregates `bit_and`,
    `bit_or`, `bit_xor` of int2, int4, int8 (were missing) and bit (`AggFn`;
    a varbit argument by the implicit cast). format_type's `"bit"` for typmod -1,
    `pg_typmod` a bit string's length, a column's default `'1'::"bit"`
    (ruleutils'), a cast's column name `varbit`. The Python and Java packages read
    1560, 1562 and their arrays as strings (pgjdbc's metadata for `bit`).
    Found on the way: an array of a TypeId after regdictionary was refused by
    `valid_array` (bit[] columns: "not an array's bytes"; the check is by the last
    TypeId now); tsvector's and tsquery's binary receive copied the message by
    `pnstrdup`, which stops at a 0 byte (a count's first), then read past the copy.
    Tests: sql_pgboss_test.cpp [pb3] (the law above: 300 keys' order and an index
    range against bitcmp's model; 200 random pairs through `=` `<` `>` and bitcmp's
    sign, `&` `|` `#` `~`, shifts both ways, `||`, length, octet_length,
    bit_count, substring, position, get_bit / set_bit, int4 casts both ways,
    padding and truncating casts; the aggregates as folds; types, casts and
    errors); pgdiff regress_bit (PostgreSQL 19's bit.sql, new) 133 of 133,
    rangetypes' varbitrange and distinct_aggregates' bit_or equal now; the
    values matrix's bit, varbit and bit[] through every client.
    Costs (sql_bench, callgrind, 100000 rows; before: PB2's build, whose fixture
    has not the bit probes' three tables): scan-rows 112.17 M -> 112.21 M, sort
    114.99 M -> 115.10 M (+0.10 %), distinct 184.81 M -> 184.87 M, group 187.66 M
    -> 187.77 M, join 292.44 M -> 292.47 M, insert 1231.34 M -> 1229.29 M,
    keyed-insert 742.28 M -> 742.74 M (743.74 M while cast() tested bit strings
    before the integers' cases: they are its switch's now; the rest a commit's
    formatting over the larger catalog, not a row's), ixrange 112.73 M -> 112.79 M,
    agg-distinct 602.26 M -> 602.29 M, filter 154.29 M -> 154.31 M, ts-sort
    625.14 M -> 625.17 M; new: bit-sort 625.70 M (bit(16) sorted by its keys, as
    ts-sort), bit-insert 2453.74 M (a varbit column's index: the key built by
    varbit::key into a string, then escaped), bit-range 254.68 M, bit-ops
    637.94 M (`&`, `#`, `<<`, bit_count a row through the port's calls).
- **PB4, `INCLUDE` columns.** `CREATE [UNIQUE] INDEX ... (keys) INCLUDE (cols)`,
  `UNIQUE (a) INCLUDE (b)`, `PRIMARY KEY (a) INCLUDE (b)`: the included columns are
  kept with the index (`Index::include`; pg_index's `indnatts` the keys and the
  included, `indnkeyatts` the keys; `pg_get_indexdef`'s `INCLUDE (b)`), not in its
  order and not in a key's uniqueness; an expression 0A000 "expressions are not
  supported in included columns"; a column in both kept once (PostgreSQL's). A
  dropped included column drops the index (as a key column's). Partitioned
  indexes match by them too (CompareIndexInfo). Their container holds the keys
  only; an index-only read of an included column is not had (a later cost item).
  pgdiff: PostgreSQL 19's index_including.sql.
  - *As built* (2026-12-19). The grammar: `index_including` (CREATE INDEX's,
    index elements: an expression, a COLLATE, an operator class, ASC / DESC or
    NULLS kept to be refused as ComputeIndexAttrs refuses them, 0A000 "expressions
    are not supported in included columns", 42P17 "including column does not
    support ..." at the element), `index_include` (a key's, names); the node's
    field TAIL (the field map is full). `ast::Stmt::index_include` (and their
    places), `key_includes` parallel to `unique_keys`, `dup_key_includes`
    parallel to `dup_keys`; a key of the same columns and other INCLUDE columns
    is another key (transformIndexConstraints'). `Index::include` and
    `UniqueKey::include` (column positions): kept with the definition, written
    back into its SQL (`include_sql`: the table's key clauses, a partition's own
    keys, `index_sql`), read by the catalog's load; not in the key's container,
    order or uniqueness (a key's rows checked by its columns only), not NOT NULL
    in a primary key. A column named twice is kept twice (PostgreSQL's; the
    index's name numbers it, `ColNames`: ChooseIndexColumnNames' a, a1, now for
    keys' names too). Keys plus included columns at most 32 (54011); a virtual
    generated column 0A000; hash, brin and gin 0A000 "access method \"gin\" does not
    support included columns", the engine's gist (trigram and tsvector, built
    as gin) 0A000. The catalog: pg_index's `indnatts` both, `indnkeyatts` the
    keys, `indkey` both, `indclass` / `indoption` / `indcollation` the keys';
    pg_class's `relnatts` and pg_attribute's columns of an index both;
    `pg_get_indexdef` and `pg_get_constraintdef` write `INCLUDE (...)`, and
    `pg_get_indexdef(oid, n)` an included column's name. A dropped included
    column drops its keys and indexes (a key's by `apply_alter`, an index's by
    the rebuild); RENAME COLUMN renames it in the SQL. Partitions: an index's and
    a key's clones keep the columns (`index_cols_as`, `PartKeySql::include`); a
    partition's own key or index is attached only when its INCLUDE columns are the
    parent's (CompareIndexInfo), else one is made; ALTER INDEX ATTACH PARTITION
    compares them. LIKE ... INCLUDING INDEXES copies them (and NULLS NOT DISTINCT,
    which it dropped). Found on the way: a new or attached partition's own UNIQUE
    key of a partitioned table's primary key's columns was attached to it as its
    primary key (AttachPartitionEnsureIndexes wants the same type of constraint
    and makes a primary key; DefineIndex, a key added to the partitioned table,
    takes either: `partition_key_ensured`'s `same_kind`; regress_indexing 6 units
    equal now). Foreign keys' names keep a column named twice as it is
    (ChooseForeignKeyConstraintNameAddition).
    Tests: sql_pgboss_test.cpp [pb4] (the law: a primary key of random key and
    INCLUDE columns, a UNIQUE constraint, a unique index and an index with
    INCLUDE columns; 600 random INSERTs, UPDATEs of any column and DELETEs, each
    SQLSTATE a model's (23502, 23505 of the key columns only), the rows and the
    lookups through each index the model's, pg_index, pg_attribute,
    pg_get_indexdef and pg_get_constraintdef PostgreSQL's after reopens; RENAME
    and DROP COLUMN of included columns; memory, OLTP, SWMR; partitions, LIKE,
    names, the errors); pgdiff regress_index_including (PostgreSQL 19's
    index_including.sql, its box columns text) 115 of 137 (the rest: ADD ...
    USING INDEX, EXCLUDE, ALTER INDEX ... SET STATISTICS, spgist, the plans,
    pg_index's int2vector and opclass OIDs).
    Costs (sql_bench, callgrind, 100000 rows; before: PB3's build; the short
    series, the change's paths being DDL and the keys' definitions): scan-rows
    112.23 M -> 112.22 M, insert 1229.29 M -> 1232.31 M (+0.25 %, all of it in
    glibc's malloc: _int_malloc, malloc_consolidate, the heap's layout; the
    engine's functions' counts equal), keyed-insert 742.74 M -> 742.81 M, ixrange
    112.79 M -> 112.79 M, join 292.51 M -> 292.52 M.
- **PB5, maintenance and statistics.** What pg-boss's maintenance and monitor
  read (its getBloatedIndexes, getJobTableGarbage, the xmin horizon's sources,
  the BAM's reclaim; found by running them, 2026-12-19).
  - `REINDEX [ ( CONCURRENTLY [b], VERBOSE [b], TABLESPACE t ) ] { INDEX | TABLE |
    SCHEMA | DATABASE | SYSTEM } [ CONCURRENTLY ] [ name ]`: the names checked
    and the privileges (MAINTAIN), nothing rebuilt: an index's container is a
    B+tree that merges on deletes and holds no dead entries, so a rebuild
    gives the same index (as VACUUM and ANALYZE here). CONCURRENTLY 25001
    "REINDEX CONCURRENTLY cannot run inside a transaction block", 0A000 "cannot
    reindex system catalogs concurrently" (SYSTEM, a pg_catalog relation);
    DATABASE of another database 0A000 "can only reindex the currently open
    database"; DATABASE and SYSTEM without a name (PostgreSQL 17's).
  - The statistics views of PostgreSQL 19's columns and types:
    `pg_stat_all_tables`, `pg_stat_user_tables`, `pg_stat_sys_tables` (a row a
    table, materialized view and partitioned table; `n_live_tup` its rows, the
    other counters 0, the times NULL: the engine counts no scans and runs no
    vacuum), `pg_stat_all_indexes`, `pg_stat_user_indexes`,
    `pg_stat_sys_indexes` (a row an index, counters 0), `pg_stats` (empty: ANALYZE
    collects nothing), `pg_stat_progress_create_index`, `pg_stat_replication`,
    `pg_replication_slots`, `pg_prepared_xacts` (empty: no index is built beside a
    statement, no replication, PREPARE TRANSACTION is refused).
  - `xid` (pg_type 28, its array 1011): a 32-bit transaction number, text input
    and output, `=` and `<>`, `age(xid)` int4; the catalog's xid columns
    (`pg_stat_activity.backend_xid`, `backend_xmin`, those of the views above)
    are of it, NULL (msqld numbers no transactions).
  - `pg_options_to_table(text[])` (option_name, option_value), the reloption
    settings pg-boss reads (`autovacuum_vacuum_threshold`,
    `autovacuum_vacuum_scale_factor`, and the other `autovacuum_*` GUCs as
    PostgreSQL 19's defaults: the server's, PGC_SIGHUP, shown, SET 55P02).

  As built (2026-12-19). The grammar: `REINDEX maint_opts? reindex_kind
  CONCURRENTLY? qname` and `REINDEX maint_opts? (DATABASE | SYSTEM) CONCURRENTLY?
  qname?` (the options kept now: CONCURRENTLY a word or an option, its Boolean
  value; VERBOSE and TABLESPACE taken; another 42601 "unrecognized REINDEX
  option" at its place; CONCURRENTLY an option's name, `opt_name`). The checks
  are ExecReindex's in its order: CONCURRENTLY, then SCHEMA, DATABASE and
  SYSTEM, PreventInTransactionBlock's 25001 ("cannot run inside a transaction
  block", in a function "cannot be executed from a function or procedure");
  SYSTEM CONCURRENTLY 0A000; another database's name 0A000; a schema that does
  not exist 3F000; SCHEMA CONCURRENTLY of pg_catalog a WARNING "cannot reindex
  system catalogs concurrently, skipping all"; a catalog relation CONCURRENTLY
  0A000; a table without indexes CONCURRENTLY its NOTICE "has no indexes that
  can be reindexed concurrently"; INDEX of a key's index (a primary key's, a
  UNIQUE constraint's: `key_index_named`) found. The statement's checks are
  `run_maintenance`, a PL/pgSQL statement's too (ANALYZE and REINDEX run in
  PL/pgSQL now, were 0A000; `run_fn_statement` gave them to `run_ddl`, which
  did nothing; VACUUM 0A000 still). The views: catalog_relations.cpp, new
  column kinds `CT::f8`, `xid`, `interval`, `f4v` (real[]); the LSN columns and
  the `anyarray` ones text (no such types), a sys_ view empty (the catalog's
  relations are not tables here), a partitioned table's `n_live_tup` 0 (its
  leaves have the rows, PostgreSQL's). `TypeId::xid` (the last TypeId now:
  `valid_array`'s bound): xidin's input (strtoul's forms, the low 32 bits; '-1'
  4294967295), output, binary send / receive, = and <> and order, arrays;
  `age(xid)` (`Fn::xid_age`): a normal xid's 0, a permanent one's (0 to 2)
  INT_MAX. `pg_options_to_table` an SRF as aclexplode (its `Kind`, `tsrf` 1) in
  FROM and the select list. The `autovacuum_*` parameters (`ParamDef::sighup`)
  and `autovacuum_naptime` ('1min'; a seconds unit, `ParamDef::Unit::s`);
  pg_settings' `setting` and `unit` of an integer with a unit its base unit's
  (PostgreSQL's: statement_timeout '2s' 2000 ms; was the value as shown, no
  unit). Found on the way, running pg-boss's monitor and supervisor: a text's
  cast to bit(n) with a length (`('x' || hex)::bit(64)`, pg-boss's advisory
  lock key) was the text's input of bit(n), 22026 for a longer string; it is
  bit's input then the cast (bit_in of an unbounded length, then bit(),
  truncating); a WITH query with a LATERAL item, read in a subquery, was 0A000
  "refers to an outer query's columns" (`correlated()` took the LATERAL body's
  references to its own item's row as the outer query's; an apply's too).
  Tests: sql_pgboss_test.cpp [pb5] (the law: 60 random steps of tables made,
  dropped, filled and emptied, partitions, keys and indexes, reopens, memory,
  OLTP, SWMR: pg_stat_user_tables a row a table, n_live_tup its count(*), its
  OIDs and names pg_class's, the counters 0 and the times NULL;
  pg_stat_user_indexes a row an index of pg_index; pg_options_to_table of 200
  random arrays against a model; xid, the autovacuum parameters, pg_settings'
  base units, the bit(64) key; REINDEX's forms, errors, transaction blocks and
  functions; the LATERAL CTE); pgdiff regress_pgboss_maint (new) 66 of 73 (the
  rest: no catalog indexes, age of an xid, CTEs correlated to an outer query,
  PostgreSQL's other autovacuum parameters, its statistics' lag). pg-boss's
  `supervise()`, `getReindexCommands()` and the reindex they run go through
  with no failed statement.
  Costs (sql_bench, callgrind, 100000 rows; before: PB4's build; the short
  series): scan-rows 112.22 M -> 112.21 M, insert 1232.37 M -> 1230.25 M,
  keyed-insert 742.75 M -> 743.25 M (+0.07 %), ixrange 112.79 M -> 112.78 M,
  join 292.52 M -> 292.38 M.
- **PB6, pg-boss end to end.** A test (`tests/pgboss`, label `pgboss`) that runs
  pg-boss's API against msqld (install, queues of each policy, send / insert /
  fetch / complete / fail / retry / cancel / resume / delete, singleton and
  debounced jobs, schedules, subscriptions, dead letters, flows and dependencies,
  maintenance, the monitor, stop) on the memory, OLTP and SWMR stores, and checks
  the jobs' states as pg-boss's own tests do; it skips when pg-boss is not
  installed (`MEMORIA_PGBOSS_DIR`, an npm directory). Gaps found by it are fixed
  in it.

  As built (2026-12-19): a driver test as node-postgres's, `drivers.pg-boss`
  (tests/drivers: `pg_boss_test.mjs`, run by `run.py`; pg-boss 12.43.0 pinned
  in `setup.sh`, installed into the build directory's `drivers/node` beside
  pg; skipped, 77, without it). One scenario, its expectations PostgreSQL's,
  run against a temporary PostgreSQL cluster and against msqld in memory, on
  an OLTP file and on an SWMR file: `start()` (the schema installed, its
  migrations), queues of the standard, short and partitioned kinds and one
  dead-lettering into another; ten jobs sent, a batch of four fetched and
  completed; a partitioned queue's batch inserted, two failed and three
  completed; a short queue refusing a second queued job; a failure retried
  once and then dead-lettered; a job cancelled, resumed and deleted; five jobs
  worked by `work()`; `getReindexCommands({ force: true })` (30 REINDEX
  statements), `supervise()` with a forced reindex and without (the monitor's
  statistics, the bloat and garbage queries, the xmin horizon's sources);
  `deleteQueue()`; `stop()`; no error event. Each step's job states printed,
  the same for each server. Schedules, subscriptions and flows are not in it
  (their timing is a cron's): the stages PB1-PB5 gave what they read. No gap
  found by it: the stages before it were found by running the same calls.
