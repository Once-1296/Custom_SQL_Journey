'use strict';
// MapSQL for JavaScript: Node, Bun and Deno, through the Node-API addon in src/addon.c.
//
//   const { Database, decimal } = require('@once-1296/mapsql');
//   const db = Database.open('file:shop.db');
//   db.exec('CREATE TABLE items (id BIGINT PRIMARY KEY, price DECIMAL(8, 2))');
//   db.prepare('INSERT INTO items VALUES (?, ?)').run(1, decimal('19.90'));
//   for (const item of db.prepare('SELECT id, price FROM items').iterate()) console.log(item);
//
// The calls are synchronous, like the C API's. See docs/reference/bindings.md.

const native = require(require('./addon-path.js').addonPath());

// The C API's type numbers (mapsql.h).
const TYPES = {
  BOOLEAN: 1, SMALLINT: 2, INTEGER: 3, BIGINT: 4, REAL: 5, DOUBLE: 6, DECIMAL: 7, TEXT: 8,
  BLOB: 10, DATE: 11, TIME: 12, TIMESTAMP: 13,
};

/** Every error MapSQL reports: `code` is its name ('ConstraintViolation'), `errno` the C API's
 * number, `offset` the byte offset in the statement it is about (-1 for none). */
class MapsqlError extends Error {
  constructor(message) {
    super(message);
    this.name = 'MapsqlError';
  }
}
native.setErrorClass(MapsqlError);

function misuse(message) {
  const error = new MapsqlError(message);
  error.code = 'InvalidArgument';
  error.errno = 11;
  error.offset = -1;
  return error;
}

/** A value of a MapSQL type written as text, for types JavaScript lacks: see decimal() etc. */
class Typed {
  constructor(type, text) {
    if (!(type in TYPES)) throw misuse(`there is no type ${type}`);
    this.type = type;
    this.text = String(text);
  }
}

/** An exact DECIMAL, from its text: decimal('19.99'). */
const decimal = (text) => new Typed('DECIMAL', text);
/** A DATE, from 'YYYY-MM-DD'. */
const date = (text) => new Typed('DATE', text);
/** A TIME, from 'HH:MM:SS[.ffffff]'. */
const time = (text) => new Typed('TIME', text);
/** A TIMESTAMP, from 'YYYY-MM-DD HH:MM:SS[.ffffff]'. */
const timestamp = (text) => new Typed('TIMESTAMP', text);

function bindOne(handle, index, value) {
  if (value instanceof Typed) {
    native.bindTyped(handle, index, TYPES[value.type], value.text);
  } else if (value instanceof Date) {
    // A Date is an instant: it binds as a TIMESTAMP in UTC.
    native.bindTyped(handle, index, TYPES.TIMESTAMP, value.toISOString().replace('T', ' ').replace('Z', ''));
  } else {
    native.bind(handle, index, value);
  }
}

function isPlainObject(value) {
  if (value === null || typeof value !== 'object') return false;
  const prototype = Object.getPrototypeOf(value);
  return prototype === Object.prototype || prototype === null;
}

class Statement {
  constructor(database, handle, sql, options) {
    this.database = database;
    this.sql = sql;
    this._handle = handle;
    this._bigint = Boolean(options.bigint);
    this._arrays = Boolean(options.arrays);
    this._names = native.parameterNames(handle);
  }

  /** Reads BIGINTs as BigInt (true) or as numbers that must be safe (false). */
  bigint(on = true) {
    this._bigint = Boolean(on);
    return this;
  }

  /** Rows as arrays (true) instead of objects keyed by column name. */
  arrays(on = true) {
    this._arrays = Boolean(on);
    return this;
  }

  /** The parameters' names (':name'), or null for positional ones, by number from 1. */
  get parameters() {
    return this._names.slice();
  }

  // Binds positional values, or one plain object for :name parameters (keys without the colon).
  _bind(values) {
    native.reset(this._handle);
    this._bindValues(values);
  }

  // _bind without the reset, which would drop a batch being built.
  _bindValues(values) {
    const handle = this._handle;
    native.clearBindings(handle);
    if (values.length === 1 && isPlainObject(values[0])) {
      const named = values[0];
      this._names.forEach((name, i) => {
        if (name === null) throw misuse(`parameter ${i + 1} is positional: pass values in order`);
        const key = name.slice(1);
        if (!(key in named)) throw misuse(`no value for the parameter ${name}`);
        bindOne(handle, i + 1, named[key]);
      });
      return;
    }
    if (values.length !== this._names.length) {
      throw misuse(`the statement has ${this._names.length} parameters, but ${values.length} values were given`);
    }
    for (let i = 0; i < values.length; i++) bindOne(handle, i + 1, values[i]);
  }

