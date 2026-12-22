'use strict';

// `storage.sql` of a Durable Object, under the TS_SQL_STORAGE autogate. It takes
// the place of the C++ SqlStorage and Cursor (src/workerd/api/sql.h), whose
// documentation of the API applies, and leaves everything but the API to the
// native SqlStorage::Handle: preparing and caching statements, running them, and
// converting values.
//
// Rows arrive in batches, as SqlStorage::Handle describes, and become objects here.
//
// DIFFERENCES FROM THE C++ IMPLEMENTATION
//
// - Each call has a frame of this module in its stack.
// - Changing the array that `columnNames` returned doesn't change the names of the
//   properties that later rows have.
// - Reading `rowsRead` or `rowsWritten` returns the counts from the last completed
//   step (even from another Durable Object or after the database is deleted). After
//   a failed fetch they stay at the counts from the last completed batch, and
//   during `toArray()` they advance up to a batch ahead of building rows.
// - `toArray()` reads a batch of up to 128 rows before it makes their objects, so a
//   runtime SQL error in a batch throws before an `Object.prototype` setter runs for
//   its earlier rows.
// - When such a setter throws during `toArray()`, the cursor fails as if reading a row
//   had, since the rest of the batch is lost. The C++ cursor carries on with the next row, as `next()`,
//   `one()` and the iterators do here too.
// - When such a setter calls `next()` during `toArray()`, it gets the row after the
//   batch, or done if there is none, rather than the next row.
// - More than 1,024 bindings throw a RangeError before the SQL is compiled.
// - If the application put an accessor for an index on Array.prototype, toArray()
//   calls it for the rows that it adds.

import type { SerializationHelpers } from '../serialization';
import type { StorageClassHelpers } from './storage-class';

const {
  ArrayPrototypePop,
  ArrayPrototypePush,
  Error: ErrorCtor,
  IteratorPrototype,
  ObjectDefineProperty,
  ObjectSetPrototypeOf,
  ReflectApply,
  ReflectSet,
  SymbolDispose,
  SymbolIterator,
  TypeError: TypeErrorCtor,
} = primordials;

const { markUncloneable }: SerializationHelpers = require('serialization');
const {
  defineStorageClass,
  illegalConstructor,
  illegalInvocation,
}: StorageClassHelpers = require('storage/storage-class');

const compatFlags = nativeOps('bootstrap').getCompatFlags();
const kExperimental = compatFlags['experimental'] === true;
const kFastJsgStruct = compatFlags['enable_fast_jsg_struct'] === true;

function doneResult(): { done: boolean; value?: unknown } {
  return kFastJsgStruct ? { done: true, value: undefined } : { done: true };
}

type Row = Record<string, unknown>;

interface IngestResult {
  remainder: string;
  rowsRead: number;
  rowsWritten: number;
  statementCount: number;
}

// SqlStorage::Handle and SqlStorage::Handle::Query, in src/workerd/api/sql.h.
interface Handle {
  exec(query: string, bindings: unknown[]): unknown[];
  ingest(query: string): IngestResult;
  setMaxPageCountForTest(count: unknown): void;
  getDatabaseSize(): number;
}
interface Query {
  fetch(maxRows: number): unknown[];
  close(): void;
  isOpen(): boolean;
}

// The most rows to fetch in one batch for toArray(). At most
// SqlStorage::Handle::MAX_FETCH_ROWS, which says how it was chosen.
const kBatchRows = 128;

// Only this module makes these classes' instances. It passes this to their
// constructors, which the application can call too.
const kInternal = {};

function setColumn(row: Row, name: string, value: unknown): void {
  // The row usually doesn't have the name yet, and a plain assignment is much faster
  // than ReflectSet. If the name is inherited, ReflectSet matches C++ JsObject::set:
  // it calls setters, and ignores a property that isn't writable rather than throwing.
  if (name in row) {
    ReflectSet(row, name, value);
  } else {
    row[name] = value;
  }
}

function toObject(names: readonly string[], values: readonly unknown[]): Row {
  const row: Row = {};
  for (let i = 0; i < names.length; i++) {
    setColumn(row, names[i] as string, values[i]);
  }
  return row;
}

// For the iterators, which this module gives a cursor.
let nextValues: (cursor: Cursor) => unknown[] | undefined;
let nextObject: (cursor: Cursor) => Row | undefined;

class Cursor {
  // The query, while it has rows that are still to be read. It is done once its last
  // row is read, so that its statement can be used again.
  #query: Query | undefined;
  #closed = false;
  // Whether an error ended the result early. Reading on must not look like the end
  // of the result, or an application that caught the error would miss rows.
  #failed = false;

  // The names of the columns. Other cursors have the same array.
  readonly #names: readonly string[];
  // What columnNames returns, which the application can change.
  #columnNames: string[] | undefined;
  #rowsRead = 0;
  #rowsWritten = 0;
  readonly #reusedCachedQuery: boolean;

  constructor(internal: unknown, batch: unknown[]) {
    if (internal !== kInternal) throw illegalConstructor();
    markUncloneable(this);
    this.#query = ArrayPrototypePop(batch) as Query | undefined;
    this.#takeCounts(batch);
    this.#reusedCachedQuery = ArrayPrototypePop(batch) as boolean;
    this.#names = ArrayPrototypePop(batch) as string[];
  }

