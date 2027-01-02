// Copyright (c) 2017-2022 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include "sql.h"

#include "actor-state.h"

#include <workerd/io/io-context.h>
#include <workerd/util/sqlite.h>

#if _WIN32
#define strncasecmp _strnicmp
#else
#include <strings.h>
#endif

namespace workerd::api {

// Maximum total size of all cached statements (measured in size of the SQL code, and of the column
// names that SqlStorage keeps with a statement). If cached statements exceed this, we remove the LRU
// statement(s).
//
// Hopefully most apps don't ever hit this, but it's important to have a limit in case of
// queries containing dynamic content or excessively large one-off queries.
static constexpr uint SQL_STATEMENT_CACHE_MAX_SIZE = 1024 * 1024;

// Collecting all of a query's rows gives V8 no chance to enforce the isolate's memory limit, which
// happens when JavaScript returns. A large enough result can therefore drive the heap straight into
// a fatal, process-killing OOM. Guard against that by polling the (cheap) heap-limit flag, which the
// isolate's NearHeapLimitCallback flips synchronously once the isolate has excessively exceeded its
// heap limit, and bail out with a catchable error. Call this after each row, so that an
// already-condemned isolate doesn't throw a misleading error on an empty result.
static void requireHeapSpaceForRows(const IsolateLimitEnforcer& limitEnforcer) {
  JSG_REQUIRE(!limitEnforcer.hasExcessivelyExceededHeapLimit(), Error,
      "SQL query result set is too large to fit in memory. Use a streaming iterator "
      "(e.g. `for (const row of cursor)` or `cursor.raw()`) or add a LIMIT clause instead "
      "of calling toArray() on a very large result set.");
}

SqlStorage::SqlStorage(jsg::Lock& js, jsg::Ref<DurableObjectStorage> storage)
    : storage(kj::mv(storage)),
      statementCache(IoContext::current().createObject<StatementCache>()) {}

SqlStorage::~SqlStorage() {}

kj::Rc<SqlStorage::CachedStatement>& SqlStorage::getCachedStatement(
    jsg::Lock& js, SqliteDatabase& db, jsg::JsString querySql) {
  auto& statementCache = *this->statementCache;

  kj::Rc<CachedStatement>& slot = statementCache.map.findOrCreate(querySql, [&]() {
    auto result = kj::rc<CachedStatement>(js, db, querySql, js.toString(querySql));
    statementCache.totalSize += result->statementSize;
    return result;
  });

  // Move cached statement to end of LRU queue.
  if (slot->lruLink.isLinked()) {
    statementCache.lru.remove(*slot);
  }
  statementCache.lru.add(*slot);
  return slot;
}

void SqlStorage::trimStatementCache(jsg::Lock& js) {
  auto& statementCache = *this->statementCache;
  while (statementCache.totalSize > SQL_STATEMENT_CACHE_MAX_SIZE) {
    auto& toRemove = *statementCache.lru.begin();
    auto oldQuery = jsg::JsString(toRemove.query.getHandle(js));
    statementCache.totalSize -= toRemove.statementSize;
    statementCache.lru.remove(toRemove);
    KJ_ASSERT(statementCache.map.eraseMatch(oldQuery));
  }
}

SqlStorage::IngestResult SqlStorage::ingest(jsg::Lock& js, kj::String querySql) {
  auto result = getDb(js).ingestSql(regulator, querySql);
  return IngestResult(
      kj::str(result.remainder), result.rowsRead, result.rowsWritten, result.statementCount);
}

void SqlStorage::setMaxPageCountForTest(jsg::Lock& js, int count) {
  auto& db = getDb(js);
  db.run({.regulator = SqliteDatabase::TRUSTED}, kj::str("PRAGMA max_page_count = ", count));
}

double SqlStorage::getDatabaseSize(jsg::Lock& js) {
  auto& db = getDb(js);
  int64_t pages = execMemoized(db, pragmaPageCount,
      "select (select * from pragma_page_count) - (select * from pragma_freelist_count);")
                      .getInt64(0);
  return pages * getPageSize(db);
}

bool SqlStorageRegulator::isAllowedName(kj::StringPtr name) const {
  // TODO(someday): Ideally we would use the case-insensitive comparison
  // functions that are provided as part of SQLite's API, but that causes build
  // issues on Windows.
  return name.size() < 4 || strncasecmp(name.begin(), "_cf_", 4) != 0;
}

bool SqlStorageRegulator::isAllowedTrigger(kj::StringPtr name) const {
  return true;
}

void SqlStorageRegulator::onError(kj::Maybe<int> sqliteErrorCode, kj::StringPtr message) const {
  JSG_ASSERT(false, Error, message);
}

bool SqlStorageRegulator::allowTransactions() const {
  JSG_FAIL_REQUIRE(Error,
      "To execute a transaction, please use the state.storage.transaction() or "
      "state.storage.transactionSync() APIs instead of the SQL BEGIN TRANSACTION or SAVEPOINT "
      "statements. The JavaScript API is safer because it will automatically roll back on "
      "exceptions, and because it interacts correctly with Durable Objects' automatic atomic "
      "write coalescing.");
}

bool SqlStorageRegulator::shouldAddQueryStats() const {
  // Bill for queries executed from JavaScript.
  return true;
}

SqlStorage::StatementCache::~StatementCache() noexcept(false) {
  for (auto& entry: lru) {
    lru.remove(entry);
  }
}

void SqlStorage::readRow(
    jsg::Lock& js, SqliteDatabase::Query& query, v8::LocalVector<v8::Value>& values) {
  auto n = query.columnCount();
  for (auto i: kj::zeroTo(n)) {
    KJ_SWITCH_ONEOF(query.getValue(i)) {
      KJ_CASE_ONEOF(data, kj::ArrayPtr<const byte>) {
        values.push_back(jsg::JsValue(js.wrapBytes(kj::heapArray(data))));
      }
      KJ_CASE_ONEOF(text, kj::StringPtr) {
        values.push_back(js.str(text));
      }
      KJ_CASE_ONEOF(i, int64_t) {
        // int64 will become BigInt, but most applications won't want all their integers to be
        // BigInt. We will coerce to a double here.
        // TODO(someday): Allow applications to request that certain columns use BigInt.
        values.push_back(js.num(static_cast<double>(i)));
      }
      KJ_CASE_ONEOF(d, double) {
        values.push_back(js.num(d));
      }
      KJ_CASE_ONEOF(_, decltype(nullptr)) {
        values.push_back(js.null());
      }
    }
  }
}

SqlStorage::Query::State::State(SqliteDatabase& db,
    SqliteDatabase::StaticRegulator regulator,
    kj::StringPtr sqlCode,
    kj::Array<BindingValue> bindingsParam,
    kj::Maybe<SqliteQueryId> queryId)
    : bindings(kj::mv(bindingsParam)),
      query(db.run(
          {.regulator = regulator, .queryId = queryId}, sqlCode, mapBindings(bindings).asPtr())) {}

SqlStorage::Query::State::State(kj::Rc<CachedStatement> cachedStatementParam,
    kj::Array<BindingValue> bindingsParam,
    kj::Maybe<SqliteQueryId> queryId)
    : bindings(kj::mv(bindingsParam)),
      query(cachedStatement.emplace(kj::mv(cachedStatementParam))
                ->statement.run(SqliteDatabase::Statement::StatementOptions{.queryId = queryId},
                    mapBindings(bindings).asPtr())) {}

kj::Array<const SqliteDatabase::Query::ValuePtr> SqlStorage::Query::State::mapBindings(
    kj::ArrayPtr<BindingValue> values) {
  return KJ_MAP(value, values) -> SqliteDatabase::Query::ValuePtr {
    KJ_IF_SOME(v, value) {
      return v;
    }
    return nullptr;
  };
}

v8::Local<v8::Array> SqlStorage::getColumnNames(
    jsg::Lock& js, SqliteDatabase::Query& query, kj::Maybe<CachedStatement&> cached) {
  auto count = query.columnCount();
  KJ_IF_SOME(c, cached) {
    KJ_IF_SOME(names, c.columnNames) {
      bool isCurrent = names.text.size() == count;
      for (uint i = 0; isCurrent && i < count; i++) {
        isCurrent = names.text[i] == query.getColumnName(i);
      }
      if (isCurrent) return names.array.getHandle(js);
    }
  }

  auto text = KJ_MAP(i, kj::zeroTo(count)) { return kj::str(query.getColumnName(i)); };
  size_t nameBytes = 0;
  v8::LocalVector<v8::Value> values(js.v8Isolate);
  values.reserve(count);
  for (auto& name: text) {
    nameBytes += name.size();
    // They are used as the keys of properties, which is faster with internalized strings.
    values.push_back(js.strIntern(name));
  }
  auto array = v8::Array::New(js.v8Isolate, values.data(), values.size());
  jsg::check(array->SetIntegrityLevel(js.v8Context(), v8::IntegrityLevel::kFrozen));
  KJ_IF_SOME(c, cached) {
    size_t oldBytes = 0;
    KJ_IF_SOME(old, c.columnNames) {
      oldBytes = old.bytes;
    }
    auto& cache = *statementCache;
    c.statementSize = c.statementSize - oldBytes + nameBytes;
    cache.totalSize = cache.totalSize - oldBytes + nameBytes;
    c.columnNames = CachedStatement::ColumnNames{
      .text = kj::mv(text),
      .array = js.v8Ref(array),
      .bytes = nameBytes,
    };
  }
  return array;
}

jsg::JsArray SqlStorage::exec(jsg::Lock& js,
    jsg::JsString querySql,
    jsg::JsArray bindingsArray,
    const jsg::TypeHandler<BindingValue>& bindingHandler,
    const jsg::TypeHandler<jsg::Ref<Query>>& queryHandler) {
  auto bindingCount = bindingsArray.size();
  JSG_REQUIRE(bindingCount <= MAX_BINDINGS, RangeError,
      "SQL query has too many parameter bindings (max ", MAX_BINDINGS, ").");
  auto bindingsBuilder = kj::heapArrayBuilder<BindingValue>(bindingCount);
  for (uint i = 0; i < bindingCount; i++) {
    bindingsBuilder.add(KJ_ASSERT_NONNULL(bindingHandler.tryUnwrap(js, bindingsArray.get(js, i))));
  }
  auto bindings = bindingsBuilder.finish();

  // Internalize the string, so that the cache can be keyed by string identity rather than content.
  // Any string we put into the cache is expected to live there for a while anyway, so even if it
  // is a one-off, internalizing it (which moves it to the old generation) shouldn't hurt.
  querySql = querySql.internalize(js);
  auto& db = getDb(js);
  auto& slot = getCachedStatement(js, db, querySql);
  bool shared = slot->isShared();
  // Hold a ref locally rather than a reference into the table, which trimStatementCache() may
  // mutate.
  kj::Rc<CachedStatement> cached = slot.addRef();
  auto queryId = db.generateQueryId();

  kj::Own<Query::State> state;
  bool reused = false;
  v8::LocalVector<v8::Value> batch(js.v8Isolate);
  v8::Local<v8::Array> names;
  if (shared) {
    // A query is using it, and SQLite can run a statement only once at a time, so compile it again
    // for this query alone. This is too rare to be worth keeping several copies.
    state = kj::heap<Query::State>(db, SqliteDatabase::StaticRegulator(regulator),
        js.toString(querySql), kj::mv(bindings), queryId);
    names = getColumnNames(js, state->query, kj::none);
  } else {
    state = kj::heap<Query::State>(cached.addRef(), kj::mv(bindings), queryId);
    reused = cached->useCount++ > 0;
    names = getColumnNames(js, state->query, *cached);
    trimStatementCache(js);
  }

  auto& query = state->query;
  batch.reserve(5);
  batch.push_back(names);
  batch.push_back(js.boolean(reused));
  Query::addCounts(js, query, batch);
  if (!query.isDone()) {
    batch.push_back(
        queryHandler.wrap(js, js.alloc<Query>(IoContext::current().addObject(kj::mv(state)))));
  } else {
    batch.push_back(js.undefined());
  }
  return jsg::JsArray(v8::Array::New(js.v8Isolate, batch.data(), batch.size()));
}

void SqlStorage::Query::addCounts(
    jsg::Lock& js, SqliteDatabase::Query& query, v8::LocalVector<v8::Value>& batch) {
  batch.push_back(js.num(static_cast<double>(query.getRowsRead())));
  batch.push_back(js.num(static_cast<double>(query.getRowsWritten())));
}

jsg::JsArray SqlStorage::Query::fetch(jsg::Lock& js, uint maxRows) {
  JSG_REQUIRE(maxRows >= 1 && maxRows <= MAX_FETCH_ROWS, RangeError,
      "maxRows must be between 1 and ", MAX_FETCH_ROWS, ".");
  auto& query = getState().query;
  // Release the statement on SQLite or heap-limit failure so it isn't pinned until GC.
  KJ_ON_SCOPE_FAILURE(state = kj::none);
  bool checkHeap = maxRows > 1;
  auto& limitEnforcer = Worker::Isolate::from(js).getLimitEnforcer();
  v8::LocalVector<v8::Value> batch(js.v8Isolate);
  if (maxRows == 1) batch.reserve(query.columnCount() + 3);
  // There is a current row, or this would be released. Read it and step to the next one, so that the
  // statement is available again once the last row is read.
  bool more = true;
  for (uint i = 0; i < maxRows && more; i++) {
    readRow(js, query, batch);
    query.nextRow();
    more = !query.isDone();
    if (checkHeap) requireHeapSpaceForRows(limitEnforcer);
  }
  addCounts(js, query, batch);
  if (!more) {
    // Makes the statement available again even if the application never reads past the last row,
    // rather than once the query is garbage collected.
    state = kj::none;
  }
  batch.push_back(js.boolean(more));
  return jsg::JsArray(v8::Array::New(js.v8Isolate, batch.data(), batch.size()));
}

SqlStorage::Query::State& SqlStorage::Query::getState() {
  // The TypeScript side drops a query that is done.
  return *JSG_REQUIRE_NONNULL(state, Error, "The query is done.");
}

void SqlStorage::Query::close() {
  KJ_IF_SOME(s, state) {
    // Like every other use of the query, this throws in another Durable Object.
    [[maybe_unused]] auto& checked = *s;
    state = kj::none;
  }
}

void SqlStorage::visitForMemoryInfo(jsg::MemoryTracker& tracker) const {
  tracker.trackField("storage", storage);
  tracker.trackFieldWithSize("IoPtr<SqliteDatabase>", sizeof(IoPtr<SqliteDatabase>));
  if (pragmaPageCount != kj::none) {
    tracker.trackFieldWithSize(
        "IoPtr<SqllitDatabase::Statement>", sizeof(IoPtr<SqliteDatabase::Statement>));
  }
  if (pragmaGetMaxPageCount != kj::none) {
    tracker.trackFieldWithSize(
        "IoPtr<SqllitDatabase::Statement>", sizeof(IoPtr<SqliteDatabase::Statement>));
  }
}

}  // namespace workerd::api
