// Copyright (c) 2017-2022 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#pragma once

#include <workerd/api/actor-state.h>
#include <workerd/io/compatibility-date.capnp.h>
#include <workerd/io/io-context.h>
#include <workerd/jsg/jsg.h>
#include <workerd/util/sqlite.h>

namespace workerd::api {

class SqlStorageRegulator: public SqliteDatabase::Regulator {
 public:
  bool isAllowedName(kj::StringPtr name) const override;
  bool isAllowedTrigger(kj::StringPtr name) const override;
  void onError(kj::Maybe<int> sqliteErrorCode, kj::StringPtr message) const override;
  bool allowTransactions() const override;
  bool shouldAddQueryStats() const override;
};

class SqlStorage final: public jsg::Object {
 public:
  SqlStorage(jsg::Ref<DurableObjectStorage> storage);
  ~SqlStorage();

  using BindingValue = kj::Maybe<kj::OneOf<kj::Array<const byte>, kj::String, double>>;

  class Cursor;
  class Handle;
  class Statement;
  struct IngestResult;

  // One value returned from SQL. Note that we intentionally return StringPtr instead of String
  // because we know that the underlying buffer returned by SQLite will be valid long enough to be
  // converted by JSG into a V8 string. For byte arrays, on the other hand, we pass ownership to
  // JSG, which does not need to make a copy.
  using SqlValue = kj::Maybe<kj::OneOf<kj::Array<byte>, kj::StringPtr, double>>;

  jsg::Ref<Cursor> exec(jsg::Lock& js, jsg::JsString query, jsg::Arguments<BindingValue> bindings);
  IngestResult ingest(jsg::Lock& js, kj::String query);
  void setMaxPageCountForTest(jsg::Lock& js, int count);

  jsg::Ref<Statement> prepare(jsg::Lock& js, jsg::JsString query);

  double getDatabaseSize(jsg::Lock& js);

  JSG_RESOURCE_TYPE(SqlStorage, CompatibilityFlags::Reader flags) {
    JSG_METHOD(exec);

    if (flags.getWorkerdExperimental()) {
      // Prepared statement API is experimental-only and deprecated. exec() will automatically
      // handle caching prepared statements, so apps don't need to worry about it.
      JSG_METHOD(prepare);

      // 'ingest' functionality is still experimental-only
      JSG_METHOD(ingest);

      JSG_METHOD(setMaxPageCountForTest);
    }

    JSG_READONLY_PROTOTYPE_PROPERTY(databaseSize, getDatabaseSize);

    JSG_NESTED_TYPE(Cursor);
    JSG_NESTED_TYPE(Statement);

    JSG_TS_OVERRIDE({
      exec<T extends Record<string, SqlStorageValue>>(query: string, ...bindings: any[]): SqlStorageCursor<T>
    });
  }

  void visitForMemoryInfo(jsg::MemoryTracker& tracker) const;

 private:
  void visitForGc(jsg::GcVisitor& visitor) {
    visitor.visit(storage);
  }

  static constexpr SqlStorageRegulator regulator;

  SqliteDatabase& getDb(jsg::Lock& js) {
    return storage->getSqliteDb(js);
  }

  jsg::Ref<DurableObjectStorage> storage;

  kj::Maybe<uint> pageSize;
  kj::Maybe<IoOwn<SqliteDatabase::Statement>> pragmaPageCount;
  kj::Maybe<IoOwn<SqliteDatabase::Statement>> pragmaGetMaxPageCount;

  // A statement in the statement cache.
  struct CachedStatement: public kj::Refcounted {
    jsg::HashableV8Ref<v8::String> query;
    size_t statementSize;
    SqliteDatabase::Statement statement;
    kj::ListLink<CachedStatement> lruLink;
    uint useCount = 0;

    // The names of the statement's columns when it last ran. See Handle::getColumnNames().
    struct ColumnNames {
      kj::Array<kj::String> text;
      jsg::V8Ref<v8::Array> array;
      size_t bytes = 0;
    };
    kj::Maybe<ColumnNames> columnNames;

    CachedStatement(jsg::Lock& js,
        SqlStorage& sqlStorage,
        SqliteDatabase& db,
        jsg::JsString jsQuery,
        kj::String kjQuery)
        : query(js.v8Isolate, jsQuery),
          statementSize(kjQuery.size()),
          statement(db.prepareMulti(regulator, kj::mv(kjQuery))) {}
  };

