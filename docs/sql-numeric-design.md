# SQL numeric of PostgreSQL's range (J0)

Status: accepted 2026-12-11 (the user: «начинай J0»; the details decided under the standing
instruction to choose by PostgreSQL's behaviour); done 2026-12-11 (J0.1–J0.3, section 4). Stage J0 of the JSON series
(`docs/sql-json-design.md`, to follow): jsonb's numbers are numerics, and `numeric` itself is
F48 of docs/sql-testing-plan.md (numeric past 38 significant digits, `NaN`, `±Infinity`).

## 1. What PostgreSQL has, and we do not

Our `Numeric` (dsl-engine/sql/include/memoria/sql/numeric.hpp) is a 128-bit coefficient and a
scale 0..38: 38 significant digits, a result past them is 22003. PostgreSQL's numeric:

- **Range.** Up to 131,072 digits before the point (a weight of 32,767 base-10000 digits) and
  16,383 after (the display scale). A result past them: 22003 "value overflows numeric format".
- **Special values.** `NaN`, `Infinity`, `-Infinity` (spelled also `inf`, `+inf`, any case).
  Order: `-Infinity` < every number < `Infinity` < `NaN`; `NaN = NaN` is true (unlike float's
  IEEE rule, the same as PostgreSQL's float order). Arithmetic: PostgreSQL's table
  (`Infinity - Infinity` is `NaN`, `0 * Infinity` is `NaN`, `1 / 0` is 22012, `Infinity / 0`
  is 22012, `ln(-Infinity)` an error, ...). A cast of a special value to an integer is 22003
  ("cannot convert infinity to integer", "cannot convert NaN to integer").
- **Type modifiers.** `numeric(p, s)`: 1 ≤ p ≤ 1000, -1000 ≤ s ≤ 1000 (a negative scale and a
  scale above the precision are allowed since PostgreSQL 15). `NaN` fits any; an infinity
  fits none (22003).
- **Input.** Decimal with an exponent, `_` between digits, integers in `0x`, `0o`, `0b`.
- **Exact digits of every function.** `/` and the transcendental functions (`sqrt`, `exp`,
  `ln`, `log`, `power`) choose their result's scale (`select_div_scale`, at least 16
  significant digits) and compute the digits exactly to it. Ours computes them in binary128
  (33 digits, review Q-R6): right within those, wrong past them.

## 2. Decisions

**N1. One value type, two forms.** `Numeric` keeps its 128-bit form for a value of at most 38
significant digits and scale 0..38 (the common case, no allocation, today's code paths), and
gains a **long form**: PostgreSQL's `NumericVar` (sign, weight, display scale, base-10000
digits) in bytes the value points to. And three special values. A kind byte tells them apart.

- Canonical form (a law): a finite value that fits the short form is short. Then equal values
  of one form compare and hash by the short path, and a long and a short value are equal only
  when they denote the same number (1 and 1.000…0 with 50 zeros: the scale differs, the value
  does not).
- The long form's bytes live where a text's do: in a `TextPool` (the expression's or the
  row's), in a row's extension, in a key. `Numeric` stays a trivially copyable view, as
  `Value::s` is.
- Functions that can make a long result take the pool (`Expected<Numeric> add(a, b, pool)`).

**N2. PostgreSQL's arithmetic, ported.** The long form's operations are PostgreSQL's
`numeric.c` algorithms (`add_var`, `sub_var`, `mul_var`, `div_var`, `mod_var`, `sqrt_var`,
`exp_var`, `ln_var`, `log_var`, `power_var`, `power_var_int`, `round_var`, `trunc_var`,
`select_div_scale`, `gcd_var`, `ceil_var`, `floor_var`, the text conversions), ported to C++
in `dsl-engine/sql/lib/pg_numeric.{hpp,cpp}` with errors as `Expected` and PostgreSQL's
SQLSTATEs. The digits are then PostgreSQL's by construction, not by approximation.

- License: the PostgreSQL License (permissive, BSD-like). The file keeps PostgreSQL's
  copyright notice; NOTICE names it.
- The short form keeps its fast paths for `+ - * compare hash` where 128 bits suffice; the
  others (`/`, the transcendental functions, a short result that overflows) go through the
  long form. A law test checks that the fast paths equal the long form on random operands.
- Q-R6's binary128 path is removed: `sqrt`, `exp`, `ln`, `power` are PostgreSQL's.

**N3. Special values everywhere a numeric goes**: input and output (`NaN`, `Infinity`,
`-Infinity`), order and hash, arithmetic and functions (PostgreSQL's rules, case by case
from its source), casts (to integers 22003; to floats their float values; from floats NaN and
infinities as themselves), the type modifiers, aggregates (`sum` of an infinity and its
opposite is `NaN`, as PostgreSQL's), the wire (binary sign codes `0xC000` NaN, `0xD000`
Infinity, `0xF000` -Infinity).

**N4. Storage.**

| Place | Short | Long and special |
|---|---|---|
| dense row (`dense_row.cpp`) | 3 words, as now | the third word's high byte is the kind; a long value's extension is the header word (sign, weight, display scale, digit count) and the digits, padded to a word |
| intermediate rows (`rows.cpp`) | 3 cells | the kind in the scale cell; the long bytes as a string cell |
| arrays (`array.cpp`) | 20 bytes | a kind byte, then the long bytes with their length |
| keys (`dense_key.cpp`) | an order-preserving encoding for every numeric (below) | |

The key encoding changes for all numerics (today's is the short form's integer and fraction):

- a class byte: `-Infinity` < negative < zero < positive < `Infinity` < `NaN`;
- a finite non-zero value: its decimal exponent as a key integer, then its significant decimal
  digits in pairs (base 100, each pair + 1, so 0 terminates), the whole complemented for a
  negative value;
- equal values have equal keys whatever their scale (1.0 and 1.00), as today; the order of
  keys is the order of values (a law, on random values and the edges).

These are changes of the stored formats: no contract yet (docs on the user's decision
2026-12-10), the tables' format is the engine's.

**N5. Text.** `numeric_in` and `numeric_out` ported (N2): no exponent on output, the display
scale's digits; casts to and from text, floats (float to numeric: `DBL_DIG` and `FLT_DIG`
significant digits, as now) and integers.

**N6. Costs.** The short form's paths keep their cost but a kind test: `sql_bench`'s numeric
queries and a numeric probe, instructions before and after (build/release, callgrind).

Measured 2026-12-11, `sql_bench 100000 <query>` under `callgrind --toggle-collect=*q_run*`,
HEAD before J0 against J0 (instructions):

| query | before | after | |
|---|---|---|---|
| `numeric` (casts, `id::numeric * 1.5`, `sum`, `avg`, `>` per row) | 333,028,048 | 331,451,451 | −0.5% |
| `group` (no numeric) | 178,772,180 | 179,549,524 | +0.4% |
| `scan` (no numeric) | 97,566,636 | 98,574,741 | +1.0% |

- `add` is short-first: the kind tests after it, no scaling at equal scales (a sum's case):
  12.0 M instructions in `add` on `numeric` against 12.4 M before (28.8 M in the first cut,
  which scaled both operands by a 128-bit checked multiply).
- `mul` of 64-bit coefficients multiplies without the 128-bit overflow check.
- `Numeric`'s 32 bytes are all members (`reserved_`): a `Value`'s zeroed default is one
  32-byte store, not five (16 + 4 + 1 + 1 + 1).
- What remains on `scan` is `dense::decode`, ~10 instructions a row of four columns: its
  numeric branch is longer and its `Value`s are copied whole.

## 3. Laws (tests/unit/sql_numeric_test.cpp)

1. `parse(text(x)) == x` with the same display scale, for short, long and special values.
2. Canonical form: every result that fits the short form is short.
3. The fast paths equal the long form: `add sub mul compare hash` on random short operands,
   computed both ways.
4. `compare` is a total order (`NaN` greatest and equal to itself), `hash` agrees with it
   (equal values hash equal across forms and scales).
5. The key order is `compare`'s; equal values have equal keys.
6. Storage round trips: dense row, intermediate rows, arrays, keys, the wire (text and binary).
7. The digits are PostgreSQL's: PostgreSQL 19's `numeric.sql` and `numeric_big.sql` through
   `tests/pgdiff/pgdiff.py` (a D only where a difference is blessed), and the slt files'
   expectations regenerated by the PostgreSQL oracle.

## 4. Stages

- **J0.1** `pg_numeric` (the port), the long and special forms of `Numeric`, text, arithmetic
  and functions, the laws 1–4.
- **J0.2** storage, keys, arrays, the wire, the bindings; laws 5–6.
- **J0.3** the type modifiers' full range, aggregates, the regression files; law 7; costs.

J0.3 done 2026-12-11:
- `numeric(p, s)`: 1 <= p <= 1000, -1000 <= s <= 1000 (a negative scale rounds left of the
  point, a scale past the precision holds values below 10^(p-s)); the typmod is PostgreSQL's
  (`numeric_mod`, the scale's 11 bits signed); numerictypmodin's and anychar_typmodin's errors
  (22023); the overflow's DETAIL is PostgreSQL's (the port's `errdetail` is kept).
- A function's or an operator's result has no typmod: `sqrt(abs(x))` of a `numeric(20,10)`
  column is rounded when assigned to one.
- `scale`, `min_scale`, `trim_scale`, `factorial`, `log(numeric)`, `log10(numeric)`,
  `log(b, x)`, numeric `gcd` / `lcm`, `width_bucket` (numeric and float8); an untyped
  argument of `power` / `mod` beside a numeric is a numeric.
- `generate_series` refuses NaN and infinite bounds and steps; a step past numeric's range
  ends the series (PostgreSQL's NumericVar has no bound there).
- Aggregates' running sums are exact and unbounded (`accum_add`, `accum_add_square`, as
  do_numeric_accum: the square at twice the scale); `sum` checks its result.
- Integer literals as PostgreSQL 16's scanner: `0x`, `0o`, `0b`, underscores, int4 / int8 /
  numeric by size; "trailing junk after numeric literal" and "invalid hexadecimal integer".
- A cast of a constant fails with no position, as PostgreSQL's (made while planning).

Law 7, PostgreSQL 19's regression files through pgdiff (`--safe --setup`):
`numeric_big.sql` 552 of 552 statements equal; `numeric.sql` 935 of 1058 equal, 97 refused, 25
different. What is left is not numeric's: `to_char` / `to_number` (F31), `pg_lsn`,
`pg_input_is_valid` (F31), `COPY FROM stdin` (F58), an error's CONTEXT (F59: `log(numeric)` is
an SQL function in PostgreSQL), `SET LOCAL` (F60) and a table's storage parameters (F35).
