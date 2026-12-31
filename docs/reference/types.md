# Types and values

> **Status: v0, accepted on 2026-12-24**, with later decisions (accepted on 2026-12-26) at the end. Part 2
> stores values exactly as described here, and Part 4's binder and executor implement the rules for
> operators, conversions and NULL; `tests/expressions/` pins them down, one expression per line.
> The functions are in their own chapter, [Functions](functions.md).

Every value in MapSQL has a type, and MapSQL checks types strictly: it won't silently turn text into
a number or a number into text. When a conversion is needed, you write it with `CAST`.

## The types

| Type | Also written | Values | Stored in |
|---|---|---|---|
| `BOOLEAN` | `BOOL` | `TRUE` or `FALSE` | 1 byte |
| `SMALLINT` | | −32,768 to 32,767 | 2 bytes |
| `INTEGER` | `INT` | −2³¹ to 2³¹ − 1 | 4 bytes |
| `BIGINT` | | −2⁶³ to 2⁶³ − 1 | 8 bytes |
| `REAL` | | 32-bit IEEE 754 floating point | 4 bytes |
| `DOUBLE` | `FLOAT` | 64-bit IEEE 754 floating point | 8 bytes |
| `DECIMAL(p, s)` | `NUMERIC(p, s)` | exact numbers with `p` digits, `s` of them after the point | 8 bytes |
| `TEXT` | | UTF-8 text of any length | its bytes |
| `VARCHAR(n)` | | `TEXT` of at most `n` characters | its bytes |
| `BLOB` | | bytes | its bytes |
| `DATE` | | 0001-01-01 to 9999-12-31 | 4 bytes |
| `TIME` | | 00:00:00 to 23:59:59.999999 | 8 bytes |
| `TIMESTAMP` | | a date and a time of day, to the microsecond, without a time zone | 8 bytes |

- `DECIMAL(p, s)` needs 1 ≤ `p` ≤ 18 and 0 ≤ `s` ≤ `p`. `DECIMAL(p)` means `DECIMAL(p, 0)` and plain
  `DECIMAL` means `DECIMAL(18, 0)`. The value is stored as a 64-bit integer scaled by 10^`s`.
- `VARCHAR(n)` counts characters (Unicode code points), and 1 ≤ `n` ≤ 10,485,760. Storing a longer
  text is an error; MapSQL never truncates silently.
- `DATE` is stored as days since 1970-01-01, `TIME` as microseconds since midnight, and `TIMESTAMP`
  as microseconds since 1970-01-01 00:00:00.
- `REAL` and `DOUBLE` hold finite numbers only: an operation whose result would be infinite or not a
  number is an error. There is no negative zero: a result of −0.0 is 0.
- Type names are ordinary names, matched case-insensitively: `bigint`, `BigInt` and `BIGINT` are the
  same type.

## NULL

`NULL` means "no value". Every type can hold `NULL` unless a column is declared `NOT NULL`.

- Almost every operator gives `NULL` when an operand is `NULL`: `1 + NULL` and `NULL = NULL` are both
  `NULL`.
- Conditions use three-valued logic: `TRUE`, `FALSE` and `NULL` (unknown). `WHERE`, `HAVING`, `ON`
  and `CHECK` keep a row only when the condition is `TRUE`.

| `a` | `b` | `a AND b` | `a OR b` |
|---|---|---|---|
| TRUE | TRUE | TRUE | TRUE |
| TRUE | FALSE | FALSE | TRUE |
| TRUE | NULL | NULL | TRUE |
| FALSE | FALSE | FALSE | FALSE |
| FALSE | NULL | FALSE | NULL |
| NULL | NULL | NULL | NULL |

`NOT NULL` is `NULL`. To test for `NULL`, use `IS NULL` and `IS NOT NULL`. `IS DISTINCT FROM` treats
two `NULL`s as equal: `NULL IS DISTINCT FROM NULL` is `FALSE`.

When sorting, `NULL` counts as the smallest value: `ORDER BY x` puts `NULL`s first and
`ORDER BY x DESC` puts them last. `NULLS FIRST` and `NULLS LAST` choose explicitly. `GROUP BY`,
`DISTINCT`, `UNION`, `INTERSECT` and `EXCEPT` treat `NULL`s as equal to each other, so all `NULL`s
form one group.

## Literal types

