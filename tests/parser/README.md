# Parser tests

Each `.test` file holds cases for one part of [the statements chapter](../../docs/reference/statements.md)
or [the expressions chapter](../../docs/reference/expressions.md). The case format is the one the
lexer tests use (see [tests/lexer/README.md](../lexer/README.md)): `=== title`, the input, `---`,
then the expected output. What the output shows depends on the case:

- **Expression cases** (title ending in `[expr]`) parse their input as one expression and print it
  with every operation in parentheses, so the grouping is plain: `a + b * c` gives
  `(a + (b * c))`. Keywords print in capitals; a part missing after a syntax error prints as
  `<missing>`, and a subquery as `<subquery>`.
- **Script cases** (all others) print the syntax tree, one node or token per line, indented by
  depth. A node holding just one token goes on one line (`name orders`, `literal 42`); other tokens
  show their text as written (`SELECT`, `(`). Whitespace and comments are left out, but they are in
  the tree: every case also checks that the tree rebuilds its input byte for byte.

Lines starting with `!` are diagnostics, from the lexer or the parser, in source order:
`! 1:8-13 expected ...` points at line 1, columns 8 to 13. A diagnostic at the very end of the
input points just past the last token.

The runner is `tests/unit/parser/parser_golden_test.cpp`; run all cases with
`ctest --preset dev -R ParserGolden`.
