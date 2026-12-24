# Lexer tests

Each `.test` file holds cases for one part of
[the lexical structure chapter](../../docs/reference/lexical-structure.md). A case looks like this:

```text
=== an unterminated string runs to the end of the input
SELECT 'abc
FROM t
---
SELECT          SELECT
string          'abc\nFROM t
! 1:8 unterminated string literal
```

- `===` starts a case and gives its title. The input follows, on as many lines as it needs, up to a
  line that is exactly `---`. The input has no final line break.
- Each line after `---` is one token: its **kind**, then its **text** as written, then (after `→`)
  the **value** it stands for, if that differs from the text. Values are shown for names, quoted
  names, strings, blobs and parameters, but not for tokens with an error.
- Kinds are `name`, `quoted-name`, `string`, `integer`, `decimal`, `blob`, `parameter`,
  `named-parameter`, `line-comment`, `block-comment` and `error`, plus keywords in capitals
  (`SELECT`) and operators by their spelling (`<=`).
- Whitespace tokens are left out unless the title ends with `[whitespace]`; spaces in them are
  shown as `·`.
- A line starting with `!` is a diagnostic for the token above it. `1:8` means line 1, column 8;
  `1:8-11` runs to column 11 of the same line, and `1:8-2:3` runs to line 2, column 3.
- In texts and values, a line feed is shown as `\n`, a carriage return as `\r`, a tab as `\t`, and
  other control characters, invalid UTF-8 bytes and space-like characters as `\x01`, `\xFF` or
  `\u{00A0}`. A backslash stands for itself.
- If a title ends with `[escapes]`, the input may use those escapes too (plus `\0` for NUL, `\s`
  for a space and `\\` for a backslash) to write characters that can't be typed plainly. Options
  combine: `[escapes, whitespace]`.
- Outside inputs, lines starting with `#` are comments.

The runner is `tests/unit/parser/lexer_golden_test.cpp`. Each case is its own test, named
`<file>__<title>`; run all of them with `ctest --preset dev -R LexerGolden`.
