interface SqlStorage {
  exec<T extends Record<string, SqlStorageValue>>(
    query: string,
    ...bindings: any[]
  ): SqlStorageCursor<T>;
  get databaseSize(): number;
  Cursor: typeof SqlStorageCursor;
  Statement: typeof SqlStorageStatement;
}
declare abstract class SqlStorageStatement {}
type SqlStorageValue = ArrayBuffer | string | number | null;
// Extends `Disposable` because TypeScript before 5.2 has no `Symbol.dispose`.
interface SqlStorageCursor<
  T extends Record<string, SqlStorageValue>,
> extends Disposable {}
declare abstract class SqlStorageCursor<
  T extends Record<string, SqlStorageValue>,
> {
  next(): IteratorResult<T, undefined>;
  toArray(): T[];
  one(): T;
  close(): void;
  raw<U extends SqlStorageValue[]>(): IterableIterator<U>;
  columnNames: string[];
  get rowsRead(): number;
  get rowsWritten(): number;
  [Symbol.iterator](): IterableIterator<T>;
}
