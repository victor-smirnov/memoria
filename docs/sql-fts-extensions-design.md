# SQL: extensions, pg_trgm, full text search, partitions as a no-op

Status: draft 2026-12-17. The user's scope, from the CRM compatibility report's group
"PostgreSQL features not there":

- `CREATE EXTENSION` parsed and kept; the extensions had are `pg_trgm` now and `vector`
  later (not in this plan); others refused.
- `pg_trgm` and PostgreSQL's full text search (FTS) in full: "the last large feature the
  applications need".
- `PARTITION BY` parsed and a no-op: a partitioned table is one table. Whether and how
  to partition is decided later.
- The report's two smaller gaps: functions in `pg_temp` (`CREATE FUNCTION pg_temp.f`, from
  the original migrations, about 16 tests together with pg_trgm), and
  `pg_export_snapshot()` (the backup, 9 tests).

This reverses part of docs/sql-pg-gaps-design.md's "not done" list (extensions, FTS,
GiST, partitions) by the user's decision of 2026-12-17.

## 1. The method: PostgreSQL's sources, ported

As for regular expressions (docs/sql-regex-design.md) and numeric: the corners are the
point. A parser of words, a stemmer, a trigram's rules written anew would differ from
PostgreSQL's in the cases the applications' tests pin. So:

- **Sources kept as PostgreSQL 19 has them**, compiled as C++ with a shim for `postgres.h`
  and the server's functions (`palloc` into the statement's arena, `ereport` into
  `Expected` at the entry points, `PG_FUNCTION_ARGS` replaced by plain entry functions).
  Licenses: PostgreSQL's (BSD-like), Snowball's (BSD); credit in the files and NOTICE.
  - `src/backend/utils/adt/ts*.c`, `tsvector*.c`, `tsquery*.c`, `tsrank.c`, `tsginidx.c`:
    the types and their operators, about 9 500 lines.
  - `src/backend/tsearch/*.c`: the parser (`wparser_def.c`), `to_tsany.c`, `ts_parse.c`,
    the dictionaries (simple, snowball, synonym, thesaurus, ispell), headline, about
    10 500 lines.
  - `src/backend/snowball/`: `dict_snowball.c` and the Snowball runtime with its
    generated stemmers (UTF-8 ones only: the engine's text is UTF-8), about 40 000 lines
    of generated C; the stop word files.
  - `contrib/pg_trgm/*.c`: `trgm_op.c`, `trgm_gin.c`, `trgm_regexp.c` (with
    `src/backend/regex/regexport.c` added to the regex port: the trigram extraction of a
    regex walks its NFA), about 4 300 lines. `trgm_gist.c` is not ported (6).
- **Values keep PostgreSQL's layout.** `tsvector` and `tsquery` are bytes (`s` values, as
  `uuid` and `jsonb`) holding the struct PostgreSQL has after its varlena header: the
  ported code reads and builds them unchanged, the binary protocol's `send`/`recv` are
  PostgreSQL's, and a stored value is what PostgreSQL would store. Their btree order is
  PostgreSQL's (`tsvector_cmp`, `tsquery_cmp`), so they key indexes and sort (T3's codes:
  the bytes of a canonical form are ordered as `*_cmp` orders; detailed in FTS1).

## 2. Character classes and case: a database's ctype (L1)

Today a database is PostgreSQL's `C` locale: `lower('ПРИВЕТ')` is `ПРИВЕТ`, `[[:alpha:]]`
is ASCII only. The ported code follows the database's ctype, and in `C`:
- pg_trgm's words are ASCII alphanumerics only (`pg_iswalnum` with no ctype): a Russian
  word yields no trigrams, `similarity('привет', 'привет')` is 0 — PostgreSQL's own result
  in a `C` database;
- the FTS parser takes any non-ASCII character as a letter (`wparser_def.c`'s C-locale
  rule), but `lower` leaves Cyrillic as it is: `to_tsvector('Привет')` is `'Привет':1`,
  and the Russian stemmer sees capitalized words.

Applications run PostgreSQL in a UTF-8 locale. PostgreSQL 17+'s builtin provider has
**`C.UTF-8`**: code-point order (the same order as the engine's `C`: UTF-8's bytes order
as its code points) and Unicode's character classes and case mapping (PostgreSQL's own
tables, `src/common/unicode_*`). It changes no index's order, only `lower`, `upper`,
`initcap`, `ILIKE`, the regex classes and case-insensitive matching, and what FTS and
pg_trgm take as letters.

- L1: `CREATE DATABASE ... LOCALE_PROVIDER builtin BUILTIN_LOCALE 'C.UTF-8'` (and
  `LOCALE 'C.UTF-8'`), kept in the database's attributes (CL5), shown in `pg_database`
  (`datlocprovider` `b`, `datlocale`), `lc_ctype` and `lc_collate` shown. The ctype is a
  property of the session's database, read by the case and class functions (one switch:
  ASCII tables or Unicode's).
- **Q1, the default of a new database: decided by the user, 2026-12-17.** msqld makes
  new databases `C.UTF-8` (Russian works in `lower`, `ILIKE`, pg_trgm, FTS out of
  the box); the embedded `Database` and the test inputs keep `C` (pgdiff compares with a
  `C` PostgreSQL; FTS inputs that need Unicode run against a `C.UTF-8` PostgreSQL:
  pgdiff gets a per-input locale line).
- As built (2026-12-17): the locale is the database object's (its own store:
  `Database::locale`, `set_locale`); `Storage::begin_statement` sets the thread's
  default ctype from it (kept across a switch of sessions by `StackSuspend`), and
  `ctype_collation(coll)` resolves the default collation to `pg_c_utf8`'s classes and
  case there: `lower`, `upper`, `initcap`, `casefold`, `ILIKE`, the regex classes and
  `~*`, pg_trgm's words. An explicit `COLLATE "C"` keeps ASCII's. msqld's `--locale`
  (C.UTF-8 by default) is a database's made by the server (`postgres`, in memory, or a
  new file); `CREATE DATABASE` takes `LOCALE`, `LC_CTYPE`, `BUILTIN_LOCALE` (C, POSIX,
  C.UTF-8; another 0A000); a copy keeps its template's (another asked: 22023, HINT
  template0). `pg_database`: provider `b`, `datcollate`, `datctype`, `datlocale`
  `C.UTF-8`. pgdiff runs msqld with `--locale C`; `-- pgdiff: locale C.UTF-8` in an
  input's first lines runs both sides in C.UTF-8 (pgdiff locale_c_utf8; msqld.cluster's
  locale section).

## 3. Extensions (E1): DDL that turns a built-in on

The user, 2026-12-17: no extension is a loadable module (a shared object); everything is
built into the server, and `CREATE EXTENSION` turns one on in a database.

- `CREATE EXTENSION [IF NOT EXISTS] name [WITH] [SCHEMA s] [VERSION v] [CASCADE]`: the
  database's flag that the extension is on, kept in its catalog (an object of kind
  `extension`: its name, the schema and version given or the defaults, its owner).
  `SCHEMA` and `VERSION` are checked (the schema exists; the version is one PostgreSQL
  installs) and shown, nothing more: the extension's functions and operators are the
  engine's, not objects in that schema.
- `DROP EXTENSION [IF EXISTS] name, ... [CASCADE | RESTRICT]`: off. `ALTER EXTENSION name
  UPDATE [TO v]`: the version shown (a no-op otherwise).
