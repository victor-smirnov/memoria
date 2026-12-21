# Series 14: adversarial review of extensions, FTS, partitions, pg-boss, X1, X2

Status: done 2026-12-19 (started after R2b closed docs/sql-fts-extensions-design.md's plan); 29 defects fixed.
Rounds N-R1 to N-R10 over docs/sql-fts-extensions-design.md (E1, R1–R2b, L1, FTS1–FTS4,
P1a–P1c4 with E1–E4, X1, X2) and docs/sql-pgboss-design.md (PB1–PB5). Each round tries
to break what its part promises: hostile inputs compared with PostgreSQL 19 by pgdiff
where PostgreSQL has the feature, failures and races where it is the stores' or the
server's. It fixes what breaks, with a test, and logs what held. A round's inputs are
kept in tests/pgdiff/inputs (`*_hostile.sql`), its known differences in
tests/pgdiff/expected.

## Plan

| round | focus |
|---|---|
| N-R1 | E1, R1, R2, R2b: CREATE / DROP / ALTER EXTENSION (schemas, CASCADE, dependents, in transactions, reopen), pg_trgm's functions and settings at their edges (empty, one character, multibyte, case, thresholds 0 and 1), its indexes against scans (`%`, LIKE / ILIKE escapes, `~` / `~*` with lookarounds, back references, anchors, huge alternations, invalid patterns), indexes over varchar, NULLs, updates in transactions |
| N-R2 | FTS1: tsvector / tsquery input and output (quoting, weights, positions over 16383, duplicates, empty), operators (`<->` distances, `!`, prefix, phrase normalization), ts_rank / ts_rank_cd, setweight, strip, ts_delete, ts_filter, tsquery_phrase, ts_rewrite |
| N-R3 | FTS2, FTS3: the parser's tokens (URLs, emails, hyphenated words, numbers, XML, multibyte), dictionaries (snowball languages, stop words, synonym / thesaurus / ispell files, a missing file, --tsearch-data), user configurations (ALTER MAPPING, DROP ... CASCADE, a dictionary in use), ts_headline options, the triggers |
| N-R4 | FTS4 and expression indexes: GIN over tsvector with weights and prefixes against scans, expression indexes over to_tsvector with configurations, their immutability checks, NULLs, updates, rollbacks, reopen of each store |
| N-R5 | P1a, P1b: updatable views (WITH CHECK OPTION local / cascaded, nested views, INSTEAD OF over auto-updatable, RETURNING, column lists, security_barrier), partition bounds (list with NULL and DEFAULT, range with MINVALUE / MAXVALUE and multi-column, hash moduli and remainders), overlaps, routing, a row fitting no partition |
| N-R6 | E1–E4, P1c1: physical partitions under load: cross-partition UPDATE, pruning (stable and immutable expressions, parameters, NULLs, IS DISTINCT), ATTACH / DETACH with rows outside the bound, DEFAULT partitions' re-checks, leaf column orders through every DML and COPY, reopen of OLTP and SWMR |
| N-R7 | P1c2, P1c3, P1c4: partitioned indexes and keys (unique across partitions, ON CONFLICT, ATTACH of a matching index, DETACH), triggers (clones, ROW / STATEMENT, transition tables, a cross-partition move), foreign keys (to and from partitioned tables, ON DELETE actions, ATTACH / DETACH with references) |
| N-R8 | PB1–PB5: column definition lists, json_to_record(set) and jsonb_ forms with nested records, sha224..sha512 over bytea, bit / varbit (lengths, casts, operators, shifts, substring, overlay), INCLUDE indexes, REINDEX forms, pg_stat views, xid |
| N-R9 | X1: pg_temp functions as an attacker: search_path tricks (pg_temp first, a permanent function of the same name), SECURITY DEFINER, views and permanent objects depending on temporary functions, another session, DISCARD, a rollback of the CREATE |
| N-R10 | X2: snapshot export / import hostile: identifiers forged, an exporter ending mid-import, imports across databases and threads, DDL after the export, isolation and read-only combinations, a subtransaction, many exports, msqld --threads on OLTP and SWMR |

## N-R1: E1, R1, R2, R2b (2026-12-19)

Input: tests/pgdiff/inputs/trgm_hostile.sql, 203 of 204 units equal to PostgreSQL 19.
It covers CREATE / DROP / ALTER EXTENSION (unknown names, twice, IF [NOT] EXISTS,
schemas, versions, a rollback of the CREATE, dependents with RESTRICT and CASCADE),
pg_trgm's functions at their edges (empty strings, one character, punctuation,
multibyte case, NULLs, every distance operator), its settings (bounds, junk, SET
LOCAL, set_limit / show_limit), LIKE / ILIKE / `=` / `~` / `~*` / `%` through a GIN
and a gist index against PostgreSQL's rows (escapes, `ESCAPE`, lookarounds, back
references, word boundaries, embedded options, ARE / BRE / ERE / literal prefixes,
invalid patterns, prepared patterns, ANY / ALL), a transaction's changes, operator
classes on wrong methods and types, and an extension in a schema off the search path.

