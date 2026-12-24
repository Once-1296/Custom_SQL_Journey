# Expressions

> **Status: v0 draft, written without a review stop** (the user asked for Parts 1–3 to be built in
> one go). The decisions below are marked *pending review*. The parser implements this page, and
> `tests/parser/expressions.test` pins down how every form groups.

An expression computes a value: `price * quantity`, `name LIKE 'A%'`, `COUNT(*)`. This chapter
defines how expressions are written and how operators group. What the values *mean*, including
types, NULL and conversions, is in [Types and values](types.md).

## Operator precedence

Operators higher in the table bind tighter. `a + b * c` is `a + (b * c)` because `*` is above `+`.

| Precedence | Operators | Grouping |
|---|---|---|
| 1 (tightest) | `::` (cast: `price::TEXT`) | postfix |
| 2 | `**` (power) | right to left: `2 ** 3 ** 2` is `2 ** (3 ** 2)` |
| 3 | unary `+`, `-`, `~` | prefix |
| 4 | `*`, `/`, `%` | left to right |
| 5 | `+`, `-` | left to right |
| 6 | `<<`, `>>` | left to right |
| 7 | `&` | left to right |
| 8 | `^` (bitwise XOR) | left to right |
| 9 | `\|` | left to right |
| 10 | `\|\|` (concatenation) | left to right |
| 11 | `[NOT] BETWEEN`, `[NOT] IN`, `[NOT] LIKE` | can't be chained |
| 12 | `=`, `<>`, `!=`, `<`, `<=`, `>`, `>=` | can't be chained |
| 13 | `IS [NOT] NULL`, `IS [NOT] TRUE`, `IS [NOT] FALSE`, `IS [NOT] DISTINCT FROM` | can't be chained |
| 14 | `NOT` | prefix |
| 15 | `AND` | left to right |
| 16 (loosest) | `OR` | left to right |

Parentheses override all of this: `(a + b) * c`.

**Examples**

| Written | Groups as |
|---|---|
| `-2 ** 2` | `-(2 ** 2)`, which is −4, as in Python |
| `2 ** -1` | `2 ** (-1)` |
| `a & 1 = 1` | `(a & 1) = 1` (unlike C, bitwise operators bind tighter than comparisons) |
| `'a' \|\| 'b' = 'ab'` | `('a' \|\| 'b') = 'ab'` |
| `1 + 2 \|\| 'x'` | `(1 + 2) \|\| 'x'` |
| `a = b IS NULL` | `(a = b) IS NULL` |
| `NOT a = b` | `NOT (a = b)` |
| `NOT a AND b` | `(NOT a) AND b` |
| `a OR b AND c` | `a OR (b AND c)` |
| `x BETWEEN 1 AND 5 AND y` | `(x BETWEEN 1 AND 5) AND y` |
| `-x::INT` | `-(x::INT)` |

**Comparisons can't be chained.** `a < b < c` is an error ("comparisons can't be chained"), because
it almost never means what it looks like; write `a < b AND b < c`. The same holds for `BETWEEN`,
`IN`, `LIKE` and `IS` at their levels.

## Expression forms

### Literals and parameters

