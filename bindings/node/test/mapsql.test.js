'use strict';
// The JavaScript binding: its API, and how values cross between JavaScript and MapSQL.

const test = require('node:test');
const assert = require('node:assert/strict');
const fs = require('node:fs');
const os = require('node:os');
const path = require('node:path');

const mapsql = require(process.env.MAPSQL_NODE_PACKAGE || '..');
const { Database, MapsqlError, decimal, date, time, timestamp } = mapsql;

function shop() {
  return Database.open(':memory:').exec(
    'CREATE TABLE items (id BIGINT PRIMARY KEY, name TEXT NOT NULL, price DECIMAL(8, 2));' +
    "INSERT INTO items VALUES (1, 'lamp', 19.90), (2, 'desk', 120.00)");
}

function roundTrip(sqlType, value, options = {}) {
  const db = Database.open(':memory:').exec(`CREATE TABLE t (v ${sqlType})`);
  db.prepare('INSERT INTO t VALUES (?)').run(value);
  const row = db.prepare('SELECT v FROM t', options).get();
  db.close();
  return row.v;
}

test('rows are objects keyed by column name, or arrays', () => {
  const db = shop();
  assert.deepEqual(db.prepare('SELECT id, name FROM items ORDER BY id').all(),
    [{ id: 1, name: 'lamp' }, { id: 2, name: 'desk' }]);
  assert.deepEqual(db.prepare('SELECT id, name FROM items ORDER BY id', { arrays: true }).get(),
    [1, 'lamp']);
  assert.equal(db.prepare('SELECT id FROM items WHERE id = 99').get(), undefined);
  assert.deepEqual([...db.prepare('SELECT id FROM items ORDER BY id').iterate()],
    [{ id: 1 }, { id: 2 }]);
});

test('a statement run again has the columns its table has now', () => {
  const db = shop();
  const select = db.prepare('SELECT * FROM items WHERE id = ?');
  for (let i = 0; i < 3; i++) {
    assert.deepEqual(select.all(1), [{ id: 1, name: 'lamp', price: '19.90' }]);
  }
  db.exec('ALTER TABLE items ADD COLUMN stock BIGINT');
  assert.deepEqual(select.all(2), [{ id: 2, name: 'desk', price: '120.00', stock: null }]);
  assert.deepEqual(select.get(1), { id: 1, name: 'lamp', price: '19.90', stock: null });
  assert.deepEqual(select.columns.map((c) => c.name), ['id', 'name', 'price', 'stock']);
});

test('the columns of a statement run again are new objects for each caller', () => {
  const select = shop().prepare('SELECT id FROM items WHERE id = ?');
  select.all(1);
  const first = select.columns;
  first[0].name = 'changed';
  select.all(2);
  assert.deepEqual(select.columns, [{ name: 'id', type: 'BIGINT' }]);
});

test('values cross unchanged', () => {
  const cases = [
    ['BOOLEAN', true, true],
    ['SMALLINT', -32768, -32768],
    ['BIGINT', 9007199254740991, 9007199254740991],
    ['DOUBLE', 0.1, 0.1],
    ['DOUBLE', 2.5, 2.5],
    ['TEXT', 'Zoë 🐘', 'Zoë 🐘'],
    ['TEXT', 'a\0b', 'a\0b'],
    ['BLOB', Buffer.from([0, 255]), Buffer.from([0, 255])],
    ['BLOB', new Uint8Array([1, 2]), Buffer.from([1, 2])],
    ['TEXT', null, null],
  ];
  for (const [sqlType, value, expected] of cases) {
    assert.deepEqual(roundTrip(sqlType, value), expected, `${sqlType} ${value}`);
  }
});

test('decimals, dates and times come back as their exact text', () => {
  assert.equal(roundTrip('DECIMAL(10, 2)', decimal('12.30')), '12.30');
  assert.equal(roundTrip('DATE', date('2026-12-24')), '2026-12-24');
  assert.equal(roundTrip('TIME', time('07:05:00.5')), '07:05:00.5');
  assert.equal(roundTrip('TIMESTAMP', timestamp('2026-12-24 18:30:00')), '2026-12-24 18:30:00');
  // A Date is an instant, stored in UTC.
  assert.equal(roundTrip('TIMESTAMP', new Date(Date.UTC(2026, 11, 24, 18, 30, 0, 250))),
    '2026-12-24 18:30:00.25');
  const db = shop();
  assert.equal(db.prepare('SELECT sum(price) * 3 AS total FROM items').get().total, '419.70');
});