  class StatementCacheCallbacks {
   public:
    inline const jsg::HashableV8Ref<v8::String>& keyForRow(
        const kj::Rc<CachedStatement>& entry) const {
      return entry->query;
    }

    inline bool matches(const kj::Rc<CachedStatement>& entry, jsg::JsString key) const {
      return entry->query == key;
    }
    inline bool matches(
        const kj::Rc<CachedStatement>& entry, const jsg::HashableV8Ref<v8::String>& key) const {
      return entry->query == key;
    }

    inline auto hashCode(jsg::JsString key) const {
      return key.hashCode();
    }
    inline auto hashCode(const jsg::HashableV8Ref<v8::String>& key) const {
      return key.hashCode();
    }
  };

  // We can't quite just use kj::HashMap here because we want the table key to be
  // `CachedStatement::query`, which is a member of the refcounted object.
  using StatementMap = kj::Table<kj::Rc<CachedStatement>, kj::HashIndex<StatementCacheCallbacks>>;

  struct StatementCache {
    StatementMap map;
    kj::List<CachedStatement, &CachedStatement::lruLink> lru;
    size_t totalSize = 0;

    ~StatementCache() noexcept(false);
  };
  IoOwn<StatementCache> statementCache;

  // Returns the cached statement for `querySql`, which must be internalized, as the most recently
  // used one. If it is shared, a cursor is using it.
  kj::Rc<CachedStatement>& getCachedStatement(
      jsg::Lock& js, SqliteDatabase& db, jsg::JsString querySql);

  // Drops the least recently used statements while the cache is too big.
  void trimStatementCache(jsg::Lock& js);

  template <size_t size, typename... Params>
  SqliteDatabase::Query execMemoized(SqliteDatabase& db,
      kj::Maybe<IoOwn<SqliteDatabase::Statement>>& slot,
      const char (&sqlCode)[size],
      Params&&... params) {
    // Run a (trusted) statement, preparing it on the first call and reusing the prepared version
    // for future calls.

    SqliteDatabase::Statement* stmt;
    KJ_IF_SOME(s, slot) {
      stmt = &*s;
    } else {
      stmt = &*slot.emplace(IoContext::current().addObject(kj::heap(db.prepare(sqlCode))));
    }
    return stmt->run(kj::fwd<Params>(params)...);
  }

  uint64_t getPageSize(SqliteDatabase& db) {
    KJ_IF_SOME(p, pageSize) {
      return p;
    } else {
      return pageSize.emplace(db.run("PRAGMA page_size;").getInt64(0));
    }
  }

  // Utility functions to convert SqlValue to a JS value. We can't just return the C++ values and
  // let JSG do the work because we're trying to avoid having to make a copy of string contents out
  // of SQLite's buffer when the conversion to JS is just going to make another copy. We can't use
  // jsg::TypeHandler because SqlValue contains StringPtr, which doesn't support unwrapping. We
  // don't actually ever use unwrapping, but requesting a TypeHandler forces JSG to try to generate
  // the code for unwrapping, leading to compiler errors.
  //
  // TODO(cleanup): Think hard about how to make JSG support this better. Part of the problem is
  //   that we're being too clever with optimizations to avoid copying strings when we don't need
  //   to.
  static jsg::JsValue wrapSqlValue(jsg::Lock& js, SqlValue value);

  // Appends the values of the query's current row to `values`.
  static void readRow(
      jsg::Lock& js, SqliteDatabase::Query& query, v8::LocalVector<v8::Value>& values);
};

class SqlStorage::Cursor final: public jsg::Object {
 public:
  template <typename... Params>
  Cursor(jsg::Lock& js, Params&&... params) {
    auto stateObj = kj::heap<State>(kj::fwd<Params>(params)...);
    initColumnNames(js, *stateObj);
    if (stateObj->query.isDone()) {
      endQuery(*stateObj);
    } else {
      state = IoContext::current().addObject(kj::mv(stateObj));
    }
  }
  ~Cursor() noexcept(false);

  double getRowsRead();
  double getRowsWritten();

