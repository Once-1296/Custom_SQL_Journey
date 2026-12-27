'use strict';
// Web analytics on one table of page views, which arrive in time order and are read back as
// dashboards: views per page in the last hour, the busiest countries today, how long pages take.
// The same events and queries run on MapSQL (row layout; column layout with a zone map on the
// time) and on Node's built-in SQLite, at growing sizes, so you can see how each scales.
//
//     node analytics.js [EVENTS ...]        (default: 100000 1000000)
//
// MapSQL comes from the release bundle: set MAPSQL_NODE (the folder with index.js), or install
// it as the package "@once-1296/mapsql". The files go in ./analytics_data, on a real disk.

const fs = require('node:fs');
const path = require('node:path');
const { DatabaseSync } = require('node:sqlite');
const mapsql = require(process.env.MAPSQL_NODE || '@once-1296/mapsql');

const DATA = path.join(process.cwd(), 'analytics_data');
const PAGES = 500;
const COUNTRIES = ['br', 'ca', 'de', 'fr', 'gb', 'in', 'jp', 'mx', 'us', 'za'];
const EVENTS_PER_SECOND = 20;

// The same small surface over both engines: exec, run a prepared statement, read rows.
function openMapsql(file, layout) {
  const db = mapsql.Database.open(`file:${file}`);
  return {
    name: `MapSQL ${layout}`,
    exec: (sql) => db.exec(sql),
    prepare: (sql) => {
      const statement = db.prepare(sql);
      return { run: (...args) => statement.run(...args), all: (...args) => statement.all(...args) };
    },
    transaction: (fn) => db.transaction(fn)(),
    layout: layout === 'column' ? ' USING COLUMN' : '',
    timeIndex: layout === 'column' ? 'CREATE INDEX views_ts ON views USING zonemap (ts)' : null,
    close: () => db.close(),
  };
}

function openSqlite(file) {
  const db = new DatabaseSync(file);
  db.exec('PRAGMA journal_mode = WAL; PRAGMA synchronous = FULL');
  return {
    name: 'node:sqlite',
    exec: (sql) => db.exec(sql),
    prepare: (sql) => {
      const statement = db.prepare(sql);
      return { run: (...args) => statement.run(...args), all: (...args) => statement.all(...args) };
    },
    transaction: (fn) => {
      db.exec('BEGIN');
      try { fn(); db.exec('COMMIT'); } catch (error) { db.exec('ROLLBACK'); throw error; }
    },
    layout: '',
    timeIndex: 'CREATE INDEX views_ts ON views (ts)',
    close: () => db.close(),
  };
}

// A deterministic stream of events, so every engine stores the same ones.
function* events(count) {
  let seed = 1226;
  const next = () => (seed = (seed * 1103515245 + 12345) % 2147483648);
  for (let i = 0; i < count; i++) {
    yield [Math.floor(i / EVENTS_PER_SECOND), next() % PAGES, COUNTRIES[next() % COUNTRIES.length],
      20 + (next() % 2000), 1000 + (next() % 200000)];
  }
}

function time(fn) {
  const start = process.hrtime.bigint();
  const result = fn();
  return [Number(process.hrtime.bigint() - start) / 1e6, result];
}

function run(engine, count) {
  engine.exec('CREATE TABLE views (ts BIGINT NOT NULL, page BIGINT NOT NULL, country TEXT NOT NULL,'
    + ' load_ms BIGINT NOT NULL, bytes BIGINT NOT NULL)' + engine.layout);
  if (engine.timeIndex) engine.exec(engine.timeIndex);
  const insert = engine.prepare('INSERT INTO views VALUES (?, ?, ?, ?, ?)');
  // Ingest in batches of 5,000 events per transaction, as a collector would.
  const [ingestMs] = time(() => {
    const batch = [];
    for (const event of events(count)) {
      batch.push(event);
      if (batch.length === 5000) {
        engine.transaction(() => { for (const row of batch) insert.run(...row); });
        batch.length = 0;
      }
    }
    if (batch.length) engine.transaction(() => { for (const row of batch) insert.run(...row); });
  });
  const end = Math.floor(count / EVENTS_PER_SECOND);
  const lastHour = engine.prepare('SELECT page, count(*) AS views FROM views'
    + ' WHERE ts BETWEEN ? AND ? GROUP BY page ORDER BY views DESC, page LIMIT 5');
  const countries = engine.prepare('SELECT country, count(*) AS views, sum(bytes) AS bytes'
    + ' FROM views GROUP BY country ORDER BY views DESC, country');
  const slowPages = engine.prepare('SELECT page, avg(load_ms) AS ms FROM views'
    + ' WHERE load_ms > 1500 GROUP BY page ORDER BY ms DESC, page LIMIT 5');
  const repeat = (statement, args, times) => {
    let rows;
    const [ms] = time(() => { for (let i = 0; i < times; i++) rows = statement.all(...args); });
    return [ms / times, rows];
  };
  const [hourMs, hour] = repeat(lastHour, [end - 3600, end], 20);
  const [countriesMs, byCountry] = repeat(countries, [], 5);
  const [slowMs, slow] = repeat(slowPages, [], 5);
  return {
    timings: { ingest: count / (ingestMs / 1000), hourMs, countriesMs, slowMs },
    answers: JSON.stringify([hour, byCountry, slow], (key, value) =>
      typeof value === 'number' && !Number.isInteger(value) ? Number(value.toFixed(6)) : value),
  };
}

function main(sizes) {
  for (const count of sizes) {
    console.log(`\n### ${count.toLocaleString('en')} page views\n`);
    console.log('| Engine | ingest (events/s) | last hour by page (ms) | by country (ms) | slow pages (ms) |');
    console.log('|---|---:|---:|---:|---:|');
    const answers = new Set();
    for (const open of [
      (file) => openMapsql(file, 'row'),
      (file) => openMapsql(file, 'column'),
      (file) => openSqlite(file),
    ]) {
      fs.rmSync(DATA, { recursive: true, force: true });
      fs.mkdirSync(DATA);
      const engine = open(path.join(DATA, 'views.db'));
      const { timings, answers: answer } = run(engine, count);
      engine.close();
      answers.add(answer);
      console.log(`| ${engine.name} | ${Math.round(timings.ingest).toLocaleString('en')} |`
        + ` ${timings.hourMs.toFixed(2)} | ${timings.countriesMs.toFixed(1)} | ${timings.slowMs.toFixed(1)} |`);
    }
    console.log(`\nThe same answers everywhere: ${answers.size === 1 ? 'yes' : 'NO'}`);
  }
  fs.rmSync(DATA, { recursive: true, force: true });
}

const sizes = process.argv.slice(2).map(Number);
main(sizes.length ? sizes : [100000, 1000000]);
