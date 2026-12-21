# What a session hears besides rows: error positions, notices, cursors

Status: accepted 2026-12-06 (decided under the standing instruction to choose by
recommendation; the last items of docs/msql-design.md, M-e's "Not yet"). Stages S-a..S-c
below.

PostgreSQL's clients rely on three things that are not results. psql draws a caret under an
error's position (ErrorResponse's `P`) and prints the server's NOTICEs (`DROP TABLE IF
EXISTS`'s "skipping"); psycopg's named cursors and pgjdbc's scrolling use SQL cursors
(`DECLARE`, `FETCH`, `MOVE`, `CLOSE`, `pg_cursors`). The engine has none of them: an
error carries its SQLSTATE in its text, the `IF EXISTS` paths return in silence, and the
grammar has no cursor statements.

## S1. An error's position

An SQL error is `make_error(INVALID_ARGUMENT, "<message> (SQLSTATE XXXXX)")`;
`sqlstate(e)` and `sql_message(e)` read the tail back. The tail gets an optional position:
` (SQLSTATE XXXXX at N)`, N the 0-based byte offset in the text the statement was prepared
from. `sql_position(e)` gives N + 1 (0: none); `sql_error_at(state, message, pos)` makes
one; `with_position(e, pos)` adds a position to an SQL error that has none (other errors
unchanged).

Where a position comes from:

- a syntax error: the token the parser stopped at (it has it: its "line, column" text goes,
  PostgreSQL's message is `syntax error at or near "x"` alone);
- a binder's error: the innermost expression being bound that has a position
  (`Binder::expr` wraps its body and adds `e.pos` to an error that has none), and a FROM
  item's name for a relation's errors (`relation()`, `t.pos`). An operator's error points
  at its left operand where PostgreSQL's points at the operator (the AST keeps no
  operator position; noted, not needed by any client);
- the rest (execution's errors, DDL's): none, as PostgreSQL's mostly.

msqld sends `P` as PostgreSQL does: 1-based, in characters (UTF-8 code points) of the
Query's or Parse's text. A simple Query of several statements: the statement's offset in
the text (`Stmt::pos`) plus the error's. The embedded msql converts the same way.

Laws: `sqlstate` and `sql_message` of `with_position(e, p)` are those of `e`;
`with_position` keeps a position there; `sql_position(sql_error(...)) == 0`.

## S2. Notices

A statement may leave notices: `struct Notice { severity ("NOTICE", "WARNING"), sqlstate,
message }`, kept in the statement's run (`Prepared::notices`, cleared at each run) and read
by `Statement::notices()` after `step()`. No callback: a notice belongs to the statement
that made it, as PostgreSQL's comes before its CommandComplete. `Database::exec` drops
them.

PostgreSQL's texts, levels and SQLSTATEs, from PostgreSQL 18 (`\set VERBOSITY verbose`):

| statement | notice |
|---|---|
| `DROP TABLE/VIEW/INDEX/SCHEMA IF EXISTS x` | NOTICE 00000 `table "x" does not exist, skipping` (`view`, `index`, `schema`), one per name |
| `ALTER TABLE IF EXISTS x ...` | NOTICE 00000 `relation "x" does not exist, skipping` |
| `CREATE TABLE/INDEX IF NOT EXISTS x` (and `... AS`) | NOTICE 42P07 `relation "x" already exists, skipping` |
| `CREATE SCHEMA IF NOT EXISTS s` | NOTICE 42P06 `schema "s" already exists, skipping` |
| `ADD COLUMN IF NOT EXISTS c` | NOTICE 42701 `column "c" of relation "t" already exists, skipping` |
| `DROP COLUMN IF EXISTS c` | NOTICE 00000 `column "c" of relation "t" does not exist, skipping` |
| `DROP ... CASCADE` | NOTICE 00000 `drop cascades to view v` per dependent dropped |
| `COMMIT`, `ROLLBACK` outside a transaction | WARNING 25P01 `there is no transaction in progress` |
| `BEGIN` in a transaction | WARNING 25001 `there is already a transaction in progress` |

msqld sends each as a NoticeResponse (S, V, C, M) before the statement's CommandComplete;
msql prints `NOTICE:  text` to stderr as psql does (with `psql:file:line: ` in `-f`), and
`client_min_messages` (`warning` hides NOTICEs, `error` both) is honoured by msqld.

## S3. SQL cursors

```
DECLARE name [BINARY] [ASENSITIVE | INSENSITIVE] [[NO] SCROLL] CURSOR [{WITH | WITHOUT} HOLD] FOR query
FETCH [direction] [FROM | IN] name        MOVE [direction] [FROM | IN] name
CLOSE {name | ALL}
direction: NEXT | PRIOR | FIRST | LAST | ABSOLUTE n | RELATIVE n | n | ALL
         | FORWARD [n | ALL] | BACKWARD [n | ALL]