| Literal | Type |
|---|---|
| An integer (`42`, `0xFF`, `1_000`) | `BIGINT`. One that doesn't fit is an error. `-9223372036854775808` works, because the minus is folded first. |
| A decimal without an exponent (`3.14`) | `DECIMAL(p, s)`, with `p` its digit count and `s` the digits after the point. Leading zeros don't count: `0.05` is `DECIMAL(2, 2)`. One with more than 18 digits becomes `DOUBLE`. |
| A decimal with an exponent (`1e6`, `2.5E-3`) | `DOUBLE`. One too large for `DOUBLE` is an error; one too small becomes 0. |
| A string (`'abc'`) | `TEXT` |
| A blob (`X'CAFE'`) | `BLOB` |
| `TRUE`, `FALSE` | `BOOLEAN` |
| `NULL` | the type its context needs, e.g. the column it's inserted into. Where nothing says, it keeps a type of its own, shown as `NULL`: `typeof(NULL)` is `'NULL'`. An operator treats it as the other operand's type, and two of them as `BIGINT` (`TEXT` for `\|\|`). |

## Conversions between numeric types

Numeric types convert implicitly, from narrower to wider, when an operator mixes them:

```text
SMALLINT → INTEGER → BIGINT → DECIMAL → DOUBLE        REAL → DOUBLE
```

Nothing else converts implicitly: there are no implicit conversions between text and numbers,
between booleans and numbers, or between text and dates.

## Operators

| Operator | Operands | Result |
|---|---|---|
| `+` `-` `*` | numbers | the wider operand type; integer overflow is an error |
| `/` | numbers | integers divide toward zero (`7 / 2` is `3`); dividing by zero is an error |
| `%` | integers | the remainder, with the sign of the left operand; `% 0` is an error |
| `**` | numbers | `DOUBLE` |
| unary `-` | numbers | the same type; `-(-9223372036854775808)` is an error |
| `\|\|` | two `TEXT`s, or two `BLOB`s | the same type |
| `&` `\|` `^` `~` `<<` `>>` | integers | the wider operand type |
| `=` `<>` `<` `<=` `>` `>=` | two values of comparable types (below) | `BOOLEAN` |
| `AND` `OR` `NOT` | `BOOLEAN`s | `BOOLEAN` |
| `LIKE` | `TEXT`s | `BOOLEAN` |

`DECIMAL` arithmetic is exact. `+` and `-` keep the larger scale, `*` adds the scales, and `/`
produces a scale of at least 6, rounding half away from zero. A result that needs more than 18
digits is an error. In detail, with integers counting as `DECIMAL(5, 0)` (`SMALLINT`),
`DECIMAL(10, 0)` (`INTEGER`) or `DECIMAL(18, 0)` (`BIGINT`):

| Operation | Result type |
|---|---|
| `DECIMAL(p1, s1) + DECIMAL(p2, s2)`, and `-` | scale max(s1, s2); precision: the most whole digits of either, plus that scale, plus 1 for a carry |
| `DECIMAL(p1, s1) * DECIMAL(p2, s2)` | `DECIMAL(p1 + p2, s1 + s2)`; with more than 18 digits after the point, the product is rounded to 18 |
| `DECIMAL(p1, s1) / DECIMAL(p2, s2)` | `DECIMAL(18, max(6, s1, s2))` |

Every precision and scale is capped at 18 for values made from columns of up to 18 digits. A
`BIGINT` too large for `DECIMAL(18, 0)` can't mix with a `DECIMAL`: `9223372036854775807 + 0.5` is
an error.

**Wide decimals (3.0).** `sum` of a `DECIMAL(p, s)` is `DECIMAL(38, s)`, added in 128 bits, so a
total of many rows doesn't overflow at 18 digits. Arithmetic with such a wide value is wide too
(`sum(x) / 3` is `DECIMAL(38, 6)`), and `CAST(v AS DECIMAL(p, s))` makes one for any `p` up to 38.
Columns still hold at most 18 digits (`DECIMAL(19, 0)` in `CREATE TABLE` is an error), and the
built-in scalar functions take values of up to 18 digits: `round(sum(x), 2)` works whenever the sum
fits in 18 digits, and fails otherwise. `avg` of a `DECIMAL` stays `DECIMAL(18, max(6, s))`, so an
average of 10¹² or more is out of range (a limit planned for v4.0).

**Shifts.** `x << n` and `x >> n` have the type of `x`. A negative `n` shifts the other way; shifting
by 64 or more gives 0, or -1 when a negative `x` is shifted right. A left shift wraps around to the
type's width, as the other bitwise operators do: `CAST(1 AS SMALLINT) << 15` is -32768.

