# Lexical structure

> **Status: v0, accepted on 2026-12-24.** The lexer is built and tested against this page; the test
> files in `tests/lexer/` follow its sections.

Before MapSQL can understand a query, a script or a string passed through a language binding, it
splits the text into **tokens**: keywords, names, literals, operators and punctuation. This page
defines those rules. Later chapters define how tokens combine into statements, what types literals
get, and what operators do.

## At a glance

```sql
-- A line comment.
SELECT o.id, "Customer Name", amount * 2.5e-1 AS quarter /* block comments /* nest */ */
FROM orders AS o
WHERE status = 'it''s shipped' AND id > ? AND region = :region;
```

| Text | Token |
|---|---|
| `SELECT`, `AS`, `FROM`, `WHERE`, `AND` | keywords, in any letter case |
| `o`, `id`, `amount`, `quarter`, `orders`, `status` | names, folded to lowercase |
| `"Customer Name"` | a quoted name, kept exactly as written |
| `2.5e-1` | a number |
| `'it''s shipped'` | a string whose value is `it's shipped` |
| `?`, `:region` | parameters, filled in by the application |
| `.` `,` `*` `=` `>` `;` | operators and punctuation |
| `-- …`, `/* … */` | comments |

## Decisions

These are the choices that shape how MapSQL reads text, with the alternatives that were considered.
They were reviewed and accepted on 2026-12-24.

