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

// The native half of `storage.sql` of a Durable Object. The API is TypeScript
// (src/per_isolate/storage/sql.ts), and has one of these, which the application never sees.
//
// Rows cross from here in batches. A batch is an array with the values of its rows, one row after
// the other, and after them what the TypeScript side pops off its end. Making a row object in
// JavaScript is several times faster than doing it here, one property at a time.
class SqlStorage final: public jsg::Object {
 public:
  SqlStorage(jsg::Lock& js, jsg::Ref<DurableObjectStorage> storage);
  ~SqlStorage();

  using BindingValue = kj::Maybe<kj::OneOf<kj::Array<const byte>, kj::String, double>>;

  // A query with rows that are still to be read.
  class Query;
  struct IngestResult;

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

  JSG_RESOURCE_TYPE(SqlStorage, CompatibilityFlags::Reader flags) {
    JSG_METHOD(exec);
    JSG_METHOD(getDatabaseSize);

    if (flags.getWorkerdExperimental()) {
      JSG_METHOD(ingest);
      JSG_METHOD(setMaxPageCountForTest);
    }

    // The public types are declared in types/defines/sql.d.ts.
    JSG_TS_OVERRIDE(type SqlStorage = never);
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

    // The names of the statement's columns when it last ran. See getColumnNames().
    struct ColumnNames {
      kj::Array<kj::String> text;
      jsg::V8Ref<v8::Array> array;
      size_t bytes = 0;
    };
    kj::Maybe<ColumnNames> columnNames;

    CachedStatement(jsg::Lock& js, SqliteDatabase& db, jsg::JsString jsQuery, kj::String kjQuery)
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

  // The names of the query's columns. An array that `cached` already has is only used again if its
  // names still are the query's: a change of the schema can change them. Updates the cached
  // statement's size accounting when column names are populated or replaced.
  v8::Local<v8::Array> getColumnNames(
      jsg::Lock& js, SqliteDatabase::Query& query, kj::Maybe<CachedStatement&> cached);

  // Appends the values of the query's current row to `values`.
  static void readRow(
      jsg::Lock& js, SqliteDatabase::Query& query, v8::LocalVector<v8::Value>& values);
};

class SqlStorage::Query final: public jsg::Object {
 public:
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

   private:
    static kj::Array<const SqliteDatabase::Query::ValuePtr> mapBindings(
        kj::ArrayPtr<BindingValue> values);
  };

  explicit Query(IoOwn<State> state): state(kj::mv(state)) {}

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

    JSG_TS_OVERRIDE(type SqlStorageQuery = never);
  }

  void visitForMemoryInfo(jsg::MemoryTracker& tracker) const {
    if (state != kj::none) {
      tracker.trackFieldWithSize("IoOwn<State>", sizeof(IoOwn<State>));
    }
  }

 private:
  // Null once the query is done, closed, or failed.
  kj::Maybe<IoOwn<State>> state;

  // Throws if the query is done, or in another Durable Object.
  State& getState();

  // Appends the query's counts to `batch`.
  static void addCounts(
      jsg::Lock& js, SqliteDatabase::Query& query, v8::LocalVector<v8::Value>& batch);

  friend class SqlStorage;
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
  JSG_STRUCT_TS_OVERRIDE(type SqlStorageIngestResult = never);
};

#define EW_SQL_ISOLATE_TYPES api::SqlStorage, api::SqlStorage::IngestResult, api::SqlStorage::Query
// The list of sql.h types that are added to worker.c++'s JSG_DECLARE_ISOLATE_TYPE

}  // namespace workerd::api
