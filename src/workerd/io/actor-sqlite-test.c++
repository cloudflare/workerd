// Copyright (c) 2024 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include "actor-sqlite.h"
#include "io-gate.h"

#include <workerd/util/capnp-mock.h>
#include <workerd/util/sentry.h>
#include <workerd/util/test.h>

#include <sqlite3.h>

#include <kj/debug.h>
#include <kj/test.h>

namespace workerd {
namespace {

static constexpr kj::Date oneMs = 1 * kj::MILLISECONDS + kj::UNIX_EPOCH;
static constexpr kj::Date twoMs = 2 * kj::MILLISECONDS + kj::UNIX_EPOCH;
static constexpr kj::Date threeMs = 3 * kj::MILLISECONDS + kj::UNIX_EPOCH;
static constexpr kj::Date fourMs = 4 * kj::MILLISECONDS + kj::UNIX_EPOCH;
static constexpr kj::Date fiveMs = 5 * kj::MILLISECONDS + kj::UNIX_EPOCH;
static constexpr kj::Date sixMs = 6 * kj::MILLISECONDS + kj::UNIX_EPOCH;
static constexpr kj::Date tenMs = 10 * kj::MILLISECONDS + kj::UNIX_EPOCH;
// Used as the "current time" parameter for armAlarmHandler in tests.
// Set to epoch (before all test alarm times) so existing tests aren't affected by
// the overdue alarm check.
static constexpr kj::Date testCurrentTime = kj::UNIX_EPOCH;

template <typename T>
kj::Promise<T> eagerlyReportExceptions(kj::Promise<T> promise, kj::SourceLocation location = {}) {
  return promise.eagerlyEvaluate([location](kj::Exception&& e) -> T {
    KJ_LOG_AT(ERROR, location, e);
    kj::throwException(kj::mv(e));
  });
}

// Expect that a synchronous result is returned.
template <typename T>
T expectSync(kj::OneOf<T, kj::Promise<T>> result, kj::SourceLocation location = {}) {
  KJ_SWITCH_ONEOF(result) {
    KJ_CASE_ONEOF(promise, kj::Promise<T>) {
      KJ_FAIL_ASSERT_AT(location, "result was unexpectedly asynchronous");
    }
    KJ_CASE_ONEOF(value, T) {
      return kj::mv(value);
    }
  }
  KJ_UNREACHABLE;
}

struct ActorSqliteTestOptions final {
  bool monitorOutputGate = true;
};

struct ActorSqliteTest final: public kj::PtrTarget {
  kj::Weak<ActorSqliteTest> addWeak() {
    return addWeakToThis();
  }

  kj::EventLoop loop;
  kj::WaitScope ws;

  OutputGate gate;
  kj::Own<const kj::Directory> vfsDir;
  SqliteDatabase::Vfs vfs;
  SqliteDatabase db;

  struct Call final {
    kj::String desc;
    kj::Own<kj::PromiseFulfiller<void>> fulfiller;
  };
  kj::Vector<Call> calls;

  struct ActorSqliteTestHooks final: public ActorSqlite::Hooks {
   public:
    explicit ActorSqliteTestHooks(ActorSqliteTest& parent): parent(parent) {}

    kj::Promise<void> scheduleRun(
        kj::Maybe<kj::Date> newAlarmTime, kj::Promise<void> priorTask) override {
      KJ_IF_SOME(h, parent.scheduleRunWithPriorHandler) {
        return h(newAlarmTime, kj::mv(priorTask));
      }
      KJ_IF_SOME(h, parent.scheduleRunHandler) {
        return h(newAlarmTime);
      }
      return parent.recordScheduleRun(newAlarmTime);
    }

    ActorSqliteTest& parent;
  };
  kj::Maybe<kj::Function<kj::Promise<void>(kj::Maybe<kj::Date>)>> scheduleRunHandler;
  kj::Maybe<kj::Function<kj::Promise<void>(kj::Maybe<kj::Date>, kj::Promise<void>)>>
      scheduleRunWithPriorHandler;
  ActorSqliteTestHooks hooks = ActorSqliteTestHooks(*this);

  ActorSqlite actor;

  kj::Promise<void> gateBrokenPromise;
  kj::UnwindDetector unwindDetector;

  explicit ActorSqliteTest(ActorSqliteTestOptions options = {})
      : ws(loop),
        vfsDir(kj::newInMemoryDirectory(kj::nullClock())),
        vfs(*vfsDir),
        db(vfs, kj::Path({"foo"}), kj::WriteMode::CREATE | kj::WriteMode::MODIFY),
        actor(kj::attachRef(db), gate, KJ_BIND_METHOD(*this, commitCallback), hooks),
        gateBrokenPromise(options.monitorOutputGate ? eagerlyReportExceptions(gate.onBroken())
                                                    : kj::Promise<void>(kj::READY_NOW)) {
    db.afterReset([this](SqliteDatabase& cbDb) {
      KJ_ASSERT(&db == &cbDb);
      KJ_ASSERT(actor.isCommitScheduled(),
          "actor should have a commit scheduled during afterReset() callback");
    });
  }

  ~ActorSqliteTest() noexcept(false) {
    if (!unwindDetector.isUnwinding()) {
      // Make sure if the output gate has been broken, the exception was reported. This is
      // important to report errors thrown inside flush(), since those won't otherwise propagate
      // into the test body.
      gateBrokenPromise.poll(ws);

      // Make sure there's no outstanding async work we haven't considered:
      pollAndExpectCalls({}, "unexpected calls at end of test");
    }
  }

  kj::Promise<void> commitCallback(SpanParent) {
    auto [promise, fulfiller] = kj::newPromiseAndFulfiller<void>();
    calls.add(Call{kj::str("commit"), kj::mv(fulfiller)});
    return kj::mv(promise);
  }

  kj::Promise<void> recordScheduleRun(kj::Maybe<kj::Date> newAlarmTime) {
    auto desc = newAlarmTime.map([](auto& t) {
      return kj::str("scheduleRun(", t, ")");
    }).orDefault(kj::str("scheduleRun(none)"));
    auto [promise, fulfiller] = kj::newPromiseAndFulfiller<void>();
    calls.add(Call{kj::mv(desc), kj::mv(fulfiller)});
    return kj::mv(promise);
  }

  // Makes the mock scheduler send a request only once its `priorTask` has finished, as a scheduler
  // does that can't keep concurrent requests in order. Without this, it sends every request at
  // once.
  void sendRequestsAfterPriorTask() {
    scheduleRunWithPriorHandler = [this](kj::Maybe<kj::Date> newAlarmTime,
                                      kj::Promise<void> priorTask) -> kj::Promise<void> {
      return priorTask.then([weakThis = addWeakToThis(), newAlarmTime]() {
        return KJ_REQUIRE_NONNULL(weakThis.tryGet(), "test ended before scheduleRun")
            .recordScheduleRun(newAlarmTime);
      });
    };
  }

  // Polls the event loop, then asserts that the description of calls up to this point match the
  // expectation and returns their fulfillers.  Also clears the call log.
  //
  // TODO(cleanup): Is there a better way to do mocks?  capnp-mock looks nice, but seems a bit
  // heavyweight for this test.
  kj::Vector<kj::Own<kj::PromiseFulfiller<void>>> pollAndExpectCalls(
      std::initializer_list<kj::StringPtr> expCallDescs,
      kj::StringPtr message = ""_kj,
      kj::SourceLocation location = {}) {
    ws.poll();
    auto callDescs = KJ_MAP(c, calls) { return kj::str(c.desc); };
    KJ_ASSERT_AT(callDescs == heapArray(expCallDescs), location, kj::str(message));
    auto fulfillers = KJ_MAP(c, calls) { return kj::mv(c.fulfiller); };
    calls.clear();
    return kj::mv(fulfillers);
  }