  jsg::JsArray getColumnNames(jsg::Lock& js);
  JSG_RESOURCE_TYPE(Cursor, CompatibilityFlags::Reader flags) {
    JSG_METHOD(next);
    JSG_METHOD(toArray);
    JSG_METHOD(one);
    JSG_METHOD(close);
    JSG_DISPOSE(close);

    JSG_ITERABLE(rows);
    JSG_METHOD(raw);
    JSG_READONLY_PROTOTYPE_PROPERTY(columnNames, getColumnNames);
    JSG_READONLY_PROTOTYPE_PROPERTY(rowsRead, getRowsRead);
    JSG_READONLY_PROTOTYPE_PROPERTY(rowsWritten, getRowsWritten);

    // Extends `Disposable` because TypeScript before 5.2 has no `Symbol.dispose`.
    JSG_TS_DEFINE(type SqlStorageValue = ArrayBuffer | string | number | null;
      interface SqlStorageCursor<T extends Record<string, SqlStorageValue>> extends Disposable {});
    JSG_TS_OVERRIDE(<T extends Record<string, SqlStorageValue>> {
      [Symbol.iterator](): IterableIterator<T>;
      raw<U extends SqlStorageValue[]>(): IterableIterator<U>;
      next(): IteratorResult<T, undefined>;
      toArray(): T[];
      one(): T;
      close(): void;
      columnNames: string[];
    });

    if (flags.getWorkerdExperimental()) {
      JSG_READONLY_PROTOTYPE_PROPERTY(reusedCachedQueryForTest, getReusedCachedQueryForTest);
    }
  }

  // The state of RowIterator and RawIterator.
  struct IteratorState {
    jsg::Ref<Cursor> cursor;

    void visitForGc(jsg::GcVisitor& visitor) {
      visitor.visit(cursor);
    }
  };

  JSG_ITERATOR(RowIterator, rows, jsg::JsObject, IteratorState, rowIteratorNext);
  JSG_ITERATOR(RawIterator, raw, jsg::JsArray, IteratorState, rawIteratorNext);

  RowIterator::Next next(jsg::Lock& js);
  jsg::JsArray toArray(jsg::Lock& js);
  jsg::JsValue one(jsg::Lock& js);
  void close();

  void visitForMemoryInfo(jsg::MemoryTracker& tracker) const {
    if (state != kj::none) {
      tracker.trackFieldWithSize("IoOwn<State>", sizeof(IoOwn<State>));
    }
    tracker.trackField("columnNames", columnNames);
  }

  bool getReusedCachedQueryForTest() {
    return reusedCachedQuery;
  }

 private:
  struct State {
    kj::Maybe<kj::Rc<CachedStatement>> cachedStatement;

    // The bindings that were used to construct `query`. We have to keep these alive until the query
    // is done since it might contain pointers into strings and blobs.
    kj::Array<BindingValue> bindings;

    SqliteDatabase::Query query;

    State(SqliteDatabase& db,
        SqliteDatabase::StaticRegulator regulator,
        kj::StringPtr sqlCode,
        kj::Array<BindingValue> bindings,
        kj::Maybe<SqliteQueryId> queryId);

    State(kj::Rc<CachedStatement> cachedStatement,
        kj::Array<BindingValue> bindings,
        kj::Maybe<SqliteQueryId> queryId);
  };

  // Nulled out when query is done, canceled or failed.
  kj::Maybe<IoOwn<State>> state;

  // True if the cursor was canceled by a new call to the same statement. This is used only to
  // flag an error if the application tries to reuse the cursor.
  bool canceled = false;

  // True if an error ended the query before the end of its results, until the application calls
  // close(). Reading on throws rather than looking like the end of the results, or an application
  // that caught the error would miss rows.
  bool failed = false;

  // Did we reuse a query from the query cache? Tracked for testing purposes.
  bool reusedCachedQuery = false;

  // Reference to a weak reference that might point back to this object. If so, null it out at
  // destruction. Used by Statement to invalidate past cursors when the statement is
  // executed again.
  kj::Maybe<kj::Maybe<Cursor&>&> selfRef;

  // Row IO counts. These are updated as the query runs. We keep these outside the State so they
  // remain available even after the query is done or canceled.
  uint64_t rowsRead = 0;
  // Row IO counts. These are updated as the query runs. We keep these outside the State so they
  // remain available even after the query is done or canceled.
  uint64_t rowsWritten = 0;

