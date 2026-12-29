// The bindings benchmark in JavaScript (Node): MapSQL's binding against better-sqlite3.
//
//     node bench.mjs mapsql|sqlite DB SPEC
//
// SPEC and the output as bench.py's. MAPSQL_NODE_PACKAGE names the staged MapSQL package, and
// BETTER_SQLITE3 the better-sqlite3 package to load.
import { createRequire } from 'node:module';
import { readFileSync } from 'node:fs';

const require = createRequire(import.meta.url);
const [store, path, spec] = process.argv.slice(2);
const db = store === 'mapsql'
  ? require(process.env.MAPSQL_NODE_PACKAGE).Database.open(path)
  : new (require(process.env.BETTER_SQLITE3))(path);

for (const line of readFileSync(spec, 'utf8').split('\n').filter((l) => l)) {
  const [name, params, transaction, sql] = line.split('\t');
  const values = params === '-' ? [[]] : readFileSync(params, 'utf8').split('\n').filter((v) => v)
    .map((v) => [Number(v)]);
  const statement = db.prepare(sql);
  // all() for a query, run() for a change (better-sqlite3 refuses all() on a change).
  const reads = /^\s*SELECT/i.test(sql);
  let best = Infinity, rows = 0, checksum = 0;
  for (let pass = 0; pass < 3; pass++) {
    rows = 0; checksum = 0;
    const start = process.hrtime.bigint();
    if (transaction === '1') db.exec('BEGIN');
    for (const value of values) {
      if (!reads) {
        statement.run(...value);
        continue;
      }
      for (const row of statement.all(...value)) {
        rows++;
        const first = Object.values(row)[0];
        if (typeof first === 'number') checksum += first;
      }
    }
    if (transaction === '1') db.exec('COMMIT');
    best = Math.min(best, Number(process.hrtime.bigint() - start) / 1e9);
  }
  console.log(`${name}\t${best.toFixed(6)}\t${rows}\t${checksum}`);
}
