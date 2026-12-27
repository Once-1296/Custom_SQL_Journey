'use strict';
// The shop example in JavaScript (examples/README.md): node shop.js URI, with MAPSQL_PASSWORD
// for a server.

const { Database, MapsqlError, decimal, date } = require(process.env.MAPSQL_NODE_PACKAGE || '@once-1296/mapsql');

const db = Database.open(process.argv[2], { password: process.env.MAPSQL_PASSWORD });

// 1. The tables.
db.exec('CREATE TABLE customers (id BIGINT PRIMARY KEY, name TEXT NOT NULL);' +
  'CREATE TABLE orders (id BIGINT PRIMARY KEY,' +
  ' customer BIGINT NOT NULL REFERENCES customers (id),' +
  ' amount DECIMAL(10, 2) NOT NULL, placed DATE NOT NULL, paid BOOLEAN NOT NULL)');

// 2. Customers, with positional parameters.
const customer = db.prepare('INSERT INTO customers VALUES (?, ?)');
let inserted = 0;
['Ada', 'Grace', 'Linus'].forEach((name, i) => {
  inserted += customer.run(i + 1, name).changes;
});
console.log(`inserted ${inserted} customers`);

// 3. Orders, with named parameters; JavaScript has no decimal or date-only type, so decimal()
// and date() mark the text.
const order = db.prepare('INSERT INTO orders VALUES (:id, :customer, :amount, :placed, :paid)');
inserted = 0;
for (const o of [
  { id: 1, customer: 1, amount: decimal('19.99'), placed: date('2026-12-01'), paid: true },
  { id: 2, customer: 1, amount: decimal('5.01'), placed: date('2026-12-03'), paid: false },
  { id: 3, customer: 2, amount: decimal('120.00'), placed: date('2026-12-02'), paid: true },
]) {
  inserted += order.run(o).changes;
}
console.log(`inserted ${inserted} orders`);

// 4. Totals, as arrays (the columns have no names worth keying by).
const totals = db.prepare('SELECT c.name, count(o.id), sum(o.amount)' +
  ' FROM customers c LEFT JOIN orders o ON o.customer = c.id' +
  ' GROUP BY c.name ORDER BY c.name', { arrays: true });
for (const [name, count, total] of totals.iterate()) {
  console.log(`${name} ${count} ${total ?? 'NULL'}`);
}

// 5. Typed values back: the amount and date as exact text, paid as a boolean.
const recent = db.prepare('SELECT id, amount, placed, paid FROM orders WHERE placed >= ? ORDER BY id');
for (const row of recent.iterate(date('2026-12-02'))) {
  console.log(`order ${row.id} ${row.amount} ${row.placed} ${row.paid}`);
}

// 6. An update.
const { changes } = db.prepare('UPDATE orders SET paid = TRUE WHERE NOT paid').run();
console.log(`marked ${changes} orders paid`);

// 7. An error, expected this time.
try {
  db.prepare('INSERT INTO orders VALUES (4, 99, 1.00, ?, FALSE)').run(date('2026-12-04'));
} catch (error) {
  if (!(error instanceof MapsqlError)) throw error;
  console.log(`error ${error.code}: ${error.message}`);
}

// 8. A big integer: beyond a number's precision, so it is read as a BigInt.
const [big] = db.prepare('SELECT 9007199254740993', { arrays: true, bigint: true }).get();
console.log(`big ${big}`);

db.close();
