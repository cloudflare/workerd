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
// names that Handle keeps with a statement). If cached statements exceed this, we remove the LRU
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

SqlStorage::SqlStorage(jsg::Ref<DurableObjectStorage> storage)
    : storage(kj::mv(storage)),
      statementCache(IoContext::current().createObject<StatementCache>()) {}

SqlStorage::~SqlStorage() {}

jsg::Ref<SqlStorage::Cursor> SqlStorage::exec(
    jsg::Lock& js, jsg::JsString querySql, jsg::Arguments<BindingValue> bindings) {
  // Internalize the string, so that the cache can be keyed by string identity rather than content.
  // Any string we put into the cache is expected to live there for a while anyway, so even if it
  // is a one-off, internalizing it (which moves it to the old generation) shouldn't hurt.
  querySql = querySql.internalize(js);

  auto& db = getDb(js);
  auto& slot = getCachedStatement(js, db, querySql);

  auto queryId = db.generateQueryId();

  if (slot->isShared()) {
    // Oops, this CachedStatement is currently in-use (presumably by a Cursor).
    //
    // SQLite only allows one instance of a statement to run at a time, so we will have to compile
    // the statement again as a one-off.
    //
    // In theory we could try to cache multiple copies of the statement, but as this is probably
    // exceedingly rare, it is not worth the added code complexity.
    return js.alloc<Cursor>(js, db, SqliteDatabase::StaticRegulator(regulator),
        js.toString(querySql), kj::mv(bindings), queryId);
  }

  auto result = js.alloc<Cursor>(js, slot.addRef(), kj::mv(bindings), queryId);

  trimStatementCache(js);
  return result;
}