| Topic | Rule | Alternatives | Why |
|---|---|---|---|
| Letter case of names | Unquoted names fold to lowercase. Quoted names are exact | Keep the spelling and compare case-insensitively (SQLite); fold to uppercase (standard SQL, Oracle) | Each name has one spelling inside the database, the rule is easy to predict, and quoting gives exact control. PostgreSQL does the same |
| Non-ASCII letters in names | Allowed only in quoted names (for now) | Allow Unicode letters unquoted | Avoids look-alike characters (Cyrillic `а` vs Latin `a`) and invisible ones. This can be relaxed later without breaking existing code |
| Strings | Only `''` is special; a backslash is an ordinary character | Backslash escapes (`E'\n'` in PostgreSQL, `'\n'` in MySQL) | Standard SQL. Windows paths and regular expressions stay readable. Escape strings can be added later as a separate `E'…'` form |
| Block comments | They nest | No nesting (SQLite, C) | You can comment out code that already contains comments |
| Number spellings | `_` digit separators; `0x`, `0o` and `0b` prefixes | Decimal digits only | Readable large numbers and bit masks, spelled the same as in PostgreSQL 16, Python, Rust and JavaScript |
| Negative numbers | `-5` is the minus operator applied to `5` | Negative literals made by the lexer (as in v1) | `a-5` must stay a subtraction |
| Parameters | `?`, `?N` and `:name` | Also `@name`, `$name`, `$1` | `?` and `:name` work with the SQLite drivers in all six target languages, so habits carry over. `@` and `$` stay free for later |
| Name length | At most 255 bytes; a longer name is an error | Truncate (PostgreSQL cuts names at 63 bytes) | Silent truncation can make two different names collide |
| "Not equal" | Both `<>` and `!=` | Only `<>` (standard SQL) | `!=` is what most programmers type |
| Powers | `**` raises to a power (`2 ** 10` is 1024); `^` is bitwise XOR | `^` for powers (PostgreSQL) | `^` keeps its meaning from C and v1, and `**` reads like Python. A `POWER()` function will exist too |
| Reserved keywords | Only the core clause words (61 of them) | Reserve every keyword | Common column names such as `key`, `user`, `type` and `value` work unquoted |
| Unused characters | `@`, `#`, `$`, `` ` ``, `[`, `]`, `{`, `}`, `\` and a lone `!` are errors | Ignore them, or give them meanings now | They're kept free for later syntax (JSON paths, arrays). Giving them a meaning later can't change what working code means |

## Source text

### Encoding

- Text is UTF-8. A byte-order mark at the very start is ignored.
- Invalid UTF-8 is an error.
- The NUL character (U+0000) is not allowed anywhere. Binary data belongs in a [blob literal](#blobs).
- Outside string literals, quoted names and comments, only ASCII characters may appear.

### Lines and columns

- A line ends at LF, at CR LF, or at a lone CR.
- Error messages give positions as `line:column`, both counted from 1. A column counts characters
  (Unicode code points), so `é` and a tab are one column each.

## Whitespace and comments

**Whitespace** is space, tab, line feed, carriage return, form feed and vertical tab.

**Comments** come in two forms:

- `--` starts a comment that runs to the end of the line.
- `/*` starts a block comment that runs to the matching `*/`. A block comment may span lines and may
  contain other block comments: `/* outer /* inner */ still a comment */`.

Whitespace and comments separate tokens and otherwise have no meaning. The lexer still keeps them
(as *trivia* attached to the neighboring tokens), so the formatter, the shell's highlighting and
editor tools can reproduce the text exactly.

> **Watch out:** `--` always starts a comment, so `x--1` is `x` followed by a comment. Write
> `x - -1`.

## Names

Names (identifiers) refer to tables, columns, functions, variables and other objects.

### Unquoted names

An unquoted name is a letter (`A`–`Z`, `a`–`z`) or underscore, followed by any number of letters,
digits and underscores.

- **Case-insensitive.** The name is folded to lowercase: `Orders`, `ORDERS` and `orders` all mean
  `orders`. Folding uses ASCII rules only, so the result never depends on the computer's language
  settings.
- **Results show the folded name.** `SELECT Amount FROM orders` produces a column called `amount`.
  To keep capitals, quote the alias: `SELECT amount AS "Amount"`.
- A word that is a [keyword](#keywords) is read as that keyword.
- At most 255 bytes long.

### Quoted names

A quoted name is any text between double quotes.

- **Exact and case-sensitive.** `"Orders"` and `orders` are different names; `"orders"` and `orders`
  are the same name.
- It may contain any character except NUL, including spaces, keywords and non-ASCII letters:
  `"order date"`, `"select"`, `"café"`.
- Two double quotes stand for one: `"say ""hi"""` is the name `say "hi"`.
- It must not be empty, and it can be at most 255 bytes long.

| Written | Name |
|---|---|
| `users` | `users` |
| `Users` | `users` |
| `"Users"` | `Users` |
| `"users"` | `users` |
| `"two words"` | `two words` |
| `"say ""hi"""` | `say "hi"` |

## Keywords

Keywords are words with a fixed meaning, such as `SELECT`, `FROM` and `WHERE`. Like unquoted names,
they are case-insensitive: `select`, `Select` and `SELECT` are the same keyword.

- A **reserved** keyword can only be used as a name when it is quoted: `SELECT "order" FROM t`.
- Every other keyword is a keyword only where the grammar expects one, and an ordinary name
  everywhere else. That is why a column can be called `key`, `user` or `index`.

The reserved keywords in v0 are the core SQL clause words below. The grammar chapters add keywords
as each statement is specified, including the scripting, transaction and access-control ones, and
decide which of those are reserved.

```text
ALL        ALTER      AND        AS         ASC        BETWEEN
BY         CASE       CAST       CHECK      CONSTRAINT CREATE
CROSS      DEFAULT    DELETE     DESC       DISTINCT   DROP
ELSE       END        EXCEPT     EXISTS     FALSE      FOREIGN
FROM       FULL       GROUP      HAVING     IN         INNER
INSERT     INTERSECT  INTO       IS         JOIN       LEFT
LIKE       LIMIT      NOT        NULL       OFFSET     ON
OR         ORDER      OUTER      PRIMARY    REFERENCES RIGHT
SELECT     SET        TABLE      THEN       TRUE       UNION
UNIQUE     UPDATE     USING      VALUES     WHEN       WHERE
WITH
```

## Literals

### Strings

A string literal is text between single quotes.

- Two single quotes stand for one: `'it''s'` is the string `it's`.
- A string may span lines; its line breaks are part of the value, exactly as written.
- A backslash is an ordinary character: `'C:\temp'` is `C:\temp`.
- It may contain any character except NUL.

