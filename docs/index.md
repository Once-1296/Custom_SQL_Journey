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
- [Expressions](reference/expressions.md): expression forms and operator precedence.
- [Types and values](reference/types.md): the types, NULL, conversions and what operators do.
- [Functions](reference/functions.md): the built-in scalar functions and aggregates.
- [Statements](reference/statements.md): the grammar of every statement, scripting included.
- [Layout maps](reference/layouts.md): choosing how a table is stored, and the JSON format.
- [The C API](reference/c-api.md): connections, statements, parameters, columns and errors.
- [Language bindings](reference/bindings.md): C++, Python, JavaScript, Go and Rust, and how
  values look in each.
- [The server](reference/server.md): `mapsqld`, users and logging in.

## Internals

How MapSQL works inside, for contributors.

- [Storage format](internals/storage.md): pages, the file header, the buffer pool, free pages,
  slotted pages, overflow chains, records, tables and the catalog.
- [Wire protocol](internals/protocol.md): the messages between clients and the server.