```

- A cursor is its query's rows, taken at `DECLARE` (the engine's SELECT materializes its
  rows at its first step anyway; PostgreSQL's cursor reads the snapshot of DECLARE: the same
  rows), its columns, and a position: 0 before the first row, n + 1 after the last.
  `FETCH`'s rows are PostgreSQL's for each direction, `FETCH`'s tag `FETCH k`, `MOVE`'s
  `MOVE k` (the rows it would have returned). A cursor's memory is its rows: a large
  cursor costs what a large SELECT costs (streaming is the engine's, not the cursor's,
  later).
- `NO SCROLL` refuses a move backward: 55000 `cursor can only scan forward` (PostgreSQL's,
  with its hint). Without it the cursor scrolls (PostgreSQL's default: when the plan can;
  ours always can).
- `WITHOUT HOLD` (the default) only in a transaction block (25P01 `DECLARE CURSOR can only
  be used in transaction blocks`); closed at the transaction's end. `WITH HOLD` lives until
  CLOSE or the session's end; one declared in a transaction that rolls back is dropped
  (PostgreSQL's). `ROLLBACK TO SAVEPOINT` closes the cursors opened after the savepoint
  and keeps the earlier ones, their positions as they are (PostgreSQL's; F73, 2026-12-11).
- `BINARY`: refused (0A000); a protocol's binary results are its Bind's formats.
- Errors: 34000 `cursor "x" does not exist`, 42P03 `cursor "x" already exists`.
- The cursors are the session's: `Database::Settings::cursors` (a shared pointer; null
  until the first DECLARE), so msqld's sessions, which swap their settings in and out,
  have their own. `pg_cursors` lists them (name, statement, is_holdable, is_binary,
  is_scrollable, creation_time).
- `FETCH`'s columns are its cursor's: known when it is prepared (a protocol's Describe),
  bound again when it runs.

## S4. Stages

| stage | what | done when |
|---|---|---|
| S-a | positions (S1) | unit tests of the laws and of each source; psql's caret from msqld; msql's embedded caret |
| S-b | notices (S2) | unit tests of each row of the table; msqld's NoticeResponse in pgwire tests; msql's output |
| S-c | cursors (S3) | unit tests of the directions against PostgreSQL's rows; psycopg's named cursor and pgjdbc's fetch size over a cursor in the drivers' tests |

## S-a as built (2026-12-06)

- `sql_error_at`, `with_position` (lib/engine.hpp), `sql_position`, `pg_error_position`
  (database.hpp); the tail ` (SQLSTATE XXXXX at N)` read by `sqlstate`, `sql_message` as
  before.
- Sources: the parser's token (its message now PostgreSQL's, no line and column);
  `Binder::expr` (the innermost expression with a position) and `Binder::relation` (the
  FROM item's name); a binary operator's expression is at its operator now (`op_pos`:
  after the left operand's text), a qualified column's at its qualifier; an untyped
  literal's input error at the literal (`Binder::literal_pos_`). A view's query binds
  without positions (they would be its text's).
- `Database::exec` runs a script's statements as parsed, so its errors' positions are in
  the script; `prepare` of a statement's own text gives positions in that text, and msqld
  (which prepares each statement of a simple Query from its text) adds the statement's
  offset. msqld's `P` and msql's embedded caret are psql's against PostgreSQL for the
  cases of tests/unit/sql_session_messages_test.cpp.
- Not had: the HINTs of an unknown function (PostgreSQL's "There is no function of that
  name.", "You might need to add explicit type casts."; errors carry DETAIL and HINT since,
  e.g. a duplicate key's DETAIL, the JSON functions' HINTs); the position of a too long INSERT's VALUES item;
  `SELECT` with no select list (PostgreSQL's one row of no columns) is a syntax error.
- datascope shows an engine's error as its message and SQLSTATE, without the position.
- Tests: tests/unit/sql_session_messages_test.cpp ("an error's position", "a position in
  characters of a script"), tests/msqld/msqld_test.py (`session_messages`).

## S-b as built (2026-12-06)

- `sql::Notice {severity, sqlstate, message, detail}` (database.hpp) and
  `Statement::notices()`: a run's, cleared at the next. Every row of S2's table, with
  PostgreSQL's texts; CASCADE's: one dropped named, more counted with each in the DETAIL,
  in the order they were made, a relation qualified when the search path does not find it
  (`described`). A skipped `CREATE TABLE ... AS` has PostgreSQL's tag `CREATE TABLE AS`
  (`Prepared::tag_override`).
- msqld: NoticeResponse (S, V, C, M, D) before the statement's CommandComplete
  (`Session::send_notices`), filtered by `client_min_messages` (warning: WARNINGs only;
  error: none). A failed statement's notices are not sent (PostgreSQL's come before its
  error).
- msql: notices to stderr as they come, `msql:file:line: ` in a script, DETAIL's lines;
  the embedded connection filters by `client_min_messages` as msqld does. The output of a
  script of every row of S2's table through psql to msqld and through the embedded msql
  is psql's against PostgreSQL, line for line.
- Tests: tests/unit/sql_session_messages_test.cpp ("notices"), tests/msqld/msqld_test.py
  (`session_messages`).
- Costs (callgrind, sql_bench 20000, S-a and S-b against P-e): scan, group, sort, rows
  within 0.03%; point -1.16% (layout noise: the run clears two more vectors).

## S-c as built (2026-12-06)

- Grammar: `DECLARE`, `FETCH`/`MOVE` with every direction, `CLOSE name | ALL`; their
  fifteen new words are unreserved keywords and bare labels (`bare_kw`: `SELECT x prior`,
  a column `no` work as before). `pg_get_keywords()` has them, `barelabel` true for them.
- `Cursor` and `Cursors` (lib/engine.hpp), `cursor_fetch` and `cursors_at_end`
  (lib/cursor.cpp): the directions as PostgreSQL's (the rows and tags of a script of
  every direction, NO SCROLL's refusals, through psql to msqld and the embedded msql, are
  PostgreSQL 18's). DECLARE binds its query as a SELECT (its parameters too) and keeps
  the rows; FETCH's columns are its cursor's when it is prepared (34000 when there is
  none) and again when it runs.
- `Database::Settings::cursors` (shared; null until a DECLARE); `Session::cursors()` for
  `pg_cursors` (`creation_time` a timestamptz: the catalog's relations have `CT::tstz`).
- msqld: Describe of a portal that is not one of the protocol's describes the SQL cursor
  of that name (PostgreSQL's cursors are portals; psycopg's named cursors describe
  theirs), through `FETCH FORWARD 0`, without the lock.
- Differences from PostgreSQL: `pg_cursors.statement` is the DECLARE's text without its
  `;` (PostgreSQL's is the whole query string); `is_scrollable` is true unless NO SCROLL
  (PostgreSQL's: when the plan can go backward); BINARY refused (after the transaction block's
  and the name's checks, as PostgreSQL's order).
- Tests: tests/unit/sql_session_messages_test.cpp ("cursors' directions", "cursors'
  lives", "each session's cursors", "the cursor statements' words are names too");
  tests/drivers/psycopg_test.py (named cursors: fetchone, fetchmany, iteration with
  itersize, scrollable with scroll, WITH HOLD after the transaction).
- Costs (callgrind, sql_bench 20000, against S-b): scan, group, sort, rows within 0.01%;
  point +1.26% (+614; against P-e, before S-a: +0.08%, layout noise of the statement run).
