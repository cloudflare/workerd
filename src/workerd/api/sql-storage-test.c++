// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include "actor-state.h"
#include "sql.h"

#include <workerd/io/actor-cache.h>
#include <workerd/io/actor-sqlite.h>
#include <workerd/io/io-gate.h>
#include <workerd/io/stored-value.h>
#include <workerd/tests/test-fixture.h>
#include <workerd/util/sqlite-kv.h>
#include <workerd/util/sqlite.h>

#include <kj/filesystem.h>
#include <kj/test.h>

namespace workerd::api {
namespace {

using workerd::TestFixture;

// Calls the method `name` of `object`.
template <typename... Args>
jsg::JsObject call(jsg::Lock& js, jsg::JsObject object, kj::StringPtr name, Args&&... args) {
  auto method = KJ_ASSERT_NONNULL(object.get(js, name).tryCast<jsg::JsFunction>());
  return KJ_ASSERT_NONNULL(
      method.call(js, object, kj::fwd<Args>(args)...).template tryCast<jsg::JsObject>());
}

uint length(jsg::JsObject array) {
  return KJ_ASSERT_NONNULL(jsg::JsValue(array).tryCast<jsg::JsArray>()).size();
}

// A SELECT over a literal VALUES list returns rows without performing any writes, so we don't have
// to drive the output gate / commit machinery just to get a cursor with multiple rows.
constexpr kj::StringPtr kFiveRowQuery =
    "SELECT column1 AS v FROM (VALUES (1), (2), (3), (4), (5))"_kj;

struct Database {
  kj::Own<const kj::Directory> dir = kj::newInMemoryDirectory(kj::nullClock());
  SqliteDatabase::Vfs vfs{*dir};
  OutputGate gate;
  ActorSqlite actorSqlite{
    kj::heap<SqliteDatabase>(vfs, kj::Path({"db"}), kj::WriteMode::CREATE | kj::WriteMode::MODIFY),
    gate, [](SpanParent) -> kj::Promise<void> { return kj::READY_NOW; }};
};

// Runs `callback` with the `storage.sql` of a freshly-built, SQL-enabled DurableObjectStorage inside
// an IoContext.
void runWithSql(TestFixture& fixture, kj::Function<void(jsg::Lock&, jsg::JsObject)> callback) {
  // Outlives the IoContext, which owns the statements that `storage.sql` caches.
  kj::Own<Database> database;
  fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;

    database = kj::heap<Database>();
    auto storage = js.allocWrapped<DurableObjectStorage>(
        IoContext::current().addObject(static_cast<ActorCacheInterface&>(database->actorSqlite)),
        /*enableSql=*/true);
    callback(js, KJ_ASSERT_NONNULL(storage.get(js, "sql"_kj).tryCast<jsg::JsObject>()));
    return kj::READY_NOW;
  });
}

KJ_TEST("toArray() returns all rows when the isolate is healthy") {
  TestFixture fixture;
  runWithSql(fixture, [](jsg::Lock& js, jsg::JsObject sql) {
    auto rows = call(js, call(js, sql, "exec"_kj, js.str(kFiveRowQuery)), "toArray"_kj);
    KJ_EXPECT(length(rows) == 5);
  });
}

void expectToArrayOom(jsg::Lock& js, jsg::JsObject sql, kj::StringPtr query) {
  auto cursor = call(js, sql, "exec"_kj, js.str(query));
  bool threw = false;
  JSG_TRY(js) {
    call(js, cursor, "toArray"_kj);
  }
  JSG_CATCH(exception) {
    threw = true;
    auto message = kj::str(jsg::JsValue(exception.getHandle(js)));
    KJ_EXPECT(message.contains("result set is too large to fit in memory"), message);
  }
  KJ_EXPECT(threw, "toArray() didn't throw", query);
}

KJ_TEST("toArray() aborts once the isolate has excessively exceeded its heap "
        "limit") {
  TestFixture fixture;
  runWithSql(fixture, [&fixture](jsg::Lock& js, jsg::JsObject sql) {
    // Simulate the isolate having been condemned for excessively exceeding its heap limit, as the
    // NearHeapLimitCallback would do synchronously mid-iteration in production.
    fixture.setHeapLimitExcessivelyExceeded(true);

    expectToArrayOom(js, sql, kFiveRowQuery);
    expectToArrayOom(js, sql, "SELECT 1 AS v"_kj);
  });
}

