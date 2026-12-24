# MapSQL documentation

MapSQL is a SQL database whose physical storage layout you choose: each table can be stored by
rows, by columns or anything in between, described by a small JSON file, while queries stay plain
SQL.

> MapSQL v2 is under construction. These pages grow with each part of the
> [roadmap](../ROADMAP.md).

## Language reference

The language spec is written one chapter at a time, each reviewed before the code that implements
it.

- [Lexical structure](reference/lexical-structure.md): how text is split into keywords, names,
  literals, operators and punctuation.
- [Expressions](reference/expressions.md): expression forms and operator precedence. *(Pending
  review.)*
- [Types and values](reference/types.md): the types, NULL, conversions and what operators do.
  *(Pending review.)*
- [Statements](reference/statements.md): the grammar of every statement, scripting included.
  *(Pending review.)*
- [Layout maps](reference/layouts.md): choosing how a table is stored, and the JSON format.
  *(Pending review.)*

## Internals

How MapSQL works inside, for contributors.

- [Storage format](internals/storage.md): pages, the file header, the buffer pool, free pages,
  slotted pages, overflow chains and records. *(Pending review.)*
