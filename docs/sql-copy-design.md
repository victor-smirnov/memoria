# COPY (F58)

Status: accepted, 2026-12-11; C1–C5 done 2026-12-11 (section 6). Finding F58 of
docs/sql-testing-plan.md.

## 1. The problem

The engine has no COPY. What is missing because of it:
- psql's `\copy` and a script's `COPY t FROM stdin;` with its data lines (pg_dump's plain
  output is such a script);
- the drivers' bulk paths: pgjdbc's `CopyManager`, psycopg's `cursor.copy()`, asyncpg's
  `copy_records_to_table` (binary), node-postgres' `pg-copy-streams`;
- PostgreSQL's regression files' data. `tests/pgdiff/regress_setup.py` turns `test_setup.sql`'s
  COPYs into INSERTs, and `copy.sql`, `copy2.sql`, `copydml.sql` and `copyselect.sql`
  cannot run.

The protocol has no answer either: msqld drops `d`, `c` and `f` messages, which is right
only outside a COPY.

## 2. What PostgreSQL's COPY is

The source is PostgreSQL 19.0's `src/backend/commands/copy*.c`, about 7 300 lines.

- **Forms.**
  - `COPY t [(cols)] FROM {STDIN | 'file' | PROGRAM 'cmd'} [[WITH] (options)] [WHERE cond]`.
  - `COPY {t [(cols)] | (query)} TO {STDOUT | 'file' | PROGRAM 'cmd'} [[WITH] (options)]`.
  - The old syntax as well: `WITH CSV HEADER`, `DELIMITER AS ','`, `NULL AS ''`,
    `BINARY`, `FORCE QUOTE *`, `FORCE NOT NULL a`.
- **Formats.** `text` (the default), `csv` and `binary`. `json` is TO only and new in 19,
  with `FORCE_ARRAY`.
- **Options.**
  - `FREEZE`, `DELIMITER`, `NULL`, `DEFAULT`, `HEADER` (a boolean or `MATCH`), `QUOTE`
    and `ESCAPE`.
  - `FORCE_QUOTE`, `FORCE_NOT_NULL` and `FORCE_NULL`, each a column list or `*`.
  - `ENCODING`, and `ON_ERROR` (`stop` or `ignore`).
  - `LOG_VERBOSITY` (`default`, `verbose` or `silent`) and `REJECT_LIMIT`.
  - `ProcessCopyOptions` checks each of them against the format and the direction. Its
    about forty errors are part of the surface (copy2.sql tests most of them).
- **Text format.**
  - A line is a row, the delimiter a tab and `\N` NULL.
  - Escapes: `\b \f \n \r \t \v \\`, octal `\ooo` and hex `\xhh`. A decoded value must
    be valid UTF-8.
  - The end marker `\.` alone on a line. PostgreSQL 18 accepts it only as the stream's
    last line.
  - The errors are `missing data for column "c"`, `extra data after last expected column`
    and `invalid input syntax ...`. Each comes with CONTEXT
    `COPY t, line N, column c: "value"`.
- **CSV.**
  - The quote and escape characters (both `"` by default). A quoted value may hold
    newlines and delimiters.
  - An unquoted empty value is NULL, a quoted one is the empty string. `FORCE_NULL` and
    `FORCE_NOT_NULL` change that per column.
  - `HEADER` skips the first line; `HEADER MATCH` compares it with the columns' names.
  - Errors include `unterminated CSV quoted field`.
- **Binary.**
  - The signature `PGCOPY\n\377\r\n\0`, flags, a header extension, then a tuple each: an
    int16 count, then int32 length and bytes per column (−1 for NULL). The trailer is −1.
  - Each value is in its type's binary send/recv form, the same as the protocol's binary
    format.
