// Types for MapSQL's JavaScript binding (index.js). See docs/reference/bindings.md.

/** A value a parameter takes. Numbers bind as BIGINT when whole and safe, else DOUBLE; a Date
 * binds as a TIMESTAMP in UTC; Typed values (decimal(), date(), ...) as their type. */
export type BindValue =
  | null | undefined | boolean | number | bigint | string
  | Uint8Array | ArrayBuffer | DataView | Date | Typed;

/** A value a row holds: DECIMAL, DATE, TIME and TIMESTAMP come back as their exact text, BLOBs
 * as Buffers, and integers as numbers (or BigInts with the bigint option). */
export type Value = null | boolean | number | bigint | string | Buffer;

export type Row = Record<string, Value>;

export interface DatabaseOptions {
  /** For a mapsql:// URI. */
  password?: string;
  /** Read every BIGINT as a BigInt. Without it, an integer beyond 2^53 - 1 throws a RangeError. */
  bigint?: boolean;
}

export interface StatementOptions {
  bigint?: boolean;
  /** Rows as arrays instead of objects. */
  arrays?: boolean;
}

export declare class MapsqlError extends Error {
  /** The error's name: 'ConstraintViolation', 'SyntaxError', ... */
  code: string;
  /** The C API's result code. */
  errno: number;
  /** The byte offset in the statement the error is about, or -1. */
  offset: number;
}

export declare class Typed {
  constructor(type: 'BOOLEAN' | 'SMALLINT' | 'INTEGER' | 'BIGINT' | 'REAL' | 'DOUBLE' | 'DECIMAL'
    | 'TEXT' | 'BLOB' | 'DATE' | 'TIME' | 'TIMESTAMP', text: string);
  readonly type: string;
  readonly text: string;
}

export declare function decimal(text: string): Typed;
export declare function date(text: string): Typed;
export declare function time(text: string): Typed;
export declare function timestamp(text: string): Typed;

export declare class Statement {
  readonly database: Database;
  readonly sql: string;
  /** Each parameter's name (':name'), or null for a positional one. */
  readonly parameters: (string | null)[];
  readonly columns: { name: string; type: string }[];
  bigint(on?: boolean): this;
  arrays(on?: boolean): this;
  /** Values in order, or one object for :name parameters. */
  run(...values: BindValue[] | [Record<string, BindValue>]): { changes: number };
  get(...values: BindValue[] | [Record<string, BindValue>]): Row | Value[] | undefined;
  all(...values: BindValue[] | [Record<string, BindValue>]): (Row | Value[])[];
  iterate(...values: BindValue[] | [Record<string, BindValue>]): IterableIterator<Row | Value[]>;
  /** Runs it for every row, as one statement (all of them or none): rows of values in order, or
   * objects for :name parameters. `changes` is the rows changed in all. */
  runBatch(rows: (BindValue[] | Record<string, BindValue>)[]): { changes: number };
  finalize(): void;
}

export declare class Database {
  static open(uri: string, options?: DatabaseOptions): Database;
  exec(sql: string): this;
  prepare(sql: string, options?: StatementOptions): Statement;
  readonly changes: number;
  /** Whether a BEGIN waits for its COMMIT or ROLLBACK. */
  readonly inTransaction: boolean;
  /** fn wrapped in BEGIN ... COMMIT (a savepoint when nested), rolled back if it throws. */
  transaction<A extends unknown[], R>(fn: (...args: A) => R): (...args: A) => R;
  close(): void;
}

export declare const version: string;