Numbers, strings, blobs, `TRUE`, `FALSE` and `NULL` are written as in
[Lexical structure](lexical-structure.md#literals). Parameters (`?`, `?3`, `:name`) are placeholders
filled in by the application.

### Names

A column is referred to by its name, optionally qualified by its table: `price`, `orders.price`,
`o.price` (where `o` is an alias). Quoted names work anywhere: `"Order Lines"."Unit Price"`.

### Function calls

```sql
lower(name)
round(price, 2)
COUNT(*)                 -- * means "count rows"
COUNT(DISTINCT customer_id)
```

A call is a name followed by parenthesized arguments. `DISTINCT` and `*` are allowed in calls of
aggregate functions. The function library is defined in a later chapter.

### CASE

```sql
CASE WHEN amount > 100 THEN 'large' WHEN amount > 10 THEN 'medium' ELSE 'small' END
CASE status WHEN 'n' THEN 'new' WHEN 's' THEN 'shipped' END     -- the "simple" form
```

The first `WHEN` that matches gives the result. Without `ELSE`, no match gives `NULL`.

### Casts

`CAST(expression AS type)` and the shorthand `expression::type` convert a value to another type:
`CAST(price AS TEXT)`, `'42'::BIGINT`. Type names are described in [Types and values](types.md).

### Predicates

```sql
x BETWEEN 1 AND 10          x NOT BETWEEN 1 AND 10
x IN (1, 2, 3)              x NOT IN (SELECT id FROM banned)
name LIKE 'A%'              name NOT LIKE 'A\_%' ESCAPE '\'
x IS NULL                   x IS NOT NULL
done IS TRUE                done IS NOT FALSE
a IS DISTINCT FROM b        a IS NOT DISTINCT FROM b
EXISTS (SELECT 1 FROM orders WHERE orders.customer_id = c.id)
```

In `x BETWEEN a AND b`, the bounds `a` and `b` can't themselves contain `AND`, `OR` or `NOT` at their
top level, so `x BETWEEN 1 AND 5 AND y` needs no parentheses.

### Subqueries

A parenthesized query used as a value is a scalar subquery: `(SELECT max(price) FROM products)`.
It must produce one column and at most one row.

## Grammar

`{ … }` repeats zero or more times, `[ … ]` is optional and `|` separates alternatives. Precedence is
given by the table above rather than spelled out in the rules.

```ebnf
expression    = literal | parameter | name_chain | call | case | cast | exists
              | "(" expression ")" | "(" query ")"
              | prefix_op expression
              | expression infix_op expression
              | expression "::" type_name
              | expression [ "NOT" ] "BETWEEN" expression "AND" expression
              | expression [ "NOT" ] "IN" "(" ( expression { "," expression } | query ) ")"
              | expression [ "NOT" ] "LIKE" expression [ "ESCAPE" expression ]
              | expression "IS" [ "NOT" ] ( "NULL" | "TRUE" | "FALSE" | "DISTINCT" "FROM" expression ) ;

literal       = integer | decimal | string | blob | "TRUE" | "FALSE" | "NULL" ;
name_chain    = name { "." name } ;
call          = name_chain "(" [ "*" | [ "DISTINCT" ] expression { "," expression } ] ")" ;
case          = "CASE" [ expression ] when_clause { when_clause } [ "ELSE" expression ] "END" ;
when_clause   = "WHEN" expression "THEN" expression ;
cast          = "CAST" "(" expression "AS" type_name ")" ;
exists        = "EXISTS" "(" query ")" ;
type_name     = name [ "(" integer [ "," integer ] ")" ] ;

prefix_op     = "+" | "-" | "~" | "NOT" ;
infix_op      = "OR" | "AND" | "=" | "<>" | "!=" | "<" | "<=" | ">" | ">=" | "||" | "|" | "^"
              | "&" | "<<" | ">>" | "+" | "-" | "*" | "/" | "%" | "**" ;
```

`query` is defined in [Statements](statements.md#queries). `ESCAPE` is a non-reserved keyword.

## Not in v0

Window functions (`OVER`), `COLLATE`, `ANY`/`ALL` subquery comparisons, row values such as
`(a, b) = (1, 2)`, arrays and JSON operators. Their syntax is free to add later.

## Decisions pending review

| Decision | Alternatives | Why |
|---|---|---|
| Comparisons (and `BETWEEN`/`IN`/`LIKE`/`IS`) can't be chained | Left-to-right chaining (SQLite) | `a < b < c` compares a boolean with `c`, which is almost always a mistake |
| `**` binds tighter than unary minus and groups right to left | `-2 ** 2` meaning `(-2) ** 2` | It's what Python does, and it's the usual mathematical reading |
| Bitwise operators bind tighter than comparisons | C's order, where `a & 1 = 1` means `a & (1 = 1)` | C's order is a famous pitfall; PostgreSQL also puts them above comparisons |
| `\|\|` binds looser than arithmetic but tighter than comparisons | SQLite's `\|\|`, which binds tightest | `1 + 2 \|\| 'x'` reads as concatenating a sum, matching PostgreSQL |