  // A few driver methods for convenience.
  auto get(kj::StringPtr key, ActorCache::ReadOptions options = {}) {
    return actor.get(kj::str(key), options);
  }
  auto getAlarm(ActorCache::ReadOptions options = {}) {
    return actor.getAlarm(options);
  }
  auto put(kj::StringPtr key, kj::StringPtr value, ActorCache::WriteOptions options = {}) {
    return actor.put(kj::str(key), kj::heapArray(value.asBytes()), options, nullptr);
  }
  auto putMultiple(
      kj::Array<ActorCache::KeyValuePair> pairs, ActorCache::WriteOptions options = {}) {
    return actor.put(kj::mv(pairs), options, nullptr);
  }
  auto startTransaction() {
    return KJ_ASSERT_NONNULL(
        actor.startTransaction().tryGet<kj::Own<ActorCacheInterface::Transaction>>());
  }
  auto putMultipleExplicitTxn(
      kj::Array<ActorCache::KeyValuePair> pairs, ActorCache::WriteOptions options = {}) {
    auto txn = startTransaction();
    txn->put(kj::mv(pairs), options, nullptr);
    return txn->commit();
  }
  auto deleteMultiple(kj::Array<kj::String> keys, ActorCache::WriteOptions options = {}) {
    return actor.delete_(kj::mv(keys), options, nullptr);
  }
  auto setAlarm(kj::Maybe<kj::Date> newTime, ActorCache::WriteOptions options = {}) {
    return actor.setAlarm(newTime, options, nullptr);
  }
  auto sync() {
    return actor.onNoPendingFlush(nullptr);
  }
};

KJ_TEST("initial alarm value is unset") {
  ActorSqliteTest test;

  KJ_ASSERT(expectSync(test.getAlarm()) == kj::none);
}

KJ_TEST("destroying the storage rolls back an implicit transaction that is still open") {
  kj::EventLoop loop;
  kj::WaitScope ws(loop);
  OutputGate gate;
  auto dir = kj::newInMemoryDirectory(kj::nullClock());
  SqliteDatabase::Vfs vfs(*dir);
  SqliteDatabase db(vfs, kj::Path({"foo"}), kj::WriteMode::CREATE | kj::WriteMode::MODIFY);
  db.run("CREATE TABLE t (v)");
  {
    ActorSqlite actor(
        kj::attachRef(db), gate, [](SpanParent) -> kj::Promise<void> { return kj::READY_NOW; });
    // Nothing runs the event loop, so this isn't committed, and shutdown() isn't called.
    db.run("INSERT INTO t VALUES (1)");
    KJ_ASSERT(actor.isCommitScheduled());
  }
  KJ_EXPECT(db.run("SELECT count(*) FROM t").getInt(0) == 0);
}

KJ_TEST("can set and get alarm") {
  ActorSqliteTest test;

  test.setAlarm(oneMs);
  test.pollAndExpectCalls({"scheduleRun(1ms)"})[0]->fulfill();
  test.pollAndExpectCalls({"commit"})[0]->fulfill();

  KJ_ASSERT(expectSync(test.getAlarm()) == oneMs);
}

KJ_TEST("check put multiple wraps operations in a transaction") {
  ActorSqliteTest test;

  kj::Vector<ActorCache::KeyValuePair> putKVs;
  putKVs.add(ActorCache::KeyValuePair{kj::str("foo"), kj::heapArray("bar"_kj.asBytes())});

  // NoTxn test
  {
    // Check that we're in a NoTxn
    KJ_ASSERT(!test.actor.isCommitScheduled());
    test.putMultiple(putKVs.releaseAsArray());
    // During write, all NoTxn operations are wrapped in an ImplicitTxn.
    auto commitFulfiller = kj::mv(test.pollAndExpectCalls({"commit"})[0]);
    commitFulfiller->fulfill();
    KJ_ASSERT(KJ_ASSERT_NONNULL(expectSync(test.get("foo"))) == "bar"_kj.asBytes());
  }

  // ExplicitTxn test
  {
    putKVs.add(ActorCache::KeyValuePair{kj::str("foo2"), kj::heapArray("bar2"_kj.asBytes())});
    KJ_ASSERT(!test.actor.isCommitScheduled());
    // Similar to the previous putMultiple, but wrapped in a transactionSync (ExplicitTxn)
    test.putMultipleExplicitTxn(putKVs.releaseAsArray());
    auto commitFulfiller = kj::mv(test.pollAndExpectCalls({"commit"})[0]);
    commitFulfiller->fulfill();
    KJ_ASSERT(KJ_ASSERT_NONNULL(expectSync(test.get("foo2"))) == "bar2"_kj.asBytes());
  }

  // ImplicitTxn test
  {
    // A single put will create an ImplicitTxn that we can use to wrap our putMultiple into.
    KJ_ASSERT(!test.actor.isCommitScheduled());
    test.put("baz", "bat");

    // By now, we should check there's a commit scheduled in a ImplicitTxn.
    KJ_ASSERT(test.actor.isCommitScheduled());
    putKVs.add(ActorCache::KeyValuePair{kj::str("foo3"), kj::heapArray("bar3"_kj.asBytes())});
    test.putMultiple(putKVs.releaseAsArray());

    auto commitFulfiller = kj::mv(test.pollAndExpectCalls({"commit"})[0]);
    KJ_ASSERT(KJ_ASSERT_NONNULL(expectSync(test.get("baz"))) == "bat"_kj.asBytes());
    KJ_ASSERT(KJ_ASSERT_NONNULL(expectSync(test.get("foo3"))) == "bar3"_kj.asBytes());
    commitFulfiller->fulfill();
  }
}

KJ_TEST("check put multiple wraps operations in a transaction") {
  ActorSqliteTest test;

  kj::Vector<ActorCache::KeyValuePair> putKVs;
  putKVs.add(ActorCache::KeyValuePair{kj::str("foo"), kj::heapArray("bar"_kj.asBytes())});

  // NoTxn test
  {
    // Check that we're in a NoTxn
    KJ_ASSERT(!test.actor.isCommitScheduled());
    test.putMultiple(putKVs.releaseAsArray());
    // During write, all NoTxn operations are wrapped in an ImplicitTxn.
    auto commitFulfiller = kj::mv(test.pollAndExpectCalls({"commit"})[0]);
    commitFulfiller->fulfill();
    KJ_ASSERT(KJ_ASSERT_NONNULL(expectSync(test.get("foo"))) == "bar"_kj.asBytes());
  }

  // ExplicitTxn test
  {
    putKVs.add(ActorCache::KeyValuePair{kj::str("foo2"), kj::heapArray("bar2"_kj.asBytes())});
    KJ_ASSERT(!test.actor.isCommitScheduled());
    // Similar to the previous putMultiple, but wrapped in a transactionSync (ExplicitTxn)
    test.putMultipleExplicitTxn(putKVs.releaseAsArray());
    auto commitFulfiller = kj::mv(test.pollAndExpectCalls({"commit"})[0]);
    commitFulfiller->fulfill();
    KJ_ASSERT(KJ_ASSERT_NONNULL(expectSync(test.get("foo2"))) == "bar2"_kj.asBytes());
  }

  // ImplicitTxn test
  {
    // A single put will create an ImplicitTxn that we can use to wrap our putMultiple into.
    KJ_ASSERT(!test.actor.isCommitScheduled());
    test.put("baz", "bat");

    // By now, we should check there's a commit scheduled in a ImplicitTxn.
    KJ_ASSERT(test.actor.isCommitScheduled());
    putKVs.add(ActorCache::KeyValuePair{kj::str("foo3"), kj::heapArray("bar3"_kj.asBytes())});
    test.putMultiple(putKVs.releaseAsArray());

    auto commitFulfiller = kj::mv(test.pollAndExpectCalls({"commit"})[0]);
    KJ_ASSERT(KJ_ASSERT_NONNULL(expectSync(test.get("baz"))) == "bat"_kj.asBytes());
    KJ_ASSERT(KJ_ASSERT_NONNULL(expectSync(test.get("foo3"))) == "bar3"_kj.asBytes());
    commitFulfiller->fulfill();
  }
}

KJ_TEST("check put multiple wraps operations in a transaction and rollback on error") {
  ActorSqliteTest test;

  // We expect that putMultiple is all or nothing, rolling back if a single put fails.

  kj::Vector<ActorCache::KeyValuePair> putKVs;

  // Add some regular key-value pairs that we know are supported
  putKVs.add(ActorCache::KeyValuePair{kj::str("foo"), kj::heapArray("bar"_kj.asBytes())});
  putKVs.add(ActorCache::KeyValuePair{kj::str("foo2"), kj::heapArray("bar2"_kj.asBytes())});
  putKVs.add(ActorCache::KeyValuePair{kj::str("foo3"), kj::heapArray("bar3"_kj.asBytes())});

  // Now create a key that's too large. Should fail with  string or blob too big: SQLITE_TOOBIG
  auto tooLongKey = kj::heapString(SqliteDatabase::MAX_ROW_LENGTH + 1);
  tooLongKey.asArray().fill('a');
  // Add it to our KV array
  putKVs.add(ActorCache::KeyValuePair{kj::str(tooLongKey), kj::heapArray("bar"_kj.asBytes())});

  // NoTxn test
  {
    // Check that we're in a NoTxn
    KJ_ASSERT(!test.actor.isCommitScheduled());
    try {
      test.putMultiple(putKVs.releaseAsArray());
      // During write, all NoTxn operations are wrapped in an ImplicitTxn.
      auto commitFulfiller = kj::mv(test.pollAndExpectCalls({"commit"})[0]);
      commitFulfiller->fulfill();
      KJ_UNREACHABLE;
    } catch (kj::Exception& e) {
      KJ_ASSERT(
          e.getDescription() == "expected false; jsg.Error: string or blob too big: SQLITE_TOOBIG");
    }
    KJ_ASSERT(expectSync(test.get(kj::str("foo"))) == kj::none);
    KJ_ASSERT(expectSync(test.get(kj::str("foo2"))) == kj::none);
    KJ_ASSERT(expectSync(test.get(kj::str("foo3"))) == kj::none);
  }

  // Reset the transaction state by going async, which will cause the ImplicitTxn to commit.
  {
    auto commitFulfiller = kj::mv(test.pollAndExpectCalls({"commit"})[0]);
    commitFulfiller->fulfill();
  }

  // ExplicitTxn test
  {
    KJ_ASSERT(!test.actor.isCommitScheduled());
    // Similar to the previous putMultiple, but wrapped in a transactionSync (ExplicitTxn)
    test.putMultipleExplicitTxn(putKVs.releaseAsArray());
    auto commitFulfiller = kj::mv(test.pollAndExpectCalls({"commit"})[0]);
    commitFulfiller->fulfill();
    KJ_ASSERT(expectSync(test.get(kj::str("foo"))) == kj::none);
    KJ_ASSERT(expectSync(test.get(kj::str("foo2"))) == kj::none);
    KJ_ASSERT(expectSync(test.get(kj::str("foo3"))) == kj::none);
  }

  // ImplicitTxn test
  {
    // A single put will create an ImplicitTxn that we can use to wrap our putMultiple into.
    KJ_ASSERT(!test.actor.isCommitScheduled());
    test.put("baz", "bat");

    // By now, we should check there's a commit scheduled in a ImplicitTxn.
    KJ_ASSERT(test.actor.isCommitScheduled());
    test.putMultiple(putKVs.releaseAsArray());

    auto commitFulfiller = kj::mv(test.pollAndExpectCalls({"commit"})[0]);
    // The single put succeeded, but the putMultiple did not.
    KJ_ASSERT(KJ_ASSERT_NONNULL(expectSync(test.get("baz"))) == "bat"_kj.asBytes());
    KJ_ASSERT(expectSync(test.get(kj::str("foo"))) == kj::none);
    KJ_ASSERT(expectSync(test.get(kj::str("foo2"))) == kj::none);
    KJ_ASSERT(expectSync(test.get(kj::str("foo3"))) == kj::none);
    commitFulfiller->fulfill();
  }
}

KJ_TEST("alarm write happens transactionally with storage ops") {
  ActorSqliteTest test;

  test.setAlarm(oneMs);
  test.put("foo", "bar");
  test.pollAndExpectCalls({"scheduleRun(1ms)"})[0]->fulfill();
  test.pollAndExpectCalls({"commit"})[0]->fulfill();

  KJ_ASSERT(expectSync(test.getAlarm()) == oneMs);
  KJ_ASSERT(KJ_ASSERT_NONNULL(expectSync(test.get("foo"))) == "bar"_kj.asBytes());
}

KJ_TEST("storage op without alarm change does not wait on scheduler") {
  ActorSqliteTest test;

  test.put("foo", "bar");
  test.pollAndExpectCalls({"commit"})[0]->fulfill();

  KJ_ASSERT(KJ_ASSERT_NONNULL(expectSync(test.get("foo"))) == "bar"_kj.asBytes());
  KJ_ASSERT(expectSync(test.getAlarm()) == kj::none);
}

KJ_TEST("alarm scheduling starts synchronously before implicit local db commit") {
  ActorSqliteTest test;

  // workerd has no remote storage, so there is no work done in
  // commitCallback(); the local db is considered durably stored after the synchronous sqlite
  // commit() call returns.  If a commit includes an alarm state change that requires scheduling
  // before the commit call, it needs to happen synchronously.  Since workerd synchronously
  // schedules alarms, we just need to ensure that the database is in a pre-commit state when
  // scheduleRun() is called.

  // Initialize alarm state to 2ms.
  test.setAlarm(twoMs);
  test.pollAndExpectCalls({"scheduleRun(2ms)"})[0]->fulfill();
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({});

  bool startedScheduleRun = false;
  test.scheduleRunHandler = [&](kj::Maybe<kj::Date>) -> kj::Promise<void> {
    startedScheduleRun = true;

    KJ_EXPECT_THROW_MESSAGE(
        "cannot start a transaction within a transaction", test.db.run("BEGIN TRANSACTION"));

    return kj::READY_NOW;
  };

  test.setAlarm(oneMs);
  KJ_ASSERT(!startedScheduleRun);
  test.ws.poll();
  KJ_ASSERT(startedScheduleRun);

  test.pollAndExpectCalls({"commit"})[0]->fulfill();

  KJ_ASSERT(expectSync(test.getAlarm()) == oneMs);
}

KJ_TEST("alarm scheduling starts synchronously before explicit local db commit") {
  ActorSqliteTest test;

  // Initialize alarm state to 2ms.
  test.setAlarm(twoMs);
  test.pollAndExpectCalls({"scheduleRun(2ms)"})[0]->fulfill();
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({});

  bool startedScheduleRun = false;
  test.scheduleRunHandler = [&](kj::Maybe<kj::Date>) -> kj::Promise<void> {
    startedScheduleRun = true;

    // Not sure if there is a good way to detect savepoint presence without mutating the db state,
    // but this is sufficient to verify the test properties:

    // Verify that we are not within a nested savepoint.
    KJ_EXPECT_THROW_MESSAGE(
        "no such savepoint: _cf_savepoint_1", test.db.run("RELEASE _cf_savepoint_1"));

    // Verify that we are within the root savepoint.
    test.db.run("RELEASE _cf_savepoint_0");
    KJ_EXPECT_THROW_MESSAGE(
        "no such savepoint: _cf_savepoint_0", test.db.run("RELEASE _cf_savepoint_0"));

    // We don't actually care what happens in the test after this point, but it's slightly simpler
    // to re-add the savepoint to allow the test to complete cleanly:
    test.db.run("SAVEPOINT _cf_savepoint_0");

    return kj::READY_NOW;
  };

  {
    auto txn = test.startTransaction();
    txn->setAlarm(oneMs, {}, nullptr);

    KJ_ASSERT(!startedScheduleRun);
    txn->commit();
    KJ_ASSERT(startedScheduleRun);

    test.pollAndExpectCalls({"commit"})[0]->fulfill();
  }

  KJ_ASSERT(expectSync(test.getAlarm()) == oneMs);
}

KJ_TEST("alarm scheduling does not start synchronously before nested explicit local db commit") {
  ActorSqliteTest test;

  // Initialize alarm state to 2ms.
  test.setAlarm(twoMs);
  test.pollAndExpectCalls({"scheduleRun(2ms)"})[0]->fulfill();
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({});

  bool startedScheduleRun = false;
  test.scheduleRunHandler = [&](kj::Maybe<kj::Date>) -> kj::Promise<void> {
    startedScheduleRun = true;
    return kj::READY_NOW;
  };

  {
    auto txn1 = test.startTransaction();

    {
      auto txn2 = test.startTransaction();
      txn2->setAlarm(oneMs, {}, nullptr);

      txn2->commit();
      KJ_ASSERT(!startedScheduleRun);
    }

    txn1->commit();
    KJ_ASSERT(startedScheduleRun);

    test.pollAndExpectCalls({"commit"})[0]->fulfill();
  }

  KJ_ASSERT(expectSync(test.getAlarm()) == oneMs);
}

KJ_TEST("commit doesn't schedule an alarm that an open transaction then rolls back") {
  ActorSqliteTest test;

  test.setAlarm(twoMs);
  test.pollAndExpectCalls({"scheduleRun(2ms)"})[0]->fulfill();
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({});

  // Moving the alarm earlier makes the commit wait for the scheduler, while a transaction opens.
  test.setAlarm(oneMs);
  auto fulfiller1Ms = kj::mv(test.pollAndExpectCalls({"scheduleRun(1ms)"})[0]);
  {
    auto txn = test.startTransaction();
    txn->setAlarm(threeMs, {}, nullptr);
    fulfiller1Ms->fulfill();
    auto commitFulfiller = kj::mv(test.pollAndExpectCalls({"commit"})[0]);
    txn->rollback().wait(test.ws);
    commitFulfiller->fulfill();
  }

  test.pollAndExpectCalls({});
  KJ_ASSERT(expectSync(test.getAlarm()) == oneMs);
}

KJ_TEST("open transaction's alarm is scheduled once the transaction's commit completes") {
  ActorSqliteTest test;

  test.setAlarm(twoMs);
  test.pollAndExpectCalls({"scheduleRun(2ms)"})[0]->fulfill();
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({});

  // Moving the alarm earlier makes the commit wait for the scheduler, while a transaction opens.
  test.setAlarm(oneMs);
  auto fulfiller1Ms = kj::mv(test.pollAndExpectCalls({"scheduleRun(1ms)"})[0]);
  {
    auto txn = test.startTransaction();
    txn->setAlarm(threeMs, {}, nullptr);
    fulfiller1Ms->fulfill();
    auto commit1MsFulfiller = kj::mv(test.pollAndExpectCalls({"commit"})[0]);
    txn->commit();
    auto commit3MsFulfiller = kj::mv(test.pollAndExpectCalls({"commit"})[0]);

    commit1MsFulfiller->fulfill();
    test.pollAndExpectCalls({});
    commit3MsFulfiller->fulfill();
  }

  test.pollAndExpectCalls({"scheduleRun(3ms)"})[0]->fulfill();
  test.pollAndExpectCalls({});
  KJ_ASSERT(expectSync(test.getAlarm()) == threeMs);
}

KJ_TEST("older commit doesn't overwrite a newer committed earlier alarm") {
  ActorSqliteTest test;

  test.setAlarm(fiveMs);
  test.pollAndExpectCalls({"scheduleRun(5ms)"})[0]->fulfill();
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({});

  // Move alarm earlier to 3ms; while waiting for the scheduler, an explicit transaction moves it
  // earlier still to 1ms.
  test.setAlarm(threeMs);
  auto fulfiller3Ms = kj::mv(test.pollAndExpectCalls({"scheduleRun(3ms)"})[0]);
  {
    auto txn = test.startTransaction();
    txn->setAlarm(oneMs, {}, nullptr);
    fulfiller3Ms->fulfill();
    // The 3ms commit must not schedule the transaction's uncommitted 1ms alarm.
    auto commit3MsFulfiller = kj::mv(test.pollAndExpectCalls({"commit"})[0]);

    // Committing the transaction schedules 1ms and starts its own commit while 3ms is still
    // persisting.
    txn->commit();
    auto fulfiller1Ms = kj::mv(test.pollAndExpectCalls({"scheduleRun(1ms)"})[0]);
    fulfiller1Ms->fulfill();
    auto commit1MsFulfiller = kj::mv(test.pollAndExpectCalls({"commit"})[0]);

    // When the older 3ms commit finishes, it must not move the scheduler back from 1ms to 3ms.
    commit3MsFulfiller->fulfill();
    test.pollAndExpectCalls({});
    commit1MsFulfiller->fulfill();
  }

  test.pollAndExpectCalls({});
  KJ_ASSERT(expectSync(test.getAlarm()) == oneMs);
}

KJ_TEST("commit doesn't schedule an alarm from a blocked implicit transaction") {
  ActorSqliteTest test;

  test.setAlarm(twoMs);
  test.pollAndExpectCalls({"scheduleRun(2ms)"})[0]->fulfill();
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({});

  // Moving the alarm earlier makes the commit wait for the scheduler.
  test.setAlarm(oneMs);
  auto fulfiller1Ms = kj::mv(test.pollAndExpectCalls({"scheduleRun(1ms)"})[0]);

  // While that commit waits, a new implicit transaction is blocked on an async task and deletes
  // the alarm.
  auto blockPaf = kj::newPromiseAndFulfiller<void>();
  test.actor.blockTransaction(kj::mv(blockPaf.promise));
  test.setAlarm(kj::none);

  fulfiller1Ms->fulfill();
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  // The first commit must not delete the 1ms alarm before the blocked implicit transaction commits.
  test.pollAndExpectCalls({});

  // Once unblocked, the implicit transaction commits and deletes the alarm.
  blockPaf.fulfiller->fulfill();
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({"scheduleRun(none)"})[0]->fulfill();
  test.pollAndExpectCalls({});
  KJ_ASSERT(expectSync(test.getAlarm()) == kj::none);
}

KJ_TEST("rolled-back transaction doesn't suppress a move-later alarm request") {
  ActorSqliteTest test;

  test.setAlarm(oneMs);
  test.pollAndExpectCalls({"scheduleRun(1ms)"})[0]->fulfill();
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({});

  // Move the alarm later to 2ms and start its database commit.
  test.setAlarm(twoMs);
  auto syncPromise = KJ_ASSERT_NONNULL(test.sync());
  auto commitFulfiller = kj::mv(test.pollAndExpectCalls({"commit"})[0]);

  // While the commit is in flight, an explicit transaction changes the alarm and rolls back.
  {
    auto txn = test.startTransaction();
    txn->setAlarm(threeMs, {}, nullptr);
    txn->rollback().wait(test.ws);
  }

  commitFulfiller->fulfill();
  auto fulfiller2Ms = kj::mv(test.pollAndExpectCalls({"scheduleRun(2ms)"})[0]);
  KJ_ASSERT(!syncPromise.poll(test.ws));

  fulfiller2Ms->fulfill();
  KJ_ASSERT(syncPromise.poll(test.ws));
  syncPromise.wait(test.ws);
  KJ_ASSERT(expectSync(test.getAlarm()) == twoMs);
}

KJ_TEST("synchronous alarm scheduling failure causes local db commit to throw synchronously") {
  ActorSqliteTest test({.monitorOutputGate = false});
  auto promise = test.gate.onBroken();

  auto getLocalAlarm = [&]() -> kj::Maybe<kj::Date> {
    auto query = test.db.run("SELECT value FROM _cf_METADATA WHERE key = 1");
    if (query.isDone() || query.isNull(0)) {
      return kj::none;
    } else {
      return kj::UNIX_EPOCH + query.getInt64(0) * kj::NANOSECONDS;
    }
  };

  // Initialize alarm state to 2ms.
  test.setAlarm(twoMs);
  test.pollAndExpectCalls({"scheduleRun(2ms)"})[0]->fulfill();
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({});

  // Override scheduleRun handler with one that throws synchronously.
  bool startedScheduleRun = false;
  test.scheduleRunHandler = [&](kj::Maybe<kj::Date>) -> kj::Promise<void> {
    startedScheduleRun = true;
    // Must throw synchronously; returning an exception is insufficient.
    kj::throwException(KJ_EXCEPTION(FAILED, "a_sync_fail"));
  };

  KJ_ASSERT(!promise.poll(test.ws));
  test.setAlarm(oneMs);

  // Expect that polling will attempt to commit the implicit transaction, which should
  // synchronously fail when attempting to call scheduleRun() before the db commit, and roll back the
  // local db state to the 2ms alarm.
  KJ_ASSERT(!startedScheduleRun);
  KJ_ASSERT(KJ_REQUIRE_NONNULL(getLocalAlarm()) == oneMs);
  test.ws.poll();
  KJ_ASSERT(startedScheduleRun);
  KJ_ASSERT(KJ_REQUIRE_NONNULL(getLocalAlarm()) == twoMs);

  KJ_ASSERT(promise.poll(test.ws));
  KJ_EXPECT_THROW_MESSAGE("a_sync_fail", promise.wait(test.ws));
}

KJ_TEST("can clear alarm") {
  ActorSqliteTest test;

  // Initialize alarm state to 1ms.
  test.setAlarm(oneMs);
  test.pollAndExpectCalls({"scheduleRun(1ms)"})[0]->fulfill();
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({});
  KJ_ASSERT(expectSync(test.getAlarm()) == oneMs);

  test.setAlarm(kj::none);
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({"scheduleRun(none)"})[0]->fulfill();

  KJ_ASSERT(expectSync(test.getAlarm()) == kj::none);
}

KJ_TEST("can set alarm twice") {
  ActorSqliteTest test;

  test.setAlarm(oneMs);
  test.setAlarm(twoMs);
  test.pollAndExpectCalls({"scheduleRun(2ms)"})[0]->fulfill();
  test.pollAndExpectCalls({"commit"})[0]->fulfill();

  KJ_ASSERT(expectSync(test.getAlarm()) == twoMs);
}

KJ_TEST("setting duplicate alarm is no-op") {
  ActorSqliteTest test;

  test.setAlarm(kj::none);
  test.pollAndExpectCalls({});

  test.setAlarm(oneMs);
  test.pollAndExpectCalls({"scheduleRun(1ms)"})[0]->fulfill();
  test.pollAndExpectCalls({"commit"})[0]->fulfill();

  test.setAlarm(oneMs);
  test.pollAndExpectCalls({});
}

KJ_TEST("tells alarm handler to cancel when committed alarm is empty") {
  ActorSqliteTest test;

  {
    auto armResult = test.actor.armAlarmHandler(oneMs, nullptr, testCurrentTime);
    // We expect armAlarmHandler() to tell us to cancel the alarm.
    KJ_ASSERT(armResult.is<ActorCache::CancelAlarmHandler>());
    auto waitPromise = kj::mv(armResult.get<ActorCache::CancelAlarmHandler>().waitBeforeCancel);

    // We also expect the alarm cancellation to contain a scheduling request to delete the alarm,
    // to handle cases where alarm deletion was durably committed to the database, but a failure
    // occurred before the alarm deletion was conveyed to the alarm scheduler.
    KJ_ASSERT(!waitPromise.poll(test.ws));
    test.pollAndExpectCalls({"scheduleRun(none)"})[0]->fulfill();
    KJ_ASSERT(waitPromise.poll(test.ws));
    waitPromise.wait(test.ws);
  }
}

KJ_TEST("tells alarm handler to reschedule when handler alarm is later than committed alarm") {
  ActorSqliteTest test;

  // Initialize alarm state to 1ms.
  test.setAlarm(oneMs);
  test.pollAndExpectCalls({"scheduleRun(1ms)"})[0]->fulfill();
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({});
  KJ_ASSERT(expectSync(test.getAlarm()) == oneMs);

  // Request handler run at 2ms.  Expect cancellation with rescheduling.
  auto armResult = test.actor.armAlarmHandler(twoMs, nullptr, testCurrentTime);
  KJ_ASSERT(armResult.is<ActorSqlite::CancelAlarmHandler>());
  auto cancelResult = kj::mv(armResult.get<ActorSqlite::CancelAlarmHandler>());

  // Expect rescheduling was requested and that returned promise resolves after fulfillment.
  auto waitBeforeCancel = kj::mv(cancelResult.waitBeforeCancel);
  auto rescheduleFulfiller = kj::mv(test.pollAndExpectCalls({"scheduleRun(1ms)"})[0]);
  KJ_ASSERT(!waitBeforeCancel.poll(test.ws));
  rescheduleFulfiller->fulfill();
  KJ_ASSERT(waitBeforeCancel.poll(test.ws));
  waitBeforeCancel.wait(test.ws);
}

KJ_TEST("tells alarm handler to reschedule when handler alarm is earlier than committed alarm") {
  ActorSqliteTest test;

  // Initialize alarm state to 2ms.
  test.setAlarm(twoMs);
  test.pollAndExpectCalls({"scheduleRun(2ms)"})[0]->fulfill();
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({});
  KJ_ASSERT(expectSync(test.getAlarm()) == twoMs);

  // Expect that armAlarmHandler() tells caller to cancel after rescheduling completes.
  auto armResult = test.actor.armAlarmHandler(oneMs, nullptr, testCurrentTime);
  KJ_ASSERT(armResult.is<ActorSqlite::CancelAlarmHandler>());
  auto cancelResult = kj::mv(armResult.get<ActorSqlite::CancelAlarmHandler>());

  // Expect rescheduling was requested and that returned promise resolves after fulfillment.
  auto waitBeforeCancel = kj::mv(cancelResult.waitBeforeCancel);
  auto rescheduleFulfiller = kj::mv(test.pollAndExpectCalls({"scheduleRun(2ms)"})[0]);
  KJ_ASSERT(!waitBeforeCancel.poll(test.ws));
  rescheduleFulfiller->fulfill();
  KJ_ASSERT(waitBeforeCancel.poll(test.ws));
  waitBeforeCancel.wait(test.ws);
}

KJ_TEST("runs overdue alarm immediately when local alarm time is in the past") {
  ActorSqliteTest test;

  // Initialize alarm state to 2ms.
  test.setAlarm(twoMs);
  test.pollAndExpectCalls({"scheduleRun(2ms)"})[0]->fulfill();
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({});
  KJ_ASSERT(expectSync(test.getAlarm()) == twoMs);

  // The local state says the alarm is due to fire at 2ms, but we're saying the AlarmManager has 1ms,
  // usually this would result in a rescheduling of the alarm, but since our currentTime is 5ms, we
  // will just run the alarm now since it's already overdue.
  {
    auto overdueCurrentTime = fiveMs;
    auto armResult = test.actor.armAlarmHandler(oneMs, nullptr, overdueCurrentTime);

    // Should run the handler immediately instead of canceling/rescheduling, delivering SQLite's
    // authoritative scheduledTime rather than the mismatched scheduler timestamp.
    KJ_ASSERT(armResult.is<ActorSqlite::RunAlarmHandler>());
    KJ_ASSERT(armResult.get<ActorSqlite::RunAlarmHandler>().scheduledTime == twoMs);
  }

  // commit and delete the alarm after we drop the alarm handler (this is a deferred delete).
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({"scheduleRun(none)"})[0]->fulfill();
}

KJ_TEST("does not cancel handler when local db alarm state is later than scheduled alarm") {
  ActorSqliteTest test;

  // Initialize alarm state to 1ms.
  test.setAlarm(oneMs);
  test.pollAndExpectCalls({"scheduleRun(1ms)"})[0]->fulfill();
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({});
  KJ_ASSERT(expectSync(test.getAlarm()) == oneMs);

  test.setAlarm(twoMs);
  {
    auto armResult = test.actor.armAlarmHandler(oneMs, nullptr, testCurrentTime);
    KJ_ASSERT(armResult.is<ActorSqlite::RunAlarmHandler>());
    KJ_ASSERT(armResult.get<ActorSqlite::RunAlarmHandler>().scheduledTime == kj::none);
  }
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({"scheduleRun(2ms)"})[0]->fulfill();
}

KJ_TEST("does not cancel handler when local db alarm state is earlier than scheduled alarm") {
  ActorSqliteTest test;

  // Initialize alarm state to 2ms.
  test.setAlarm(twoMs);
  test.pollAndExpectCalls({"scheduleRun(2ms)"})[0]->fulfill();
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({});
  KJ_ASSERT(expectSync(test.getAlarm()) == twoMs);

  test.setAlarm(oneMs);
  {
    auto armResult = test.actor.armAlarmHandler(twoMs, nullptr, testCurrentTime);
    KJ_ASSERT(armResult.is<ActorSqlite::RunAlarmHandler>());
    KJ_ASSERT(armResult.get<ActorSqlite::RunAlarmHandler>().scheduledTime == kj::none);
  }
  test.pollAndExpectCalls({"scheduleRun(1ms)"})[0]->fulfill();
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
}

KJ_TEST("does not cancel handler when neither setting nor deleting its alarm is confirmed") {
  ActorSqliteTest test;

  // Set an alarm and delete it again, leaving both commits in flight.
  test.setAlarm(oneMs);
  test.pollAndExpectCalls({"scheduleRun(1ms)"})[0]->fulfill();
  auto setCommit = kj::mv(test.pollAndExpectCalls({"commit"})[0]);
  test.setAlarm(kj::none);
  auto deleteCommit = kj::mv(test.pollAndExpectCalls({"commit"})[0]);

  // The database has no alarm, as before the two commits. But if only the first of them becomes
  // durable, the actor comes back with the alarm, so the scheduler must keep it for now.
  {
    auto armResult = test.actor.armAlarmHandler(oneMs, nullptr, testCurrentTime);
    KJ_ASSERT(armResult.is<ActorSqlite::RunAlarmHandler>());
  }
  test.pollAndExpectCalls({});

  // The scheduler is told to delete the alarm once its deletion is confirmed.
  setCommit->fulfill();
  test.pollAndExpectCalls({});
  deleteCommit->fulfill();
  test.pollAndExpectCalls({"scheduleRun(none)"})[0]->fulfill();
  test.pollAndExpectCalls({});
}

KJ_TEST(
    "requests an alarm again that was deleted and set back while the scheduler ran an older one") {
  ActorSqliteTest test;

  // Move the alarm from 1ms to 5ms, but let the request for that fail, so the scheduler keeps 1ms.
  test.setAlarm(oneMs);
  test.pollAndExpectCalls({"scheduleRun(1ms)"})[0]->fulfill();
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.setAlarm(fiveMs);
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({"scheduleRun(5ms)"})[0]->reject(
      KJ_EXCEPTION(DISCONNECTED, "scheduler unreachable"));
  test.pollAndExpectCalls({});

  // Delete the alarm and set it back, leaving both commits in flight.
  test.setAlarm(kj::none);
  auto deleteCommit = kj::mv(test.pollAndExpectCalls({"commit"})[0]);
  test.setAlarm(fiveMs);
  auto setCommit = kj::mv(test.pollAndExpectCalls({"commit"})[0]);

  // The scheduler runs the alarm at 1ms, and drops it once the handler has succeeded.
  {
    auto armResult = test.actor.armAlarmHandler(oneMs, nullptr, testCurrentTime);
    KJ_ASSERT(armResult.is<ActorSqlite::RunAlarmHandler>());
  }
  test.pollAndExpectCalls({});

  // It has no alarm now, so it must be asked for 5ms again, although that was the last request.
  deleteCommit->fulfill();
  test.pollAndExpectCalls({});
  setCommit->fulfill();
  test.pollAndExpectCalls({"scheduleRun(5ms)"})[0]->fulfill();
  test.pollAndExpectCalls({});
}

KJ_TEST("requests an alarm again that its handler sets to the same time") {
  // Within one transaction, the handler may also set another time first.
  kj::Function<void(ActorSqliteTest&)> setAgain[] = {
    [](ActorSqliteTest& test) { test.setAlarm(oneMs); },
    [](ActorSqliteTest& test) {
    test.setAlarm(twoMs);
    test.setAlarm(oneMs);
  },
    [](ActorSqliteTest& test) {
    auto txn = test.startTransaction();
    txn->setAlarm(oneMs, {}, nullptr);
    txn->commit();
  },
  };
  for (auto& set: setAgain) {
    ActorSqliteTest test;

    // Initialize alarm state to 1ms.
    test.setAlarm(oneMs);
    test.pollAndExpectCalls({"scheduleRun(1ms)"})[0]->fulfill();
    test.pollAndExpectCalls({"commit"})[0]->fulfill();
    test.pollAndExpectCalls({});

    // The scheduler runs the alarm, and drops it once the handler has succeeded. To the actor, it
    // is gone already.
    {
      auto armResult = test.actor.armAlarmHandler(oneMs, nullptr, testCurrentTime);
      KJ_ASSERT(armResult.is<ActorSqlite::RunAlarmHandler>());
      KJ_ASSERT(expectSync(test.getAlarm()) == kj::none);
      set(test);
      KJ_ASSERT(expectSync(test.getAlarm()) == oneMs);
    }

    test.pollAndExpectCalls({"commit"})[0]->fulfill();
    test.pollAndExpectCalls({"scheduleRun(1ms)"})[0]->fulfill();
    test.pollAndExpectCalls({});
    KJ_ASSERT(expectSync(test.getAlarm()) == oneMs);
  }
}

KJ_TEST("requests an alarm again that its handler moves back to the same time") {
  ActorSqliteTest test;

  // Initialize alarm state to 1ms.
  test.setAlarm(oneMs);
  test.pollAndExpectCalls({"scheduleRun(1ms)"})[0]->fulfill();
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({});

  // The actor moves the alarm, but the scheduler runs it before that is committed.
  test.setAlarm(twoMs);
  {
    auto armResult = test.actor.armAlarmHandler(oneMs, nullptr, testCurrentTime);
    KJ_ASSERT(armResult.is<ActorSqlite::RunAlarmHandler>());
    test.setAlarm(oneMs);
  }

  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({"scheduleRun(1ms)"})[0]->fulfill();
  test.pollAndExpectCalls({});
  KJ_ASSERT(expectSync(test.getAlarm()) == oneMs);
}

KJ_TEST("requests an alarm again that its actor moves and sets back around an outdated run") {
  ActorSqliteTest test;

  // Move the alarm from 1ms to 5ms, but let the request for that fail, so the scheduler keeps 1ms.
  test.setAlarm(oneMs);
  test.pollAndExpectCalls({"scheduleRun(1ms)"})[0]->fulfill();
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.setAlarm(fiveMs);
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({"scheduleRun(5ms)"})[0]->reject(
      KJ_EXCEPTION(DISCONNECTED, "scheduler unreachable"));
  test.pollAndExpectCalls({});

  // The actor moves the alarm again. Before that is committed, the scheduler runs the alarm at 1ms,
  // and drops it once the handler has succeeded. The handler undoes the change.
  test.setAlarm(sixMs);
  {
    auto armResult = test.actor.armAlarmHandler(oneMs, nullptr, testCurrentTime);
    KJ_ASSERT(armResult.is<ActorSqlite::RunAlarmHandler>());
    test.setAlarm(fiveMs);
  }

  // The commit has the same alarm as the last one, but the scheduler has none any more.
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({"scheduleRun(5ms)"})[0]->fulfill();
  test.pollAndExpectCalls({});
  KJ_ASSERT(expectSync(test.getAlarm()) == fiveMs);
}

// Does what transactionSync() does for a callback that sets the alarm and then throws.
void setAlarmAndRollBack(ActorSqliteTest& test, kj::Date time) {
  test.db.notifyWrite();
  test.db.run("SAVEPOINT _cf_sync_savepoint");
  test.setAlarm(time);
  test.db.run("ROLLBACK TO _cf_sync_savepoint");
  test.db.run("RELEASE _cf_sync_savepoint");
}

KJ_TEST("an alarm that transactionSync() rolls back doesn't count as set by the handler") {
  for (bool handlerFails: {false, true}) {
    KJ_CONTEXT(handlerFails);
    ActorSqliteTest test;
    test.setAlarm(oneMs);
    test.pollAndExpectCalls({"scheduleRun(1ms)"})[0]->fulfill();
    test.pollAndExpectCalls({"commit"})[0]->fulfill();
    test.pollAndExpectCalls({});

    {
      auto armResult = test.actor.armAlarmHandler(oneMs, nullptr, testCurrentTime);
      KJ_ASSERT(armResult.is<ActorSqlite::RunAlarmHandler>());
      setAlarmAndRollBack(test, fiveMs);
      test.pollAndExpectCalls({"commit"})[0]->fulfill();
      if (handlerFails) test.actor.cancelDeferredAlarmDeletion();
    }

    if (handlerFails) {
      // The scheduler retries by itself.
      test.pollAndExpectCalls({});
      KJ_EXPECT(expectSync(test.getAlarm()) == oneMs);
    } else {
      // The alarm is done.
      test.pollAndExpectCalls({"commit"})[0]->fulfill();
      KJ_EXPECT(expectSync(test.getAlarm()) == kj::none);
      test.pollAndExpectCalls({"scheduleRun(none)"})[0]->fulfill();
    }
  }
}

KJ_TEST("an alarm that transactionSync() rolls back in a transaction doesn't count as set") {
  ActorSqliteTest test;
  test.setAlarm(oneMs);
  test.pollAndExpectCalls({"scheduleRun(1ms)"})[0]->fulfill();
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({});

  {
    auto armResult = test.actor.armAlarmHandler(oneMs, nullptr, testCurrentTime);
    KJ_ASSERT(armResult.is<ActorSqlite::RunAlarmHandler>());
    auto txn = test.startTransaction();
    setAlarmAndRollBack(test, fiveMs);
    txn->commit();
    test.pollAndExpectCalls({"commit"})[0]->fulfill();
  }

  // The alarm is done.
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  KJ_EXPECT(expectSync(test.getAlarm()) == kj::none);
  test.pollAndExpectCalls({"scheduleRun(none)"})[0]->fulfill();
}

KJ_TEST("a request for an earlier alarm waits for one in flight that deletes the alarm") {
  ActorSqliteTest test;
  test.sendRequestsAfterPriorTask();

  // The request to delete the alarm stays in flight.
  test.setAlarm(twoMs);
  test.pollAndExpectCalls({"scheduleRun(2ms)"})[0]->fulfill();
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.setAlarm(kj::none);
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  auto deleteRequest = kj::mv(test.pollAndExpectCalls({"scheduleRun(none)"})[0]);

  // In one turn, the actor sets an alarm, deletes everything, and deletes the alarm. Then it sets
  // one.
  test.setAlarm(fourMs);
  test.actor.deleteAll({}, nullptr);
  test.setAlarm(kj::none);
  test.ws.poll();
  test.setAlarm(fourMs);
  test.ws.poll();
  for (auto& call: test.calls) {
    KJ_EXPECT(call.desc != "scheduleRun(4ms)", "overtook the request in flight");
  }

  // Let everything finish. The scheduler hears of the alarm last.
  kj::String lastRequest;
  deleteRequest->fulfill();
  for (uint i KJ_UNUSED: kj::zeroTo(10u)) {
    test.ws.poll();
    auto calls = kj::mv(test.calls);
    test.calls.clear();
    for (auto& call: calls) {
      call.fulfiller->fulfill();
      if (call.desc != "commit") lastRequest = kj::mv(call.desc);
    }
  }
  KJ_EXPECT(lastRequest == "scheduleRun(4ms)");
  KJ_EXPECT(expectSync(test.getAlarm()) == fourMs);
}

KJ_TEST("doesn't request an alarm again whose handler has failed") {
  ActorSqliteTest test;

  // Initialize alarm state to 1ms.
  test.setAlarm(oneMs);
  test.pollAndExpectCalls({"scheduleRun(1ms)"})[0]->fulfill();
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({});

  {
    auto armResult = test.actor.armAlarmHandler(oneMs, nullptr, testCurrentTime);
    KJ_ASSERT(armResult.is<ActorSqlite::RunAlarmHandler>());
    test.actor.cancelDeferredAlarmDeletion();
  }

  // The scheduler retries the alarm by itself. A request would start its count of retries over.
  test.put("foo", "bar");
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({});
  KJ_ASSERT(expectSync(test.getAlarm()) == oneMs);
}

KJ_TEST("requests an alarm that its handler sets again and commits, even if it fails then") {
  // Like an alarm that the handler sets to another time.
  for (auto time: {oneMs, twoMs}) {
    KJ_CONTEXT(time);
    ActorSqliteTest test;

    // Initialize alarm state to 1ms.
    test.setAlarm(oneMs);
    test.pollAndExpectCalls({"scheduleRun(1ms)"})[0]->fulfill();
    test.pollAndExpectCalls({"commit"})[0]->fulfill();
    test.pollAndExpectCalls({});

    {
      auto armResult = test.actor.armAlarmHandler(oneMs, nullptr, testCurrentTime);
      KJ_ASSERT(armResult.is<ActorSqlite::RunAlarmHandler>());
      test.setAlarm(time);
      test.pollAndExpectCalls({"commit"})[0]->fulfill();
      test.pollAndExpectCalls({kj::str("scheduleRun(", time, ")")})[0]->fulfill();
      test.actor.cancelDeferredAlarmDeletion();
    }

    test.pollAndExpectCalls({});
    KJ_ASSERT(expectSync(test.getAlarm()) == time);
  }
}

KJ_TEST("a retried handler requests its alarm again after the first request failed") {
  ActorSqliteTest test;

  // Initialize alarm state to 1ms.
  test.setAlarm(oneMs);
  test.pollAndExpectCalls({"scheduleRun(1ms)"})[0]->fulfill();
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({});

  // The handler sets the same time again and commits that, but the request for it fails. Then the
  // handler fails, too, so the scheduler runs it again.
  {
    auto armResult = test.actor.armAlarmHandler(oneMs, nullptr, testCurrentTime);
    KJ_ASSERT(armResult.is<ActorSqlite::RunAlarmHandler>());
    test.setAlarm(oneMs);
    test.pollAndExpectCalls({"commit"})[0]->fulfill();
    test.pollAndExpectCalls({"scheduleRun(1ms)"})[0]->reject(
        KJ_EXCEPTION(DISCONNECTED, "scheduler unreachable"));
    test.actor.cancelDeferredAlarmDeletion();
  }
  test.pollAndExpectCalls({});

  // This time, the handler succeeds, so the scheduler drops the alarm that it has run.
  {
    auto armResult = test.actor.armAlarmHandler(oneMs, nullptr, testCurrentTime);
    KJ_ASSERT(armResult.is<ActorSqlite::RunAlarmHandler>());
    test.setAlarm(oneMs);
  }
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({"scheduleRun(1ms)"})[0]->fulfill();
  test.pollAndExpectCalls({});
  KJ_EXPECT(expectSync(test.getAlarm()) == oneMs);
}

KJ_TEST("getAlarm() returns null during handler") {
  ActorSqliteTest test;

  // Initialize alarm state to 1ms.
  test.setAlarm(oneMs);
  test.pollAndExpectCalls({"scheduleRun(1ms)"})[0]->fulfill();
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({});
  KJ_ASSERT(expectSync(test.getAlarm()) == oneMs);

  {
    auto armResult = test.actor.armAlarmHandler(oneMs, nullptr, testCurrentTime);
    KJ_ASSERT(armResult.is<ActorSqlite::RunAlarmHandler>());
    KJ_ASSERT(armResult.get<ActorSqlite::RunAlarmHandler>().scheduledTime == kj::none);
    test.pollAndExpectCalls({});

    KJ_ASSERT(expectSync(test.getAlarm()) == kj::none);
  }
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({"scheduleRun(none)"})[0]->fulfill();
}

KJ_TEST("alarm handler handle clears alarm when dropped with no writes") {
  ActorSqliteTest test;

  // Initialize alarm state to 1ms.
  test.setAlarm(oneMs);
  test.pollAndExpectCalls({"scheduleRun(1ms)"})[0]->fulfill();
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({});
  KJ_ASSERT(expectSync(test.getAlarm()) == oneMs);

  {
    auto armResult = test.actor.armAlarmHandler(oneMs, nullptr, testCurrentTime);
    KJ_ASSERT(armResult.is<ActorSqlite::RunAlarmHandler>());
  }
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({"scheduleRun(none)"})[0]->fulfill();
  KJ_ASSERT(expectSync(test.getAlarm()) == kj::none);
}

KJ_TEST("alarm deleter does not clear alarm when dropped with writes") {
  ActorSqliteTest test;

  // Initialize alarm state to 1ms.
  test.setAlarm(oneMs);
  test.pollAndExpectCalls({"scheduleRun(1ms)"})[0]->fulfill();
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({});
  KJ_ASSERT(expectSync(test.getAlarm()) == oneMs);

  {
    auto armResult = test.actor.armAlarmHandler(oneMs, nullptr, testCurrentTime);
    KJ_ASSERT(armResult.is<ActorSqlite::RunAlarmHandler>());
    test.setAlarm(twoMs);
  }
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({"scheduleRun(2ms)"})[0]->fulfill();

  KJ_ASSERT(expectSync(test.getAlarm()) == twoMs);
}

KJ_TEST("can cancel deferred alarm deletion during handler") {
  ActorSqliteTest test;

  // Initialize alarm state to 1ms.
  test.setAlarm(oneMs);
  test.pollAndExpectCalls({"scheduleRun(1ms)"})[0]->fulfill();
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({});
  KJ_ASSERT(expectSync(test.getAlarm()) == oneMs);

  {
    auto armResult = test.actor.armAlarmHandler(oneMs, nullptr, testCurrentTime);
    KJ_ASSERT(armResult.is<ActorSqlite::RunAlarmHandler>());
    test.actor.cancelDeferredAlarmDeletion();
  }

  KJ_ASSERT(expectSync(test.getAlarm()) == oneMs);
}

KJ_TEST("canceling deferred alarm deletion outside handler has no effect") {
  ActorSqliteTest test;

  // Initialize alarm state to 1ms.
  test.setAlarm(oneMs);
  test.pollAndExpectCalls({"scheduleRun(1ms)"})[0]->fulfill();
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({});
  KJ_ASSERT(expectSync(test.getAlarm()) == oneMs);

  {
    auto armResult = test.actor.armAlarmHandler(oneMs, nullptr, testCurrentTime);
    KJ_ASSERT(armResult.is<ActorSqlite::RunAlarmHandler>());
  }
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({"scheduleRun(none)"})[0]->fulfill();

  test.actor.cancelDeferredAlarmDeletion();

  KJ_ASSERT(expectSync(test.getAlarm()) == kj::none);
}

KJ_TEST("canceling deferred alarm deletion outside handler edge case") {
  // Presumably harmless to cancel deletion if the client requests it after the handler ends but
  // before the event loop runs the commit code?  Trying to cancel deletion outside the handler is
  // a bit of a contract violation anyway -- maybe we should just assert against it?
  ActorSqliteTest test;

  // Initialize alarm state to 1ms.
  test.setAlarm(oneMs);
  test.pollAndExpectCalls({"scheduleRun(1ms)"})[0]->fulfill();
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({});
  KJ_ASSERT(expectSync(test.getAlarm()) == oneMs);

  {
    auto armResult = test.actor.armAlarmHandler(oneMs, nullptr, testCurrentTime);
    KJ_ASSERT(armResult.is<ActorSqlite::RunAlarmHandler>());
  }
  test.actor.cancelDeferredAlarmDeletion();
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({"scheduleRun(none)"})[0]->fulfill();

  KJ_ASSERT(expectSync(test.getAlarm()) == kj::none);
}

KJ_TEST("canceling deferred alarm deletion is idempotent") {
  // Not sure if important, but matches ActorCache behavior.
  ActorSqliteTest test;

  // Initialize alarm state to 1ms.
  test.setAlarm(oneMs);
  test.pollAndExpectCalls({"scheduleRun(1ms)"})[0]->fulfill();
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({});
  KJ_ASSERT(expectSync(test.getAlarm()) == oneMs);

  {
    auto armResult = test.actor.armAlarmHandler(oneMs, nullptr, testCurrentTime);
    KJ_ASSERT(armResult.is<ActorSqlite::RunAlarmHandler>());
    test.actor.cancelDeferredAlarmDeletion();
    test.actor.cancelDeferredAlarmDeletion();
  }

  KJ_ASSERT(expectSync(test.getAlarm()) == oneMs);
}

KJ_TEST("alarm handler cleanup succeeds when output gate is broken") {
  auto runWithSetup = [](auto testFunc) {
    ActorSqliteTest test({.monitorOutputGate = false});
    auto promise = test.gate.onBroken();

    // Initialize alarm state to 1ms.
    test.setAlarm(oneMs);
    test.pollAndExpectCalls({"scheduleRun(1ms)"})[0]->fulfill();
    test.pollAndExpectCalls({"commit"})[0]->fulfill();
    test.pollAndExpectCalls({});
    KJ_ASSERT(expectSync(test.getAlarm()) == oneMs);

    auto armResult = test.actor.armAlarmHandler(oneMs, nullptr, testCurrentTime);
    KJ_ASSERT(armResult.is<ActorSqlite::RunAlarmHandler>());
    auto deferredDelete = kj::mv(armResult.get<ActorSqlite::RunAlarmHandler>().deferredDelete);

    // Break gate
    test.put("foo", "bar");
    test.pollAndExpectCalls({"commit"})[0]->reject(KJ_EXCEPTION(FAILED, "a_rejected_commit"));
    KJ_EXPECT_THROW_MESSAGE("a_rejected_commit", promise.wait(test.ws));
    // Ensure taskFailed handler runs and notices brokenness:
    test.ws.poll();

    testFunc(test, kj::mv(deferredDelete));
  };

  // Here, we test that the deferred deleter destructor doesn't throw, both in the case when the
  // caller cancels deletion and when it does not cancel it:

  runWithSetup([](ActorSqliteTest& test, kj::Own<void> deferredDelete) {
    // In the case where the handler fails, we assume the caller will explicitly cancel deferred
    // alarm deletion:
    test.actor.cancelDeferredAlarmDeletion();

    // Dropping the DeferredAlarmDeleter should succeed -- that is, it should not throw here:
    { auto drop = kj::mv(deferredDelete); }
  });

  runWithSetup([](ActorSqliteTest& test, kj::Own<void> deferredDelete) {
    // In the case where the handler succeeds, the caller will not cancel deferred deletion before
    // dropping the DeferredAlarmDeleter.  Dropping the DeferredAlarmDeleter should still succeed,
    // even if the output gate happens to already be broken:
    { auto drop = kj::mv(deferredDelete); }
  });
}

KJ_TEST("handler alarm is not deleted when commit fails") {
  ActorSqliteTest test({.monitorOutputGate = false});

  auto promise = test.gate.onBroken();

  // Initialize alarm state to 1ms.
  test.setAlarm(oneMs);
  test.pollAndExpectCalls({"scheduleRun(1ms)"})[0]->fulfill();
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({});
  KJ_ASSERT(expectSync(test.getAlarm()) == oneMs);

  {
    auto armResult = test.actor.armAlarmHandler(oneMs, nullptr, testCurrentTime);
    KJ_ASSERT(armResult.is<ActorSqlite::RunAlarmHandler>());

    KJ_ASSERT(expectSync(test.getAlarm()) == kj::none);
  }
  test.pollAndExpectCalls({"commit"})[0]->reject(KJ_EXCEPTION(FAILED, "a_rejected_commit"));

  KJ_EXPECT_THROW_MESSAGE("a_rejected_commit", promise.wait(test.ws));
}

KJ_TEST("setting earlier alarm persists alarm scheduling before db") {
  ActorSqliteTest test;

  // Initialize alarm state to 2ms.
  test.setAlarm(twoMs);
  test.pollAndExpectCalls({"scheduleRun(2ms)"})[0]->fulfill();
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({});
  KJ_ASSERT(expectSync(test.getAlarm()) == twoMs);

  // Update alarm to be earlier.  We expect the alarm scheduling to be persisted before the db.
  test.setAlarm(oneMs);
  test.pollAndExpectCalls({"scheduleRun(1ms)"})[0]->fulfill();
  test.pollAndExpectCalls({"commit"})[0]->fulfill();

  KJ_ASSERT(expectSync(test.getAlarm()) == oneMs);
}

KJ_TEST("setting later alarm persists db before alarm scheduling") {
  ActorSqliteTest test;

  // Initialize alarm state to 1ms.
  test.setAlarm(oneMs);
  test.pollAndExpectCalls({"scheduleRun(1ms)"})[0]->fulfill();
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({});
  KJ_ASSERT(expectSync(test.getAlarm()) == oneMs);

  // Update alarm to be later.  We expect the db to be persisted before the alarm scheduling.
  test.setAlarm(twoMs);
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({"scheduleRun(2ms)"})[0]->fulfill();

  KJ_ASSERT(expectSync(test.getAlarm()) == twoMs);
}

KJ_TEST("multiple set-earlier in-flight alarms wait for earliest before committing db") {
  ActorSqliteTest test;

  // Initialize alarm state to 5ms.
  test.setAlarm(fiveMs);
  test.pollAndExpectCalls({"scheduleRun(5ms)"})[0]->fulfill();
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({});
  KJ_ASSERT(expectSync(test.getAlarm()) == fiveMs);

  // Gate is not blocked.
  auto gateWaitBefore = test.gate.wait(nullptr);
  KJ_ASSERT(gateWaitBefore.poll(test.ws));

  // Update alarm to be earlier (4ms).  We expect the alarm scheduling to start.
  test.setAlarm(fourMs);
  auto fulfiller4Ms = kj::mv(test.pollAndExpectCalls({"scheduleRun(4ms)"})[0]);
  test.pollAndExpectCalls({});
  KJ_ASSERT(expectSync(test.getAlarm()) == fourMs);

  // Gate as-of 4ms update is blocked.
  auto gateWait4ms = test.gate.wait(nullptr);
  KJ_ASSERT(!gateWait4ms.poll(test.ws));

  // While 4ms scheduling request is in-flight, update alarm to be even earlier (3ms).  We expect
  // the 4ms request to block the 3ms scheduling request.
  test.setAlarm(threeMs);
  test.pollAndExpectCalls({});
  KJ_ASSERT(expectSync(test.getAlarm()) == threeMs);

  // Gate as-of 3ms update is blocked.
  auto gateWait3ms = test.gate.wait(nullptr);
  KJ_ASSERT(!gateWait3ms.poll(test.ws));

  // Update alarm to be even earlier (2ms).  We expect scheduling requests to still be blocked.
  test.setAlarm(twoMs);
  test.pollAndExpectCalls({});
  KJ_ASSERT(expectSync(test.getAlarm()) == twoMs);

  // Gate as-of 2ms update is blocked.
  auto gateWait2ms = test.gate.wait(nullptr);
  KJ_ASSERT(!gateWait2ms.poll(test.ws));

  // Fulfill the 4ms request.  We expect the 2ms scheduling to start, because that is the current
  // alarm value.
  fulfiller4Ms->fulfill();
  auto fulfiller2Ms = kj::mv(test.pollAndExpectCalls({"scheduleRun(2ms)"})[0]);
  test.pollAndExpectCalls({});

  // While waiting for 2ms request, update alarm time to be 1ms.  Expect scheduling to be blocked.
  test.setAlarm(oneMs);
  test.pollAndExpectCalls({});
  KJ_ASSERT(expectSync(test.getAlarm()) == oneMs);

  // Gate as-of 1ms update is blocked.
  auto gateWait1ms = test.gate.wait(nullptr);
  KJ_ASSERT(!gateWait1ms.poll(test.ws));

  // Fulfill the 2ms request.  We expect the 1ms scheduling to start.
  fulfiller2Ms->fulfill();
  auto fulfiller1Ms = kj::mv(test.pollAndExpectCalls({"scheduleRun(1ms)"})[0]);
  test.pollAndExpectCalls({});

  // Fulfill the 1ms request.  We expect a single db commit to start (coalescing all previous db
  // commits together).
  fulfiller1Ms->fulfill();
  auto commitFulfiller = kj::mv(test.pollAndExpectCalls({"commit"})[0]);
  test.pollAndExpectCalls({});

  // We expect all earlier gates to be blocked until commit completes.
  KJ_ASSERT(!gateWait4ms.poll(test.ws));
  KJ_ASSERT(!gateWait3ms.poll(test.ws));
  KJ_ASSERT(!gateWait2ms.poll(test.ws));
  KJ_ASSERT(!gateWait1ms.poll(test.ws));
  commitFulfiller->fulfill();
  KJ_ASSERT(gateWait4ms.poll(test.ws));
  KJ_ASSERT(gateWait3ms.poll(test.ws));
  KJ_ASSERT(gateWait2ms.poll(test.ws));
  KJ_ASSERT(gateWait1ms.poll(test.ws));

  KJ_ASSERT(expectSync(test.getAlarm()) == oneMs);
}

KJ_TEST("setting later alarm times does scheduling after db commit") {
  ActorSqliteTest test;

  // Initialize alarm state to 1ms.
  test.setAlarm(oneMs);
  test.pollAndExpectCalls({"scheduleRun(1ms)"})[0]->fulfill();
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({});
  KJ_ASSERT(expectSync(test.getAlarm()) == oneMs);

  // Gate is not blocked.
  auto gateWaitBefore = test.gate.wait(nullptr);
  KJ_ASSERT(gateWaitBefore.poll(test.ws));

  // Set alarm to 2ms.  Expect 2ms db commit to start.
  test.setAlarm(twoMs);
  auto commit2MsFulfiller = kj::mv(test.pollAndExpectCalls({"commit"})[0]);
  test.pollAndExpectCalls({});

  // Gate as-of 2ms update is blocked.
  auto gateWait2Ms = test.gate.wait(nullptr);
  KJ_ASSERT(!gateWait2Ms.poll(test.ws));

  // Set alarm to 3ms.  Expect 3ms db commit to start. The 2ms scheduleRun will never happen now
  // that we've overwritten it while it was persisting to SQLite (before we send an update to the
  // alarm manager).
  test.setAlarm(threeMs);
  auto commit3MsFulfiller = kj::mv(test.pollAndExpectCalls({"commit"})[0]);
  test.pollAndExpectCalls({});

  // Gate as-of 3ms update is blocked.
  auto gateWait3Ms = test.gate.wait(nullptr);
  KJ_ASSERT(!gateWait3Ms.poll(test.ws));

  // Expect 2ms gate to be unblocked once the commit finishes, but don't expect a scheduleRun(2ms).
  KJ_ASSERT(!gateWait2Ms.poll(test.ws));
  commit2MsFulfiller->fulfill();
  KJ_ASSERT(gateWait2Ms.poll(test.ws));
  test.pollAndExpectCalls({});

  // Fulfill 3ms db commit.  Expect 3ms alarm to be scheduled and 3ms gate to be unblocked.
  KJ_ASSERT(!gateWait3Ms.poll(test.ws));

  commit3MsFulfiller->fulfill();
  KJ_ASSERT(gateWait3Ms.poll(test.ws));

  auto fulfiller3Ms = kj::mv(test.pollAndExpectCalls({"scheduleRun(3ms)"})[0]);
  test.pollAndExpectCalls({});

  fulfiller3Ms->fulfill();
}

KJ_TEST("rejected move-earlier alarm scheduling request breaks gate") {
  ActorSqliteTest test({.monitorOutputGate = false});

  auto promise = test.gate.onBroken();

  test.setAlarm(oneMs);
  test.pollAndExpectCalls({"scheduleRun(1ms)"})[0]->reject(
      KJ_EXCEPTION(FAILED, "a_rejected_scheduleRun"));

  KJ_EXPECT_THROW_MESSAGE("a_rejected_scheduleRun", promise.wait(test.ws));
}

KJ_TEST("rejected move-later alarm scheduling request does not break gate") {
  ActorSqliteTest test;

  // Initialize alarm state to 1ms.
  test.setAlarm(oneMs);
  test.pollAndExpectCalls({"scheduleRun(1ms)"})[0]->fulfill();
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({});
  KJ_ASSERT(expectSync(test.getAlarm()) == oneMs);

  // Update alarm to be later.  We expect the db to be persisted before the alarm scheduling.
  // We simulate a failure during the alarm rescheduling, but expect it to not break the output
  // gate.
  test.setAlarm(twoMs);
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({"scheduleRun(2ms)"})[0]->reject(
      KJ_EXCEPTION(FAILED, "a_rejected_scheduleRun"));

  // Subsequent kv put succeeds.  In an earlier version of the code, this failed, due to capturing
  // the scheduling failure as if it had broke the output gate, without actually breaking the
  // output gate.
  test.put("foo", "bar");
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
}

KJ_TEST("rapid move-later alarm changes coalesce into bounded scheduleRun calls") {
  // When many commits each move the alarm time later while a scheduleRun is already in-flight,
  // they should coalesce into at most one pending request, rather than chaining N promises (one per
  // commit).
  ActorSqliteTest test;

  // Initialize alarm state to 1ms.
  test.setAlarm(oneMs);
  test.pollAndExpectCalls({"scheduleRun(1ms)"})[0]->fulfill();
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({});
  KJ_ASSERT(expectSync(test.getAlarm()) == oneMs);

  // Move alarm to 2ms.  The db commit completes, triggering a post-commit scheduleRun(2ms)
  // since the alarm moved later.
  test.setAlarm(twoMs);
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  KJ_ASSERT(expectSync(test.getAlarm()) == twoMs);
  // The first move-later scheduleRun starts.
  auto fulfiller2Ms = kj::mv(test.pollAndExpectCalls({"scheduleRun(2ms)"})[0]);

  // While 2ms scheduleRun is in-flight, move alarm to 3ms, 4ms, 5ms in rapid succession.
  // Each commit completes immediately but the scheduleRun for 2ms is still pending.
  // Only the final value (5ms) should be scheduled after the 2ms scheduleRun completes.
  test.setAlarm(threeMs);
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({});  // No new scheduleRun -- coalesced into pending.
  KJ_ASSERT(expectSync(test.getAlarm()) == threeMs);

  test.setAlarm(fourMs);
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({});  // No new scheduleRun -- coalesced into pending.
  KJ_ASSERT(expectSync(test.getAlarm()) == fourMs);

  test.setAlarm(fiveMs);
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({});  // No new scheduleRun -- coalesced into pending.
  KJ_ASSERT(expectSync(test.getAlarm()) == fiveMs);

  // Now fulfill the 2ms scheduleRun.  The coalesced pending time (5ms) should be scheduled next.
  fulfiller2Ms->fulfill();
  auto fulfiller5Ms = kj::mv(test.pollAndExpectCalls({"scheduleRun(5ms)"})[0]);
  // Importantly, there is exactly one scheduleRun(5ms), not three separate calls for 3ms, 4ms, 5ms.

  fulfiller5Ms->fulfill();
  test.pollAndExpectCalls({});

  KJ_ASSERT(expectSync(test.getAlarm()) == fiveMs);
}

KJ_TEST("armAlarmHandler with coalesced pending alarms schedules reschedule exactly once") {
  // Verifies two properties:
  // 1. No duplicate scheduleRun(6ms): armAlarmHandler has requested it, so the FORK_A completion
  //    handler does not re-issue it.
  // 2. Future commits (10ms) that arrive after armAlarmHandler fires are correctly handled:
  //    they get picked up by FORK_A's completion handler, and chain off FORK_B (armAlarmHandler's
  //    fork) so the order is 3ms -> 6ms -> 10ms.
  ActorSqliteTest test;

  // Initialize alarm to 1ms and fully commit it.
  test.setAlarm(oneMs);
  test.pollAndExpectCalls({"scheduleRun(1ms)"})[0]->fulfill();
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({});
  KJ_ASSERT(expectSync(test.getAlarm()) == oneMs);

  // Move alarm to 3ms -- scheduleRun(3ms) goes in-flight via requestConfirmedAlarm.
  // alarmLaterIsInFlight=true, alarmLaterInFlight=FORK_A.
  test.setAlarm(threeMs);
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  auto fulfiller3Ms = kj::mv(test.pollAndExpectCalls({"scheduleRun(3ms)"})[0]);

  // While 3ms scheduleRun is in-flight, rapidly move to 4ms then 6ms.
  // Both coalesce into one pending request for 6ms; no new scheduleRun issued.
  test.setAlarm(fourMs);
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({});

  test.setAlarm(sixMs);
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({});
  KJ_ASSERT(expectSync(test.getAlarm()) == sixMs);

  // The 1ms alarm fires. armAlarmHandler sees scheduledTime=1ms, localAlarmState=6ms.
  // willFireEarlier(1ms, 6ms) => reschedule-later path:
  //   requestCommittedAlarm(FORK_A.addBranch()) called synchronously for 6ms -> FORK_B
  //   requestedAlarmVersion = alarmVersion, so nothing is pending any more
  //   alarmLaterInFlight = FORK_B
  //   alarmLaterIsInFlight unchanged (still true, owned by FORK_A lifecycle)
  auto armResult = test.actor.armAlarmHandler(oneMs, nullptr, testCurrentTime);
  KJ_ASSERT(armResult.is<ActorSqlite::CancelAlarmHandler>());
  auto& cancelResult = armResult.get<ActorSqlite::CancelAlarmHandler>();

  // scheduleRun(6ms) issued exactly once -- synchronously inside armAlarmHandler.
  auto fulfiller6Ms = kj::mv(test.pollAndExpectCalls({"scheduleRun(6ms)"})[0]);

  // Commit for 10ms arrives while scheduleRun(3ms) is still in-flight.
  // alarmLaterIsInFlight=true (FORK_A lifecycle still active) so 10ms is correctly
  // left for later. FORK_B is referenced by alarmLaterInFlight.
  test.setAlarm(tenMs);
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({});  // No scheduleRun yet -- coalesced into pending.

  // Fulfill scheduleRun(3ms). FORK_A resolves. FORK_A completion handler fires:
  //   alarmLaterIsInFlight=false
  //   parkedAlarm's version > requestedAlarmVersion -> requestInBackground()
  //     requestScheduledAlarm(10ms, FORK_B.addBranch()) -> FORK_C chains off FORK_B
  //     scheduleRun(10ms) issued synchronously
  // Importantly: scheduleRun(6ms) is NOT issued again here -- armAlarmHandler has requested it.
  fulfiller3Ms->fulfill();
  auto fulfiller10Ms = kj::mv(test.pollAndExpectCalls({"scheduleRun(10ms)"})[0]);

  // Fulfill scheduleRun(6ms). FORK_B resolves cleanly -- it has no completion handler,
  // so overwriting alarmLaterInFlight with FORK_C is safe: FORK_C captured a branch of
  // FORK_B as priorTask before the field was overwritten, keeping FORK_B alive. FORK_B
  // resolving propagates into FORK_C's priorTask silently. No new scheduleRun here.
  fulfiller6Ms->fulfill();
  KJ_ASSERT(cancelResult.waitBeforeCancel.poll(test.ws));
  test.pollAndExpectCalls({});

  // Fulfill scheduleRun(10ms). FORK_C resolves, its completion handler fires with no
  // pending times. Done.
  fulfiller10Ms->fulfill();
  test.pollAndExpectCalls({});
  KJ_ASSERT(expectSync(test.getAlarm()) == tenMs);
}

KJ_TEST("coalesced move-later followed by move-earlier does not race") {
  // Regression test for a race condition where a coalesced move-later could be requested
  // concurrently with a move-earlier scheduleRun. The fix is that the completion handler only
  // requests an alarm that hasn't been requested yet, and a commit that moves the alarm earlier
  // requests its own.
  //
  // Scenario: alarm at 1ms -> move to 5ms (later, in-flight) -> move to 10ms (coalesced)
  // -> move to 2ms (earlier). Without the fix, after the 5ms RPC completes, both
  // scheduleRun(10ms) and scheduleRun(2ms) would fire concurrently. With the fix,
  // only scheduleRun(2ms) fires because the coalesced 10ms is obsolete.
  ActorSqliteTest test;

  // Both counters are value-initialized to 0.
  kj::Pin<uint> activeRpcs;
  kj::Pin<uint> maxConcurrentRpcs;

  // Custom handler that respects priorTask ordering like the real alarm manager.
  // The real alarm manager awaits priorTask before sending its RPC; we replicate
  // that here and track concurrent calls.
  test.scheduleRunWithPriorHandler = [&](kj::Maybe<kj::Date> newAlarmTime,
                                         kj::Promise<void> priorTask) -> kj::Promise<void> {
    return priorTask.then(
        [weakTest = test.addWeak(), weakActive = activeRpcs.addWeak(),
            weakMax = maxConcurrentRpcs.addWeak(), newAlarmTime]() mutable -> kj::Promise<void> {
      auto& active = KJ_REQUIRE_NONNULL(weakActive.tryGet(), "test ended before scheduleRun");
      auto& maxConcurrent = KJ_REQUIRE_NONNULL(weakMax.tryGet(), "test ended before scheduleRun");
      active++;
      maxConcurrent = kj::max(maxConcurrent, active);
      auto desc = newAlarmTime.map([](auto& t) {
        return kj::str("scheduleRun(", t, ")");
      }).orDefault(kj::str("scheduleRun(none)"));
      auto [promise, fulfiller] = kj::newPromiseAndFulfiller<void>();
      KJ_REQUIRE_NONNULL(weakTest.tryGet(), "test ended before scheduleRun")
          .calls.add(ActorSqliteTest::Call{kj::mv(desc), kj::mv(fulfiller)});
      return promise.then([weakActive = kj::mv(weakActive)]() {
        KJ_REQUIRE_NONNULL(weakActive.tryGet(), "test ended before scheduleRun completed")--;
      });
    });
  };

  // Poll event loop until at least `count` calls accumulate. With the
  // priorTask-respecting handler, calls take extra event loop turns to appear.
  auto drainCalls = [&](std::initializer_list<kj::StringPtr> expected, kj::StringPtr msg = ""_kj) {
    size_t need = expected.size();
    for (int i = 0; i < 100; i++) {
      test.ws.poll();
      if (need == 0 && i >= 10) break;
      if (need > 0 && test.calls.size() >= need) break;
    }
    auto callDescs = KJ_MAP(c, test.calls) { return kj::str(c.desc); };
    KJ_ASSERT(callDescs == kj::heapArray(expected), msg);
    auto fulfillers = KJ_MAP(c, test.calls) { return kj::mv(c.fulfiller); };
    test.calls.clear();
    return kj::mv(fulfillers);
  };

  // 1. Initialize alarm state to 1ms.
  test.setAlarm(oneMs);
  drainCalls({"scheduleRun(1ms)"})[0]->fulfill();
  drainCalls({"commit"})[0]->fulfill();
  drainCalls({});
  KJ_ASSERT(expectSync(test.getAlarm()) == oneMs);

  // 2. Move alarm to 5ms (later). The db commit completes, then scheduleRun(5ms)
  //    fires post-commit via requestConfirmedAlarm. Hold the fulfiller to keep it in-flight.
  test.setAlarm(fiveMs);
  drainCalls({"commit"})[0]->fulfill();
  auto fulfiller5Ms = kj::mv(drainCalls({"scheduleRun(5ms)"})[0]);

  // 3. While scheduleRun(5ms) is in-flight, move alarm to 10ms (later).
  //    Since alarmLaterIsInFlight is true, 10ms is left for later.
  test.setAlarm(tenMs);
  drainCalls({"commit"})[0]->fulfill();
  drainCalls({});  // No scheduleRun -- coalesced into pending.

  // 4. Move alarm earlier to 2ms. ActorCommitter::startPrecommit() calls
  //    requestScheduledAlarm(2ms, FORK_5.addBranch()).
  //    The priorTask-respecting handler blocks until FORK_5 resolves.
  test.setAlarm(twoMs);
  drainCalls({});  // scheduleRun(2ms) blocked on priorTask.

  // 5. Fulfill scheduleRun(5ms). FORK_5 resolves:
  //    - Completion handler: 2ms has been requested -> no-op.
  //    - Move-earlier priorTask resolves -> scheduleRun(2ms) fires.
  fulfiller5Ms->fulfill();
  auto fulfiller2Ms = kj::mv(drainCalls(
      {"scheduleRun(2ms)"}, "expected only scheduleRun(2ms), no concurrent scheduleRun(10ms)")[0]);

  // Verify no concurrent RPCs occurred.
  KJ_ASSERT(*maxConcurrentRpcs <= 1,
      "scheduleRun RPCs were sent concurrently -- "
      "the coalesced move-later raced with the move-earlier");

  // 6. Complete the move-earlier and its commit.
  fulfiller2Ms->fulfill();
  drainCalls({"commit"})[0]->fulfill();

  // Let any remaining completion handlers settle.
  for (int i = 0; i < 20; i++) test.ws.poll();

  KJ_ASSERT(expectSync(test.getAlarm()) == twoMs);
}

KJ_TEST("armAlarmHandler's request for an earlier alarm doesn't overlap with other requests") {
  ActorSqliteTest test;
  test.sendRequestsAfterPriorTask();

  // Initialize alarm state to 1ms.
  test.setAlarm(oneMs);
  test.pollAndExpectCalls({"scheduleRun(1ms)"})[0]->fulfill();
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({});

  // Move the alarm to 3ms, and leave the request for that in flight.
  test.setAlarm(threeMs);
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  auto fulfiller3Ms = kj::mv(test.pollAndExpectCalls({"scheduleRun(3ms)"})[0]);

  // The scheduler has a later alarm than the database, so it is asked for 3ms again, but only once
  // the request in flight has finished.
  auto armResult = test.actor.armAlarmHandler(tenMs, nullptr, testCurrentTime);
  KJ_ASSERT(armResult.is<ActorSqlite::CancelAlarmHandler>());
  auto& cancelResult = armResult.get<ActorSqlite::CancelAlarmHandler>();
  auto sync = KJ_ASSERT_NONNULL(test.sync());
  test.pollAndExpectCalls({});

  // The request for an alarm at 2ms waits for both. If one of them could still arrive after it, the
  // scheduler would end up with 3ms, and the alarm would fire late.
  test.setAlarm(twoMs);
  test.pollAndExpectCalls({});

  fulfiller3Ms->fulfill();
  auto fulfillerRepeated3Ms = kj::mv(test.pollAndExpectCalls({"scheduleRun(3ms)"})[0]);
  KJ_ASSERT(!cancelResult.waitBeforeCancel.poll(test.ws));
  KJ_ASSERT(!sync.poll(test.ws));
  fulfillerRepeated3Ms->fulfill();
  KJ_ASSERT(cancelResult.waitBeforeCancel.poll(test.ws));
  KJ_ASSERT(sync.poll(test.ws));

  test.pollAndExpectCalls({"scheduleRun(2ms)"})[0]->fulfill();
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({});
}

KJ_TEST("a finished alarm request doesn't hide that a newer one deleted the alarm") {
  ActorSqliteTest test;
  test.sendRequestsAfterPriorTask();

  // Initialize alarm state to 5ms.
  test.setAlarm(fiveMs);
  test.pollAndExpectCalls({"scheduleRun(5ms)"})[0]->fulfill();
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({});

  // The scheduler still has an older time, so it is asked for 5ms again. That stays in flight.
  auto armResult = test.actor.armAlarmHandler(oneMs, nullptr, testCurrentTime);
  KJ_ASSERT(armResult.is<ActorSqlite::CancelAlarmHandler>());
  auto fulfiller5Ms = kj::mv(test.pollAndExpectCalls({"scheduleRun(5ms)"})[0]);

  // Delete the alarm. The scheduler is asked to do the same once the request in flight finishes.
  test.setAlarm(kj::none);
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({});
  fulfiller5Ms->fulfill();
  test.pollAndExpectCalls({"scheduleRun(none)"})[0]->fulfill();
  test.pollAndExpectCalls({});

  // The scheduler has no alarm now, so an alarm at 5ms must be scheduled before it is committed.
  test.setAlarm(fiveMs);
  test.pollAndExpectCalls({"scheduleRun(5ms)"})[0]->fulfill();
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({});
}

KJ_TEST("parked move-later alarm is not applied when subsequent commit moved alarm earlier") {
  // Regression test for issue #7330:
  // When an in-flight move-later request is resolving while a subsequent commit is persisting
  // an alarm that moved earlier than a parked move-later time, the parked later time must not
  // be applied to overwrite alarmScheduledNoLaterThan with a time later than the committed alarm.
  ActorSqliteTest test;

  // 1. Initialize alarm state to 1ms.
  test.setAlarm(oneMs);
  test.pollAndExpectCalls({"scheduleRun(1ms)"})[0]->fulfill();
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({});
  KJ_ASSERT(expectSync(test.getAlarm()) == oneMs);

  // 2. Move alarm to 3ms (later). Commit finishes, scheduleRun(3ms) goes in-flight.
  test.setAlarm(threeMs);
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  auto fulfiller3Ms = kj::mv(test.pollAndExpectCalls({"scheduleRun(3ms)"})[0]);

  // 3. Move alarm to 10ms (later). Commit finishes.
  // Since scheduleRun(3ms) is in-flight, 10ms is left for later.
  test.setAlarm(tenMs);
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({});  // No scheduleRun yet: coalesced into pending.
  KJ_ASSERT(expectSync(test.getAlarm()) == tenMs);

  // 4. Move alarm to 6ms. This is earlier than the parked 10ms, but later than
  // alarmScheduledNoLaterThan (3ms).
  test.setAlarm(sixMs);
  // Grab the commit fulfiller for the 6ms write so we can control when the db commit completes.
  auto commitFulfiller6Ms = kj::mv(test.pollAndExpectCalls({"commit"})[0]);

  // 5. While the 6ms commit is in-flight (waiting on commitCallback), the 3ms scheduleRun completes.
  // Without the fix, the completion handler would drain the stale parked 10ms and schedule it,
  // leaving the scheduled alarm at 10ms (later than the committed 6ms).
  // With the fix, the 6ms commit has dropped the parked time, so no scheduleRun(10ms) is issued.
  fulfiller3Ms->fulfill();
  test.pollAndExpectCalls({});  // No scheduleRun(10ms)!

  // 6. Complete the db commit for 6ms.
  commitFulfiller6Ms->fulfill();

  // The 6ms commit now completes its post-commit alarm sync and issues scheduleRun(6ms).
  test.pollAndExpectCalls({"scheduleRun(6ms)"})[0]->fulfill();
  test.pollAndExpectCalls({});

  KJ_ASSERT(expectSync(test.getAlarm()) == sixMs);
}

KJ_TEST("parked move-later alarm is not applied when the alarm was moved earlier and back since") {
  ActorSqliteTest test;

  // Initialize alarm state to 1ms.
  test.setAlarm(oneMs);
  test.pollAndExpectCalls({"scheduleRun(1ms)"})[0]->fulfill();
  test.pollAndExpectCalls({"commit"})[0]->fulfill();

  // Move the alarm to 3ms, and leave the request for that in flight. A request for 10ms waits for
  // it.
  test.setAlarm(threeMs);
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  auto fulfiller3Ms = kj::mv(test.pollAndExpectCalls({"scheduleRun(3ms)"})[0]);
  test.setAlarm(tenMs);
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({});

  // Move the alarm to 6ms and back to 10ms, leaving both commits in flight.
  test.setAlarm(sixMs);
  auto commitFulfiller6Ms = kj::mv(test.pollAndExpectCalls({"commit"})[0]);
  test.setAlarm(tenMs);
  auto commitFulfiller10Ms = kj::mv(test.pollAndExpectCalls({"commit"})[0]);

  // If only the first of them becomes durable, the actor comes back with the alarm at 6ms, so the
  // scheduler must not have a later one until the second is confirmed.
  fulfiller3Ms->fulfill();
  test.pollAndExpectCalls({});
  commitFulfiller6Ms->fulfill();
  test.pollAndExpectCalls({});
  commitFulfiller10Ms->fulfill();
  test.pollAndExpectCalls({"scheduleRun(10ms)"})[0]->fulfill();
  test.pollAndExpectCalls({});
}

KJ_TEST("parked move-later alarm is applied while the commit of an even later one is in flight") {
  ActorSqliteTest test;

  test.setAlarm(oneMs);
  test.pollAndExpectCalls({"scheduleRun(1ms)"})[0]->fulfill();
  test.pollAndExpectCalls({"commit"})[0]->fulfill();

  // Move the alarm to 3ms, and leave the request for that in flight. A request for 6ms waits for
  // it.
  test.setAlarm(threeMs);
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  auto fulfiller3Ms = kj::mv(test.pollAndExpectCalls({"scheduleRun(3ms)"})[0]);
  test.setAlarm(sixMs);
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({});

  // Whether or not the commit for 10ms becomes durable, the scheduler may have the alarm at 6ms. It
  // must not keep the one at 3ms until then.
  test.setAlarm(tenMs);
  auto commitFulfiller10Ms = kj::mv(test.pollAndExpectCalls({"commit"})[0]);
  fulfiller3Ms->fulfill();
  test.pollAndExpectCalls({"scheduleRun(6ms)"})[0]->fulfill();
  test.pollAndExpectCalls({});

  commitFulfiller10Ms->fulfill();
  test.pollAndExpectCalls({"scheduleRun(10ms)"})[0]->fulfill();
  test.pollAndExpectCalls({});
}

KJ_TEST("an alarm is confirmed even if an earlier commit is confirmed after it") {
  ActorSqliteTest test;

  // Set the alarm and move it later, leaving both commits in flight.
  test.setAlarm(oneMs);
  test.pollAndExpectCalls({"scheduleRun(1ms)"})[0]->fulfill();
  auto commitFulfiller1Ms = kj::mv(test.pollAndExpectCalls({"commit"})[0]);
  test.setAlarm(threeMs);
  auto commitFulfiller3Ms = kj::mv(test.pollAndExpectCalls({"commit"})[0]);

  commitFulfiller3Ms->fulfill();
  test.pollAndExpectCalls({"scheduleRun(3ms)"})[0]->fulfill();
  commitFulfiller1Ms->fulfill();
  test.pollAndExpectCalls({});

  // So the handler for the outdated time is canceled.
  auto armResult = test.actor.armAlarmHandler(oneMs, nullptr, testCurrentTime);
  KJ_ASSERT(armResult.is<ActorSqlite::CancelAlarmHandler>());
  test.pollAndExpectCalls({"scheduleRun(3ms)"})[0]->fulfill();
  armResult.get<ActorSqlite::CancelAlarmHandler>().waitBeforeCancel.wait(test.ws);
}

KJ_TEST("an exception thrown during merged commits does not hang") {
  ActorSqliteTest test({.monitorOutputGate = false});

  auto promise = test.gate.onBroken();

  // Initialize alarm state to 5ms.
  test.setAlarm(fiveMs);
  test.pollAndExpectCalls({"scheduleRun(5ms)"})[0]->fulfill();
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({});
  KJ_ASSERT(expectSync(test.getAlarm()) == fiveMs);

  // Update alarm to be earlier (4ms).  We expect the alarm scheduling to start.
  test.setAlarm(fourMs);
  auto fulfiller4Ms = kj::mv(test.pollAndExpectCalls({"scheduleRun(4ms)"})[0]);
  auto gateWait4ms = test.gate.wait(nullptr);

  // While 4ms scheduling request is in-flight, update alarm to be earlier (3ms).  We expect
  // the two commit requests to merge and be blocked on the alarm scheduling request.
  test.setAlarm(threeMs);
  test.pollAndExpectCalls({});
  auto gateWait3ms = test.gate.wait(nullptr);

  // Reject the 4ms request.  We expect both gate waiting promises to unblock with exceptions.
  KJ_ASSERT(!gateWait4ms.poll(test.ws));
  KJ_ASSERT(!gateWait3ms.poll(test.ws));
  fulfiller4Ms->reject(KJ_EXCEPTION(FAILED, "a_rejected_scheduleRun"));
  KJ_ASSERT(gateWait4ms.poll(test.ws));
  KJ_ASSERT(gateWait3ms.poll(test.ws));

  KJ_EXPECT_THROW_MESSAGE("a_rejected_scheduleRun", gateWait4ms.wait(test.ws));
  KJ_EXPECT_THROW_MESSAGE("a_rejected_scheduleRun", gateWait3ms.wait(test.ws));
  KJ_EXPECT_THROW_MESSAGE("a_rejected_scheduleRun", promise.wait(test.ws));
}

KJ_TEST("getAlarm/setAlarm check for brokenness") {
  ActorSqliteTest test({.monitorOutputGate = false});

  auto promise = test.gate.onBroken();

  // Break gate
  test.put("foo", "bar");
  test.pollAndExpectCalls({"commit"})[0]->reject(KJ_EXCEPTION(FAILED, "a_rejected_commit"));

  KJ_EXPECT_THROW_MESSAGE("a_rejected_commit", promise.wait(test.ws));

  // Apparently we don't actually set brokenness until the taskFailed handler runs, but presumably
  // this is OK?
  test.getAlarm();

  // Ensure taskFailed handler runs and notices brokenness:
  test.ws.poll();

  KJ_EXPECT_THROW_MESSAGE("a_rejected_commit", test.getAlarm());
  KJ_EXPECT_THROW_MESSAGE("a_rejected_commit", test.setAlarm(kj::none));
  test.pollAndExpectCalls({});
}

KJ_TEST("calling deleteAll() preserves alarm state if alarm is set") {
  ActorSqliteTest test;

  // Initialize alarm state to 1ms.
  test.setAlarm(oneMs);
  test.pollAndExpectCalls({"scheduleRun(1ms)"})[0]->fulfill();
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({});
  KJ_ASSERT(expectSync(test.getAlarm()) == oneMs);

  {
    KJ_ASSERT(!test.actor.isCommitScheduled());
    ActorCache::DeleteAllResults results = test.actor.deleteAll({}, nullptr);
    KJ_ASSERT(test.actor.isCommitScheduled());
    KJ_ASSERT(results.backpressure == kj::none);
    KJ_ASSERT(expectSync(test.getAlarm()) == oneMs);

    auto commitFulfiller = kj::mv(test.pollAndExpectCalls({"commit"})[0]);
    KJ_ASSERT(results.count.wait(test.ws) == 0);
    KJ_ASSERT(expectSync(test.getAlarm()) == oneMs);

    commitFulfiller->fulfill();
    KJ_ASSERT(expectSync(test.getAlarm()) == oneMs);

    test.pollAndExpectCalls({});
    KJ_ASSERT(expectSync(test.getAlarm()) == oneMs);
  }

  {
    // Should be fine to call deleteAll() a few times in succession, too:
    KJ_ASSERT(!test.actor.isCommitScheduled());
    ActorCache::DeleteAllResults results1 = test.actor.deleteAll({}, nullptr);
    ActorCache::DeleteAllResults results2 = test.actor.deleteAll({}, nullptr);
    KJ_ASSERT(test.actor.isCommitScheduled());
    KJ_ASSERT(results1.backpressure == kj::none);
    KJ_ASSERT(results2.backpressure == kj::none);
    KJ_ASSERT(expectSync(test.getAlarm()) == oneMs);

    // Presumably fine to be performing the alarm state restoration after each db reset:
    auto commitFulfillers = test.pollAndExpectCalls({"commit", "commit"});
    KJ_ASSERT(results1.count.wait(test.ws) == 0);
    KJ_ASSERT(results2.count.wait(test.ws) == 0);
    KJ_ASSERT(expectSync(test.getAlarm()) == oneMs);

    commitFulfillers[0]->fulfill();
    KJ_ASSERT(expectSync(test.getAlarm()) == oneMs);
    commitFulfillers[1]->fulfill();
    KJ_ASSERT(expectSync(test.getAlarm()) == oneMs);

    test.pollAndExpectCalls({});
    KJ_ASSERT(expectSync(test.getAlarm()) == oneMs);
  }
}

KJ_TEST("calling deleteAll() preserves alarm state if alarm is not set") {
  ActorSqliteTest test;

  // Initialize alarm state to empty value in metadata table.
  test.setAlarm(oneMs);
  test.pollAndExpectCalls({"scheduleRun(1ms)"})[0]->fulfill();
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({});
  KJ_ASSERT(expectSync(test.getAlarm()) == oneMs);
  test.setAlarm(kj::none);
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({"scheduleRun(none)"})[0]->fulfill();
  test.pollAndExpectCalls({});
  KJ_ASSERT(expectSync(test.getAlarm()) == kj::none);

  {
    KJ_ASSERT(!test.actor.isCommitScheduled());
    ActorCache::DeleteAllResults results = test.actor.deleteAll({}, nullptr);
    KJ_ASSERT(test.actor.isCommitScheduled());
    KJ_ASSERT(results.backpressure == kj::none);
    KJ_ASSERT(expectSync(test.getAlarm()) == kj::none);

    auto commitFulfiller = kj::mv(test.pollAndExpectCalls({"commit"})[0]);
    KJ_ASSERT(results.count.wait(test.ws) == 0);
    KJ_ASSERT(expectSync(test.getAlarm()) == kj::none);

    commitFulfiller->fulfill();
    KJ_ASSERT(expectSync(test.getAlarm()) == kj::none);

    // We can also assert that we leave the database empty, in case that turns out to be useful later:
    auto q =
        test.db.run("SELECT name FROM sqlite_master WHERE type='table' AND name='_cf_METADATA'");
    KJ_ASSERT(q.isDone());
  }

  {
    // Should be fine to call deleteAll() a few times in succession, too:
    KJ_ASSERT(!test.actor.isCommitScheduled());
    ActorCache::DeleteAllResults results1 = test.actor.deleteAll({}, nullptr);
    ActorCache::DeleteAllResults results2 = test.actor.deleteAll({}, nullptr);
    KJ_ASSERT(test.actor.isCommitScheduled());
    KJ_ASSERT(results1.backpressure == kj::none);
    KJ_ASSERT(results2.backpressure == kj::none);
    KJ_ASSERT(expectSync(test.getAlarm()) == kj::none);

    // Presumably fine that the deletion commits coalesce:
    auto commitFulfiller = kj::mv(test.pollAndExpectCalls({"commit"})[0]);
    KJ_ASSERT(results1.count.wait(test.ws) == 0);
    KJ_ASSERT(results2.count.wait(test.ws) == 0);
    KJ_ASSERT(expectSync(test.getAlarm()) == kj::none);

    commitFulfiller->fulfill();
    KJ_ASSERT(expectSync(test.getAlarm()) == kj::none);

    auto q =
        test.db.run("SELECT name FROM sqlite_master WHERE type='table' AND name='_cf_METADATA'");
    KJ_ASSERT(q.isDone());
  }
}

KJ_TEST("calling deleteAll() during an implicit transaction preserves alarm state") {
  ActorSqliteTest test;

  KJ_ASSERT(!test.actor.isCommitScheduled());

  // Initialize alarm state to 1ms.
  test.setAlarm(oneMs);

  ActorCache::DeleteAllResults results = test.actor.deleteAll({}, nullptr);
  KJ_ASSERT(test.actor.isCommitScheduled());
  KJ_ASSERT(results.backpressure == kj::none);
  KJ_ASSERT(expectSync(test.getAlarm()) == oneMs);

  test.pollAndExpectCalls({"scheduleRun(1ms)"})[0]->fulfill();

  auto commitFulfiller = kj::mv(test.pollAndExpectCalls({"commit"})[0]);
  KJ_ASSERT(results.count.wait(test.ws) == 0);
  KJ_ASSERT(expectSync(test.getAlarm()) == oneMs);

  commitFulfiller->fulfill();
  KJ_ASSERT(expectSync(test.getAlarm()) == oneMs);

  test.pollAndExpectCalls({});
  KJ_ASSERT(expectSync(test.getAlarm()) == oneMs);
}

KJ_TEST("deleteAll with deleteAlarm option deletes alarm") {
  // Tests that deleteAll() with deleteAlarm=true deletes the alarm along with KV data,
  // instead of preserving the alarm as it does by default.
  ActorSqliteTest test;

  // Initialize alarm state to 1ms.
  test.setAlarm(oneMs);
  test.pollAndExpectCalls({"scheduleRun(1ms)"})[0]->fulfill();
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({});
  KJ_ASSERT(expectSync(test.getAlarm()) == oneMs);

  // Call deleteAll() with deleteAlarm=true.
  ActorCache::DeleteAllResults results = test.actor.deleteAll({}, nullptr, {.deleteAlarm = true});

  // The alarm should now be deleted.
  KJ_ASSERT(expectSync(test.getAlarm()) == kj::none);

  // Commit should include scheduling the alarm cancellation.
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({"scheduleRun(none)"})[0]->fulfill();
  test.pollAndExpectCalls({});

  KJ_ASSERT(results.count.wait(test.ws) == 0);
  KJ_ASSERT(expectSync(test.getAlarm()) == kj::none);
}

KJ_TEST("deleteAll without deleteAlarm option preserves alarm") {
  // Tests that deleteAll() without deleteAlarm (the default) preserves the alarm,
  // which is the existing behavior.
  ActorSqliteTest test;

  // Initialize alarm state to 1ms.
  test.setAlarm(oneMs);
  test.pollAndExpectCalls({"scheduleRun(1ms)"})[0]->fulfill();
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({});
  KJ_ASSERT(expectSync(test.getAlarm()) == oneMs);

  // Call deleteAll() without deleteAlarm (default behavior).
  ActorCache::DeleteAllResults results = test.actor.deleteAll({}, nullptr);

  // The alarm should be preserved.
  KJ_ASSERT(expectSync(test.getAlarm()) == oneMs);

  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({});

  KJ_ASSERT(results.count.wait(test.ws) == 0);
  KJ_ASSERT(expectSync(test.getAlarm()) == oneMs);
}

KJ_TEST("deleteAll with deleteAlarm during alarm handler cancels deferred delete") {
  // Tests that calling deleteAll() with deleteAlarm=true while an alarm handler is running
  // correctly deletes the alarm and cancels the deferred alarm deletion (haveDeferredDelete).
  // When the handler's DeferredAlarmDeleter is dropped, it should NOT write a null alarm row
  // since deleteAll already handled the deletion.
  ActorSqliteTest test;

  // Initialize alarm state to 1ms.
  test.setAlarm(oneMs);
  test.pollAndExpectCalls({"scheduleRun(1ms)"})[0]->fulfill();
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({});
  KJ_ASSERT(expectSync(test.getAlarm()) == oneMs);

  {
    auto armResult = test.actor.armAlarmHandler(oneMs, nullptr, testCurrentTime);
    KJ_ASSERT(armResult.is<ActorSqlite::RunAlarmHandler>());

    // During the handler, getAlarm() should return none (deferred delete is active).
    KJ_ASSERT(expectSync(test.getAlarm()) == kj::none);

    // Call deleteAll() with deleteAlarm=true while the handler is running.
    auto results = test.actor.deleteAll({}, nullptr, {.deleteAlarm = true});

    // getAlarm() should still return none.
    KJ_ASSERT(expectSync(test.getAlarm()) == kj::none);

    // Drop the DeferredAlarmDeleter (simulating handler success). Since deleteAll already
    // cleared haveDeferredDelete, this should NOT write to the metadata table.
  }

  // The deleteAll commit should go through ActorCommitter::commit(), which detects the alarm moved to none
  // and schedules the cancellation.
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({"scheduleRun(none)"})[0]->fulfill();
  test.pollAndExpectCalls({});

  KJ_ASSERT(expectSync(test.getAlarm()) == kj::none);
}

KJ_TEST("deleteAll without deleteAlarm during alarm handler still has deferred delete") {
  // Tests that calling deleteAll() without deleteAlarm while an alarm handler is running
  // restores the alarm in metadata but leaves haveDeferredDelete active. When the handler
  // finishes, the deferred deletion deletes the restored alarm.
  ActorSqliteTest test;

  // Initialize alarm state to 1ms.
  test.setAlarm(oneMs);
  test.pollAndExpectCalls({"scheduleRun(1ms)"})[0]->fulfill();
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({});
  KJ_ASSERT(expectSync(test.getAlarm()) == oneMs);

  {
    auto armResult = test.actor.armAlarmHandler(oneMs, nullptr, testCurrentTime);
    KJ_ASSERT(armResult.is<ActorSqlite::RunAlarmHandler>());

    // During the handler, getAlarm() should return none (deferred delete is active).
    KJ_ASSERT(expectSync(test.getAlarm()) == kj::none);

    // Call deleteAll() without deleteAlarm while the handler is running.
    // This restores the alarm in metadata, but haveDeferredDelete is still true.
    test.actor.deleteAll({}, nullptr);

    // getAlarm() still returns none because haveDeferredDelete is still active.
    KJ_ASSERT(expectSync(test.getAlarm()) == kj::none);

    // Drop the DeferredAlarmDeleter (simulating handler success). This triggers
    // maybeDeleteDeferredAlarm() which deletes the restored alarm.
  }

  // The deleteAll commit goes first, then the deferred alarm deletion triggers its own commit
  // with alarm scheduling.
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({"scheduleRun(none)"})[0]->fulfill();
  test.pollAndExpectCalls({});

  KJ_ASSERT(expectSync(test.getAlarm()) == kj::none);
}

KJ_TEST("deleteAll without deleteAlarm keeps an alarm that the handler has set before") {
  ActorSqliteTest test;
  test.setAlarm(oneMs);
  test.pollAndExpectCalls({"scheduleRun(1ms)"})[0]->fulfill();
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({});

  {
    auto armResult = test.actor.armAlarmHandler(oneMs, nullptr, testCurrentTime);
    KJ_ASSERT(armResult.is<ActorSqlite::RunAlarmHandler>());
    test.setAlarm(fiveMs);
    test.actor.deleteAll({}, nullptr);
    KJ_EXPECT(expectSync(test.getAlarm()) == fiveMs);
  }

  // Finish all calls, however many commits it takes.
  uint requests = 0;
  for (test.ws.poll(); !test.calls.empty(); test.ws.poll()) {
    auto calls = kj::mv(test.calls);
    test.calls.clear();
    for (auto& call: calls) {
      if (call.desc == "scheduleRun(5ms)") ++requests;
      call.fulfiller->fulfill();
    }
  }
  KJ_EXPECT(requests == 1, requests);
  KJ_EXPECT(expectSync(test.getAlarm()) == fiveMs);
}

KJ_TEST("deleteAll deleteAlarm does not schedule alarm cancellation if setAlarm interleaves") {
  ActorSqliteTest test;

  // Initialize alarm state to 1ms.
  test.setAlarm(oneMs);
  test.pollAndExpectCalls({"scheduleRun(1ms)"})[0]->fulfill();
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({});
  KJ_ASSERT(expectSync(test.getAlarm()) == oneMs);

  // Start deleteAll with deleteAlarm=true and hold the commit.
  test.actor.deleteAll({}, nullptr, {.deleteAlarm = true});
  auto deleteAllCommit = kj::mv(test.pollAndExpectCalls({"commit"})[0]);

  // While deleteAll commit is in-flight, set a later alarm.
  test.setAlarm(twoMs);
  auto setAlarmCommit = kj::mv(test.pollAndExpectCalls({"commit"})[0]);
  test.pollAndExpectCalls({});
  KJ_ASSERT(expectSync(test.getAlarm()) == twoMs);

  // Completing the deleteAll commit should NOT schedule a cancel because setAlarm interleaved.
  deleteAllCommit->fulfill();
  test.pollAndExpectCalls({});

  // Completing the setAlarm commit should schedule the new alarm time.
  setAlarmCommit->fulfill();
  test.pollAndExpectCalls({"scheduleRun(2ms)"})[0]->fulfill();
  test.pollAndExpectCalls({});

  KJ_ASSERT(expectSync(test.getAlarm()) == twoMs);
}

KJ_TEST("rolling back transaction leaves alarm in expected state") {
  ActorSqliteTest test;

  // Initialize alarm state to 2ms.
  test.setAlarm(twoMs);
  test.pollAndExpectCalls({"scheduleRun(2ms)"})[0]->fulfill();
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({});
  KJ_ASSERT(expectSync(test.getAlarm()) == twoMs);

  {
    auto txn = test.startTransaction();
    KJ_ASSERT(expectSync(txn->getAlarm({})) == twoMs);
    txn->setAlarm(oneMs, {}, nullptr);
    KJ_ASSERT(expectSync(txn->getAlarm({})) == oneMs);
    // Dropping transaction without committing; should roll back.
  }
  KJ_ASSERT(expectSync(test.getAlarm()) == twoMs);
}

KJ_TEST("rolling back transaction leaves deferred alarm deletion in expected state") {
  ActorSqliteTest test;

  // Initialize alarm state to 2ms.
  test.setAlarm(twoMs);
  test.pollAndExpectCalls({"scheduleRun(2ms)"})[0]->fulfill();
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({});
  KJ_ASSERT(expectSync(test.getAlarm()) == twoMs);

  {
    auto armResult = test.actor.armAlarmHandler(twoMs, nullptr, testCurrentTime);
    KJ_ASSERT(armResult.is<ActorSqlite::RunAlarmHandler>());

    auto txn = test.startTransaction();
    KJ_ASSERT(expectSync(test.getAlarm()) == kj::none);
    test.setAlarm(oneMs);
    KJ_ASSERT(expectSync(test.getAlarm()) == oneMs);
    txn->rollback().wait(test.ws);

    // After rollback, getAlarm() still returns the deferred deletion result.
    KJ_ASSERT(expectSync(test.getAlarm()) == kj::none);

    // After rollback, no changes committed, no change in scheduled alarm.
    test.pollAndExpectCalls({});
  }

  // After handler, 2ms alarm is deleted.
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({"scheduleRun(none)"})[0]->fulfill();
  KJ_ASSERT(expectSync(test.getAlarm()) == kj::none);
}

KJ_TEST("committing transaction leaves deferred alarm deletion in expected state") {
  ActorSqliteTest test;

  // Initialize alarm state to 2ms.
  test.setAlarm(twoMs);
  test.pollAndExpectCalls({"scheduleRun(2ms)"})[0]->fulfill();
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({});
  KJ_ASSERT(expectSync(test.getAlarm()) == twoMs);

  {
    auto armResult = test.actor.armAlarmHandler(twoMs, nullptr, testCurrentTime);
    KJ_ASSERT(armResult.is<ActorSqlite::RunAlarmHandler>());

    auto txn = test.startTransaction();
    KJ_ASSERT(expectSync(test.getAlarm()) == kj::none);
    test.setAlarm(oneMs);
    KJ_ASSERT(expectSync(test.getAlarm()) == oneMs);
    txn->commit();

    // After commit, getAlarm() returns the committed value.
    KJ_ASSERT(expectSync(test.getAlarm()) == oneMs);
    test.pollAndExpectCalls({"scheduleRun(1ms)"})[0]->fulfill();
    test.pollAndExpectCalls({"commit"})[0]->fulfill();
    test.pollAndExpectCalls({});
  }

  // Alarm not deleted
  KJ_ASSERT(expectSync(test.getAlarm()) == oneMs);
}

KJ_TEST("rolling back nested transaction leaves deferred alarm deletion in expected state") {
  ActorSqliteTest test;

  // Initialize alarm state to 2ms.
  test.setAlarm(twoMs);
  test.pollAndExpectCalls({"scheduleRun(2ms)"})[0]->fulfill();
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({});
  KJ_ASSERT(expectSync(test.getAlarm()) == twoMs);

  {
    auto armResult = test.actor.armAlarmHandler(twoMs, nullptr, testCurrentTime);
    KJ_ASSERT(armResult.is<ActorSqlite::RunAlarmHandler>());

    auto txn1 = test.startTransaction();
    KJ_ASSERT(expectSync(test.getAlarm()) == kj::none);
    {
      // Rolling back nested transaction change leaves deferred deletion in place.
      auto txn2 = test.startTransaction();
      KJ_ASSERT(expectSync(test.getAlarm()) == kj::none);
      test.setAlarm(oneMs);
      KJ_ASSERT(expectSync(test.getAlarm()) == oneMs);
      txn2->rollback().wait(test.ws);
      KJ_ASSERT(expectSync(test.getAlarm()) == kj::none);
    }
    KJ_ASSERT(expectSync(test.getAlarm()) == kj::none);
    {
      // Committing nested transaction changes parent transaction state to dirty.
      auto txn3 = test.startTransaction();
      KJ_ASSERT(expectSync(test.getAlarm()) == kj::none);
      test.setAlarm(oneMs);
      KJ_ASSERT(expectSync(test.getAlarm()) == oneMs);
      txn3->commit();
      KJ_ASSERT(expectSync(test.getAlarm()) == oneMs);
    }
    KJ_ASSERT(expectSync(test.getAlarm()) == oneMs);
    {
      // Nested transaction of dirty transaction is dirty, rollback has no effect.
      auto txn4 = test.startTransaction();
      KJ_ASSERT(expectSync(test.getAlarm()) == oneMs);
      txn4->rollback().wait(test.ws);
      KJ_ASSERT(expectSync(test.getAlarm()) == oneMs);
    }
    KJ_ASSERT(expectSync(test.getAlarm()) == oneMs);
    txn1->rollback().wait(test.ws);

    // After root transaction rollback, getAlarm() still returns the deferred deletion result.
    KJ_ASSERT(expectSync(test.getAlarm()) == kj::none);

    // After rollback, no changes committed, no change in scheduled alarm.
    test.pollAndExpectCalls({});
  }

  // After handler, 2ms alarm is deleted.
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({"scheduleRun(none)"})[0]->fulfill();
  KJ_ASSERT(expectSync(test.getAlarm()) == kj::none);
}

KJ_TEST("database write operations check for brokenness") {
  ActorSqliteTest test({.monitorOutputGate = false});

  auto promise = test.gate.onBroken();

  // Break gate
  test.put("foo", "bar");
  test.pollAndExpectCalls({"commit"})[0]->reject(KJ_EXCEPTION(FAILED, "a_rejected_commit"));

  KJ_EXPECT_THROW_MESSAGE("a_rejected_commit", promise.wait(test.ws));

  // We don't actually set ActorSqlite's brokenness until the taskFailed handler runs...
  test.ws.poll();

  // Try making a write operation to the database, expecting it to throw the broken message via
  // the onWrite handler:
  KJ_EXPECT_THROW_MESSAGE(
      "a_rejected_commit", test.db.run("CREATE TABLE IF NOT EXISTS counter (count INTEGER)"));
  test.pollAndExpectCalls({});
}

KJ_TEST("allowUnconfirmed put does not block output gate") {
  ActorSqliteTest test;

  // Gate is currently not blocked.
  KJ_ASSERT(test.gate.wait(nullptr).poll(test.ws));

  // Do an unconfirmed put
  test.put("foo", "bar", {.allowUnconfirmed = true});

  // Gate still isn't blocked, because we set `allowUnconfirmed`.
  KJ_ASSERT(test.gate.wait(nullptr).poll(test.ws));

  // Complete the transaction.
  test.pollAndExpectCalls({"commit"})[0]->fulfill();

  // Gate should still not be blocked after commit completes
  KJ_ASSERT(test.gate.wait(nullptr).poll(test.ws));

  // Verify data was written
  KJ_ASSERT(KJ_ASSERT_NONNULL(expectSync(test.get("foo"))) == "bar"_kj.asBytes());
}

KJ_TEST("confirmed put blocks output gate") {
  ActorSqliteTest test;

  // Gate is currently not blocked.
  KJ_ASSERT(test.gate.wait(nullptr).poll(test.ws));

  // Do a confirmed put (default behavior)
  test.put("foo", "bar", {.allowUnconfirmed = false});

  // Now it should be blocked.
  KJ_ASSERT(!test.gate.wait(nullptr).poll(test.ws));

  // Complete the transaction.
  test.pollAndExpectCalls({"commit"})[0]->fulfill();

  // Gate should unblock after commit completes
  KJ_ASSERT(test.gate.wait(nullptr).poll(test.ws));

  // Verify data was written
  KJ_ASSERT(KJ_ASSERT_NONNULL(expectSync(test.get("foo"))) == "bar"_kj.asBytes());
}

KJ_TEST("scheduleCommit() commits without a write and blocks output gate") {
  ActorSqliteTest test;

  auto committed = test.actor.scheduleCommit(nullptr);
  KJ_ASSERT(test.actor.isCommitScheduled());
  KJ_ASSERT(!test.gate.wait(nullptr).poll(test.ws));

  auto commitFulfiller = kj::mv(test.pollAndExpectCalls({"commit"})[0]);
  KJ_ASSERT(!committed.poll(test.ws));
  KJ_ASSERT(!test.gate.wait(nullptr).poll(test.ws));

  commitFulfiller->fulfill();
  committed.wait(test.ws);
  KJ_ASSERT(test.gate.wait(nullptr).poll(test.ws));
}

KJ_TEST("scheduleCommit() commits again when a commit is already in flight") {
  ActorSqliteTest test;

  test.put("foo", "bar");
  auto firstCommit = kj::mv(test.pollAndExpectCalls({"commit"})[0]);

  // The commit in flight started before this call, so it may not cover what the embedder changed.
  auto committed = test.actor.scheduleCommit(nullptr);
  auto secondCommit = kj::mv(test.pollAndExpectCalls({"commit"})[0]);

  firstCommit->fulfill();
  KJ_ASSERT(!committed.poll(test.ws));
  KJ_ASSERT(!test.gate.wait(nullptr).poll(test.ws));

  secondCommit->fulfill();
  committed.wait(test.ws);
  KJ_ASSERT(test.gate.wait(nullptr).poll(test.ws));
}

KJ_TEST("scheduleCommit() merges with a commit that hasn't reached commitCallback") {
  ActorSqliteTest test;

  // The commit waits for the alarm to be scheduled before it invokes commitCallback.
  test.setAlarm(oneMs);
  auto scheduled = kj::mv(test.pollAndExpectCalls({"scheduleRun(1ms)"})[0]);

  auto committed = test.actor.scheduleCommit(nullptr);
  test.pollAndExpectCalls({});

  // One callback, which starts after the call, covers both.
  scheduled->fulfill();
  auto commit = kj::mv(test.pollAndExpectCalls({"commit"})[0]);
  KJ_ASSERT(!committed.poll(test.ws));

  commit->fulfill();
  committed.wait(test.ws);
  test.pollAndExpectCalls({});
}

KJ_TEST("scheduleCommit() blocks output gate for a transaction of unconfirmed writes") {
  ActorSqliteTest test;

  // Nothing turns the event loop between the two calls, so the put's transaction is still open.
  // On its own, such a put doesn't lock the gate, as the "allowUnconfirmed" tests check.
  test.put("foo", "bar", {.allowUnconfirmed = true});
  auto committed = test.actor.scheduleCommit(nullptr);
  KJ_ASSERT(!test.gate.wait(nullptr).poll(test.ws));

  // The open transaction's commit is the one.
  auto commit = kj::mv(test.pollAndExpectCalls({"commit"})[0]);
  KJ_ASSERT(!committed.poll(test.ws));
  commit->fulfill();
  committed.wait(test.ws);
  KJ_ASSERT(test.gate.wait(nullptr).poll(test.ws));
  test.pollAndExpectCalls({});
}

KJ_TEST("scheduleCommit() throws without scheduling a commit when the actor is broken") {
  ActorSqliteTest test;

  test.actor.shutdown(kj::none);
  KJ_EXPECT_THROW_MESSAGE(ActorCache::SHUTDOWN_ERROR_MESSAGE, test.actor.scheduleCommit(nullptr));
  test.pollAndExpectCalls({});

  // The output gate is left alone.
  KJ_ASSERT(test.gate.wait(nullptr).poll(test.ws));
}

KJ_TEST("mixed confirmed and unconfirmed writes in same transaction use output gate") {
  ActorSqliteTest test;

  // Gate is currently not blocked.
  KJ_ASSERT(test.gate.wait(nullptr).poll(test.ws));

  // Do an unconfirmed put followed by a confirmed put in the same transaction batch
  test.put("foo", "bar", {.allowUnconfirmed = true});
  test.put("baz", "quux", {.allowUnconfirmed = false});

  // Since any write in the batch needs confirmation, the entire batch should use output gate
  KJ_ASSERT(!test.gate.wait(nullptr).poll(test.ws));

  // Complete the transaction.
  test.pollAndExpectCalls({"commit"})[0]->fulfill();

  // Gate should unblock after commit completes
  KJ_ASSERT(test.gate.wait(nullptr).poll(test.ws));

  // Both writes should be committed
  KJ_ASSERT(KJ_ASSERT_NONNULL(expectSync(test.get("foo"))) == "bar"_kj.asBytes());
  KJ_ASSERT(KJ_ASSERT_NONNULL(expectSync(test.get("baz"))) == "quux"_kj.asBytes());
}

KJ_TEST("allowUnconfirmed delete does not block output gate") {
  ActorSqliteTest test;

  // First set up some data
  test.put("foo", "bar");
  test.pollAndExpectCalls({"commit"})[0]->fulfill();

  // Gate should be unblocked after setup
  KJ_ASSERT(test.gate.wait(nullptr).poll(test.ws));

  // Perform an unconfirmed delete - need to add delete helper method or use actor directly
  expectSync(test.actor.delete_(kj::str("foo"), {.allowUnconfirmed = true}, nullptr));

  // Gate still isn't blocked, because we set `allowUnconfirmed`.
  KJ_ASSERT(test.gate.wait(nullptr).poll(test.ws));

  // Complete the transaction.
  test.pollAndExpectCalls({"commit"})[0]->fulfill();

  // Gate should still not be blocked after commit completes
  KJ_ASSERT(test.gate.wait(nullptr).poll(test.ws));

  // Data should be deleted
  KJ_ASSERT(expectSync(test.get("foo")) == kj::none);
}

KJ_TEST("allowUnconfirmed putMultiple does not block output gate") {
  ActorSqliteTest test;

  // Gate should be unblocked at start
  KJ_ASSERT(test.gate.wait(nullptr).poll(test.ws));

  // Create multiple key-value pairs for the test
  kj::Vector<ActorCache::KeyValuePair> putKVs;
  putKVs.add(ActorCache::KeyValuePair{kj::str("foo"), kj::heapArray("bar"_kj.asBytes())});
  putKVs.add(ActorCache::KeyValuePair{kj::str("baz"), kj::heapArray("qux"_kj.asBytes())});
  putKVs.add(ActorCache::KeyValuePair{kj::str("key3"), kj::heapArray("value3"_kj.asBytes())});

  // Perform an unconfirmed putMultiple within the implicit transaction
  test.putMultiple(putKVs.releaseAsArray(), {.allowUnconfirmed = true});

  // Gate still isn't blocked, because we set `allowUnconfirmed`.
  KJ_ASSERT(test.gate.wait(nullptr).poll(test.ws));

  // Complete the transaction.
  test.pollAndExpectCalls({"commit"})[0]->fulfill();

  // Gate should still not be blocked after commit completes
  KJ_ASSERT(test.gate.wait(nullptr).poll(test.ws));

  // Verify all data was written correctly
  KJ_ASSERT(KJ_ASSERT_NONNULL(expectSync(test.get("foo"))) == "bar"_kj.asBytes());
  KJ_ASSERT(KJ_ASSERT_NONNULL(expectSync(test.get("baz"))) == "qux"_kj.asBytes());
  KJ_ASSERT(KJ_ASSERT_NONNULL(expectSync(test.get("key3"))) == "value3"_kj.asBytes());
}

KJ_TEST("allowUnconfirmed deleteMultiple does not block output gate") {
  ActorSqliteTest test;

  // First set up some data
  kj::Vector<ActorCache::KeyValuePair> putKVs;
  putKVs.add(ActorCache::KeyValuePair{kj::str("foo"), kj::heapArray("bar"_kj.asBytes())});
  putKVs.add(ActorCache::KeyValuePair{kj::str("baz"), kj::heapArray("qux"_kj.asBytes())});
  putKVs.add(ActorCache::KeyValuePair{kj::str("key3"), kj::heapArray("value3"_kj.asBytes())});

  test.putMultiple(putKVs.releaseAsArray());
  test.pollAndExpectCalls({"commit"})[0]->fulfill();

  // Gate should be unblocked after setup
  KJ_ASSERT(test.gate.wait(nullptr).poll(test.ws));

  // Create array of keys to delete
  kj::Vector<kj::String> deleteKeys;
  deleteKeys.add(kj::str("foo"));
  deleteKeys.add(kj::str("baz"));
  deleteKeys.add(kj::str("key3"));

  // Perform an unconfirmed deleteMultiple
  KJ_EXPECT(expectSync(
                test.deleteMultiple(deleteKeys.releaseAsArray(), {.allowUnconfirmed = true})) == 3);

  // Gate still isn't blocked, because we set `allowUnconfirmed`.
  KJ_ASSERT(test.gate.wait(nullptr).poll(test.ws));

  // Complete the transaction.
  test.pollAndExpectCalls({"commit"})[0]->fulfill();

  // Gate should still not be blocked after commit completes
  KJ_ASSERT(test.gate.wait(nullptr).poll(test.ws));

  // Verify all data was deleted
  KJ_ASSERT(expectSync(test.get("foo")) == kj::none);
  KJ_ASSERT(expectSync(test.get("baz")) == kj::none);
  KJ_ASSERT(expectSync(test.get("key3")) == kj::none);
}

KJ_TEST("unconfirmed write failure still breaks output gate") {
  ActorSqliteTest test({.monitorOutputGate = false});

  auto promise = test.gate.onBroken();

  // Do an unconfirmed put
  test.put("foo", "bar", {.allowUnconfirmed = true});

  // The output gate is not applied initially.
  KJ_ASSERT(test.gate.wait(nullptr).poll(test.ws));
  KJ_ASSERT(!promise.poll(test.ws));

  // Reject the commit to simulate failure
  test.pollAndExpectCalls({"commit"})[0]->reject(KJ_EXCEPTION(FAILED, "flush failed hard"));

  // Gate should be broken due to commit failure
  KJ_EXPECT_THROW_MESSAGE("flush failed hard", promise.wait(test.ws));
}

KJ_TEST("Direct SQL queries are confirmed writes") {
  ActorSqliteTest test;

  // Gate is currently not blocked.
  KJ_ASSERT(test.gate.wait(nullptr).poll(test.ws));

  auto& db = KJ_ASSERT_NONNULL(test.actor.getSqliteDatabase());

  db.run("CREATE TABLE myTable (i INTEGER PRIMARY KEY, s TEXT)");
  db.run("INSERT INTO myTable VALUES (1, \"a\")");

  // Now the gate should be blocked.
  KJ_ASSERT(!test.gate.wait(nullptr).poll(test.ws));

  // Complete the transaction.
  test.pollAndExpectCalls({"commit"})[0]->fulfill();

  // Gate should unblock after commit completes
  KJ_ASSERT(test.gate.wait(nullptr).poll(test.ws));

  // Make sure that the write actually succeeded.
  {
    auto query = db.run("SELECT * FROM myTable");
    KJ_ASSERT(!query.isDone());
    KJ_EXPECT(query.getInt64(0) == 1);
    KJ_EXPECT(query.getText(1) == "a");
    query.nextRow();
    KJ_ASSERT(query.isDone());
  }
}

KJ_TEST("An unconfirmed put followed by a direct SQL queries requires the output gate") {
  ActorSqliteTest test;

  // Gate is currently not blocked.
  KJ_ASSERT(test.gate.wait(nullptr).poll(test.ws));

  test.put("foo", "bar", {.allowUnconfirmed = true});
  auto& db = KJ_ASSERT_NONNULL(test.actor.getSqliteDatabase());
  db.run("CREATE TABLE myTable (i INTEGER PRIMARY KEY, s TEXT)");
  db.run("INSERT INTO myTable VALUES (1, \"a\")");

  // Now the gate should be blocked.
  KJ_ASSERT(!test.gate.wait(nullptr).poll(test.ws));

  // Complete the transaction.
  test.pollAndExpectCalls({"commit"})[0]->fulfill();

  // Gate should unblock after commit completes
  KJ_ASSERT(test.gate.wait(nullptr).poll(test.ws));

  // Make sure that the write actually succeeded.
  KJ_ASSERT(KJ_ASSERT_NONNULL(expectSync(test.get("foo"))) == "bar"_kj.asBytes());
  {
    auto query = db.run("SELECT * FROM myTable");
    KJ_ASSERT(!query.isDone());
    KJ_EXPECT(query.getInt64(0) == 1);
    KJ_EXPECT(query.getText(1) == "a");
    query.nextRow();
    KJ_ASSERT(query.isDone());
  }
}

KJ_TEST("sync() returns immediately when no writes are pending") {
  ActorSqliteTest test;

  // When there are no pending writes, sync() should return a resolved promise
  auto syncResult = test.sync();
  auto syncPromise = kj::mv(KJ_ASSERT_NONNULL(syncResult));
  KJ_ASSERT(syncPromise.poll(test.ws));
}

KJ_TEST("sync() waits for confirmed writes to complete") {
  ActorSqliteTest test;

  // Do a confirmed write (default behavior)
  test.put("foo", "bar", {.allowUnconfirmed = false});

  // sync() should return a promise that blocks until the commit completes
  auto syncResult = test.sync();
  KJ_ASSERT(syncResult != kj::none);

  auto syncPromise = kj::mv(KJ_ASSERT_NONNULL(syncResult));

  // The sync promise should not be ready yet
  KJ_ASSERT(!syncPromise.poll(test.ws));

  // Complete the commit
  test.pollAndExpectCalls({"commit"})[0]->fulfill();

  // Now the sync promise should be ready
  KJ_ASSERT(syncPromise.poll(test.ws));
  syncPromise.wait(test.ws);

  // Verify data was written
  KJ_ASSERT(KJ_ASSERT_NONNULL(expectSync(test.get("foo"))) == "bar"_kj.asBytes());
}

KJ_TEST("sync() waits for unconfirmed writes to complete") {
  ActorSqliteTest test;

  // Do an unconfirmed write
  test.put("foo", "bar", {.allowUnconfirmed = true});

  // sync() should still return a promise that blocks until the commit completes
  auto syncResult = test.sync();
  KJ_ASSERT(syncResult != kj::none);

  auto syncPromise = kj::mv(KJ_ASSERT_NONNULL(syncResult));

  // The sync promise should not be ready yet
  KJ_ASSERT(!syncPromise.poll(test.ws));

  // Complete the commit
  test.pollAndExpectCalls({"commit"})[0]->fulfill();

  // Now the sync promise should be ready
  KJ_ASSERT(syncPromise.poll(test.ws));
  syncPromise.wait(test.ws);

  // Verify data was written
  KJ_ASSERT(KJ_ASSERT_NONNULL(expectSync(test.get("foo"))) == "bar"_kj.asBytes());
}

KJ_TEST("sync() waits for multiple unconfirmed writes in a row") {
  ActorSqliteTest test;

  // Do multiple unconfirmed writes - they should batch into a single transaction
  test.put("foo", "bar", {.allowUnconfirmed = true});
  test.put("baz", "qux", {.allowUnconfirmed = true});
  test.put("key3", "value3", {.allowUnconfirmed = true});

  // sync() should wait for the batched commit
  auto syncResult = test.sync();
  KJ_ASSERT(syncResult != kj::none);
  auto syncPromise = kj::mv(KJ_ASSERT_NONNULL(syncResult));

  // The sync promise should not be ready yet
  KJ_ASSERT(!syncPromise.poll(test.ws));

  // Complete the single batched commit
  test.pollAndExpectCalls({"commit"})[0]->fulfill();

  // Now the sync promise should be ready
  KJ_ASSERT(syncPromise.poll(test.ws));
  syncPromise.wait(test.ws);

  // Verify all writes were committed
  KJ_ASSERT(KJ_ASSERT_NONNULL(expectSync(test.get("foo"))) == "bar"_kj.asBytes());
  KJ_ASSERT(KJ_ASSERT_NONNULL(expectSync(test.get("baz"))) == "qux"_kj.asBytes());
  KJ_ASSERT(KJ_ASSERT_NONNULL(expectSync(test.get("key3"))) == "value3"_kj.asBytes());
}

KJ_TEST("sync() only waits for writes before it was called") {
  ActorSqliteTest test;

  // First write
  test.put("foo", "bar", {.allowUnconfirmed = true});

  // Call sync for the first write
  auto syncResult = test.sync();
  KJ_ASSERT(syncResult != kj::none);
  auto syncPromise = kj::mv(KJ_ASSERT_NONNULL(syncResult));

  // Complete first commit
  auto firstCommit = kj::mv(test.pollAndExpectCalls({"commit"})[0]);
  firstCommit->fulfill();

  // First sync should complete
  KJ_ASSERT(syncPromise.poll(test.ws));
  syncPromise.wait(test.ws);

  // Second write after sync was called
  test.put("baz", "qux", {.allowUnconfirmed = true});

  // The original sync should still be complete (doesn't wait for new write)
  // To verify this, let's get a new sync that should wait for the second write
  auto syncResult2 = test.sync();
  KJ_ASSERT(syncResult2 != kj::none);
  auto syncPromise2 = kj::mv(KJ_ASSERT_NONNULL(syncResult2));

  // Second sync should not be ready
  KJ_ASSERT(!syncPromise2.poll(test.ws));

  // Complete second commit
  test.pollAndExpectCalls({"commit"})[0]->fulfill();

  // Now second sync should complete
  KJ_ASSERT(syncPromise2.poll(test.ws));
  syncPromise2.wait(test.ws);
}

KJ_TEST("sync() propagates commit errors") {
  ActorSqliteTest test({.monitorOutputGate = false});

  auto promise = test.gate.onBroken();

  // Do an unconfirmed write
  test.put("foo", "bar", {.allowUnconfirmed = true});

  // Call sync
  auto syncResult = test.sync();
  KJ_ASSERT(syncResult != kj::none);
  auto syncPromise = kj::mv(KJ_ASSERT_NONNULL(syncResult));

  // The sync promise should not be ready yet
  KJ_ASSERT(!syncPromise.poll(test.ws));

  // Reject the commit to simulate failure
  test.pollAndExpectCalls({"commit"})[0]->reject(KJ_EXCEPTION(FAILED, "commit failed"));

  // sync promise should become ready with an exception
  KJ_ASSERT(syncPromise.poll(test.ws));
  KJ_EXPECT_THROW_MESSAGE("commit failed", syncPromise.wait(test.ws));

  // Gate should also be broken
  KJ_EXPECT_THROW_MESSAGE("commit failed", promise.wait(test.ws));
}

KJ_TEST("sync() with mixed confirmed and unconfirmed writes") {
  ActorSqliteTest test;

  // Do an unconfirmed write followed by a confirmed write
  test.put("foo", "bar", {.allowUnconfirmed = true});
  test.put("baz", "qux", {.allowUnconfirmed = false});

  // sync() should wait for both writes
  auto syncResult = test.sync();
  KJ_ASSERT(syncResult != kj::none);
  auto syncPromise = kj::mv(KJ_ASSERT_NONNULL(syncResult));

  // The sync promise should not be ready yet
  KJ_ASSERT(!syncPromise.poll(test.ws));

  // Complete the commit (both writes are in the same transaction)
  test.pollAndExpectCalls({"commit"})[0]->fulfill();

  // Now the sync promise should be ready
  KJ_ASSERT(syncPromise.poll(test.ws));
  syncPromise.wait(test.ws);

  // Both writes should be committed
  KJ_ASSERT(KJ_ASSERT_NONNULL(expectSync(test.get("foo"))) == "bar"_kj.asBytes());
  KJ_ASSERT(KJ_ASSERT_NONNULL(expectSync(test.get("baz"))) == "qux"_kj.asBytes());
}

KJ_TEST("multiple sync() calls for same commit") {
  ActorSqliteTest test;

  // Do a write
  test.put("foo", "bar", {.allowUnconfirmed = true});

  // Call sync multiple times - they should all wait for the same commit
  auto syncResult1 = test.sync();
  auto syncResult2 = test.sync();
  auto syncResult3 = test.sync();

  KJ_ASSERT(syncResult1 != kj::none);
  KJ_ASSERT(syncResult2 != kj::none);
  KJ_ASSERT(syncResult3 != kj::none);

  auto syncPromise1 = kj::mv(KJ_ASSERT_NONNULL(syncResult1));
  auto syncPromise2 = kj::mv(KJ_ASSERT_NONNULL(syncResult2));
  auto syncPromise3 = kj::mv(KJ_ASSERT_NONNULL(syncResult3));

  // None should be ready yet
  KJ_ASSERT(!syncPromise1.poll(test.ws));
  KJ_ASSERT(!syncPromise2.poll(test.ws));
  KJ_ASSERT(!syncPromise3.poll(test.ws));

  // Complete the commit
  test.pollAndExpectCalls({"commit"})[0]->fulfill();

  // All sync promises should become ready
  KJ_ASSERT(syncPromise1.poll(test.ws));
  KJ_ASSERT(syncPromise2.poll(test.ws));
  KJ_ASSERT(syncPromise3.poll(test.ws));

  syncPromise1.wait(test.ws);
  syncPromise2.wait(test.ws);
  syncPromise3.wait(test.ws);
}

KJ_TEST("sync() waits for the alarm scheduler to get an alarm moved later") {
  ActorSqliteTest test;

  test.setAlarm(oneMs);
  test.pollAndExpectCalls({"scheduleRun(1ms)"})[0]->fulfill();
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({});

  // The commit that moves the alarm later requests it from the scheduler once it has committed.
  test.setAlarm(twoMs);
  auto syncPromise = KJ_ASSERT_NONNULL(test.sync());
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  auto fulfiller2Ms = kj::mv(test.pollAndExpectCalls({"scheduleRun(2ms)"})[0]);
  KJ_ASSERT(!syncPromise.poll(test.ws));

  fulfiller2Ms->fulfill();
  KJ_ASSERT(syncPromise.poll(test.ws));
  syncPromise.wait(test.ws);
}

KJ_TEST("sync() doesn't wait for the alarm scheduler to delete an alarm") {
  ActorSqliteTest test;

  test.setAlarm(oneMs);
  test.pollAndExpectCalls({"scheduleRun(1ms)"})[0]->fulfill();
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({});

  test.setAlarm(kj::none);
  auto syncPromise = KJ_ASSERT_NONNULL(test.sync());
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  auto fulfillerNone = kj::mv(test.pollAndExpectCalls({"scheduleRun(none)"})[0]);
  KJ_ASSERT(syncPromise.poll(test.ws));
  syncPromise.wait(test.ws);

  fulfillerNone->fulfill();
  test.pollAndExpectCalls({});
}

KJ_TEST("sync() waits for a move-later alarm request while a transaction deletes the alarm") {
  ActorSqliteTest test;

  test.setAlarm(oneMs);
  test.pollAndExpectCalls({"scheduleRun(1ms)"})[0]->fulfill();
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({});

  test.setAlarm(twoMs);
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  auto fulfiller2Ms = kj::mv(test.pollAndExpectCalls({"scheduleRun(2ms)"})[0]);

  // The transaction can still roll back, leaving the database with the 2ms alarm.
  {
    auto txn = test.startTransaction();
    txn->setAlarm(kj::none, {}, nullptr);
    auto syncPromise = KJ_ASSERT_NONNULL(test.sync());
    KJ_ASSERT(!syncPromise.poll(test.ws));

    fulfiller2Ms->fulfill();
    KJ_ASSERT(syncPromise.poll(test.ws));
    syncPromise.wait(test.ws);
    txn->rollback().wait(test.ws);
  }

  test.pollAndExpectCalls({});
  KJ_ASSERT(expectSync(test.getAlarm()) == twoMs);
}

KJ_TEST("sync() waits for a move-later alarm request while a savepoint deletes the alarm") {
  ActorSqliteTest test;

  test.setAlarm(oneMs);
  test.pollAndExpectCalls({"scheduleRun(1ms)"})[0]->fulfill();
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({});

  // Move the alarm later in an implicit transaction, then temporarily delete it inside a
  // synchronous savepoint (as transactionSync() does), call sync(), and roll back the savepoint.
  test.setAlarm(twoMs);
  test.db.run("SAVEPOINT _cf_sync_savepoint");
  test.setAlarm(kj::none);
  auto syncPromise = KJ_ASSERT_NONNULL(test.sync());
  test.db.run("ROLLBACK TO _cf_sync_savepoint");
  test.db.run("RELEASE _cf_sync_savepoint");

  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  auto fulfiller2Ms = kj::mv(test.pollAndExpectCalls({"scheduleRun(2ms)"})[0]);
  KJ_ASSERT(!syncPromise.poll(test.ws));

  fulfiller2Ms->fulfill();
  KJ_ASSERT(syncPromise.poll(test.ws));
  syncPromise.wait(test.ws);
  KJ_ASSERT(expectSync(test.getAlarm()) == twoMs);
}

KJ_TEST("sync() waits for a move-later alarm request that an earlier commit started") {
  ActorSqliteTest test;

  test.setAlarm(oneMs);
  test.pollAndExpectCalls({"scheduleRun(1ms)"})[0]->fulfill();
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({});

  test.setAlarm(twoMs);
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  auto fulfiller2Ms = kj::mv(test.pollAndExpectCalls({"scheduleRun(2ms)"})[0]);

  // Neither a sync() with no writes pending nor one after a commit that leaves the alarm alone
  // finishes before the request.
  auto syncWithoutWrites = KJ_ASSERT_NONNULL(test.sync());
  test.put("foo", "bar");
  auto syncAfterPut = KJ_ASSERT_NONNULL(test.sync());
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({});
  KJ_ASSERT(!syncWithoutWrites.poll(test.ws));
  KJ_ASSERT(!syncAfterPut.poll(test.ws));

  fulfiller2Ms->fulfill();
  KJ_ASSERT(syncWithoutWrites.poll(test.ws));
  KJ_ASSERT(syncAfterPut.poll(test.ws));
  syncWithoutWrites.wait(test.ws);
  syncAfterPut.wait(test.ws);
}

KJ_TEST("sync() waits for a move-later alarm request after an alarm handler requests it again") {
  ActorSqliteTest test;

  test.setAlarm(oneMs);
  test.pollAndExpectCalls({"scheduleRun(1ms)"})[0]->fulfill();
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({});

  test.setAlarm(twoMs);
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  auto fulfiller2Ms = kj::mv(test.pollAndExpectCalls({"scheduleRun(2ms)"})[0]);

  // The 1ms alarm runs while the 2ms request is in flight, so its handler is canceled once a second
  // request for the 2ms alarm finishes. That request finishes first, since the mock scheduler
  // doesn't wait for the one in flight.
  auto armResult = test.actor.armAlarmHandler(oneMs, nullptr, testCurrentTime);
  KJ_ASSERT(armResult.is<ActorSqlite::CancelAlarmHandler>());
  auto& cancelResult = armResult.get<ActorSqlite::CancelAlarmHandler>();
  auto syncPromise = KJ_ASSERT_NONNULL(test.sync());
  test.pollAndExpectCalls({"scheduleRun(2ms)"})[0]->fulfill();
  KJ_ASSERT(cancelResult.waitBeforeCancel.poll(test.ws));
  KJ_ASSERT(!syncPromise.poll(test.ws));

  fulfiller2Ms->fulfill();
  KJ_ASSERT(syncPromise.poll(test.ws));
  syncPromise.wait(test.ws);
  test.pollAndExpectCalls({});
}

KJ_TEST("sync() waits when armAlarmHandler() takes over a coalesced move-later alarm") {
  ActorSqliteTest test;

  test.setAlarm(oneMs);
  test.pollAndExpectCalls({"scheduleRun(1ms)"})[0]->fulfill();
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({});

  test.setAlarm(twoMs);
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  auto fulfiller2Ms = kj::mv(test.pollAndExpectCalls({"scheduleRun(2ms)"})[0]);

  // While 2ms is in flight, 3ms is left for later.
  test.setAlarm(threeMs);
  auto syncBeforeArm = KJ_ASSERT_NONNULL(test.sync());
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({});
  KJ_ASSERT(!syncBeforeArm.poll(test.ws));

  // The stale 1ms alarm runs, taking over the coalesced 3ms request.
  auto armResult = test.actor.armAlarmHandler(oneMs, nullptr, testCurrentTime);
  KJ_ASSERT(armResult.is<ActorSqlite::CancelAlarmHandler>());
  auto& cancelResult = armResult.get<ActorSqlite::CancelAlarmHandler>();
  auto fulfiller3Ms = kj::mv(test.pollAndExpectCalls({"scheduleRun(3ms)"})[0]);
  auto syncAfterArm = KJ_ASSERT_NONNULL(test.sync());

  // Finishing 2ms clears alarmLaterIsInFlight, but both sync() calls must still wait for 3ms.
  fulfiller2Ms->fulfill();
  test.pollAndExpectCalls({});
  KJ_ASSERT(!syncBeforeArm.poll(test.ws));
  KJ_ASSERT(!syncAfterArm.poll(test.ws));
  KJ_ASSERT(!cancelResult.waitBeforeCancel.poll(test.ws));

  // Once 3ms finishes, both sync() calls resolve.
  fulfiller3Ms->fulfill();
  KJ_ASSERT(cancelResult.waitBeforeCancel.poll(test.ws));
  KJ_ASSERT(syncBeforeArm.poll(test.ws));
  KJ_ASSERT(syncAfterArm.poll(test.ws));
  syncBeforeArm.wait(test.ws);
  syncAfterArm.wait(test.ws);
  test.pollAndExpectCalls({});
}

KJ_TEST("sync() doesn't wait for alarms after a coalesced one that armAlarmHandler() requested") {
  ActorSqliteTest test;

  test.setAlarm(oneMs);
  test.pollAndExpectCalls({"scheduleRun(1ms)"})[0]->fulfill();
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({});

  // While 2ms is in flight, 3ms is left for later. The stale 1ms alarm runs, and requests 3ms.
  test.setAlarm(twoMs);
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  auto fulfiller2Ms = kj::mv(test.pollAndExpectCalls({"scheduleRun(2ms)"})[0]);
  test.setAlarm(threeMs);
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({});
  auto armResult = test.actor.armAlarmHandler(oneMs, nullptr, testCurrentTime);
  KJ_ASSERT(armResult.is<ActorSqlite::CancelAlarmHandler>());
  auto fulfiller3Ms = kj::mv(test.pollAndExpectCalls({"scheduleRun(3ms)"})[0]);

  auto syncPromise = KJ_ASSERT_NONNULL(test.sync());
  KJ_ASSERT(!syncPromise.poll(test.ws));

  // This commit comes after sync(). Its request starts once 2ms has finished.
  test.setAlarm(fourMs);
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({});
  fulfiller2Ms->fulfill();
  auto fulfiller4Ms = kj::mv(test.pollAndExpectCalls({"scheduleRun(4ms)"})[0]);
  KJ_ASSERT(!syncPromise.poll(test.ws));

  // The scheduler has 3ms, which is all that sync() is about, while 4ms is still in flight.
  fulfiller3Ms->fulfill();
  KJ_ASSERT(syncPromise.poll(test.ws));
  syncPromise.wait(test.ws);

  fulfiller4Ms->fulfill();
}

KJ_TEST("sync() waits for a coalesced move-later alarm request, but not for later ones") {
  ActorSqliteTest test;

  test.setAlarm(oneMs);
  test.pollAndExpectCalls({"scheduleRun(1ms)"})[0]->fulfill();
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({});

  test.setAlarm(twoMs);
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  auto fulfiller2Ms = kj::mv(test.pollAndExpectCalls({"scheduleRun(2ms)"})[0]);

  // While the 2ms request is in flight, the 3ms commit leaves its time for the next request.
  test.setAlarm(threeMs);
  auto syncPromise = KJ_ASSERT_NONNULL(test.sync());
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({});
  KJ_ASSERT(!syncPromise.poll(test.ws));

  fulfiller2Ms->fulfill();
  auto fulfiller3Ms = kj::mv(test.pollAndExpectCalls({"scheduleRun(3ms)"})[0]);
  KJ_ASSERT(!syncPromise.poll(test.ws));

  // A commit after sync() leaves its time for the request after the 3ms one, which sync() doesn't
  // wait for.
  test.setAlarm(fourMs);
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({});
  KJ_ASSERT(!syncPromise.poll(test.ws));

  fulfiller3Ms->fulfill();
  auto fulfiller4Ms = kj::mv(test.pollAndExpectCalls({"scheduleRun(4ms)"})[0]);
  KJ_ASSERT(syncPromise.poll(test.ws));
  syncPromise.wait(test.ws);

  fulfiller4Ms->fulfill();
}

KJ_TEST(
    "sync() stops waiting for a move-later alarm request that a commit moving it earlier drops") {
  ActorSqliteTest test;

  test.setAlarm(oneMs);
  test.pollAndExpectCalls({"scheduleRun(1ms)"})[0]->fulfill();
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({});

  test.setAlarm(fiveMs);
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  auto fulfiller5Ms = kj::mv(test.pollAndExpectCalls({"scheduleRun(5ms)"})[0]);

  // The 10ms commit leaves its time for the request after the 5ms one.
  test.setAlarm(tenMs);
  auto syncPromise = KJ_ASSERT_NONNULL(test.sync());
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({});
  KJ_ASSERT(!syncPromise.poll(test.ws));

  // Moving the alarm earlier drops the 10ms time; the 2ms commit requests its own alarm first.
  test.setAlarm(twoMs);
  auto fulfiller2Ms = kj::mv(test.pollAndExpectCalls({"scheduleRun(2ms)"})[0]);
  KJ_ASSERT(!syncPromise.poll(test.ws));

  fulfiller5Ms->fulfill();
  KJ_ASSERT(syncPromise.poll(test.ws));
  syncPromise.wait(test.ws);

  fulfiller2Ms->fulfill();
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({});
  KJ_ASSERT(expectSync(test.getAlarm()) == twoMs);
}

KJ_TEST("sync() doesn't fail when the alarm scheduler fails to get an alarm moved later") {
  ActorSqliteTest test;

  test.setAlarm(oneMs);
  test.pollAndExpectCalls({"scheduleRun(1ms)"})[0]->fulfill();
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({});

  test.setAlarm(twoMs);
  auto syncPromise = KJ_ASSERT_NONNULL(test.sync());
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({"scheduleRun(2ms)"})[0]->reject(
      KJ_EXCEPTION(FAILED, "a_rejected_scheduleRun"));
  KJ_ASSERT(syncPromise.poll(test.ws));
  syncPromise.wait(test.ws);
}

KJ_TEST("sync() doesn't hang when the alarm scheduler throws on a move-later alarm request") {
  ActorSqliteTest test;

  test.setAlarm(oneMs);
  test.pollAndExpectCalls({"scheduleRun(1ms)"})[0]->fulfill();
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({});

  test.setAlarm(twoMs);
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  auto fulfiller2Ms = kj::mv(test.pollAndExpectCalls({"scheduleRun(2ms)"})[0]);

  // The 3ms commit leaves its time for the request after the 2ms one, which throws synchronously.
  test.setAlarm(threeMs);
  auto syncPromise = KJ_ASSERT_NONNULL(test.sync());
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({});
  test.scheduleRunHandler = [](kj::Maybe<kj::Date>) -> kj::Promise<void> {
    kj::throwException(KJ_EXCEPTION(FAILED, "a_sync_fail"));
  };
  fulfiller2Ms->fulfill();
  KJ_ASSERT(syncPromise.poll(test.ws));
  syncPromise.wait(test.ws);

  // The next commit that moves the alarm later requests it, rather than leaving it pending behind
  // the request that threw.
  test.scheduleRunHandler = kj::none;
  test.setAlarm(fourMs);
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({"scheduleRun(4ms)"})[0]->fulfill();
  test.pollAndExpectCalls({});
}

KJ_TEST("allowUnconfirmed setAlarm does not block output gate") {
  ActorSqliteTest test;

  // Gate is currently not blocked.
  KJ_ASSERT(test.gate.wait(nullptr).poll(test.ws));

  // Do an unconfirmed setAlarm
  test.setAlarm(oneMs, {.allowUnconfirmed = true});

  // Gate still isn't blocked, because we set `allowUnconfirmed`.
  KJ_ASSERT(test.gate.wait(nullptr).poll(test.ws));

  // Complete the transaction - alarm scheduling happens before commit
  test.pollAndExpectCalls({"scheduleRun(1ms)"})[0]->fulfill();
  test.pollAndExpectCalls({"commit"})[0]->fulfill();

  // Gate should still not be blocked after commit completes
  KJ_ASSERT(test.gate.wait(nullptr).poll(test.ws));

  // Verify alarm was set
  KJ_ASSERT(expectSync(test.getAlarm()) == oneMs);
}

KJ_TEST("confirmed setAlarm blocks output gate") {
  ActorSqliteTest test;

  // Gate is currently not blocked.
  KJ_ASSERT(test.gate.wait(nullptr).poll(test.ws));

  // Do a confirmed setAlarm (default behavior)
  test.setAlarm(oneMs, {.allowUnconfirmed = false});

  // Gate should be blocked after scheduling starts
  test.pollAndExpectCalls({"scheduleRun(1ms)"})[0]->fulfill();
  KJ_ASSERT(!test.gate.wait(nullptr).poll(test.ws));

  // Complete the transaction.
  test.pollAndExpectCalls({"commit"})[0]->fulfill();

  // Gate should unblock after commit completes
  KJ_ASSERT(test.gate.wait(nullptr).poll(test.ws));

  // Verify alarm was set
  KJ_ASSERT(expectSync(test.getAlarm()) == oneMs);
}

KJ_TEST("allowUnconfirmed setAlarm then confirmed put uses output gate") {
  ActorSqliteTest test;

  // Gate is currently not blocked.
  KJ_ASSERT(test.gate.wait(nullptr).poll(test.ws));

  // Do an unconfirmed setAlarm followed by a confirmed put in the same transaction batch
  test.setAlarm(oneMs, {.allowUnconfirmed = true});
  test.put("foo", "bar", {.allowUnconfirmed = false});

  // Since any write in the batch needs confirmation, the entire batch should use output gate
  test.pollAndExpectCalls({"scheduleRun(1ms)"})[0]->fulfill();
  KJ_ASSERT(!test.gate.wait(nullptr).poll(test.ws));

  // Complete the transaction.
  test.pollAndExpectCalls({"commit"})[0]->fulfill();

  // Gate should unblock after commit completes
  KJ_ASSERT(test.gate.wait(nullptr).poll(test.ws));

  // Both operations should be committed
  KJ_ASSERT(expectSync(test.getAlarm()) == oneMs);
  KJ_ASSERT(KJ_ASSERT_NONNULL(expectSync(test.get("foo"))) == "bar"_kj.asBytes());
}

KJ_TEST("allowUnconfirmed setAlarm with storage ops") {
  ActorSqliteTest test;

  // Gate is currently not blocked.
  KJ_ASSERT(test.gate.wait(nullptr).poll(test.ws));

  // Do unconfirmed setAlarm with unconfirmed storage writes
  test.setAlarm(oneMs, {.allowUnconfirmed = true});
  test.put("foo", "bar", {.allowUnconfirmed = true});

  // Gate still isn't blocked since both operations are unconfirmed
  KJ_ASSERT(test.gate.wait(nullptr).poll(test.ws));

  // Complete the transaction
  test.pollAndExpectCalls({"scheduleRun(1ms)"})[0]->fulfill();
  test.pollAndExpectCalls({"commit"})[0]->fulfill();

  // Gate should still not be blocked
  KJ_ASSERT(test.gate.wait(nullptr).poll(test.ws));

  // Verify both alarm and storage writes committed
  KJ_ASSERT(expectSync(test.getAlarm()) == oneMs);
  KJ_ASSERT(KJ_ASSERT_NONNULL(expectSync(test.get("foo"))) == "bar"_kj.asBytes());
}

KJ_TEST("allowUnconfirmed setAlarm updating existing alarm") {
  ActorSqliteTest test;

  // Initialize alarm state to 2ms.
  test.setAlarm(twoMs);
  test.pollAndExpectCalls({"scheduleRun(2ms)"})[0]->fulfill();
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({});
  KJ_ASSERT(expectSync(test.getAlarm()) == twoMs);

  // Gate should be unblocked after setup
  KJ_ASSERT(test.gate.wait(nullptr).poll(test.ws));

  // Update alarm to earlier time with allowUnconfirmed
  test.setAlarm(oneMs, {.allowUnconfirmed = true});

  // Gate still isn't blocked
  KJ_ASSERT(test.gate.wait(nullptr).poll(test.ws));

  // Complete the transaction - when moving alarm earlier, schedule happens first
  test.pollAndExpectCalls({"scheduleRun(1ms)"})[0]->fulfill();
  test.pollAndExpectCalls({"commit"})[0]->fulfill();

  // Gate should still not be blocked
  KJ_ASSERT(test.gate.wait(nullptr).poll(test.ws));

  // Verify alarm was updated
  KJ_ASSERT(expectSync(test.getAlarm()) == oneMs);
}

KJ_TEST("allowUnconfirmed setAlarm to later time") {
  ActorSqliteTest test;

  // Initialize alarm state to 1ms.
  test.setAlarm(oneMs);
  test.pollAndExpectCalls({"scheduleRun(1ms)"})[0]->fulfill();
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({});
  KJ_ASSERT(expectSync(test.getAlarm()) == oneMs);

  // Gate should be unblocked after setup
  KJ_ASSERT(test.gate.wait(nullptr).poll(test.ws));

  // Update alarm to later time with allowUnconfirmed
  test.setAlarm(twoMs, {.allowUnconfirmed = true});

  // Gate still isn't blocked
  KJ_ASSERT(test.gate.wait(nullptr).poll(test.ws));

  // Complete the transaction - when moving alarm later, commit happens first
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({"scheduleRun(2ms)"})[0]->fulfill();

  // Gate should still not be blocked
  KJ_ASSERT(test.gate.wait(nullptr).poll(test.ws));

  // Verify alarm was updated
  KJ_ASSERT(expectSync(test.getAlarm()) == twoMs);
}

KJ_TEST("allowUnconfirmed setAlarm to clear alarm") {
  ActorSqliteTest test;

  // Initialize alarm state to 1ms.
  test.setAlarm(oneMs);
  test.pollAndExpectCalls({"scheduleRun(1ms)"})[0]->fulfill();
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({});
  KJ_ASSERT(expectSync(test.getAlarm()) == oneMs);

  // Gate should be unblocked after setup
  KJ_ASSERT(test.gate.wait(nullptr).poll(test.ws));

  // Clear alarm with allowUnconfirmed
  test.setAlarm(kj::none, {.allowUnconfirmed = true});

  // Gate still isn't blocked
  KJ_ASSERT(test.gate.wait(nullptr).poll(test.ws));

  // Complete the transaction
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({"scheduleRun(none)"})[0]->fulfill();

  // Gate should still not be blocked
  KJ_ASSERT(test.gate.wait(nullptr).poll(test.ws));

  // Verify alarm was cleared
  KJ_ASSERT(expectSync(test.getAlarm()) == kj::none);
}

KJ_TEST("unconfirmed setAlarm failure still breaks output gate") {
  ActorSqliteTest test({.monitorOutputGate = false});

  auto promise = test.gate.onBroken();

  // Do an unconfirmed setAlarm
  test.setAlarm(oneMs, {.allowUnconfirmed = true});

  // The output gate is not applied initially.
  KJ_ASSERT(test.gate.wait(nullptr).poll(test.ws));
  KJ_ASSERT(!promise.poll(test.ws));

  // Fulfill scheduleRun but reject the commit to simulate failure
  test.pollAndExpectCalls({"scheduleRun(1ms)"})[0]->fulfill();
  test.pollAndExpectCalls({"commit"})[0]->reject(KJ_EXCEPTION(FAILED, "alarm commit failed"));

  // Gate should be broken due to commit failure
  KJ_EXPECT_THROW_MESSAGE("alarm commit failed", promise.wait(test.ws));
}

KJ_TEST("sync() throws after critical error in explicit transaction") {
  ActorSqliteTest test({.monitorOutputGate = false});
  auto heapLimit = [&]() {
    auto row = test.db.run("PRAGMA hard_heap_limit");
    return row.getInt(0);
  }();
  KJ_DBG(heapLimit);
  KJ_DEFER(sqlite3_hard_heap_limit64(heapLimit););

  // Start an explicit transaction
  auto txn = test.startTransaction();

  // Do a write within the transaction
  txn->put(kj::str("foo"), kj::heapArray("bar"_kj.asBytes()), {}, nullptr);

  // Trigger a critical error using SQLITE_NOMEM by setting a very low heap limit
  // and then trying to insert a large value.
  try {
    // Set SQLite's memory limit very low to trigger SQLITE_NOMEM
    test.db.run("PRAGMA hard_heap_limit=8192");  // 8KB limit

    // Create data that will exceed the memory limit
    auto largeData = kj::heapArray<byte>(50000, 'X');  // 50KB

    // This should trigger SQLITE_NOMEM, causing SQLite to auto-rollback the transaction,
    // which will trigger the critical error handler.
    //
    // We have to copy it again in order to convert to a Array<const byte> from an Array<byte>.
    txn->put(kj::str("large_key"), kj::heapArray<const byte>(largeData.asBytes()), /*options=*/{},
        nullptr);
    KJ_FAIL_ASSERT("Query should have failed with SQLITE_NOMEM");
  } catch (kj::Exception& e) {
    // Expected: out of memory error. We catch and ignore this to continue the test.
    KJ_ASSERT(!e.getDescription().contains("SENTRY_DO"));
    auto sentryTag = KJ_ASSERT_NONNULL(e.getDetail(SENTRY_TAG_DETAIL_ID));
    KJ_ASSERT(sentryTag.asChars() == "SENTRY_DO"_kj);
    KJ_ASSERT(e.getDescription().contains("out of memory"));
  }

  // sync() should also throw an exception because the storage is now broken
  auto syncResult = test.sync();
  KJ_ASSERT(syncResult != kj::none);
  auto syncPromise = kj::mv(KJ_ASSERT_NONNULL(syncResult));
  KJ_EXPECT_THROW_MESSAGE("broken", syncPromise.wait(test.ws));

  // The transaction is now in a broken state due to the critical error.
  // Attempting to commit should fail.
  KJ_EXPECT_THROW_MESSAGE("broken", txn->commit());
}

KJ_TEST("allowUnconfirmed put in explicit transaction does not block output gate") {
  ActorSqliteTest test;

  // Gate is currently not blocked.
  KJ_ASSERT(test.gate.wait(nullptr).poll(test.ws));

  // Start an explicit transaction
  auto txn = test.startTransaction();

  // Do an unconfirmed put within the transaction
  txn->put(kj::str("foo"), kj::heapArray("bar"_kj.asBytes()), {.allowUnconfirmed = true}, nullptr);

  // Gate still isn't blocked during the transaction, because we set `allowUnconfirmed`.
  KJ_ASSERT(test.gate.wait(nullptr).poll(test.ws));

  // Commit the transaction
  txn->commit();

  // Gate should still not be blocked during commit because all writes were unconfirmed
  KJ_ASSERT(test.gate.wait(nullptr).poll(test.ws));

  // Complete the commit
  test.pollAndExpectCalls({"commit"})[0]->fulfill();

  // Gate should still not be blocked after commit completes
  KJ_ASSERT(test.gate.wait(nullptr).poll(test.ws));

  // Verify data was written
  KJ_ASSERT(KJ_ASSERT_NONNULL(expectSync(test.get("foo"))) == "bar"_kj.asBytes());
}

KJ_TEST("confirmed put in explicit transaction blocks output gate on commit") {
  ActorSqliteTest test;

  // Gate is currently not blocked.
  KJ_ASSERT(test.gate.wait(nullptr).poll(test.ws));

  // Start an explicit transaction
  auto txn = test.startTransaction();

  // Do a confirmed put (default behavior)
  txn->put(kj::str("foo"), kj::heapArray("bar"_kj.asBytes()), {.allowUnconfirmed = false}, nullptr);

  // Gate should still not be blocked during the transaction - explicit txns only lock on commit
  KJ_ASSERT(test.gate.wait(nullptr).poll(test.ws));

  // Commit the transaction
  txn->commit();

  // Now the gate should be blocked because we're committing a confirmed write
  KJ_ASSERT(!test.gate.wait(nullptr).poll(test.ws));

  // Complete the commit
  test.pollAndExpectCalls({"commit"})[0]->fulfill();

  // Gate should unblock after commit completes
  KJ_ASSERT(test.gate.wait(nullptr).poll(test.ws));

  // Verify data was written
  KJ_ASSERT(KJ_ASSERT_NONNULL(expectSync(test.get("foo"))) == "bar"_kj.asBytes());
}

KJ_TEST("scheduleCommit() in explicit transaction blocks output gate on commit") {
  ActorSqliteTest test;

  auto txn = test.startTransaction();

  // The promise doesn't wait for the transaction, which may itself be waiting for the promise.
  test.actor.scheduleCommit(nullptr).wait(test.ws);
  test.pollAndExpectCalls({});
  KJ_ASSERT(test.gate.wait(nullptr).poll(test.ws));

  txn->commit();
  KJ_ASSERT(!test.gate.wait(nullptr).poll(test.ws));

  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  KJ_ASSERT(test.gate.wait(nullptr).poll(test.ws));
}

KJ_TEST("scheduleCommit() in explicit transaction commits after the transaction rolls back") {
  ActorSqliteTest test;

  {
    auto txn = test.startTransaction();
    test.actor.scheduleCommit(nullptr).wait(test.ws);
    txn->rollback().wait(test.ws);

    // The transaction is still open, so nothing can commit yet.
    test.pollAndExpectCalls({});
    KJ_ASSERT(test.gate.wait(nullptr).poll(test.ws));
  }

  // Rolling back the database doesn't undo what the embedder asked to commit.
  KJ_ASSERT(!test.gate.wait(nullptr).poll(test.ws));
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  KJ_ASSERT(test.gate.wait(nullptr).poll(test.ws));

  // The request doesn't outlive the transaction.
  {
    auto txn = test.startTransaction();
    txn->rollback().wait(test.ws);
  }
  test.pollAndExpectCalls({});
  KJ_ASSERT(test.gate.wait(nullptr).poll(test.ws));
}

KJ_TEST("scheduleCommit() in explicit transaction commits after the transaction is dropped") {
  ActorSqliteTest test;

  {
    auto txn = test.startTransaction();
    test.actor.scheduleCommit(nullptr).wait(test.ws);
  }

  KJ_ASSERT(!test.gate.wait(nullptr).poll(test.ws));
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  KJ_ASSERT(test.gate.wait(nullptr).poll(test.ws));
}

KJ_TEST("scheduleCommit() in explicit transaction breaks output gate if the actor breaks") {
  // shutdown() itself leaves the output gate alone. The commit that scheduleCommit() accepted
  // can no longer happen, so the gate breaks once the transaction is gone.

  // The transaction is dropped.
  {
    ActorSqliteTest test({.monitorOutputGate = false});
    auto broken = test.gate.onBroken();

    {
      auto txn = test.startTransaction();
      test.actor.scheduleCommit(nullptr).wait(test.ws);
      test.actor.shutdown(kj::none);
      KJ_ASSERT(!broken.poll(test.ws));
    }
    KJ_EXPECT_THROW_MESSAGE(ActorCache::SHUTDOWN_ERROR_MESSAGE, broken.wait(test.ws));
    test.pollAndExpectCalls({});
  }

  // The transaction tries to commit.
  {
    ActorSqliteTest test({.monitorOutputGate = false});
    auto broken = test.gate.onBroken();

    {
      auto txn = test.startTransaction();
      test.actor.scheduleCommit(nullptr).wait(test.ws);
      test.actor.shutdown(kj::none);
      KJ_EXPECT_THROW_MESSAGE(ActorCache::SHUTDOWN_ERROR_MESSAGE, txn->commit());
      KJ_ASSERT(!broken.poll(test.ws));
    }
    KJ_EXPECT_THROW_MESSAGE(ActorCache::SHUTDOWN_ERROR_MESSAGE, broken.wait(test.ws));
    test.pollAndExpectCalls({});
  }

  // A transaction in which scheduleCommit() wasn't called leaves the gate alone.
  {
    ActorSqliteTest test;
    {
      auto txn = test.startTransaction();
      test.actor.shutdown(kj::none);
    }
    test.pollAndExpectCalls({});
    KJ_ASSERT(test.gate.wait(nullptr).poll(test.ws));
  }
}

KJ_TEST("scheduleCommit() after an explicit transaction's commit commits again") {
  ActorSqliteTest test;

  {
    auto txn = test.startTransaction();
    txn->put(kj::str("foo"), kj::heapArray("bar"_kj.asBytes()), {}, nullptr);
    txn->commit();
    auto txnCommit = kj::mv(test.pollAndExpectCalls({"commit"})[0]);

    // The transaction is still open, though its commit has started and can't cover this.
    test.actor.scheduleCommit(nullptr).wait(test.ws);
    txnCommit->fulfill();
    test.pollAndExpectCalls({});
    KJ_ASSERT(test.gate.wait(nullptr).poll(test.ws));
  }

  KJ_ASSERT(!test.gate.wait(nullptr).poll(test.ws));
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  KJ_ASSERT(test.gate.wait(nullptr).poll(test.ws));
}

KJ_TEST("scheduleCommit() in a nested transaction commits after the outer one rolls back") {
  ActorSqliteTest test;

  {
    auto txn = test.startTransaction();
    {
      auto nested = test.startTransaction();
      test.actor.scheduleCommit(nullptr).wait(test.ws);
      nested->commit();
    }
    txn->rollback().wait(test.ws);
    test.pollAndExpectCalls({});
  }

  KJ_ASSERT(!test.gate.wait(nullptr).poll(test.ws));
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  KJ_ASSERT(test.gate.wait(nullptr).poll(test.ws));
}

KJ_TEST("scheduleCommit() in a nested transaction that rolls back blocks output gate on commit") {
  ActorSqliteTest test;

  auto txn = test.startTransaction();
  {
    auto nested = test.startTransaction();
    test.actor.scheduleCommit(nullptr).wait(test.ws);
    nested->rollback().wait(test.ws);
  }
  test.pollAndExpectCalls({});
  KJ_ASSERT(test.gate.wait(nullptr).poll(test.ws));

  txn->commit();
  KJ_ASSERT(!test.gate.wait(nullptr).poll(test.ws));

  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  KJ_ASSERT(test.gate.wait(nullptr).poll(test.ws));
}

KJ_TEST("mixed confirmed and unconfirmed puts in explicit transaction use output gate") {
  ActorSqliteTest test;

  // Gate is currently not blocked.
  KJ_ASSERT(test.gate.wait(nullptr).poll(test.ws));

  // Start an explicit transaction
  auto txn = test.startTransaction();

  // Do an unconfirmed put followed by a confirmed put
  txn->put(kj::str("foo"), kj::heapArray("bar"_kj.asBytes()), {.allowUnconfirmed = true}, nullptr);
  txn->put(
      kj::str("baz"), kj::heapArray("quux"_kj.asBytes()), {.allowUnconfirmed = false}, nullptr);

  // Gate should still not be blocked during the transaction
  KJ_ASSERT(test.gate.wait(nullptr).poll(test.ws));

  // Commit the transaction
  txn->commit();

  // Since any write in the transaction needs confirmation, commit should use output gate
  KJ_ASSERT(!test.gate.wait(nullptr).poll(test.ws));

  // Complete the commit
  test.pollAndExpectCalls({"commit"})[0]->fulfill();

  // Gate should unblock after commit completes
  KJ_ASSERT(test.gate.wait(nullptr).poll(test.ws));

  // Both writes should be committed
  KJ_ASSERT(KJ_ASSERT_NONNULL(expectSync(test.get("foo"))) == "bar"_kj.asBytes());
  KJ_ASSERT(KJ_ASSERT_NONNULL(expectSync(test.get("baz"))) == "quux"_kj.asBytes());
}

KJ_TEST("allowUnconfirmed delete in explicit transaction does not block output gate") {
  ActorSqliteTest test;

  // First set up some data
  test.put("foo", "bar");
  test.pollAndExpectCalls({"commit"})[0]->fulfill();

  // Gate should be unblocked after setup
  KJ_ASSERT(test.gate.wait(nullptr).poll(test.ws));

  // Start an explicit transaction
  auto txn = test.startTransaction();

  // Perform an unconfirmed delete
  expectSync(txn->delete_(kj::str("foo"), {.allowUnconfirmed = true}, nullptr));

  // Gate still isn't blocked during the transaction
  KJ_ASSERT(test.gate.wait(nullptr).poll(test.ws));

  // Commit the transaction
  txn->commit();

  // Gate should still not be blocked during commit because the delete was unconfirmed
  KJ_ASSERT(test.gate.wait(nullptr).poll(test.ws));

  // Complete the commit
  test.pollAndExpectCalls({"commit"})[0]->fulfill();

  // Gate should still not be blocked after commit completes
  KJ_ASSERT(test.gate.wait(nullptr).poll(test.ws));

  // Verify data was deleted
  KJ_ASSERT(expectSync(test.get("foo")) == kj::none);
}

KJ_TEST("allowUnconfirmed putMultiple in explicit transaction does not block output gate") {
  ActorSqliteTest test;

  // Gate is currently not blocked.
  KJ_ASSERT(test.gate.wait(nullptr).poll(test.ws));

  // Start an explicit transaction
  auto txn = test.startTransaction();

  // Do an unconfirmed putMultiple
  auto pairs = kj::heapArrayBuilder<ActorCacheOps::KeyValuePair>(2);
  pairs.add(ActorCacheOps::KeyValuePair{kj::str("foo"), kj::heapArray("bar"_kj.asBytes())});
  pairs.add(ActorCacheOps::KeyValuePair{kj::str("baz"), kj::heapArray("quux"_kj.asBytes())});
  txn->put(pairs.finish(), {.allowUnconfirmed = true}, nullptr);

  // Gate still isn't blocked during the transaction
  KJ_ASSERT(test.gate.wait(nullptr).poll(test.ws));

  // Commit the transaction
  txn->commit();

  // Gate should still not be blocked during commit
  KJ_ASSERT(test.gate.wait(nullptr).poll(test.ws));

  // Complete the commit
  test.pollAndExpectCalls({"commit"})[0]->fulfill();

  // Gate should still not be blocked after commit completes
  KJ_ASSERT(test.gate.wait(nullptr).poll(test.ws));

  // Verify data was written
  KJ_ASSERT(KJ_ASSERT_NONNULL(expectSync(test.get("foo"))) == "bar"_kj.asBytes());
  KJ_ASSERT(KJ_ASSERT_NONNULL(expectSync(test.get("baz"))) == "quux"_kj.asBytes());
}

KJ_TEST("allowUnconfirmed deleteMultiple in explicit transaction does not block output gate") {
  ActorSqliteTest test;

  // First set up some data
  test.put("foo", "bar");
  test.put("baz", "quux");
  test.pollAndExpectCalls({"commit"})[0]->fulfill();

  // Gate should be unblocked after setup
  KJ_ASSERT(test.gate.wait(nullptr).poll(test.ws));

  // Start an explicit transaction
  auto txn = test.startTransaction();

  // Perform an unconfirmed deleteMultiple
  auto keys = kj::heapArrayBuilder<ActorCacheOps::Key>(2);
  keys.add(kj::str("foo"));
  keys.add(kj::str("baz"));
  expectSync(txn->delete_(keys.finish(), {.allowUnconfirmed = true}, nullptr));

  // Gate still isn't blocked during the transaction
  KJ_ASSERT(test.gate.wait(nullptr).poll(test.ws));

  // Commit the transaction
  txn->commit();

  // Gate should still not be blocked during commit
  KJ_ASSERT(test.gate.wait(nullptr).poll(test.ws));

  // Complete the commit
  test.pollAndExpectCalls({"commit"})[0]->fulfill();

  // Gate should still not be blocked after commit completes
  KJ_ASSERT(test.gate.wait(nullptr).poll(test.ws));

  // Verify data was deleted
  KJ_ASSERT(expectSync(test.get("foo")) == kj::none);
  KJ_ASSERT(expectSync(test.get("baz")) == kj::none);
}

KJ_TEST("allowUnconfirmed setAlarm in explicit transaction does not block output gate") {
  ActorSqliteTest test;

  // Gate is currently not blocked.
  KJ_ASSERT(test.gate.wait(nullptr).poll(test.ws));

  // Start an explicit transaction
  auto txn = test.startTransaction();

  // Set an alarm with allowUnconfirmed
  txn->setAlarm(oneMs, {.allowUnconfirmed = true}, nullptr);

  // Gate still isn't blocked during the transaction
  KJ_ASSERT(test.gate.wait(nullptr).poll(test.ws));

  // Commit the transaction
  txn->commit();

  // Gate should still not be blocked during commit
  KJ_ASSERT(test.gate.wait(nullptr).poll(test.ws));

  // Complete the scheduleRun and commit
  test.pollAndExpectCalls({"scheduleRun(1ms)"})[0]->fulfill();
  test.pollAndExpectCalls({"commit"})[0]->fulfill();

  // Gate should still not be blocked after commit completes
  KJ_ASSERT(test.gate.wait(nullptr).poll(test.ws));

  // Verify alarm was set
  KJ_ASSERT(KJ_ASSERT_NONNULL(expectSync(test.getAlarm())) == oneMs);
}

KJ_TEST("nested transaction: unconfirmed child commit does not block output gate") {
  ActorSqliteTest test;

  // Gate is currently not blocked.
  KJ_ASSERT(test.gate.wait(nullptr).poll(test.ws));

  // Start a parent transaction
  auto parentTxn = test.startTransaction();

  // Do an unconfirmed put in the parent
  parentTxn->put(
      kj::str("parent"), kj::heapArray("data"_kj.asBytes()), {.allowUnconfirmed = true}, nullptr);

  {
    // Start a nested child transaction
    auto childTxn = test.startTransaction();

    // Do an unconfirmed put in the child
    childTxn->put(
        kj::str("child"), kj::heapArray("data"_kj.asBytes()), {.allowUnconfirmed = true}, nullptr);

    // Gate still isn't blocked
    KJ_ASSERT(test.gate.wait(nullptr).poll(test.ws));

    // Commit the child transaction
    childTxn->commit();
  }

  // Gate should still not be blocked after child commit
  KJ_ASSERT(test.gate.wait(nullptr).poll(test.ws));

  // Commit the parent transaction
  parentTxn->commit();

  // Gate should still not be blocked during parent commit because all writes were unconfirmed
  KJ_ASSERT(test.gate.wait(nullptr).poll(test.ws));

  // Complete the commit
  test.pollAndExpectCalls({"commit"})[0]->fulfill();

  // Gate should still not be blocked after commit completes
  KJ_ASSERT(test.gate.wait(nullptr).poll(test.ws));

  // Verify both writes were committed
  KJ_ASSERT(KJ_ASSERT_NONNULL(expectSync(test.get("parent"))) == "data"_kj.asBytes());
  KJ_ASSERT(KJ_ASSERT_NONNULL(expectSync(test.get("child"))) == "data"_kj.asBytes());
}

KJ_TEST("nested transaction: confirmed child propagates to parent commit") {
  ActorSqliteTest test;

  // Gate is currently not blocked.
  KJ_ASSERT(test.gate.wait(nullptr).poll(test.ws));

  // Start a parent transaction with unconfirmed write
  auto parentTxn = test.startTransaction();
  parentTxn->put(
      kj::str("parent"), kj::heapArray("data"_kj.asBytes()), {.allowUnconfirmed = true}, nullptr);

  {
    // Start a nested child transaction
    auto childTxn = test.startTransaction();

    // Do a confirmed put in the child
    childTxn->put(
        kj::str("child"), kj::heapArray("data"_kj.asBytes()), {.allowUnconfirmed = false}, nullptr);

    // Gate still isn't blocked during the transaction
    KJ_ASSERT(test.gate.wait(nullptr).poll(test.ws));

    // Commit the child transaction - this should propagate someWriteConfirmed to parent
    childTxn->commit();
  }

  // Gate should still not be blocked after child commit (no real commit yet)
  KJ_ASSERT(test.gate.wait(nullptr).poll(test.ws));

  // Commit the parent transaction
  parentTxn->commit();

  // Now the gate should be blocked because the child had a confirmed write
  KJ_ASSERT(!test.gate.wait(nullptr).poll(test.ws));

  // Complete the commit
  test.pollAndExpectCalls({"commit"})[0]->fulfill();

  // Gate should unblock after commit completes
  KJ_ASSERT(test.gate.wait(nullptr).poll(test.ws));

  // Verify both writes were committed
  KJ_ASSERT(KJ_ASSERT_NONNULL(expectSync(test.get("parent"))) == "data"_kj.asBytes());
  KJ_ASSERT(KJ_ASSERT_NONNULL(expectSync(test.get("child"))) == "data"_kj.asBytes());
}

KJ_TEST("nested transaction: confirmed parent with unconfirmed child blocks output gate") {
  ActorSqliteTest test;

  // Gate is currently not blocked.
  KJ_ASSERT(test.gate.wait(nullptr).poll(test.ws));

  // Start a parent transaction with confirmed write
  auto parentTxn = test.startTransaction();
  parentTxn->put(
      kj::str("parent"), kj::heapArray("data"_kj.asBytes()), {.allowUnconfirmed = false}, nullptr);

  {
    // Start a nested child transaction
    auto childTxn = test.startTransaction();

    // Do an unconfirmed put in the child
    childTxn->put(
        kj::str("child"), kj::heapArray("data"_kj.asBytes()), {.allowUnconfirmed = true}, nullptr);

    // Gate still isn't blocked during the transaction
    KJ_ASSERT(test.gate.wait(nullptr).poll(test.ws));

    // Commit the child transaction
    childTxn->commit();
  }

  // Gate should still not be blocked after child commit
  KJ_ASSERT(test.gate.wait(nullptr).poll(test.ws));

  // Commit the parent transaction
  parentTxn->commit();

  // Now the gate should be blocked because the parent had a confirmed write
  KJ_ASSERT(!test.gate.wait(nullptr).poll(test.ws));

  // Complete the commit
  test.pollAndExpectCalls({"commit"})[0]->fulfill();

  // Gate should unblock after commit completes
  KJ_ASSERT(test.gate.wait(nullptr).poll(test.ws));

  // Verify both writes were committed
  KJ_ASSERT(KJ_ASSERT_NONNULL(expectSync(test.get("parent"))) == "data"_kj.asBytes());
  KJ_ASSERT(KJ_ASSERT_NONNULL(expectSync(test.get("child"))) == "data"_kj.asBytes());
}

KJ_TEST("nested transaction: deeply nested confirmed write propagates to root") {
  ActorSqliteTest test;

  // Gate is currently not blocked.
  KJ_ASSERT(test.gate.wait(nullptr).poll(test.ws));

  // Start a parent transaction with unconfirmed write
  auto txn1 = test.startTransaction();
  txn1->put(
      kj::str("level1"), kj::heapArray("data"_kj.asBytes()), {.allowUnconfirmed = true}, nullptr);

  {
    // Start a second level nested transaction with unconfirmed write
    auto txn2 = test.startTransaction();
    txn2->put(
        kj::str("level2"), kj::heapArray("data"_kj.asBytes()), {.allowUnconfirmed = true}, nullptr);

    {
      // Start a third level nested transaction with confirmed write
      auto txn3 = test.startTransaction();
      txn3->put(kj::str("level3"), kj::heapArray("data"_kj.asBytes()), {.allowUnconfirmed = false},
          nullptr);

      // Gate still isn't blocked during the transaction
      KJ_ASSERT(test.gate.wait(nullptr).poll(test.ws));

      // Commit level 3 - should propagate someWriteConfirmed to level 2
      txn3->commit();
    }

    KJ_ASSERT(test.gate.wait(nullptr).poll(test.ws));

    // Commit level 2 - should propagate someWriteConfirmed to level 1
    txn2->commit();
  }

  KJ_ASSERT(test.gate.wait(nullptr).poll(test.ws));

  // Commit level 1 (root transaction)
  txn1->commit();

  // Now the gate should be blocked because level 3 had a confirmed write
  KJ_ASSERT(!test.gate.wait(nullptr).poll(test.ws));

  // Complete the commit
  test.pollAndExpectCalls({"commit"})[0]->fulfill();

  // Gate should unblock after commit completes
  KJ_ASSERT(test.gate.wait(nullptr).poll(test.ws));

  // Verify all writes were committed
  KJ_ASSERT(KJ_ASSERT_NONNULL(expectSync(test.get("level1"))) == "data"_kj.asBytes());
  KJ_ASSERT(KJ_ASSERT_NONNULL(expectSync(test.get("level2"))) == "data"_kj.asBytes());
  KJ_ASSERT(KJ_ASSERT_NONNULL(expectSync(test.get("level3"))) == "data"_kj.asBytes());
}

KJ_TEST("nested transaction: rollback resets someWriteConfirmed flag") {
  ActorSqliteTest test;

  // Gate is currently not blocked.
  KJ_ASSERT(test.gate.wait(nullptr).poll(test.ws));

  // Start a parent transaction with unconfirmed write
  auto parentTxn = test.startTransaction();
  parentTxn->put(
      kj::str("parent"), kj::heapArray("data"_kj.asBytes()), {.allowUnconfirmed = true}, nullptr);

  {
    // Start a nested child transaction
    auto childTxn = test.startTransaction();

    // Do a confirmed put in the child
    childTxn->put(
        kj::str("child"), kj::heapArray("data"_kj.asBytes()), {.allowUnconfirmed = false}, nullptr);

    // Gate still isn't blocked during the transaction
    KJ_ASSERT(test.gate.wait(nullptr).poll(test.ws));

    // Rollback the child transaction instead of committing
    childTxn->rollback().wait(test.ws);
  }

  // Gate should still not be blocked
  KJ_ASSERT(test.gate.wait(nullptr).poll(test.ws));

  // Commit the parent transaction
  parentTxn->commit();

  // Gate should still not be blocked because child was rolled back
  KJ_ASSERT(test.gate.wait(nullptr).poll(test.ws));

  // Complete the commit
  test.pollAndExpectCalls({"commit"})[0]->fulfill();

  // Gate should still not be blocked after commit completes
  KJ_ASSERT(test.gate.wait(nullptr).poll(test.ws));

  // Verify only parent write was committed
  KJ_ASSERT(KJ_ASSERT_NONNULL(expectSync(test.get("parent"))) == "data"_kj.asBytes());
  KJ_ASSERT(expectSync(test.get("child")) == kj::none);
}

KJ_TEST("explicit transaction: commit failure breaks output gate even for unconfirmed writes") {
  ActorSqliteTest test({.monitorOutputGate = false});

  auto promise = test.gate.onBroken();

  // Gate is currently not blocked.
  KJ_ASSERT(test.gate.wait(nullptr).poll(test.ws));

  // Start an explicit transaction
  auto txn = test.startTransaction();

  // Do an unconfirmed put
  txn->put(kj::str("foo"), kj::heapArray("bar"_kj.asBytes()), {.allowUnconfirmed = true}, nullptr);

  // Commit the transaction
  txn->commit();

  // Gate should not be blocked yet because write was unconfirmed
  KJ_ASSERT(test.gate.wait(nullptr).poll(test.ws));

  // Reject the commit to simulate failure
  test.pollAndExpectCalls({"commit"})[0]->reject(KJ_EXCEPTION(FAILED, "commit failed"));

  // Gate should now be broken due to commit failure, even though write was unconfirmed
  KJ_EXPECT_THROW_MESSAGE("commit failed", promise.wait(test.ws));
}

KJ_TEST("ActorSqlite alarm cleared by abandonAlarm") {

  ActorSqliteTest test;

  test.setAlarm(oneMs);
  test.pollAndExpectCalls({"scheduleRun(1ms)"})[0]->fulfill();
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({});
  KJ_ASSERT(expectSync(test.getAlarm()) == oneMs);

  // abandonAlarm() clears the alarm from SQLite, waits for that commit, then deletes the
  // scheduler's alarm and waits for that too. The commit requests the deletion as well, without
  // waiting for it.
  auto promise = test.actor.abandonAlarm(oneMs);
  KJ_ASSERT(!promise.poll(test.ws));
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  auto deletes = test.pollAndExpectCalls({"scheduleRun(none)", "scheduleRun(none)"});
  deletes[0]->fulfill();
  KJ_ASSERT(!promise.poll(test.ws));
  deletes[1]->fulfill();
  auto result = promise.wait(test.ws);
  test.pollAndExpectCalls({});

  // Returns kj::none: alarm was cleared, AlarmManager should not re-register.
  KJ_ASSERT(result == kj::none);

  // getAlarm() now returns null (alarm deleted from SQLite).
  KJ_ASSERT(expectSync(test.getAlarm()) == kj::none);
}

KJ_TEST("ActorSqlite alarm preserved after ALARM_RETRY_MAX_TRIES uncounted (internal) failures") {
  // When all ALARM_RETRY_MAX_TRIES failures are uncounted (retryCountsAgainstLimit=false,
  // i.e. infrastructure errors), the alarm scheduler's countedRetry never reaches the limit and
  // abandonAlarm is NEVER called.  The alarm must remain set in SQLite throughout so that
  // the scheduler can keep retrying indefinitely.

  ActorSqliteTest test;

  test.setAlarm(oneMs);
  test.pollAndExpectCalls({"scheduleRun(1ms)"})[0]->fulfill();
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({});
  KJ_ASSERT(expectSync(test.getAlarm()) == oneMs);

  // Simulate uncounted failures well past ALARM_RETRY_MAX_TRIES (= 6).
  // countedRetry stays at 0; AlarmManager never gives up; abandonAlarm is never called.
  // We've seen alarms fail hundreds of times due to infrastructure errors in production,
  // so we check both at the boundary (6) and well beyond it (100).
  for (auto i = 0; i < 100; i++) {
    auto armResult = test.actor.armAlarmHandler(oneMs, nullptr, testCurrentTime);
    KJ_ASSERT(armResult.is<ActorSqlite::RunAlarmHandler>());
    test.actor.cancelDeferredAlarmDeletion();
    test.pollAndExpectCalls({});

    // Check at the ALARM_RETRY_MAX_TRIES boundary and at the end.
    if (i == 5 || i == 99) {
      KJ_ASSERT(expectSync(test.getAlarm()) == oneMs);
    }
  }
}

KJ_TEST("ActorSqlite abandonAlarm reschedules and returns a newer alarm") {
  // If the user sets a new alarm before abandonAlarm() runs, abandonAlarm() must leave the new
  // alarm in SQLite, push it to the alarm scheduler so the scheduler cannot remain stuck at the
  // abandoned time, and return the stored time.

  ActorSqliteTest test;

  // Set the original alarm and commit it.
  test.setAlarm(oneMs);
  test.pollAndExpectCalls({"scheduleRun(1ms)"})[0]->fulfill();
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({});
  KJ_ASSERT(expectSync(test.getAlarm()) == oneMs);

  // User sets a new alarm (twoMs).
  // The commit fires first; then the post-commit "move-later" logic fires scheduleRun(2ms)
  // because alarmScheduledNoLaterThan (oneMs) is earlier than the newly committed twoMs.
  test.setAlarm(twoMs);
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({"scheduleRun(2ms)"})[0]->fulfill();
  test.pollAndExpectCalls({});
  KJ_ASSERT(expectSync(test.getAlarm()) == twoMs);

  // abandonAlarm() for the original oneMs alarm leaves SQLite untouched, pushes twoMs to the
  // scheduler, and returns twoMs once scheduled.
  auto promise = test.actor.abandonAlarm(oneMs);
  KJ_ASSERT(!promise.poll(test.ws));
  test.pollAndExpectCalls({"scheduleRun(2ms)"})[0]->fulfill();
  auto result = promise.wait(test.ws);
  test.pollAndExpectCalls({});

  KJ_ASSERT(KJ_ASSERT_NONNULL(result) == twoMs);

  // getAlarm() must still return twoMs.
  KJ_ASSERT(expectSync(test.getAlarm()) == twoMs);
}

KJ_TEST("ActorSqlite abandonAlarm waits for clear commit and propagates commit failure") {
  ActorSqliteTest test({.monitorOutputGate = false});

  test.setAlarm(oneMs);
  test.pollAndExpectCalls({"scheduleRun(1ms)"})[0]->fulfill();
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({});

  auto promise = test.actor.abandonAlarm(oneMs);
  KJ_ASSERT(!promise.poll(test.ws));
  test.pollAndExpectCalls({"commit"})[0]->reject(KJ_EXCEPTION(FAILED, "clear commit failed"));

  KJ_EXPECT_THROW_MESSAGE("clear commit failed", promise.wait(test.ws));
}

KJ_TEST("ActorSqlite abandonAlarm propagates a failed delete after clearing the alarm") {
  ActorSqliteTest test;

  test.setAlarm(oneMs);
  test.pollAndExpectCalls({"scheduleRun(1ms)"})[0]->fulfill();
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({});

  // The alarm is cleared, but the scheduler can't be told. The error propagates, so that
  // AlarmManager retries instead of assuming the scheduler has no alarm.
  {
    auto promise = test.actor.abandonAlarm(oneMs);
    test.pollAndExpectCalls({"commit"})[0]->fulfill();
    for (auto& fulfiller: test.pollAndExpectCalls({"scheduleRun(none)", "scheduleRun(none)"})) {
      fulfiller->reject(KJ_EXCEPTION(DISCONNECTED, "scheduler unreachable"));
    }
    KJ_EXPECT_THROW_MESSAGE("scheduler unreachable", promise.wait(test.ws));
  }
  KJ_ASSERT(expectSync(test.getAlarm()) == kj::none);

  // The retry finds no alarm stored, and deletes the scheduler's.
  {
    auto promise = test.actor.abandonAlarm(oneMs);
    KJ_ASSERT(!promise.poll(test.ws));
    test.pollAndExpectCalls({"scheduleRun(none)"})[0]->fulfill();
    KJ_ASSERT(promise.wait(test.ws) == kj::none);
  }
  test.pollAndExpectCalls({});
}

KJ_TEST("ActorSqlite abandonAlarm waits for in-flight commit replacing alarm") {
  ActorSqliteTest test;

  test.setAlarm(oneMs);
  test.pollAndExpectCalls({"scheduleRun(1ms)"})[0]->fulfill();
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({});

  // Start a replacement alarm commit, but don't let it commit yet.
  test.setAlarm(twoMs);
  auto commitCalls = test.pollAndExpectCalls({"commit"});

  // abandonAlarm(oneMs) must wait for the in-flight commit instead of returning twoMs before it
  // commits or clearing it.
  auto promise = test.actor.abandonAlarm(oneMs);
  KJ_ASSERT(!promise.poll(test.ws));
  test.pollAndExpectCalls({});

  // Complete the in-flight commit and its post-commit move-later scheduleRun(2ms).
  commitCalls[0]->fulfill();
  test.pollAndExpectCalls({"scheduleRun(2ms)"})[0]->fulfill();

  // abandonAlarm() now finishes its wait, sees committed twoMs != oneMs, and pushes scheduleRun(2ms)
  // before returning twoMs.
  KJ_ASSERT(!promise.poll(test.ws));
  test.pollAndExpectCalls({"scheduleRun(2ms)"})[0]->fulfill();
  auto result = promise.wait(test.ws);
  KJ_ASSERT(KJ_ASSERT_NONNULL(result) == twoMs);
  KJ_ASSERT(expectSync(test.getAlarm()) == twoMs);
}

KJ_TEST("ActorSqlite abandonAlarm reschedules overdue newer alarm after armAlarmHandler mismatch") {
  // Reproduces the overdue-mismatch loop: SQLite commits twoMs while its move-later scheduleRun
  // fails, so the scheduler stays at oneMs. When oneMs fires after twoMs is already overdue,
  // armAlarmHandler() runs the handler without syncing the scheduler. If the handler exhausts
  // retries and AlarmManager calls abandonAlarm(oneMs), abandonAlarm() must push twoMs to the
  // scheduler so the scheduler advances from oneMs to twoMs.
  ActorSqliteTest test;

  test.setAlarm(oneMs);
  test.pollAndExpectCalls({"scheduleRun(1ms)"})[0]->fulfill();
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({});

  test.setAlarm(twoMs);
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({"scheduleRun(2ms)"})[0]->reject(
      KJ_EXCEPTION(DISCONNECTED, "scheduler unreachable"));
  test.pollAndExpectCalls({});

  // Scheduler fires oneMs when currentTime (threeMs) is already past twoMs: armAlarmHandler runs
  // the handler without syncing the scheduler, and the handler fails.
  {
    auto armResult = test.actor.armAlarmHandler(oneMs, nullptr, threeMs);
    KJ_ASSERT(armResult.is<ActorSqlite::RunAlarmHandler>());
    test.actor.cancelDeferredAlarmDeletion();
  }
  test.pollAndExpectCalls({});

  // First abandonAlarm(oneMs) fails to reach the scheduler: error propagates without breaking the
  // actor, so AlarmManager retries instead of assuming SQLite was cleared.
  {
    auto promise = test.actor.abandonAlarm(oneMs);
    KJ_ASSERT(!promise.poll(test.ws));
    test.pollAndExpectCalls({"scheduleRun(2ms)"})[0]->reject(
        KJ_EXCEPTION(DISCONNECTED, "scheduler still unreachable"));
    KJ_EXPECT_THROW_MESSAGE("scheduler still unreachable", promise.wait(test.ws));
  }

  // Next abandonAlarm(oneMs) succeeds in pushing twoMs to the scheduler and returns twoMs.
  {
    auto promise = test.actor.abandonAlarm(oneMs);
    KJ_ASSERT(!promise.poll(test.ws));
    test.pollAndExpectCalls({"scheduleRun(2ms)"})[0]->fulfill();
    auto result = promise.wait(test.ws);
    KJ_ASSERT(KJ_ASSERT_NONNULL(result) == twoMs);
  }
  KJ_ASSERT(expectSync(test.getAlarm()) == twoMs);
}

KJ_TEST("ActorSqlite abandonAlarm throws when an explicit transaction is open") {
  ActorSqliteTest test;

  test.setAlarm(oneMs);
  test.pollAndExpectCalls({"scheduleRun(1ms)"})[0]->fulfill();
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({});

  auto txn = test.startTransaction();
  test.setAlarm(twoMs);

  // Must reject rather than dirty-read uncommitted twoMs and schedule it.
  KJ_EXPECT_THROW_MESSAGE("abandonAlarm() cannot run while an explicit transaction is open",
      test.actor.abandonAlarm(oneMs).wait(test.ws));
  test.pollAndExpectCalls({});

  txn->rollback().wait(test.ws);
  KJ_ASSERT(expectSync(test.getAlarm()) == oneMs);
}

KJ_TEST("ActorSqlite abandonAlarm throws when actor is broken") {
  ActorSqliteTest test;

  test.setAlarm(oneMs);
  test.pollAndExpectCalls({"scheduleRun(1ms)"})[0]->fulfill();
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({});

  test.actor.shutdown(KJ_EXCEPTION(FAILED, "actor broken"));

  KJ_EXPECT_THROW_MESSAGE("actor broken", test.actor.abandonAlarm(oneMs).wait(test.ws));
  test.pollAndExpectCalls({});
}

KJ_TEST("ActorSqlite abandonAlarm deletes the scheduled alarm when no alarm is stored") {
  // The scheduler can still have an alarm that the actor has deleted, e.g. if the actor was
  // aborted after committing the deletion and before telling the scheduler.
  ActorSqliteTest test;

  // A failed delete propagates, so that AlarmManager retries instead of assuming the scheduler has
  // no alarm.
  {
    auto promise = test.actor.abandonAlarm(oneMs);
    KJ_ASSERT(!promise.poll(test.ws));
    test.pollAndExpectCalls({"scheduleRun(none)"})[0]->reject(
        KJ_EXCEPTION(DISCONNECTED, "scheduler unreachable"));
    KJ_EXPECT_THROW_MESSAGE("scheduler unreachable", promise.wait(test.ws));
  }

  {
    auto promise = test.actor.abandonAlarm(oneMs);
    KJ_ASSERT(!promise.poll(test.ws));
    test.pollAndExpectCalls({"scheduleRun(none)"})[0]->fulfill();
    KJ_ASSERT(promise.wait(test.ws) == kj::none);
  }
  test.pollAndExpectCalls({});
}

KJ_TEST("ActorSqlite abandonAlarm returns kj::none when inAlarmHandler") {
  ActorSqliteTest test;

  test.setAlarm(oneMs);
  test.pollAndExpectCalls({"scheduleRun(1ms)"})[0]->fulfill();
  test.pollAndExpectCalls({"commit"})[0]->fulfill();
  test.pollAndExpectCalls({});
  KJ_ASSERT(expectSync(test.getAlarm()) == oneMs);

  // Arm the handler — inAlarmHandler is now true.
  auto armResult = test.actor.armAlarmHandler(oneMs, nullptr, testCurrentTime);
  KJ_ASSERT(armResult.is<ActorSqlite::RunAlarmHandler>());

  // abandonAlarm while handler is running: returns kj::none (handler owns the alarm).
  auto result = test.actor.abandonAlarm(oneMs).wait(test.ws);
  test.pollAndExpectCalls({});

  KJ_ASSERT(result == kj::none);

  // kj::none because haveDeferredDelete hides the alarm during the handler.
  KJ_ASSERT(expectSync(test.getAlarm()) == kj::none);

  // Cancel the deferred delete so cleanup doesn't trigger a commit.
  test.actor.cancelDeferredAlarmDeletion();

  // After cancellation, getAlarm() reads SQLite again -- oneMs is still there since
  // abandonAlarm was a no-op while the handler was running.
  KJ_ASSERT(expectSync(test.getAlarm()) == oneMs);
}

KJ_TEST("ActorSqlite abort cancels stalled precommit alarm without invoking commitCallback") {
  ActorSqliteTest test({.monitorOutputGate = false});

  test.setAlarm(oneMs);
  auto syncPromise = KJ_REQUIRE_NONNULL(test.sync());
  auto alarmFulfiller = kj::mv(test.pollAndExpectCalls({"scheduleRun(1ms)"})[0]);
  KJ_EXPECT(!syncPromise.poll(test.ws));
  KJ_EXPECT(alarmFulfiller->isWaiting());

  auto abortError = KJ_EXCEPTION(DISCONNECTED, "aborted during precommit alarm");
  test.actor.abort(abortError);

  // The precommit alarm scheduling request must be canceled synchronously while ActorSqlite stays
  // alive, and commitCallback() must never be invoked even if the alarm fulfiller later resolves.
  KJ_EXPECT(!alarmFulfiller->isWaiting());
  alarmFulfiller->fulfill();
  test.pollAndExpectCalls({});

  KJ_EXPECT_THROW_MESSAGE("aborted during precommit alarm", syncPromise.wait(test.ws));
  KJ_EXPECT_THROW_MESSAGE("aborted during precommit alarm", test.gate.wait(nullptr).wait(test.ws));
  KJ_EXPECT_THROW_MESSAGE("aborted during precommit alarm", test.put("k", "v"));
}

KJ_TEST("ActorSqlite abort cancels in-flight commit and move-later alarm while alive") {
  // 1. In-flight commit callback is canceled synchronously on abort().
  {
    ActorSqliteTest test({.monitorOutputGate = false});

    test.put("foo", "bar");
    auto syncPromise = KJ_REQUIRE_NONNULL(test.sync());
    auto commitFulfiller = kj::mv(test.pollAndExpectCalls({"commit"})[0]);
    KJ_EXPECT(commitFulfiller->isWaiting());

    auto abortError = KJ_EXCEPTION(DISCONNECTED, "aborted during commit");
    test.actor.abort(abortError);

    KJ_EXPECT(!commitFulfiller->isWaiting());
    KJ_EXPECT_THROW_MESSAGE("aborted during commit", syncPromise.wait(test.ws));
    KJ_EXPECT_THROW_MESSAGE("aborted during commit", test.gate.wait(nullptr).wait(test.ws));
    test.pollAndExpectCalls({});
  }

  // 2. Stalled post-commit move-later alarm is canceled synchronously on abort().
  {
    ActorSqliteTest test({.monitorOutputGate = false});

    test.setAlarm(oneMs);
    test.pollAndExpectCalls({"scheduleRun(1ms)"})[0]->fulfill();
    test.pollAndExpectCalls({"commit"})[0]->fulfill();
    test.pollAndExpectCalls({});

    // Move the alarm later so requestInBackground() starts an async scheduleRun(2ms) after commit.
    test.setAlarm(twoMs);
    test.pollAndExpectCalls({"commit"})[0]->fulfill();
    auto moveLaterFulfiller = kj::mv(test.pollAndExpectCalls({"scheduleRun(2ms)"})[0]);
    auto syncPromise = KJ_REQUIRE_NONNULL(test.sync());
    KJ_EXPECT(!syncPromise.poll(test.ws));
    KJ_EXPECT(moveLaterFulfiller->isWaiting());

    test.actor.abort(KJ_EXCEPTION(DISCONNECTED, "aborted during move-later alarm"));
    KJ_EXPECT(!moveLaterFulfiller->isWaiting());
    KJ_EXPECT_THROW_MESSAGE("aborted during move-later alarm", syncPromise.wait(test.ws));
    test.pollAndExpectCalls({});
  }
}

KJ_TEST(
    "ActorSqlite destruction with retained scheduleCommit promise does not dereference freed storage") {
  // Destroy ActorSqlite both while OutputGate is still alive and after OutputGate is destroyed.
  for (bool destroyGateFirst: {false, true}) {
    kj::EventLoop loop;
    kj::WaitScope ws(loop);
    auto vfsDir = kj::newInMemoryDirectory(kj::nullClock());
    SqliteDatabase::Vfs vfs(*vfsDir);
    SqliteDatabase db(vfs, kj::Path({"foo"}), kj::WriteMode::CREATE | kj::WriteMode::MODIFY);
    ActorSqlite::Hooks hooks;

    kj::Maybe<kj::Own<kj::PromiseFulfiller<void>>> commitFulfiller;
    kj::Maybe<OutputGate> gate;
    gate.emplace();
    kj::Maybe<ActorSqlite> actor;
    actor.emplace(kj::attachRef(db), KJ_ASSERT_NONNULL(gate), [&](SpanParent) -> kj::Promise<void> {
      auto [promise, fulfiller] = kj::newPromiseAndFulfiller<void>();
      commitFulfiller = kj::mv(fulfiller);
      return kj::mv(promise);
    }, hooks);

    auto retainedCommit = KJ_ASSERT_NONNULL(actor).scheduleCommit(nullptr);
    ws.poll();
    KJ_ASSERT(commitFulfiller != kj::none);
    KJ_EXPECT(!retainedCommit.poll(ws));

    if (destroyGateFirst) {
      gate = kj::none;
    }
    // Destroy ActorSqlite while `retainedCommit` is still held by the caller.
    actor = kj::none;
    KJ_EXPECT(!KJ_ASSERT_NONNULL(commitFulfiller)->isWaiting());

    KJ_EXPECT_THROW_MESSAGE("operation canceled", retainedCommit.wait(ws));
    if (!destroyGateFirst) {
      KJ_EXPECT(KJ_ASSERT_NONNULL(gate).isBroken());
    }
  }
}

KJ_TEST("ActorSqlite abort followed by destruction rejects retained sync on move-later alarm") {
  kj::EventLoop loop;
  kj::WaitScope ws(loop);
  auto vfsDir = kj::newInMemoryDirectory(kj::nullClock());
  SqliteDatabase::Vfs vfs(*vfsDir);
  SqliteDatabase db(vfs, kj::Path({"foo"}), kj::WriteMode::CREATE | kj::WriteMode::MODIFY);
  OutputGate gate;

  struct AlarmHooks final: public ActorSqlite::Hooks {
    kj::Vector<kj::Own<kj::PromiseFulfiller<void>>> alarmFulfillers;
    kj::Promise<void> scheduleRun(kj::Maybe<kj::Date>, kj::Promise<void> priorTask) override {
      auto [promise, fulfiller] = kj::newPromiseAndFulfiller<void>();
      alarmFulfillers.add(kj::mv(fulfiller));
      return priorTask.then([p = kj::mv(promise)]() mutable { return kj::mv(p); });
    }
  } hooks;

  kj::Maybe<ActorSqlite> actor;
  actor.emplace(kj::attachRef(db), gate,
      [](SpanParent) -> kj::Promise<void> { return kj::READY_NOW; }, hooks);

  auto& a = KJ_ASSERT_NONNULL(actor);
  a.setAlarm(oneMs, {}, nullptr);
  ws.poll();
  KJ_ASSERT(hooks.alarmFulfillers.size() == 1);
  hooks.alarmFulfillers[0]->fulfill();
  ws.poll();

  // Move the alarm later so the commit completes and a background move-later alarm stays in flight.
  a.setAlarm(twoMs, {}, nullptr);
  ws.poll();
  KJ_ASSERT(hooks.alarmFulfillers.size() == 2);
  auto moveLaterFulfiller = kj::mv(hooks.alarmFulfillers[1]);
  auto syncPromise = KJ_REQUIRE_NONNULL(a.onNoPendingFlush(nullptr));
  KJ_EXPECT(!syncPromise.poll(ws));
  KJ_EXPECT(moveLaterFulfiller->isWaiting());

  a.abort(KJ_EXCEPTION(DISCONNECTED, "aborted before destroy"));
  KJ_EXPECT(!moveLaterFulfiller->isWaiting());
  // Destroy ActorSqlite before the event loop settles `syncPromise`.
  actor = kj::none;

  KJ_EXPECT_THROW_MESSAGE("aborted before destroy", syncPromise.wait(ws));
}

}  // namespace
}  // namespace workerd
