# Functions

> **Status: v0, written in Part 4**, with its decisions accepted on 2026-12-26 (the table at the end).
> `tests/expressions/numeric_functions.test`, `text.test` and `null.test` and
> `tests/sql/aggregates.test` pin down what is described here.

Functions are called by name, in any letter case: `lower(name)`, `ROUND(price, 2)`. Unless this
page says otherwise, a function is **strict**: if any argument is `NULL`, the result is `NULL` and
the function doesn't look at its other arguments. An argument of the wrong type is a type error
that names the function, such as "`abs` needs a number, not TEXT"; a wrong number of arguments is
one too ("`replace` takes 3 arguments, not 2"). [Types and values](types.md) describes the types
and how numbers convert.

## Numbers

| Function | Result |
|---|---|
| `abs(x)` | The absolute value, of the type of `x`. The smallest value of an integer type has no absolute value in that type: `abs(-9223372036854775808)` is an error. |
| `ceil(x)`, `ceiling(x)` | The smallest whole number not below `x`. For `DECIMAL(p, s)` the result is `DECIMAL(p - s + 1, 0)` (one more digit, for 9.5 → 10); other types keep their type. |
| `floor(x)` | The largest whole number not above `x`, typed like `ceil`. |
| `round(x)`, `round(x, d)` | `x` rounded half away from zero to `d` digits after the point (0 if not given); a negative `d` rounds to tens, hundreds, …: `round(1234.5, -2)` is 1200. `d` must be a constant integer. For `DECIMAL(p, s)` with `d < s` the result is `DECIMAL(p - s + max(d, 0) + 1, max(d, 0))`, otherwise the type of `x`. A `REAL` or `DOUBLE` rounds the number its shortest text names, so `round(2.675e0, 2)` is 2.68, not 2.67. |
| `sqrt(x)` | The square root, as `DOUBLE`; a negative `x` is an error. |
| `power(x, y)` | `x` to the power `y`, as `DOUBLE`, like the `**` operator. |
| `mod(x, y)` | The remainder of two integers, like `%`: the sign of `x`, and `mod(x, 0)` is an error. |

## Text and blobs

Text functions work on characters (Unicode code points), not bytes.

| Function | Result |
|---|---|
| `length(x)` | The number of characters of a text, or of bytes of a blob (`BIGINT`). |
| `char_length(x)`, `character_length(x)` | The number of characters of a text. |
| `octet_length(x)` | The number of bytes of a text or blob. |
| `lower(x)`, `upper(x)` | `x` with its ASCII letters changed; other characters stay as they are (`upper('straße')` is `'STRAßE'`). |
| `substr(x, start)`, `substr(x, start, length)`, `substring(…)` | The characters (or a blob's bytes) at positions `start` to `start + length - 1`, counting from 1, that exist: `substr('hello', 2, 3)` is `'ell'`, `substr('hello', 0, 2)` is `'h'`, `substr('hello', 10)` is `''`. Without `length`, everything from `start` on. A negative `length` is an error. |
| `trim(x)`, `ltrim(x)`, `rtrim(x)` | `x` without the spaces at both ends, the start, or the end. |
| `trim(x, chars)`, `ltrim(x, chars)`, `rtrim(x, chars)` | `x` without any of the characters of `chars` at those ends: `trim('xxhixx', 'x')` is `'hi'`. |
| `replace(x, from, to)` | `x` with every occurrence of `from` (left to right, not overlapping) replaced by `to`; an empty `from` changes nothing. |
| `instr(x, y)` | The position (from 1, in characters) of the first `y` in `x`; 0 if there is none, 1 if `y` is empty. |

## NULL and types

These are not strict.

| Function | Result |
|---|---|
| `coalesce(a, b, …)` | The first argument that isn't `NULL`, or `NULL`. The arguments must share a type, which the result has: `coalesce(1, 2.5)` is a `DECIMAL`. Arguments after the first non-NULL one aren't evaluated. |
| `nullif(a, b)` | `NULL` if `a = b`, otherwise `a`; the type of `a`. |
| `typeof(x)` | The type of `x` as text, without evaluating `x`: `typeof(1 / 0)` is `'BIGINT'`, `typeof(NULL)` is `'NULL'`. |

## Aggregates

Aggregates compute one value from many rows: from the whole input, or from each group of
`GROUP BY`. They skip `NULL`s (except `count(*)`), and with `DISTINCT` (`count(DISTINCT x)`,
`sum(DISTINCT x)`, …) each distinct value counts once.

| Aggregate | Result |
|---|---|
| `count(*)` | The number of rows, as `BIGINT`. |
| `count(x)` | The number of rows where `x` isn't `NULL`. |
| `sum(x)` | The sum of numbers: `BIGINT` for integers (an overflow is an error), `DECIMAL(18, s)` for `DECIMAL(p, s)`, `DOUBLE` for `REAL` and `DOUBLE`. `NULL` when there are no values. |
| `avg(x)` | The average: `DECIMAL(18, max(s, 6))` for `DECIMAL(p, s)`, rounded half away from zero, otherwise `DOUBLE`. `NULL` when there are no values. |
| `min(x)`, `max(x)` | The smallest or largest value, in the order `ORDER BY` uses, of the type of `x`. |

Sums and averages of `REAL` and `DOUBLE` use compensated (Kahan–Babuška–Neumaier) summation, which
keeps them accurate when terms cancel: the `sum` of 1e16, 1 and -1e16 is 1.

Without `GROUP BY`, an aggregate query gives exactly one row, even for no input rows: `count` is
then 0 and the others `NULL`.

## Later decisions

Reviewed and accepted on 2026-12-26.

Made while building Part 4.

| Decision | Alternatives | Why |
|---|---|---|
| `lower` and `upper` change ASCII letters only | Full Unicode case mapping | What SQLite does without ICU; real case mapping needs Unicode tables (and depends on language), which can come with collations |
| `substr` follows the SQL standard for starts below 1 (`substr('hello', 0, 2)` is `'h'`) and rejects negative lengths | SQLite's rules (a negative start counts from the end) | The standard's rule is one clear formula; counting from the end can be a separate function |
| `round(x, d)` needs a constant `d` | Any expression | The result's type depends on `d` (`round(x, 2)` of a `DECIMAL(10, 4)` is a `DECIMAL(9, 2)`), and types are fixed before rows are read |
| `round` of a `REAL` or `DOUBLE` rounds the number its shortest text names (2.675 → 2.68) | Round the binary value (2.675 → 2.67, as C does) | What people see is what gets rounded |
| `trim(x, chars)` removes any of the characters of `chars` | Remove the whole string `chars` | SQLite's and PostgreSQL's meaning |
| `length` counts characters of text and bytes of blobs; `char_length` only takes text | `length` counts bytes | People mean characters, and blobs have no characters |
| `avg` of a `DECIMAL(p, s)` is `DECIMAL(18, max(s, 6))`; `sum` is `DECIMAL(18, s)`; `avg` of integers is `DOUBLE` | Always `DOUBLE` | Exact sums and averages of exact numbers |
| `coalesce` needs at least one argument, all of one type | SQLite's at least two, of any types | Typing stays strict; one argument is harmless |