**What gets evaluated.** `AND` evaluates its right side only where the left isn't `FALSE`, and `OR`
only where it isn't `TRUE`. `CASE` evaluates a condition only where no earlier one was `TRUE`, and a
result only where it is the result. `IN (a, b, ...)` evaluates its elements in order, each only
where no earlier one matched. So `CASE WHEN x = 0 THEN 0 ELSE 1 / x END` never divides by zero,
while in `NULL AND 1 / 0 = 1` the division does run.

**Comparable types:**
- Any two numbers compare.
- `TEXT` compares with `TEXT` by Unicode code point.
- `BLOB` compares with `BLOB` byte by byte.
- `FALSE` < `TRUE`.
- `DATE`, `TIME` and `TIMESTAMP` compare within their own type, and a `DATE` compares with a
  `TIMESTAMP` as midnight of that day.

Comparing anything else, such as text with a number, is a type error.

Integers and `DECIMAL`s of any scale compare exactly, without converting:
`99999999999999999 < 99999999999999999.1` is `TRUE`. A `REAL` or `DOUBLE` on either side makes both
`DOUBLE` (two `REAL`s stay `REAL`), which can round the other side: `9007199254740993 =
9007199254740992e0` is `TRUE`.

**LIKE** matches a whole string against a pattern: `%` matches any run of characters (even an empty
one) and `_` matches exactly one character. Matching is case-sensitive. `ESCAPE 'c'` makes `c` a
character that turns a following `%`, `_` or `c` into an ordinary character. The escape must be one
character, it must be followed by one of those three, and a pattern can't end with it.

## Explicit conversions: CAST

| From → to | Rule |
|---|---|
| number → number | Allowed. A value out of the target's range is an error. Converting to an integer or to a `DECIMAL` with fewer digits rounds half away from zero. |
| number → `TEXT` | Integers in plain decimal; `DECIMAL` with exactly `s` digits after the point; `REAL`/`DOUBLE` as the shortest text that reads back exactly, in plain notation from 0.0001 to below 10¹⁶ with `.0` on whole numbers (`1000000.0`, `0.0025`) and with an exponent beyond (`1e+16`, `1e-05`). |
| `TEXT` → number | The text must be a number in literal syntax (no underscores) with an optional sign, optionally surrounded by whitespace: `' -12.5 '`, `'0xFF'`, `'1e3'`. It then converts as a number would, so `CAST('2.5' AS INTEGER)` is 3. Anything else is an error. |
| `BOOLEAN` ↔ `TEXT` | `'true'` and `'false'`, in any letter case, optionally surrounded by whitespace; a boolean becomes `'TRUE'` or `'FALSE'` |
| `BOOLEAN` ↔ integer | `TRUE` is 1 and `FALSE` is 0; any non-zero integer is `TRUE` |
| `TEXT` ↔ `DATE`/`TIME`/`TIMESTAMP` | ISO 8601: `'2026-12-24'`, `'13:45:00'` or `'13:45:00.25'`, `'2026-12-24 13:45:00'` (a `T` may replace the space), optionally surrounded by whitespace. Every part has its full number of digits (`'2026-1-5'` is an error), a time has at most 6 digits after the point, and a timestamp needs its time. |
| `DATE` ↔ `TIMESTAMP` | a date becomes midnight; a timestamp keeps its date |
| `TIMESTAMP` → `TIME` | the time of day |
| `TEXT` ↔ `BLOB` | the UTF-8 bytes; a blob that isn't valid UTF-8 can't become `TEXT` |
| `NULL` → any type | `NULL` |

Any conversion not in the table is a type error.

## Decisions

These choices, with the alternatives considered, were reviewed and accepted on 2026-12-24.

| Decision | Alternatives | Why |
|---|---|---|
| Strict typing: no implicit text ↔ number conversion | SQLite's type affinity, which converts freely | Mistakes such as comparing `'10'` with `9` are caught instead of giving surprising answers |
| `DECIMAL` up to 18 digits, stored in 8 bytes | 38 digits in 16 bytes | 18 digits cover money and most measurements, and 64-bit integers keep the arithmetic simple. Computed values were widened to 38 digits in 3.0 (below); columns stay 18. |
| Decimal literals are exact `DECIMAL` | `DOUBLE`, as in SQLite | `0.1 + 0.2 = 0.3` should be true |
| Integer literals are `BIGINT` | The narrowest type that fits | One rule, and no surprise overflow from `INTEGER` arithmetic on literals |
| `VARCHAR(n)` counts characters and never truncates | Count bytes; truncate silently | Matches what people mean by "length", and keeps data from disappearing |
| No time zones in v0 | `TIMESTAMP WITH TIME ZONE` | It can be added as a separate type without changing `TIMESTAMP` |
| Binary (code point) text ordering | Locale-aware collation | Results are the same on every machine. Collations can come later. |
| No infinities or NaN | IEEE special values | Every stored number can be compared and printed |
| `NULL` sorts as the smallest value | `NULL` as the largest (PostgreSQL, Oracle) | What SQLite, MySQL and SQL Server do. Either way some query surprises someone, and matching SQLite suits a project whose C API and test oracle are SQLite's |