  _row(values) {
    if (values === null || this._arrays) return values;
    const keys = this._keys;
    const row = {};
    for (let i = 0; i < keys.length; i++) row[keys[i]] = values[i];
    return row;
  }

  _start(values) {
    this._bind(values);
    const first = native.step(this._handle, this._bigint);
    // The addon gives the same array again while the columns stay the same.
    const columns = native.columns(this._handle);
    if (columns !== this._columns) {
      this._columns = columns;
      this._keys = columns.map(([name]) => name);
    }
    return first;
  }

  /** Runs it, returning { changes }: rows changed, or -1 for a statement that changes none. */
  run(...values) {
    this._start(values);
    return { changes: native.statementChanges(this._handle) };
  }

  /**
   * Runs it once for each of `rows`, in order, as one statement: every row, or if one fails none
   * of them. A row is an array of values in order, or a plain object for :name parameters. An
   * INSERT ... VALUES (?, ...) takes the whole batch in one run, much faster than run() per row.
   * Returns { changes }: the rows changed in all.
   */
  runBatch(rows) {
    if (!Array.isArray(rows)) throw misuse('runBatch takes an array of rows');
    const handle = this._handle;
    native.reset(handle);
    try {
      for (const row of rows) {
        this._bindValues(Array.isArray(row) ? row : [row]);
        native.addBatch(handle);
      }
    } catch (error) {
      native.reset(handle); // drops the rows added before the one that failed
      throw error;
    }
    return { changes: native.runBatch(handle) };
  }

  /** The first row, or undefined. */
  get(...values) {
    const first = this._start(values);
    return first === null ? undefined : this._row(first);
  }

  /** Every row. */
  all(...values) {
    const rows = [];
    // A loop rather than iterate(): a generator costs more than the rows of a lookup.
    for (let next = this._start(values); next !== null; next = native.step(this._handle, this._bigint)) {
      rows.push(this._row(next));
    }
    return rows;
  }

  /** The rows, one at a time. */
  *iterate(...values) {
    let next = this._start(values);
    while (next !== null) {
      yield this._row(next);
      next = native.step(this._handle, this._bigint);
    }
  }

  /** [{ name, type }] for the columns ('DECIMAL(10, 2)' and so on); after it has run. */
  get columns() {
    return (this._columns || native.columns(this._handle)).map(([name, type]) => ({ name, type }));
  }

  /** Frees it now rather than when it is collected. */
  finalize() {
    native.finalize(this._handle);
  }
}

class Database {
  /** Opens file:PATH, PATH, :memory: or mapsql://USER@HOST[:PORT] (with options.password).
   * options.bigint makes every statement read BIGINTs as BigInt. */
  static open(uri, options = {}) {
    return new Database(native.open(String(uri), options.password ?? null), options);
  }

  constructor(handle, options) {
    this._handle = handle;
    this._bigint = Boolean(options.bigint);
  }

  /** Runs every statement of a script. */
  exec(sql) {
    native.exec(this._handle, String(sql));
    return this;
  }

  /** Prepares one statement; options { bigint, arrays }. */
  prepare(sql, options = {}) {
    return new Statement(this, native.prepare(this._handle, String(sql)), sql, {
      bigint: options.bigint ?? this._bigint,
      arrays: options.arrays,
    });
  }

  /** Rows changed by the last INSERT, UPDATE or DELETE. */
  get changes() {
    return native.changes(this._handle);
  }

  /** Whether a BEGIN waits for its COMMIT or ROLLBACK. */
  get inTransaction() {
    return native.inTransaction(this._handle);
  }

  /** Wraps fn in a transaction, as better-sqlite3 does: calling the returned function runs fn
   * between BEGIN and COMMIT, or rolls back and rethrows if fn throws. Called inside another
   * transaction, it uses a savepoint instead, so transactions nest. */
  transaction(fn) {
    if (typeof fn !== 'function') {
      throw new TypeError('transaction() needs a function');
    }
    const db = this;
    return function (...args) {
      const nested = db.inTransaction;
      const name = `mapsql_js_${db._savepoints = (db._savepoints ?? 0) + 1}`;
      db.exec(nested ? `SAVEPOINT ${name}` : 'BEGIN');
      try {
        const result = fn.apply(this, args);
        db.exec(nested ? `RELEASE ${name}` : 'COMMIT');
        return result;
      } catch (error) {
        if (db.inTransaction) {
          db.exec(nested ? `ROLLBACK TO ${name}; RELEASE ${name}` : 'ROLLBACK');
        }
        throw error;
      } finally {
        db._savepoints -= 1;
      }
    };
  }

  /** Closes it (twice is fine); its statements stop working. */
  close() {
    native.close(this._handle);
  }
}

module.exports = {
  Database, Statement, MapsqlError, Typed, decimal, date, time, timestamp,
  version: native.version(),
};