  jsg::JsRef<jsg::JsArray> columnNames;

  // Invoke when `query.isDone()`, when stepping the query failed, or when we want to prematurely
  // cancel the query. This records row counters and then sets `state` to `none` to drop the query
  // and return the prepared statement to the statement cache.
  void endQuery(State& stateRef);

  // Initialize `columnNames` from the state object.
  void initColumnNames(jsg::Lock& js, State& stateRef);

  static kj::Array<const SqliteDatabase::Query::ValuePtr> mapBindings(
      kj::ArrayPtr<BindingValue> values);

  static kj::Maybe<jsg::JsObject> rowIteratorNext(jsg::Lock& js, IteratorState& state);
  static kj::Maybe<jsg::JsArray> rawIteratorNext(jsg::Lock& js, IteratorState& state);
  kj::Maybe<jsg::JsObject> nextRow(jsg::Lock& js);
  kj::Maybe<v8::LocalVector<v8::Value>> iteratorImpl(jsg::Lock& js);

  friend class Handle;
  friend class Statement;

  void visitForGc(jsg::GcVisitor& visitor) {
    visitor.visit(columnNames);
  }
};

// The native half of `storage.sql` under the TS_SQL_STORAGE autogate. The API is TypeScript then
// (src/per_isolate/storage/sql.ts), and has one of these, which the application never sees.
//
// Rows cross from here in batches. A batch is an array with the values of its rows, one row after
// the other, and after them what the TypeScript side pops off its end. Making a row object in
// JavaScript is several times faster than doing it here, one property at a time.
//
// Cursor and Statement, and the methods of SqlStorage that are only for JavaScript, are the
// implementation without the autogate, and go away with it.
class SqlStorage::Handle final: public jsg::Object {
 public:
  Handle(jsg::Lock& js, jsg::Ref<SqlStorage> storage): storage(kj::mv(storage)) {}

  // A query with rows that are still to be read.
  class Query;

  // The most bindings that exec() takes. It only bounds what exec() allocates for an array whose
  // length claims to be huge, so the exact number doesn't matter, as long as it is well above the
  // 100 parameters that a statement can have (SQLITE_LIMIT_VARIABLE_NUMBER in util/sqlite.c++).
  // SQLite reports the wrong number of bindings itself below this.
  static constexpr uint MAX_BINDINGS = 1024;

  // The most rows that Query::fetch() returns, which is how many toArray() asks for (kBatchRows in
  // src/per_isolate/storage/sql.ts). A batch has to be large enough to spread the cost of a call
  // from JavaScript over many rows, and small enough not to hold many large rows twice, as values
  // and as row objects. 128 is a round number in that range rather than a measured optimum.
  static constexpr uint MAX_FETCH_ROWS = 128;

  // Runs `querySql` up to its first row, which it leaves for the Query to read. Returns an array of
  // the names of the columns, whether a cached statement was reused, how many rows were read and
  // written so far, and either the Query, if there is a row, or undefined.
  //
  // The array of names is frozen and shared by all runs of a statement.
  jsg::JsArray exec(jsg::Lock& js,
      jsg::JsString querySql,
      jsg::JsArray bindings,
      const jsg::TypeHandler<BindingValue>& bindingHandler,
      const jsg::TypeHandler<jsg::Ref<Query>>& queryHandler);

  IngestResult ingest(jsg::Lock& js, kj::String query);
  void setMaxPageCountForTest(jsg::Lock& js, int count);
  double getDatabaseSize(jsg::Lock& js);

  JSG_RESOURCE_TYPE(Handle, CompatibilityFlags::Reader flags) {
    JSG_METHOD(exec);
    JSG_METHOD(getDatabaseSize);

    if (flags.getWorkerdExperimental()) {
      JSG_METHOD(ingest);
      JSG_METHOD(setMaxPageCountForTest);
    }
  }

  void visitForMemoryInfo(jsg::MemoryTracker& tracker) const {
    tracker.trackField("storage", storage);
  }

 private:
  jsg::Ref<SqlStorage> storage;

  // The names of the query's columns. An array that `cached` already has is only used again if its
  // names still are the query's: a change of the schema can change them. Updates the cached
  // statement's size accounting when column names are populated or replaced.
  v8::Local<v8::Array> getColumnNames(
      jsg::Lock& js, SqliteDatabase::Query& query, kj::Maybe<CachedStatement&> cached);