- **COPY FROM's rows.**
  - They take the table's defaults for the columns not listed; `DEFAULT 'marker'` asks
    for a listed column's default.
  - Then the checks, the keys and the indexes, as INSERT's.
  - `WHERE` filters the rows before they are inserted.
  - `ON_ERROR ignore` skips a row whose value does not convert (only conversions: a
    key's duplicate still fails). Its NOTICE reads `N row(s) were skipped due to data
    type incompatibility`; `REJECT_LIMIT` bounds the skips.
  - The tag is `COPY n`.
- **COPY TO's output.**
  - Each value goes through its type's output function, then the format's quoting and
    escapes. `FORCE_QUOTE` quotes CSV values even when they need no quotes.
  - A view can only be copied as `COPY (SELECT ...) TO`. `COPY view TO` fails with
    "cannot copy from view" and a hint.
- **Files and programs.** They need a superuser or the `pg_read_server_files`,
  `pg_write_server_files` or `pg_execute_server_program` roles. Otherwise the error is
  42501, with the hint "Anyone can COPY to stdout or from stdin. psql's \copy command
  also works for anyone."
- **The protocol.**
  - COPY FROM STDIN: the server answers with CopyInResponse (`G`: the format, the column
    count, each column's format). The client then sends CopyData (`d`), and CopyDone
    (`c`) or CopyFail (`f`, error 57014 `COPY from stdin failed: <message>`).
  - Flush and Sync are ignored during the COPY. Another message type is 08P01.
  - After an error the server drops the client's remaining CopyData.
  - COPY TO STDOUT: CopyOutResponse (`H`), CopyData per row, CopyDone, then
    CommandComplete.

## 3. The engine's interface

COPY is a statement like the others: `Database::prepare` takes it and `Statement::step`
runs it. Its data stream is reached through callbacks given to the statement. The
statement keeps no state between messages, and the server has nothing to resume.

```c++
// A COPY's stream (docs/sql-copy-design.md): FROM STDIN pulls chunks from `in` until
// it returns an empty optional (the end); TO STDOUT pushes chunks to `out`. An error
// a callback returns ends the statement with it (a client's CopyFail: 57014).
struct CopyStreams {
    std::function<Expected<std::optional<std::string_view>>()> in;
    std::function<Expected<void>(std::string_view)> out;
};
void Statement::copy_streams(CopyStreams s);

// What a prepared statement is, before its first step: a server's CopyInResponse and
// CopyOutResponse need it.
enum class CopyDir: uint8_t { none, in, out };
CopyDir Statement::copy_direction() const;
bool Statement::copy_binary() const;          // FORMAT binary
size_t Statement::copy_column_count() const;
```

- msqld's callbacks read the session's next messages (its fiber waits on the socket and
  keeps the database, as a running statement does) and write CopyData to its buffer.
- msql's embedded mode reads the script's lines up to `\.` (or a `\copy` file) and
  writes to its output.
- The C API takes two C callbacks. The Python, Node and Java packages wrap them as a
  stream and an iterable.
- A COPY without streams fails with PostgreSQL's 0A000 text for a COPY the client
  cannot serve.

## 4. The decisions

- **One insert path.** INSERT's row handling after the rows are made (the unique keys
  against the rows and the indexes, RETURNING, batches of 64 and more) is
  `insert_rows(p, ctx, table, rows, returning, at_row)`; a row's defaults
  (`column_default`) and constraints (`check_row`) are INSERT's functions too. INSERT
  and COPY FROM both call them, so COPY gets every constraint INSERT has, with no second
  copy to keep in step; `at_row` adds COPY's CONTEXT line to a key's error. Like INSERT ... SELECT, the rows are kept until the statement's end (atomic,
  checked before the writes). The cost is the rows' memory (section 7).
- **The parsers are ports.** `copyfromparse.c`'s line and attribute readers for text and
  CSV (`CopyReadLineText`, `CopyReadAttributesText`, `CopyReadAttributesCSV`) and
  `copyto.c`'s `CopyAttributeOutText` and `CopyAttributeOutCSV` are rewritten in C++
  line for line: the corners (`\.` placement, a CSV quote inside an unquoted value, a
  backslash before a line's end) are the surface. Values convert with `parse_value` and
  print with `format`, the same as a cast from and to text.
- **Binary values** use the protocol's codecs. msqld's `binary.cpp` moves into the
  engine (`lib/binary_codec.cpp`), so COPY BINARY and the protocol share one
  implementation.
- **Files.**
  - `COPY ... FROM/TO 'file'` works only in a Database opened with
    `Options::server_files`. The embedded msql sets it: the process is the user.
  - msqld does not set it, so the server's files are refused with PostgreSQL's 42501 and
    its hint. A role model does not exist yet.
  - `PROGRAM` is refused everywhere (0A000): a server running a client's shell command
    is not wanted.
- **Encoding.** The engine is UTF-8 only. `ENCODING 'UTF8'` (any of its spellings) is
  accepted; another name is 0A000.
- **CONTEXT.** COPY's errors carry PostgreSQL's CONTEXT (`COPY t, line 3, column b:
  "x"`; `COPY t, line 3` for a row's error) through `sql_error_context`.
- **The session.** COPY is a statement of its own: its own transaction when none is
  open, part of the open one otherwise, as PostgreSQL's.

## 5. Testing

- pgdiff (psql on both sides; psql serves the stream):
  - `tests/pgdiff/inputs/copy_text.sql`, `copy_csv.sql` and `copy_binary.sql` for the
    formats' corners, options and errors;
  - PostgreSQL's `copy2.sql`, `copydml.sql` and `copyselect.sql`, with their file and
    PROGRAM statements dropped (they need a superuser), as pgdiff does with `--safe`;
  - pgdiff's splitter keeps a COPY FROM stdin's data lines, up to `\.`, in its unit.
- `regress_setup.py` loads the regression tables with COPY, as `test_setup.sql` does.
- msqld's Python tests drive CopyIn and CopyOut directly: CopyFail, a message of another
  type in the middle, the session after an error, the extended protocol's COPY, and a
  stream larger than the 64 KiB output buffer.
- The drivers: psycopg's `copy()` and asyncpg's binary `copy_records_to_table` in the
  V4 matrix, where the clients are installed.
- Costs: COPY FROM of 100 000 rows (text and binary) against `INSERT ... SELECT` of the
  same rows, and COPY TO against a SELECT of them, in callgrind instructions in
  `benchmarks/sql_bench`.

## 6. Stages

- **C1. The statement and COPY TO.** Done 2026-12-11.
  - The grammar takes both syntaxes. `lib/copy.cpp` holds `ProcessCopyOptions` with
    define.c's `defGet*`, their errors and positions, and copyto.c's text and CSV
    writers.
  - `bind_copy` makes DoCopy's and BeginCopyTo's checks in their order: PROGRAM with
    STDIN/STDOUT, WHERE with COPY TO, the files and programs (42501), the relation (a
    view: 42809 and its hint), the options, the columns, FORCE_QUOTE's columns.
  - COPY TO runs a prepared statement: a table's `SELECT` of its columns, or the query
    (a DML statement needs RETURNING). Its rows go out as text, CSV or json, with
    `HEADER` and `FORCE_ARRAY`, in chunks of 64 KiB.
  - msqld sends CopyOutResponse, CopyData and CopyDone in the simple and extended
    protocols. msql prints the data in both modes.
  - Tests: `tests/pgdiff/inputs/copy_to.sql` (66 of 66 equal) and msqld's `copy` test
    (a 5 000-row stream, json's one column, the extended protocol, the refusals).
- **C2. COPY FROM.** Done 2026-12-11.
  - `CopyReader` (`lib/copy.cpp`) ports `CopyReadLineText` (the newline style fixed by
    the first line, `\.` and its errors, CSV's quoted newlines) and
    `CopyReadAttributesText` / `CopyReadAttributesCSV` (escapes, octal and hex bytes
    checked as UTF-8, the null string, the DEFAULT marker) over a stream of chunks that
    may cut lines anywhere.
  - `run_copy_from` is `CopyFrom` and `NextCopyFrom`: HEADER (lines skipped, MATCH's
    names), FORCE_NOT_NULL and FORCE_NULL (their columns among the COPY's: 42P10),
    DEFAULT, the columns not copied with their defaults, WHERE, `check_row`, then
    `insert_rows`. A value converts as a column's input function (varchar(n)'s
    overlong value an error). ON_ERROR ignore and set_null with REJECT_LIMIT,
    LOG_VERBOSITY's notices. Errors carry `CopyFromErrorCallback`'s CONTEXT (the
    column's value, its null input, or the line, cut at 100 bytes); `with_context`
    adds a CONTEXT line to an error.
  - msqld: CopyInResponse, then CopyData until CopyDone; CopyFail is 57014, another
    message 08P01; Flush and Sync are ignored inside the COPY (the extended protocol's
    batch Sync), and the main loop drops CopyData left after an error. A notice carries
    a CONTEXT ('W').
  - msql: a COPY FROM STDIN's data are the source's next lines up to `\.` (a script's, the
    terminal's with psql's prompt, stdin for -c), all read even when the COPY fails.
    `\copy` with the client's files, stdin, stdout, pstdin and pstdout; PROGRAM
    refused. COPY TO STDOUT's tag is not printed, as psql's.
  - pgdiff's splitter keeps the data lines with their COPY.
  - Tests: `tests/pgdiff/inputs/copy_from.sql` (40 of 40 equal), msqld's `copy` test
    (chunks that cut lines, CopyFail, a bad value's CONTEXT, a query inside a COPY, the
    extended protocol), `tests/msql/copy.sql` (against psql).
- **C3. Binary.** Done 2026-12-11.
  - msqld's codecs are the engine's now: `include/memoria/sql/binary_codec.hpp` and
    `lib/binary_codec.cpp` (`to_binary`, `from_binary`, `result_oid`, `BeReader`,
    `put_be`), without pgwire (which needs OpenSSL); msqld calls them as before.
  - COPY TO writes copyto.c's stream: the signature, flags 0, no header extension, a
    tuple each (its count, then each value's length and bytes, −1 for NULL), the trailer
    −1. A type with no binary form here is 42883 `no binary output function available
    for type`.
  - COPY FROM is `ReceiveCopyBinaryHeader`, `CopyFromBinaryOneRow` and
    `CopyReadBinaryAttribute` with their errors: the signature, the flags (WITH OIDS,
    critical bits), the extension's length, `row field count is n, expected m`,
    `unexpected EOF in COPY data`, `invalid field size`, `received copy data after EOF
    marker`; a fixed-size type's bytes too few (08P01 `insufficient data left in
    message`) or too many (22P03 `incorrect binary data format`). A value is read as the
    column's type and assigned (varchar(n)'s overlong value an error). The CONTEXT is
    the binary format's: `COPY t, line n, column c`, no value.
  - msqld's CopyIn/CopyOutResponse carry format 1 and each column's 1.
  - Tests: `tests/pgdiff/inputs/copy_binary.sql` (53 of 53: a round trip of 21 types
    through `\copy`, files cut and changed by `\!`, the options binary refuses);
    msql_remote_test.py `copy_binary_as_postgresql` (msqld's bytes for 24 types are
    PostgreSQL's byte for byte, and PostgreSQL's file loads into msqld as into
    PostgreSQL); msqld's `copy` test (format codes, a stream in 3-byte chunks, a cut
    stream's CONTEXT).
  - What the byte comparison found (F76–F78): a UNION of oid and an integer was int8
    (PostgreSQL's select_common_type: oid); a whole-row reference in a USING join lost
    the USING columns, and on an outer join's nullable side was a row of NULLs, not NULL.
    pgdiff now runs psql in an empty directory of its own per server.
- **C4. Files, the regression files, the APIs.** `Options::server_files`, PROGRAM
  refused. copy2.sql, copydml.sql and copyselect.sql through pgdiff. regress_setup.py on
  COPY. The C API and the packages' wrappers. Done 2026-12-11:
  - Files: `Database::allow_server_files(true)` (the embedded msql sets it) opens the
    file when the statement runs, as BeginCopyFrom/BeginCopyTo, with their errors:
    42602 a relative path for TO, 58P01 / 42501 / 58030 an open's failure (the hint
    "You may want a client-side facility such as psql's \copy" for ENOENT and EACCES),
    42809 a directory; TO's file is made with umask 022. msql_remote_test.py
    `copy_files_as_postgresql`: the embedded msql's output and files are psql's
    against PostgreSQL's superuser, byte for byte, in text, CSV and binary.
  - PostgreSQL's copy2.sql, copydml.sql, copyselect.sql and copy.sql (V3's way,
    `--safe`): 313 + 59 + 36 + 192 units, at first 115/3/9/116 equal, after the fixes
    below 159/3/9/131. What differs is a cascade of what the engine has not: serial
    (F26: copy2's table x, copyselect's test1), functions, triggers and rules (F26),
    domains, row security, roles, partitions, and ENCODING 'sql_ascii' (UTF-8 only,
    section 4). COPY's own output matched wherever its table existed.
  - What they found: COPY FREEZE's rule was not checked (now as copyfrom.c: the table
    created or truncated in the current subtransaction, the numbers kept apart as
    rd_createSubid and rd_newRelfilelocatorSubid, a RELEASE's moved to the parent, a
    ROLLBACK TO's dropped; the error after CopyInResponse, the data read and dropped);
    a default too long for its column failed CREATE TABLE and every COPY (PostgreSQL
    checks a default's type at CREATE and its modifier when used; COPY prepares the
    defaults of the columns not copied, and all with the DEFAULT option); a quoted or
    parenthesized date (`'2022-07-04'` in a data line) was refused (ParseDateTime's
    punctuation is a separator); `CREATE TABLE t (LIKE s ...)` (F79) and `TABLE name`
    were not parsed. tests/pgdiff/inputs/copy_more.sql (43 of 43) and create_like.sql
    (25 of 25) keep them.
  - LIKE is written out (columns, NOT NULL, and with INCLUDING DEFAULTS, CONSTRAINTS,
    INDEXES or ALL the defaults, the CHECKs with their names, the keys with new names)
    and parsed again, so the table's SQL, what a load reads, stands without the source.
  - regress_setup.py loads test_setup.sql's tables by COPY FROM stdin with their data
    files inline; V3's results are the same as with the INSERTs.
  - COPY TO pushes one chunk a row (F80): the protocol's CopyData is a row, and psycopg's
    `rows()` split msqld's 64 KiB chunks wrongly. A header line and json's brackets are
    a chunk each; binary's header goes with the first row, its trailer alone.
  - The C API: `msql_copy_direction`, `msql_copy_binary`, `msql_copy_streams` (two C
    callbacks, an error with a message ends the COPY with 57014; notices' field 'W').
    Python: psycopg's `cursor.copy()` (`write`, `write_row`, iteration, `read`,
    `rows`, `read_row`; params bound client-side as psycopg's; the data written is
    sent at the block's end, the engine reading it then) and psycopg2's
    `copy_expert(sql, file)`, streaming. Node: `db.copyFrom(sql, source)` (a string,
    a Buffer, an iterable of them) and `db.copyTo(sql[, sink])`, synchronous;
    node-postgres has no COPY of its own (pg-copy-streams). Java: pgjdbc's
    `CopyManager` (`copyIn` from an InputStream or a Reader, `copyOut` to an
    OutputStream or a Writer) by `JdbcConnection.getCopyAPI()` or `new
    CopyManager(conn)`. A stream's exception is the 57014 error's cause (Python
    `__cause__`, Node `cause`; Java's IOException is thrown as it is, as pgjdbc's).
  - Tests: tests/capi "COPY FROM STDIN and TO STDOUT through callbacks"; the packages'
    tests (tests/bindings) run COPY embedded and through psycopg and pgjdbc against
    msqld and PostgreSQL, the outputs the same.
- **C5. Costs.** The counts of section 5, recorded here. Done 2026-12-11.
  - Probes in `benchmarks/sql_bench` (`build/release`, callgrind
    `--toggle-collect=*q_run*`, 100 000 rows of a(id int, g int, v float8, s text)):
    `copy-from` and `copy-from-binary` load a's rows (2.4 MB of text, 4.2 MB binary,
    made before q_run, 64 KiB chunks) into k, a's columns without keys;
    `insert-select` loads the same rows by INSERT ... SELECT; `copy-to` and
    `copy-to-binary` write a's rows to a counting sink; `select-all` steps them.

    | probe | first | after | per row | to its baseline |
    |---|---:|---:|---:|---:|
    | `copy-from` | 930,744,247 | 799,913,225 | 7,999 | 1.26 × insert-select |
    | `copy-from-binary` | 673,828,273 | 673,828,321 | 6,738 | 1.06 × |
    | `insert-select` | 635,575,884 | | 6,356 | |
    | `copy-to` | 408,018,325 | 395,012,466 | 3,950 | 1.95 × select-all |
    | `copy-to-binary` | 299,012,011 | 299,007,569 | 2,990 | 1.48 × |
    | `select-all` | 202,451,477 | | 2,024 | |

  - What changed between the columns: CopyReader's `read_line` and `split` copy a run
    of plain bytes at once (they appended a character at a time, `ensure` called per
    character), a line's fields are one vector (were three, two of them
    `vector<bool>`), `verify_utf8` passes ASCII eight bytes at a time (text COPY FROM
    -14%); float8's output read to_chars' exponent with `atoi` of a new string, now
    `from_chars` (COPY TO -3.2%; every float8 printed).
  - What is left is the work itself: a COPY FROM row is parsed from text (`parse_value`,
    `strtod` for float8) and goes through the same `insert_rows` and `append_rows` as
    INSERT's (372 M of the 800 M are the store's); COPY TO formats each value as
    SELECT's client would (float8's shortest digits are a third of it). The binary
    format is the cheaper both ways, as in PostgreSQL.

## 7. Limits

- COPY FROM keeps its rows in memory until the statement ends, as INSERT ... SELECT
  does. A load larger than memory is split by the client into several COPYs (pg_dump's
  tables are one COPY each). A spilling insert is the server's later work, together
  with parallelism.
- COPY TO runs its query to the end before its first row goes out (Q-R21): its memory
  and the first row's latency are the result's, as a SELECT's. Streaming a plan's rows
  is the executor's later work.
- The only encoding is UTF-8 (section 4).
- Without roles, the server's files are all-or-nothing per Database.