| Written | Value |
|---|---|
| `'hello'` | `hello` |
| `''` | the empty string |
| `'it''s'` | `it's` |
| `'C:\temp'` | `C:\temp` |

### Numbers

**Integers** can be written in four bases.

| Base | Examples | Values |
|---|---|---|
| Decimal | `42`, `007`, `1_000_000` | 42, 7, 1000000 |
| Hexadecimal | `0xFF`, `0x_dead_beef` | 255, 3735928559 |
| Octal | `0o755` | 493 |
| Binary | `0b1010_0101` | 165 |

**Decimal numbers** have a fractional part, an exponent, or both: `3.14`, `.5`, `5.`, `1e6`,
`2.5E-3`, `6.022_140e23`.

- `_` may separate digits. It goes between two digits or right after a `0x`, `0o` or `0b` prefix,
  never twice in a row, and it doesn't change the value.
- Prefixes and exponent markers are case-insensitive: `0XFF` and `1E6` are fine.
- **A number has no sign.** `-5` is the minus operator applied to `5`. The parser folds such pairs,
  so `-9223372036854775808` still fits in a 64-bit integer.
- **A number can't run straight into a name.** `123abc`, `0x1G` and `1_` are errors.
- How big a literal may be, and which type it gets, is defined in the Types chapter. The lexer only
  checks the spelling.

### Blobs

A blob literal is `X` or `x` immediately followed by single-quoted hexadecimal digits, two per byte,
with no spaces: `X'CAFE'` is the two bytes `CA FE`, and `X''` is an empty blob.

### TRUE, FALSE and NULL

`TRUE`, `FALSE` and `NULL` are keywords, read in any letter case like every keyword.

## Parameters

A parameter is a placeholder that an application fills in when it runs a prepared statement.

| Written | Meaning |
|---|---|
| `?` | the next positional parameter |
| `?3` | positional parameter number 3 (from 1 to 65535) |
| `:region` | the parameter named `region` |

A parameter name follows the spelling rules of unquoted names but is **not** folded: `:Region` and
`:region` are different parameters. Applications supply parameters from their own case-sensitive
names, such as Python dictionary keys.

## Operators and punctuation

| Token | Meaning |
|---|---|
| `+` `-` `*` `/` `%` | arithmetic; `*` also means "all columns" in `SELECT *` |
| `**` | raises to a power: `2 ** 10` is 1024 |
| `=` | equality; assignment in `SET` and `LET` |
| `<>` `!=` | not equal (two spellings of one operator) |
| `<` `<=` `>` `>=` | ordering comparisons |
| `\|\|` | string concatenation |
| `&` `\|` `^` `~` `<<` `>>` | bitwise AND, OR, XOR, NOT, shift left and shift right |
| `::` | cast shorthand: `price::BIGINT` means `CAST(price AS BIGINT)` |
| `(` `)` | grouping and argument lists |
| `,` | separates list items |
| `.` | qualifies a name: `orders.id` |
| `;` | ends a statement |

Operator precedence is defined in the Expressions chapter.

**Longest match.** The lexer always reads the longest token that fits. `<=` is one token rather than
`<` and `=`, and `a<-1` is `a`, `<`, `-` and `1`, because `<-` is not a token. Likewise `**` is one
token, and `***` is `**` followed by `*`.

## Statement boundaries

A `;` ends a statement. Statements that contain other statements, such as scripting blocks written
`IF … END IF;` or `FOR … END FOR;`, end at the `;` after their closing keyword. That is why the
shell asks the parser, not just the lexer, whether your input is complete before it runs it.

## Lexical errors

The lexer reports every error it finds and then carries on, so one mistake doesn't hide the next.
Each error points at the exact text that caused it. The wording below is indicative; the tests pin
down the exact messages.