KJ_TEST("toArray() does not throw on an empty result set even when the isolate "
        "is already condemned") {
  TestFixture fixture;
  runWithSql(fixture, [&fixture](jsg::Lock& js, jsg::JsObject sql) {
    fixture.setHeapLimitExcessivelyExceeded(true);

    // The guard is checked only after a row is appended, so a query that yields no rows must not
    // throw the misleading "result set is too large" error.
    auto cursor = call(js, sql, "exec"_kj, js.str("SELECT column1 FROM (VALUES (1)) WHERE 0"_kj));
    KJ_EXPECT(length(call(js, cursor, "toArray"_kj)) == 0);
  });
}

KJ_TEST("reading on after an error throws rather than looking like the end of the results") {
  TestFixture fixture;
  runWithSql(fixture, [](jsg::Lock& js, jsg::JsObject sql) {
    auto expectError = [&](jsg::JsObject object, kj::StringPtr method, kj::StringPtr expected) {
      bool threw = false;
      JSG_TRY(js) {
        call(js, object, method);
      }
      JSG_CATCH(exception) {
        threw = true;
        auto message = kj::str(jsg::JsValue(exception.getHandle(js)));
        KJ_EXPECT(message.contains(expected), method, message);
      }
      KJ_EXPECT(threw, method, expected);
    };
    auto isDone = [&](jsg::JsObject cursor) {
      return call(js, cursor, "next"_kj).get(js, "done"_kj).isTrue();
    };
    auto exec = [&]() {
      // The third row fails.
      return call(js, sql, "exec"_kj,
          js.str("SELECT CASE WHEN column1 = 3 THEN json('bad') ELSE column1 END AS v "
                 "FROM (VALUES (1), (2), (3), (4), (5))"_kj));
    };
    constexpr auto SQL_ERROR = "malformed JSON"_kj;
    constexpr auto EARLIER_ERROR = "closed by an earlier error"_kj;

    {
      auto cursor = exec();
      auto raw = call(js, cursor, "raw"_kj);
      KJ_EXPECT(!isDone(cursor));
      expectError(cursor, "next"_kj, SQL_ERROR);
      for (auto method: {"next"_kj, "toArray"_kj, "one"_kj}) {
        expectError(cursor, method, EARLIER_ERROR);
      }
      expectError(raw, "next"_kj, EARLIER_ERROR);

      // The application can still close it, and then it is like any other closed cursor.
      auto close = KJ_ASSERT_NONNULL(cursor.get(js, "close"_kj).tryCast<jsg::JsFunction>());
      close.call(js, cursor);
      KJ_EXPECT(isDone(cursor));
    }
    {
      auto cursor = exec();
      expectError(cursor, "toArray"_kj, SQL_ERROR);
      expectError(cursor, "toArray"_kj, EARLIER_ERROR);
      expectError(cursor, "next"_kj, EARLIER_ERROR);
    }
  });
}

KJ_TEST("SqlStorage enforces native bounds on bindings, fetch size, and frozen names") {
  TestFixture fixture;
  kj::Own<Database> database;
  fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;
    database = kj::heap<Database>();
    auto storage = js.alloc<DurableObjectStorage>(js,
        IoContext::current().addObject(static_cast<ActorCacheInterface&>(database->actorSqlite)),
        /*enableSql=*/true);
    auto handle = js.allocWrapped<SqlStorage>(kj::mv(storage));

    auto expectRangeError = [&](auto&& fn, kj::StringPtr label) {
      bool threw = false;
      JSG_TRY(js) {
        fn();
      }
      JSG_CATCH(exception) {
        threw = true;
        auto message = kj::str(jsg::JsValue(exception.getHandle(js)));
        KJ_EXPECT(message.contains("RangeError"), label, message);
      }
      KJ_EXPECT(threw, label);
    };

    // Hostile sparse array of length 2^32 - 1 must be rejected without allocating.
    auto hugeBindings = v8::Array::New(js.v8Isolate, 0);
    jsg::check(hugeBindings->Set(js.v8Context(), js.str("length"_kj), js.num(4294967295.0)));
    expectRangeError([&]() {
      call(js, handle, "exec"_kj, js.str("SELECT 1"_kj), jsg::JsArray(hugeBindings));
    }, "huge bindings");

    auto batch = call(js, handle, "exec"_kj, js.str(kFiveRowQuery), js.arr());
    auto batchArr = KJ_ASSERT_NONNULL(jsg::JsValue(batch).tryCast<jsg::JsArray>());
    // [names, reused, rowsRead, rowsWritten, query]. The first row isn't converted until it's read.
    KJ_ASSERT(batchArr.size() == 5);
    auto names = KJ_ASSERT_NONNULL(batchArr.get(js, 0).tryCast<jsg::JsArray>());
    // Sloppy-mode Set() silently refuses writes on a frozen array; verify the element stays "v"
    // and is non-writable and non-configurable.
    jsg::check(v8::Local<v8::Array>(names)->Set(js.v8Context(), 0, js.str("mut"_kj)));
    KJ_EXPECT(kj::str(names.get(js, 0)) == "v");
    auto attrs = jsg::check(
        v8::Local<v8::Array>(names)->GetPropertyAttributes(js.v8Context(), js.str("0"_kj)));
    KJ_EXPECT((attrs & v8::ReadOnly) != 0);
    KJ_EXPECT((attrs & v8::DontDelete) != 0);

    auto query = KJ_ASSERT_NONNULL(batchArr.get(js, 4).tryCast<jsg::JsObject>());
    expectRangeError([&]() { call(js, query, "fetch"_kj, js.num(0)); }, "fetch(0)");
    expectRangeError([&]() { call(js, query, "fetch"_kj, js.num(SqlStorage::MAX_FETCH_ROWS + 1)); },
        "fetch(MAX_FETCH_ROWS + 1)");
    expectRangeError(
        [&]() { call(js, query, "fetch"_kj, js.num(4294967295.0)); }, "fetch(0xFFFFFFFF)");
    return kj::READY_NOW;
  });
}