test('integers beyond 2^53 - 1 throw a RangeError unless read as BigInt', () => {
  const db = Database.open(':memory:');
  assert.throws(() => db.prepare('SELECT 9007199254740993 AS big').get(), {
    name: 'RangeError',
    message: "the integer 9007199254740993 in the column big is beyond JavaScript's safe " +
      'integers (2^53 - 1); prepare the statement with { bigint: true } to read it',
  });
  assert.deepEqual(db.prepare('SELECT 9007199254740993 AS big', { bigint: true }).get(),
    { big: 9007199254740993n });
  assert.deepEqual(Database.open(':memory:', { bigint: true }).prepare('SELECT 1 AS one').get(),
    { one: 1n });
  assert.equal(roundTrip('BIGINT', 9007199254740993n, { bigint: true }), 9007199254740993n);
  assert.throws(() => db.prepare('SELECT ?').run(2n ** 63n), { code: 'DataError' });
});

test('whole numbers bind as BIGINT, others as DOUBLE', () => {
  const db = Database.open(':memory:');
  const columns = db.prepare('SELECT ? AS a, ? AS b');
  columns.run(3, 3.5);
  assert.deepEqual(columns.columns, [{ name: 'a', type: 'BIGINT' }, { name: 'b', type: 'DOUBLE' }]);
});

test('parameters in order, or by name', () => {
  const db = shop();
  const find = db.prepare('SELECT name FROM items WHERE id = :id OR name = :name ORDER BY id');
  assert.deepEqual(find.parameters, [':id', ':name']);
  assert.deepEqual(find.all({ id: 1, name: 'desk' }), [{ name: 'lamp' }, { name: 'desk' }]);
  assert.throws(() => find.all({ id: 1 }), { message: 'no value for the parameter :name' });
  assert.throws(() => db.prepare('SELECT ?, ?').get(1), {
    message: 'the statement has 2 parameters, but 1 values were given',
  });
  assert.throws(() => db.prepare('SELECT ?').get({ id: 1 }), {
    message: 'parameter 1 is positional: pass values in order',
  });
  assert.throws(() => db.prepare('SELECT ?').get(Symbol('no')), { code: 'InvalidArgument' });
});

test('run reports the rows it changed', () => {
  const db = shop();
  assert.deepEqual(db.prepare('UPDATE items SET price = price + 1').run(), { changes: 2 });
  assert.deepEqual(db.prepare('CREATE TABLE other (a BIGINT)').run(), { changes: -1 });
  assert.equal(db.changes, 2);
  const insert = db.prepare('INSERT INTO other VALUES (?)');
  insert.run(1);
  insert.run(2);
  assert.deepEqual(db.prepare('SELECT count(*) AS n FROM other').get(), { n: 2 });
});

test('runBatch runs every row as one statement: all of them, or none', () => {
  const db = shop();
  const insert = db.prepare('INSERT INTO items VALUES (?, ?, ?)');
  assert.deepEqual(insert.runBatch([[3, 'chair', decimal('45.00')], [4, 'shelf', 80]]),
    { changes: 2 });
  assert.throws(() => insert.runBatch([[5, 'rug', 1], [1, 'a second lamp', 1]]),
    { code: 'ConstraintViolation' });
  assert.deepEqual(insert.runBatch([]), { changes: 0 });
  const named = db.prepare('INSERT INTO items VALUES (:id, :name, 1)');
  named.runBatch([{ id: 6, name: 'stool' }, { name: 'bench', id: 7 }]);
  assert.deepEqual(db.prepare('SELECT name FROM items ORDER BY id').arrays().all().flat(),
    ['lamp', 'desk', 'chair', 'shelf', 'stool', 'bench']);
});