- `pg_extension` (with `plpgsql`'s row, as initdb has it), `pg_available_extensions`,
  `pg_available_extension_versions` (psql's `\dx`).
- Names: `pg_trgm` (R1); `plpgsql` is always there (42710 "already exists"); any other,
  `vector` included until it is built: PostgreSQL's 58P01 `extension "x" is not
  available`.
- Privileges: PostgreSQL's for a trusted extension (CREATE on the database).
- An extension's functions and operators resolve only while it is on (PostgreSQL's
  behaviour: `similarity()` without the extension is 42883), wherever its flag says it
  lives; indexes made with its operator classes keep it from being dropped without
  CASCADE (2BP01).

## 4. pg_trgm (R1, R2)

- R1, functions and operators: `similarity`, `word_similarity`, `strict_word_similarity`,
  `show_trgm`, `show_limit`, `set_limit`, the `%`, `<%`, `%>`, `<<%`, `%>>` operators and
  the distances `<->`, `<<->`, `<->>`, `<<<->`, `<->>>`; the settings
  `pg_trgm.similarity_threshold`, `pg_trgm.word_similarity_threshold`,
  `pg_trgm.strict_word_similarity_threshold` (reals in 0 .. 1, known to every session:
  the module is built in, PostgreSQL's after its first load).
  As built (2026-12-17): `lib/pg_trgm.cpp` compiles trgm_op.c unchanged but for its three
  variables, thread_local, set from the session's settings before each call;
  `lib/pg_port_rt.cpp` is the server the sources see (palloc into a call's arena,
  ereport as an `Expected`'s error by longjmp, notices to the statement's). The
  functions and the operators on text bind while the extension is on (in its schema
  when qualified; 42883 otherwise); `set_limit` sets the session's setting.
  `Fn` grew past 256 entries: uint16_t. pgdiff pg_trgm_r1, pg_trgm_r1b.
- R2, indexes: `gin_trgm_ops` (GIN, docs/sql-gin-design.md: an entry per trigram) for
  `%`, `<%`, `%>`, `<<%`, `%>>`, `LIKE`, `ILIKE`, `~`, `~*`, `=`; the rows found
  rechecked. `gist_trgm_ops` (`USING gist`) is accepted and built as the same inverted
  index (6); its `siglen` parameter accepted. `ORDER BY col <-> 'x' LIMIT n` (GiST's
  nearest-neighbour scan) runs as a top-N sort over the rows (docs/sql-top-n.md), the
  same rows.
- Costs: `similarity` and an index lookup of `ILIKE '%abc%'` against a seq scan, counted
  (callgrind, `build/release`).
- R2 as built (2026-12-17): `GinOpclass::trgm_ops` (gin.hpp), an entry per trigram (3
  bytes, gin_extract_value_trgm's, in the database's ctype); queries by
  `trgm::gin_query` (pg_trgm.cpp): `%`, `%>` (`x <% col`), `%>>` (`x <<% col`) a new
  mode `at_least` (gin_trgm_consistent's bound: the rows of `ceil(threshold * n)`
  query trigrams or more, one at least; no trigram: no row, as PostgreSQL's), `LIKE`,
  `ILIKE` (generate_wildcard_trgm) and `=` all of them (none: the scan). The binder's
  `gin_read` takes these conjuncts (a varchar column through its cast to text); the
  rows are rechecked. `USING gist (col gist_trgm_ops [(siglen = n)])` is the same
  index (`pg_indexes` says gist; siglen checked 1 .. 2024); `CREATE INDEX` refuses the
  opclasses while the extension is off; `DROP EXTENSION pg_trgm` 2BP01 with its
  indexes, `CASCADE` drops them. `amvalidate` true. The thresholds are read once a
  statement (`Ctx::trgm_limits`; set_config and set_limit forget them).
  Not built (R2b built `~`, `~*`): `ORDER BY col <-> x` is a top-N sort, not an ordered index read;
  indexes over expressions (`gin (lower(col) gin_trgm_ops)`).
- R2b, `~` and `~*` by the index (design 2026-12-19). PostgreSQL's way, ported:
  `regexport.c` joins the regex port (lib/pg_regex: the compiled regex's NFA, its
  states, arcs and colors, read through `pgre_raw`), `trgm_regexp.c` joins pg_trgm.cpp
  over the port (lib/pg_port: `regex/regexport.h` over `pgre_raw`, `utils/hsearch.h`'s
  dynahash calls over a hash map freed with its memory context). `createTrgmNFA` gives
  the query's trigrams and its packed graph; GIN's consistent function for them,
  `trigramsMatchGraph`, is a path from the initial state to the final one over the arcs
  whose color trigram has a trigram the row has. It is not an and/or tree of entries
  (`GinQuery::Mode::tree` would grow with the paths), so a new mode, `graph`: the
  candidates are the rows of any of the trigrams (GIN's default search mode), each kept
  when the graph has such a path for its trigrams (the graph copied out of the call's
  arena into `GinQuery`, the search ported as is), then rechecked as every GIN read. No
  trigram, or a graph too complex (`createTrgmNFA` NULL): the scan. Laws: the rows are
  the scan's (the GIN law of R2 with random regular expressions, `~` and `~*`, in C and
  C.UTF-8); the candidates include every row the regex matches (a row the graph drops
  that the regex matches is missing from the index's rows: the same law sees it).
- R2b as built (2026-12-19): lib/pg_regex/regexport.c (pg_regexport.cpp; its
  check_stack_depth the port's stack check), `pgre_raw::nfa_*` and `color_*`;
  lib/pg_port's `regex/regexport.h` and `utils/hsearch.h` (pg_port_rt.cpp: a hash map
  keyed by the entries' own bytes, entries the context's chunks, the map freed by the
  context's reset); the port's `regex_t` holds its regex by a holder in its context (the
  reset callback's argument was the `regex_t`, a stack variable in createTrgmNFA).
  `GinStrategy::regex`, `iregex`; `GinGraph` (gin.hpp: groups, states' arcs,
  `matches` = trigramsMatchGraph with reusable work space); `trgm::gin_query` copies
  createTrgmNFA's trigrams in its order and its graph. `Storage::gin_lookup`'s graph
  mode reads each trigram's rows, then, as GIN's triConsistent, finds the color
  trigrams every path needs (no match with their trigrams absent and all others
  present): the candidates are the intersection of their trigrams' rows (none such:
  the union of all), each kept when the graph matches the trigrams it has. The binder's
  `gin_read` takes `col ~ x`, `col ~* x`.
  Tests: the law in sql_gin_test.cpp (two predicates of eleven are `~`, `~*` of random
  regexes: anchors, alternation, classes, repeats; the plans name the index);
  PostgreSQL's pg_trgm.sql's regex queries through the index equal (regress_pg_trgm 169
  of 190, its differences EXPLAIN's form as before).
  Costs (sql_bench, 100000 rows, scripts/perf-probe.sh, median of 5; before: X2's
  build): trgm-regex (`s ~ 'm 1234[0-9] (red|blue)'`, every row shares trigrams of
  "item") 1129.00 M by the scan before (trgm-regex-scan) -> 24.25 M by the index (the
  union of the trigrams' rows checked by the graph: 92.10 M; its work space reused:
  66.20 M; the needed color trigrams' intersection: 24.25 M; of it createTrgmNFA
  6.9 M, the regex library's first-use tables 6.7 M once a process); scan-rows
  112.03 M -> 112.03 M, insert 1137.28 M -> 1137.50 M (within the spread, 0.19 %),
  keyed-insert 729.79 M -> 729.79 M, ixrange 112.58 M -> 112.58 M, trgm-ilike
  3.10 M -> 3.10 M.
  Tests: pgdiff pg_trgm_r2 (48 of 48), PostgreSQL's own pg_trgm.sql, pg_word_trgm.sql,
  pg_strict_word_trgm.sql, pg_utf8_trgm.sql (regress_pg_*: equal but EXPLAIN's form);
  the law in sql_gin_test.cpp ("trigram indexes find the rows a scan finds": 1000
  random predicates a locale, C and C.UTF-8, with updates, deletes, a rollback).
  Costs (callgrind, `benchmarks/sql_bench 100000 <probe>`, the query's instructions):

  | probe | by the index | the scan |
  |---|---|---|
  | `s % '827cbc 6dafe7'` (md5 words: few rows share its trigrams) | 12.9 M | 1162 M |
  | `s ILIKE '%M 1234%'` | 3.2 M | 279 M |
  | `s % 'item 12345 blue'` (every row shares `item`: the bound passes all) | 2232 M | 1375 M |
  | 100,000 rows inserted | 6881 M (68.8 K/row, ~18 trigrams) | 907 M (9.1 K/row) |

  The common-word case reads every posting list and every row: the engine has no
  statistics to choose the scan (PostgreSQL's planner may). An insert's cost is the GIN
  path's (jsonb_ops's ~3.7 K an entry): its batch's keys sorted (`index_add_sorted`,
  47%). The thresholds were read per row at first (34% of the scan's cost), now once.

## 5. Full text search (FTS1–FTS4)

- **FTS1, the types**: `tsvector`, `tsquery`, `regconfig`, `regdictionary`; input,
  output, binary I/O, comparison, the operators `@@` (both orders, and text forms),
  `@@@`, `||`, `&&`, `!!`, `<->`, `@>`, `<@`; the functions of `tsvector_op.c`,
  `tsquery*.c`, `tsrank.c`: `setweight`, `strip`, `length`, `ts_delete`, `ts_filter`,
  `unnest`, `tsvector_to_array`, `array_to_tsvector`, `numnode`, `querytree`,
  `tsquery_phrase`, `ts_rewrite`, `ts_rank`, `ts_rank_cd`; arrays of them; btree order.

  As built (2026-12-17): `lib/pg_tsearch_port.cpp` compiles `tsvector.c`,
  `tsvector_parser.c`, `tsvector_op.c`, `tsquery.c`, `tsquery_op.c`, `tsquery_util.c`,
  `tsquery_cleanup.c`, `tsquery_rewrite.c`, `tsrank.c` and `nodes/list.c` unchanged but
  for `#ifndef MEMORIA_PORT` around what is the engine's or FTS2's (marked MEMORIA):
  `tsvector_unnest`, `ts_stat` and the triggers, `tsquery_rewrite_query`'s SPI; the
  identifier `operator` (C++'s keyword) is renamed by a macro. The stand-ins grew
  `nodes.h` (List only), `stringinfo.h`, `pqformat.h`, `miscnodes.h` (soft errors:
  `pg_input_is_valid`, `pg_input_error_info`), `fmgrprotos.h` (generated from
  `pg_proc.dat`), `qsort_arg`. `lib/pg_tsearch.cpp` binds them: a table of signatures
  (`Fn::ts_fn`, the signature's index its first argument), the operators by
  `tsearch::operator_signature` (`@@`, `@@@` either order, `||`, `&&`, `!!`, `<->`,
  `@>`, `<@`); an unknown operand takes the other side's type, `unknown @@ tsquery`
  (text's, `to_tsvector`'s) waits for FTS2. Two are the engine's: `unnest(tsvector)`
  (`SrfCall::Kind::tsearch`, in FROM with its columns `lexeme`, `positions`, `weights`,
  and in the select list as a record) and `ts_rewrite(tsquery, text)` (the query run
  nested, then `tsquery_rewrite_query`'s loop).
  - The order: `vector_key` and `query_key` write bytes ordered as `silly_cmp_tsvector`
    and `CompareTSQ` order (their equality is cmp's: a tsquery's weights and prefixes are
    not compared; the tree walked by an explicit stack). Comparison, hash, `GROUP BY`,
    `DISTINCT`, sorts (rows of these types sort by `compare`, not bytes) and btree keys
    (dense code 0x68, escaped as a string's) all use them. The law in
    `tests/unit/sql_tsearch_test.cpp`: `<`, `=`, `>`, `ORDER BY`, `GROUP BY` and an
    index's point and range reads agree with `tsvector_cmp` and `tsquery_cmp` over random
    values. No `min` / `max` (PostgreSQL has none).
  - Moved to FTS2: `regconfig`, `regdictionary` and the text forms of `@@` (they need the
    configurations).
  - Divergence: a tsquery literal without lexemes gives no NOTICE (a literal's input runs
    without the statement's notices; `to_tsquery`'s will have it). Closed by N-R2
    (docs/extensions-partitions-review.md): the binder's (Storage::bind_notices, kept in
    the statement and given with its next run, at the literal). A value cast at run time
    (a column's text `::tsquery`) still gives none.
  - Costs (sql_bench, callgrind, 100 000 rows of three lexemes with positions): `v @@
    'item & (blue | red) & !1234'` 3.5 K a row (`TS_execute` and the port's call: its
    arena, its `setjmp`), a phrase 3.0 K, `(text)::tsvector` 8.6 K, `ORDER BY v` 6.1 K a
    row. The sort was 47.6 K a row while `compare` built both keys (`vector_key`, half
    of it allocations): a tsvector is compared in place now (silly_cmp_tsvector's
    order on the images, the law above its test), a tsquery's keys and the hashes' in a
    thread's buffers. The engine's other paths: `distinct` 185.29 M before, 184.82 M
    after, `sort` (text) 115.15 M and 115.32 M, `trgm-insert` 6880.8 M and 6881.5 M (a
    type check of one comparison, `is_tsearch`, in hash and dense keys' paths).
  - Found on the way: the role statements' hostile test failed once (1 in 6 runs):
    `GRANT a TO b` against a committed `DROP ROLE` read the role in the database's
    snapshot and wrote it on the cluster's head where it was gone: XX000 "no role of
    RID n". Now 40001 with the same DETAIL as CL3's check of the roles a transaction
    refers to (`replace_role`, `drop_role` on the cluster).
  - Found on the way: an array's assignment checked only that both sides were arrays
    (`text[]` into `int[]` passed, a `bytea[]` parameter into `tsvector[]` failed with
    42846), and its message said `unknown[]`; now the elements' assignment rules, 42804
    with the array's type.
  - Tests: pgdiff `regress_tstypes.sql` (PostgreSQL's tstypes.sql: 188 of 238 equal, the
    50 others `to_tsvector` / `to_tsquery`, FTS2's), `fts1_types.sql` (87 of 90, the
    NOTICE above); the values matrix (V4) through every client, binary included; the
    Python and Java packages know the types' array OIDs.
- **FTS2, parsing and the configurations**: the default parser, `to_tsvector`,
  `to_tsquery`, `plainto_tsquery`, `phraseto_tsquery`, `websearch_to_tsquery`, their
  `json`/`jsonb` forms, `ts_headline` (text, json, jsonb), `ts_debug`, `ts_lexize`,
  `ts_parse`, `ts_token_type`, `ts_stat`, `get_current_ts_config`,
  `tsvector_update_trigger(_column)`; the setting `default_text_search_config`. The
  built-in objects as initdb makes them: the parser `default`, the templates, the
  dictionaries `simple` and one Snowball dictionary per language with its stop words, the
  configurations `simple` and one per Snowball language (PostgreSQL 19 has 31), in
  `pg_ts_parser`, `pg_ts_template`, `pg_ts_dict`, `pg_ts_config`, `pg_ts_config_map`.
  As built, FTS2a (2026-12-17): `lib/pg_tsearch_port.cpp` compiles `ts_utils.c`,
  `dict.c`, `dict_simple.c`, `ts_parse.c`, `wparser_def.c` and `to_tsany.c` as they are;
  `dict_snowball.c` and libstemmer's UTF-8 modules are translation units of their own
  (their statics repeat), the ISO-8859 and KOI8 modules left out (`#ifndef
  MEMORIA_PORT`: a database is UTF-8). `ts_cache.c` is the engine's
  (`lib/pg_ts_cache.cpp`): the objects are built in (`lib/ts_objects.cpp`: the parser
  `default` 3722, the templates `simple` 3727, `synonym`, `ispell`, `thesaurus` and
  `snowball` 13700, the dictionary `simple` 3765 and `<language>_stem` 13701 + 2i, the
  configuration `simple` 3748 and `<language>` 13702 + 2i, i a language's place in
  `snowball_create.pl`'s 31, mapped as it maps them: hindi's and russian's ASCII words
  `english_stem`'s), a dictionary's state (its template's init, a Snowball
  environment its lexize changes) in a memory context of its own, the thread's (msqld's
  threads share none), made at its first use; one whose init failed is dropped at the
  next lookup. The stop word files are in the binary (`#embed`,
  `lib/pg_tsearch_data.cpp`), read through `tsearch_readline` as `share/tsearch_data/`'s.
  `regconfig` (3734) and `regdictionary` (3769) are reg types (their input a literal's
  error at its position, as `regclass`'s); `default_text_search_config` is
  `pg_catalog.english`, initdb's for the locales C, POSIX and C.UTF-8 (a name kept
  qualified, another 22023 as PostgreSQL's check hook). `text @@ tsquery` and `text @@
  text` bind as PostgreSQL resolves them (an unknown side of a string or a tsquery is
  text); `tsvector @@ ANY (tsquery[])` and the tsqueries' `@>`, `<@` under ANY / ALL call
  the operator an element. The port's palloc cuts chunks from 8 KB regions of the
  context (a chunk above 1 KB its own malloc; pfree gives back the last chunk cut, as
  repalloc grows it in place; a thread keeps 16 regions): a call's pallocs were a malloc
  each, a third of `to_tsvector`'s cost. Left for FTS2b: `ts_headline`, `ts_debug`,
  `ts_parse`, `ts_token_type`, `ts_stat`, the triggers, the json forms (0A000 now).
  Tests: pgdiff `regress_tsearch` (PostgreSQL's tsearch.sql, 391 of 461 equal: FTS2b's,
  FTS4's indexes, `SET STORAGE`, `INCLUDE`, EXPLAIN's form), `regress_tstypes` now 238 of
  238, `fts2_parse` (92 of 92), `fts2_utf8` (C.UTF-8, 14 of 14); the laws in
  `sql_tsearch_test.cpp` (a text matches its own `plainto_tsquery` and
  `phraseto_tsquery` under six configurations; four threads' dictionaries give one
  thread's results). Costs (sql_bench, callgrind, a row):
  `to_tsvector('simple', s)` 14.0 K (19.0 K with a malloc a palloc), `to_tsvector('english',
  ...)` of eight words 42.9 K (53.5 K), `plainto_tsquery` 18.7 K, `text @@ text` 28.5 K;
  the regions also took FTS1's and R1's: ts-match 352.6 M -> 322.1 M, ts-in 859.4 M ->
  717.5 M, a `%` scan (trgm-sim-common-scan) 1375 M -> 1139 M; distinct 184.82 M ->
  184.80 M, sort 115.32 M -> 115.01 M, array-any 180.4 M.
  As built, FTS2b (2026-12-17): `wparser.c` (ts_headline's forms) and
  `commands/tsearchcmds.c`'s `deserialize_deflist` compiled as they are, the SRF part of
  `wparser.c` the engine's (`#ifndef MEMORIA_PORT`); `define.c`'s `defGet*` and the
  `Integer`, `Float`, `Boolean` nodes in the port's runtime. The SRFs (`tsearch::Srf`,
  a `SrfCall` of kind `tsearch` in FROM and in the select list): `ts_token_type(oid |
  text)` (42704 an unknown name, XX000 an unknown OID, as PostgreSQL's), `ts_parse`
  (the parser's `prsstart`, `prstoken`, `prsend`), `ts_debug([regconfig,] text)` as
  `system_functions.sql` defines it (each mapped dictionary's `ts_lexize`, the first
  that knows the token; an unmapped token `{}`, NULL, NULL), `ts_stat(query [,
  weights])` (the query a nested statement, its error with PostgreSQL's `QUERY:`; 22023
  unless one tsvector column; `ts_accum`'s counts, in lexeme order). The json forms
  (`to_tsvector(json | jsonb)`, `json(b)_to_tsvector` with their flags, `ts_headline`
  on json and jsonb) go through three hooks of `pp::Env` (the values in order, a flag
  array's items, the value with its strings replaced): PostgreSQL's
  `iterate_json(b)_values` and `transform_json(b)_string_values` over the engine's json.
  `tsvector_update_trigger(_column)` are built-in trigger functions (`Trigger::builtin`,
  no function object; the trigger's document names it, `pg_trigger.tgfoid` 3752 and
  3753): PostgreSQL's checks at a firing (BEFORE, ROW, INSERT or UPDATE; the columns'
  types, 42703, 42804, a configuration schema-qualified, 22023), the text columns parsed
  into one `ParsedText`, an UPDATE that sets none of them keeps the tsvector. The
  configuration column of `_column` is an `oid` (`regconfig` is no column's type here).
  Tests: pgdiff `regress_tsearch` 432 of 461 (the rest FTS4's indexes, `SET STORAGE`,
  `INCLUDE`, EXPLAIN's form), `fts2b` (98 of 98: the SRFs, the headline's options, the
  json forms and flags, the triggers and their errors); the law in
  `sql_tsearch_test.cpp` (ts_debug's lexemes are to_tsvector's, ts_stat's counts are
  the documents' lexemes counted with and without weights, the trigger's tsvector is
  to_tsvector of its columns joined, kept by an UPDATE of no text column). The json
  hooks are function pointers (`std::function`s assigned at each call cost
  `to_tsvector('simple')` 1.1 %); `pg_database_locale()` is a load of a thread-local
  the call sets (it was a call a character, 4 % of `to_tsvector`, and it wrote a
  global every thread shared). Costs (sql_bench, callgrind, 100000 rows):
  `ts_headline('english', s, q)` 19.2 K a row (ts-headline 1915.5 M), an INSERT through
  `tsvector_update_trigger` 24.3 K a row (ts-trigger-insert 2432.0 M; 9.1 K without a
  trigger), `ts_stat` 6.9 K a document of three lexemes (ts-stat 685.5 M);
  ts-parse-simple 1404.8 M -> 1355.4 M, ts-parse-english 4288.6 M -> 4150.4 M,
  ts-text-match 2852.3 M -> 2791.4 M, trgm-sim-common-scan 1139 M -> 1121.8 M (the
  locale); ts-match 322.1 M -> 327.0 M (49 a row: the call sets the locale and the
  hooks); distinct 184.80 M -> 184.78 M, sort 115.01 M -> 115.00 M.
- **FTS3, the user's objects**: `CREATE / ALTER / DROP TEXT SEARCH CONFIGURATION` (COPY,
  ADD / ALTER / DROP MAPPING), `... DICTIONARY` on the templates `simple`, `snowball`,
  `synonym`, `thesaurus`, `ispell` (their files, `.syn`, `.ths`, `.affix`, `.dict`,
  `.stop`, read from a directory: `msqld --tsearch-data DIR`, then the engine's own:
  Snowball's stop words and PostgreSQL's samples; an installed PostgreSQL's
  `tsearch_data` is not read unless named). A parser or
  template of the built-in functions only (no C is loaded). Ownership, `COMMENT ON`,
  psql's `\dF`.
  Design (2026-12-18). Two steps: FTS3a the objects on the templates `simple` and
  `snowball`, FTS3b the templates `synonym`, `thesaurus`, `ispell` (dict_synonym.c,
  dict_thesaurus.c, dict_ispell.c, spell.c ported) and their files.
  - The objects are the database's catalog's (the rule of state in the snapshot): kinds
    `tsdict` and `tsconfig`, an object's OID its pg_oid. A dictionary's document: its
    template's OID and its options (`options_text`'s form, read back at the load); a
    configuration's: its parser and its map, a dictionary by its OID (a built-in's) or
    its RID (a user's, a reference of the object: DROP SCHEMA, the dependency).
    ALTER writes the object anew (an immutable `tsearch::Dict` / `Config` replaced).
  - Names: a qualified name in its schema, an unqualified one by the search path
    (pg_catalog first unless the path names it), regconfig's and regdictionary's input
    and output, `default_text_search_config`, the ts functions alike.
  - The port's ts_cache asks the engine through `pp::Env` (the running statement's
    storage): a dictionary's and a configuration's definition by OID. Its entries are
    keyed by the definition (held: no address reused), not by the OID: two databases on
    one thread have the same OIDs, an ALTER in a transaction is that transaction's. An
    entry whose definition no catalog holds any more is freed at the next miss.
  - A dictionary's options are checked at CREATE and ALTER by its template's init
    (PostgreSQL's verify_dictoptions), in a call of the port.
  - Dependencies: a configuration on its dictionaries (DROP DICTIONARY: 2BP01, CASCADE
    drops the configurations, as PostgreSQL's pg_depend makes it); indexes, views and
    tables whose SQL names a configuration or a dictionary in a literal (`'english_x'`,
    the collations' way, G15): 2BP01, a RENAME or SET SCHEMA of one refused (0A000).
  - CREATE TEXT SEARCH PARSER and TEMPLATE name the engine's built-in functions
    (`prsd_start`, `dsimple_lexize`, ...: the port's, `ts_function_named`); another
    name is 42883 as PostgreSQL's for a function that does not exist. DROP of a
    built-in 2BP01 ("required by the database system").
  As built, FTS3a (2026-12-18): grammar `ts_stmt` (CREATE / ALTER / DROP TEXT SEARCH
  PARSER | TEMPLATE | DICTIONARY | CONFIGURATION; a definition's word a `col_label`, so
  `END = prsd_end` parses; RENAME TO, SET SCHEMA, OWNER TO, ALTER DICTIONARY's options,
  ADD / ALTER / DROP [IF EXISTS] MAPPING, ALTER MAPPING [FOR ...] REPLACE a WITH b;
  `COMMENT ON TEXT SEARCH ...`). The catalog's kinds `tsparser`, `tstemplate`,
  `tsdict`, `tsconfig` (a parser's and a template's methods in `sql`; a dictionary's
  template in `trig`, its options in `sql`; a configuration's parser and its map in
  `trig`, a user dictionary by `TsUserRef | RID`), each kind a name space of its own,
  dictionaries and configurations owned (`must_own`, OWNER TO, REASSIGN OWNED, DROP
  OWNED; a parser and a template superuser's, as PostgreSQL). `tsearch::Object` is the
  base of `Parser`, `Template`, `Dict`, `Config`; `tsearch::Objects` the view of a
  database's (`StorageTsObjects`, ts_catalog.cpp: an OID below 16384 a built-in's, a
  name by the search path, `shown` qualified unless the path finds it), set in
  `pp::Env::ts_objects` for a call of the port. pg_ts_cache.cpp keys its entries by the
  definition's `shared_ptr` (an entry its own memory context; freed at a miss once no
  catalog holds the definition); `default_text_search_config` resolved through the
  database (stored qualified, `SET ... = 'ts.c2'`); `getTSCurrentConfig` caches only a
  name of pg_catalog's. A dictionary's options checked by its template's init (FTS3's
  `verify_dict_options`: DefElems of PostgreSQL's kinds, a template without init "does
  not accept options"). DROP: dependents 2BP01 with PostgreSQL's DETAIL, CASCADE's
  NOTICEs (configurations before dictionaries), a literal naming one in a table's,
  view's or index's SQL 2BP01 for CASCADE too (`ts_literal_dependents`; RENAME and SET
  SCHEMA of such refused 0A000); DROP SCHEMA drops or refuses its objects. A duplicate
  name is PostgreSQL's unique violation (23505, `pg_ts_dict_dictname_index` and the
  like), a duplicate mapping `pg_ts_config_map_index`'s. pg_ts_parser, pg_ts_template,
  pg_ts_dict, pg_ts_config, pg_ts_config_map list the database's objects; the built-ins'
  descriptions in pg_description; `obj_description(oid, 'pg_ts_config')` and the
  three others; `pg_ts_*_is_visible` by the search path (psql's `\dF`, `\dFd`, `\dFp`,
  `\dFt` as PostgreSQL's). A built-in dictionary or configuration found by its OID
  directly (`tsearch::dict`, `config`: the OIDs are dense). Found on the way: an
  unknown schema in a `regconfig` literal said `schema ... does not exist` (PostgreSQL:
  the configuration does not exist); DROP OWNED left collations (G15) and
  `object_description` named them "object N". Not built: a configuration's or a
  dictionary's privileges (PostgreSQL has none either), ALTER ... OWNER of a parser or a
  template (PostgreSQL has none). Tests: pgdiff `fts3_objects` (157 of 161: a stop word
  file's path, an OID in a DETAIL, the built-ins are not droppable), `regress_tsearch`
  449 of 461 as before; the laws in `sql_tsearch_test.cpp` (after random ADD / ALTER /
  DROP / REPLACE MAPPING and ALTER DICTIONARY, a configuration parses as one made at once
  from its pg_ts_config_map rows; two databases' objects of one OID on one thread parse
  by their own definitions). Costs (sql_bench, callgrind, 100000 rows): a lookup a
  token through the database's view (a virtual call, a `shared_ptr` a definition, the
  map by pointer) was ts-parse-simple 1223.2 M -> 1267.1 M, ts-parse-english 3992.2 M
  -> 4079.8 M, ts-text-match 2794.4 M -> 2867.8 M; the built-ins' entries now by OID in
  a direct-mapped table of 64 slots a kind (a built-in's entry is never freed), the
  database's asked only for an OID from 16384: ts-parse-simple 1223.2 M -> 1226.7 M,
  ts-parse-english 3992.2 M -> 4001.9 M, ts-text-match 2794.4 M -> 2798.1 M, ts-match
  326.8 M -> 327.3 M, ts-expr-selective 23.48 M -> 23.48 M, distinct 184.81 M ->
  184.82 M, sort 114.98 M -> 115.00 M.
  Design of FTS3b (2026-12-18): PostgreSQL 19.0's dict_synonym.c, dict_thesaurus.c,
  dict_ispell.c, spell.c and regis.c compiled as they are in a translation unit of
  their own (pg_tsearch_dicts.cpp; spell.c is the largest).
  - spell.c's affixes compile regular expressions by `pg_regcomp`: the port's
    `regex/regex.h` is a stand-in over R1's engine (`pgre_raw::compile`, `exec`), the
    database's ctype kind the collation's; the regex freed with the dictionary's
    context (the port's contexts get PostgreSQL's reset callbacks,
    `MemoryContextRegisterResetCallback`).
  - The files: `get_tsearch_config_filename`'s name looked up in `--tsearch-data DIR`
    (msqld's option, `Database::Options::tsearch_data`; a process's setting, read by
    every database), then among the built-in ones: the stop word lists and
    PostgreSQL's samples (`synonym_sample.syn`, `thesaurus_sample.ths`,
    `ispell_sample.*`, `hunspell_sample*`), the ones its regression tests read. No
    other directory is searched by default (the engine does not depend on an
    installed PostgreSQL).
  - The thesaurus names its subdictionary by name: `get_ts_dict_oid` by the
    database's view (`stringToQualifiedNameList`, the search path). As PostgreSQL, no
    dependency is recorded (a DROP of the subdictionary leaves a thesaurus that fails
    at its use: 42704).
  - A file is read when the dictionary's entry is made (its init): its contents are
    the entry's until the definition changes; a changed file is read again by an
    ALTER of the dictionary (PostgreSQL's: by a new session).
  As built, FTS3b (2026-12-18): pg_tsearch_dicts.cpp compiles dict_synonym.c,
  dict_thesaurus.c, dict_ispell.c, spell.c and regis.c unchanged (spell.c's `new`
  renamed by a macro, NIStartBuild's CurTransactionContext the current context: a
  failed init's build context goes with the call's); `regex/regex.h`'s pg_regcomp,
  pg_regexec, pg_regerror over `pgre_raw` (the database's ctype kind), the regex
  released by a reset callback of its context; `catalog/namespace.h`'s
  get_ts_dict_oid and `utils/regproc.h`'s stringToQualifiedNameList by the database's
  view (pg_ts_cache.cpp). A dictionary's context is made under the current one and
  detached when its init returns (a thesaurus's subdictionary is made inside the
  thesaurus's init: the single "pending" context of FTS3a would have been deleted
  under it). A dictionary's entry keeps the definitions its init looked up (a
  thesaurus's subdictionary, by OID): another definition at a hit makes the entry
  again, PostgreSQL's invalidation (the thesaurus file compiled by the subdictionary
  as it is now; a dropped one 42704 at the thesaurus's use, a new one of its name
  taken). The options are kept as serialize_deflist writes them (an Integer's or a
  Float's value unquoted, `casesensitive = 1`) and read back by deserialize_deflist
  for the init (FTS3a quoted every value: `CaseSensitive = 1` failed "requires a
  Boolean value"). A duplicate name is found after the init (PostgreSQL's order:
  verify_dictoptions, then the insert). `--tsearch-data DIR` (msqld;
  `Database::set_tsearch_data`): a file there before a built-in one; the samples
  built in (#embed). Tests: pgdiff `regress_tsdicts` (PostgreSQL's tsdicts.sql, 131 of
  131), `fts3b_dicts` (56 of 59: a missing file's path); the laws in
  `sql_tsearch_test.cpp` (through random ALTERs, DROPs and CREATEs of a thesaurus's
  subdictionary, its to_tsvector is a fresh thesaurus's, 42704 while there is none;
  `--tsearch-data`'s files before the built-in ones). Costs (sql_bench, callgrind, 100000 rows of ts-parse-english's text and
  its words): through a configuration copied from english 4026.4 M (ts-parse-user;
  english itself 3989.9 M: the user configuration found through the database's view
  each call, 0.4 K a row), with ispell before english_stem 4978.1 M (ts-parse-ispell,
  ispell_sample), synonym 3126.4 M (ts-parse-synonym: a synonym's word skips the
  stemmer), thesaurus 4206.7 M (ts-parse-thesaurus); ts-parse-simple 1226.7 M ->
  1224.4 M, ts-parse-english 4001.9 M -> 3989.9 M, ts-match 327.3 M -> 327.7 M,
  ts-headline 1769.2 M -> 1764.6 M, distinct 184.82 M -> 184.79 M, sort 115.00 M ->
  115.16 M.
- **FTS4, indexes**: GIN `tsvector_ops` (an entry per lexeme; a query's prefix `:*` a
  range of entries; weights and positions rechecked), `USING gist` on `tsvector` built as
  the same (6); an expression index `to_tsvector('english', body)` used for
  `to_tsvector('english', body) @@ q` (the expression matched, as for other expression
  indexes). Costs: `to_tsvector` throughput, an `@@` lookup against a scan.
  As built, FTS4 (2026-12-18): `GinOpclass::tsvector_ops` (gin's default for tsvector,
  gist's too) and `tsquery_ops` (gist's default for tsquery; gin has none, as
  PostgreSQL). An entry a lexeme, a lexeme longer than 1717 bytes its first 1717 (the
  index key's room; rows are rechecked, a prefix's range still finds it).
  `col @@ q` and `q @@ col` (and `@@@`) read by the query's tree
  (`tsearch::gin_match_query`, tsquery_requires_match's: a NOT requires nothing, an OR
  requires both sides, AND and a phrase either; nothing required: the scan, PostgreSQL's
  GIN_SEARCH_MODE_ALL; an empty query: no row), a prefix `:*` the entries of
  `[p, p's successor)` (`GinQuery::prefix`); every row rechecked by `@@` (weights,
  positions, phrases, NOTs). tsquery's `col @> x` all of x's lexemes; `col <@ x`
  the scan (no posting list says "only these"). USING gist builds the same index:
  `tsvector_ops (siglen = n)` 1 .. 2024 kept and shown (`Index::opclass_params`), the
  parameters checked in order as parseLocalRelOptions (unknown, twice, out of bounds);
  `Index::gist` keeps the method (relam 783, pg_am's gist; pg_opclass's three rows
  with PostgreSQL's OIDs). An index on an expression (`USING gin
  (to_tsvector('english', body))`): its value computed (index_keys, G10's), the
  planner matching `to_tsvector('english', body) @@ q` by the expressions' keys
  (`set_key`'s, the query's slots as the table's); the expression must be immutable
  (to_tsvector without a configuration is stable: 42P17, as PostgreSQL), so a
  `regconfig` / `regdictionary` literal is a constant at bind time (its input run,
  PostgreSQL's parse analysis) and the ts functions have pg_proc's volatility
  (`tsearch::immutable`); a GIN index with a predicate is refused (0A000: the
  planner cannot prove a query within it). Found on the way: an index `USING gist (s
  gist_trgm_ops)` was loaded as a btree index after a restart (its kind came from
  "gin" only: not read by the planner, its container then given btree keys); a GIN
  index on an expression read its column -1 before the refusal. Not built: `INCLUDE`,
  ordered reads by `<->`, `ts_rank` by the index. Tests: pgdiff `regress_tsearch` 449 of
  461 (the rest EXPLAIN's form, `SET STORAGE`, `INCLUDE`), `fts4_indexes` (58 of 59
  since N-R2: an expression's deparsed casts); the law in
  `sql_tsearch_test.cpp` (random queries of and, or, not, phrases, prefixes and weights:
  gin, gist and the expression's index give the scan's rows, through updates, deletes,
  inserts). Costs (sql_bench, callgrind, 100000 rows of three lexemes):
  `v @@ 'item & 12345'` 23.5 M by the index (ts-gin-selective; `item` is in every row,
  its list intersected) against 267.9 M by the scan (ts-scan-selective), the same by
  the expression's index 23.5 M (ts-expr-selective); a word of every fourth row 255.5 M
  (ts-gin-common), a prefix of eleven rows 0.18 M (ts-gin-prefix); an insert 18.7 K a
  row with the index (ts-gin-insert), 8.7 K without (ts-noindex-insert). The GIN
  maintenance through the row (an expression's value): gin-insert 4917.6 M -> 4897.5 M,
  trgm-insert 6788.7 M -> 6788.4 M, jsonb-insert 930.4 M -> 930.6 M, gin-contains 42.60 M
  -> 42.40 M; the `regconfig` literal a constant: ts-parse-simple 1355.4 M -> 1223.2 M
  (`to_tsvector('simple', s)` ran regconfigin a row); ts-match 327.0 M -> 326.8 M,
  distinct 184.78 M -> 184.81 M, sort 115.00 M -> 114.98 M.

## 6. GiST

The engine has no GiST, and builds none here: `USING gist` with the trigram and the
`tsvector` operator classes makes the GIN-like inverted index under the name and access
method PostgreSQL shows (`pg_am` `gist`, `\d` shows `gist`). Answers are the same (both
recheck); what differs is cost (GiST is lossy and smaller, an inverted index exact and
larger) and GiST's ordering scan (a sort here). Other GiST uses (ranges, `EXCLUDE`
constraints) stay refused as now.

## 7. Partitions as a no-op (P1)

A partitioned table is one physical table; a partition is a view of its rows.

P1 needs views that are updatable: none was (INSERT, UPDATE, DELETE into a view
without INSTEAD OF triggers: 55000, "Views are not automatically updatable here";
`WITH CHECK OPTION` a syntax error). P1a builds them first, P1b the partitions on them.

- **P1a, automatically updatable views** (design 2026-12-18), PostgreSQL's
  rewriteTargetView:
  - A view is automatically updatable as view_query_is_auto_updatable decides: one
    FROM item, a table or such a view; no WITH, DISTINCT, GROUP BY, HAVING, set
    operation, LIMIT / OFFSET, aggregate, window function or set-returning function in
    its select list. Otherwise INSERT / UPDATE / DELETE fail as PostgreSQL's (55000
    "cannot insert into view", the reason in DETAIL, the INSTEAD OF trigger in HINT).
    A view's INSTEAD OF triggers come first (F5).
  - A view column is updatable when it is a column of the base relation (a bare
    reference); INSERT or UPDATE of another: 0A000 "cannot insert into column ... of
    view", DETAIL "View columns that are not columns of their base relation are not
    updatable."
  - The statement is the base table's: its column list and SET targets mapped to the
    base columns; a view over a view flattened to the table. Its WHERE, SET values and
    RETURNING are bound with the target's names the view's: the binder's target
    relation has computed columns (`Rel::exprs`: a view column resolves to its
    expression over the base row, correlated references from subqueries too). UPDATE
    and DELETE read only the view's rows: the views' WHERE ANDed (bound over the base
    row). The base table's defaults, constraints, triggers, row security, indexes are
    as for the table itself; errors name the table, as PostgreSQL's.
  - `WITH [CASCADED | LOCAL] CHECK OPTION` (and `WITH (check_option = ...)`, ALTER
    VIEW SET / RESET): a new row (INSERT, UPDATE) checked against the view's WHERE,
    CASCADED also every view below, LOCAL those below with their own option; inner
    views first; 44000 "new row violates check option for view", DETAIL "Failing row
    contains (...)" (the base row). Only on automatically updatable views (0A000
    otherwise, PostgreSQL's).
  - Privileges: the current user's on the view (INSERT, UPDATE of the view's columns,
    DELETE, SELECT of those read); on the relation each level reads, the level's
    owner's (a security_invoker view: the current user's, PostgreSQL's checkAsUser
    InvalidOid), the statement's INSERT / UPDATE / DELETE with its columns mapped and,
    when the statement reads, SELECT of every column the level's definition reads
    (selectedCols: the view's owner reads them all, whichever the statement uses).
    SELECT ... FOR UPDATE / SHARE through a view needs UPDATE of the relations it
    reads too (ACL_SELECT_FOR_UPDATE, markQueryForLocking).
  - INSERT ... ON CONFLICT through such a view: the arbiter columns and SET targets the
    base table's (an arbiter of an expression or a predicate 0A000), DO UPDATE's
    target the view's row; a conflicting row the view does not see refused (PostgreSQL
    19's WCO_VIEW_CONFLICT_CHECK, 55000 "conflicting row is not visible through view").
  - An inner view with INSTEAD OF triggers for the event ends the chain: the statement
    is that view's (its triggers fire with the row mapped), the checks of the levels
    above it made on the trigger's row.
  - MERGE into a view: one not automatically updatable fails as PostgreSQL's (55000,
    the action's hint), an automatically updatable one 0A000 (not in P1a).
  - Not in P1a: UPDATE ... FROM, DELETE ... USING, MERGE into such a view (0A000); a
    view column's own DEFAULT (ALTER VIEW ALTER COLUMN SET DEFAULT); a view as a
    composite type; RETURNING old / new.
  - pg_relation_is_updatable, pg_column_is_updatable, information_schema.views'
    is_updatable / is_insertable_into / is_trigger_*, information_schema.columns'
    is_updatable, information_schema.tables' is_insertable_into (and its other columns).
  - Found on the way: UPDATE's SET values are bound before their targets are looked up
    (PostgreSQL's transformUpdateStmt: `SET nope = nosuch` reports the value's unknown
    column before the target's; an element or field assignment its column first); an INSERT's
    unknown column and its count errors have their positions; PostgreSQL's
    trigonometric functions (float.c: sin ... atanh, the degree variants exact at 30,
    45, 60, 90 degrees) were missing (updatable_views.sql uses sin and cos).
  - Tests: pgdiff regress_updatable_views (PostgreSQL's updatable_views.sql without
    rules, inheritance, partitions, MERGE, EXPLAIN; 770 of 806, the rest the gaps
    above, the views' deparsed text and a qual's order by COST), p1a_views; the laws in
    sql_views_test.cpp (DML through two levels of views is the table's with the views'
    quals; a CHECK OPTION refuses exactly what a checking level does not see;
    pg_relation_is_updatable / pg_column_is_updatable say what the DML takes).

- **P1b–P1d, partitions** (design 2026-12-18; the user: "доделывай PARTITION полностью").
  The rows of a partitioned table and of all its partitions are one table, `p`'s; a
  partition is a relation of its own in the catalog whose rows are `p`'s within its
  bound. What PostgreSQL makes an object of a partition (an index, a constraint, a
  trigger) is `p`'s, applied to the partition's rows. The rest is PostgreSQL's
  behaviour and messages.

  The model:
  - **The partition tree** (`Table::part`, kept on `p`'s table and made again from
    the catalog at a load): the strategy (`l`, `r`, `h`), the key (columns and
    expressions, their operator classes and collations), the partitions: each a
    number (`pid`, stable while it lives), its relation's object, its bound (LIST values
    with NULL, RANGE lower / upper with MINVALUE / MAXVALUE, HASH modulus and
    remainder) or DEFAULT, and its own tree when it is partitioned in turn. A row's
    partition (`route`) is the leaf the bounds give: LIST by a hash map of the values,
    RANGE by a binary search of the sorted bounds, HASH by PostgreSQL's
    `compute_partition_hash_value` (each key's extended hash with
    HASH_PARTITION_SEED, `hash_combine64`), DEFAULT when none; no leaf 23514 "no
    partition of relation "p" found for row", DETAIL "Partition key of the failing row
    contains (k) = (v)." Every write of `p`'s rows routes the new row once.
  - **A partition** is a view of `p` (P1a: automatically updatable) whose columns are
    `p`'s, as they are now (ALTER TABLE `p` ADD / DROP / RENAME COLUMN changes the
    partitions with it; on a partition 42P16 as PostgreSQL), its rows those `route`
    puts in its subtree. A row written through it that leaves its subtree: 23514 "new
    row for relation "c" violates partition constraint" with the failing row (not
    CHECK OPTION's 44000). In the catalog it is a table: `pg_class.relkind` `r` (`p`
    for a partitioned one), `relispartition`, `relpartbound` (`pg_get_expr` gives
    `FOR VALUES ...`), `pg_inherits`; `p` has `relkind` `p` and a `pg_partitioned_table`
    row. `pg_get_partkeydef`, `pg_get_partition_constraintdef`, `pg_partition_tree`,
    `pg_partition_ancestors`, `pg_partition_root`; psql's `\d` and `\d+` of both as
    PostgreSQL's.
  - **A partition's objects** are `p`'s for the rows of the partition: its CHECK
    constraints and NOT NULLs checked for a row `route` puts in it; its row triggers
    fired for such a row (its statement triggers for statements on it); its foreign
    keys checked for its rows (the referenced side's actions find only them). An
    index of a partition is a member of a *family*: one index of `p` for all the
    partitions' indexes of one definition (keys, expressions, predicate, uniqueness,
    operator classes), a row in it when its partition is a member and the predicate
    holds; a unique family unique within a partition (a duplicate found counts when it
    is of the same partition). A family of all the partitions whose keys include the
    partition key is an ordinary index of `p` (a unique one a unique key of `p`, its
    arbiter for ON CONFLICT), the planner's like any; the others are derived indexes
    (as partial ones are now: kept and checked, not read by the planner). An index made
    on `p` is a family of all the partitions present and to come; PostgreSQL's
    partitioned index and its per-partition children are what the catalog shows
    (`relkind` `I`, the children named as PostgreSQL names them, `pg_inherits`), the
    same for constraints made on `p` (`conparentid`).
  - Unique constraints and primary keys of `p` include the partition key's columns
    (0A000 as PostgreSQL's); a partition's may be any.

  DDL:
  - `CREATE TABLE p (...) PARTITION BY RANGE | LIST | HASH (key [opclass] [COLLATE c], ...)`;
    `CREATE TABLE c PARTITION OF p [(column options, constraints)] FOR VALUES IN (...) |
    FROM (...) TO (...) | WITH (MODULUS m, REMAINDER r) | DEFAULT [PARTITION BY ...]`:
    the bound checked and coerced as PostgreSQL (42P16, 42P17 an empty range, an overlap
    "partition "c" would overlap partition "d"" at its position, a second DEFAULT, a
    HASH modulus not a factor of the next one), a new partition whose rows the DEFAULT
    has: 23514 "updated partition constraint for default partition "d" would be
    violated by some row".
  - `ALTER TABLE p ATTACH PARTITION t FOR VALUES ... | DEFAULT`: `t`'s columns `p`'s
    (by name and type; 42804 / 42P16 as PostgreSQL); its rows in the bound (23514
    "partition constraint of relation "t" is violated by some row"); its rows moved
    into `p` (no triggers fire, as no rows are written in PostgreSQL), its indexes,
    constraints, foreign keys, triggers made the partition's; `t` replaced by the
    partition of its name, OID and owner (views and functions naming it stay). A table
    referenced by a foreign key: 0A000. `DETACH PARTITION c [CONCURRENTLY | FINALIZE]`:
    the reverse, `c` a table with its rows and its objects (those it had from `p`
    copied, as PostgreSQL leaves them).
  - `DROP TABLE c` deletes its rows from `p` (its subtree's); `DROP TABLE p` drops its
    partitions; `TRUNCATE c` deletes its rows, `TRUNCATE p` all.
  - `CREATE TABLE t (LIKE p INCLUDING ...)` as for any table.

  Stages: **P1b** the tree, routing, partitions as relations (CREATE ... PARTITION
  BY / OF, the bounds, DML on `p` and on partitions, DROP, TRUNCATE, the catalogs and
  psql); **P1c** a partition's objects (families of indexes, constraints, foreign
  keys, triggers; `p`'s shown per partition); **P1d** ATTACH / DETACH and pg-boss's
  install and queues end to end. Tests: PostgreSQL's partition regress files where
  they do not test plans, the laws (a row is in exactly one leaf, the one whose bound
  it satisfies; DML through `p` and through the partitions is the table's; a family's
  entries are the members' rows that meet its predicate).

  **P1b as built** (2026-12-18):
  - The tree is not kept on `p`'s table: `Table::part_spec` (the PARTITION BY) is on
    the root, a partition's on its view (`View::part_spec`), its bound
    (`View::part_bound`) and parent (`View::part_parent`, the RID; the object's
    second reference). `partition_tree` (lib/partition.cpp) makes the `PartTree` from
    the catalog and keeps it in the storage's cache by the catalog's version: a node a
    partitioned relation (keys bound over the root's row, LIST's values in a hash map
    of their dense keys, RANGE's children sorted by lower bound, HASH's remainders a
    table of the least common modulus), the children by their OIDs. A partition's
    SQL is its CREATE TABLE ... PARTITION OF, canonical (the bound's values as quoted
    literals); its query `SELECT * FROM p WHERE "\x01partition_member"(c, keys...)`
    (the parent node's routing names it), made at a load and when the tree changes.
  - Routing (`partition_route`): a level's keys on the stack, LIST a hash lookup,
    RANGE a binary search, HASH PostgreSQL's seed, extended hashes and combine (the
    integers, floats, boolean, text, bytea, uuid, dates and times; another type has no
    hash operator class here, 42704). `check_row` routes every row of a
    partitioned table written (INSERT, UPDATE, COPY, MERGE, ON CONFLICT): no leaf is
    23514 with PostgreSQL's DETAIL (none without SELECT of the key's columns or the
    table, of a key with an expression, under row security:
    ExecBuildSlotPartitionKeyDescription). A row written through a partition: its
    levels' constraints first (`view_checks`' `\x08` entries), 23514 "violates
    partition constraint".
  - `tableoid` of a partitioned table's row is its leaf (`Fn::partition_info` 3, the
    row routed); `FROM ONLY`, `UPDATE ONLY`, `DELETE FROM ONLY` of a partitioned
    relation see no rows; `TRUNCATE ONLY` of one 42809 unless an earlier name's
    partitions include it (ExecuteTruncate's).
  - ALTER TABLE: a column of a key (any level's) neither dropped nor retyped (42P16);
    RENAME COLUMN rewrites the partitions' specs that read it; RENAME of `p` or of a
    partition remakes the queries; on a partition ADD / DROP / ALTER / RENAME COLUMN
    42P16, the rest 0A000 (P1c). ADD PRIMARY KEY / UNIQUE checked against every
    level's key (0A000). A storage parameter of `p`: 42809. DROP of a function a key
    calls, of a domain a key's column is of: refused, CASCADE drops the table.
  - The key's checks in ComputePartitionAttrs' order: no subquery (0A000), pseudo-
    types (42804), system and generated columns, immutability after planning (an SQL
    function inline_function would inline is as mutable as its body), a constant; an
    operator class of PostgreSQL's btree or hash ones; arrays LIST and RANGE keys.
    Bounds: column references and subqueries refused at their positions; an overlap
    named at the datum check_new_partition_bound names (its PartitionBoundInfo and
    partition_range_bsearch reproduced).
  - Catalogs: pg_class (relkind, relispartition, relpartbound, relhassubclass),
    pg_inherits, pg_partitioned_table, pg_attribute and pg_attrdef of a partition (its
    root's columns), information_schema.tables and pg_tables (partitions are tables),
    pg_get_partkeydef (a collation shown when not the key's own), pg_get_partition_
    constraintdef (get_qual_for_list / get_qual_for_range's form; an array key's
    values ORed), pg_partition_tree, pg_partition_ancestors, pg_partition_root;
    has_column_privilege of a partition's column.
  - Not in P1b: a partition's own columns' options and constraints, its indexes,
    triggers, foreign keys (P1c, 0A000 now); ATTACH / DETACH (P1d); the scan of `p`
    returns rows in the order they came, not by partition.
  - Tests: pgdiff regress_create_table (PostgreSQL's create_table.sql as it is: 281 of
    356, the rest P1c, P1d and gaps of other areas), regress_insert (insert.sql: 329
    of 404), p1b_partitions (213 of 217); the laws in sql_partitions_test.cpp (random
    rows, updates through the leaves and the root, deletes: each row in the leaf a
    reference router names, the leaves split the root's rows, a leaf's DML its own;
    after a reopen and renames; on the memory, OLTP and SWMR stores).
  - Costs (sql_bench, callgrind, 100000 rows of two int columns): an INSERT into a
    table 387.7 M (plain-insert), into a RANGE of four partitions 441.7 M (+540 a row:
    the route, the partition's check), a HASH of modulus 4 429.0 M (+413), LIST of
    an expression over RANGE 479.0 M (+913: two levels, the key's expression); the
    route's keys on the stack and an integer LIST's table by value took 22 M and
    26 M off. `count(*)` of the partitioned table 90.2 M, of one of four partitions
    127.3 M: a partition's scan is its table's with the routing as its filter (an
    index whose keys include the partition key's reads only its rows, P1c's
    families). The rest: insert 1224.0 M -> 1225.5 M, update 14267.2 M -> 14259.9 M,
    keyed-insert 737.4 M -> 738.7 M, distinct 184.81 M -> 184.81 M, sort 115.07 M ->
    115.01 M.

  **P1c, a partition's objects** (design 2026-12-18), in four parts, each a commit:
  - **P1c1, column options and CHECK constraints.** `CREATE TABLE c PARTITION OF p
    (col [WITH OPTIONS] [NOT NULL] [DEFAULT e] [CHECK (e)], [CONSTRAINT n] CHECK (e),
    ...)` (MergeAttributes': a column not `p`'s 42703, one named twice 42701, COLLATE
    ignored; a CHECK of an inherited one's name and expression merged with
    PostgreSQL's NOTICE, not kept as the partition's). They are written in the
    partition's SQL (a CHECK added NOT VALID with NOT VALID, which only that SQL
    reads), the parsed statement kept with the view (`View::part_stmt`); ALTER TABLE
    of a partition (ADD / DROP / RENAME / VALIDATE CONSTRAINT of a CHECK, ALTER
    COLUMN SET / DROP DEFAULT, SET / DROP NOT NULL) writes it again. The tree keeps
    each node's and leaf's own NOT NULLs, CHECKs bound over the root's row, and
    defaults. A row's checks are its leaf's, as ExecInsert / ExecFindPartition run
    them: the partition constraint of a partitioned partition written to, the route,
    row security, then the leaf's NOT NULLs (`p`'s and its partitions' down to the
    leaf) and CHECKs (`p`'s and theirs, by name), the errors naming the leaf, then
    the partition constraint of a leaf written to. An INSERT's (COPY's, MERGE's,
    `SET col = DEFAULT`'s) default of a column is the target's: a partition's own,
    else its parent's, up to `p`'s; ALTER TABLE `p` ALTER COLUMN SET / DROP
    DEFAULT sets every partition's (ATSimpleRecursion), a partition's DROP DEFAULT
    its own NULL. A partition's inherited NOT NULL or CHECK not dropped (42P16
    "column ... is marked NOT NULL in parent table", "cannot drop inherited
    constraint"); `p`'s SET NOT NULL and ADD CHECK validate each leaf's rows (the
    errors naming it); a partition's ADD CHECK its rows. DROP / RENAME COLUMN of
    `p` drops / rewrites the partitions' options and CHECKs that read it. Catalogs:
    pg_attribute (attnotnull, attislocal false, attinhcount 1), pg_attrdef (the
    partition's defaults), pg_constraint (inherited CHECKs and NOT NULLs conislocal
    false, coninhcount 1; own ones true and 0; a NOT NULL both own and inherited
    true and 1, PostgreSQL 18's names), psql's \d. PRIMARY KEY, UNIQUE,
    REFERENCES of a partition: P1c2 and P1c4 (0A000 until then).
    **As built** (2026-12-18): `View::part_stmt`, the partition's SQL parsed;
    `PartTree::rels` a partition's NOT NULLs, CHECKs (bound over the root's row)
    and defaults, its parents' first (a lookup a row only when a partition has
    a NOT NULL or CHECK of its own). The target partition marked in the
    statement's checks ("\x09", 'l' a leaf an INSERT writes; ExecUpdate checks
    the constraint first). Its SQL's options rewritten by `partition_sql_own`
    (the names scanned past), the partitions of a table rewritten together and
    their queries made once (a CHECK naming a column renamed would not bind in
    between). Found on the way: `ALTER TABLE t DROP CONSTRAINT a, DROP
    CONSTRAINT b` of CHECKs replayed the whole statement at the first (the second
    then 42704); `pg_get_constraintdef(oid, true)` kept the parentheses around a
    CHECK's whole expression (psql's \d of every table's CHECKs); `PARTITION BY
    RANGE ((b))` is the column's key (ComputePartitionAttrs); RETURNING tableoid
    of a write through a partition (42703); DROP SCHEMA ... CASCADE named a
    partitioned table's partitions. Tests: pgdiff p1c1_partitions (101 of 102: a
    partition's PRIMARY KEY), regress_create_table 302 of 356 (281 before); the
    law in sql_partitions_test.cpp (random rows into the root and the leaves of a
    tree of own NOT NULLs, CHECKs and defaults: accepted as a reference model of
    ExecInsert's order says, the error's SQLSTATE and the leaf it names; after
    ALTERs, a rename, a reopen). Costs (sql_bench, callgrind, 100000 rows):
    part-range-insert 441.7 M -> 447.7 M, part-nested-insert 479.0 M -> 485.0 M
    (the row's checks now in partition_check_row's own loops: the leaf model of
    P1e replaces them), insert 1225.5 M -> 1225.2 M, keyed-insert 738.7 M ->
    738.6 M.
  - **P1c2, indexes** (on P1e's leaves, whose indexes E1 already makes). A
    partitioned index shown as PostgreSQL's (relkind `I`, its children's
    relispartition and pg_inherits rows, an intermediate level's own), a child
    not dropped alone (2BP01), a leaf key's name in 23505; a partition's own
    PRIMARY KEY, UNIQUE and indexes; ON CONFLICT through a partition by its
    indexes.
  - **P1c3, triggers.** A partition's row triggers fire for the rows routed to it
    (after `p`'s, a cross-partition UPDATE PostgreSQL's DELETE then INSERT); its
    statement triggers for statements on it; `p`'s shown on each partition
    (tgparentid).
  - **P1c4, foreign keys.** A partition's own foreign keys checked for its rows;
    `p`'s shown per partition (conparentid); a foreign key referencing a
    partition by its unique index.

  **P1e, a partition's rows in containers of its own** (design 2026-12-18, the
  user's decision: before P1c2). P1b keeps every row in the root's table: a
  partition's scan is the root's filtered by the route (127 M against the
  table's 90 M for 100 000 rows), DROP and TRUNCATE of a partition remove its rows
  one by one, ATTACH and DETACH would copy rows. PostgreSQL's model instead:
  - **A partition is a table** (the catalog's kind "table", its SQL `CREATE TABLE
    c PARTITION OF p [(own options)] FOR VALUES ... [PARTITION BY ...]`):
    `Table::part_parent` (the parent's RID), `part_bound`, `part_stmt` beside
    P1b's `part_spec`. A leaf has the containers of a table (its heap or clustered
    tree, its large values, its unique keys' and indexes' containers); a
    partitioned table, the root or a partition with PARTITION BY, has none
    (`ctr` 0). The columns are the root's (one header: a partition's SQL has none;
    its `cols`, attnums too, the root's at the load and after each ALTER of the
    root), its own options and CHECKs its SQL's (P1c1's, now the leaf's
    `Table::checks`, `not_null`, `default_`). The catalog loads a parent before
    its partitions.
  - **RIDs are a leaf's**: each heap counts its own; a row of a partitioned table
    is (its leaf, its RID), PostgreSQL's (tableoid, ctid).
  - **Reads**: a partitioned table in FROM is `PK::append` of its leaves' scans
    (each a `PK::scan` of its table, in the tree's order: PostgreSQL's
    partition-bound order). Pruning (PostgreSQL's partprune): the conjuncts of
    the key's columns `= v`, `IN (...)`, `<`, `<=`, `>`, `>=` (v a constant, a
    parameter, an outer reference) name the leaves the route admits; evaluated
    when the append opens, so parameters and a nested loop's outer row prune too.
    Each leaf's access chosen as a table's (`choose_index` with the unit's
    equalities and ranges): an index scan per leaf. tableoid: the route of the row
    (it is in the leaf the route names). FROM ONLY a partitioned table: no rows.
  - **Writes**: INSERT, COPY, MERGE's INSERT, ON CONFLICT route a row to its leaf
    and write it there (the leaf's unique keys the arbiters); `append_rows` per
    leaf. UPDATE and DELETE of a partitioned target read its leaves (pruned, each
    by its index or scan), their rows tagged by leaf; the writes per leaf; a row
    whose new values route to another leaf is removed from its leaf and inserted
    into the other after all rows are read (ExecCrossPartitionUpdate: a DELETE and
    an INSERT). A target partition: its subtree, its partition constraint as now.
  - **DDL**: CREATE TABLE ... PARTITION OF makes the leaf's containers; the
    root's unique keys and indexes made in each leaf (its own containers,
    PostgreSQL's names: ChooseRelationName's `<leaf>_pkey`, `_key`, `_idx`), a
    unique key including the partition key's columns (P1b's check) so a leaf's
    uniqueness is the table's. DROP TABLE of a partition drops its subtree's
    containers; TRUNCATE of one recreates its leaves'. ALTER TABLE of the root:
    ADD / RENAME COLUMN and the like redefine every table of the tree (no row
    rewritten), DROP COLUMN and ALTER TYPE rebuild each leaf.
  - **Kept** from P1b and P1c1: the grammar, partition.cpp's tree, route and
    bound checks, the catalogs' rows and functions, every test (pgdiff's outputs
    and the laws do not change: they are this stage's specification). **Removed**:
    a partition as a view (`View::part_*`, its `partition_member` query, the
    `'\x08'` / `'\x09'` checks, `TargetView` of partitions, `PartRel`, ONLY as a
    constant false). A store made by P1b or P1c1 with partitions is not read
    (no contract yet).
  - Stages: **E1** the model whole (leaves as tables, append without pruning,
    every write, DDL; all tests green); **E2** the planner: pruning, a leaf's
    index, a partitioned table as a nested loop's inner; **E3** P1d's ATTACH and
    DETACH (a table becomes a leaf: its rows checked, none copied; a leaf a table)
    and the costs: a partition's scan as a table's, DROP / TRUNCATE of a
    partition of N rows in containers' time. Laws: the leaves' containers hold
    exactly the rows the route gives them; pruned and unpruned plans return one
    set of rows (random queries over random trees); DROP / TRUNCATE of a
    partition leaves the others' rows.
  - **E1 as built** (2026-12-18). `Table::part_parent`, `part_bound`,
    `part_stmt`; `partition_table_of(parent, stmt)` makes a partition's table of its
    parent's (columns, NOT NULLs and their names, defaults, CHECKs inherited:
    `Check::local` false, `inherited` 1) and its SQL's own options and CHECKs (one
    of an inherited name merged: local), its parent's constraint keys as its own
    (`<leaf>_pkey`, `<leaf>_<cols>_key`; `UniqueKey::index` marks a unique
    index's, not inherited). The catalog document's references end with the
    parent's RID; the loader retries a partition (an index) whose parent (table)
    is not loaded yet. A partitioned table has no containers; `Storage::redefine`
    of one remakes its partitions' tables (`refresh_partitions`,
    `keep_partition_state` keeps a leaf's containers, its keys' by columns), a
    leaf's new constraint key gets its container filled, a dropped one's is
    dropped; `Storage::rebuild` of one (DROP COLUMN, ALTER TYPE, ADD COLUMN with a
    default) rebuilds each leaf with its rows (by their tags). RIDs:
    `part_rid(tag, rid)` = tag << 40 | rid, the tag a leaf's index in
    `PartTree::leaves` + 1 (partition-bound order, depth first), `spans` a
    partitioned relation's leaves. `Storage::scan` / `stream` / `fetch` of a
    partitioned table read its leaves (tagged RIDs), `update` / `remove` go to the
    tag's leaf, `truncate` truncates the leaves, `insert` / `append_rows` of one
    are the engine's to route: `row_insert`, `row_update` (another leaf's: remove
    and insert), `rows_append` (a batch per leaf), the route check_row computed
    given to the write (`Ctx::route_out`, INSERT's and COPY's tags per row).
    Unique keys of a partitioned table are looked up in the leaf the key routes to
    (`key_rows`; a key's columns include the partition key's). CREATE INDEX on a
    partitioned table makes each leaf's (`<leaf>_<cols>_idx`, its uniqueness
    checked), DROP INDEX drops them (`same_index_def`); a new leaf gets its
    ancestors' (`partition_leaf_indexes`). A partition's ALTER TABLE, DROP TABLE,
    TRUNCATE, COPY, tableoid and the catalogs (pg_class, pg_attribute,
    pg_attrdef, pg_constraint, pg_inherits, pg_partitioned_table, pg_tables,
    information_schema) are a table's. Removed: `View::part_*`,
    `partition_member`, `partition_query`, `PartRel::defaults`,
    `inherited_part_checks`, `remove_partition_rows`, the `'\x08'` check.
    Not in E1 (P1c2): a partitioned index's relkind `I` and its children's
    relispartition, intermediate levels' indexes, a leaf key's name in 23505 (the
    root's now). Tests: all of P1b's and P1c1's as before; units equal now:
    rowsecurity 10, regress_insert 2, p1b_partitions 1 (COPY TO of a partitioned
    table in partition order); the law in sql_partitions_test.cpp (random INSERTs
    into the root and leaves, ON CONFLICT, UPDATEs moving rows between leaves,
    DELETEs: each leaf's rows exactly the model's its bound takes, the key unique
    and looked up; TRUNCATE and DROP TABLE of a leaf; ALTERs that rewrite rows;
    reopens; memory and OLTP stores). Costs (sql_bench, callgrind, 100000
    rows; before: P1c1's build): count(*) of a partition (part-leaf-scan) 127.3 M
    -> 2.5 M (its own heap: its rows only), of the partitioned table 90.2 M ->
    85.3 M; part-range-insert 447.7 M -> 465.6 M, part-nested-insert 485.0 M ->
    514.3 M, part-hash-insert 429.0 M (P1b) -> 484.6 M (the rows in four trees,
    a batch per leaf; 571.6 M while the write routed a row again: check_row's
    route is given to it, `Ctx::route_out`); insert 1224.8 M -> 1231.2 M (of it
    about 4 M in the system allocator at the same number of calls),
    keyed-insert 738.6 M -> 741.1 M, update 14259.9 M -> 14255.7 M, distinct
    184.81 M -> 184.40 M, sort 115.01 M -> 114.99 M. Next (the user's,
    2026-12-18): `count(*)` of a table without a qualification by its
    containers' sizes (the snapshot's: exact), then E2.
  - **count(*) by the containers' sizes** (the user's, 2026-12-18; design
    2026-12-18). PostgreSQL reads every row for `count(*)` (a row's visibility
    is its own); a statement here reads a snapshot, whose containers hold exactly
    the rows it sees: a table's row count is its heap's (or clustered tree's)
    size, a partitioned table's the sum of its leaves'. The binder marks an
    aggregate without groups whose aggregates are all `count(*)` without FILTER
    and whose input is a table's whole scan (`Plan::count_rows`): no WHERE, no
    row security (a filter above the scan), no work table of a writing CTE, not
    by an index; the executor gives `Storage::row_count` for each. EXPLAIN is
    the plan's as before. Law: on random tables (heap, clustered, partitioned,
    temporary) through INSERTs, DELETEs, UPDATEs, TRUNCATE, savepoints and
    rollbacks, `count(*)` equals the scan's count (`count(c)` of a NOT NULL
    column, which reads the rows). Later: `count(*)` of an index's range by the
    tree's ranks (E2).
    As built (2026-12-18): `Storage::row_count` (`Heap::size()`, the clustered
    tree's `size()`, a partitioned table's leaves in its span); the binder's
    mark in its aggregate (`aggregate` in bind_select); the JIT's trigger does
    not count such a plan's rows (`scanned`: its compilation cost 8.9 M a
    statement). The law in sql_count_rows_test.cpp (memory, OLTP, SWMR stores).
    msqld_test's domain cache test read its rows by `count(*)` (no row read
    now): `count(v)`. sql_bench's `scan` probe is now this path; `scan-rows`
    (`count(g)`) and `part-root-rows` (`count(id)` of the partitioned table)
    read the rows. Costs (callgrind, 100000 rows): scan 101.36 M -> 0.05 M,
    part-root-scan 85.3 M -> 0.1 M, part-leaf-scan 2.5 M -> 0.05 M; scan-rows
    112.2 M, part-root-rows 96.1 M; distinct 184.40 M -> 184.42 M, sort
    114.99 M -> 115.01 M.
  - **E2, the planner** (design 2026-12-18). A scan of a partitioned table whose
    conjuncts bound its keys' columns or which a leaf's index serves is
    `Plan::part`, a `PartRead`: the scanned relation's leaves (its span, in
    partition-bound order), each with its access (`choose_index` on the leaf with
    the unit's equalities and ranges, as a table's: an index scan or the leaf's
    scan), and those conjuncts of the keys' plain columns (an expression's key is
    not pruned). It is chosen where a table's index is: a table of the FROM
    alone (constants, parameters, outer references), the inner of an index
    nested loop and of a LEFT join by an index (the outer row's values), and
    UPDATE's and DELETE's read of their target (`run_update_delete`).
    - **Pruning** (PostgreSQL's partprune, at the scan's start: its
      parameters, outer references and the nested loop's row are known; the
      plan's for each execution). Each key column's conjuncts give a state:
      the values its equalities and IN lists allow (their intersection), the
      bounds of its `<`, `<=`, `>`, `>=`; a NULL among a column's values or a
      bound: no row (`=`, `<` ... of NULL hold for none); a value of another
      integer type taken at the key's type (one beyond it: no row for `=`).
      Down from the scanned relation each level admits children: LIST by its
      values (each one's child as the route's, `partition_child`) or by its
      bounds (a child with a value in them, the DEFAULT); RANGE by every key
      column's values (each combination's child, at most 64) or the first
      column's bounds (a child whose first column's range meets them, the
      DEFAULT); HASH by every column's values only; a level of an expression
      key, or without its columns' conjuncts, admits all. The rows of the leaves
      admitted are a superset of the rows the conjuncts hold for: the conjuncts
      stay the filter's (as a table's index read). `enable_partition_pruning`
      off: every leaf.
    - **Estimates**: a partitioned table's rows are its leaves' (`table_rows`:
      the join order and the nested loop's choice; was the root's 0). A
      `PartRead`'s rows: the leaves' (an index's estimate or the leaf's rows),
      divided by the root level's children when all its key's columns are
      equal to values. The inner of a nested loop: when every leaf's index or
      the pruning reads by the outer row's values, the outer side is a few
      beside the table and its rows by one outer row few.
    - **Rows**: the leaves' in order; a leaf's index read fetches its rows
      (`index_row_ids`, `Storage::fetch`). UPDATE and DELETE: the hits' tagged
      RIDs, then `Storage::read` of the partitioned table, which reads a run of
      one leaf's RIDs by one read (was one a row).
    - EXPLAIN: `Append px (k partitions; pruned by (a); px1 by index (a))`.
    - Law (sql_partitions_test.cpp): random trees (RANGE of one and two
      columns, LIST with NULL, HASH, two levels, DEFAULTs, indexes on the
      partitioned table) and their rows also in a plain table; random
      predicates on the keys' columns (=, IN, <, <=, >, >=, BETWEEN, = NULL,
      prepared statements' parameters, another integer type), as WHERE,
      as a nested loop's join with a small table, a correlated subquery,
      UPDATE and DELETE: the rows of the partitioned table are the plain
      table's, with `enable_partition_pruning` on and off; memory, OLTP, SWMR.
    - Costs: sql_bench part-prune (`count(id)` of px WHERE g = 2: one of two
      leaves), part-point (by the leaves' index on id with g = 2), part-join
      (a nested loop into px by id); part-range-insert, insert, update,
      distinct, sort before and after.
    - **As built** (2026-12-18). `PartRead`, `choose_part_read`,
      `part_read_leaves` (partition.cpp: `Pruner`), `table_rows`; the binder's
      three sites and `run_update_delete`; `run_part_scan` (exec.cpp, through
      `run_index_scan`); EXPLAIN's `Append`. A nested loop into a partitioned
      table when every leaf's index reads by the outer row's values is chosen as
      a table's by its index (`PartRead::ix_joined`); by the pruning alone,
      when the rows so read are few. `Storage::scan_parted` reads a run of one
      leaf's RIDs by one read. The law in sql_partitions_test.cpp (five trees,
      memory, OLTP, SWMR stores). Costs (callgrind, 100000 rows; before: the
      count(*) commit's build with these probes): part-prune 104.48 M -> 3.45 M,
      part-point 104.09 M -> 0.10 M, part-join 117.62 M -> 26.87 M (a nested
      loop by the leaves' indexes); part-root-rows 96.10 M -> 96.05 M,
      part-range-insert 466.93 M -> 466.93 M, insert 1227.2 M -> 1229.6 M (all
      of it in the system allocator: malloc's heap, the engine's code alike),
      keyed-insert 740.78 M -> 740.84 M, update 14273.4 M -> 14264.1 M, distinct
      184.41 M -> 184.39 M, sort 115.02 M -> 115.12 M. Not in E2: a GIN index
      of a leaf (a partitioned table's GIN conjunct is a filter), pruning under
      row security (a filter above the scan), `count(*)` of an index's range by
      ranks.
  - **E3: ATTACH and DETACH PARTITION** (P1d; designed 2026-12-18). In the leaf
    model a table and a leaf are the same containers: ATTACH makes a table a
    partition and DETACH a partition a table without copying a row, only the
    catalog object's SQL and its parent reference change.
    - Grammar: `ALTER TABLE [IF EXISTS] [ONLY] p ATTACH PARTITION t FOR VALUES
      ... | DEFAULT`, `ALTER TABLE [IF EXISTS] [ONLY] p DETACH PARTITION c
      [CONCURRENTLY | FINALIZE]`, alone in their ALTER (gram.y's partition_cmd);
      ATTACH, DETACH, FINALIZE unreserved.
    - ATTACH checks (ATExecAttachPartition's order): `p` not partitioned 42809
      "ALTER action ATTACH PARTITION cannot be performed on relation" with the
      kind's DETAIL; ownership of both; `t` missing 42P01, not a table 42809;
      in use by the session 55006; already a partition 42809; `p` in `t`'s
      subtree 42P07 "circular inheritance not allowed"; a temporary and a
      permanent relation 42P16; an identity column 42P16; a column not in `p`
      42804; the bound (`partition_bound_checked`, CREATE's: overlap, empty
      range, HASH moduli, a second DEFAULT); then MergeAttributesIntoExisting's
      (a missing column, another type, collation, NOT NULL, generated: 42804)
      and MergeConstraintsIntoExisting's (a missing CHECK of `p`, another
      definition: 42804).
    - Not here: a table of another column order than `p`'s (0A000 until E4: a leaf's
      columns are its root's, in their order, its rows' layout and a positional
      INSERT's; PostgreSQL maps them); a table's own PRIMARY KEY / UNIQUE other
      than `p`'s keys and its foreign keys (0A000, P1c2 and P1c4).
    - ATTACH then: `p`'s keys the table has not are checked on its rows (23505
      "could not create unique index" with the duplicate, DefineIndex's); its
      SQL becomes a partition's (`CREATE TABLE t PARTITION OF p (own options)
      FOR VALUES ... [PARTITION BY ...]`: its NOT NULLs `p` has not, its
      defaults, DEFAULT NULL where `p` has one and it not, its CHECKs `p` has
      not; those of `p`'s names merged: not local, coninhcount 1);
      `Storage::reparent` keeps its object, OID, containers, keys, indexes,
      triggers, policies and rewrites its rows only when their layout changes
      (a table clustered by an integer key becoming a heap leaf); its leaves get
      `p`'s indexes not yet there (`same_index_def`: one of the same definition
      is taken, AttachPartitionEnsureIndexes); its leaves' rows are read
      against the partition constraint (23514 "partition constraint of
      relation "t" is violated by some row"), then the DEFAULT's rows against
      the DEFAULT's new constraint (23514 "updated partition constraint for
      default partition").
    - DETACH: `p` not partitioned 42809 (as ATTACH), `c` missing 42P01, not
      `p`'s partition 42P01 "relation "c" is not a partition of relation
      "p""; FINALIZE 55000 "cannot complete detaching partition" (no detach
      is pending: CONCURRENTLY completes at once); CONCURRENTLY in a
      transaction block 25001, with a DEFAULT 55000. Its SQL becomes a table's
      (`table_definition_sql`: its columns, types, defaults, named NOT NULLs,
      keys, CHECKs, PARTITION BY, reloptions, all of them local); its containers
      and indexes stay (PostgreSQL's detached indexes); a table that becomes
      clustered (one integer primary key) has its rows rewritten.
    - `CONSTRAINT name NOT NULL` of a column (CREATE TABLE and a partition's
      options) names its constraint (was `<table>_<column>_not_null`).
    - Law (sql_partitions_test.cpp): two RANGE trees of four slots (a key of
      two columns, a key of one: a table clustered by it), each slot's table
      attached or not; random INSERTs through the root and into a slot's
      table, ATTACH (refused exactly while a row is out of the bound, 42809
      when attached), DETACH (42P01 when not), DELETEs of the rows out of the
      bound, UPDATEs; each table's rows the model's, the root's rows its
      attached tables', found by the key and by the root's index; reopens;
      memory, OLTP, SWMR stores. pgdiff p1d_partitions.
    - Costs: sql_bench part-attach (px's DEFAULT, 97 % of 100000 rows,
      attached: its rows checked) and part-detach.
    - **As built** (2026-12-18): as designed. `attach_partition`,
      `detach_partition`, `partition_command_target`, `table_definition_sql`,
      `partition_bound_checked` (out of `create_partition`) in database.cpp;
      `Storage::reparent`, `set_parent_ref` (`redefine` and `rebuild` change a
      parent reference) in storage.cpp. pgdiff p1d_partitions 134 of 140 (a
      leaf key's name in 23505 and its index's conislocal: P1c2; a NOT NULL
      merged into `p`'s takes `p`'s name, PostgreSQL keeps the table's; a table
      of another column order); regress_create_table 304 of 356 (302),
      regress_insert 332 of 404 (331). Costs (callgrind, 100000 rows):
      part-attach 99.56 M (97000 rows checked against the DEFAULT's
      constraint: about 1000 a row; an INSERT into a partitioned table costs
      about 4700 a row, part-range-insert), part-detach 0.93 M (the catalog's object and the
      plan cache, no row read); the hot paths are untouched (DDL only).
  - **E4: a partition of its own column order** (designed 2026-12-18).
    PostgreSQL attaches a table whose columns are in another order than its
    parent's (insert.sql's mlparted, donothingbrtrig_test, returningwrtest;
    tuple conversion maps, execPartition.c). Here a partition's rows are in
    its own order (its containers, its `SELECT *`, a positional INSERT into
    it, its CHECKs and NOT NULLs, its indexes' columns), the tree's rows meet
    it by a map at the boundary of the tree:
    - A column's identity in a tree is its root's attnum (a partition's
      columns are its parent's, copied with their attnums). `Table::col_order`:
      a partition's columns' attnums in its order, empty when it is its
      parent's; kept in the catalog object (`ObjDoc::colorder`), applied after
      `partition_table_of` (`apply_col_order`: the listed columns first, those
      not listed, a column added later, after in the parent's order; its
      unique keys' positions moved). Remade partitions (an ALTER of the root,
      ATTACH and DETACH of a partitioned table: its numbering changes) take
      their old order by name, a renamed column's by attnum.
    - `PartTree::orders`: a partition's columns as the root's positions;
      `col_map(tree, from, to)` the positions of one relation's row in
      another's (empty: the same order, the rows passed as they are: no cost
      for the trees of one order).
    - At the boundary: a partitioned relation's reads (`scan_parted`,
      `run_part_scan`, UPDATE's and DELETE's reads of the leaves) give the
      leaf's rows in the relation's order (their `used` columns the leaf's);
      the writes (`row_insert`, `row_update`, `rows_append`,
      `Storage::update` / `remove` of a partitioned table, `rebuild`'s
      leaves) the relation's rows in the leaf's order; the route and the
      partition constraint (`partition_route`, `partition_row_in`) read the
      root's order, a leaf's NOT NULLs and CHECKs and the 23502 / 23514
      DETAIL its own (PostgreSQL's ExecConstraints over the leaf's slot);
      a key of a partitioned table looked up in the leaf by its columns'
      positions there; a leaf of another order than the scanned relation's is
      read by its scan, not its index (the conjuncts' columns are the
      relation's; the pruning's are the root's).
    - ATTACH of a table of another order: its order kept (`col_order`), its
      rows not rewritten (E3's 0A000 removed). pg_attribute's attnum of a partition is the root's
      (psql's `\d` of such a partition lists the root's order).
    - Law: trees whose partitions' columns are in random orders (attached
      tables, levels), random writes through the root, the levels and the
      leaves, reads, keys, ON CONFLICT, UPDATEs moving rows, ALTERs of the
      root (ADD / DROP / RENAME COLUMN), reopens: each relation's rows (`SELECT
      *` in its order) the model's.
    - **As built** (2026-12-18): as designed. `Table::col_order`,
      `ObjDoc::colorder`, `apply_col_order` / `keep_col_order` (the loader,
      `keep_partition_state`), `PartTree::orders` and `root_cols`, `ColMap`,
      `col_map`, `rel_row`; `PartRoute::reordered` (a write's route says
      whether its leaf's order is another: `leaf_row` converts only then);
      `scan_parted`'s `read_leaf`, `run_part_scan`, UPDATE's and DELETE's
      leaf reads, `Storage::update` / `remove` of a partitioned table,
      `rebuild`'s leaves (by attnum against the new root), `rows_append` per
      leaf batch, `key_rows_parted` (the key's columns by name in the leaf),
      `partition_check_row` (the route and the partition constraint over the
      root's row, the leaf's NOT NULLs and CHECKs over its own, the DETAIL in
      the written relation's order as ExecConstraints'), tableoid,
      `row_relation`, ATTACH's and CREATE's row checks; `choose_part_read`
      maps the conjuncts' columns to the root's for the pruning and to a
      leaf's for its index (an index of a leaf of another order is used);
      the leaves' indexes made by column name (`index_cols_as`). Found on the
      way: a partition ALTER's and the catalog's NOT NULL inheritance compared
      the parent's columns by position. pgdiff regress_insert 352 of 404 (332:
      its mlparted, donothingbrtrig_test, returningwrtest attach tables of
      other orders; what differed then was the leaves' BEFORE triggers, P1c3),
      p1d_partitions 135 of 140. Costs (sql_bench, callgrind, 100000 rows;
      before: E3's build with these probes): part-range-insert 467.35 M ->
      468.96 M (+0.34 %: `partition_check_row` asks the tree whether it has
      orders, `PartRoute::reordered`; a tree of one order converts nothing,
      `partition_check_row_of<false>`), part-root-rows 96.05 M -> 96.05 M,
      part-prune 3.45 M -> 3.45 M, part-point 0.097 M -> 0.098 M, part-join
      26.87 M -> 26.92 M; the trees of other orders (new probes): part-order-
      insert 532.36 M (part-range-insert's tree with its leaves' columns in
      the other order: +13.5 %, a row converted to the root's for the route,
      to the leaf's for the write; 592.4 M before the maps from and to the
      root were made once in the tree), part-order-rows 105.31 M (part-root-
      rows' 96.05 M: +9.6 %, a row converted a read).

  **P1c2, the indexes and keys of a tree** (design 2026-12-18). E1 made a
  partitioned table's index only an object with no container and its leaves'
  indexes of the same definition, found again by it (`same_index_def`); the
  intermediate levels have none; a leaf's keys are its parents' made again at
  the load (`partition_table_of`: `<leaf>_pkey`, `<leaf>_<cols>_key`), a
  partition's own refused (0A000). PostgreSQL's model instead (DefineIndex,
  AttachPartitionEnsureIndexes, ATExecAttachPartitionIdx,
  validatePartitionedIndex):
  - **P1c2a, partitioned indexes.**
    - `Index::parent`, the RID of the index it is a partition of (0: none),
      and `Index::valid` (indisvalid: false for an index ON ONLY a table
      whose partitions' indexes are not all attached); kept in the index's
      catalog object (`ObjDoc::ixparent`, `ixinvalid`; `Storage::set_index_tree`).
    - A partitioned table's index (no container) is relkind `I`, pg_indexes'
      `ON ONLY`, relhassubclass when an index is attached to it; an attached
      one relispartition, its pg_inherits row (inhrelid, inhparent the
      parent index's), psql's `Partition of:`.
    - `CREATE INDEX` on a partitioned table: its index, then each partition's
      (bound order): an index of the partition of the definition (columns by
      name) and no parent is attached, else one made (ChooseRelationName's
      name; a partitioned partition's its own partitioned index, recursively);
      an invalid one attached makes the new one invalid. `CREATE INDEX ON ONLY`:
      no partition's; invalid when the table has partitions.
    - `ALTER INDEX p ATTACH PARTITION c`: PostgreSQL's checks in its order
      (42704 a missing index, 42809 not an index, 55000 another index of the
      partition attached to p, 55000 c attached to another, 55000 not an index
      of a partition of p's table, 42P17 the definitions do not match, 42P17
      p a constraint's and c not, 42P16 a primary key's column not NOT NULL);
      attached already: no change; then p valid when every partition of its
      table has an attached valid index, its parent tried then (up the tree).
    - `DROP INDEX c` of an attached index: 2BP01 "cannot drop index c because
      index p requires it" (HINT "You can drop index p instead."); `DROP INDEX
      p`: its tree (by the parent references).
    - A new partition (`CREATE TABLE ... PARTITION OF`, `ATTACH PARTITION`):
      the parent's indexes ensured as `CREATE INDEX`'s (an index of the
      definition and no parent attached, else made).
    - `DETACH PARTITION`: the partition's indexes attached to the parent's
      lose their parent (its own partitions' stay attached to its).
    - An index made before P1c2 has no parent (a leaf's of an older store:
      a standalone index of the leaf).
    - **As built** (2026-12-19): as designed (`Index::parent`, `valid`;
      `ObjDoc::ixparent`, `ixinvalid`; `Storage::set_index_tree`;
      `partition_index_ensured`, `index_partitions`,
      `partition_indexes_ensured`, `validate_part_index`, `attach_index`,
      `index_subtree`), CompareIndexInfo's comparison (not the keys' DESC /
      NULLS options); an intermediate level's indexes' columns kept by name
      through a rebuild. CONCURRENTLY of CREATE INDEX and DROP INDEX parsed:
      the plain build and drop, PostgreSQL's refusals (25001 in a
      transaction block, 0A000 a partitioned table's, 42809 a partitioned
      index's drop unless temporary, several objects, CASCADE). ALTER TABLE
      of an index ... ATTACH / DETACH PARTITION: 42P16 / 42809. Found on the
      way: `CREATE TABLE ... (LIKE t) PARTITION BY` lost its PARTITION BY; an
      attached or detached table's index expressions were renamed by attnum
      (another relation's then: `abs(b)` became `abs(a)`); an index key
      `a COLLATE "C"` was named `*_expr_idx` (PostgreSQL: the column's).
      pgdiff regress_indexing (PostgreSQL 19's indexing.sql) 552 of 653 (471
      before), p1d_partitions 138 of 140 (23505 names the leaf's key). Law in
      sql_partitions_test.cpp (`[p1c2a]`): a model of the index tree (CREATE
      INDEX [ON ONLY] on any level, ALTER INDEX ATTACH PARTITION, DROP INDEX,
      new partitions, DETACH / ATTACH of partitions, reopens; memory, OLTP,
      SWMR) against pg_class, pg_index, pg_inherits. Costs (sql_bench,
      callgrind, 100000 rows; before: E4's build): part-attach 101.11 M ->
      101.24 M (the parent's indexes matched in the partition), part-range-
      insert 468.96 M -> 468.96 M (23505's leaf name only on the error).
  - **P1c2b, a partition's keys** (revised 2026-12-19, before the build: a
    partition's keys are its own objects, as PostgreSQL's constraints and
    their indexes; the implicit copy of the parent's keys of P1e goes).
    - A partition's keys are those its SQL names: `CREATE TABLE c PARTITION
      OF p (..., CONSTRAINT k PRIMARY KEY (a), CONSTRAINT k2 UNIQUE (b))
      FOR VALUES ...`, every key named. A key the parent's is attached to is
      one of them, its link kept beside: `UniqueKey::parent` (the parent's
      key's name; empty: none), `UniqueKey::made_inh` (made for its parent's:
      connoinherit false, PostgreSQL's index_constraint_create),
      `UniqueKey::invalid` (a partitioned table's key not attached in each
      partition: `ALTER TABLE ONLY ... ADD`). Kept in the catalog object
      (`ObjDoc::keytree`: name, parent, flags of each key that has any);
      `ObjDoc::pkeys` marks a partition written so (one before P1c2b:
      its parent's keys copied at the load, as P1e did).
    - DefineIndex's recursion for a key: a key `K` of `t` in its partition
      `c`: c's key of its columns (by name; primary or not, CompareIndexInfo
      does not compare it) with no parent is attached (`parent` = K's name);
      else a key made (ChooseRelationName: `c_pkey`, `c_<cols>_key`, unique
      among the schema's relations; its rows checked first: 23505 "could not
      create unique index"); a primary key made in a table with one: 42P16
      "multiple primary keys for table ... are not allowed"; in a
      partitioned `c` its columns must hold c's partition key's (42P16 "...
      constraint on partitioned table must include all partitioning
      columns", DETAIL the table's); then c's partitions, recursively. Run
      for each key of `p` by `CREATE TABLE ... PARTITION OF` (after its own
      keys), `ATTACH PARTITION`, `ALTER TABLE p ADD PRIMARY KEY | UNIQUE`
      (`ONLY`: none; `invalid` when p has partitions; a primary key's
      columns NOT NULL in each partition: 42P16 "column ... of table ... is
      not marked NOT NULL").
    - `ALTER INDEX p_key ATTACH PARTITION c_key` of keys' indexes: P1c2a's
      checks; a key's under an index of no constraint and an index's under a
      key's: 42P17 "cannot attach index ..." DETAIL "The index ... belongs to
      a constraint in table ... but no constraint exists for index ..." (the
      first; the second 0A000 here: PostgreSQL attaches it).
    - Dropped: a key with a parent: 42P16 "cannot drop inherited constraint
      ... of relation ..." (`DROP INDEX` of its index 2BP01 "... because index
      ... requires it"); a parent's key: its attached keys down the tree. A
      partition's `DROP COLUMN` drops its keys reading the column; `RENAME
      COLUMN` renames them; `RENAME CONSTRAINT` of a parent's key moves its
      partitions' links.
    - `DETACH PARTITION`: its keys' links cleared (conislocal).
    - Writes through a partitioned table check each row's leaf's keys (its
      own, its parents' attached, its unique indexes): the root's keys
      checked by the root's alone let a leaf's own key's duplicate in (found
      writing this: `CREATE UNIQUE INDEX ON leaf (b)`, rows through the root
      of a b twice). 23505 names the leaf's key.
    - pg_constraint: conislocal (no parent), coninhcount, conparentid,
      connoinherit (not `made_inh`: PostgreSQL's true for every key made
      alone, a plain table's too); pg_index.indisvalid; a key's index's
      pg_inherits row and relispartition.
    - **As built** (2026-12-19): as designed (`UniqueKey::parent`, `made_inh`,
      `invalid`; `ObjDoc::keytree`, `pkeys`; `Storage::set_key_tree`;
      `partition_key_ensured`, `key_partitions`, `partition_keys_ensured`,
      `validate_part_key`, `drop_attached_keys`, `relink_keys`, `attach_key`,
      `add_partitioned_key`; a store's partition of before: `legacy_keys_of`
      at the load). Writes through a partitioned table: `LeafKeys` (each
      row's leaf's keys and unique indexes: the statement's rows by sets, the
      stored ones by the leaf's index); the partitioned table's own keys are
      not checked (a valid one's are its leaves'; an invalid one checks
      nothing, as PostgreSQL's, which has no index of it). `ON CONFLICT DO
      NOTHING` without a target: the leaf's keys' conflicts skipped (an
      invalid key's none); with a target an invalid key is no arbiter
      (infer_arbiter_indexes: 42P10). A table's two keys of one column list
      are two (`ALTER TABLE ADD` makes the second; `CREATE TABLE`'s
      `transformIndexConstraints` drops it): a partition's SQL keeps both
      (`Stmt::dup_keys`), a detached one's writes the second as an `ALTER
      TABLE ... ADD` after its `CREATE TABLE`. An `ATTACH`ed table's NOT
      NULLs merged into the parent's keep their names and are not local
      (`Column::nn_merged`, kept in `keytree`; MergeConstraintsIntoExisting).
      `ALTER TABLE ONLY` parsed for ADD / DROP / ALTER of a table (`Stmt::only`).
      Found on the way: the leaf's own keys and unique indexes were not
      checked by a write through its root; `Storage::reparent` matched a
      detached table's keys to its containers by columns (two keys of one
      column list shared one container: by name now). pgdiff
      regress_indexing 579 of 653 (552), p1d_partitions and p1c1_partitions
      all their units. Laws in sql_partitions_test.cpp (`[p1c2b]`): a model of
      the key tree and the leaves' rows (ALTER TABLE [ONLY] ADD a key on any
      level, own keys of new partitions, ALTER INDEX ATTACH PARTITION of
      keys, DROP INDEX and DROP CONSTRAINT, DETACH / ATTACH, INSERTs through
      any level with and without ON CONFLICT DO NOTHING, UPDATEs through the
      root, reopens; memory, OLTP, SWMR) against pg_constraint (conparentid,
      connoinherit), pg_index.indisvalid and each leaf's rows; and a case of
      a leaf's unique index, an invalid key under ON CONFLICT, two keys of
      one column list through DETACH and a reopen. Not built: the legacy
      load is not under a test (no store of before P1c2b in the tests).
      Costs (sql_bench, callgrind, 100000 rows; before: P1c2a's build with
      the new probe): part-key-insert (pr's tree, PRIMARY KEY (id)) 1158.59 M
      -> 1049.37 M (the root's key checked over the leaves before, each leaf's
      by its own index now), part-range-insert 468.96 M -> 468.89 M (no key:
      no `LeafKeys`), part-attach 101.24 M -> 101.17 M.
  - **P1c3, a partition's triggers** (design 2026-12-19; PostgreSQL 19's
    CreateTriggerFiringOn, CloneRowTriggersToPartition,
    DropClonedTriggersFromPartition, renametrig, EnableDisableTrigger,
    ExecBRInsertTriggers, ExecCrossPartitionUpdate):
    - A row trigger of a partitioned table is cloned into each of its
      partitions (a partitioned one's too, recursively): a trigger of the
      same name, function, timing, events, UPDATE OF columns (by name), WHEN
      and arguments, `Trigger::parent` its parent's name (tgparentid; empty:
      none), kept in the trigger's catalog object. Statement triggers are not
      cloned. A partition with a trigger of the name: 42710 "trigger ... for
      relation ... already exists" (OR REPLACE: replaced, a clone then).
    - Made by `CREATE TRIGGER ... FOR EACH ROW` on a partitioned table, by
      `CREATE TABLE ... PARTITION OF` and `ATTACH PARTITION` (the parent's
      row triggers in the new partition); `DETACH PARTITION` drops the
      partition's clones (and theirs below). `CREATE OR REPLACE TRIGGER` of a
      clone: 42710 "trigger ... for relation ... is an internal or a child
      trigger"; of a parent's: its clones replaced.
    - `DROP TRIGGER` of a clone: 2BP01 "cannot drop trigger t on table c
      because trigger t on table p requires it" (HINT "You can drop trigger t
      on table p instead."); of a parent's: its clones too. `ALTER TRIGGER
      ... RENAME` of a clone: 0A000 "cannot rename trigger ... on table ..."
      (HINT "Rename the trigger on the partitioned table ... instead."); of a
      parent's: its clones renamed (42710 when a partition has the new name).
      `ALTER TABLE p ENABLE | DISABLE TRIGGER`: a row trigger's clones too
      (not with ONLY).
    - Firing. A write through a partitioned table fires each row's leaf's row
      triggers (its own and its clones, in name order: PostgreSQL's), their
      TG_TABLE_NAME, TG_RELID the leaf's; statement triggers the written
      relation's. A BEFORE ROW clone that moves the row out of its leaf:
      0A000 "moving row to another partition during a BEFORE FOR EACH ROW
      trigger is not supported" (DETAIL "Before executing trigger ..., the
      row was to be in partition schema.leaf."); a leaf's own trigger that
      does: 23514 (the partition constraint). A row an UPDATE moves to
      another leaf: BEFORE UPDATE of its leaf, then BEFORE DELETE of it
      (NULL: the row stays), BEFORE INSERT of the new leaf, AFTER DELETE,
      AFTER INSERT (no AFTER UPDATE). AFTER ROW triggers in the rows' order
      across leaves. A write into a partition fires its own and its clones.
    - pg_trigger: clones' rows (tgparentid the parent's OID); psql's `\d`
      shows them with ", ON TABLE p". Transition tables stay refused (F5).
    - Law (sql_partitions_test.cpp, `[p1c3]`): random trees, row and
      statement triggers on any level (a logging function: the trigger's
      name, table, event, timing, the row), BEFORE triggers that change a
      column or skip the row, INSERTs, UPDATEs moving rows between leaves,
      DELETEs through any level, ATTACH / DETACH, DROP and RENAME of
      triggers, ENABLE / DISABLE, reopens: the log is a model's (PostgreSQL's
      order above), pg_trigger's clones the model's. pgdiff: PostgreSQL 19's
      triggers.sql's partition parts.
    - **As built** (2026-12-19): as designed (`Trigger::parent`,
      `ObjDoc::tgparent`; `clone_trigger`, `partition_triggers_cloned`,
      `drop_trigger_clones`, `partition_trigger_clones_dropped`,
      `rename_trigger_clones`, `enable_trigger_clones`). The firing:
      `PartFire`, made by a write through a partitioned table whose leaves
      have triggers: each leaf's `TriggerFire` per event (an UPDATE's `UPDATE
      OF` columns by attnum), the row as the leaf's (E4's maps) and back; a
      partitioned table's own row triggers do not fire (`TriggerFire::applies`).
      INSERT, COPY FROM and ON CONFLICT route the row first (ExecFindPartition)
      and fire its leaf's BEFORE triggers; the clone check (ExecBRInsertTriggers)
      routes the row again only when a tree's key column changed (an
      expression's key: always); a row the leaf's own trigger moved: 23514
      naming the leaf. UPDATE and DELETE fire the row's leaf's (its RID's
      tag); an UPDATE whose row no leaf of the target takes fires the BEFORE
      DELETE first (the routing's error after it, as PostgreSQL's); a row the
      move's BEFORE INSERT skips is removed. AFTER ROW events kept in the
      rows' order (`PartFire::after_row`), their WHENs evaluated when queued
      (AfterTriggerSaveEvent's), fired after the statement's writes and
      foreign-key checks. TRUNCATE of a partitioned table fires its
      partitions' TRUNCATE triggers too (each level after the one above).
      `ALTER TABLE <partition> ENABLE | DISABLE TRIGGER` allowed (was 0A000
      among the forms a partition refuses). REFERENCING on a partitioned
      table's row trigger: 0A000 "... is a partitioned table", on a
      partition's: 0A000 (CreateTriggerFiringOn's order). Found on the way:
      a plain table's AFTER ROW WHENs were evaluated with each trigger's
      call (PostgreSQL: all rows' when queued, then the triggers: a WHEN of
      side effects showed it); ON CONFLICT DO UPDATE moved a row to another
      partition (PostgreSQL: 0A000 "invalid ON UPDATE specification"); a
      WHEN's whole-row `NEW` / `OLD` (`new IS DISTINCT FROM old`) was not
      seen by the DELETE / INSERT checks (42P17). A store's partitioned
      table of before P1c3 has no clones of its row triggers (they fire on
      nothing): recreate them. pgdiff regress_triggers_parted (PostgreSQL 19's
      triggers.sql, lines 1223-1734, 2577-2662, 2776-2822, 2888-2922): 293
      of 328 (the rest: constraint triggers, INHERITS, a DEFERRABLE UNIQUE,
      a cast to a table's row type, a WITH's DML's AFTER events at its end,
      F5); regress_insert 355 of 404 (352). Laws in sql_partitions_test.cpp
      (`[p1c3]`): a tree of two levels, a leaf of another column order, row
      and statement triggers on any level (logf, skipf: NULL for a multiple
      of 5, bumpf: a changed), INSERTs, UPDATEs and moves, DELETEs through
      any level, DROP / RENAME of own triggers and of clones, ENABLE /
      DISABLE [ONLY], DETACH / ATTACH, reopens (memory, OLTP, SWMR): each
      statement's log, the leaves' rows and pg_trigger the model's; and a
      case of the 0A000 / 23514 moves, ON CONFLICT's move, a clone's DDL,
      REFERENCING, a new partition's clone, TRUNCATE. Not built: MERGE's
      AFTER ROW events fire per action (each its statement's: F5's, a plain
      table's too). Costs (sql_bench, callgrind, 100000 rows; before: P1c2b's
      build with the new probes): part-trig-insert (pr's tree, a BEFORE and an
      AFTER ROW trigger of PL/pgSQL on the root: its leaves' clones fire;
      before, the root's own fired) 3555.56 M -> 3660.71 M (+3.0 %: the row
      routed before its BEFORE triggers, the leaf's fire; 3770.83 M before
      the clone check compared the keys and check_row took the route,
      `Ctx::route_leaf`), plain-trig-insert (a table of the same triggers)
      3475.56 M -> 3478.79 M (the WHENs' pass), part-range-insert 468.86 M
      -> 469.97 M (+0.24 %, 11 instructions a row: the checks of the row
      loop), part-key-insert 1049.37 M -> 1050.75 M, insert 1229.33 M ->
      1229.87 M, update 14256.28 M -> 14250.22 M.
  - **P1c4, foreign keys of partitioned tables** (design 2026-12-19;
    PostgreSQL 19's addFkRecurseReferencing, addFkRecurseReferenced,
    CloneFkReferencing, CloneFkReferenced, tryAttachPartitionForeignKey,
    DetachPartitionFinalize, ATDetachCheckNoForeignKeyRefs, ri_triggers.c).
    Two parts, each its commit.
    - **P1c4a, a partitioned table that references.** A foreign key of a
      partitioned table is cloned into each partition (recursively):
      `ForeignKey::parent_fk`, the parent table's foreign key's name
      (conparentid; conislocal false, coninhcount 1), kept in its catalog
      object (`ObjDoc::fkparent`). The clone's name the parent's, else (a
      constraint of the partition has it) ChooseConstraintName's
      `<table>_<columns>_fkey`. Made by `ALTER TABLE p ADD FOREIGN KEY`
      (`ONLY`: 42809 "cannot use ONLY for foreign key on partitioned table
      ... referencing relation ..."), `CREATE TABLE p (... REFERENCES ...)
      PARTITION BY` with partitions made after, `CREATE TABLE ... PARTITION
      OF` and `ATTACH PARTITION`: a partition's own foreign key of the same
      referenced table, columns (by attnum: a tree's columns are the root's),
      referenced columns, actions, MATCH, deferrability and no parent is
      attached instead (tryAttachPartitionForeignKey: a NOT VALID one
      validated when the parent's is valid; another enforceability 42P17
      "constraint ... enforceability conflicts with constraint ... on relation
      ..."), else a clone made, its rows checked (ATTACH's: 23503 naming the
      partition). `DETACH PARTITION`: the partition's clones become its own
      (local). A clone's `DROP CONSTRAINT` 42P16 "cannot drop inherited
      constraint ... of relation ..."; the parent's drops its clones;
      `RENAME CONSTRAINT` of the parent's renames it alone (PostgreSQL's).
      A partition's own foreign keys are allowed (were 0A000).
    - Checks: a row of a leaf is checked by the leaf's foreign keys (its own
      and its clones), its errors naming the leaf; a write through a
      partitioned table checks each row's leaf's (rows by leaf, in the
      statement's order), a write into a partition its own. Deferred checks
      (DEFERRABLE INITIALLY DEFERRED, pg-boss's) are the leaf key's.
    - **P1c4b, a partitioned table referenced.** A foreign key referencing a
      partitioned table `p` (a unique key of it: its columns include the
      partition key's) has a constraint for each partition of `p`
      (recursively, depth first in partition-bound order): `ForeignKey::ref_parts`
      (the partition's RID, its name: ChooseConstraintName's `<name>_<n>`,
      the first not taken in the schema), kept in the foreign key's object
      (`ObjDoc::fkparts`); pg_constraint shows them (conrelid the referencing
      table, confrelid the partition, conparentid the level above's,
      conislocal false); a referencing table's clones (P1c4a) have none.
      Made with the foreign key and for a partition made or attached under
      `p`; a detached partition's dropped (its rows referenced: 23503
      "removing partition ... violates foreign key constraint <its name>",
      DETAIL "Key (a)=(1) is still referenced from table ..."); a detached
      referencing clone gets its own (as a top foreign key).
    - A row looked up in `p` (a referencing row's check) is routed to its
      leaf and found by the leaf's key attached to `p`'s (P1c2b), not a scan.
      A row deleted or updated in a leaf of `p` (through any level or
      directly) is checked against the foreign keys referencing the leaf's
      ancestors: 23503 "update or delete on table <leaf> violates foreign key
      constraint <the leaf's ref_parts name> on table ..."; actions (CASCADE,
      SET NULL, SET DEFAULT) as a plain table's.
    - `DROP TABLE` of a referenced partition: 2BP01 "cannot drop table ...
      because other objects depend on it" (DETAIL "constraint ... on table ...
      depends on table ..."); `ATTACH PARTITION` of a table the parent
      references: 0A000 "cannot attach table ... as a partition because it is
      referenced by foreign key ...".
    - Laws (sql_partitions_test.cpp, `[p1c4]`): trees on both sides (a
      referencing tree, a referenced tree, both), random INSERTs, UPDATEs
      (moves too), DELETEs through any level and into partitions, ADD /
      DROP of foreign keys on any level, a partition's own ones, ATTACH /
      DETACH, actions CASCADE / SET NULL / RESTRICT, deferred keys, reopens:
      a model of the rows says which statements fail (23503) and the rows
      after; pg_constraint's foreign keys the model's. pgdiff: PostgreSQL 19's
      foreign_key.sql's partition parts (lines 1470-2665).
    - **As built** (2026-12-19; P1c4a and P1c4b in one commit: the corpus
      runs both). P1c4a: `ForeignKey::parent_fk` (`ObjDoc::fkparent`),
      `fk_clone_into` (tryAttach by name order, RelationGetFKeyList's; a
      partitioned partition's own clones below), `partition_fkeys_cloned`
      (CREATE ... PARTITION OF, ATTACH: the attached table's rows checked),
      `partition_fkeys_detached`, `fkey_clones_dropped` (DROP CONSTRAINT,
      a dropped column's or index's foreign key, DROP TABLE CASCADE),
      `fk_tree_alter` (ALTER CONSTRAINT [NOT] ENFORCED, DEFERRABLE, VALIDATE
      through the clones; a clone's ALTER CONSTRAINT 55000 "cannot alter
      constraint ... on relation ...", DETAIL "Constraint ... is derived from
      constraint ... of relation ...", HINT); `Storage::referencing` leaves
      the clones out (the actions are the top key's). `fk_check_parted`: a
      write through a partitioned table, its rows grouped by leaf (a moved
      row checked whole). `Storage::remap_fkeys`: ATTACH and DETACH number a
      table's columns again: its foreign keys' and those referencing it
      renumbered by name (was: an attached table's keys kept the old
      attnums). P1c4b: `ForeignKey::ref_parts` (`ObjDoc::fkparts`), made
      again by `fk_ref_parts_refreshed` after a tree's or a key's DDL (a
      partition's name kept; a new one's ChooseConstraintName of the nearest
      ancestor's constraint, CloneFkReferenced's: `<name>_3_1`; a gone one's
      name taken until the statement ends, as DetachPartitionFinalize's);
      `parent_has_parted` (the leaf's key); `fk_check_parent` by leaf and
      level (`FkLeafNaming`), a moved row's on the statement's relation
      (ExecCrossPartitionUpdateForeignKey; a deferred one's names the
      referenced table) and 0A000 "cannot move tuple across partitions when
      a non-root ancestor of the source partition is directly referenced in
      a foreign key"; `fk_partition_removable` (DETACH's 23503); DROP TABLE
      of a referenced partition 2BP01. A DROP CONSTRAINT checks its clones'
      tables for pending trigger events (55006).
    - Found on the way: `CREATE SCHEMA` took no elements (PostgreSQL's
      schema_stmt: CREATE TABLE, VIEW, INDEX, SEQUENCE, TRIGGER, GRANT, run
      in transformCreateSchemaStmtElements' order, a table's foreign keys
      last, the schema first in the search path; 42P15 another schema named,
      0A000 with IF NOT EXISTS); pg_get_constraintdef qualified the
      referenced table by the child's schema (generate_relation_name: by the
      search path). pg_constraint's foreign keys' conparentid, conislocal,
      coninhcount were constant.
    - Tests: the laws `[p1c4a]` (a referencing tree of two levels and a leaf
      of another column order: ADD [ONLY] FOREIGN KEY on any level, a
      partition's own keys attached on ATTACH, DROP of clones and tops,
      DETACH / ATTACH, INSERTs and UPDATEs (moves) through any level, pk
      rows deleted, reopens; memory, OLTP, SWMR: pg_constraint, the leaves'
      rows and each statement's SQLSTATE the model's, a violation's message
      naming the leaf) and `[p1c4b]` (a referenced tree, a key referencing
      it and one its partition: keys through any level, referencing rows,
      DELETEs and UPDATEs (moves, the 0A000) through any level, DETACH /
      ATTACH, DROP TABLE of a partition, reopens); `[schema]` in
      sql_pg_compat_test.cpp. pgdiff regress_foreign_key_parted (new) 687 of
      700 (the rest: RI triggers not in pg_trigger, a partition of another
      column order in psql's \d (E4), constraint triggers, pg_describe_object,
      DROP SCHEMA of several's NOTICEs).
    - Costs (sql_bench, callgrind, 100000 rows; before: P1c3's build with
      the new probes): part-fk-insert (pf as pr, a foreign key to kp: its
      leaves' clones) 1050.19 M -> 1050.05 M (the tree's own keys check its
      rows when its leaves' are their clones, `fk_leaves_are_clones`; a
      violation then routed for its leaf's name; 1143.31 M before that, the
      rows grouped by leaf), plain-fk-insert 970.64 M -> 970.50 M,
      part-fkpk-insert (tq's key references the partitioned kq) 556.20 M ->
      1039.14 M (each key looked up in its leaf's index, 6.5 K a row against
      a plain table's 5.8 K: before, kq was read whole into a set once a
      statement, 1114.53 M before the leaves' keys were kept in
      `ParentKeys`), part-fkpk-one (one row into tq) 86.87 M -> 0.29 M (the
      set of kq's 100000 keys no more), part-range-insert 469.96 M ->
      470.03 M, insert 1228.37 M -> 1228.54 M, plain-insert 390.41 M ->
      390.48 M.
  - Not here: `INCLUDE` columns, EXCLUDE constraints, brin and spgist,
    `REINDEX`/`DROP INDEX CONCURRENTLY` (their own designs).
  - Law (sql_partitions_test.cpp): random trees, random `CREATE INDEX` (ON ONLY
    or not), attached and standalone indexes of partitions, `ALTER INDEX ...
    ATTACH PARTITION`, `CREATE TABLE ... PARTITION OF`, `ATTACH` and `DETACH`
    of tables with indexes and keys, `DROP INDEX`, keys added to levels,
    writes through the levels, reopens: the catalog's index tree is the
    model's (pg_inherits, relkind, indisvalid exactly when every partition
    has an attached valid one), every leaf's index holds its rows, a key's
    23505 names the leaf's key.

## 8. The smaller gaps

- **X1, functions in `pg_temp`**: `CREATE FUNCTION pg_temp.f(...)`, procedures too, in the
  session's temporary schema (docs/session-store-design.md), dropped at the session's
  end; called only qualified (`pg_temp.f()`: PostgreSQL never finds a function in
  `pg_temp` by the search path).

  As built (2026-12-19). The session's temporary schema (made by the first
  `CREATE FUNCTION pg_temp.f` as by a temporary table) holds them: a function
  whose schema is temporary is a temporary object (its RID the session store's,
  `Storage::create_function`'s `tmp` by its references, the schema among them),
  in the session's catalog only. The catalog's temporary part (`temp_part`,
  `strip_temp`, `add_part`) takes functions now: before X1 a function made
  temporary by its references (PostgreSQL's "effectively temporary": of a
  temporary table's row type) was published with the database's catalog, so
  another session saw it in pg_proc and kept seeing it after the session's
  end. Names: `Storage::function_schema_oids()`, the search path without the
  temporary schema, is a function's and a procedure's (the binder's calls,
  CALL, DROP / ALTER / COMMENT, regproc and regprocedure input, to_regproc,
  pg_function_is_visible): `pg_temp.f()` or `pg_temp_N.f()` only, with any
  search path. A view calling one is temporary, with PostgreSQL's NOTICE "view
  "v" will be a temporary view" and DETAIL "It depends on temporary function
  pg_temp_N.f()." (`Binder::temp_function`, the first temporary function the
  query binds); dropping a function a view reads is 2BP01. ALTER FUNCTION ...
  SET SCHEMA into or out of a temporary schema 0A000 (its store would change;
  PostgreSQL moves it). DROP FUNCTION IF EXISTS of a schema that does not
  exist (pg_temp without a temporary schema) its NOTICE "schema ... does not
  exist, skipping". The session's end (`drop_temp`: msqld's connection, an
  embedded `close()`, DISCARD TEMP / ALL) drops them before its relations, as
  it dropped the effectively temporary ones. Found on the way: a missing
  function named with a schema other than pg_catalog had the DETAIL "There is
  no function of that name."; PostgreSQL 19 adds none (FGC_SCHEMA_GIVEN) (rowsecurity's 7 units of the regression suite's
  fipshash equal now).
  Not as PostgreSQL's: another session does not see an effectively temporary
  function in pg_proc (it is in its session's catalog, as the temporary
  relations, SS-2); a permanent table's expression (a DEFAULT, a CHECK, a
  generated column, an index's expression, a trigger) calling a temporary
  function is not refused nor dropped with it (PostgreSQL drops it by its
  dependency): after the session it fails as a function that does not exist
  (open).
  Tests: sql_pg_temp_functions_test.cpp [x1] (the law: two sessions, 150
  random steps making, replacing, renaming and dropping f0..f3 in pg_temp and
  in public, in transactions committed and rolled back, search paths with
  pg_temp first or not; pg_temp.fK() each session's own model's, fK() public's,
  pg_proc a session's own temporary functions only, none visible; a session
  closed leaves none, the database reopened neither; memory, OLTP, SWMR;
  procedures, PL/pgSQL, views, COMMENT, RENAME, SET SCHEMA, DROP, regprocedure,
  DISCARD TEMP; an effectively temporary function not another session's);
  pgdiff regress_pg_temp_functions (new) 40 of 40.
  Costs (sql_bench, 100000 rows, scripts/perf-probe.sh: perf stat's
  instructions:u around q_run, the median of 5 runs; before: PB6's build):
  scan-rows 112.02 M -> 112.02 M, insert 1140.67 M -> 1140.76 M (+0.008 %,
  within the runs' spread, 0.049 %), keyed-insert 730.30 M -> 730.30 M,
  ixrange 112.58 M -> 112.58 M.
- **X2, `pg_export_snapshot()`** and `SET TRANSACTION SNAPSHOT 'id'` (design 2026-12-19).
  PostgreSQL's use: a backup (pg_dump -j) or a parallel reader begins REPEATABLE READ
  transactions on several connections that read one state of the database.

  *Laws.* X2-L1: a transaction that imported a snapshot reads what the exporting
  transaction read at its export (the same rows, the same catalog), whatever was committed
  since, on any thread of the server and any store (memory, OLTP, SWMR). X2-L2: an
  exported snapshot lives while its transaction does (PostgreSQL's: until it ends; a
  statement outside a transaction block: until the statement's end); then its ID is
  22023 "snapshot ... does not exist". X2-L3: an import changes nothing else (the
  importer's temporary relations, settings, savepoints; its later write is any
  transaction's whose view is older than the head: written on the head, 40001 if the
  catalog it read changed).

  *What is exported.* The view the transaction reads: its committed snapshot (memory: the
  master snapshot read and its base, counted with the branches on it; OLTP / SWMR: the
  head read), and the catalog published with it. A transaction that has written exports
  the view it read before its first write (`read_before`: PostgreSQL's snapshot does not
  show the exporter's own changes either). The ID: PostgreSQL's form
  `%08X-%08X-%d` (the session's process number, a counter of the process, 1).

  *Another thread* (msqld --threads). A memory store's snapshot is read on any thread; an
  OLTP or SWMR head is its thread's read context's. The exporter's head is a published
  consistency point (a context's, or the home thread's durable view): the export records
  it (sequence, superblock, file size) and pins it in the store's reader hub
  (`OLTPReaderHub::pin`, a slot announcing it: the writer reuses none of its blocks, a
  store of branches evicts it not) while the export lives. The importer's thread opens it
  through its context, `IOLTPReadContext::open_at(head)` (store layer, new: the context
  follows the pinned point, older than its head, and returns to the head at its next
  `open()`; the freed log is taken up to the point first, as for any head). On the
  exporter's thread the snapshot object itself is shared. A home view that is not a
  published point (a store without published points) is imported on its thread only:
  0A000 on another one (documented).

  *Errors and order*, PostgreSQL's ImportSnapshot: 25001 "SET TRANSACTION SNAPSHOT must
  be called before any query" (a query in the transaction, a savepoint); 0A000 "a
  snapshot-importing transaction must have isolation level SERIALIZABLE or REPEATABLE
  READ" (outside a block too, after the WARNING "SET TRANSACTION can only be used in
  transaction blocks"); 22023 "invalid snapshot identifier" (characters other than
  0-9 A-F and '-'), "snapshot ... does not exist"; 0A000 "cannot import a snapshot from a
  different database" (another database or branch of the server); a SERIALIZABLE
  importer's checks (the exporter SERIALIZABLE; a read-only one into a read-write one).
  pg_export_snapshot(): 0A000 "cannot export a snapshot from a subtransaction" (a
  savepoint); its transaction's modes fixed (a query). Volatile, parallel unsafe.

  *Tests.* The law X2-L1 by a model: sessions on threads (OLTP, SWMR, memory) export at
  random points while writers commit (rows and DDL); importers on other threads and the
  same one read the exporter's counts and catalog; exports ended (COMMIT, ROLLBACK, the
  statement's end) are 22023. The store layer: a context opens pinned points older than
  its head while the writer commits and reuses blocks (the snapshot reads one commit's
  values), on QUEUE and COUNTERS stores. pgdiff of the errors.

  As built (2026-12-19). Store layer: `OLTPPoint` (sequence, superblock, file size),
  `IOLTPReadContext::open_at(point)` and `opened()` (the point of the last open),
  `OLTPReaderHub::pin(sequence)` (a slot announcing it, following no head),
  `ISWMRStoreSnapshotBase::superblock_position()`. The engine: a process registry of
  exports (`SnapshotExport`: the database's identity, the catalog, the view's commits
  count, the isolation level and read-only mode; the memory store's master held by
  `Shared::hold_branch`; the SWMR family's head on the exporter's thread and its point
  pinned), each its session's until `Storage::end_statement` outside a block (the
  transaction's or the statement's end) or the session's end. The point of a head: a
  thread's context's from its open (`ThreadReader::Head::point`); the home thread's the
  hub's published one of the same sequence, or, in a store of branches, the commit's own
  superblock once durable (its flush is a point of its own after the commit: the
  durable view is the commit's, the published point the next sequence). The import
  (`Storage::import_snapshot`) replaces the transaction's view (the exporter's object on
  its thread, `open_at` on another; the memory store's master shared) and its catalog
  (the exported one with the session's temporary part; the version bumped, plans bound
  again); `txn_queried` is set (its modes fixed, a second import 25001). Not as
  PostgreSQL's (documented): the engine's default isolation is SERIALIZABLE, so an import
  outside a block with the defaults goes past the isolation check (to 22023 or an import
  for the statement); a transaction begun READ WRITE (the writer at BEGIN) imports none
  (0A000); a home view that is not durable (an OLTP head not yet published) is imported
  on its thread only (0A000). Found on the way, not X2's: in msqld on the memory store a
  reading transaction holds the database (a write of another session waits, 55P03).
  Tests: sql_export_snapshot_test.cpp [x2] (the law X2-L1: 120 random steps of commits
  of rows, columns and tables on the database's thread, exports and imports by five
  sessions on it and on two other threads, ended exports 22023; memory, OLTP, SWMR; an
  exporter that wrote, an importer that writes, the checks); oltp_read_context_test.cpp
  and swmr_read_context_test.cpp (the store's law, read_context_pin_law.hpp: a context
  opens pinned points older than its head while the writer commits and reuses blocks,
  a snapshot it keeps reads its point after the pin is gone); msqld --threads 4 on OLTP
  and SWMR by psycopg (six imports on the server's threads read the exporter's rows and
  columns after five commits and an ALTER); pgdiff regress_export_snapshot (new) 50 of
  51 (pg_proc has no built-in functions' rows).
  Costs (sql_bench, 100000 rows, scripts/perf-probe.sh, median of 5; before: X1's
  build): scan-rows 112.02 M -> 112.03 M (+0.004 %), insert 1140.67 M -> 1137.83 M
  (-0.25 %, the runs' spread 0.37 %), keyed-insert 730.30 M -> 729.79 M (-0.07 %),
  ixrange 112.58 M -> 112.58 M.

## 9. Stages

1. E1 CREATE / DROP EXTENSION as the switch of a built-in (pg_extension, plpgsql's row, pg_available_extensions).
2. R1 pg_trgm functions, operators, settings (port of trgm_op.c). Done.
3. L1 the builtin `C.UTF-8` ctype (msqld's new databases by default, Q1). Done.
4. R2 trigram indexes (GIN, gist as GIN; regexport for `~`). Done (`~` R2b).
5. FTS1 types and operators. Done (regconfig, regdictionary and text `@@` in FTS2).
6. FTS2 parser, dictionaries, configurations, the Snowball stemmers. FTS2a done
   (to_tsvector's family, the objects, regconfig, regdictionary); FTS2b done: ts_headline,
   ts_debug, ts_parse, ts_token_type, ts_stat, the triggers, the json forms.
7. FTS4 indexes on tsvector. Done (gin and gist tsvector_ops, gist tsquery_ops, indexes on to_tsvector(...)).
8. FTS3 the user's dictionaries and configurations. Done: FTS3a (on simple and snowball,
   parsers and templates of the built-in functions), FTS3b (synonym, thesaurus, ispell,
   `--tsearch-data`).
9. P1 partitions: P1a automatically updatable views done; P1b the tree, routing, partitions as relations done; P1c1 a partition's column options and CHECKs done; P1e a partition's rows in its own containers (E1–E3, E3 with P1d's ATTACH / DETACH) done; E4 a leaf's own column order done; then P1c2–P1c4 on it.
10. X1 functions in pg_temp; X2 pg_export_snapshot.
11. Costs throughout; PostgreSQL's regress files `tsearch.sql`, `tstypes.sql`,
    `tsdicts.sql` and pg_trgm's `pg_trgm.sql`, `pg_word_trgm.sql`,
    `pg_strict_word_trgm.sql` through pgdiff; then adversarial review rounds.