KJ_TEST("EXPLAIN ROLLBACK TO does not trigger native rollback callbacks") {
  auto dir = kj::newInMemoryDirectory(kj::nullClock());
  SqliteDatabase::Vfs vfs(*dir);
  SqliteDatabase db(vfs, kj::Path({"explain"}), kj::WriteMode::CREATE | kj::WriteMode::MODIFY);
  uint rollbackCalls = 0;
  db.run("SAVEPOINT sp");
  db.onRollback([&]() { rollbackCalls++; });
  db.run("EXPLAIN ROLLBACK TO sp");
  KJ_EXPECT(rollbackCalls == 0);
  db.run("ROLLBACK TO sp");
  KJ_EXPECT(rollbackCalls == 1);
  db.run("RELEASE sp");
}

class DummyTokenizableChannel final: public IoChannelFactory::TokenizableChannel {
 public:
  void requireAllowsTransfer() override {}
  kj::OneOf<kj::Array<kj::byte>, kj::Promise<kj::Array<kj::byte>>> getTokenMaybeSync(
      IoChannelFactory::ChannelTokenUsage) override {
    return kj::arr<kj::byte>(0x01);
  }
};

KJ_TEST("StoredExternalHandler resets blocker on rollback and clears nested savedWrites") {
  kj::EventLoop loop;
  kj::WaitScope ws(loop);
  auto dir = kj::newInMemoryDirectory(kj::nullClock());
  SqliteDatabase::Vfs vfs(*dir);
  OutputGate gate;
  ActorSqlite actorSqlite(kj::heap<SqliteDatabase>(
                              vfs, kj::Path({"db"}), kj::WriteMode::CREATE | kj::WriteMode::MODIFY),
      gate, [](SpanParent) -> kj::Promise<void> { return kj::READY_NOW; });

  auto& kv = KJ_ASSERT_NONNULL(actorSqlite.getSqliteKv());
  StoredExternalHandler handler(actorSqlite, kv);
  auto chan = kj::rc<DummyTokenizableChannel>();

  auto startExplicitTxn = [&]() {
    auto res = actorSqlite.startTransaction();
    while (res.is<kj::Promise<void>>()) {
      res.get<kj::Promise<void>>().wait(ws);
      res = actorSqlite.startTransaction();
    }
    return kj::mv(KJ_ASSERT_NONNULL(res.tryGet<kj::Own<ActorCacheInterface::Transaction>>()));
  };

  // Hold A's token pending through rollback; the next transaction must still block on B's token
  // and persist B's token to SQLite before commit completes.
  {
    auto txn = startExplicitTxn();
    auto pafA = kj::newPromiseAndFulfiller<kj::Array<kj::byte>>();
    {
      StoredExternalHandler::Serializer ser(handler, "k"_kj);
      ser.writeChannel(chan.addRef(), kj::mv(pafA.promise));
    }
    txn->rollback().wait(ws);
  }

  kv.put("k"_kj, kj::arr<kj::byte>(0x01));
  auto pafB = kj::newPromiseAndFulfiller<kj::Array<kj::byte>>();
  {
    StoredExternalHandler::Serializer ser(handler, "k"_kj);
    ser.writeChannel(chan.addRef(), kj::mv(pafB.promise));
  }

  // Commit must wait until B's token resolves.
  auto waitPromise = gate.wait(nullptr);
  KJ_EXPECT(!waitPromise.poll(ws));

  pafB.fulfiller->fulfill(kj::arr<kj::byte>(0xcc, 0xdd));
  waitPromise.wait(ws);

  // Read directly from SQLite (bypassing pendingWrites, as a fresh actor does).
  auto persisted = kv.getExternals("k"_kj);
  KJ_ASSERT(persisted.size() == 1);
  KJ_EXPECT(persisted[0].asPtr() == kj::arr<kj::byte>(0xcc, 0xdd).asPtr());

  // Rolling back an explicit parent transaction while a SyncNestedTransaction is open must also
  // clear the child's savedWrites so unwinding the child does not resurrect the rolled-back channel.
  {
    auto txn = startExplicitTxn();
    auto pafParent = kj::newPromiseAndFulfiller<kj::Array<kj::byte>>();
    {
      StoredExternalHandler::Serializer ser(handler, "nested-rb"_kj);
      ser.writeChannel(chan.addRef(), kj::mv(pafParent.promise));
    }
    {
      StoredExternalHandler::SyncNestedTransaction child(handler);
      txn->rollback().wait(ws);
    }
    auto afterUnwind = handler.readExternals("nested-rb"_kj);
    KJ_ASSERT(afterUnwind.is<kj::Array<kj::Array<kj::byte>>>());
    KJ_EXPECT(afterUnwind.get<kj::Array<kj::Array<kj::byte>>>().size() == 0);
  }
}