  void visitForGc(jsg::GcVisitor& visitor) {
    visitor.visit(storage);
  }
};

class SqlStorage::Handle::Query final: public jsg::Object {
 public:
  explicit Query(IoOwn<Cursor::State> state): state(kj::mv(state)) {}

  // Returns a batch of up to `maxRows` rows, followed by how many rows were read and written so
  // far, and whether there are more. When `maxRows > 1`, throws if the isolate is so far over
  // its memory limit that the caller mustn't collect more. Releases the statement when done or on
  // failure, so it can be run again.
  jsg::JsArray fetch(jsg::Lock& js, uint maxRows);

  // Ends the query, for its statement to be run again.
  void close();

  // Whether the query still holds an open statement (false once done, closed, or failed).
  bool isOpen() {
    return state != kj::none;
  }

  JSG_RESOURCE_TYPE(Query) {
    JSG_METHOD(fetch);
    JSG_METHOD(close);
    JSG_METHOD(isOpen);
  }

  void visitForMemoryInfo(jsg::MemoryTracker& tracker) const {
    if (state != kj::none) {
      tracker.trackFieldWithSize("IoOwn<State>", sizeof(IoOwn<Cursor::State>));
    }
  }

 private:
  // Null once the query is done, closed, or failed.
  kj::Maybe<IoOwn<Cursor::State>> state;

  // Throws if the query is done, or in another Durable Object.
  Cursor::State& getState();

  // Appends the query's counts to `batch`.
  static void addCounts(
      jsg::Lock& js, SqliteDatabase::Query& query, v8::LocalVector<v8::Value>& batch);

  friend class Handle;
};

// The prepared statement API is supported only for backwards compatibility for certain early
// internal users of SQLite-backed DOs. This API was not released because we chose instead to
// implement automatic prepared statement caching via the simple `exec()` API. Since this is
// a compatibility shim only, to simplify things, it is actually just a wrapper around `exec()`.
class SqlStorage::Statement final: public jsg::Object {
 public:
  Statement(jsg::Lock& js, jsg::Ref<SqlStorage> sqlStorage, jsg::JsString query)
      : sqlStorage(kj::mv(sqlStorage)),
        // Internalize the string before constructing the statement so that it doesn't have to
        // re-lookup the internalized string for every invocation.
        query(js.v8Isolate, query.internalize(js)) {}

  jsg::Ref<Cursor> run(jsg::Lock& js, jsg::Arguments<BindingValue> bindings);

  JSG_RESOURCE_TYPE(Statement) {
    JSG_CALLABLE(run);
  }

  void visitForMemoryInfo(jsg::MemoryTracker& tracker) const {
    tracker.trackField("sqlStorage", sqlStorage);
    tracker.trackField("query", query);
  }

 private:
  jsg::Ref<SqlStorage> sqlStorage;
  jsg::V8Ref<v8::String> query;

  void visitForGc(jsg::GcVisitor& visitor) {
    visitor.visit(sqlStorage, query);
  }

  friend class Cursor;
};

struct SqlStorage::IngestResult {
  IngestResult(kj::String remainder, double rowsRead, double rowsWritten, double statementCount)
      : remainder(kj::mv(remainder)),
        rowsRead(rowsRead),
        rowsWritten(rowsWritten),
        statementCount(statementCount) {}

  kj::String remainder;
  double rowsRead;
  double rowsWritten;
  double statementCount;

  JSG_STRUCT(remainder, rowsRead, rowsWritten, statementCount);
};

#define EW_SQL_ISOLATE_TYPES                                                                       \
  api::SqlStorage, api::SqlStorage::Statement, api::SqlStorage::Cursor,                            \
      api::SqlStorage::IngestResult, api::SqlStorage::Cursor::RowIterator,                         \
      api::SqlStorage::Cursor::RowIterator::Next, api::SqlStorage::Cursor::RawIterator,            \
      api::SqlStorage::Cursor::RawIterator::Next, api::SqlStorage::Handle,                         \
      api::SqlStorage::Handle::Query
// The list of sql.h types that are added to worker.c++'s JSG_DECLARE_ISOLATE_TYPE

}  // namespace workerd::api
