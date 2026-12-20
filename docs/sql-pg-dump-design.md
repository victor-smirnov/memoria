# pg_dump against msqld

Status: built 2026-12-20. The user: «Мы как-нить можем заставить pg_dump
работать, хотя бы с oltp?» This document covers PostgreSQL's own pg_dump (16, 18) dumping
a msqld database in the plain format, and psql restoring that dump into another msqld
database. Any store works: pg_dump only reads the catalog and runs `COPY ... TO STDOUT`.

## 1. What pg_dump reads

msqld says it is server 17.0, so pg_dump takes its branches for 17. The queries were
captured with `log_statement = all` from pg_dump 16 and 18 against PostgreSQL. Each was
then run against msqld, and the result types were compared with psql's `\gdesc`. Missing
pieces:

| piece | what pg_dump does with it | built |
|---|---|---|
| settings `synchronize_seqscans`, `transaction_timeout`; a dump's header also sets `xmloption`, `default_tablespace`, `default_table_access_method` | `SET` at the start of the dump and of the restore | kept and shown, read by nothing |
| `pg_language` | `WHERE lanispl`, owner and ACL of a language | the four languages initdb makes: internal, c, sql, plpgsql (the OIDs `pg_proc.prolang` gives) |
| `pg_init_privs`, `pg_transform`, `pg_subscription`, `pg_largeobject_metadata`, `pg_seclabels`, `pg_foreign_table`, `pg_amop`, `pg_amproc` | joined or scanned | PostgreSQL's columns, no rows: the engine has none of these objects |
| columns PostgreSQL has and the engine never sets (`pg_class.relfrozenxid`, `pg_proc.prosupport`, `pg_type.typoutput`, `pg_constraint.conperiod`, `pg_database.dathasloginevt`, `pg_attribute.attfdwoptions`, `pg_settings.min_val`, ...) | read in the object queries | appended to the relation; a row shorter than the relation's columns gets each column's padding value: NULL, or PostgreSQL's value for an object without the feature (`0` for an xid or a regproc, which shows as `-`; `false`) |
| `FROM pg_attribute at` | a table alias | `AT` is an alias (gram.y's `BareColLabel`) |
| `typname[0] = '_'` | is the type an array type | a `name` subscripted as PostgreSQL's `char[64]`: byte `i` as `"char"`, NULL outside 0..63 |
| `int2vector` (`pg_index.indkey`, `indoption`), `oidvector` (`pg_proc.proargtypes`, `pg_index.indclass`, `indcollation`) | parsed as numbers separated by spaces (`parseOidArray`) | the two types, section 2 |
| `pg_collation.collnamespace` | the namespace of each collation must exist | was the schema's RID (3), not pg_catalog's OID (11): fixed |
| `pg_get_viewdef`, `pg_views.definition`, `pg_matviews.definition` | pg_dump cuts the last character (PostgreSQL's `;`) | the definitions end with `;` |
| `COMMENT ON SCHEMA public` | public's comment is initdb's `standard public schema`; without it pg_dump writes `COMMENT ON SCHEMA public IS ''` | a new database's public has initdb's comment |
| a user type's name (`format_type`, a default's cast, a column's type) | the dump runs with `search_path = ''` | qualified while public is not on the search path, section 2.1 |
| `pg_get_indexdef` of a `CREATE UNIQUE INDEX` | the keys' `DESC`, `NULLS FIRST` | were lost (the keys' row took no options): fixed |
| `pg_get_function_sqlbody`, `pg_proc.prosqlbody` | a `RETURN` or `BEGIN ATOMIC` body | the body's text (`pg_get_functiondef`'s part) |
| `pg_range.rngsubopc`, `rngcollation` | joined to `pg_opclass`; the collation compared with the subtype's | the subtype's default btree class (`pg_opclass` has PostgreSQL's btree defaults for the engine's types) and collation |
| `pg_shseclabel`, `pg_seclabel`, `pg_parameter_acl` (`-Fc`, `-C`, pg_dumpall) | scanned | no rows |
| an extension's comment, `COMMENT ON EXTENSION` | dumped | CREATE EXTENSION stores the control file's comment (PostgreSQL's); COMMENT ON EXTENSION sets it |
| pg_trgm's `gin_trgm_ops` in an index's definition | restored with `search_path = ''` | qualified by the extension's schema as a type of it is |
| `pg_attribute.attstorage` of an enum column | `ALTER COLUMN SET STORAGE` when it is not the type's | `p`, `pg_type`'s |

## 2. int2vector and oidvector

PostgreSQL's `int2vector` and `oidvector` are one-dimensional `int2[]` and `oid[]` arrays.
Their lower bound is 0, and their text is the elements separated by spaces: `1 2`. In
binary they are an array (`array_send`). Clients read them in both ways: pg_dump splits
the text, and psql's and pgjdbc's catalog queries subscript `indkey[0]` and use
`= ANY (indkey)`.

The engine models them as arrays, so every array operation works on them unchanged.
- **The type.** `SqlType::vector_of(int2 | oid)`: an array whose `mod` is `VectorMod`.
  An array's `mod` already names the element's description (an enum's, a range's, a
  record's). `int2` and `oid` have none, so the mark is free. `element()` drops it.
  - `pg_type_oid` gives 22 and 30.
  - `type_name` gives `int2vector` and `oidvector`.
  - `type_of_name` reads them.
  - `pg_type` has their rows.
- **The value.** An array whose header carries `ArrayVectorBit` (0x40 of the first byte,
  beside `ArrayShapedBit`) and a shape of lower bound 0. `format` writes it with spaces,
  wherever a value becomes text (the wire, COPY, the C API, a cast to text). The element
  readers (`array_view`, `read_header`) mask the bit, so subscripts, `unnest` and
  `= ANY` see the elements.
- **Casts.**
  - Text to a vector parses the numbers separated by spaces.
  - A vector to `int2[]` or `oid[]` clears the bit, and the lower bound 0 stays, as
    PostgreSQL's `[0:1]={1,2}`.
  - An array to a vector sets the bit and the lower bound 0.
- **The catalog.** A column declared `CT::i2vec` or `CT::oidvec` gets its cells' arrays as
  vectors. The rows' builders are unchanged.

### 2.1 A type's name and the search path

PostgreSQL's format_type qualifies a type its search path does not see (TypeIsVisible).
The engine's convention is to qualify every type outside public, which is the same while
public is on the path. pg_dump runs with `search_path = ''`, and its dump has to restore
with that path. So a type of public's is qualified too while public is not on the path.
- `public_on_search_path()` is a thread-local flag.
  - `Storage::begin_statement` and `Storage::set_search_path` set it.
  - `StackSuspend` saves it across a fiber switch, as it saves the ctype.
- `visible_type_name` applies it to the descriptors' names (enum, range, multirange,
  composite: their `in_public`) and to a domain's.

Cost: on each statement, one search of the path (two short strings by default) in
`begin_statement`. The array readers mask the element's byte with one more `and`.
Measured by `scripts/perf-probe.sh` (sql_bench, instructions:u around q_run, median of 5),
before (c83c39113) and after:

| probe | before | after |
|---|---|---|
| scan-rows | 112.02 M | 112.03 M |
| insert | 1138.70 M | 1135.12 M |
| keyed-insert | 729.97 M | 729.72 M |
| ixrange | 112.58 M | 112.58 M |
| array-sub | 322.43 M | 322.63 M (+0.06 %) |
| array-any | 183.44 M | 183.64 M (+0.11 %) |

## 3. The check

`tests/msqld/pg_dump_test.py` (ctest `msqld.pg_dump`) runs with each pg_dump of major
17 or later it finds on PATH or under `/usr/lib/postgresql/*/bin`; without one it is
skipped.
1. Make a database from `tests/msqld/pg_dump_schema.sql`. It has keys, defaults, an
   identity, a generated column, a check, a foreign key, indexes on an expression,
   partial, DESC and pg_trgm's, a sequence, a view, a materialized view, a partitioned
   table, SQL, PL/pgSQL and `RETURN` functions, a procedure, a trigger, an enum, a
   domain, a composite type, a range type, a policy, grants and comments.
2. Run `pg_dump` on it.
3. Restore the dump with psql into a new database, with `ON_ERROR_STOP`.
4. Dump the new database too. The two dumps are equal, and so are the tables' rows.
5. The same for `pg_dump -Fc` and `pg_restore --exit-on-error`.
6. Restore the newest pg_dumpall's output into a new msqld; each database dumps the same.
   The two statements on the login superuser fail, as they do on PostgreSQL, because the
   role exists.

7. The other way: when a PostgreSQL server is installed (`initdb`, `pg_ctl`, `postgres` of a
   major the newest pg_dump dumps), the test makes the same database in a temporary
   cluster. That cluster has only a Unix socket and `fsync=off`. The newest pg_dump dumps
   it, plain and `-Fc`, and psql and `pg_restore` restore the dump into msqld. The rows
   are equal. The two dumps spell expressions differently, so the objects are compared by
   name instead: relations, constraints, functions, types, triggers, policies, indexes'
   definitions, extensions, comments, grants and the sequences' values.

`tests/pgdiff/inputs/pg_dump_support.sql` compares the pieces of section 1 with
PostgreSQL unit by unit.

## 4. Not built

- pg_dump 16 and older refuse a server newer than themselves (msqld says 17).
- Expressions are deparsed as written, not as PostgreSQL's ruleutils would print them
  (`budget >= 0`, not `budget >= (0)::numeric`; a view's query on one line). Both restore.
- `ALTER ROLE` of the bootstrap superuser (pg_dumpall's second statement on it) is refused.
- A range type's constructors (`floatrange(a, b)`, `floatmultirange(...)`) are called but
  not listed in `pg_proc`, as built-in functions are not. A dump does not name them:
  `CREATE TYPE ... AS RANGE` makes them.
- pg_dump 18 against a server that says 18 would ask for `pg_get_sequence_data` and
  `relallfrozen`. msqld says 17, so neither is needed. `relallfrozen` is present (0)
  anyway.
