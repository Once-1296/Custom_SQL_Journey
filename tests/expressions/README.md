# Expression tests

These cases specify what expressions compute: their values, their types and their errors, as
[the types chapter](../../docs/reference/types.md) defines them. Each `.test` file covers one area
(literals, arithmetic, decimals, comparisons, logic, NULL, casts, text, numeric functions, LIKE,
CASE, IN, bitwise operators).

The case format is the one the lexer tests use (see [tests/lexer/README.md](../lexer/README.md)):
`=== title`, the input, `---`, then the expected output. Here **each input line is one
expression**, evaluated on its own as `SELECT expression` would, and each output line is its
result:

- `TYPE value`, such as `BIGINT 42`, `DECIMAL(4, 2) 3.75` or `BOOLEAN NULL`. Text is shown as an
  SQL string (`TEXT 'it''s'`) so that spaces and empty text are visible; an untyped `NULL` shows its
  type as `NULL` too (`NULL NULL`).
- `error: message` when binding or evaluating fails, and `syntax error: message` when the line
  doesn't parse.
- With `[spans]` after the title, errors also show the part of the expression they point at, which
  the shell underlines: ``error at `1 + 'a'`: ...``.

Outside inputs, lines starting with `#` are comments.

The runner is `tests/unit/binder/expression_golden_test.cpp`; run the cases with
`ctest --preset dev -R ExpressionGolden`. After a deliberate change in behavior,
`MAPSQL_UPDATE_GOLDEN=1 build/dev/tests/mapsql_unit_tests --gtest_filter='*ExpressionGolden*'`
writes the actual results into the files; review them with `git diff` before committing.
