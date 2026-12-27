# MapSQL for JavaScript

[MapSQL](https://once-1296.github.io/Custom_SQL_Journey/latest/) is a SQL database whose physical
storage layout you choose: each table is stored by rows, by columns, or anything in between
(column groups, PAX), described by a small JSON *layout map*, while queries stay plain SQL. It
has ACID transactions over a write-ahead log, B+tree, hash and zone-map indexes, a scripting
language, users and privileges, and an encrypted client–server protocol.

This package is its binding for Node, Bun and Deno: a Node-API addon with MapSQL compiled in.
Prebuilt addons come in the package for Linux (x64, arm64; glibc), macOS 14+ (arm64, x64) and
Windows (x64), so installing needs no compiler; elsewhere the install script builds one with
node-gyp.

```bash
npm install @once-1296/mapsql        # or: bun add @once-1296/mapsql · deno add npm:@once-1296/mapsql
```

```js
const { Database, decimal } = require('@once-1296/mapsql');

const db = Database.open('file:shop.db');          // or ':memory:', or mapsql://ada@host/shop
db.exec('CREATE TABLE items (id BIGINT PRIMARY KEY, name TEXT, price DECIMAL(8, 2)) USING COLUMN');
db.prepare('INSERT INTO items VALUES (?, ?, ?)').runBatch([
  [1, 'lamp', decimal('19.90')],
  [2, 'desk', decimal('120.00')],
]);
for (const item of db.prepare('SELECT name, price FROM items WHERE price < ?').iterate(100)) {
  console.log(item);                               // { name: 'lamp', price: '19.90' }
}
db.transaction(() => { /* commits, or rolls back on a throw */ });
```

Calls are synchronous. Integers are numbers (a BIGINT past ±2^53 throws a `RangeError`, or pass
`{ bigint: true }`); DECIMAL, DATE, TIME and TIMESTAMP values are their exact text. TypeScript
types are included.

[The JavaScript guide](https://once-1296.github.io/Custom_SQL_Journey/latest/languages/javascript/) ·
[SQL reference](https://once-1296.github.io/Custom_SQL_Journey/latest/reference/statements/) ·
[Source](https://github.com/Once-1296/Custom_SQL_Journey) · MIT licence