test('a row that can\'t be bound leaves nothing in the batch', () => {
  const db = shop();
  const insert = db.prepare('INSERT INTO items VALUES (?, ?, 1)');
  assert.throws(() => insert.runBatch([[3, 'chair'], [4, Symbol('no')]]), { code: 'InvalidArgument' });
  assert.throws(() => insert.runBatch([[5, 'rug'], [6]]), { code: 'InvalidArgument' });
  assert.throws(() => insert.runBatch('not rows'), { code: 'InvalidArgument' });
  insert.runBatch([[7, 'stool']]);
  assert.deepEqual(db.prepare('SELECT name FROM items ORDER BY id').arrays().all().flat(),
    ['lamp', 'desk', 'stool']);
});

// The C API takes lengths as int, so a longer value is refused rather than cut. The array is
// never written, so its zeroed pages cost address space only.
test('a value over 2 GiB is refused', () => {
  const db = Database.open(':memory:');
  assert.throws(() => db.prepare('SELECT ?').get(new Uint8Array(2 ** 31)),
                (error) => error instanceof MapsqlError && error.code === 'DataError' &&
                  error.message === "a value longer than 2147483647 bytes can't be bound");
  db.close();
});

test('errors are MapsqlErrors with code, errno and offset', () => {
  const db = shop();
  assert.throws(() => db.prepare('SELECT nope FROM items').get(), (error) => {
    assert.ok(error instanceof MapsqlError);
    assert.equal(error.message, 'there is no column nope');
    assert.equal(error.code, 'NotFound');
    assert.equal(error.errno, 2);
    assert.equal(error.offset, 7);
    return true;
  });
  assert.throws(() => db.exec("INSERT INTO items VALUES (1, 'again', 1)"),
    { code: 'ConstraintViolation' });
  assert.throws(() => db.exec('SELECT 1; SELECT FROM'), { code: 'SyntaxError' });
  assert.throws(() => Database.open('mapsql://nobody'), { code: 'InvalidArgument' });
});

test('closed databases and finalized statements refuse work', () => {
  const db = shop();
  const statement = db.prepare('SELECT 1');
  statement.finalize();
  assert.throws(() => statement.get(), { message: 'the statement is finalized' });
  const other = db.prepare('SELECT 1');
  db.close();
  db.close();
  assert.throws(() => other.get(), { message: 'the database is closed' });
  assert.throws(() => db.exec('SELECT 1'), { message: 'the database is closed' });
});

test('data survives reopening a file', () => {
  const directory = fs.mkdtempSync(path.join(os.tmpdir(), 'mapsql-node-'));
  const file = path.join(directory, 'shop.db');
  const db = Database.open(file).exec('CREATE TABLE kept (a BIGINT); INSERT INTO kept VALUES (7)');
  db.close();
  const reopened = Database.open(file);
  assert.deepEqual(reopened.prepare('SELECT a FROM kept').all(), [{ a: 7 }]);
  reopened.close(); // before deleting it: Windows can't delete a file that is open
  fs.rmSync(directory, { recursive: true, force: true });
});

test('transaction() commits, rolls back on a throw, and nests with savepoints', () => {
  const db = shop();
  const count = () => db.prepare('SELECT count(*) AS n FROM items').get().n;
  const insert = db.prepare('INSERT INTO items VALUES (?, ?, 1)');
  const addTwo = db.transaction((first, second) => {
    insert.run(first, 'a');
    insert.run(second, 'b');
    return 'added';
  });
  assert.equal(addTwo(3, 4), 'added');
  assert.equal(count(), 4);
  assert.throws(() => addTwo(5, 1), MapsqlError); // 1 is taken: both inserts undone
  assert.equal(count(), 4);
  assert.equal(db.inTransaction, false);
  const outer = db.transaction(() => {
    insert.run(6, 'c');
    assert.equal(db.inTransaction, true);
    assert.throws(() => addTwo(7, 1)); // the inner one rolls back to its savepoint
    insert.run(8, 'd');
  });
  outer();
  assert.deepEqual(db.prepare('SELECT id FROM items WHERE id > 4 ORDER BY id').all().map((r) => r.id),
    [6, 8]);
  db.close();
});

