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
  literals, operators and punctuation. *(Draft for review.)*
