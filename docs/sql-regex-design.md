# PostgreSQL's regular expressions (F65)

Status: accepted, 2026-12-11; R1–R4 done 2026-12-11 (section 5). Finding F65 of
docs/sql-testing-plan.md.

## 1. The problem

`~`, `~*`, `!~` and `!~*` match with std::regex's ECMAScript grammar, an approximation of
PostgreSQL's ARE. The differences are real:
- ARE's longest-leftmost rules for the whole match: a match's length is decided by the
  regex's first quantifier's greediness, not by the first alternative that matches;
- its escapes: `\m`, `\M`, `\y`, `\Y`, `\A`, `\Z`, constraint escapes, `\<`, `\>`;
- bracket expressions: `[[:<:]]`, collating elements, equivalence classes;
- the embedded options `(?i)`, the director `***=`, `***:`;
- back-references inside the ARE engine's own rules;
- its errors: "invalid regular expression: ..." with REG_* messages.

PostgreSQL's functions are missing:
- `regexp_match`, `regexp_matches` (a set), `regexp_replace`;
- `regexp_split_to_table`, `regexp_split_to_array`;
- `regexp_like`, `regexp_count`, `regexp_instr`, `regexp_substr`;
- `SIMILAR TO`, `substring(x FROM pattern)`, `substring(x SIMILAR pattern ESCAPE e)`.

Their flags (`g`, `i`, `c`, `n`, `m`, `p`, `w`, `s`, `t`, `x`, `b`, `e`, `q`) are missing too.

## 2. The decision: PostgreSQL's engine, ported