kj::Rc<SqlStorage::CachedStatement>& SqlStorage::getCachedStatement(
    jsg::Lock& js, SqliteDatabase& db, jsg::JsString querySql) {
  auto& statementCache = *this->statementCache;

  kj::Rc<CachedStatement>& slot = statementCache.map.findOrCreate(querySql, [&]() {
    auto result = kj::rc<CachedStatement>(js, *this, db, querySql, js.toString(querySql));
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

jsg::Ref<SqlStorage::Statement> SqlStorage::prepare(jsg::Lock& js, jsg::JsString query) {
  return js.alloc<Statement>(js, JSG_THIS, query);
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

jsg::JsValue SqlStorage::wrapSqlValue(jsg::Lock& js, SqlValue value) {
  KJ_IF_SOME(v, value) {
    KJ_SWITCH_ONEOF(v) {
      KJ_CASE_ONEOF(bytes, kj::Array<byte>) {
        return jsg::JsValue(js.wrapBytes(kj::mv(bytes)));
      }
      KJ_CASE_ONEOF(text, kj::StringPtr) {
        return js.str(text);
      }
      KJ_CASE_ONEOF(number, double) {
        return js.num(number);
      }
    }
    KJ_UNREACHABLE;
  } else {
    return js.null();
  }
}

void SqlStorage::readRow(
    jsg::Lock& js, SqliteDatabase::Query& query, v8::LocalVector<v8::Value>& values) {
  auto n = query.columnCount();
  for (auto i: kj::zeroTo(n)) {
    SqlValue value;
    KJ_SWITCH_ONEOF(query.getValue(i)) {
      KJ_CASE_ONEOF(data, kj::ArrayPtr<const byte>) {
        value.emplace(kj::heapArray(data));
      }
      KJ_CASE_ONEOF(text, kj::StringPtr) {
        value.emplace(text);
      }
      KJ_CASE_ONEOF(i, int64_t) {
        // int64 will become BigInt, but most applications won't want all their integers to be
        // BigInt. We will coerce to a double here.
        // TODO(someday): Allow applications to request that certain columns use BigInt.
        value.emplace(static_cast<double>(i));
      }
      KJ_CASE_ONEOF(d, double) {
        value.emplace(d);
      }
      KJ_CASE_ONEOF(_, decltype(nullptr)) {
        // leave value null
      }
    }
    values.push_back(wrapSqlValue(js, kj::mv(value)));
  }
}

SqlStorage::Cursor::State::State(SqliteDatabase& db,
    SqliteDatabase::StaticRegulator regulator,
    kj::StringPtr sqlCode,
    kj::Array<BindingValue> bindingsParam,
    kj::Maybe<SqliteQueryId> queryId)
    : bindings(kj::mv(bindingsParam)),
      query(db.run(
          {.regulator = regulator, .queryId = queryId}, sqlCode, mapBindings(bindings).asPtr())) {}

SqlStorage::Cursor::State::State(kj::Rc<CachedStatement> cachedStatementParam,
    kj::Array<BindingValue> bindingsParam,
    kj::Maybe<SqliteQueryId> queryId)
    : bindings(kj::mv(bindingsParam)),
      query(cachedStatement.emplace(kj::mv(cachedStatementParam))
                ->statement.run(SqliteDatabase::Statement::StatementOptions{.queryId = queryId},
                    mapBindings(bindings).asPtr())) {}

SqlStorage::Cursor::~Cursor() noexcept(false) {
  // If this Cursor was created from a Statement, clear the Statement's currentCursor weak ref.
  KJ_IF_SOME(s, selfRef) {
    KJ_IF_SOME(p, s) {
      if (&p == this) {
        s = kj::none;
      }
    }
  }
}

void SqlStorage::Cursor::initColumnNames(jsg::Lock& js, State& stateRef) {
  KJ_IF_SOME(cached, stateRef.cachedStatement) {
    reusedCachedQuery = cached->useCount++ > 0;
  }

  js.withinHandleScope([&]() {
    v8::LocalVector<v8::Value> vec(js.v8Isolate);
    for (auto i: kj::zeroTo(stateRef.query.columnCount())) {
      vec.push_back(js.str(stateRef.query.getColumnName(i)));
    }
    auto array = jsg::JsArray(v8::Array::New(js.v8Isolate, vec.data(), vec.size()));
    columnNames = jsg::JsRef<jsg::JsArray>(js, array);
  });
}

double SqlStorage::Cursor::getRowsRead() {
  KJ_IF_SOME(st, state) {
    return static_cast<double>(st->query.getRowsRead());
  } else {
    return static_cast<double>(rowsRead);
  }
}

double SqlStorage::Cursor::getRowsWritten() {
  KJ_IF_SOME(st, state) {
    return static_cast<double>(st->query.getRowsWritten());
  } else {
    return static_cast<double>(rowsWritten);
  }
}

SqlStorage::Cursor::RowIterator::Next SqlStorage::Cursor::next(jsg::Lock& js) {
  auto maybeRow = nextRow(js);
  bool done = maybeRow == kj::none;
  return {
    .done = done,
    .value = kj::mv(maybeRow),
  };
}

jsg::JsArray SqlStorage::Cursor::toArray(jsg::Lock& js) {
  v8::LocalVector<v8::Value> results(js.v8Isolate);
  auto& limitEnforcer = Worker::Isolate::from(js).getLimitEnforcer();
  for (;;) {
    auto maybeRow = nextRow(js);
    KJ_IF_SOME(row, maybeRow) {
      results.push_back(row);
      requireHeapSpaceForRows(limitEnforcer);
    } else {
      break;
    }
  }

  return jsg::JsArray(v8::Array::New(js.v8Isolate, results.data(), results.size()));
}

jsg::JsValue SqlStorage::Cursor::one(jsg::Lock& js) {
  auto result = JSG_REQUIRE_NONNULL(
      nextRow(js), Error, "Expected exactly one result from SQL query, but got no results.");

  KJ_IF_SOME(s, state) {
    // It appears that the query had more results, otherwise we would have set `state` to `none`
    // inside `iteratorImpl()`.
    endQuery(*s);
    JSG_FAIL_REQUIRE(
        Error, "Expected exactly one result from SQL query, but got multiple results.");
  }

  return result;
}

void SqlStorage::Cursor::close() {
  KJ_IF_SOME(s, state) {
    endQuery(*s);
  }
  failed = false;
  KJ_DASSERT(state == kj::none);
}

jsg::Ref<SqlStorage::Cursor::RowIterator> SqlStorage::Cursor::rows(jsg::Lock& js) {
  return js.alloc<RowIterator>(IteratorState{.cursor = JSG_THIS});
}

kj::Maybe<jsg::JsObject> SqlStorage::Cursor::rowIteratorNext(jsg::Lock& js, IteratorState& state) {
  return state.cursor->nextRow(js);
}

kj::Maybe<jsg::JsObject> SqlStorage::Cursor::nextRow(jsg::Lock& js) {
  KJ_IF_SOME(values, iteratorImpl(js)) {
    auto names = columnNames.getHandle(js);
    jsg::JsObject result = js.obj();
    KJ_ASSERT(names.size() == values.size());
    for (auto i: kj::zeroTo(names.size())) {
      result.set(js, names.get(js, i), jsg::JsValue(values[i]));
    }
    return result;
  } else {
    return kj::none;
  }
}

jsg::Ref<SqlStorage::Cursor::RawIterator> SqlStorage::Cursor::raw(jsg::Lock& js) {
  return js.alloc<RawIterator>(IteratorState{.cursor = JSG_THIS});
}

// Returns the set of column names for the current Cursor. An exception will be thrown if the
// iterator has already been fully consumed. The resulting columns may contain duplicate entries,
// for instance a `SELECT *` across a join of two tables that share a column name.
jsg::JsArray SqlStorage::Cursor::getColumnNames(jsg::Lock& js) {
  return columnNames.getHandle(js);
}

kj::Maybe<jsg::JsArray> SqlStorage::Cursor::rawIteratorNext(jsg::Lock& js, IteratorState& state) {
  KJ_IF_SOME(values, state.cursor->iteratorImpl(js)) {
    return jsg::JsArray(v8::Array::New(js.v8Isolate, values.data(), values.size()));
  } else {
    return kj::none;
  }
}

kj::Maybe<v8::LocalVector<v8::Value>> SqlStorage::Cursor::iteratorImpl(jsg::Lock& js) {
  auto& stateRef = *KJ_UNWRAP_OR(state, {
    if (canceled) {
      JSG_FAIL_REQUIRE(Error,
          "SQL cursor was closed because the same statement was executed again. If you need to "
          "run multiple copies of the same statement concurrently, you must create multiple "
          "prepared statement objects.");
    } else if (failed) {
      JSG_FAIL_REQUIRE(
          Error, "SQL cursor was closed by an earlier error, before the end of its results.");
    } else {
      // Query already done.
      return kj::none;
    }
  });

  auto& query = stateRef.query;

  if (query.isDone()) {
    endQuery(stateRef);
    return kj::none;
  }

  v8::LocalVector<v8::Value> results(js.v8Isolate);
  results.reserve(query.columnCount());
  readRow(js, query, results);

  // Proactively iterate to the next row and, if it turns out the query is done, discard it. This
  // is an optimization to make sure that the statement can be returned to the statement cache once
  // the application has iterated over all results, even if the application fails to call next()
  // one last time to get `{done: true}`. A common case where this could happen is if the app is
  // expecting zero or one results, so it calls `exec(...).next()`. In the case that one result
  // was returned, the application may not bother calling `next()` again. If we hadn't proactively
  // iterated ahead by one, then the statement would not be returned to the cache until it was
  // GC'ed, which might prevent the cache from being effective in the meantime.
  //
  // Unfortunately, this does not help with the case where the application stops iterating with
  // results still available from the cursor. Such applications need to call close().
  try {
    query.nextRow();
  } catch (...) {
    // Stepping a statement again after an error would start the query over from its first row. Not
    // KJ_ON_SCOPE_FAILURE, since endQuery() can throw, which would crash during unwinding.
    failed = true;
    endQuery(stateRef);
    throw;
  }
  if (query.isDone()) {
    endQuery(stateRef);
  }

  return kj::mv(results);
}

void SqlStorage::Cursor::endQuery(State& stateRef) {
  // Save off row counts before the query goes away.
  rowsRead = stateRef.query.getRowsRead();
  rowsWritten = stateRef.query.getRowsWritten();

  // Clean up the query proactively.
  state = kj::none;
}

kj::Array<const SqliteDatabase::Query::ValuePtr> SqlStorage::Cursor::mapBindings(
    kj::ArrayPtr<BindingValue> values) {
  return KJ_MAP(value, values) -> SqliteDatabase::Query::ValuePtr {
    KJ_IF_SOME(v, value) {
      return v;
    }
    return nullptr;
  };
}

jsg::Ref<SqlStorage::Cursor> SqlStorage::Statement::run(
    jsg::Lock& js, jsg::Arguments<BindingValue> bindings) {
  return sqlStorage->exec(js, jsg::JsString(query.getHandle(js)), kj::mv(bindings));
}

v8::Local<v8::Array> SqlStorage::Handle::getColumnNames(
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
    auto& cache = *storage->statementCache;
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

jsg::JsArray SqlStorage::Handle::exec(jsg::Lock& js,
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

  // Internalized for the statement cache, as in SqlStorage::exec().
  querySql = querySql.internalize(js);
  auto& db = storage->getDb(js);
  auto& slot = storage->getCachedStatement(js, db, querySql);
  bool shared = slot->isShared();
  // Hold a ref locally rather than a reference into the table, which trimStatementCache() may
  // mutate.
  kj::Rc<CachedStatement> cached = slot.addRef();
  auto queryId = db.generateQueryId();

  kj::Own<Cursor::State> state;
  bool reused = false;
  v8::LocalVector<v8::Value> batch(js.v8Isolate);
  v8::Local<v8::Array> names;
  if (shared) {
    // A cursor is using it, and SQLite can run a statement only once at a time, so compile it again
    // for this query alone. This is too rare to be worth keeping several copies.
    state = kj::heap<Cursor::State>(db, SqliteDatabase::StaticRegulator(regulator),
        js.toString(querySql), kj::mv(bindings), queryId);
    names = getColumnNames(js, state->query, kj::none);
  } else {
    state = kj::heap<Cursor::State>(cached.addRef(), kj::mv(bindings), queryId);
    reused = cached->useCount++ > 0;
    names = getColumnNames(js, state->query, *cached);
    storage->trimStatementCache(js);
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

SqlStorage::IngestResult SqlStorage::Handle::ingest(jsg::Lock& js, kj::String query) {
  return storage->ingest(js, kj::mv(query));
}

void SqlStorage::Handle::setMaxPageCountForTest(jsg::Lock& js, int count) {
  storage->setMaxPageCountForTest(js, count);
}

double SqlStorage::Handle::getDatabaseSize(jsg::Lock& js) {
  return storage->getDatabaseSize(js);
}

void SqlStorage::Handle::Query::addCounts(
    jsg::Lock& js, SqliteDatabase::Query& query, v8::LocalVector<v8::Value>& batch) {
  batch.push_back(js.num(static_cast<double>(query.getRowsRead())));
  batch.push_back(js.num(static_cast<double>(query.getRowsWritten())));
}

jsg::JsArray SqlStorage::Handle::Query::fetch(jsg::Lock& js, uint maxRows) {
  JSG_REQUIRE(maxRows >= 1 && maxRows <= MAX_FETCH_ROWS, RangeError,
      "maxRows must be between 1 and ", MAX_FETCH_ROWS, ".");
  auto& query = getState().query;
  // Release the statement on SQLite or heap-limit failure so it isn't pinned until GC.
  KJ_ON_SCOPE_FAILURE(state = kj::none);
  bool checkHeap = maxRows > 1;
  auto& limitEnforcer = Worker::Isolate::from(js).getLimitEnforcer();
  v8::LocalVector<v8::Value> batch(js.v8Isolate);
  if (maxRows == 1) batch.reserve(query.columnCount() + 3);
  // There is a current row, or this would be released. Like Cursor::iteratorImpl(), read it and
  // step to the next one, so that the statement is available again once the last row is read.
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
    // rather than once the cursor is garbage collected.
    state = kj::none;
  }
  batch.push_back(js.boolean(more));
  return jsg::JsArray(v8::Array::New(js.v8Isolate, batch.data(), batch.size()));
}

SqlStorage::Cursor::State& SqlStorage::Handle::Query::getState() {
  // The TypeScript side drops a query that is done.
  return *JSG_REQUIRE_NONNULL(state, Error, "The query is done.");
}

void SqlStorage::Handle::Query::close() {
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