| Problem | Example | Message (roughly) |
|---|---|---|
| Unterminated string | `'abc` | unterminated string literal |
| Unterminated quoted name | `"abc` | unterminated quoted name |
| Empty quoted name | `""` | empty quoted name |
| Unterminated block comment | `/* abc` | unterminated block comment |
| Unused character | `@`, `#`, `$`, `[`, `{`, `\` | unexpected character `@` |
| A lone `!` | `!x` | unexpected character `!` (use `NOT`, or `!=` for "not equal") |
| Non-ASCII outside quotes | `café` | unexpected character `é` (U+00E9); quote names that use non-ASCII letters |
| A number running into a name | `123abc`, `0x1G` | invalid number |
| A misplaced underscore | `1_`, `1__0` | `_` must separate digits |
| Missing digits | `0x`, `0x_`, `1e`, `1e+` | missing digits |
| A digit outside the base | `0b102`, `0o8` | invalid digit for a binary/octal number |
| An odd number of blob digits | `X'ABC'` | a blob needs two hex digits per byte |
| A non-hex blob character | `X'GG'` | invalid character in blob literal |
| Unterminated blob | `X'AB` | unterminated blob literal |
| A space-like character | U+00A0 (no-break space) | unexpected space-like character U+00A0; use an ordinary space |
| A parameter number out of range | `?0`, `?65536` | parameter numbers run from 1 to 65535 |
| A long name | 256 or more bytes | name longer than 255 bytes |
| Invalid UTF-8 | the byte `FF` | invalid UTF-8 |
| A NUL character | U+0000 | NUL characters are not allowed |

An unterminated string, quoted name, blob or comment runs to the end of the text, and the error
points at where it started.

### How errors are shown

Errors are printed in the style of the Rust compiler, with the line and a marker under the problem:

```text
error: unterminated string literal
 --> query.sql:2:14
  |
2 | WHERE name = 'Ada;
  |              ^ the string starts here and is never closed
```

## Exact token grammar

For implementers and reviewers, the same rules in EBNF. `{ … }` repeats zero or more times, `[ … ]`
is optional and `|` separates alternatives.

```ebnf
letter        = "A" … "Z" | "a" … "z" ;
digit         = "0" … "9" ;
hex_digit     = digit | "A" … "F" | "a" … "f" ;
oct_digit     = "0" … "7" ;
bin_digit     = "0" | "1" ;

unquoted_name = ( letter | "_" ) { letter | digit | "_" } ;
quoted_name   = '"' { character - ( '"' | NUL ) | '""' } '"' ;      (* not empty *)

string        = "'" { character - ( "'" | NUL ) | "''" } "'" ;
blob          = ( "X" | "x" ) "'" { hex_digit hex_digit } "'" ;

digits        = digit { [ "_" ] digit } ;
integer       = digits
              | "0" ( "x" | "X" ) [ "_" ] hex_digit { [ "_" ] hex_digit }
              | "0" ( "o" | "O" ) [ "_" ] oct_digit { [ "_" ] oct_digit }
              | "0" ( "b" | "B" ) [ "_" ] bin_digit { [ "_" ] bin_digit } ;
decimal       = digits "." [ digits ] [ exponent ]
              | "." digits [ exponent ]
              | digits exponent ;
exponent      = ( "e" | "E" ) [ "+" | "-" ] digits ;

parameter     = "?" { digit } | ":" unquoted_name ;

operator      = "+" | "-" | "*" | "**" | "/" | "%" | "=" | "<>" | "!=" | "<" | "<=" | ">" | ">="
              | "||" | "&" | "|" | "^" | "~" | "<<" | ">>" | "::" ;
punctuation   = "(" | ")" | "," | "." | ";" ;

line_comment  = "--" { character - line_break } ;
block_comment = "/*" { block_comment | ? any text without "/*" or "*/" ? } "*/" ;
```

Where these rules overlap, the longest match wins. A number followed directly by a letter, digit or
underscore it can't absorb is an error.