  static #of(receiver: unknown): Cursor {
    if (
      typeof receiver !== 'object' ||
      receiver === null ||
      !(#query in receiver)
    ) {
      throw illegalInvocation();
    }
    return receiver;
  }

  static {
    nextValues = (cursor): unknown[] | undefined => {
      const query = cursor.#query;
      if (query === undefined) {
        cursor.#requireNotFailed();
        return undefined;
      }
      return cursor.#fetch(query, 1);
    };
    nextObject = (cursor): Row | undefined => {
      const values = nextValues(cursor);
      return values === undefined ? undefined : toObject(cursor.#names, values);
    };
  }

  #requireNotFailed(): void {
    if (this.#failed) {
      throw new ErrorCtor(
        'SQL cursor was closed by an earlier error, before the end of its results.'
      );
    }
  }

  // Gets the values of up to `maxRows` rows.
  #fetch(query: Query, maxRows: number): unknown[] {
    let batch: unknown[];
    try {
      batch = query.fetch(maxRows);
    } catch (error) {
      // An error in SQLite or the heap guard closed the query and ends the result.
      // Otherwise another Durable Object made the call, which must not have any effect.
      if (!query.isOpen()) {
        this.#query = undefined;
        this.#closed = true;
        this.#failed = true;
      }
      throw error;
    }
    if (ArrayPrototypePop(batch) !== true) {
      this.#query = undefined;
    }
    this.#takeCounts(batch);
    return batch;
  }

  #takeCounts(batch: unknown[]): void {
    this.#rowsWritten = ArrayPrototypePop(batch) as number;
    this.#rowsRead = ArrayPrototypePop(batch) as number;
  }

  // Appends the rows of a batch, which has only their values left, to `rows`.
  #pushObjects(values: readonly unknown[], rows: Row[]): void {
    const names = this.#names;
    const columns = names.length;
    for (let start = 0; start < values.length; start += columns) {
      if (this.#closed) return;
      const row: Row = {};
      for (let i = 0; i < columns; i++) {
        setColumn(row, names[i] as string, values[start + i]);
      }
      ArrayPrototypePush(rows, row);
    }
  }

  next(): { done: boolean; value?: unknown } {
    const value = nextObject(Cursor.#of(this));
    return value === undefined ? doneResult() : { done: false, value };
  }

  toArray(): Row[] {
    const cursor = Cursor.#of(this);
    const rows: Row[] = [];
    while (cursor.#query !== undefined) {
      const values = cursor.#fetch(cursor.#query, kBatchRows);
      try {
        cursor.#pushObjects(values, rows);
      } catch (error) {
        cursor.#end();
        cursor.#failed = true;
        throw error;
      }
    }
    cursor.#requireNotFailed();
    return rows;
  }

  one(): Row {
    const cursor = Cursor.#of(this);
    const value = nextObject(cursor);
    if (value === undefined) {
      throw new ErrorCtor(
        'Expected exactly one result from SQL query, but got no results.'
      );
    }
    if (cursor.#query !== undefined) {
      cursor.#end();
      throw new ErrorCtor(
        'Expected exactly one result from SQL query, but got multiple results.'
      );
    }
    return value;
  }

  #end(): void {
    const query = this.#query;
    if (query !== undefined) {
      query.close();
      this.#query = undefined;
    }
    this.#closed = true;
  }

  close(): void {
    const cursor = Cursor.#of(this);
    cursor.#end();
    cursor.#failed = false;
  }

  raw(): RawIterator {
    return new RawIterator(kInternal, Cursor.#of(this));
  }

  get columnNames(): string[] {
    const cursor = Cursor.#of(this);
    return (cursor.#columnNames ??= ReflectApply(
      arrayOf,
      undefined,
      cursor.#names
    ));
  }
  get rowsRead(): number {
    return Cursor.#of(this).#rowsRead;
  }
  get rowsWritten(): number {
    return Cursor.#of(this).#rowsWritten;
  }
  get reusedCachedQueryForTest(): boolean {
    return Cursor.#of(this).#reusedCachedQuery;
  }

  [SymbolIterator](): RowIterator {
    return new RowIterator(kInternal, Cursor.#of(this));
  }
  [SymbolDispose](): void {
    const cursor = Cursor.#of(this);
    cursor.#end();
    cursor.#failed = false;
  }
}
if (!kExperimental) {
  delete (Cursor.prototype as { reusedCachedQueryForTest?: unknown })
    .reusedCachedQueryForTest;
}
defineStorageClass(Cursor, 'Cursor', { __proto__: null });

// A copy of an array. Array.prototype.slice() would look up a constructor on the
// way, which can be the application's.
function arrayOf(...elements: string[]): string[] {
  return elements;
}