Defects fixed:
1. `DROP EXTENSION pg_trgm, pg_trgm` failed with an internal "no extension N"
   (dropped twice); an object named twice is dropped once.
2. A view calling pg_trgm's function or operator did not depend on the extension:
   DROP EXTENSION dropped the extension under it (the view then failed), CASCADE left
   it. The view is a dependent now (PostgreSQL's DETAIL "view v depends on function
   similarity(text,text)", CASCADE's "drop cascades to view v"): Binder::used_exts
   records the objects bound.
3. pg_trgm's functions and operators were found unqualified with the extension's
   schema off the search path; now 42883, the functions with PostgreSQL's DETAIL "A
   function of that name exists, but it is not in the search_path.".
4. `OPERATOR(ext.%)` with the extension in `ext` was 42725 "operator is not unique";
   a qualified operator is the schema's.
5. `SET pg_trgm.no_such_setting = 1` made a placeholder; with the extension made its
   prefix is reserved (42602, "\"pg_trgm\" is a reserved prefix.").
6. `CREATE INDEX ... USING btree (s gin_trgm_ops)` was accepted: a btree or hash
   index's operator classes are its method's now (42704), the list shared with the
   partition key's check (btree_hash_opclass).
7. A GIN index's operator class was not resolved by schema: `gin_trgm_ops` with the
   extension off the search path was accepted, `ext2.gin_trgm_ops` refused. Now as
   ResolveOpClass. "operator class X has no options" names pg_trgm's qualified (the
   build's restricted search path).
8. "operator does not exist" named the operands' types after an unknown took the
   other's (`text % text` for `s % 'x'`); now as written (`text % unknown`).

Held: every function and operator's result, the settings' checks, the index's rows
for every pattern (the graph of R2b included), a transaction's changes and rollback.
Known difference (D): pg_indexes writes an operator class off the search path
unqualified.

## N-R2: FTS1 (2026-12-19)

Input: tests/pgdiff/inputs/fts_hostile.sql, 135 units equal to PostgreSQL 19. It
covers tsvector input (empty, blanks, duplicates, positions 0, 16383, 16384 and
beyond, unordered and repeated positions, weights A–D and a bad one, quoting and
backslashes, unterminated strings, more than 256 positions, a 2048-byte lexeme,
multibyte), comparisons and `||` with weights and positions shifted; tsquery input
(precedence, `!` chains, `<N>` distances 0, 16384 and negative, phrases over and /
or / not, prefixes with weights, every syntax error), numnode, querytree, `&&` / `||`
/ `!!` with empty queries, tsquery_phrase, `@>` / `<@`; `@@` over phrases with
positions and without, negations inside phrases, prefixes, weights, empty vectors and
queries, NULLs and the text forms; setweight / strip / ts_delete / ts_filter /
tsvector_to_array / array_to_tsvector / unnest with NULLs and bad weights; ts_rank and
ts_rank_cd with weight arrays short, long, NULL and out of range, every normalization
bit; ts_rewrite by pairs and by a query (wrong shapes, NULLs, no rows, not SQL);
to_tsquery / plainto / phraseto / websearch_to_tsquery at their edges.

Defects fixed:
1. A tsquery literal of no lexemes (`''::tsquery`, `numnode('')`) gave no NOTICE
   "text-search query doesn't contain lexemes" (FTS1's known divergence). The binder
   gives it now at the literal (Binder::empty_tsquery_notice into
   Storage::bind_notices, which bind() points at the statement's parse_notices; its
   next run gives them first, as PostgreSQL's parse analysis). fts1_types 2 units and
   fts4_indexes 1 unit FIXED.

Held: every value's input, output and error, every operator and function's result,
ranks to the last digit, ts_rewrite's forms. Not as PostgreSQL's: a value cast at run
time gives no such NOTICE.

## N-R3: FTS2, FTS3 (2026-12-19)

Input: tests/pgdiff/inputs/fts_config_hostile.sql, 153 of 157 units equal to
PostgreSQL 19. It covers the default parser's tokens (URLs with users, ports, queries
and fragments, emails, hyphenated words, numbers of every form, tags and entities,
paths, multibyte scripts, versions, blanks, a thousand words), ts_parse and
ts_token_type with unknown parsers and types; the built-in configurations of five
languages, stop words in vectors, queries and phrases, ts_lexize at its edges,
default_text_search_config; user dictionaries (every template, unknown options,
templates and files, ALTER of options, RENAME), configurations (COPY, PARSER, both,
mappings added twice, for unknown tokens, ALTER / REPLACE / DROP MAPPING, a dropped
dictionary in use with and without CASCADE, a rolled-back CREATE, a configuration in
another schema named by a generated column); ts_headline's options at and past their
bounds, phrases, negations, prefixes, json and jsonb; tsvector_update_trigger with
wrong arguments, columns, types, events and levels, tsvector_update_trigger_column.

Defects fixed:
1. DROP SCHEMA without CASCADE listed a text search object of the schema but not what
   names it in an expression (a generated column's to_tsvector('tss.c5', ...)), whose
   lines PostgreSQL's DETAIL has. And those lines (DROP TEXT SEARCH ... too) said
   "table t depends on text search configuration c5": now "column v of table t depends
   on text search configuration tss.c5" (a column's default or generated expression
   its column's; the object as getObjectDescription names it).

Held: every token, lexeme, dictionary and configuration result and error, the
headlines, the triggers' errors. Known differences (D): a missing dictionary file's
path is the engine's built-in share/tsearch_data/; an OID in a unique key's DETAIL;
DROP SCHEMA ... CASCADE of a configuration an expression names stays refused (FTS3a),
as `regconfig` columns of tables (not in the input).

## N-R4: FTS4 (2026-12-19)

Input: tests/pgdiff/inputs/fts_index_hostile.sql, 102 of 103 units equal to
PostgreSQL 19: `@@` through a GIN, a gist and an expression index against
PostgreSQL's rows (weights, prefixes with weights, negations at every depth, phrases
with and without positions, a negation inside a phrase, empty and NULL queries,
stop-word queries, `@@@`, the commuted form, to_tsvector with and without a
configuration, a configuration column, prepared queries), a transaction's writes and
rollback, NULLed vectors; index definitions (a mutable expression, an unknown
configuration, wrong types and operator classes, siglen bounds, several keys, UNIQUE,
ASC / DESC / NULLS, setweight and `||` expressions), ALTER COLUMN TYPE and DROP COLUMN
under them, REINDEX, TRUNCATE; gist tsquery_ops's `@>` / `<@`. And a law on the file
stores (sql_tsearch_test.cpp "... across reopens of each store": OLTP and SWMR, GIN,
gist and an expression index against the scan through four reopens with writes
committed and rolled back).

Defects fixed:
1. `USING gin (v DESC)` (gist, ASC, NULLS FIRST / LAST too) was accepted; now
   ComputeIndexAttrs' 0A000 "access method \"gin\" does not support ASC/DESC options"
   (NULLS FIRST/LAST) at the key (Stmt::index_order_written).
2. `EXECUTE q('')` lost its argument's NOTICE (the target's notices replaced the
   EXECUTE's own); they follow them now.

Held: every row through each index and after reopens, the definitions' errors.
Known differences (D): pg_indexes deparses an index expression without its constants'
casts (FTS4); a partial GIN index stays refused (not in the input).

## N-R5: updatable views, partition bounds (2026-12-19)

Input: tests/pgdiff/inputs/views_parts_hostile.sql, 158 of 158 units equal to PostgreSQL
19: auto-updatable views (column lists, renamed and computed columns, a generated
column below, LOCAL and CASCADED CHECK OPTION through two levels, RETURNING, ON
CONFLICT through a view), every reason a view is not auto-updatable,
information_schema's updatability, INSTEAD OF triggers (on a table, FOR EACH
STATEMENT, BEFORE on a view refused), security_barrier, check_option by WITH and
ALTER VIEW SET / RESET; partition bounds: LIST with NULL and DEFAULT (two DEFAULTs,
overlaps, an empty list, wrong types, expressions, a column reference), multi-column
RANGE with MINVALUE / MAXVALUE (empty, reversed, overlapping, a value after
MINVALUE), HASH moduli (not dividing, remainders out of range, negative, a DEFAULT),
rows routed and rerouted by UPDATE, a row fitting no partition by INSERT, INSERT ...
SELECT, COPY, UPDATE, ON CONFLICT and through a partition directly; satisfies_hash_partition at its edges. And a law (sql_partitions_test.cpp "satisfies_hash_partition holds for a row's leaf only": random rows of one- and two-key hash trees, NULLs among the keys, satisfy their leaf's modulus and remainder and no other's).

Defects fixed:
1. A write through a view whose columns rename the table's failed with 42703 when
   the table had a generated column (also a CHECK, an index expression, a row
   policy): their expressions were bound over the view's names
   (Binder::bind_over_base binds a table's own expressions over its columns).
2. `REMAINDER -1` was "remainder for hash partition must be specified" (-1 was the
   unset mark); now the syntax error at "-" as for any negative.
3. satisfies_hash_partition() did not exist, though pg_get_partition_constraintdef
   writes it for a hash partition; now PostgreSQL's (its checks and errors, the row
   hash routing uses: partition_row_hash).
4. A modulus or remainder past int32 was taken; now the syntax error at it
   (PostgreSQL's grammar has no such Iconst).

Held: CHECK OPTION through levels, every not-updatable reason and
information_schema's view of it, INSTEAD OF triggers' rules, the bounds' every check,
routing by every path. Known differences: none.

Found on the way: rowsecurity's units 474 and 475 (an INSERT into a simple view
over a table with row policies) are equal now, by defect 1 (the policies' expressions
had been bound over the view's names); removed from its .diffs. msqld.protocol_swmr
failed once in the full run ("a reader beside another's write does not wait", a
timing check under the run's load) and passed alone.

## N-R6: physical partitions, pruning, ATTACH / DETACH, leaf orders (2026-12-19)

Input: tests/pgdiff/inputs/parts_phys_hostile.sql, 165 of 165 units equal to
PostgreSQL 19: a tree two levels deep with leaves of their own column orders and a
dropped column (attached), rows read through the root, a sub-tree, ONLY and a leaf;
pruning by =, <, BETWEEN, IN, = ANY, OR, IS NULL, NOT, casts that keep or lose it,
prepared parameters (NULL too), subqueries and stable expressions; count(*) of trees,
leaves and ONLY inside transactions, savepoints and a TRUNCATE rolled back; UPDATEs
moving rows between leaves of other orders with RETURNING, through a leaf (refused
out of its bounds), in a transaction rolled back; ATTACH of tables of wrong columns,
types, extra columns, rows outside the bound, rows the DEFAULT holds, overlaps, a
table into itself and into its own partition, a temporary table, a view and a
materialized view; DETACH of what is not a partition, CONCURRENTLY, FINALIZE, in a
transaction; pg_class / pg_inherits / pg_partition_tree / ancestors / root; column
DDL over the tree (ADD with a default, RENAME, DROP, on a leaf, of a key column,
TYPE of a key column at any level, NOT NULL); ALTER TABLE ONLY of a partitioned
table with partitions and without; TRUNCATE of a sub-tree and ONLY; DROP of a leaf,
a sub-tree and the tree.

Defects fixed:
1. ALTER TABLE ONLY of a partitioned table with partitions changed the whole tree:
   ADD / DROP / TYPE / RENAME COLUMN, identity ADD / SET / DROP, DROP EXPRESSION and
   ADD CHECK are PostgreSQL's 42P16 refusals now ("column must be added to child
   tables too", "cannot drop column from only the partitioned table when partitions
   exist" with its HINT, ...); without partitions they are taken.
2. ATTACH PARTITION of a view or a materialized view was "\"vv\" is not a table";
   now "ALTER action ATTACH PARTITION cannot be performed on relation" with its
   DETAIL.
3. ALTER COLUMN TYPE of a partition key column had no position (now the column's,
   Stmt::column_pos).

Held: the leaves' rows and orders through every read, pruning's rows, count(*)'s fast
path in transactions, every ATTACH / DETACH check, the catalogs. Known differences:
none.
4. ALTER COLUMN TYPE of a partition's column ("cannot alter inherited column") had no
   position either (p1b_partitions' units 153 and 159 equal now).

## N-R7: a tree's indexes, keys, triggers and foreign keys (2026-12-19)

Input: tests/pgdiff/inputs/parts_objs_hostile.sql, 145 of 153 units equal to
PostgreSQL 19: keys that lack the partition key at a level below, a unique index on
an expression and a partial one, keys' violations within a leaf and across leaves,
moving UPDATEs into a duplicate, ON CONFLICT by columns and by constraint through the
tree; pg_constraint / pg_index / pg_inherits of the clones; CREATE INDEX ON ONLY,
ATTACH of indexes of other expressions, predicates, collations, operator classes,
INCLUDE, uniqueness, DESC and NULLS FIRST (PostgreSQL attaches those: indoption is
not compared), a second index for one partition, a partition's index to the wrong
parent, DROP of an attached index, REINDEX, an index matched at ATTACH PARTITION;
row and statement triggers through two levels with WHEN and UPDATE OF, a leaf's own,
INSTEAD OF on a table, clones' rename / drop / disable / enable, CREATE OR REPLACE
on a clone; foreign keys from a tree (validation at ADD, CASCADE, a clone dropped,
DETACH and ATTACH with rows that violate) and to it (ON UPDATE CASCADE across
leaves, ON DELETE SET NULL, DETACH of a referenced partition, TRUNCATE).

Defects fixed:
1. DETACH of a partition still referenced named the referenced columns in its
   DETAIL ("Key (id, k)=..."); PostgreSQL's names the referencing ones (ri_ReportViolation's
   partgone), now so.

Held: keys within leaves and across, the clones in the catalogs, ATTACH's every
definition check, the triggers' order and levels, the keys' actions through the tree.
Known differences (D): EXCLUDE constraints are not in the engine; USING hash is a
btree index (F23), so it attaches to a btree parent; transition tables and constraint
triggers are refused (F5).

## N-R8: pg-boss's features, PB1–PB5 (2026-12-19)

Input: tests/pgdiff/inputs/pgboss_hostile.sql, 104 of 119 units equal to PostgreSQL
19: column definition lists over json(b)_to_record(set) (missing keys, nulls, case,
nested objects and arrays into text, int[], jsonb, json, char(n) / varchar(n)
overflow, dates, intervals, booleans; arrays, objects and scalars where the other is
wanted; NULL; LATERAL; a list missing, wrong, redundant, repeated; WITH ORDINALITY),
a SQL function returning SETOF record; sha224..sha512 of text, bytea and NULL;
bit / varbit input, lengths, casts to and from integers, operators, shifts past the
length and negative, functions, aggregates, comparisons, columns of each, an index;
INCLUDE (repeated, an expression, a key column, a GIN index, an unknown column, on
keys, ON CONFLICT by an INCLUDE key, DROP / ALTER of an included column); REINDEX of
every kind and option, of the wrong kind of relation, in a transaction block,
CONCURRENTLY; the statistics views; xid8 and the transaction-ID functions.

Defects fixed:
1. A column definition list naming a column twice was taken; now heap.c's 42701
   "column name \"a\" specified more than once" (no position).
2. WITH ORDINALITY with a column definition list gave a null column and the
   ordinality; now 42601 "WITH ORDINALITY cannot be used with a column definition
   list" at the list, with its HINT.
3. jsonb_to_recordset of a scalar or an object said "on a scalar" / "on an object";
   PostgreSQL 19's jsonb says "on a non-array" (json keeps "on an object").
4. REINDEX INDEX of a table and REINDEX TABLE of an index were taken; now 42809
   "\"ri\" is not an index", "\"ri_b\" is not a table or materialized view".

Held: the record functions' values and errors, the digests, every bit operation, the
INCLUDE keys' uniqueness and catalogs, REINDEX's checks in ExecReindex's order.
Known differences (D): a row violating two unique keys names the engine's first
(primary key, constraints, unique indexes; PostgreSQL's by index OID, and keys keep
no creation order); int2vector (indkey) shown as an array; REINDEX (VERBOSE) gives no
INFO lines; xid8 and the transaction-ID functions (pg_current_xact_id, txid_current,
pg_xact_status) are not in the engine (pg-boss uses none).

## N-R9: functions and procedures in pg_temp, X1 (2026-12-19)

Input: tests/pgdiff/inputs/pgtemp_fns_hostile.sql, 93 of 110 units equal to PostgreSQL
19: temporary functions called qualified and refused unqualified whatever the search
path, a permanent function of the name beside them, pg_proc, visibility, regproc /
regprocedure / to_regproc; overloads, CREATE OR REPLACE with another result, RENAME
(to its own name too), SET SCHEMA in and out, volatility, COMMENT, OWNER; procedures
by CALL, PL/pgSQL set-returning and recursive functions, a temporary trigger function
on a temporary and a permanent table, DROP with and without CASCADE; views, defaults
and checks calling a temporary function; made, dropped and rolled back in
transactions and savepoints; DISCARD TEMP; quoted names, another session's
pg_temp_N, pg_toast; user aggregates and operators in pg_temp.

Defects fixed:
1. A temporary function was named unqualified in DROP's error and DETAIL ("function
   trg()") and in CREATE OR REPLACE's HINT ("Use DROP FUNCTION f(integer) first.");
   PostgreSQL's format_procedure qualifies it (never visible): "pg_temp_1.trg()".
2. ALTER FUNCTION ... RENAME TO its own name was taken; now 42723 "function f(integer)
   already exists in schema" (IsThereFunctionInNamespace sees it too).
3. ALTER FUNCTION ... SET SCHEMA into or out of a temporary schema: CheckSetNamespace's
   words now ("cannot move objects into or out of temporary schemas").
4. ALTER FUNCTION ... OWNER TO CURRENT_USER (SESSION_USER) looked for a role named so;
   now a role specification.

Held: the law X1-L1's cases, the functions' lookup and visibility, their
dependents, transactions. The law's model had a RENAME to a function's own name taken;
now PostgreSQL's 42723 (sql_pg_temp_functions_test.cpp). Known differences (D): DISCARD
TEMP drops the session's temporary schema (PostgreSQL keeps it, so pg_temp.f() is
42883 there, 3F000 here); a pg_temp_N of no session is "of other sessions" (the
engine sees no other session's temporary schemas); a function's dependents are listed
by RID, permanent before temporary (no creation order across the two); user
aggregates and operators are not in the engine; a ROLLBACK TO after a temporary
object's change is refused (SS: the session's store has no savepoints); no pg_toast
schema.

## N-R10: pg_export_snapshot and SET TRANSACTION SNAPSHOT, X2 (2026-12-19)

Input: tests/pgdiff/inputs/snapshot_hostile.sql, 95 of 100 units equal to
PostgreSQL 19, one session's paths: exports outside a block, in each isolation level,
read only, after writes, twice in one transaction, in a savepoint and after its
RELEASE, in DO with and without an EXCEPTION block, in SQL and PL/pgSQL functions;
imports outside a block, after a query, in a savepoint, with malformed, empty, path-like
and overlong IDs, with ISOLATION LEVEL before and after SNAPSHOT, in SET SESSION
CHARACTERISTICS and START TRANSACTION, in DO and a procedure; exports ended by their
statement and transaction; EXPLAIN and PREPARE of pg_export_snapshot. And two and
three sessions by psql against msqld on OLTP, SWMR and --threads 4 (the same results
on each, PostgreSQL's): an import sees the exporter's rows and catalog after another
session's insert and CREATE; two importers of one export, the exporter committing
between them (the second 22023); the read-only and serializable checks; an export
ended by its session's end; an export after a released savepoint; an import into
another database's session (0A000).

Defects: none.

Known differences (D): the default isolation is SERIALIZABLE, so an import outside a
block or after a plain BEGIN passes the isolation check (X2); an empty ID is "does not
exist" (PostgreSQL reads its snapshot directory); EXPLAIN's shape; built-in functions
are not rows of pg_proc. An importer's write is on the head (X2-L3: it sees rows
committed after the exporter's snapshot; PostgreSQL's REPEATABLE READ importer sees
its snapshot and its own rows). Seen again, not X2's (its "found on the way"): msqld
on the memory store holds the database for an open reading transaction, another
session's statements wait for it (55P03 at the lock timeout), BEGIN included.

## The series

Ten rounds, 29 defects fixed (N-R1 8, N-R2 1, N-R3 1, N-R4 2, N-R5 4, N-R6 4, N-R7 1,
N-R8 4, N-R9 4, N-R10 none), ten hostile inputs (1,404 units, the known differences
each in its .diffs), three laws added (FTS4's on the file stores through reopens,
satisfies_hash_partition against routing, the X1 law's RENAME). What the rounds left
open, none of them the series' parts' promise: EXCLUDE constraints, user aggregates
and operators, transition tables and constraint triggers, xid8 and the
transaction-ID functions, int2vector, a unique violation's order between keys,
DISCARD TEMP keeping the temporary schema, the memory store's msqld holding the
database for a reading transaction.