An engine written anew would differ in the corners, and the corners are the point of
F65. PostgreSQL's own engine is Henry Spencer's, from Tcl 8.4. Its sources are
`src/backend/regex`: about 14 500 lines of C, under Spencer's, Tcl's and PostgreSQL's
licenses, all permissive (credit kept in the files' headers and in NOTICE).

The port follows `pg_numeric.inc` (docs/sql-numeric-design.md, N2):
- the sources are kept as PostgreSQL has them, compiled as C++ in one translation unit
  (`dsl-engine/sql/lib/pg_regex/`);
- a shim stands in for `postgres.h` and for the code the files take from the server.

What the shim gives:
- **Characters.** `chr` / `pg_wchar` is `char32_t`. The text is decoded from UTF-8 into
  a buffer before compiling and before matching, as PostgreSQL's `pg_mb2wchar_with_len`
  does. Offsets in the result are code points, mapped back to bytes for substrings.
- **Memory.** `MALLOC`, `REALLOC` and `FREE` are `malloc`, `realloc` and `free`; the
  engine frees what it allocates.
- **Interrupts.** `CHECK_FOR_INTERRUPTS` and `INTERRUPTS_PENDING_CONDITION` poll the
  running statement's interrupt (docs/sql-interrupt.md) through a thread-local hook. A
  cancelled match is the statement's 57014.
- **Locale.** `regc_pg_locale.c`'s strategy is `ctype_is_c`, the C locale:
  - classes and case folding are ASCII's, and a character above 127 is in no class;
  - this is the engine's collation ("C", `pg_database.datcollate`) and the oracle's
    (pgdiff's `initdb --locale=C`).

  A collation with Unicode classes (ICU, PostgreSQL's builtin `C.UTF-8`) comes with
  collations.
- **Errors.** `pg_regerror`'s messages, as `invalid regular expression: %s` (2201B), and
  the engine's own `regex` errors (54000 "regular expression is too complex",
  "invalid regular expression: out of memory").

## 3. The functions: regexp.c, ported

PostgreSQL's `src/backend/utils/adt/regexp.c` (about 2 000 lines) holds:
- the compiled-regex cache: `RE_compile_and_cache`, which keeps the 32 most recently used
  regexes by their text, flags and collation;
- the flags' parser, `parse_re_flags`;
- `setup_regexp_matches`, which every function uses;
- `similar_escape`'s translation of SIMILAR TO into ARE;
- the functions themselves.

The port keeps its logic and replaces the server's types with the engine's:
- `text` → `std::string_view`;
- arrays → the engine's `text[]` values;
- SRFs (`regexp_matches`, `regexp_split_to_table`) → the engine's set-returning
  functions (docs/sql-pg-compat-design.md, P-c).

The binder binds:

| SQL | PostgreSQL's function |
|---|---|
| `a ~ p`, `a ~* p`, `a !~ p`, `a !~* p` | `textregexeq`, `texticregexeq`, `textregexne`, `texticregexne` |
| `a SIMILAR TO p [ESCAPE e]` | `a ~ similar_to_escape(p, e)` |
| `substring(a FROM p)` | `textregexsubstr` |
| `substring(a SIMILAR p ESCAPE e)` | `textregexsubstr(a, similar_to_escape(p, e))` |
| `regexp_match(a, p [, flags])` | `regexp_match`: text[] |
| `regexp_matches(a, p [, flags])` | `regexp_matches`: setof text[] |
| `regexp_replace(a, p, r [, start [, n]] [, flags])` | `textregexreplace*` |
| `regexp_split_to_table(a, p [, flags])`, `regexp_split_to_array(...)` | as named |
| `regexp_like`, `regexp_count`, `regexp_instr`, `regexp_substr` | as named |

Datalog's `match` functor stays std::regex's ECMAScript: Soufflé's (V7) is that.

## 4. Laws and tests

- **The engine's own corpus.** PostgreSQL's `src/test/modules/test_regex`: 1 786 lines of
  `test_regex(pattern, string, flags)`, taken from Tcl's `reg.test`. Its expected output
  (`test_regex.out`) is the law. The engine gets `test_regex` as a function of the test
  build only (a C++ test reads the file's calls and their expected rows). It is not SQL's.
- **The SQL surface.** `src/test/regress/sql/regex.sql` through pgdiff, and
  `tests/pgdiff/inputs/regexp_functions.sql` for the functions' flags, positions, NULLs and
  errors.
- **Costs.** `~` on a probe of 100 000 rows (a literal prefix, a class, an alternation)
  under callgrind, before (std::regex) and after.

## 5. Stages

- **R1. The engine.** Done 2026-12-11.
  - The sources unchanged in `lib/pg_regex/`, each compiled by its own `lib/pg_reg*.cpp`
    with `-I lib/pg_regex`, `-fpermissive` (C's `void*` conversions) and `-w`.
  - The stand-ins `postgres.h`, `miscadmin.h`, `mb/pg_wchar.h`, `utils/pg_locale.h`
    (and empty ones) give exactly what the sources use.
  - `pg_regex_raw.hpp` is the interface without PostgreSQL's macros. `pg_regex.hpp` is
    the engine's: the cache of 32, errors, `matches()`.
  - The interrupt (polled every 256 `INTERRUPT`s) ends the operation through
    `stack_is_too_deep()` and is reported as 57014.
  - `tests/unit/sql_regex_test.cpp`: all 669 test_regex cases equal the expected output;
    a `statement_timeout` ends `^(aa+)\1+$` on 40 009 characters.
  - Still std::regex after R2: only Datalog's `match` (Soufflé's, kept).
- **R2. The functions.** Done 2026-12-11.
  - `pg_regex.cpp` holds regexp.c's `parse_re_flags`, `setup_regexp_matches`, the match
    and split results, and varlena.c's `replace_text_regexp`, over code points with byte
    offsets made on the first need.
  - The binder binds `regexp_match`, `regexp_replace` (its 4th argument an int: a start;
    text or an unknown literal: flags, PostgreSQL's choice), `regexp_split_to_array`,
    `regexp_like`, `regexp_count`, `regexp_instr` and `regexp_substr`.
  - `regexp_split_to_table` is `unnest(regexp_split_to_array(...))`, in the select list and
    in FROM. `regexp_matches` is a set-returning function of its own kind
    (`SrfCall::Kind::regexp_matches`), a `text[]` a row.
  - The functions evaluate their own arguments (up to 7), so the strict path's array of
    six stays as it is.
  - jsonpath's `like_regex` is on the port, with `jspConvertRegexFlags`'s flags, and its
    pattern is compiled when the jsonpath is parsed.
  - `tests/pgdiff/inputs/regexp_functions.sql`: 45 of 45 equal.
- **R3. SIMILAR TO and substring.** Done 2026-12-11.
  - The grammar's `a [NOT] SIMILAR TO p [ESCAPE e]` is lowered as gram.y's
    `a ~ similar_to_escape(p[, e])` (`!~` negated); SIMILAR is a reserved word, a column's
    label still.
  - `similar_to_are` is regexp.c's `similar_escape_internal` (a multibyte escape too),
    with its errors (22025 a longer escape, 2200C a third `"` separator).
  - `similar_to_escape(p[, e])` strict; the old `similar_escape(p, e)` takes a NULL escape
    as the default.
  - `substring(s, p)` with a text (or unknown) `p` is `textregexsubstr`: the first
    parenthesized subexpression's match, or the whole's. `substring(s FROM p FOR e)` and
    `substring(s SIMILAR p ESCAPE e)` are `substring(s, similar_to_escape(p, e))`, as
    pg_proc's SQL function.
  - `tests/pgdiff/inputs/similar_to.sql`: 18 of 18 equal.
- **R4. regex.sql and the costs.** Done 2026-12-11.
  - `tests/pgdiff/inputs/regex.sql` is PostgreSQL 19.0's regress file, less its EXPLAINs
    of pg_proc's prefix scans (the planner's): 95 of 95 equal.
  - kb/embedded-sql.md no longer lists the regular expressions as a gap.
  - The costs: `benchmarks/sql_bench` `regex-prefix`, `regex-class`, `regex-alt`, 100 000
    rows (`'row' || n`), callgrind's instructions in `q_run`, build/release, before
    (7add80ca6, std::regex's ECMAScript) and after:

    | query | std::regex | the port | per row |
    |---|---|---|---|
    | `s ~ '^row9'` | 507.8 M | 431.7 M | 5 078 → 4 317 |
    | `s ~ '[0-9]{3}7$'` | 583.3 M | 569.1 M | 5 833 → 5 691 |
    | `s ~ 'row(12\|345\|9999)'` | 649.2 M | 903.3 M | 6 492 → 9 033 |
    | `s LIKE 'row9%'` (for scale) | 153.0 M | 153.0 M | 1 530 |

  - The first count of the port was 3 837.5 M for the prefix: C++26 zeroes the
    uninitialized locals (P2795), and pg_regexec's `struct vars` and DFAs cost four
    memsets of kilobytes a match. The port's TUs are compiled with
    `-ftrivial-auto-var-init=uninitialized`, C's semantics (the sources write before they
    read).
  - The alternation is the engine's own cost: its DFA outgrows the small one on the
    stack and is allocated each match (malloc and free about a fifth of it), the DFA's
    states are built lazily (`miss`, `getvacant`), as in PostgreSQL. An arena for the
    match's allocations is the next step if it matters.