KJ_TEST("a canceled stub write unblocks the commit and never stores its token") {
  kj::EventLoop loop;
  kj::WaitScope ws(loop);
  auto dir = kj::newInMemoryDirectory(kj::nullClock());
  SqliteDatabase::Vfs vfs(*dir);
  OutputGate gate;
  ActorSqlite actorSqlite(kj::heap<SqliteDatabase>(
                              vfs, kj::Path({"db"}), kj::WriteMode::CREATE | kj::WriteMode::MODIFY),
      gate, [](SpanParent) -> kj::Promise<void> { return kj::READY_NOW; });
  auto& kv = KJ_ASSERT_NONNULL(actorSqlite.getSqliteKv());
  StoredExternalHandler handler(actorSqlite, kv);

  kv.put("k"_kj, kj::arr<kj::byte>(0x01));
  auto paf = kj::newPromiseAndFulfiller<kj::Array<kj::byte>>();
  {
    StoredExternalHandler::Serializer ser(handler, "k"_kj);
    ser.writeChannel(kj::rc<DummyTokenizableChannel>(), kj::mv(paf.promise));
  }
  auto committed = gate.wait(nullptr);
  KJ_EXPECT(!committed.poll(ws));

  handler.cancelPutExternals("k"_kj);
  committed.wait(ws);

  paf.fulfiller->fulfill(kj::arr<kj::byte>(0xcc));
  ws.poll();
  KJ_EXPECT(kv.getExternals("k"_kj).size() == 0);
}

KJ_TEST("a rejected token breaks the output gate and stores nothing") {
  kj::EventLoop loop;
  kj::WaitScope ws(loop);
  auto dir = kj::newInMemoryDirectory(kj::nullClock());
  SqliteDatabase::Vfs vfs(*dir);
  OutputGate gate;
  uint commits = 0;
  ActorSqlite actorSqlite(kj::heap<SqliteDatabase>(
                              vfs, kj::Path({"db"}), kj::WriteMode::CREATE | kj::WriteMode::MODIFY),
      gate, [&](SpanParent) -> kj::Promise<void> {
    ++commits;
    return kj::READY_NOW;
  });
  auto& kv = KJ_ASSERT_NONNULL(actorSqlite.getSqliteKv());
  StoredExternalHandler handler(actorSqlite, kv);

  kv.put("k"_kj, kj::arr<kj::byte>(0x01));
  auto paf = kj::newPromiseAndFulfiller<kj::Array<kj::byte>>();
  {
    StoredExternalHandler::Serializer ser(handler, "k"_kj);
    ser.writeChannel(kj::rc<DummyTokenizableChannel>(), kj::mv(paf.promise));
  }
  auto committed = gate.wait(nullptr);
  KJ_EXPECT(!committed.poll(ws));

  paf.fulfiller->reject(KJ_EXCEPTION(FAILED, "no token"));
  KJ_EXPECT_THROW_MESSAGE("no token", committed.wait(ws));
  KJ_EXPECT(commits == 0);
}

}  // namespace
}  // namespace workerd::api