## Later decisions

Reviewed and accepted on 2026-12-26.

Made while building Part 4.

| Decision | Alternatives | Why |
|---|---|---|
| `REAL`/`DOUBLE` print in plain notation from 0.0001 to below 10¹⁶, with `.0` on whole numbers, and with an exponent beyond (`1000000.0`, `1e+16`), as Python's `repr` does | Always the shortest text, which turns one million into `1e+06`; PostgreSQL's style without `.0` | Readable numbers, and a `DOUBLE` never looks like an integer (SQLite and DuckDB also print `3.0`) |
| No negative zero: −0.0 becomes 0 | Keep IEEE's −0.0, which prints as `-0.0` | `0.0` and `-0.0` compare equal, so keeping both would only surprise `GROUP BY`, `DISTINCT` and the shell |
| A `DOUBLE` literal too small to represent, such as `1e-400`, is 0 | An error, as in PostgreSQL | Arithmetic rounds tiny results to 0 too, so a literal behaves like the same number computed |
| `CAST(text AS number)` accepts a sign, hexadecimal, octal and binary, and rounds like a number conversion (`'2.5'` → 3) | Only plain decimal digits; an error for `'2.5'` as an integer | One rule: the text means the number it spells, and then converts like any number |
| Date and time text must use every digit (`2026-01-05`), at most 6 digits after the point, and a timestamp needs a time | Accept `2026-1-5`, round extra digits, or read a date alone as midnight | One exact form per value, so a typo is an error rather than a guess. `CAST(CAST(d AS DATE) AS TIMESTAMP)` turns a date into midnight |
| An untyped `NULL` has a type of its own, shown as `NULL`, until its context gives it one; operators treat it as the other operand's type, and two of them as `BIGINT` (`TEXT` for `\|\|`) | Make it `TEXT` (SQLite reports `null`, PostgreSQL `text` or `unknown`) | `SELECT NULL` stays honest about having no type, and `NULL + 1` is simply a `BIGINT` |
| `DECIMAL` result types as in the table under "Operators", capped at 18 digits, with integers counting as `DECIMAL(5, 0)`, `(10, 0)` or `(18, 0)` | PostgreSQL's unbounded `numeric`; SQL Server's rules, which reduce the scale to make room | The rules are short and predictable, and an overflow is an error rather than lost digits |
| Integers and `DECIMAL`s compare exactly; a `REAL` or `DOUBLE` makes the comparison `DOUBLE` | Compare everything as `DOUBLE` | Exact numbers should compare exactly; floats are approximate anyway |
| `CAST(TRUE AS TEXT)` is `'TRUE'` | `'true'` (PostgreSQL) | It matches how the shell shows booleans |
| Shifts follow SQLite (a negative count shifts the other way, 64 or more gives 0 or -1) and wrap to the type's width | An error for counts outside 0 to 63, or for bits shifted out | Shifts are bit manipulation, where wrapping is what people expect; SQLite users get the same answers |
| `**` and `power()` are always `DOUBLE`; `0 ** -1` and results that aren't real numbers (`(-8) ** 0.5`) are errors | An exact integer power for integers | One result type, and the errors match the rule that floats are finite |
| Dividing by zero is an error for `REAL` and `DOUBLE` too | IEEE infinity, or `NULL` as in SQLite | Floats hold finite numbers only |
| A LIKE escape must be followed by `%`, `_` or itself | Let it make any character ordinary (PostgreSQL) | An escape before an ordinary character is almost certainly a mistake in the pattern |
| `AND`, `OR`, `CASE` and `IN` evaluate their parts only where needed, as described under "What gets evaluated" | Evaluate everything, leaving the order unspecified | Guarding a division with `CASE` or `AND` then works reliably |
| `nullif(a, b)` has the type of `a` | The type `a` and `b` share (PostgreSQL promotes `a` in some cases) | It returns `a` or `NULL`, so it has `a`'s type |
| `sum` and `avg` of `REAL` and `DOUBLE` use compensated (Kahan–Babuška–Neumaier) summation, so `sum` of 1e16, 1 and -1e16 is 1 | Plain addition, which gives 0 there | Accurate sums at almost no cost, and the answers SQLite gives |
