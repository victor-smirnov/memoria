# PostgreSQL gaps: the plan to close them

Status: approved 2026-12-16 (the user: «догоним функционал»), in progress. A probe of 64
PostgreSQL constructs against msqld (2026-12-16) and the findings table of
docs/sql-testing-plan.md give what is missing; the user chose what is built.

## 1. Scope

Built, in this order (an ORM's or a migration tool's needs first):

| phase | what | findings |
|---|---|---|
| G1 | `UPDATE ... FROM`, `DELETE ... USING` | F29 |
| G2 | `ALTER TABLE`: `ADD CONSTRAINT` (PRIMARY KEY, UNIQUE, CHECK, FOREIGN KEY), `DROP CONSTRAINT`, `ALTER COLUMN TYPE [USING]`, `SET / DROP NOT NULL`; zero-column tables | F27, F35 |
| G3 | `CREATE TYPE` (enum, composite), `CREATE DOMAIN`, `ALTER TYPE ... ADD VALUE`, `DROP TYPE / DOMAIN` | F26 |
| G4 | generated columns (`GENERATED ALWAYS AS (...) STORED`) — done 2026-12-16 | |
| G5 | `gen_random_uuid()`; an error's SCHEMA / TABLE / COLUMN / CONSTRAINT / DATATYPE NAME fields; CONTEXT where missing — done 2026-12-16 | F14, F59 |
| G6 | `MERGE` (PostgreSQL 17's, with RETURNING); `WITH` before `INSERT / UPDATE / DELETE / MERGE`, data-modifying CTEs — done 2026-12-16 | |
| G7 | roles: `CREATE / ALTER / DROP ROLE`, `GRANT / REVOKE` on tables, schemas, functions, sequences; privileges checked | |
| G8 | windows: the `WINDOW` clause, frame `EXCLUDE` | F28 |
| G9 | time: `AT TIME ZONE`, infinite intervals | F33, F46 |
| G10 | indexes: on expressions, partial (`WHERE`), `DESC` / `NULLS FIRST` kept; `COMMENT ON`; `WITH (storage parameters)` taken | F11, F35 |
| G11 | materialized views (`CREATE / REFRESH / DROP MATERIALIZED VIEW`) | |
| G12 | multidimensional arrays, lower bounds | F34, F49 |
| G13 | advisory locks (`pg_advisory_lock` and the rest); `EXPLAIN EXECUTE`, `CREATE TABLE ... AS EXECUTE` | F13 |
| G14 | range types (`int4range` ... `tstzrange`, multiranges), their operators and functions | |
| G15 | ICU collations (`CREATE COLLATION`, `"und-x-icu"`, ...), nondeterministic ones | |
| G16 | row-level security (last) | |
| G17 | `regprocedure`, `to_regprocedure` (found running a Prisma CRM's test suite, 2026-12-16) | |

Not built (the user, 2026-12-16): XML; `CREATE EXTENSION` (another mechanism will come);
rules; full-text search (later); `TABLESAMPLE`; `CLUSTER`; `LOCK TABLE` (transactions are
serialized); `PARTITION BY`, `INHERITS`; GiST (separate work).

## 2. Method

Each phase: its design note in this document (decisions, laws where there are), the
feature, its tests (unit, pgdiff against PostgreSQL 19 where the output is comparable,
msqld), the findings table updated, a commit. A phase that changes the catalog's format
says so and is in the golden snapshots.

Found on the way and added: `WITH ...` before `INSERT`, `UPDATE`, `DELETE` (G6, with
MERGE: a data-modifying statement's CTEs).

## 3. Phases as built

### G1. UPDATE ... FROM, DELETE ... USING (2026-12-16)

PostgreSQL's meaning: a target row is written when the FROM items have a row the WHERE
joins it with; when there are several, one of them, unspecified (the first found here).
A target row is written once.

**Plan.** The statement becomes two:
- J = `SELECT <the target's key>, <the FROM columns SET and RETURNING read> FROM target,
  F... WHERE W`, bound and planned as any query: W's equalities make a hash join, an index
  of F is used as in a SELECT. Its rows, the first of each key, go to a hash table
  (`FromJoin`: `Rows` own their strings, a `RowIndex` by the key's hash).
- The UPDATE or DELETE of the target alone. Its WHERE is W's conjuncts that read no FROM
  item (an index of the target finds the rows by them); a row is hit when J has its key.
  SET values and RETURNING items read the FROM columns as hidden columns (`\x01f<n>`)
  after the target's own, the row's J values.

The key: the primary key, else a unique key of NOT NULL columns, else every column. Rows of
equal values in a table with no key are told apart by nothing, and need not be: they join
the same F rows, and each is written.

Names as PostgreSQL's: a column of both the target and F, unqualified, is 42702 (in SET's
values and RETURNING here, in W by J's binding); the target's name again in FROM, 42712.
`RETURNING *` is the target's columns and then F's; `RETURNING f.*` F's item's. The target's
alias needs no AS. A view's INSTEAD OF triggers with FROM: 0A000 (not built).

Also fixed: `argument of WHERE must be type boolean` and an unknown SET column now carry
their positions (PostgreSQL's LINE and caret), in SELECT too.

**Cost** (build/dev, 100,000 target rows, 100,000 F rows, one each, msqld):

| statement | F's key indexed | not indexed |
|---|---|---|
| `UPDATE ta SET v = v + tb.d FROM tb WHERE ta.id = tb.id` | 1.48 s | 1.30 s |
| the same by correlated subqueries (SET = (SELECT ...) WHERE EXISTS) | 1.60 s | > 300 s |
| `UPDATE ta SET v = v + 1` (no FROM) | 1.47 s | |
| the join alone (`SELECT count(*) ... JOIN`) | 0.06 s | |

The join costs little beside the writes. J's rows are held in memory (one per target row
hit); they do not spill (work_mem: open, as for the statement's other row sets).

Tests: tests/pgdiff/inputs/update_from.sql (equal to PostgreSQL 19's, errors included).

### G2. ALTER TABLE (design 2026-12-16)

A table's definition is its SQL: the CREATE TABLE and the ALTER TABLEs since, replayed at
a load (`apply_alter`, T-h). G2 keeps that model; each new action is a step of the replay.

- **Several actions** (`ALTER TABLE t ADD a int, ALTER b SET NOT NULL, ...`): the actions
  run in order in one statement (an error undoes them all, the statement's). Each is
  written to the table's SQL as an ALTER TABLE of its own, so the replay sees one action a
  statement, as now.
- **SET / DROP NOT NULL**: SET reads the column's values (23502 when one is NULL: PostgreSQL's
  `column "c" of relation "t" contains null values`); DROP of a primary key's column is
  42P16, of an identity column 42P16 (PostgreSQL's). No rows are written.
- **ADD PRIMARY KEY / UNIQUE**: the key is the table's own, as CREATE TABLE's (in its SQL:
  pg_constraint shows it, DROP CONSTRAINT drops it, a primary key is the first key and its
  columns NOT NULL). The rows are checked first (a duplicate: 23505 `could not create unique
  index "k"`, DETAIL `Key (a)=(1) is duplicated.`; a NULL in a primary key's column: 23502),
  then the table is rebuilt (`Storage::rebuild`: its containers made again, as an ADD COLUMN
  with a default does now; a primary key of one integer column makes the table clustered by
  it, as CREATE TABLE's does). The rebuild writes the table again: O(rows), as PostgreSQL's
  index build reads it. `USING INDEX`: refused (0A000).
- **ADD CHECK**: the rows are checked (23514, PostgreSQL's message and DETAIL), the check
  written to the SQL; NOT VALID: not checked now, VALIDATE CONSTRAINT checks them.
- **DROP CONSTRAINT** of a key: the key removed from the definition, the table rebuilt
  without its container; a key a foreign key references: 2BP01 unless CASCADE (the foreign
  keys dropped).
- **ALTER COLUMN TYPE [USING expr]**: each row's value converted (the assignment cast, or
  USING's expression over the old row), the table rebuilt; the column's default converted
  (an error when it cannot be: 42804, PostgreSQL's); a check or a key over it kept and
  checked again; a view reading the column: 0A000 (PostgreSQL's `cannot alter type of a
  column used by a view or rule`); an index: rebuilt.
- **Zero-column tables** (`CREATE TABLE t ()`, a table whose last column is dropped): rows
  of no values, counted.

**G2a as built (2026-12-16).** Several actions (RENAME COLUMN alone, as gram.y's); SET /
DROP NOT NULL; zero-column tables (`CREATE TABLE t ()`, the last column dropped). Found on
the way: `SELECT` with no items (`SELECT FROM t`, `SELECT;`) was taken as `SELECT *` (the
lowering's TABLE form); it gives rows of no columns now. Such a result has a RowDescription
of no fields (msqld; `Statement::returns_rows`), and msql prints psql's `--`. Tests:
pgdiff alter_table_g2.sql (equal), unit `[alter]` (the actions replayed at a load, memory and
OLTP stores).

**G2b as built (2026-12-16).** ADD PRIMARY KEY / UNIQUE / CHECK [NOT VALID], VALIDATE
CONSTRAINT of a check, DROP CONSTRAINT of a key (CASCADE drops the foreign keys on it),
as designed above; an unnamed key's or check's name is chosen at the run (past the schema's
relations) and written in the table's SQL, so a load replays the same names. CREATE TABLE's
keys and checks are named by the same functions (`table_key`, `check_name`). pg_constraint's
`convalidated` is a check's. A known difference: a row two keys refuse names the primary
key's (it is checked first: the table's first key), where PostgreSQL names the key whose
index was made first. Tests: pgdiff alter_constraints_g2.sql, unit `[alter]` (a load:
memory and OLTP stores; a primary key added makes the table clustered).

Found on the way: the work_mem tests' children ended by `_exit` with their database open;
under MEMORIA_SQL_STORE=oltp|swmr each left a 110 MB store in /dev/shm (55 GB had gathered,
and tests failed with ENOSPC). The children close it first now.

**G2c as built (2026-12-16).** ALTER [COLUMN] c [SET DATA] TYPE t [USING e]: each row's
value converted by an assignment cast of the column or of USING's expression over the old
row (42804 with PostgreSQL's messages and hints when there is none); the default checked
against the new type; the rows checked with PostgreSQL's messages of a table's rows (23502
`contains null values`, 23514 `is violated by some row`, 23505 `could not create unique
index`); a foreign key's columns still comparable (42804); a view whose columns the change
changes: 0A000 (a view reading the column elsewhere is bound again, more permissive than
PostgreSQL); an identity column only to an integer type. The table is rebuilt (its keys'
and indexes' containers made again). `type` and `data` are words of the grammar now (and
names still). An error of a check's binding has no position in the ALTER's text
(`placeless`). Tests: pgdiff alter_type_g2.sql (equal), unit `[alter]` (a load). G2 done.

**H-R2 (2026-12-17).** Changes from the adversarial round
(docs/pg-gaps-cluster-review.md):

- **Passes.** A statement's actions run by PostgreSQL's passes (`alter_pass`, tablecmds.c's
  AlterTablePass), in the statement's order within one pass. The order of the passes:
  1. DROP of all kinds, DROP DEFAULT and DROP NOT NULL;
  2. ALTER TYPE;
  3. ADD COLUMN;
  4. SET EXPRESSION;
  5. SET NOT NULL;
  6. ADD PRIMARY KEY and UNIQUE;
  7. the other constraints and defaults;
  8. the rest.

  So `SET NOT NULL, DROP NOT NULL` leaves the column NOT NULL.
- **ALTER TYPE.** The column's conversion and its default are checked before the table's
  checks and generated columns are bound again.
- **ADD PRIMARY KEY.** The duplicate check runs before the NULL check.
- **Messages.** A key named as an existing relation gives 42P07. An error in a SET
  DEFAULT expression or in an index expression has no position.
- **Views keep their columns, as PostgreSQL's parse tree by attnums does.**
  - CREATE VIEW expands `*` and `t.*` in the stored text (`Binder::ViewText`), so a
    column added to the table later is not the view's.
  - RENAME COLUMN rewrites the views that read the column: each reference the binder
    resolved to it is renamed, and a select item of its bare name gets its old name as
    its alias (`view_text_rewritten`). Before, the rename was refused.
  - Not handled: USING (c) of a join, and a materialized view. A rename that breaks them
    is still refused.
- **RENAME CONSTRAINT** works on a check, a key (its index's name taken: 42P07), a NOT NULL
  constraint and a foreign key. The key's OID changes with its name.
- **NOT NULL constraints keep the name chosen when they were made**, as PostgreSQL's
  (`Column::nn_name`, `name_not_nulls`). A replay names each one with the table's name in
  the ALTER that made it, so a renamed table's constraints keep their names.

Tests: pgdiff alter_hostile.sql (227 units, all equal to PostgreSQL), unit `[alter]` (a
load).

### G3. User types: enums, domains, composites (design 2026-12-16)

A type is a catalog object of kind `type` (its name in the relations' class, as
PostgreSQL's pg_type shares pg_class's namespace for a table's row type): its SQL is
its CREATE TYPE / CREATE DOMAIN and the ALTERs since, replayed at a load like a table's
(T-h). Objects load in OID order, so a type is there before a table that uses it. A
type's PostgreSQL OID is its object's; its array type's is `key_pg_oid(rid, 'a')`.

Names of types resolve through the catalog: `type_named(t, scope)` takes a `TypeScope`
(the storage's types by schema and name, the search path); a name that is no built-in
type is looked up there. The grammar's type names take a schema (`s.mood`). A table's,
a function's and a cast's types resolve so, at the statement and at a load.

**Enums** (G3a). `TypeId::enum_` (appended: the record's and array's bytes keep a field's
`TypeId`), `SqlType::mod` the type's OID. A value is self-describing, so that compare,
hash, keys, arrays and records need no catalog: `s` = an 8-byte order key (big-endian,
sign flipped: bytes order as numbers) then the label. Values compare as bytes (the key
decides: two labels of one type have two keys), print as their label. The order keys of
CREATE TYPE ... AS ENUM ('a', 'b', ...) are i * 2^32; ADD VALUE [BEFORE | AFTER] takes
the middle of its neighbours' (past the last or before the first: 2^32 more or less); a
gap with no middle left: 0A000 (PostgreSQL renumbers; a rewrite of every column of the
type would be needed here). A label's text in (a cast from text or an untyped literal,
assignment) is looked up in the catalog's enum at binding: 22P02 `invalid input value
for enum mood: "x"`. Comparison of two enums of different types, and of an enum and
text without a cast, is refused as PostgreSQL's (42883). Functions: enum_first,
enum_last, enum_range (1 and 2 arguments). ALTER TYPE ... RENAME VALUE rewrites the
tables with a column of the type or an array of it (the labels are in the values);
nested in a composite column: 0A000. pg_type (`typtype` 'e', category 'E'), pg_enum
(`enumsortorder` the order key's rank as float4 is not kept: the key itself as float8).

**Domains** (G3b). A domain is no `SqlType` of its own: values and expressions have its
base type (so a domain over any type costs nothing at run time). A table's column and a
cast name the domain: the column keeps the domain (`Column::domain`, its OID), shown in
pg_attribute (`atttypid` the domain's), information_schema.columns (`domain_name`) and
format_type; a cast `x::d` and an assignment to the column check the domain's
constraints: NOT NULL (23502 `domain d does not allow null values`) and its CHECKs over
VALUE (23514 `value for domain d violates check constraint "c"`). A column of a domain
with no default takes the domain's. CREATE DOMAIN d [AS] base [DEFAULT e] [NOT NULL |
NULL] [CONSTRAINT c CHECK (...)]...; ALTER DOMAIN SET / DROP DEFAULT, SET / DROP NOT
NULL, ADD CONSTRAINT [NOT VALID] (the columns' rows checked), DROP CONSTRAINT, VALIDATE
CONSTRAINT; DROP DOMAIN [CASCADE: the columns dropped, as PostgreSQL's]. A known
difference: `pg_typeof` of a domain column's value is its base type (PostgreSQL's is
the domain), and a function's argument of a domain type is not checked.

**Composites** (G3c). CREATE TYPE t AS (f type, ...): `SqlType{record, mod}` with the
record's shape (P-c) naming the type (its OID in the shape, so that two types of the
same fields are two shapes). A column of it stores the record's bytes; `ROW(...)::t`,
`(c).f`, `(c).*` where records have them; a row's text `(1,x)` cast in; pg_type
(`typtype` 'c', `typrelid` 0 here: no relation of its own), information_schema's
attributes. ALTER TYPE ADD / DROP / ALTER / RENAME ATTRIBUTE (H-R3, below).

DROP TYPE [CASCADE] of all three: a table's column, a function, another type that use
it are dependents (2BP01, DETAIL naming them); CASCADE drops the columns, the functions,
the composites' attributes and the types over it (H-R3).
ALTER TYPE ... RENAME TO, OWNER TO, SET SCHEMA: not built (0A000) in G3.

**G3a as built (2026-12-16).** Enums as designed above: `TypeId::enum_`, the value's bytes
(enum.hpp), descriptions interned (`enum_type`, `enum_desc`); a type is a catalog object
of kind `type` loaded before the tables; its array type's OID given at CREATE and kept in
its document's keys. `type_named(t, scope)`: `Storage` is the `TypeScope` of a statement;
a load resolves a table's unqualified type name in the table's schema, then public, then
any schema. `unmodified(SqlType)` replaces the binder's `SqlType{t.id, -1, t.elem}`: a
record's shape and an enum's description are the type, not a modifier. ADD VALUE gives
the type a new description and retypes the tables' columns (`Storage::redefine_type`);
RENAME VALUE rewrites the tables with a column of the type or of its array (`rebuild`).
pg_type (`typtype` 'e'), pg_enum (`enumsortorder` the key in steps of 2^32, plus 1: 1, 2,
... and the middles, as PostgreSQL's), regtype (and `_name`), format_type, enum_first,
enum_last, enum_range; comparisons, IN, CASE / COALESCE / UNION only within one type.
Cost: compare, hash and format of the other types are untouched (an enum compares and
hashes as bytes, the default branch); `has_bytes` has one more comparison.
Not yet: DROP TYPE ... CASCADE of a type a column has (0A000; PostgreSQL drops the
columns); a function's argument or result of an enum type (functions resolve built-in
types and tables' row types only); ALTER TYPE RENAME TO (0A000), OWNER, SET SCHEMA. Tests: pgdiff enum_g3.sql (equal), unit `[types]`
(a load: memory and OLTP stores).

**G3b as built (2026-12-16).** Domains as designed above. A domain is a `UserType` of kind
'd' (its base type, `base_name` as written, `parent` a base domain's RID, NOT NULL,
default, named checks); a column keeps `Column::domain` and `domain_default` (the default
is the domain's, not shown as the column's in pg_attrdef or column_default, and it follows
ALTER DOMAIN SET / DROP DEFAULT). `Binder::bind_checks` puts the domains' constraints
first, over the column (VALUE renamed), named `"\x01<domain>\x01<check>"` (empty: NOT
NULL), so an INSERT, UPDATE, ON CONFLICT, COPY and ALTER COLUMN TYPE check them where they
check the table's; a cast binds to the base type, then `Fn::domain_check` (base domains'
checks too, the message naming the cast's domain, as PostgreSQL's). ALTER DOMAIN SET NOT
NULL, ADD (not NOT VALID), VALIDATE scan the columns of the domain and of domains over it
(PostgreSQL's messages). DROP TYPE / DOMAIN lists dependents in pg_depend's order
(`type_dependents`: the array's columns, then domains over it and tables by their RIDs).
Catalog: pg_type 'd' (typbasetype a base domain's OID, typtypmod, typnotnull,
typdefault), the array type, pg_attribute's atttypid, information_schema.columns
`domain_*` (data_type USER-DEFINED over a domain, as PostgreSQL's), format_type, regtype.
Cost: none on a table without domain columns (one test of `col.domain` a column at bind).
Not yet: `pg_typeof` of a domain column (the base type); DROP ... CASCADE with dependents
(0A000); pg_constraint rows of domain checks; functions' arguments of a domain type.
Tests: pgdiff domain_g3.sql (equal), unit `[types]` (a load); plpgsql_regress and
plpgsql_varprops units now equal.

**G3c as built (2026-12-16).** Composites: a `UserType` of kind 'c' (its attributes'
types resolved, a domain's RID kept where one is a domain's); its type is
`SqlType{record, mod}`, the shape named (`record_shape(fields, RecordName{oid, array_oid,
name})`, `record_shape_name`), so type_name, pg_type_oid, format_type, pg_typeof and the
column's name of a cast give the type's. `'(1,x)'::t` reads PostgreSQL's record_in text
(`parse_record_text`: quotes, backslashes, an empty field NULL; 22P02 with its DETAILs);
a record to a composite casts field by field (42846 `Input has too many columns.`);
`ROW(...)::t` casts the fields at bind (a literal's error at the literal; the count's at
the `::`, `Expr::op_pos`). Columns of it and of its array are stored (the record's bytes);
`(c).f`, `(c).*` in a select list (expanded to the fields), `UPDATE ... SET c.f = v` (fields
set one after another; `Fn::record_set`, a NULL record's other fields NULL). Catalog:
pg_type 'c' with `typrelid` the type's key 't' (allocated at commit, as a table's row
type's), pg_class `relkind` 'c' and its pg_attribute rows (drivers read a composite's
fields there), the array type. DROP TYPE lists `column f of composite type c depends on
type t` among dependents. Cost: none outside records; a record's type name and OID look
the shape's name up (a map under the shapes' mutex).
Not yet (the attribute commands, INSERT INTO t (c.f) and an enum's change reaching a
composite: H-R3): an attribute's domain checks (its base type's values are taken);
a table's row type as a type name (`ROW(...)::table`); `INSERT ... VALUES (ROW(1,2,3))` to a
composite column fails at run time without a position. Tests: pgdiff composite_g3.sql
(equal), unit `[types]` (a load); 39 plpgsql / polymorphism corpus units now equal.

**G3 user types in functions, as built (2026-12-16).** A function's argument and result
types resolve through the statement's `TypeScope` (the load's: the function's schema, then
public, then any): an enum, a composite (its fields the result's columns, as a table's row
type; an SQL function's final SELECT a whole row `ROW(...)::t` or the columns), a domain
(`Arg::domain`, `Function::ret_domain`: its base type the value's, the arguments and the
result checked by `Binder::domain_checked` at the call). A PL/pgSQL variable of a domain
keeps a bound check (over a row of the value) run at each assignment and at a declaration
without a default (a NOT NULL domain's NULL). `UserType::shown` is the type's name as
format_type shows it (qualified outside public). DROP TYPE / DOMAIN lists a function with an
argument or result of the type (of its array: in the array's group, as pg_depend has it).
Tests: pgdiff typefn_g3.sql (equal), unit `[types]` (a load); 60 plpgsql corpus units now
equal. DROP ... CASCADE of the functions: H-R3.

**G3 after H-R3 (2026-12-17, docs/pg-gaps-cluster-review.md).**
- An enum's value added by a transaction that did not make the type is refused until the
  commit: PostgreSQL's 55P04 `unsafe use of new value`. The label is marked `pending` in
  the type's description, and the commit makes the description again
  (`pending_enums_committed`).
- A type's change reaches what holds it. `Storage::redefine_type` retypes the tables'
  columns of an enum's or a composite's old description (the kind compared, their ids
  being apart) and describes again the composites with an attribute of it (and theirs in
  turn) and the domains over it.
- Data follows through `rewrite_typed`: a column holding the type at any depth (an array,
  a composite's attribute) is rewritten. This covers RENAME VALUE inside a composite and
  the attribute commands.
- ALTER TYPE c ADD / DROP [IF EXISTS] / ALTER [SET DATA] TYPE / RENAME ATTRIBUTE, as
  PostgreSQL's AlterTableCmds of a composite, with its messages. An added attribute is
  NULL in the stored values; a dropped one is removed from them. ALTER ATTRIBUTE TYPE is
  refused while a column holds the type (`cannot alter type "c" because column "t.x"
  uses it`).
- An altered composite's SQL is its CREATE TYPE made again with the attributes' types
  qualified (`composite_sql`), so a load does not replay ALTERs that name types dropped
  since. A load reads a type that fails after the others (one of a type made later).
- INSERT INTO t (c.f, c.g.h) and UPDATE ... SET c.f.g = v assign nested fields. Several
  items of one column are merged, as PostgreSQL's checkInsertTargets allows partial
  assignments.
- DROP TYPE / DOMAIN ... CASCADE drops the dependent columns (ALTER TABLE DROP COLUMN
  CASCADE), the composites' attributes, the functions and the types over it; one NOTICE,
  as PostgreSQL's.
- Domains:
  - a domain's array checks its elements (`Column::domain_elem`, a cast to `d[]`) and its
    literal's error has a position (array_in calls domain_in at the parse);
  - COPY checks a domain column at its input (the CONTEXT names the column);
  - pg_constraint has the domains' rows (contypid, NOT NULL rows `d_not_null`);
  - RENAME CONSTRAINT on a domain uses PostgreSQL's words;
  - a function's lookup tells a domain argument from its base type.
- Dependents within one object are listed last attribute first, as
  reportDependentObjects reads its sorted list backwards.

Known difference: a string literal compared with a composite column reads as the
column's type (PostgreSQL's: `input of anonymous composite types is not implemented`).

### G4. Generated columns (2026-12-16)

`GENERATED ALWAYS AS (expr) [STORED | VIRTUAL]` (PostgreSQL 18's default VIRTUAL). A
column keeps its expression (`Column::generated`, `gen_kind`); both kinds are stored here:
the value is computed at each write, so a read costs nothing and VIRTUAL differs from STORED
only in pg_attribute's `attgenerated` (and DROP EXPRESSION, refused for VIRTUAL as
PostgreSQL's).

**Where it is computed.** `Binder::bind_checks` puts the generated columns' bound
expressions first, named `"\x02<column>"`; `check_row` (now taking the row to write)
evaluates them into the row, then the domains', NOT NULL's and the checks see the values.
Every write that checks a row computes them: INSERT (after defaults and BEFORE triggers, as
ExecInsert's), UPDATE (recomputed always), ON CONFLICT DO UPDATE, COPY FROM, a foreign
key's cascaded writes, ALTER TABLE's rewrites (ADD COLUMN, ALTER TYPE, SET EXPRESSION).

**Laws.** After any write, each generated column's value is its expression over the
row's other columns; a value given for it other than DEFAULT is refused (428C9, INSERT
and UPDATE, PostgreSQL's words); COPY without a column list skips the generated columns
and with one naming them is refused (42P10).

**Definitions checked** (CREATE, ADD COLUMN; PostgreSQL's messages): no subquery
(0A000), no generated column read (42P17, at the reference), immutable
(`immutable_expr`: no now(), random(), nextval(), a non-immutable user function, a date's
or time's text in or out; 42P17), no aggregate, window or set-returning function, not with
DEFAULT or IDENTITY (42601 at the parse). ALTER COLUMN SET / DROP DEFAULT of one: 42601
with PostgreSQL's hint; ALTER TYPE of a column one reads: 0A000; DROP COLUMN of one: 2BP01,
CASCADE drops the generated columns too; RENAME COLUMN rewrites the expressions (copies).
`ALTER COLUMN ... SET EXPRESSION AS (...)` recomputes the rows, `DROP EXPRESSION [IF
EXISTS]` keeps the values.

**Catalog.** pg_attribute `attgenerated` ('s', 'v'), `atthasdef`; pg_attrdef the
expression (key 'd'); information_schema.columns `is_generated` ALWAYS and
`generation_expression`; `column_default` NULL. The deparser now writes a cast of a
non-constant as ruleutils does, `(x)::type`.

**Cost.** None for a table without generated columns (the checks' list unchanged).
Tests: pgdiff generated_g4.sql (equal), unit `[types]` (a load).


**G4 and G5 after H-R4 (2026-12-17, docs/pg-gaps-cluster-review.md).**
- PostgreSQL's restrictions on VIRTUAL columns (0A000): no index, primary key, unique
  constraint or foreign key on one; no domain type; no user-defined type; no user-defined
  function in the expression (at the call, with PostgreSQL's DETAIL).
- A foreign key over a generated column refuses ON UPDATE SET NULL / SET DEFAULT /
  CASCADE and ON DELETE SET NULL / SET DEFAULT (42601).
- A system column in the expression is 42P17 (`cannot use system column`), except
  `tableoid`, which is the table's OID there too.
- A BEFORE trigger's NEW has the generated columns NULL, as ExecBRInsertTriggers sees them.
- DROP COLUMN's DETAIL lists every generated column that reads it, last first.
- ALTER TYPE's "used by generated column" names the one whose dependencies were recorded
  first (`Column::gen_seq`: CREATE's in column order, then ADD COLUMN, SET EXPRESSION,
  its own ALTER TYPE).
- A VIRTUAL column's DROP EXPRESSION has PostgreSQL's DETAIL.
- `LIKE ... INCLUDING GENERATED` (and ALL) copies the expressions. LIKE keeps a domain
  column's domain. INCLUDING INDEXES copies an expression index (was a syntax error),
  its keys' options and its predicate.
- `multiple primary keys` is at the second key (no position after LIKE, as PostgreSQL's).
- uuid: PostgreSQL 19's explicit casts `uuid::bytea` (the 16 bytes) and `bytea::uuid`
  (22P03 `invalid input length for type uuid` with DETAIL `Expected 16 bytes, got N.`).
- PL/pgSQL RAISE ... USING COLUMN / CONSTRAINT / DATATYPE / TABLE / SCHEMA set the
  error's object fields; a re-raise keeps them.
- "during inlining" for an error of a function the inlined body calls is given only when
  the body is immutable (eval_const_expressions folds immutable functions alone).
- The deparser writes COALESCE, NULLIF, GREATEST and LEAST in upper case, as ruleutils'
  own nodes.

Known differences:
- the deparser writes the expression as written: no `'n'::text` for an untyped literal,
  no domain's implicit cast, no pretty mode's dropped parentheses;
- a single-row VALUES in FROM is not pulled up to constants, so no "during inlining"
  there.

### G5. uuid, an error's object, CONTEXT (2026-12-16)

**uuid** (`TypeId::uuid`, OID 2950, array 2951): the 16 bytes in `Value::s`, so order,
hash, keys and storage are the bytes' (PostgreSQL's memcmp order). Input is
string_to_uuid's (braces, upper case, no hyphens, a hyphen after any group of four
digits; nothing else, no spaces); output lower case 8-4-4-4-12; binary send / recv the 16
bytes; casts only from and to text (and the text types). Functions:
`gen_random_uuid()` and `uuidv4()` (version 4, the kernel's random bytes, getrandom),
`uuidv7([shift interval])` (PostgreSQL 18's: Unix milliseconds, 12 bits of the
millisecond's fraction, increasing in the process by 245 ns at least, then random; the
shift as timestamptz + interval), `uuid_extract_version`, `uuid_extract_timestamp`
(versions 1 and 7; NULL for others and for another variant). The generators are volatile
(not in a generated column, not one expression twice). No `min` / `max` of uuid, as
PostgreSQL 19.

**An error's object (F14).** An error carries ErrorResponse's `s`, `t`, `c`, `n`, `d`
(schema, table, column, constraint, data type) after its CONTEXT (`with_object`,
`sql_error_object`), set as PostgreSQL's errtable, errtablecol, errtableconstraint,
errdatatype, errdomainconstraint: NOT NULL (schema, table, column), CHECK, UNIQUE,
foreign keys (the referencing table, both ways, as ri_ReportViolation), a unique index's
build, ALTER's "contains null values" and "violated by some row", a domain's NOT NULL and
CHECK (schema, type, constraint). Read by msqld's ErrorResponse, PL/pgSQL's GET STACKED
DIAGNOSTICS (SCHEMA_NAME ... PG_DATATYPE_NAME) and the C API's `msql_errfield(db, letter)`
/ `msql_stmt_errfield` (also 'H' HINT, 'W' CONTEXT).

**CONTEXT and DETAIL (F59).** "function f(...) does not exist" has
func_lookup_failure_details' DETAIL: no function of the name, none of the number of
arguments (defaults and VARIADIC counted), none of the types (with the HINT), judged by
PostgreSQL 19's pg_catalog functions (lib/pg_builtin_procs.inc, generated from pg_proc;
the user's functions have their own path). An SQL function PostgreSQL would inline
(inline_function: one SELECT of one expression, no FROM, no subquery, not strict, not
SECURITY DEFINER, no SET, not SETOF, void or record; as volatile as declared at most) has
PostgreSQL's CONTEXT: "SQL function \"f\" during inlining" when its arguments are
constants (the plan's constant folding raised it), for each enclosing inlined function
too; nothing when they are not (the inlined body runs in the statement). Arguments that
are the calling function's parameters leave a provisional line the caller decides
(`\x03` first; `sql_context` never shows one). A cast's "cannot cast type" error is at
its `::`.

Tests: pgdiff uuid_errors_g5.sql (equal), unit `[types]` (uuid at a load), C API
(`msql_errfield`), psycopg's `diag` against both servers. The values matrix's uuid rows
are equal now; the Java package gives uuid and json as strings (F56), the Python package
takes a dict as json (F85).

### G6. WITH before DML, data-modifying CTEs, MERGE (2026-12-16)

**WITH before a DML statement.** `WITH ... INSERT | UPDATE | DELETE | MERGE` (gram.y's
`with_clause` before each): the CTEs are the statement's (`Binder::outer_ctes`, the same
`CteDef`s a query's WITH makes; RECURSIVE too); a name twice is 42712.

**Data-modifying CTEs.** A CTE's body may be an INSERT, UPDATE, DELETE or MERGE (at the
top level only: PostgreSQL's 0A000 "WITH clause containing a data-modifying statement
must be at the top level"). Each is a statement of its own (`prepare_ctes`: prepared and
described when the statement binds, seeing the CTEs before it) whose rows, its
RETURNING's, are a work table (`Ctx::worktables`, negative IDs); it runs to its end
before the statement whether read or not (`run_cte_stmts`), as PostgreSQL's. Read
without a RETURNING it is PostgreSQL's 0A000 "WITH query ... does not have a RETURNING
clause". A SELECT with one writes (its transaction's write, "cannot execute SELECT in a
read-only transaction").

One snapshot (H-R1, 2026-12-17): as PostgreSQL's, the statement and its CTEs read the
tables as the statement began. The binder marks a read of a table a CTE writes (the
statement's WITH, `StmtCtes::written`); the read becomes a work table filled before the
CTEs run (`Binder::snapshots`, `run_cte_stmts`). A row two parts change (two CTEs, or a
CTE and the main statement) is changed by the first only: the rows each UPDATE / DELETE
may touch are those there before (`Engine::StmtRows`), a row already touched is skipped
(PostgreSQL's TM_SelfModified, its outcome there unspecified).

**MERGE** is a rewrite into the engine's statements (`run_merge`):

- J, a CTE of the statement: the target joined to the source on the ON condition (INNER,
  LEFT for `NOT MATCHED BY SOURCE`, RIGHT for `NOT MATCHED [BY TARGET]`, FULL for both;
  a side that may be missing marked by a column `true` of a subquery over it), the target
  row's identity (its primary key, a unique key of NOT NULL columns, else all its
  columns: `row_identity`, UPDATE FROM's), the number of the first WHEN clause whose kind
  and condition hold (a CASE in the clauses' order; 0 none), the source's columns.
- A target row with two J rows of an UPDATE or DELETE clause: 21000 "MERGE command
  cannot affect row a second time" (ExecMergeMatched's, with its HINT); DO NOTHING
  does not count.
- Each clause's action, a statement over J's rows of that clause named as the source:
  `UPDATE target SET ... FROM j WHERE identity = j's`, `DELETE ... USING`, `INSERT INTO
  target (columns) SELECT values FROM j` (a DEFAULT value: the column left out; DEFAULT
  VALUES: no columns). The updates and deletes run first, in the clauses' order, then
  the inserts; their triggers, constraints and foreign keys are those statements'. The
  tag is `MERGE n`, n the rows changed.
- RETURNING: each action's, with `merge_action()` its word (anywhere else it is
  PostgreSQL's 42601); `*` the source's columns then the target's (PostgreSQL's
  namespace order). An INSERT's source columns pass through its query after the
  inserted ones (`Stmt::merge_pass`), RETURNING reads them as a second relation.
- A WHEN condition takes no aggregate, window or set-returning function (PostgreSQL's
  EXPR_KIND_MERGE_WHEN messages); NOT MATCHED [BY TARGET] reading the target, NOT
  MATCHED BY SOURCE reading the source is PostgreSQL's 42P01 "invalid reference to
  FROM-clause entry".
- transformMergeStmt's checks: an unreachable WHEN clause after an unconditional one of
  its kind (42601), the target's name as the source's (42712), INSERT's column and value
  counts at their place.

Not built: a source that is a join of several relations (0A000; a subquery over the join
is taken), a view as the target. The rows' order in RETURNING is by clause, not
PostgreSQL's join order.

Tests: pgdiff with_dml_g6.sql and merge_g6.sql (equal).


### G7. Roles and privileges (design 2026-12-16)

**R1. Roles are a database's.** A role is a catalog object (kind `role`, its own name
class), in the database's snapshot (docs/msqld-databases-design.md D1: msqld has no
cluster store; the embedded engine has no server). Difference from PostgreSQL: a role made
in one database is not another's. The bootstrap superuser (OID 10) is not stored: it is the
session's user when that names no role of the database (as before: trust's and
`--passwords`' users), so a store made before G7 behaves as it did; pg_roles shows it under
that name (`postgres` when the session is a role of the database).

**R2. A role** has pg_authid's attributes (SUPERUSER, CREATEDB, CREATEROLE, INHERIT, LOGIN,
REPLICATION, BYPASSRLS, CONNECTION LIMIT, VALID UNTIL, PASSWORD: a SCRAM-SHA-256 verifier
kept, a plain password made one as PostgreSQL's `password_encryption`; `ALTER ROLE ... SET`
values) and its members (pg_auth_members: member, grantor, ADMIN, INHERIT, SET options;
PostgreSQL 16's). `CREATE / ALTER / DROP ROLE | USER | GROUP`, `GRANT role TO role [WITH
...]`, `REVOKE [ADMIN | INHERIT | SET OPTION FOR] role FROM role`, `SET ROLE`, `RESET ROLE`,
`SET SESSION AUTHORIZATION`, `pg_has_role`, pg_roles, pg_authid, pg_user,
pg_auth_members; PostgreSQL 16's rules of who may do what (CREATEROLE with ADMIN of the
roles it made; the session user to be a superuser for SET SESSION AUTHORIZATION).
`current_user` is the role setting's role, else `session_user`, the session
authorization's.

**R3. Owners.** Every object (relation, schema, function, type, sequence) has an owner, a
role's RID in its document (none: the bootstrap superuser), the current user at its
CREATE. `ALTER ... OWNER TO`, `REASSIGN OWNED BY`, `DROP OWNED BY`; `DROP ROLE` of an
owner or of a role with privileges is PostgreSQL's 2BP01 with the objects in its DETAIL.
The catalog's owner columns (relowner, nspowner, proowner, typowner) are the owners'.

**R4. Privileges** (G7b) are PostgreSQL's ACLs: an object's list of (grantee, grantor,
privileges, grant options), grantee 0 PUBLIC, the roles by RID (a rename keeps them);
none: the owner's defaults (acldefault: functions and types EXECUTE / USAGE to PUBLIC).
`GRANT / REVOKE` on tables (and their columns), sequences, schemas, functions and
procedures, types and domains, the database, `ALL TABLES | SEQUENCES | FUNCTIONS IN
SCHEMA`; `WITH GRANT OPTION`, `GRANTED BY`, `CASCADE`; `ALTER DEFAULT PRIVILEGES`.
Checks: the statement's relations and columns as the binder finds them, kept with the
plan and checked against the current user at each run (a plan outlives SET ROLE), 42501
"permission denied for table t" (schema USAGE, function EXECUTE, sequence USAGE / SELECT /
UPDATE as nextval's, currval's, setval's). A superuser passes; an owner has all.
`has_table_privilege` and the rest, `aclitem`, relacl / nspacl / proacl / typacl /
datacl, `aclexplode`, `acldefault`, information_schema's grants views.

**R5. SECURITY DEFINER** (G7c): a function runs as its owner (current_user its owner's
inside). msqld's login: a startup user that is a role of the database must have LOGIN
(28000 "role \"x\" is not permitted to log in"), a VALID UNTIL not past, a free CONNECTION
LIMIT; its password (when it has one) is the SCRAM exchange's verifier.

**G7a as built (2026-12-16).** Roles (`Role`, catalog objects of kind `role`, name class
`a`; `Storage::create_role / replace_role / drop_role`), owners (`rolowner` in every
owned object's document; `Storage::owner_of / set_owner / owned_by`; the creator is the
current user, set at each statement). `CREATE / ALTER / DROP ROLE | USER | GROUP`, `GRANT
/ REVOKE` of roles (`WITH ADMIN | INHERIT | SET`, `GRANTED BY`, the OPTION FOR forms),
`SET [LOCAL] ROLE`, `RESET ROLE`, `SET SESSION AUTHORIZATION`, `ALTER TABLE | VIEW |
SEQUENCE | TYPE | DOMAIN | SCHEMA | FUNCTION ... OWNER TO`, `CREATE SCHEMA ...
AUTHORIZATION`, `REASSIGN OWNED`, `DROP OWNED` (its objects dropped by DROP statements of
them); pg_roles, pg_authid, pg_user, pg_auth_members, the owner columns and views,
`pg_get_userbyid`, `pg_has_role` (a predefined `pg_*` role: a superuser has it). DDL on an
object the current user does not own (directly or through INHERIT grants) is 42501 "must
be owner of ...". A plain PASSWORD is kept as PostgreSQL's SCRAM-SHA-256 secret (4096
iterations; SHA-256 of core/tools). `SET session_authorization` takes only a role (or the
starting user), as PostgreSQL's. Test: pgdiff roles_g7a.sql (equal).


**G7b1 as built (2026-12-16).** ACLs (include/memoria/sql/acl.hpp: PostgreSQL's AclMode
bits, acldefault, aclupdate's ADD and DEL): an object's in its document (`aclset`, `acl`,
`colacl`: grantee, grantor, privileges | grant options << 32; PUBLIC ~0), the default
privileges in the database object's (`defacl`), the catalog's `acls` and `default_acls`
(`Storage::acl_of / set_acl / default_acls / set_default_acls`). `GRANT / REVOKE` on
tables, views, sequences (`ON TABLE` of a sequence: its three, a WARNING), their columns,
schemas, the database, functions and procedures, types and domains, `ALL TABLES |
SEQUENCES | FUNCTIONS | PROCEDURES | ROUTINES IN SCHEMA`; `WITH GRANT OPTION`, `GRANT
OPTION FOR`, `GRANTED BY` (the current user only, as PostgreSQL 16's), `CASCADE`
(recursive_revoke; without it 2BP01); select_best_grantor (the owner for a superuser or a
member of the owner) and its WARNINGs; a table-level REVOKE revokes the columns' too.
`ALTER DEFAULT PRIVILEGES [FOR ROLE] [IN SCHEMA]` (get_user_default_acl at an object's
creation). `ALTER ... OWNER TO` and `REASSIGN OWNED` move the old owner's items
(aclnewowner); `DROP OWNED` revokes the role's privileges (its default privileges, its
items in others'); `DROP ROLE` lists the ACLs naming the role with the owned objects, in
their OIDs' order. The type `aclitem` (its text; `aclitemin`'s checks), relacl, attacl,
nspacl (public's PostgreSQL 15 ACL when it has none), proacl, typacl, datacl,
pg_default_acl; `has_table | column | any_column | sequence | schema | database | function
| type | language | tablespace _privilege`, `acldefault`, `makeaclitem`, `aclcontains`;
information_schema's table_privileges, role_table_grants, column_privileges,
routine_privileges, usage_privileges (user functions only; PostgreSQL's lists the
system's too). Not built: `aclexplode` (a set-returning function), languages' ACLs
(0A000). Test: pgdiff grants_g7b.sql (equal). Next, G7b2: the checks.

**G7b2 as built (2026-12-16).** The checks (PostgreSQL's ExecCheckPermissions and
pg_attribute_aclcheck). The binder collects a query's needs (`PermNeed`: an object, the
privileges, the columns read, inserted and updated): a relation's SELECT with the columns
its plan reads (none read: any column), a sequence's, a function's EXECUTE; a view's
relations are asked as its owner (`PermNeed::as`). A prepared statement keeps them and
checks them at every run (a plan outlives SET ROLE). INSERT checks INSERT of its columns
(ON CONFLICT DO UPDATE: UPDATE of the set ones; RETURNING: SELECT of the columns it
reads), UPDATE and DELETE theirs and SELECT of the columns their WHERE, SET values and
RETURNING read; MERGE its source's (the actions' as their statements'); COPY FROM INSERT,
COPY TO its query's; TRUNCATE TRUNCATE (of the tables cascaded to too); nextval USAGE or
UPDATE, currval SELECT or USAGE, setval UPDATE; CREATE of the schema for a relation, a
type, a function (a temporary relation: the database's TEMP), the database's CREATE for
CREATE SCHEMA, TRIGGER for CREATE TRIGGER, REFERENCES of a foreign key's referenced
columns. A superuser passes all. A store without roles collects nothing: costs
(build/release sql_bench, callgrind, inside q_run): `point` 67 194 → 67 250 instructions a
query, `insert` 1 211 194 686 → 1 209 592 282 (noise), `nextval-rows` 202 599 379 →
204 500 199 (+19 a row: the roles' test before the session's check). Test: pgdiff
privs_g7b.sql (equal). Next, G7c: SECURITY DEFINER, msqld's login.

**G7c as built (2026-12-16).** A call's settings (PostgreSQL's fmgr_security_definer;
`FnSettings` around a function's, a procedure's and a trigger function's call): SECURITY
DEFINER runs it with the role setting its owner's (`current_user` the owner,
`session_user` not; the privileges checked as the owner's: a function's statements check
their plans' needs at each run too); SET ROLE and SET SESSION AUTHORIZATION inside one are
42501 "cannot set parameter ... within security-definer function". A function's `SET`
clauses (proconfig, kept since F1 and not applied before) hold while it runs and are put
back at its end, unless a plain SET in it set the parameter since (it outlives the call,
as PostgreSQL's). msqld's login: the database is found before the password is asked (a
database or branch not found: the client authenticated first, then 3D000); a role of the
database with a password logs in by it (its SCRAM-SHA-256 verifier; past VALID UNTIL: the
proof fails, 28P01), even with no `--passwords` (trust: users without a password); a
role without one by `--passwords`' entry when there is the file; then LOGIN (28000 "role
\"x\" is not permitted to log in") and CONNECTION LIMIT (53300 "too many connections
for role", the database's other sessions of the user; not for a superuser). Tests: pgdiff
definer_g7c.sql (equal), msqld.protocol's role_login.

**G7 after H-R5 (2026-12-17, docs/pg-gaps-cluster-review.md).**
- `CREATE SCHEMA ... AUTHORIZATION r` makes r the owner (it was ignored). The user must be
  able to SET ROLE r; without a name, the schema is named r.
- GRANTED BY is PostgreSQL 19's select_best_grantor. It takes any role whose privileges
  the user has (`must inherit privileges of role`), and that role is the grantor whether
  or not it has grant options (aclmask_direct).
- A role membership revoked with its ADMIN option takes the memberships its member granted
  (plan_recursive_revoke), unless the member has another ADMIN grant. Without CASCADE this
  is 2BP01 `dependent privileges exist`.
- ALTER ROLE checks in AlterRole's order, by the options given: SUPERUSER, then CREATEROLE
  with ADMIN for the attributes, another role's password.
- ON CONFLICT DO UPDATE's SET and WHERE are bound before the privilege check, so the
  columns they read (the target's and `excluded`'s) need SELECT.
- Security of functions' settings:
  - a SET LOCAL inside a function whose call puts the setting back (its SET clause,
    SECURITY DEFINER's role) lasts until the call's end;
  - this closes a leak: a failed `set_config('role', ..., true)` inside a SECURITY DEFINER
    function was "put back" to the owner's role at the statement's end.
- pg_proc.proconfig. A PL/pgSQL function's CONTEXT name is qualified when the search path
  would not find it (format_procedure).
- `ALTER DEFAULT PRIVILEGES FOR ROLE r` needs r's privileges (`permission denied to change
  default privileges`). The entries are kept sorted (aclitemsort).
- View options: `CREATE VIEW ... WITH (...)` and `ALTER VIEW ... SET | RESET (...)` take
  security_barrier and security_invoker, kept in the view's SQL and shown in
  pg_class.reloptions. check_option is refused: no view here is automatically updatable.
- A security_invoker view reads its relations with the reader's privileges and policies,
  even inside another view (`Binder::AsInvoker`).
- A qualified name needs its schema's USAGE (LookupExplicitNamespace):
  - a function call;
  - a regclass literal, including nextval's and to_regclass's, at the literal;
  - DROP, ALTER and GRANT of relations, types and functions.
- The schema's owner may drop any object in the schema (RemoveObjects).
- `permission denied for schema` has a position for CREATE TABLE only.
- DROP ROLE's DETAIL says `owner of default privileges ...` for the role's own entries.

### G8. The WINDOW clause, frame EXCLUDE (2026-12-16)

PostgreSQL's (parse_clause.c's transformWindowDefinitions, nodeWindowAgg.c's frame
exclusion), F28. `SELECT ... WINDOW name AS (spec), ...` after HAVING; `OVER name` is
the window; `OVER (name [ORDER BY ...] [frame])` and an entry's `(name ...)` copy its
PARTITION BY and, when they give none, its ORDER BY. PostgreSQL's errors at the
definition's place (its `(`, a bare name's): 42704 "window \"w\" does not exist" (an
entry sees the entries before it only), 42P20 "window \"w\" is already defined",
"cannot override PARTITION BY clause of window", "cannot override ORDER BY clause of
window", "cannot copy window \"w\" because it has a frame clause" (OVER (w) alone: with
the HINT "Omit the parentheses in this OVER clause."); the clause is checked whole, its
unused entries too. A name is resolved in the binder against its SELECT's clause
(`Scope::named_windows`; a subquery sees none of its outer query's). A frame's `EXCLUDE
CURRENT ROW | GROUP | TIES | NO OTHERS` (`WinSpec::exclude`): the frame's rows but the
row, its peers, its peers but itself (peers by the ORDER BY, in ROWS mode too): up to two
spans and the row, for aggregates (summed again for each row: no running state) and
first_value, last_value, nth_value; a function with an exclusion does not stream (the
spilled chain's `window_streams`). EXCLUDE and OTHERS are non-reserved words, as
PostgreSQL's. Test: pgdiff windows_g8.sql (equal).

### G9. AT TIME ZONE, interval qualifiers, "char", infinite intervals (2026-12-16)

F33 and F46, PostgreSQL 17's. `x AT TIME ZONE z` and `x AT LOCAL` (a grammar level
between `^` and the unary operators, as gram.y's precedence) are `pg_catalog.timezone(z,
x)` and `timezone(x)` (`Fn::timezone_fn`): a timestamp read as local time in the zone
makes a timestamptz, a timestamptz shown in it makes a timestamp; an unknown or a date
is a timestamptz; the zone is text (an abbreviation, an IANA name, a POSIX string:
`TimeZone::named`; 22023 "time zone \"x\" not recognized") or an interval (seconds
east negated, as PostgreSQL's; 22023 for months or days); infinite values pass. A time's
is 0A000: the engine has no timetz (pgdiff units 30, 31 listed). Interval qualifiers:
`DAY TO HOUR` and the other `DAY TO` forms show a value of a day and less as "1 day 02:00:00"
(the "1 2" reading). `"char"` (`TypeId::char_`, oid 18, array 1002, category Z): a
quoted or pg_catalog-qualified `char` (bare `char` stays char(1)); one byte, \0 empty;
charin's \ooo, charout's \ooo for a byte past ASCII; casts to and from the strings
(implicit to text) and int4 (signed; 22003 "\"char\" out of range"); the catalogs'
"char" columns (relkind, ...) are of it; binary: one byte. Infinite intervals
(`IV_NOBEGIN`, `IV_NOEND`: every field at its extreme): input `infinity`, `-infinity`;
output; comparison as before (the extremes order); `isfinite` (date, timestamp,
timestamptz, interval; new); `+`, `-`, `*`, `/` and timestamp `±` interval with
PostgreSQL's rules (opposite infinities: 22008 "interval out of range" / "timestamp out of
range"; a finite result that would equal an infinity: out of range); a difference or
`age` of infinite timestamps is infinite; time ± infinite: 22008; extract and date_part
of epoch, hour, day, year, decade, century, millennium are ±Infinity, others NULL
(extract's numeric Infinity is refused: the engine's numeric has none, unit 62);
date_trunc, justify_*, a typmod keep it; to_char of it is NULL; `sum` and `avg` of
intervals (new; an infinity of each sign: out of range). Test: pgdiff time_g9.sql
(equal but units 30, 31, 62); infinity.sql's unit 15 is equal now. The values matrix's #109 (an
infinite interval through each client) is the same now. Cost (build/release, callgrind,
`sql_bench 100000 group`: sum's accumulation tests for an interval): 14 545 072 607 ->
14 548 383 921 instructions (+0.02 %).

**G8 and G9 after H-R6 (2026-12-17, docs/pg-gaps-cluster-review.md).** RANGE with an
offset takes date, time, timestamp, timestamptz and interval keys with an interval offset
(PostgreSQL's in_range functions: a date moved as its midnight's timestamp, a time by its
offset's time part without wrapping, an infinite offset against an infinite key every row
on that side); a negative or NaN RANGE offset is 22013 "invalid preceding or following
size in window function" (ROWS's and GROUPS's keep "frame ... offset must not be
negative"); an offset of another type is 0A000 "... for column type X and offset type Y"
with gram.y's HINT; a column in an offset is 42P10 "argument of ROWS must not contain
variables" (RANGE, GROUPS) at the column. The frame's errors are at gram.y's positions (a
bound's, BETWEEN's end's; a RANGE's or GROUPS's ORDER BY: the window's `(`; an offset's
type: the offset's), and a single `n FOLLOWING` is "frame starting from following row
cannot end with current row". string_agg and json_object_agg are window functions
(`AggSpec::arg2` given per row; an aggregate without it takes the old call). A window
function in an OVER's PARTITION BY or ORDER BY is "window functions are not allowed in
window definitions"; aggregate ORDER BY over a window is PostgreSQL's message.
make_interval (seven arguments with defaults, by name; any overflow, an infinite or NaN
secs, an infinite result: 22008) and date_bin (timestamp, timestamptz: PostgreSQL's
timestamp_bin) are new. A timestamptz's text with a zone's name or abbreviation
("2024-01-15 12:00 Asia/Kathmandu", "... EST", "... PST8PDT") is read at the zone's offset
for that local time (TimeZone::named, offset_for_local); a name with '/' not known: 22023.
A time's, timestamp's or interval's precision past 6 is 6 (without PostgreSQL's WARNING).
min and max of "char" are text's (PostgreSQL has none of "char"). Open: the session's
TimeZone (values shown and read in UTC whatever it says), ordered-set aggregates (WITHIN
GROUP), timetz. Costs (build/release, callgrind `--toggle-collect=*q_run*`, `sql_bench
100000 window-rows | window-running | window-range`, new): 718 976 729 -> 720 777 053
(+0.25 %), 1 094 629 869 -> 1 094 829 817 (+0.02 %), 1 069 027 779 -> 1 074 227 836
(+0.49 %: the second argument's branch and the key's type tests, about 50 instructions a
row). Test: pgdiff window_time_hostile.sql (193 of 213 equal; the rest listed).

### G10. Indexes on expressions, partial indexes, key options, COMMENT ON, WITH (2026-12-16)

F11, F35. Design.

**An index's keys.** `Index` gains, parallel to `cols`, `exprs` (an `ast::ExprP` for a key
that is an expression, `cols[i]` then -1), `options` (PostgreSQL's indoption: 1 DESC, 2
NULLS FIRST), `where` (the predicate of a partial index) and `reloptions`. An index is
*derived* when it has an expression key or a predicate. The expressions are kept as the
AST over the table's column names (as CHECKs are); the index's SQL is made again from
them (`index_sql`, `expr_text`), so a load parses it back. A rename of a column renames
the references (matched by attnum between the old and the new definition, in
`redefine` and `rebuild`); a rebuild drops an index that reads a column gone (as
PostgreSQL's dependency of the index on each column it reads).

**Where the keys are computed.** The storage keeps the indexes at every write (insert,
update, delete, the bulk append, the undo log's repair, an index's fill); a derived
index's keys come from `index_keys(st, t, ix, row, vals, pool)` (database.cpp): the
expressions and the predicate bound over the table's row once per thread (a cache by the
index's identity, its SQL and the table's columns' names and types: a changed table binds
them again) and evaluated; false: the row has no entry (predicate false or NULL). A plain
index is untouched: its path tests one pointer.

**Uniqueness.** A derived UNIQUE index is not among the table's keys (`uniques`, which
the column-based checks, ON CONFLICT's arbiters and foreign keys use): it is checked where
its entry is added, as PostgreSQL's btree checks at the insertion (immediately, a row at a
time): another RID under the same values (none NULL) is 23505 "duplicate key value
violates unique constraint" with "Key (lower(s))=(x) already exists."; its fill's: "could
not create unique index" with "Key (...)=(...) is duplicated.". ON CONFLICT does not infer
one (42P10, as for any key it does not find).

**Checks at CREATE INDEX** (PostgreSQL's messages): a subquery (0A000 "cannot use subquery
in index expression" / "index predicate"), an aggregate (42803), a window function
(42P20), a set-returning function (0A000), not immutable (42P17 "functions in index
expression must be marked IMMUTABLE" / "functions in index predicate must be marked
IMMUTABLE"), a column not there (42703).

**The planner.** A derived index is not chosen by `choose_index` (its keys are not
columns); a query over one scans as before. Its use by the planner (an expression
matched, a predicate implied) is later work.

**Display.** pg_index's indkey (0 for an expression), indexprs and indpred (their text),
indoption; pg_get_indexdef and pg_indexes as PostgreSQL's: `lower(s)`, `(a + b)`, `DESC`,
`NULLS FIRST`, ` WITH (fillfactor='70')`, ` WHERE (pred)`. The options of a plain index
are kept and shown; the order of its container stays ascending (a scan reads either way).

**WITH (storage parameters).** CREATE INDEX's and CREATE TABLE's are checked as
PostgreSQL's (an unknown name: 22023 "unrecognized parameter \"x\""; fillfactor's bounds)
and kept: an index's in its SQL and pg_class.reloptions, a table's in pg_class.reloptions;
they change nothing here.

**COMMENT ON** objects (tables, views, columns, indexes, sequences, schemas, functions,
procedures, types, domains, constraints, triggers, roles, databases): a comment is a
property of the object's catalog document (the snapshot's, as everything a database
keeps), NULL or '' removes it; pg_description and pg_shdescription, obj_description,
col_description, shobj_description show them.

**G10 as built (2026-12-16).** As designed. The grammar: `index_col` takes a column, `(expr)`
or a call; CREATE INDEX's `WITH (...)` and `WHERE`; CREATE TABLE's `WITH (...)` (checked,
kept nowhere: pg_class.reloptions is NULL); `COMMENT ON` (node COMMENT_ON). An expression
key's name in an index's name is its function's, else "expr" (FigureIndexColname). The
storage's `IxCols` carries a derived index's `Index`; `key_vals` computes its key
(`index_keys`, bound per thread), `unique_check` its uniqueness at an insert or an update;
the bulk append writes a row at a time when a derived UNIQUE index is there. The index's
SQL in the catalog is made by `index_sql` whenever it has a part G10 adds; a load parses it
back. Comments: `ObjDoc::comments` (text: kind, key, comment), `Catalog::comments`,
`Storage::set_comment` / `comments()`; COMMENT ON a table, column (a table's or a view's),
view, index, sequence, schema, type, domain, function, procedure, routine, constraint (a
table's; a domain's is kept, not shown), trigger, role, this database; PostgreSQL's errors
(42P01, 42809, 42703, 3F000, 42704, 42883). Known differences: pg_index's int2vector
columns are int2[] here (pgdiff indexes_g10 unit 9); a derived index is not used by the
planner; ON CONFLICT does not infer one. Found on the way: the PL/pgSQL session caches were
keyed by the compiled body's address, which CREATE OR REPLACE could give the new body: the
old plans ran (plpgsql_regress unit 555); a cache now keeps a weak reference to its body and
is dropped when that is not the function's. Costs (build/release, callgrind,
`sql_bench 100000`): insert 15 571 913 036 -> 15 580 114 737 (+0.05 %), keyed-insert
15 090 112 386 -> 15 092 479 909 (+0.02 %). Test: pgdiff indexes_g10.sql (equal but unit
9); plpgsql_regress and triggers_regress's COMMENT ON units are equal now.

### G11. Materialized views (2026-12-16)

PostgreSQL's matview.c and createas.c. A materialized view is a table whose rows its query
made: `Table::mv_sql` (its query, its relations qualified by their schemas as a view's),
`mv_query`, `populated` (relispopulated). Its catalog document is a table's, plus
`mvquery` and `mvnodata`; its references are the relations its query reads, as a view's
(`Storage::dependents` gives the matviews among the readers too: DROP ... RESTRICT and
CASCADE, a column's DROP and RENAME, a relation's rename rewrite or drop them as views).

- `CREATE MATERIALIZED VIEW [IF NOT EXISTS] name [(cols)] [USING heap] [WITH (...)] AS query
  [WITH [NO] DATA]`: CREATE TABLE AS's path; WITH NO DATA makes it unpopulated. Refused:
  a query that writes (0A000 "materialized views must not use data-modifying statements in
  WITH"), a temporary relation in it (0A000 "materialized views must not use temporary
  tables or views"), parameters (0A000 "materialized views may not be defined using bound
  parameters").
- `REFRESH MATERIALIZED VIEW [CONCURRENTLY] name [WITH [NO] DATA]`: the owner's (42501
  "must be owner of materialized view x"); the query run, the rows removed (TRUNCATE's
  path), the new appended; WITH NO DATA removes them and marks it unpopulated.
  CONCURRENTLY: PostgreSQL's checks (55000 "cannot refresh materialized view \"s.x\"
  concurrently" without a unique index on columns only with no WHERE; 0A000 when not
  populated; 42601 with WITH NO DATA); with one statement at a time it then does what the
  plain one does (no reader waits here), plus PostgreSQL's duplicate-row check (21000).
- Reading an unpopulated one: 55000 "materialized view \"x\" has not been populated", HINT
  "Use the REFRESH MATERIALIZED VIEW command." (at the binding, as the relation is met).
- Writing one (INSERT, UPDATE, DELETE, MERGE, TRUNCATE, COPY FROM): 42809 "cannot change
  materialized view \"x\"". ALTER TABLE's column actions refused (42809); RENAME, OWNER,
  indexes (CREATE INDEX on it) allowed.
- DROP MATERIALIZED VIEW (42809 "\"x\" is not a materialized view", HINT "Use DROP TABLE to
  remove a table." for a table; DROP TABLE / VIEW on a matview the reverse HINT); ALTER
  MATERIALIZED VIEW ... RENAME TO / OWNER TO; COMMENT ON MATERIALIZED VIEW.
- Catalog: pg_class.relkind 'm', relispopulated; pg_matviews; pg_get_viewdef of a matview;
  information_schema.tables leaves them out (PostgreSQL's does); `\d` / `\dm` through the
  catalog.

Not done: the planner's use of a matview's query; REFRESH's incremental diff (CONCURRENTLY
rewrites all rows).

**G11 as built (2026-12-16).** As designed, with these changes. The checks follow
PostgreSQL 19 (pgdiff's): REFRESH needs MAINTAIN (42501 "permission denied for
materialized view x"), not ownership; a temporary relation's error is "materialized views
must not use temporary objects" with DETAIL "This view depends on temporary table x."; the
CONCURRENTLY / WITH NO DATA error is "REFRESH options CONCURRENTLY and WITH NO DATA cannot be
used together"; the unpopulated read's error has no position. CREATE ... WITH NO DATA does
not check that the relations it reads are populated (`Binder::check_populated`). CONCURRENTLY
has no duplicate-row check of its own: the unique index it requires refuses duplicates
(23505, not 21000). ALTER MATERIALIZED VIEW ... RENAME COLUMN (and ALTER TABLE's on one) is
allowed; ALTER TABLE's other actions give ATSimplePermissions' error with the action's name.
Found on the way: dependent objects were listed (DROP's DETAIL and CASCADE's NOTICE) by OID;
they are now depth first from the relations dropped (`readers_depth_first`,
findDependentObjects' order), and DROP COLUMN's refusal has its DETAIL (the readers of the
column, then theirs). Known differences (pgdiff matviews_g11 units 49, 62, as views'): the
definition is the query as written; a column a materialized view reads is not renamed.
Costs (build/release, callgrind, `sql_bench 100000`): point 14 364 590 197 -> 14 382 994 761,
group 14 550 036 352 -> 14 568 480 223 (+0.13 % both, the same 18.4 M: the load's, spread
over malloc and memcmp, code layout; the scan's added branch is one test of a flag). Tests:
pgdiff matviews_g11.sql (84 units, 82 equal), unit "sql: materialized views, reopened".

**G10 and G11 after H-R7 (2026-12-17, docs/pg-gaps-cluster-review.md).**

Unique indexes:
- A derived UNIQUE index (an expression's, a partial one's, NULLS NOT DISTINCT) is checked
  in creation order (PostgreSQL inserts by the indexes' OIDs); it was checked by name.
- ON CONFLICT takes the derived indexes as arbiters, as infer_arbiter_indexes does:
  - without a target, all of them;
  - with `ON CONFLICT (index_params) [WHERE predicate]` (gram.y's opt_conf_expr: an
    expression in parentheses, a call, COLLATE), those whose columns and expressions are
    the target's, as sets;
  - a partial index needs its predicate implied by the target's WHERE: each conjunct must
    be one of the WHERE's, or `column op constant` implied by one (a > 4 implies a > 3).
  - Before, DO NOTHING without a target raised the derived index's 23505.
- `CREATE UNIQUE INDEX ... NULLS [NOT] DISTINCT`:
  - NOT DISTINCT makes the index derived, so the store checks each entry;
  - a NULL matches a NULL (`ids(..., nulls_equal)`, `Storage::lookup_nulls_equal`);
  - shown in pg_index.indnullsnotdistinct and in the definition.

Index definitions:
- An expression key that is a bare column, `(a)` or `(t.a)`, is that column's key: indkey,
  the name t_a_idx.
- Repeated key names get numbers: t_expr_expr1_idx.
- A btree key's operator class (text_pattern_ops) is kept in the index's SQL and shown in
  pg_get_indexdef.
- A unique index's Key DETAIL deparses its expressions as
  pg_get_indexdef_columns(..., pretty) does: "(a * 0 + b)" (isSimpleNode's rules,
  `expr_sql_pretty`).
- A missing column in CREATE INDEX is reported at its position.
- A derived index's error in COPY has COPY's CONTEXT line; with such an index the rows go
  one at a time.

Storage parameters:
- A table's parameters are kept (`Table::reloptions`, through its SQL's ALTERs) and shown
  in pg_class.reloptions, as are an index's.
- toast.* parameters are checked, not kept (PostgreSQL keeps them on the TOAST table).
- ALTER INDEX ... SET | RESET (options) is new (`Storage::set_index_options`).
- RESET takes unknown names, as transformRelOptions does; only their namespace is
  checked.
- `WITH (oids = false)` is dropped; `oids = true` is "tables declared WITH OIDS are not
  supported".

COMMENT ON and regclass:
- COMMENT ON DATABASE of another name is a WARNING, as CommentObject's, not an error.
- A regclass literal naming nothing is refused at bind time, at the literal's position,
  also as a call's argument.

Materialized views:
- REFRESH of a view or another relation: "is not a table or materialized view".
- MERGE into one: "cannot execute MERGE on relation" with transformMergeStmt's DETAIL.
- FOR UPDATE / SHARE over one: 42809 "cannot lock rows in materialized view", without a
  position.
- ALTER MATERIALIZED VIEW takes ALTER TABLE's actions, with the materialized-view refusals
  for the column actions.
- ALTER COLUMN ... SET STATISTICS is accepted (no statistics are kept here).
- CREATE UNLOGGED MATERIALIZED VIEW: "materialized views cannot be unlogged".
- REFRESH runs the query as the owner, with the owner's privileges checked; it read
  without that check before.
- RENAME COLUMN of a column a materialized view reads rewrites the view's query (it was
  refused).

Open:
- int2vector (indkey shows as int2[]);
- pg_get_indexdef and pg_matviews deparse the text, not the bound form (no `''::text`, no
  pretty definition);
- COMMENT ON built-in functions and types;
- ALTER ... SET SCHEMA of relations.

Costs (build/release, callgrind `--toggle-collect=*q_run*`, `sql_bench 100000`):
- insert: 1 222 052 829 -> 1 222 001 291 (-0.004 %);
- keyed-insert: 735 215 679 -> 735 217 564 (+0.0003 %).

Tests: pgdiff indexes_matviews_hostile.sql (312 units, 296 equal).

### G12. Multidimensional arrays, lower bounds (2026-12-16)

PostgreSQL's arrays have up to 6 dimensions (MAXDIM), each with a length and a lower bound;
the elements are stored in row-major order. P1's arrays are one-dimensional with lower
bound 1. G12 gives them PostgreSQL's shape, keeping P1's bytes for P1's arrays (no stored
array changes):

    [u8 the element's TypeId | 0x80 when shaped]
      shaped: [u8 ndim][ndim x u32 length][ndim x i32 lower bound]
    [u32 n] then the n elements (P1's), n the lengths' product

An array is *shaped* when it is not one-dimensional with lower bound 1 and not empty; a
builder makes the shorter form whenever it can (canonical bytes: equal arrays are equal
bytes). An empty array has no dimensions (ndim 0), as PostgreSQL's.

**Laws** (tests/unit/sql_array_test.cpp, added): for every shape (ndim 1..6, lower bounds
negative, 0, 1, large) `array_in(array_out(a)) = a` and binary receive of send is `a`;
`compare` stays a total order: the elements first, then the element count, then ndim, then
each dimension's length and lower bound (array_cmp); `=` is equal elements and equal shape;
`hash` is the elements' (as PostgreSQL's hash_array: equal arrays hash equal).

**Text.** `array_out`: nested braces, `[lb:ub][lb:ub]=` before them when a lower bound is
not 1. `array_in`: nested braces (22P02 "malformed array literal", DETAIL "Multidimensional
arrays must have sub-arrays with matching dimensions." and PostgreSQL's other details),
the dimensions' prefix (checked against the braces: "Specified array dimensions do not
match array contents."), more than 6 (54000 "number of array dimensions exceeds the
maximum allowed (6)").

**Binary** (array_send / array_recv): ndim, then each length and lower bound.

**Construction.** `ARRAY[ARRAY[1,2], ARRAY[3,4]]`, `ARRAY[[1,2],[3,4]]` (the inner brackets
without ARRAY inside an ARRAY[...]) and an ARRAY[] of array values make one dimension more
(2202E "multidimensional arrays must have array expressions with matching dimensions");
`array_agg` of arrays (2202E for empty or NULL inputs or different dimensions, as
PostgreSQL's); `array_fill(v, dims[, lbounds])`.

**Subscripts.** `a[i][j]` is one subscript of two indexes (the binder joins a chain of
them): the element, NULL when outside or when the count is not ndim. A slice (any index a
range) takes every dimension as a range (an index i as 1:i, a missing one whole), its result
lower bounds 1, empty when outside. An index counts from the dimension's lower bound.
Assignment (`UPDATE ... SET a[i][j] = v`, PL/pgSQL's `a[i] := v`): a one-dimensional
array grows (NULLs between), its lower bound moving down for an index below it; a
multidimensional one only inside (2202E "array subscript out of range"); a slice
assignment takes a source of the slice's element count. An empty array assigned an
element becomes `[i:i]={v}`.

**Functions** (PostgreSQL's, by dimension): array_ndims, array_dims (`[1:2][1:3]`),
array_lower / upper / length (a, d), cardinality (all elements), generate_subscripts(a, d
[, reverse]); `||` / array_cat (along the first dimension: N with N, N with N-1, the left's
lower bounds kept; 2202E otherwise), array_append / prepend (one dimension: 22000 otherwise
as PostgreSQL's), array_position(s) and array_remove (one dimension: 0A000 "searching for
elements in multidimensional arrays is not supported", "removing elements from
multidimensional arrays is not supported"), array_replace (keeps the shape), trim_array,
array_shuffle / array_sample / array_reverse (the first dimension); unnest,
array_to_string, `@>`, `<@`, `&&`, ANY / ALL, the casts and GIN: the elements in order.
PL/pgSQL's `FOREACH x SLICE n IN ARRAY a`. to_json / to_jsonb: nested JSON arrays.

**Costs.** The P1 form is unchanged: a one-dimensional array's reads test one bit more at
`ArrayView::of`. Measured on the array probes.

Not done: arrays of arrays' types (`int[][]` is `int[]`, as PostgreSQL's); declared
dimensions are not checked (as PostgreSQL's).

**G12 as built (2026-12-16).** As designed, with these additions found by PostgreSQL 19's
arrays.sql (tests/pgdiff/inputs/arrays_regress.sql, 488 of 523 units equal; the rest
listed: int2vector, oidvector, xid, COLLATE on arrays (G15), `x * ANY (...)`'s message,
`'yesterday'`, an array element's field assigned `f1[5].q1`).
- `INSERT INTO t(a[1:2], b[2])`: a column's subscripts in the target list (assigned to a
  NULL of the column's type); `ON CONFLICT DO UPDATE SET a[i] = ...` reads the target's
  `a` (the base qualified, excluded's is not ambiguous). The error of a value of another
  type: "subscripted assignment to "a" requires type ...", at the column.
- `ARRAY(SELECT array)`: the subarrays stacked (array_agg's checks).
- `ARRAY[...]::t[]`: its string literals are of t (`ARRAY[1, 'NaN']::float8[]`).
- `(a[1:2])[1]`: a parenthesized subscript ends a chain (Expr::parens).
- array_in as PostgreSQL 19's: "Incorrectly quoted array element.", an escaped `n\ull` is
  not NULL, bounds out of int4 (54000), an upper bound of INT_MAX (54000 "array upper
  bound is too large"); assignment refuses INT_MAX as an upper bound too.
- `ARRAY[]` in a select list without a cast: 42P18 "cannot determine type of empty array".
- Functions added: array_sort (PostgreSQL 19's, the first dimension's items, NULLs last
  unless asked), array_shuffle, array_sample, width_bucket(anycompatible,
  anycompatiblearray), string_to_table (unnest of string_to_array); array_positions /
  array_remove with an untyped array take the element's type.
- TG_ARGV is a text[] of lower bound 0 (F5's rewriting of `tg_argv[i]` removed).
- PL/pgSQL: a slice assigned a value that is not an array converts its text ("malformed
  array literal" for a scalar's); FOREACH's SLICE checks the variable's type.
- The grammar: `T ARRAY` without `[n]` failed (its alternative had no value); fixed.
- Costs (callgrind, build/release, sql_bench 100000; probes array-sub, array-agg,
  array-any added): point 14 383 402 226 → 14 337 713 010, group 14 568 897 256 →
  14 521 374 079, array-sub 14 709 261 586 → 14 656 146 920, array-agg 14 535 471 148 →
  14 488 745 008, array-any 14 562 229 100 → 14 515 225 605: every probe −0.3%, the setup's
  (layout); no per-row change.

### G13. Advisory locks, EXPLAIN EXECUTE, CREATE TABLE AS EXECUTE (2026-12-16)

**Advisory locks** (PostgreSQL's lock.c for the locktag LOCKTAG_ADVISORY). The engine's
transactions are serial and take no row or table locks; advisory locks are the
application's own: a key's holders, kept by the database's session registry
(`SessionRegistry`, the sessions of every thread; one database's keys, as PostgreSQL's
locktag carries the database).
- A key is a bigint (`[db, key >> 32, key & 0xffffffff, 1]`) or two int4s (`[db, k1, k2, 2]`).
- Modes: exclusive and shared. A request conflicts with another session's hold of a
  conflicting mode, and with another session's earlier waiting request of one
  (PostgreSQL's waitMask: a shared request does not pass a waiting exclusive one). A
  session's own holds never conflict with its requests.
- Holds count: each acquisition one more, each unlock one less; a session's and a
  transaction's holds apart. pg_advisory_unlock* release a session hold only (WARNING
  01000 "you don't own a lock of type ExclusiveLock" / ShareLock, false); a transaction's
  holds go at its end (commit or rollback; ROLLBACK TO: those taken after the savepoint);
  a session's at the session's end; pg_advisory_unlock_all: the session's.
- pg_advisory_lock and _xact_lock wait: polled every 10 ms (pg_sleep's wait, the thread's
  other fibers run), the statement's cancel and statement_timeout end it, lock_timeout
  (55P03 "canceling statement due to lock timeout"); after deadlock_timeout the waiter
  looks for a cycle in the waits-for graph through itself: 40P01 "deadlock detected",
  DETAIL PostgreSQL's lines ("Process 12 waits for ExclusiveLock on advisory lock
  [16384,0,1,1]; blocked by process 13."), its wait given up. pg_stat_activity shows the
  wait (wait_event_type Lock, wait_event advisory).
- The pg_try_ functions do not wait: false.
- pg_locks: the advisory locks of the database, held (granted) and waited for (PostgreSQL's
  columns; locktype 'advisory', classid / objid / objsubid the key's fields, mode
  ExclusiveLock or ShareLock, virtualtransaction `pid/1`, waitstart for a waiter).
- Costs: a transaction's end tests one counter (holds of the transaction: none).

**EXPLAIN EXECUTE name(args)**: the prepared statement's plan (it must be a query: 0A000
otherwise), the arguments checked as EXECUTE's. **CREATE TABLE t [(cols)] AS EXECUTE
name(args) [WITH [NO] DATA]**: the prepared statement run as EXECUTE runs it, its columns
and rows the table's (42809 "prepared statement is not a SELECT" otherwise); WITH NO DATA
(of a query too): the columns only.

**Laws** (unit tests): an advisory key held exclusively by one session is not held by another
(try fails) until released; shared holds coexist; a transaction's holds are gone after its
end, a session's after its end; counts: n locks need n unlocks. pgdiff: PostgreSQL 19's
advisory_lock.sql (pg_locks of one session).

**G13 as built (2026-12-16).** As designed. The holds are keyed by the session's registry
entry (an embedded session's pid is the process's, shared by its sessions); the session's
Engine releases its holds when it goes (msqld: the session's end, a checkout to a branch).
deadlock_timeout is a setting now (default 1s). CREATE TABLE AS takes WITH [NO] DATA for
a query too (tag CREATE TABLE AS). PostgreSQL 19's advisory_lock.sql: 38 of 38 units
equal (tests/pgdiff/inputs/advisory_lock.sql); prepare_execute.sql's CREATE TABLE AS
EXECUTE equal, its EXPLAIN EXECUTE differs in the plan's text only. Tests:
tests/unit/sql_advisory_test.cpp (two sessions, fibers: a wait, lock_timeout, a deadlock).
Costs (callgrind, build/release, sql_bench 100000): point 14 337 712 988 → 14 336 287 771,
keyed-insert 15 062 760 367 → 15 061 281 412, nextval-one 14 338 041 321 → 14 336 616 409.

**G12 and G13 after H-R8 (2026-12-17, docs/pg-gaps-cluster-review.md).**

Arrays:
- An array subscript is coerced to int4 as transformContainerSubscripts does: by
  assignment, so a numeric is rounded, an unknown literal is read and a bigint is narrowed
  at run time (`Binder::subscript_int`). Only other types are 42804.
- More than 6 subscripts is 54000 without a position.
- `INSERT INTO t (a[1], a[2])` takes the same column twice: each item's array is the
  next one's base (`bind_array_assignment`'s `base`), as a composite's fields already
  were.
- array_cat with an untyped argument takes the other's type (anycompatiblearray).
- unnest(a, b, ...) in FROM puts the arrays side by side, padding the shorter ones with
  NULLs (a project_set of unnests, like ROWS FROM).

CREATE TABLE AS EXECUTE:
- It runs the prepared statement's plan inside its own statement. The nested execute()
  ended the statement's transaction, so a temporary table made after it was an
  uncommitted write of the session store and was lost at the next failing statement
  ("Container ... is not found"). In a transaction block, the table rolled back with it
  as it should.
- `CREATE TABLE ... AS EXECUTE ... WITH NO DATA` is "SELECT 0", as PostgreSQL's.

Other:
- `CREATE UNLOGGED TABLE`, with AS too, is kept as relpersistence 'u'. Its writes are
  logged here: it promises less than it gets.
- UNLOGGED is refused for views and materialized views with gram.y's messages.
- deadlock_timeout shows as "1s".

Bind time only: no per-row cost.

Tests: pgdiff arrays_advisory_hostile.sql (250 units, 246 equal).

### G14. Range and multirange types (design 2026-12-16)

PostgreSQL 19's range types (rangetypes.c, multirangetypes.c), with its texts, errors and
orders; GiST and SP-GiST indexes (and so `EXCLUDE USING gist`) are not built (GiST is
separate work).

**Types.** Two new TypeIds, `range` and `multirange`. `SqlType::mod` is a range
descriptor's id (memoria/sql/range.hpp, a registry as enum.hpp's: ids never reused,
descriptors never move); an array of ranges is `{array, mod, elem = range}`, so
`element()` gives the range back. A descriptor: the range's OID and its array's, the
multirange's OID and its array's, the two names, the subtype (an `SqlType`), whether it
is discrete (its step: 1 for int4 and int8, a day for date). The six built-in ranges are
descriptors 0..5 at PostgreSQL's OIDs (int4range 3904, numrange 3906, tsrange 3908,
tstzrange 3910, daterange 3912, int8range 3926; their multiranges 4451, 4532..4536).

**Bytes.** A range: a flags byte, PostgreSQL's (`EMPTY 0x01, LB_INC 0x02, UB_INC 0x04,
LB_INF 0x08, UB_INF 0x10`), the subtype's TypeId, then each finite bound in array.hpp's
element encoding (`detail::put_value`); a value compares and hashes from its bytes alone
(`compare(Value, Value)` has no type). A multirange: the subtype's TypeId, a count, then
each range as a 4-byte length and its bytes, in canonical form: sorted, no empty range, no
two overlapping or adjacent.

**Laws.**
- R1 (canonical): a range is stored as `range_serialize` leaves it: empty if `lower =
  upper` and not both inclusive; a discrete subtype's bounds `[a, b)` (`(a` → `[a+1`,
  `b]` → `b+1)`); an infinite bound is exclusive. `lower > upper`: 22000 "range lower bound
  must be less than or equal to range upper bound".
- R2 (order): empty first; then by lower bound (−∞ first, at one value inclusive before
  exclusive), then by upper bound (+∞ last, at one value exclusive before inclusive); the
  key encoding (dense_key.cpp, a new code) keeps that order, so btree indexes, ORDER BY,
  DISTINCT, GROUP BY and merge joins agree with `compare`.
- R3 (text): `range_out`'s form, `[1,5)`, `empty`, a bound quoted when it is empty or holds
  `"\,()[]` or a space; `range_in` accepts what PostgreSQL does (spaces around, quoting,
  backslashes, `empty` in any case) with its messages (22P02 "malformed range literal").
  A multirange: `{[1,3),[5,7)}` (no space, as PostgreSQL prints it), `{}`.
- R4 (set algebra): `@>`, `<@`, `&&`, `<<`, `>>`, `&<`, `&>`, `-|-`, `+`, `*`, `-` as
  range_ops.c defines them, including `+` and `-` failing with 22000 "result of range
  union would not be contiguous" / "... difference ...". For multiranges, every operator
  with a multirange, a range or an element on either side where PostgreSQL has it; a
  multirange's `+`, `*`, `-` never fail. Law test: random ranges over a small integer domain
  compared with the point sets they denote.
- R5 (functions): constructors named as the type (2 and 3 arguments, the bounds' text
  `'[)'`, `'(]'`, ...; 42601-like errors as PostgreSQL: 42601 "invalid range bound flags"),
  `lower`, `upper`, `isempty`, `lower_inc`, `upper_inc`, `lower_inf`, `upper_inf`,
  `range_merge`, multirange constructors (variadic), `multirange(range)`, `unnest(multirange)`,
  `range_agg`, `range_intersect_agg`; the casts range → multirange, text ↔ either.
- R6 (wire): the binary forms of rangetypes.c / multirangetypes.c (flags byte, each finite
  bound as length + the subtype's binary; a count and each range as length + bytes).
- R7 (catalog): pg_type rows (typtype `r` / `m`, category `R`), pg_range, format_type's names.

**User ranges.** `CREATE TYPE name AS RANGE (SUBTYPE = t [, SUBTYPE_DIFF = f]
[, MULTIRANGE_TYPE_NAME = m] [, SUBTYPE_OPCLASS = o] [, COLLATION = c])` for a subtype with
an order of its own (a built-in scalar type, an enum); a user range is continuous
(CANONICAL needs a C function in PostgreSQL: refused, 0A000). The constructors and the
multirange's are made with the type; DROP TYPE drops them; the multirange's name as
PostgreSQL derives it (`range` replaced by `multirange`, else `_multirange` appended).

**Stages.** G14a: ranges (types, text, keys, operators, functions, binary, catalog).
G14b: multiranges and the aggregates. G14c: CREATE TYPE AS RANGE; PostgreSQL 19's
rangetypes.sql and multirangetypes.sql in pgdiff; costs.

**G14 as built (2026-12-16).** As designed, with these changes and additions.
- The six built-in ranges and their multiranges keep PostgreSQL's OIDs (int4range 3904,
  its multirange 4451, ...); a user range takes four OIDs, its own, its array's, its
  multirange's and that one's array (keys `a`, `m`, `M` of its object). Its multirange is
  found by name like a type of its own (`float8multirange`), in the schema
  `multirange_type_name` gives; ALTER ... OWNER, GRANT / REVOKE and DROP TYPE of a
  multirange fail as PostgreSQL's (42809, 0LP01, 2BP01: the range's are its), and
  pg_type shows no ACL of its own.
- `subtype_diff` must name a function (subtype, subtype) returning float8 (a built-in
  subdiff or float4mi / float8mi of its subtype, or a user function): 42883 / 42P17. It is
  not used (no GiST). `subtype_opclass` and `collation` are taken and not used (G15).
- Polymorphism (F7) takes anyrange and anymultirange (family 1, the subtype the element),
  anycompatiblerange and anycompatiblemultirange (family 2, the common type the subtype);
  a range result needs a range input (42P13).
- A type's name called with a value of it is a cast (`int4range(int4range(1,2))`).
- A cast's type is looked up before its operand (PostgreSQL's order of errors); a
  column's unknown type has the position of its name.
- Found on the way: an array of a type numbered after `"char"` (a range's) was refused as
  corrupt by the dense row's check (`valid_array`); the bound is the last TypeId now.
PostgreSQL 19's rangetypes.sql: 389 of 428 units equal, multirangetypes.sql 636 of 643;
the rest listed in tests/pgdiff/expected (GiST, SP-GiST and EXCLUDE; EXPLAIN's text;
timestamptz shown in UTC; varbit; COLLATE, G15; DROP ... CASCADE of a used type; ALTER
TYPE ADD ATTRIBUTE; a type's USAGE not checked where a column is declared). Tests:
tests/unit/sql_range_test.cpp, the laws against a model, the sets of points of int4range
(predicates, + * -, multirange set operations, range_merge, elements, order and keys,
the aggregates), user ranges and polymorphism.
Costs (callgrind, build/release, sql_bench 100000): point 14 336 286 065 → 14 340 672 280,
keyed-insert 15 061 279 714 → 15 066 268 523, group 14 519 960 347 → 14 524 837 014: about
+4.4 to +5.0 million in each (0.03 %), alike in probes of unlike work, so a fixed cost
(the range types' registry and catalog rows), not a per-row one.

**G14 after H-R9 (2026-12-17, docs/pg-gaps-cluster-review.md).** A range's
polymorphism is matched as PostgreSQL matches it.

Constructors and operators:
- A constructor's bounds take implicit casts only: int4range(1.5, 2.5) has no function.
  A ROW to a composite subtype is a match.
- `anyrange @> anyelement` and `<@` take the subtype itself or an unknown literal:
  int4range @> bigint or numeric, and numrange @> integer, have no operator.
- min and max of ranges and multiranges do not exist.
- One range type is not cast to another (int4range::numrange, ::int8range: 42846).

User ranges:
- A user range over a domain checks its bounds with the domain's constraints.
- CREATE TYPE AS RANGE takes an option with a number or a string value, so an unknown one
  fails as DefineRange's "type attribute ... not recognized".
- A json subtype fails with DefineRange's "no default operator class" error and HINT.

Elsewhere:
- An unknown literal in a UNION beside a range takes the range's type ('[1,1]' made
  canonical, so its duplicate goes).
- A chain of casts over a call is named after the call (FigureColname's strength).

Tests: pgdiff ranges_hostile.sql (182 units, 179 equal).

### G15. Collations (design 2026-12-16)

PostgreSQL 19's collations with the ICU provider (pg_locale_icu.c), the builtin one
(pg_locale_builtin.c) and libc's C and POSIX; the database's default stays "C" (bytes'
order; pgdiff's clusters are made `--locale=C`). libc locales other than C / POSIX are
not taken (their results depend on the host's glibc): `CREATE COLLATION ... (provider =
libc, locale = 'en_US')` is refused (0A000).

**Where a collation lives.** `SqlType::coll` (uint16_t, in the two bytes of padding:
SqlType stays 8 bytes): 0 the default, else an entry of the process's collation registry
(`memoria/sql/collation.hpp`, like the range descriptions). SqlType's `==` ignores it
(a collation is not a type's identity; PostgreSQL's `exprType` and `exprCollation` are
apart). A column's collation is its declared type's; a domain's its own or its base's;
an expression's is the binder's (below). A call of a collatable function or operator
(comparisons, ORDER BY, min / max, upper / lower / initcap, LIKE, ~, string_agg's
order, ...) takes its input collation from its arguments.

**Derivation** (PostgreSQL's assign_collations_walker, parse_collate.c): each expression
of a collatable type has a collation and a strength: explicit (COLLATE), implicit (a
column, a function's result of collatable inputs), default (a literal, a parameter), none
(a conflict). Explicit wins; two different explicit ones fail (42P21 "collation mismatch
between explicit collations"); two different implicit ones give none, an error only where
a collation is needed (42P22 "could not determine which collation to use for string
comparison", HINT "Use the COLLATE clause to set the collation explicitly."). COLLATE on a
non-collatable type: 42804. The binder keeps the strength beside `BExpr::type` while it
binds; the run sees only `coll`.

**The registry.** Built in: `default` (100), `C` (950), `POSIX` (951), `ucs_basic` (962,
builtin C), `pg_c_utf8` (811, builtin C.UTF-8: code point order, Unicode simple case
mapping), `pg_unicode_fast` (6411), `unicode` (963, ICU root), `und-x-icu` and an
`<tag>-x-icu` for each locale ICU has (uloc_getAvailable, its language tag; PostgreSQL's
pg_import_system_collations), OIDs from a fixed range by ICU's order. User collations
(CREATE COLLATION) are catalog objects; their descriptions are registered at load like
user ranges. An ICU entry opens its UCollator once, at its first use (attributes from the
locale's keywords, `-ks-level2`, `-kn-true`, ...; `rules` appended to the locale's
tailoring, PostgreSQL's make_icu_collator); the threads share it (ICU's collators are safe
for concurrent comparisons while no attribute is set).

**Laws** (on every collation c; tests against ICU's own ucol_strcoll):
- C1 (deterministic order): a <_c b ⇔ strcoll_c(a, b) < 0, or = 0 and bytes(a) < bytes(b)
  (PostgreSQL's varstr_cmp tie-break); = is bytes' equality. A total order.
- C2 (keys): key_c(a) = key_c(b) ⇔ a =_c b. A deterministic collation's key is the
  string's bytes as now (its = is bytes'), so an index serves its = and its IN; an
  order under an ICU collation is a sort's, not a key range's (the planner takes a key
  range or a key order only for a collation whose order is bytes': default, C, POSIX,
  ucs_basic, pg_c_utf8, pg_unicode_fast). A nondeterministic collation's key is the ICU
  sort key (no zero byte), so UNIQUE and a key's = are its =.
- C3 (nondeterministic): a =_c b ⇔ strcoll_c(a, b) = 0; hash_c(a) = hash_c(b) when
  a =_c b (the hash of the sort key). GROUP BY, DISTINCT, UNIQUE, IN, joins and set
  operations use =_c; their result shows one of the equal values (the first met).
- C4 (cost): the default collation's comparisons, sorts, keys and hashes are the code they
  are now, one predictable branch on `coll` at most.
- C5 (case): upper / lower / initcap under an ICU collation are ICU's for its locale
  (u_strToUpper with the locale: Turkish dotted i); under pg_c_utf8 Unicode's simple
  mappings; under C / POSIX / default ASCII's as now.

**Statements.** `COLLATE` in a column's definition, ALTER COLUMN TYPE ... COLLATE, CREATE
DOMAIN ... COLLATE, an index column's COLLATE (the key's collation), `ORDER BY x COLLATE
c`. CREATE COLLATION [IF NOT EXISTS] name (provider, locale, lc_collate, lc_ctype,
deterministic, rules, version) and CREATE COLLATION name FROM other; ALTER COLLATION
RENAME TO / OWNER TO / SET SCHEMA / REFRESH VERSION; DROP COLLATION [IF EXISTS] ...
[CASCADE | RESTRICT] (a column of it depends on it); COMMENT ON COLLATION. Catalog:
pg_collation's rows (all of the above), pg_attribute.attcollation, pg_type.typcollation,
pg_index.indcollation, information_schema's collation columns,
pg_collation_actual_version, pg_collation_is_visible; psql's \dO and \d's Collation column.

**Stages.** G15a: the registry, SqlType::coll, derivation, comparisons, sorts, min / max,
case mapping; COLLATE in columns, domains and ALTER COLUMN TYPE; the planner's key
ranges and orders kept to bytes-ordered collations; the catalog's rows. G15b: CREATE / ALTER / DROP COLLATION;
nondeterministic collations (C3) in equality, hashing, keys, LIKE; rules. G15c:
PostgreSQL 19's collate.sql, collate.icu.utf8.sql and collate.utf8.sql in pgdiff; costs.

**G15 as built (2026-12-16).** As designed, with these changes and additions.
- Derivation: a node keeps its input collation (`BExpr::coll`, PostgreSQL's inputcollid)
  and its own (`type.coll`) with a strength; a conflict keeps both collations and their
  positions (42P21's position is the second one's). An implicit cast of a string to a
  string (name → text, bpchar → text) keeps its input's collation and strength; a COLLATE
  of a constant survives the cast's folding. COLLATION FOR (x) is
  `pg_collation_for`; a set operation's column takes the explicit collation, else an
  implicit conflict is 42P21 (UNION ALL's: indeterminate, an error where it is compared).
  SQL and PL/pgSQL functions get their call's input collation (a specialization keyed by
  it); a PL/pgSQL variable's COLLATE is taken.
- Regular expressions: PostgreSQL's regex engine (R1) takes the collation's character
  classes: C (ASCII), pg_c_utf8 (POSIX-compatible Unicode), pg_unicode_fast (Unicode),
  ICU's (u_is*); the regex cache is keyed by them. The class tables are made once before
  the first compile (the shared cache list then read-only).
- ILIKE under an ICU collation lowers both sides by its locale (Turkish dotted i).
  `casefold` (PostgreSQL 18) and `normalize(s, NFC|NFD|NFKC|NFKD)` (ICU's unorm2) added;
  `getdatabaseencoding()`, `pg_client_encoding()` ('UTF8'), `convert_to` / `convert_from`
  (UTF8 only; another known encoding 0A000). U&'...' strings (\XXXX, \+XXXXXX,
  surrogate pairs; 42601 as PostgreSQL's).
- Ranges: a range type's `collation` is its subtype's order (range_type's key includes it).
- CREATE COLLATION (DefineCollation's checks and messages: 42601 unknown or repeated
  attribute, LOCALE with LC_*, FROM with others; 42P17 provider, `default` copied, locale
  missing; 42809 builtin locale; ICU's language tag and unknown language at
  `icu_validation_level`, the NOTICE of the standard form; 0A000 a nondeterministic
  non-ICU one), FROM, IF NOT EXISTS; ALTER COLLATION RENAME / OWNER / SET SCHEMA / REFRESH
  VERSION; ALTER DATABASE ... REFRESH COLLATION VERSION; DROP COLLATION [IF EXISTS]
  (RESTRICT's DETAIL lists the columns, domains, composite attributes, ranges, views and
  indexes that use it); COMMENT ON COLLATION; pg_collation's rows of user collations. The
  catalog keeps a user collation as its canonical CREATE.
- Nondeterministic collations (C3): = and the comparisons by ICU; GROUP BY, DISTINCT,
  DISTINCT ON, the set operations, count(DISTINCT), IN (subquery) and their spills hash a
  string by its ICU sort key and compare by the collation (RowLayout::nondet,
  `hash_values(r, colls)`; a key of the default or a deterministic collation is hashed as
  before). The planner takes no key equality, IN list or hash join key of a
  nondeterministic `=` (a filter, a nested loop). LIKE is PostgreSQL's MatchText for
  nondeterministic collations (a literal run matches a substring equal to it); strpos /
  position, replace, split_part and string_to_array are text_position's search (greedy
  where PostgreSQL's is); starts_with, ILIKE and regular expressions refuse one (0A000,
  PostgreSQL's). Arrays compare element-wise by the collation (array_sort too). A foreign
  key's collations must be the same when either is nondeterministic (42804, PostgreSQL's
  DETAIL); `*_pattern_ops` on one is refused (0A000).
- Not built (gaps): a unique key (PRIMARY KEY, UNIQUE, a unique index) of a
  nondeterministic collation is refused (0A000, a HINT to index `lower(x)`): the keys
  compare bytes; ICU sort keys as index keys are later work. ALTER COLLATION RENAME / SET
  SCHEMA of a collation in use and DROP COLLATION CASCADE of one in use are refused (0A000;
  the catalog keeps the objects' SQL with its name). A range's or a multirange's key orders
  by bytes. libc locales other than C / POSIX / C.UTF-8 are refused. A recursive CTE's
  collation check and a row NOT IN's conflict are not reported.
PostgreSQL 19's collate.sql: 135 of 149 units equal, collate.icu.utf8.sql 555 of 781,
collate.utf8.sql 60 of 60 (2 are psql's \if); the rest listed in tests/pgdiff/expected
(PARTITION BY, out of scope, and what fails after it; the unique keys above; EXPLAIN's
text; view definitions' deparse; CREATE OPERATOR). Tests: tests/unit/sql_collation_test.cpp
(the order against collate_compare's, the classes of a nondeterministic collation in
GROUP BY / DISTINCT / UNION / IN / joins, LIKE and the searches, keys, case mappings and
regex classes, U& strings, the derivation's errors, DDL, a reopen on memory and OLTP stores).
Costs (callgrind, build/release, sql_bench 100000): point 14 340 676 457 → 14 387 292 408,
keyed-insert 15 066 272 781 → 15 114 900 486, group 14 524 836 019 → 14 574 957 626,
distinct 14 522 143 610 → 14 571 873 816, join 14 630 910 905 → 14 679 891 433, sort
14 454 586 547 → 14 502 307 253: +466 to +501 instructions an execution (0.33 %), alike in
probes of unlike work and twice as many at 200 000, so a statement's (the binder's
derivation, RowLayout's `nondet`, eval's larger switch), not a row's: a row's comparisons,
keys and hashes of the default collation are the code they were (C4).

**G15 after H-R10 (2026-12-17, docs/pg-gaps-cluster-review.md).**

Nondeterministic collations:
- An IN list compares by a nondeterministic collation (it compared bytes: `x IN
  ('apple')` under a case-insensitive one missed 'Apple', and NOT IN kept it).
- A DISTINCT aggregate over a sorted argument skips values equal by the collation
  (array_agg(DISTINCT x) kept apple, Apple and APPLE).
- Both cost about 3 instructions a row: sql_bench in-list 187 213 756 → 187 516 299
  (+0.16 %), agg-distinct 602 936 165 → 603 234 570 (+0.05 %), group unchanged.

Collations derived as assign_collations does:
- `varchar || text` keeps the varchar's collation. The cast dropped it, so a varchar
  column's ICU collation beside a "C" text gave "C", not a conflict.
- VALUES derives each column's collation over its rows: explicit ones that differ fail at
  the second; implicit ones that differ leave none.
- A CASE's operand is a CaseTestExpr: its explicit COLLATE is implicit in the WHEN
  comparisons.
- A set operation's explicit clash is placed at the right side's COLLATE.

Messages:
- pg_collation_for's error has no position.
- An ALTER COLUMN TYPE's COLLATE error is placed at the clause.
- DROP COLLATION's 2BP01 quotes the name.

Tests: pgdiff collations_hostile.sql (150 units, 141 equal).

### G16. Row-level security (design 2026-12-16)

PostgreSQL 19's row security (policy.c, rowsecurity.c): `ALTER TABLE ... ENABLE | DISABLE
| FORCE | NO FORCE ROW LEVEL SECURITY` (pg_class.relrowsecurity, relforcerowsecurity);
`CREATE POLICY name ON table [AS PERMISSIVE | RESTRICTIVE] [FOR ALL | SELECT | INSERT |
UPDATE | DELETE] [TO role, ...] [USING (expr)] [WITH CHECK (expr)]`; `ALTER POLICY ...
RENAME TO / TO / USING / WITH CHECK`; `DROP POLICY [IF EXISTS] name ON table [CASCADE |
RESTRICT]`; `COMMENT ON POLICY`; pg_policy and pg_policies; the setting `row_security`;
roles' BYPASSRLS (G7a has it).

**Where it applies.** A table with row security on, read or written by a role that is
not a superuser, has not BYPASSRLS, and is not the table's owner (unless FORCE): its rows
pass its policies. Permissive policies of the command that apply to the role are ORed,
restrictive ones ANDed with them; none permissive: no row (default deny). SELECT (and a
read of the table by UPDATE / DELETE's WHERE or RETURNING, PostgreSQL's
add_security_quals): the SELECT policies' USING; UPDATE and DELETE: their USING on the
rows they would touch (rows that fail are not touched, no error); INSERT and UPDATE's new
rows: WITH CHECK (USING when there is none) or 42501 "new row violates row-level security
policy for table \"t\"" (a restrictive one's: `policy "p"`); INSERT / UPDATE ... RETURNING
also the SELECT policies on the new row. `row_security = off` where policies would apply:
42501 "query would be affected by row-level security policy for table \"t\"". A view's
tables are read with its owner's identity (as G7b2's privileges). Foreign keys' checks
bypass it (PostgreSQL's RI queries).

**How.** A plan must not depend on the role (prepared statements run under SET ROLE; G7b2
checks privileges per run), so the binder binds each policy once and makes one
predicate per (table, command): `rls_bypass(t, as) OR (⋁ permissive: rls_role(roles, as)
AND using) AND (⋀ restrictive: NOT rls_role(roles, as) OR using)`; `rls_bypass` decides
per run (cached in the statement's context) the superuser, BYPASSRLS, owner, FORCE and
`row_security` rules, `rls_role` the role's membership. A read's predicate is a filter
over the table's scan, below every predicate of the query (a security barrier: the query's
functions never see a hidden row; an index lookup by the query's equalities is still
taken, as it runs no function of the user's on a row). A table without row security has
no node (no cost). Policies are catalog objects (kind `policy`, their table's
dependants, like triggers), kept as their CREATE POLICY; the table's flags in its SQL.
A policy's expression reading the table itself again (directly or by another policy) is
42P17 "infinite recursion detected in policy for relation".

**Stages.** G16a: the statements, the catalog objects and rows, persistence, the
predicates for SELECT, UPDATE, DELETE and INSERT. G16b: views, RETURNING, ON CONFLICT and
MERGE, row_security, recursion. G16c: PostgreSQL 19's rowsecurity.sql in pgdiff; tests
(laws: the rows a role sees are the policies' set, the role's rows by a model); costs.

#### G16 as built (2026-12-16)

The design above, with these choices and additions:

- The predicate's facts are `rls_applies(rid, as)` and `rls_member(roles, as)` (session
  facts evaluated per run); `rls_applies` also adds a check (PermNeed kind `R`) that runs
  before the privileges' checks, so `row_security = off` fails at the run's start with
  PostgreSQL's 42501 and hint. COPY of a table checks the privileges first (DoCopy's
  order); `COPY ... FROM` into a table whose policies apply is 0A000 (PostgreSQL's).
- A read takes the SELECT policies; `FOR UPDATE / SHARE` the UPDATE's then the SELECT's.
  UPDATE and DELETE add the SELECT policies when they read the row (WHERE, SET's
  expressions, RETURNING). The checks of a new row fail on false or NULL and run before
  the table's constraints. ON CONFLICT DO UPDATE checks the existing row by the UPDATE and
  SELECT USING ("new row violates ... (USING expression)") before its WHERE; MERGE's matched
  rows "target row violates ... (USING expression)".
- A policy's expression is bound at CREATE / ALTER POLICY (its type, aggregates, its
  relations, errors without a position as PostgreSQL's); its recursion is the query's
  error (42P17), not the DDL's. Its relations are its dependencies: DROP TABLE of one is
  2BP01 ("policy p on table t depends on ..."), CASCADE drops the policy.
- DROP ROLE lists "target of policy p on table t"; DROP OWNED removes the role from the
  policies (a policy left with no role is dropped; not the table's owner: the WARNING).
- A key's values are not shown in a unique or foreign key error's DETAIL when the
  table's policies apply to the user (BuildIndexValueDescription, ri_ReportViolation).
- `row_security_active(regclass | text)`; pg_policy, pg_policies, pg_class's
  relrowsecurity / relforcerowsecurity, pg_tables.rowsecurity.
- Custom options (PostgreSQL's placeholders, `class.name`): made by their first SET /
  set_config, then known to every session of the process; `current_setting('app.x')`
  before one: 42704 (or NULL with `missing_ok`). The usual pattern of policies by a
  session's tenant works.

Not done (tests/pgdiff/expected/rowsecurity.sql.diffs): policy expressions in pg_policies
and `\d` are the text as written, not deparsed, and a column's rename is not applied to
them; ON CONFLICT DO SELECT (PostgreSQL 19); security_barrier / security_invoker views and
WITH CHECK OPTION; inheritance, partitions, TABLESAMPLE, WHERE CURRENT OF; pg_shdepend.
PostgreSQL 19's rowsecurity.sql: 984 of 1334 units equal (70 refused, 280 different, every
one listed with its reason; most of them out of the plan's scope, 100 EXPLAIN's text).
Tests: tests/unit/sql_rls_test.cpp (the rows a role sees against the policies' model over
random rows; writes, WITH CHECK, ON CONFLICT, MERGE, COPY FROM; owner, FORCE, BYPASSRLS,
row_security; the DDL's errors, dependencies, recursion; DROP OWNED; custom options;
a reopen on memory and OLTP stores).
Costs (callgrind, build/release, sql_bench 100000): point 14 387 243 773 → 14 377 548 637,
keyed-insert 15 114 851 887 → 15 109 213 945, group 14 574 908 996 → 14 565 200 684,
distinct 14 571 825 267 → 14 562 140 211, join 14 679 842 757 → 14 670 154 323, sort
14 502 258 707 → 14 492 688 412: about −97 instructions an execution (−0.07 %), alike in
all probes, so code layout, not work: a table without row security has no node and its
rows' checks are the empty list they were.


**G16 after H-R11 (2026-12-17, docs/pg-gaps-cluster-review.md).** The policies follow
their table's columns, as PostgreSQL's attnums do.

- RENAME COLUMN rewrites the expressions of the policies that read the column, as it
  rewrites CHECK constraints. They were left naming the old column, so every read of the
  table by a role they applied to failed. A view over the table was also refused as a
  "reader", because its shape was bound with the policies.
- DROP COLUMN of a column a policy reads is refused with 2BP01, the policies in its
  DETAIL. CASCADE drops them with a NOTICE.
- A reader's shape (a view's, a materialized view's) is bound without row security: its
  query, not its tables' policies.
- DROP TABLE's 2BP01 names relations qualified when the search path does not find them,
  as getObjectDescription does.

Tests: pgdiff rls_hostile.sql (228 units, 222 equal).

### G17. regprocedure (design 2026-12-16)

Found running a Prisma CRM's integration suite on msqld: its harness asks
`to_regprocedure('test_reset.reset(text,text[])') IS NOT NULL` before every test. The user
chose to build the type (2026-12-16: «делай regprocedure»).

PostgreSQL 19's `regprocedure` (regproc.c's regprocedurein / regprocedureout,
format_procedure): an OID shown as a function's name with its argument types, OID 2202,
its array `_regprocedure` 2207, input `regprocedurein` 2212, typlen 4, category N. As
the other reg types here (P4): the value is the OID and the name made where a statement
runs; compared, hashed and keyed as the OID.

**Input** `name(type, ...)`: the name as an identifier list (one or two parts; three or
more: 42601 "improper qualified name (too many dotted names): x.y.z.f"); no `(`: 22P02
"expected a left parenthesis"; a missing `)`: 22P02 "expected a right parenthesis"; blanks
around parts are not the name's, unquoted parts fold to lower case. Each argument is a type
name as a cast takes it (its modifiers ignored: `varchar(5)` is `character varying`; one
not there: 42704 "type \"x\" does not exist"). The function is the one of that name whose
input arguments (IN, INOUT, VARIADIC; a procedure's OUT ones are not, as PostgreSQL 19's
`p(a int, OUT b int)` is `p(integer)`, while msqld's pg_proc.proargtypes lists them: a gap
of pg_proc, not of this type) are exactly these types, in the named schema or the first schema of the search path that has one;
none: 42883 `function "rp.f(bigint)" does not exist` (the text as written). A number is the
OID itself (none such: shown as the number); `-` is 0, shown as `-`.

**Output** (format_procedure): `name(type,type)` without blanks, each type as
format_type shows it without modifiers (`integer`, `text[]`, `character varying`,
`"Mixed"`); the name quoted where it must be and qualified with its schema when the search
path would not find this function by its name and arguments (`rp.f(integer)` outside the
path, `f(integer)` with `rp` on it). An OID of no function: the number.

**Functions** `to_regprocedure(text)`: the input's OID, NULL when the function or a type is
not there (PostgreSQL 16+); a malformed name (too many dotted names, the parentheses) is
the error, as PostgreSQL's. Casts: regprocedure to and from oid, int4, int8 and the other
reg types (binary, as regproc's); text in and out; `regprocedure[]`.

**Scope.** The functions msqld has in pg_catalog are the types' input functions (pg_proc's
rows, one `cstring` argument each, as regproc's lookup): `boolin(cstring)` is one, `abs(int)`
is not (42883), as `'abs'::regproc` is not. User functions, procedures (their input
arguments), polymorphic ones (`anyelement`, ...) are.

**Laws** (unit tests): for every function f, `f::regprocedure::text::regprocedure = f`
and `to_regprocedure(f::regprocedure::text) = f`; `regprocedure::oid` is the OID; two
functions of one name and different arguments are two values; the output qualifies
exactly when the search path does not find the function (SET search_path changes it).
pgdiff against PostgreSQL 19: input, output, errors, casts, arrays, the search path.

**Costs.** `is_reg` (compare's and hash's default branch, casts) becomes a test of a bit
of a 64-bit mask of the five reg types, as cheap as the range check it was (`TypeId` is
under 64 values, a static_assert). The type is last in `TypeId` (an array's, a record's and
a range's bytes keep `TypeId`'s numbers).

**As built (2026-12-16).** `eval.cpp`: `find_procedure` (the lookup, by the input
arguments' type OIDs), `procedure_out` (format_procedure), regprocedure's case of `reg_in`;
`fn_signature_oids` (`catalog_relations.cpp`) is the signature both take, a domain
argument as the domain's own OID. Tests: `tests/unit/sql_functions_test.cpp` ("sql
functions: regprocedure, to_regprocedure"), `tests/pgdiff/inputs/regprocedure.sql`.
pgdiff's known differences are older than G17 and shared with the other reg types: an
input error of a constant's cast has no position (the cast is looked up where it runs);
regproc's output is not qualified outside the search path; a reg type's array literal
takes numbers only. A table's row type as an argument: regtype does not name it yet, so
regprocedure shows its OID in its place. Cost of `is_reg`: no probe was run; the old test
was a subtract and a compare, the new one is a shift and an `and` of a constant (x86's
`bt`), both without a branch.

