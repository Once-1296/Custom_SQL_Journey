# JavaScript

A Node-API addon, so Node, Bun and Deno all load it. Calls are synchronous (like better-sqlite3):
`prepare` gives a statement with `run` (returning `{ changes }`), `get`, `all` and `iterate`.

```bash
npm install @once-1296/mapsql            # or: bun add @once-1296/mapsql · deno add npm:@once-1296/mapsql
node -e "console.log(require('@once-1296/mapsql').version)"
```

The package carries addons prebuilt for Linux (x64, arm64), macOS 14+ (arm64, x64) and Windows
(x64); elsewhere its install script builds one with node-gyp. `statement.runBatch(rows)` runs a
statement for many rows as one statement, every row or none:

```js
db.prepare('INSERT INTO items VALUES (?, ?)').runBatch([[1, 'lamp'], [2, 'desk']]);
```

Integers come back as numbers and throw a `RangeError` beyond ±(2⁵³ − 1) unless you pass
`{ bigint: true }`; `decimal()`, `date()`, `time()` and `timestamp()` mark text as those types.

## A complete program

The shop example: tables, positional and named parameters, exact decimals and dates, a
report, an update, a constraint error, and an integer too big for a double.
It prints exactly [`examples/expected.txt`](https://github.com/Once-1296/Custom_SQL_Journey/blob/v3.0.0/examples/expected.txt),
embedded and against a server, on every build.

```js
--8<-- "examples/javascript/shop.js"
```

## Transactions

```js
const transfer = db.transaction((from, to, amount) => {
  db.prepare('UPDATE accounts SET balance = balance - ? WHERE id = ?').run(amount, from);
  db.prepare('UPDATE accounts SET balance = balance + ? WHERE id = ?').run(amount, to);
});
transfer(1, 2, 10);          // BEGIN ... COMMIT, or ROLLBACK and rethrow if it throws
```

Called inside another transaction, a `transaction()` function uses a savepoint, so they nest.
`db.inTransaction` says whether one is open.