// The rows as objects.
class RowIterator {
  readonly #cursor: Cursor;
  constructor(internal: unknown, cursor: Cursor) {
    if (internal !== kInternal) throw illegalConstructor();
    markUncloneable(this);
    this.#cursor = cursor;
  }
  static #of(receiver: unknown): RowIterator {
    if (
      typeof receiver !== 'object' ||
      receiver === null ||
      !(#cursor in receiver)
    ) {
      throw illegalInvocation();
    }
    return receiver;
  }
  next(): { done: boolean; value?: unknown } {
    const value = nextObject(RowIterator.#of(this).#cursor);
    return value === undefined ? doneResult() : { done: false, value };
  }
  [SymbolIterator](): RowIterator {
    return RowIterator.#of(this);
  }
}
ObjectSetPrototypeOf(RowIterator.prototype, IteratorPrototype);
defineStorageClass(RowIterator, 'RowIterator', { __proto__: null });

// The rows as arrays.
class RawIterator {
  readonly #cursor: Cursor;
  constructor(internal: unknown, cursor: Cursor) {
    if (internal !== kInternal) throw illegalConstructor();
    markUncloneable(this);
    this.#cursor = cursor;
  }
  static #of(receiver: unknown): RawIterator {
    if (
      typeof receiver !== 'object' ||
      receiver === null ||
      !(#cursor in receiver)
    ) {
      throw illegalInvocation();
    }
    return receiver;
  }
  next(): { done: boolean; value?: unknown } {
    const value = nextValues(RawIterator.#of(this).#cursor);
    return value === undefined ? doneResult() : { done: false, value };
  }
  [SymbolIterator](): RawIterator {
    return RawIterator.#of(this);
  }
}
ObjectSetPrototypeOf(RawIterator.prototype, IteratorPrototype);
defineStorageClass(RawIterator, 'RawIterator', { __proto__: null });

// The prototype of the functions that prepare() returns.
class PreparedStatement {
  constructor() {
    throw illegalConstructor();
  }
}
defineStorageClass(PreparedStatement, 'Statement', { __proto__: null });

// The argument of `method`, which must have one, as JSG converts it. ToString()
// throws for a Symbol itself, unlike String().
function toText(
  method: string,
  type: string,
  count: number,
  value: unknown
): string {
  if (count < 1) throw missingArgument(method, type);
  return typeof value === 'string' ? value : `${value as string}`;
}

function missingArgument(method: string, type: string): TypeError {
  return new TypeErrorCtor(
    `Failed to execute '${method}' on 'SqlStorage': ` +
      `parameter 1 is not of type '${type}'.`
  );
}

class SqlStorage {
  readonly #handle: Handle;

  constructor(internal: unknown, handle: Handle) {
    if (internal !== kInternal) throw illegalConstructor();
    markUncloneable(this);
    this.#handle = handle;
  }

  static #of(receiver: unknown): Handle {
    if (
      typeof receiver !== 'object' ||
      receiver === null ||
      !(#handle in receiver)
    ) {
      throw illegalInvocation();
    }
    return receiver.#handle;
  }

  exec(query?: unknown, ...bindings: unknown[]): Cursor {
    const handle = SqlStorage.#of(this);
    const text = toText('exec', 'String', arguments.length, query);
    return new Cursor(kInternal, handle.exec(text, bindings));
  }

  get databaseSize(): number {
    return SqlStorage.#of(this).getDatabaseSize();
  }

  // Only with the experimental flag.

  prepare(query?: unknown): (...bindings: unknown[]) => Cursor {
    const handle = SqlStorage.#of(this);
    const text = toText('prepare', 'String', arguments.length, query);
    const statement = (...bindings: unknown[]): Cursor =>
      new Cursor(kInternal, handle.exec(text, bindings));
    ObjectSetPrototypeOf(statement, PreparedStatement.prototype);
    return statement;
  }

  ingest(query?: unknown): IngestResult {
    const handle = SqlStorage.#of(this);
    return handle.ingest(toText('ingest', 'string', arguments.length, query));
  }

  setMaxPageCountForTest(count?: unknown): void {
    const handle = SqlStorage.#of(this);
    if (arguments.length < 1) {
      throw missingArgument('setMaxPageCountForTest', 'integer');
    }
    handle.setMaxPageCountForTest(count);
  }
}
if (!kExperimental) {
  const prototype = SqlStorage.prototype as unknown as Record<string, unknown>;
  delete prototype['prepare'];
  delete prototype['ingest'];
  delete prototype['setMaxPageCountForTest'];
}
defineStorageClass(SqlStorage, 'SqlStorage', {
  __proto__: null,
  exec: 1,
  prepare: 1,
  ingest: 1,
  setMaxPageCountForTest: 1,
});

function defineNestedClass(name: string, value: unknown): void {
  ObjectDefineProperty(SqlStorage.prototype, name, {
    __proto__: null,
    value,
    writable: true,
    enumerable: true,
    configurable: true,
  });
}
defineNestedClass('Cursor', Cursor);
defineNestedClass('Statement', PreparedStatement);

// Called by DurableObjectStorage::getSql().
function createSqlStorage(handle: Handle): SqlStorage {
  return new SqlStorage(kInternal, handle);
}

export type SqlModule = { createSqlStorage: typeof createSqlStorage };

module.exports = { createSqlStorage };
