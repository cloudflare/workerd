// Copyright (c) 2023 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include "actor-sqlite.h"

#include "io-gate.h"

#include <workerd/jsg/exception.h>
#include <workerd/util/sentry.h>

#include <kj/exception.h>
#include <kj/function.h>

#include <algorithm>

namespace workerd {

namespace {

// Set options.allowUnconfirmed to false and log a reason why.
void disableAllowUnconfirmed(ActorCacheOps::WriteOptions& options, kj::StringPtr reason) {
  if (options.allowUnconfirmed) {
    KJ_LOG(WARNING, "NOSENTRY allowUnconfirmed disabled", reason);
    options.allowUnconfirmed = false;
  }
}

}  // namespace

ActorSqlite::ActorSqlite(kj::Own<SqliteDatabase> dbParam,
    OutputGate& outputGate,
    kj::Function<kj::Promise<void>(SpanParent)> commitCallback,
    Hooks& hooks)
    : ActorSqliteBase(outputGate),
      db(kj::mv(dbParam)),
      kv(*db),
      metadata(*db),
      committer(kj::mv(commitCallback), hooks, commitTasks, metadata.getAlarm()),
      commitTasks(*this),
      blockTasks(*this) {
  db->onWrite(KJ_BIND_METHOD(*this, onWrite));
  db->onCriticalError(KJ_BIND_METHOD(*this, onCriticalError));
}

ActorSqlite::~ActorSqlite() noexcept(false) {
  // It may be the last to hold an ImplicitTxn, whose destructor uses our members. As a member of the
  // base class it would be destroyed after them.
  lastCommit = kj::Promise<void>(kj::READY_NOW).fork();
}

ActorSqlite::ImplicitTxn::ImplicitTxn(ActorSqlite& parent): parent(parent) {
  KJ_REQUIRE(parent.currentTxn.is<NoTxn>());
  parent.beginTxn.run();
  parent.currentTxn = this;
}
ActorSqlite::ImplicitTxn::~ImplicitTxn() noexcept(false) {
  KJ_IF_SOME(c, parent.currentTxn.tryGet<ImplicitTxn*>()) {
    if (c == this) {
      parent.currentTxn.init<NoTxn>();
    }
  }
  if (!committed && parent.broken == kj::none) {
    // Failed to commit, so roll back.
    //
    // This should only happen in cases of catastrophic error. Since this is rarely actually
    // executed, we don't prepare a statement for it.
    parent.db->run("ROLLBACK TRANSACTION");
  }
}

void ActorSqlite::ImplicitTxn::commit() {
  // Ignore redundant commit()s.
  if (!committed) {
    parent.commitTxn.run();
    committed = true;
    parent.recordCommittedAlarm();
  }
}

void ActorSqlite::ImplicitTxn::rollback() {
  // Ignore redundant commit()s.
  if (!committed) {
    // Cancel any blocking async tasks that were scheduled as part of the transaction.
    parent.blockTasks.clear();

    // As of this writing, rollback() is only called when the database is about to be reset.
    // Preparing a statement for it would be a waste since that statement would never be executed
    // more than once, since resetting requires repreparing all statements anyway. So we don't
    // bother.
    //
    // The reset that follows keeps the alarm, so a handler that has set one still has.
    bool haveDeferredDelete = parent.haveDeferredDelete;
    parent.db->run("ROLLBACK TRANSACTION");
    parent.haveDeferredDelete = haveDeferredDelete;
    committed = true;
  }
}

void ActorSqlite::ImplicitTxn::setSomeWriteConfirmed(bool someWriteConfirmed) {
  this->someWriteConfirmed = someWriteConfirmed;
}

bool ActorSqlite::ImplicitTxn::isSomeWriteConfirmed() const {
  return someWriteConfirmed;
}

kj::Promise<void> ActorSqlite::ImplicitTxn::waitForCompletion() {
  KJ_IF_SOME(c, completionPaf) {
    return c.promise.addBranch();
  } else {
    return completionPaf.emplace().promise.addBranch();
  }
}

ActorSqlite::ExplicitTxn::ExplicitTxn(ActorSqlite& actorSqlite): actorSqlite(actorSqlite) {
  KJ_SWITCH_ONEOF(actorSqlite.currentTxn) {
    KJ_CASE_ONEOF(_, NoTxn) {}
    KJ_CASE_ONEOF(implicit, ImplicitTxn*) {
      // ActorSqlite::startTransaction() should have handled this case before constructing
      // ExplicitTxn.
      KJ_FAIL_REQUIRE("can't create ExplicitTxn while ImplicitTxn is open");
    }
    KJ_CASE_ONEOF(exp, ExplicitTxn*) {
      KJ_REQUIRE(!exp->hasChild,
          "critical section should have blocked creation of more than one child at a time");
      parent = kj::addRef(*exp);
      exp->hasChild = true;
      depth = exp->depth + 1;
      alarmDirty = exp->alarmDirty;
      someWriteConfirmed = exp->someWriteConfirmed;
    }
  }
  actorSqlite.currentTxn = this;

  // To support nested transactions, we assign each savepoint a name based on its nesting depth.
  // Unfortunately this means we cannot prepare the statement, unless we prepare a series of
  // statements for each depth. (Actually, it could be reasonable to prepare statements for
  // depth 0 specifically, but I'm not going to try it for now.)
  actorSqlite.db->run(
      {.regulator = SqliteDatabase::TRUSTED}, kj::str("SAVEPOINT _cf_savepoint_", depth));
}
ActorSqlite::ExplicitTxn::~ExplicitTxn() noexcept(false) {
  // Declared first so that it runs last, once `currentTxn` no longer refers to this transaction.
  KJ_DEFER(if (parent == kj::none) { actorSqlite.commitIfStillScheduled(); });

  KJ_DEFER([&]() noexcept {
    // We'd better crash if any of this state update fails, otherwise dangling pointers.

    // This is wrapped in a KJ_DEFER because we want it to run no matter what *after* the rollback
    // fix and KJ_DEFER seemed like the cleanest way to do this.

    KJ_ASSERT(!hasChild);
    auto cur = KJ_ASSERT_NONNULL(actorSqlite.currentTxn.tryGet<ExplicitTxn*>());
    KJ_ASSERT(cur == this);
    KJ_IF_SOME(p, parent) {
      p.get()->hasChild = false;
      actorSqlite.currentTxn = p.get();
    } else {
      actorSqlite.currentTxn.init<NoTxn>();
    }
  }(););

  if (!committed && actorSqlite.broken == kj::none) {
    // Assume rollback if not committed.
    rollbackImpl();
  }
}

bool ActorSqlite::ExplicitTxn::getAlarmDirty() {
  return alarmDirty;
}

void ActorSqlite::ExplicitTxn::setAlarmDirty() {
  if (!alarmDirty) {
    // A transactionSync() inside of this transaction can roll back without ending it.
    actorSqlite.db->onRollback([weak = addWeakToThis()]() {
      KJ_IF_SOME(self, weak.tryGet()) {
        self.alarmDirty = false;
      }
    });
  }
  alarmDirty = true;
}

void ActorSqlite::ExplicitTxn::setSomeWriteConfirmed(bool someWriteConfirmed) {
  this->someWriteConfirmed = someWriteConfirmed;
}

bool ActorSqlite::ExplicitTxn::isSomeWriteConfirmed() const {
  return someWriteConfirmed;
}

kj::Maybe<kj::Promise<void>> ActorSqlite::ExplicitTxn::commit() {
  if (!actorSqlite.blockTasks.isEmpty()) {
    // Although the promise returned here was originally intended for "backpressure", it turns out
    // if we return a promise here, the one call site (DurableObjectStorage::asyncTransactionImpl())
    // will actually keep the input gate locked until the commit finishes, which is what we need.
    return actorSqlite.blockTasks.onEmpty()
        .then([self = addWeakToThis()]() {
      self.assertLive().commitImpl();
    }).catch_([self = kj::addRef(*this)](kj::Exception&& e) mutable {
      if (self->actorSqlite.broken == kj::none) {
        self->rollbackImpl();
      }
      kj::throwException(kj::mv(e));
    });
  } else {
    commitImpl();

    // No backpressure for SQLite.
    return kj::none;
  }
}

void ActorSqlite::ExplicitTxn::commitImpl() {
  actorSqlite.requireNotBroken();
  KJ_REQUIRE(!hasChild,
      "critical sections should have prevented committing transaction while "
      "nested txn is outstanding");

  // Start the schedule request before root transaction commit(), for correctness in workerd.
  kj::Maybe<ActorCommitter::PrecommitAlarmState> precommitAlarmState;
  if (parent == kj::none) {
    precommitAlarmState = actorSqlite.committer.startPrecommit(actorSqlite.metadata.getAlarm());
  }

  actorSqlite.db->run(
      {.regulator = SqliteDatabase::TRUSTED}, kj::str("RELEASE _cf_savepoint_", depth));
  committed = true;

  KJ_IF_SOME(p, parent) {
    if (alarmDirty) {
      p->alarmDirty = true;
    }
    if (someWriteConfirmed) {
      p->someWriteConfirmed = true;
    }
  } else {
    if (alarmDirty) {
      actorSqlite.haveDeferredDelete = false;
    }
    actorSqlite.recordCommittedAlarm();
    if (actorSqlite.commitScheduledInExplicitTxn) {
      // This is the commit that scheduleCommit() asked for.
      actorSqlite.commitScheduledInExplicitTxn = false;
      someWriteConfirmed = true;
    }

    // We committed the root transaction, so it's time to signal any replication layer and lock
    // the output gate in the meantime.

    // Unlike ImplicitTxn, which locks the output gate at the start of the first write that requires
    // confirmation, ExplicitTxn only locks when we're going to confirm the commit.  I think this
    // makes since given the explicit commit call.
    auto commitPromise = actorSqlite.abortCanceler
                             .wrap(kj::evalNow([this, &precommitAlarmState]() {
      return actorSqlite.committer.commit(
          kj::mv(KJ_ASSERT_NONNULL(precommitAlarmState)), actorSqlite.currentCommitSpan.addRef());
    }))
                             .catch_([outputGate = actorSqlite.outputGate.addWeak(),
                                         spanParent = actorSqlite.currentCommitSpan.addRef()](
                                         kj::Exception&& e) mutable -> kj::Promise<void> {
      // Unconditionally break the output gate if commit threw an error, no matter whether the
      // commit was confirmed or unconfirmed. If the gate was already destroyed (e.g. a retained
      // lastCommit branch settling during teardown), propagate the error directly.
      KJ_IF_SOME(gate, outputGate.tryGet()) {
        return gate.lockWhile(kj::Promise<void>(kj::mv(e)), kj::mv(spanParent));
      }
      return kj::mv(e);
    });
    if (someWriteConfirmed) {
      commitPromise = actorSqlite.outputGate.lockWhile(
          kj::mv(commitPromise), actorSqlite.currentCommitSpan.addRef());
    }
    auto forkedPromise = commitPromise.fork();
    actorSqlite.commitTasks.add(forkedPromise.addBranch());
    actorSqlite.lastCommit = kj::mv(forkedPromise);
  }
}

kj::Promise<void> ActorSqlite::ExplicitTxn::rollback() {
  actorSqlite.requireNotBroken();
  JSG_REQUIRE(!hasChild, Error,
      "Cannot roll back an outer transaction while a nested transaction is still running.");
  if (!committed) {
    rollbackImpl();
    committed = true;
  }
  return kj::READY_NOW;
}

void ActorSqlite::ExplicitTxn::rollbackImpl() noexcept(false) {
  // Cancel any blocking async tasks that were scheduled as part of the transaction.
  actorSqlite.blockTasks.clear();

  actorSqlite.db->run(
      {.regulator = SqliteDatabase::TRUSTED}, kj::str("ROLLBACK TO _cf_savepoint_", depth));
  actorSqlite.db->run(
      {.regulator = SqliteDatabase::TRUSTED}, kj::str("RELEASE _cf_savepoint_", depth));
  KJ_IF_SOME(p, parent) {
    alarmDirty = p->alarmDirty;
    someWriteConfirmed = p->someWriteConfirmed;
  } else {
    alarmDirty = false;
    someWriteConfirmed = false;
  }
}

void ActorSqlite::onCriticalError(
    kj::StringPtr errorMessage, kj::Maybe<kj::Exception> maybeException) {
  // If we have already experienced a terminal exception, no need to replace it
  if (broken == kj::none) {
    kj::Exception exception = kj::mv(maybeException).orDefault([&]() {
      return JSG_KJ_EXCEPTION(FAILED, Error, errorMessage);
    });
    jsg::annotateOutputGateBroken(exception, jsg::OutputGateFailure::SQLITE);
    broken.emplace(exception.clone());

    // Also ensure output gate is explicitly broken.
    commitTasks.add(
        outputGate.lockWhile(kj::Promise<void>(kj::mv(exception)), currentCommitSpan.addRef()));
  }
}

void ActorSqlite::blockTransaction(kj::Promise<void> promise) {
  requireNotBroken();

  // Start a transaction if one isn't already open. (You might argue that we should call onWrite(),
  // but externalTransaction() itself isn't actually a write, though writes are expected to happen
  // while we wait for the promise. We don't want to preempt those other writes from setting the
  // `allowUnconfirmed` flag.)
  if (currentTxn.is<NoTxn>()) {
    startImplicitTxn();
  }

  blockTasks.add(abortCanceler.wrap(kj::mv(promise)).catch_([this](kj::Exception&& e) {
    // We didn't wrap the whole promise in the outputGate because we want to leave it up to the
    // app to specify allowUnconfirmed on the actual write that contained the externals that
    // required asynchronous handling. But if the external promise failed, we should probably
    // go ahead and break the output gate! (Also, `taskFailed()` expects us to have done this.)
    return outputGate.lockWhile(kj::Promise<void>(kj::mv(e)), nullptr);
  }));
}

kj::Promise<void> ActorSqlite::scheduleCommit(SpanParent traceSpan) {
  requireNotBroken();
  // Capture trace span for the output gate lock hold trace.
  currentCommitSpan = kj::mv(traceSpan);
  if (currentTxn.is<ExplicitTxn*>()) {
    commitScheduledInExplicitTxn = true;
    return kj::READY_NOW;
  }
  onWrite(/*allowUnconfirmed=*/false);
  return lastCommit.addBranch();
}

void ActorSqlite::commitIfStillScheduled() {
  if (!commitScheduledInExplicitTxn) return;
  commitScheduledInExplicitTxn = false;

  // This runs in a destructor, so a failure to schedule the commit breaks the output gate instead
  // of propagating. That includes an actor that broke during the transaction: scheduleCommit()
  // already accepted the request, so there is no caller left to tell.
  KJ_IF_SOME(e, kj::runCatchingExceptions([this]() { onWrite(/*allowUnconfirmed=*/false); })) {
    commitTasks.add(outputGate.lockWhile(kj::Promise<void>(kj::mv(e)), nullptr));
  }
}

void ActorSqlite::startImplicitTxn() {
  auto txn = kj::heap<ImplicitTxn>(*this);

  auto commitPromise =
      abortCanceler
          .wrap(startImplicitTxnImpl(kj::mv(txn)))
          // Unconditionally break the output gate if commit threw an error, no matter whether the
          // commit was confirmed or unconfirmed. Capture a weak gate rather than `this` so a
          // retained lastCommit branch (e.g. from scheduleCommit() or sync()) settling during
          // ~ActorSqlite() never dereferences a destroyed ActorSqlite or OutputGate.
          .catch_([weakOutputGate = outputGate.addWeak()](kj::Exception&& e) -> kj::Promise<void> {
    KJ_IF_SOME(gate, weakOutputGate.tryGet()) {
      return gate.lockWhile(kj::Promise<void>(kj::mv(e)), nullptr);
    }
    return kj::mv(e);
  })
          // We need to wait for this in commitTasks and in lastCommit.
          .fork();

  commitTasks.add(commitPromise.addBranch());

  // Commits must be executed in order, so we only have to track the most recent commit promise.
  lastCommit = kj::mv(commitPromise);
}

kj::Promise<void> ActorSqlite::startImplicitTxnImpl(kj::Own<ImplicitTxn> txn) {
  // We implement the magic of accumulating all of the writes between JavaScript awaits in one
  // transaction by evaluating by awaiting kj::yield() first, which runs the function on the next
  // turn of the event loop
  co_await kj::yield();

  // If there were tasks blocking the transaction, wait for them.
  if (!blockTasks.isEmpty()) {
    co_await blockTasks.onEmpty();
  }

  // Don't commit if shutdown() has been called, or if one of the blockTasks threw, or we broke
  // for any other reason before the transaction could complete.
  requireNotBroken();

  // Start the schedule request before commit(), for correctness in workerd.
  auto precommitAlarmState = committer.startPrecommit(metadata.getAlarm());

  try {
    txn->commit();
  } catch (...) {
    // HACK: If we became broken during `COMMIT TRANSACTION` then throw the broken exception
    // instead of whatever SQLite threw.
    requireNotBroken();

    // No, we're not broken, so propagate the exception as-is.
    throw;
  }

  // The callback is only expected to commit writes up until this point. Any new writes that
  // occur while the callback is in progress are NOT included, therefore require a new commit
  // to be scheduled. So, we should drop `txn` to cause `currentTxn` to become NoTxn now,
  // rather than after the callback.
  { auto drop = kj::mv(txn); }

  // Move the commit span out immediately so new writes can capture a fresh span.
  co_await committer.commit(kj::mv(precommitAlarmState), kj::mv(currentCommitSpan));
}

void ActorSqlite::onWrite(bool allowUnconfirmed) {
  requireNotBroken();
  if (currentTxn.is<NoTxn>()) {
    startImplicitTxn();
  }

  // Update the status of the current transaction.
  KJ_SWITCH_ONEOF(currentTxn) {
    KJ_CASE_ONEOF(_, NoTxn) {
      KJ_FAIL_REQUIRE("we must have a transaction at this point");
    }
    KJ_CASE_ONEOF(implicitTxn, ImplicitTxn*) {
      if (!implicitTxn->isSomeWriteConfirmed() && !allowUnconfirmed) {
        // This is adding a must-confirm write to the transaction, so we must ensure the outputGate
        // locks for remainder of this transaction.
        implicitTxn->setSomeWriteConfirmed(!allowUnconfirmed);
        commitTasks.add(outputGate.lockWhile(lastCommit.addBranch(), currentCommitSpan.addRef()));
      }
    }
    KJ_CASE_ONEOF(explicitTxn, ExplicitTxn*) {
      if (!explicitTxn->isSomeWriteConfirmed() && !allowUnconfirmed) {
        // This is adding a must-confirm write to the transaction, so we must ensure the outputGate
        // locks for remainder of this transaction.
        explicitTxn->setSomeWriteConfirmed(!allowUnconfirmed);
        // ExplicitTxns don't have a pending commit and don't lock the output gate during the
        // transaction, so there's nothing to do here.
      }
    }
  }
}

void ActorSqlite::taskFailed(kj::Exception&& exception) {
  // commitTasks and blockTasks both use this taskFailed callback. In either case, we just want
  // to mark ourselves broken.

  // The output gate should already have been broken since it wraps all commit tasks that can
  // throw. So, we don't have to report anything here, the exception will already propagate
  // elsewhere. We should block further operations, though.
  if (broken == kj::none) {
    broken = kj::mv(exception);
    if (!outputGate.isBroken()) {
      LOG_PERIODICALLY(
          ERROR, "SQLite actor recorded broken exception without breaking output gate");
    }
  }
}

// =======================================================================================
// ActorCacheInterface implementation

kj::OneOf<kj::Maybe<ActorCacheOps::Value>, kj::Promise<kj::Maybe<ActorCacheOps::Value>>>
ActorSqlite::get(Key key, ReadOptions options) {
  requireNotBroken();

  kj::Maybe<ActorCacheOps::Value> result;
  kv.get(key, [&](ValuePtr value) { result = kj::heapArray(value); });
  return result;
}

kj::OneOf<ActorCacheOps::GetResultList, kj::Promise<ActorCacheOps::GetResultList>> ActorSqlite::get(
    kj::Array<Key> keys, ReadOptions options) {
  requireNotBroken();

  kj::Vector<KeyValuePair> results;
  for (auto& key: keys) {
    kv.get(
        key, [&](ValuePtr value) { results.add(KeyValuePair{kj::mv(key), kj::heapArray(value)}); });
  }
  std::sort(results.begin(), results.end(), [](auto& a, auto& b) { return a.key < b.key; });
  return GetResultList(kj::mv(results));
}

kj::OneOf<kj::Maybe<kj::Date>, kj::Promise<kj::Maybe<kj::Date>>> ActorSqlite::getAlarm(
    ReadOptions options) {
  requireNotBroken();

  bool transactionAlarmDirty = false;
  KJ_IF_SOME(exp, currentTxn.tryGet<ExplicitTxn*>()) {
    transactionAlarmDirty = exp->getAlarmDirty();
  }

  if (haveDeferredDelete && !transactionAlarmDirty) {
    // If an alarm handler is currently running, and a new alarm time has not been set yet, We
    // need to return that there is no alarm.
    return kj::Maybe<kj::Date>(kj::none);
  } else {
    return metadata.getAlarm();
  }
  KJ_UNREACHABLE;
}

kj::OneOf<ActorCacheOps::GetResultList, kj::Promise<ActorCacheOps::GetResultList>> ActorSqlite::
    list(Key begin, kj::Maybe<Key> end, kj::Maybe<uint> limit, ReadOptions options) {
  requireNotBroken();

  kj::Vector<KeyValuePair> results;
  kv.list(begin, end, limit, SqliteKv::FORWARD, [&](KeyPtr key, ValuePtr value) {
    results.add(KeyValuePair{kj::str(key), kj::heapArray(value)});
  });

  // Already guaranteed sorted.
  return GetResultList(kj::mv(results));
}

kj::OneOf<ActorCacheOps::GetResultList, kj::Promise<ActorCacheOps::GetResultList>> ActorSqlite::
    listReverse(Key begin, kj::Maybe<Key> end, kj::Maybe<uint> limit, ReadOptions options) {
  requireNotBroken();

  kj::Vector<KeyValuePair> results;
  kv.list(begin, end, limit, SqliteKv::REVERSE, [&](KeyPtr key, ValuePtr value) {
    results.add(KeyValuePair{kj::str(key), kj::heapArray(value)});
  });

  // Already guaranteed sorted (reversed).
  return GetResultList(kj::mv(results));
}

kj::Maybe<kj::Promise<void>> ActorSqlite::put(
    Key key, Value value, WriteOptions options, SpanParent traceSpan) {
  requireNotBroken();
  // Capture trace span for the output gate lock hold trace.
  currentCommitSpan = kj::mv(traceSpan);
  kv.put(key, value, {.allowUnconfirmed = options.allowUnconfirmed});
  return kj::none;
}

kj::Maybe<kj::Promise<void>> ActorSqlite::put(
    kj::Array<KeyValuePair> pairs, WriteOptions options, SpanParent traceSpan) {
  requireNotBroken();
  // Capture trace span for the output gate lock hold trace.
  currentCommitSpan = kj::mv(traceSpan);
  if (currentTxn.is<NoTxn>()) {
    // If we are not in a transaction, start an ImplicitTxn since that's what would happen on the
    // first write anyway.
    startImplicitTxn();
  }

  KJ_ASSERT(!currentTxn.is<NoTxn>());

  kv.put(pairs, {.allowUnconfirmed = options.allowUnconfirmed});

  return kj::none;
}

kj::OneOf<bool, kj::Promise<bool>> ActorSqlite::delete_(
    Key key, WriteOptions options, SpanParent traceSpan) {
  requireNotBroken();
  // Capture trace span for the output gate lock hold trace.
  currentCommitSpan = kj::mv(traceSpan);

  return kv.delete_(key, {.allowUnconfirmed = options.allowUnconfirmed});
}

kj::OneOf<uint, kj::Promise<uint>> ActorSqlite::delete_(
    kj::Array<Key> keys, WriteOptions options, SpanParent traceSpan) {
  requireNotBroken();
  // Capture trace span for the output gate lock hold trace.
  currentCommitSpan = kj::mv(traceSpan);

  uint count = 0;
  for (auto& key: keys) {
    count += kv.delete_(key, {.allowUnconfirmed = options.allowUnconfirmed});
  }
  return count;
}

kj::Maybe<kj::Promise<void>> ActorSqlite::setAlarm(
    kj::Maybe<kj::Date> newAlarmTime, WriteOptions options, SpanParent traceSpan) {
  requireNotBroken();
  // Capture trace span for the output gate lock hold trace.
  currentCommitSpan = kj::mv(traceSpan);

  // TODO(someday): When deleting alarm data in an otherwise empty database, clear the database to
  // free up resources?

  if (!metadata.setAlarm(newAlarmTime, options.allowUnconfirmed) && haveDeferredDelete) {
    // The handler has set the time again that it runs for. That wrote nothing, but it takes a
    // commit to request the alarm. As for any alarm that isn't earlier than the last one, the
    // request follows the commit, and nobody hears of its failure. The scheduler may have dropped
    // the alarm by then.
    onWrite(options.allowUnconfirmed);
  }

  KJ_IF_SOME(exp, currentTxn.tryGet<ExplicitTxn*>()) {
    exp->setAlarmDirty();
  } else if (haveDeferredDelete) {
    // A transactionSync() can roll back without ending the implicit transaction.
    db->onRollback([this]() { haveDeferredDelete = true; });
    haveDeferredDelete = false;
  }

  return kj::none;
}

kj::OneOf<kj::Own<ActorCacheInterface::Transaction>, kj::Promise<void>> ActorSqlite::
    startTransaction() {
  requireNotBroken();

  KJ_IF_SOME(itxn, currentTxn.tryGet<ImplicitTxn*>()) {
    return itxn->waitForCompletion();
  } else if (!blockTasks.isEmpty()) {
    // We may be starting a nested async transaction (nested within another async transaction).
    // We should wait for any blocking tasks to finish first, otherwise they might accidentally
    // deliver their writes inside the nested transaction, leading to inconsistency if it is rolled
    // back.
    return blockTasks.onEmpty();
  } else {
    return kj::Own<ActorCacheInterface::Transaction>(kj::refcounted<ExplicitTxn>(*this));
  }
}

ActorCacheInterface::DeleteAllResults ActorSqlite::deleteAll(
    WriteOptions options, SpanParent traceSpan, DeleteAllOptions deleteAllOptions) {
  requireNotBroken();
  disableAllowUnconfirmed(options, "deleteAll is not supported");

  // Capture trace span for the output gate lock (deleteAll always requires confirmation).
  currentCommitSpan = kj::mv(traceSpan);

  // kv.deleteAll() clears the database, so we need to save and possibly restore alarm state in
  // the metadata table to maintain behavior from before the deleteAllDeletesAlarm compat flag.
  auto localAlarmState = metadata.getAlarm();

  // deleteAll() cannot be part of a transaction because it deletes the database altogether. So,
  // we have to close our transactions or fail.
  KJ_SWITCH_ONEOF(currentTxn) {
    KJ_CASE_ONEOF(_, NoTxn) {
      // good
    }
    KJ_CASE_ONEOF(implicit, ImplicitTxn*) {
      // Whatever the implicit transaction did, it's about to be blown away anyway. Roll it back
      // so we don't waste time flushing these writes anywhere.
      implicit->rollback();
      currentTxn = NoTxn();
    }
    KJ_CASE_ONEOF(exp, ExplicitTxn*) {
      // Keep in mind:
      //
      //   ctx.storage.transaction(txn => {
      //     txn.deleteAll();          // calls `DurableObjectTransaction::deleteAll()`
      //     ctx.storage.deleteAll();  // calls this method, `ActorSqlite::deleteAll()`
      //   });
      //
      // `DurableObjectTransaction::deleteAll()` throws this exception, since `deleteAll()` is not
      // supported inside a transaction. Under the new SQLite-backed storage system, directly
      // calling `cxt.storage` inside a transaction (as opposed to using the `txn` object) should
      // still be treated as part of the transaction, and so should throw the same thing.
      JSG_FAIL_REQUIRE(Error, "Cannot call deleteAll() within a transaction");
    }
  }

  if (!deleteAllCommitScheduled) {
    // Make sure a commit callback is queued for the deleteAll().
    commitTasks.add(
        outputGate.lockWhile(abortCanceler.wrap(kj::evalLater(
                                 [weakThis = addWeakToThis()]() mutable -> kj::Promise<void> {
      auto& self =
          KJ_REQUIRE_NONNULL(weakThis.tryGet(), "ActorSqlite destroyed before deleteAll() commit");
      // Don't commit if shutdown() has been called.
      self.requireNotBroken();

      self.deleteAllCommitScheduled = false;
      if (self.currentTxn.is<ImplicitTxn*>()) {
        // An implicit transaction is already scheduled, so we'll count on it to perform a commit when it's
        // done. This is particularly important for the case where deleteAll() was called while an alarm
        // is outstanding; resetting the alarm state (below) starts an implicit transaction.
        // We don't want to commit the deletion without that transaction.
        return kj::READY_NOW;
      } else {
        // Use the committer rather than commitCallback() so that alarm scheduling is handled.
        // This is important when deleteAll() deletes an alarm: it detects that
        // committedAlarm moved to kj::none and notifies the scheduler via
        // requestScheduledAlarm(kj::none, ...).
        auto precommitAlarmState =
            self.committer.startPrecommit(self.committer.getCommittedAlarm());
        return self.committer.commit(kj::mv(precommitAlarmState), self.currentCommitSpan.addRef());
      }
    })),
            currentCommitSpan.addRef()));
    deleteAllCommitScheduled = true;
  }

  uint count = kv.deleteAll();

  // Reset alarm state, if necessary.  If no alarm is set, OK to just leave metadata table
  // uninitialized.
  if (localAlarmState != kj::none) {
    if (deleteAllOptions.deleteAlarm) {
      // The caller wants the alarm deleted along with KV data. kv.deleteAll() already wiped the
      // database (including the alarm metadata), so metadata.getAlarm() returns kj::none without
      // creating any tables or rows, and recordCommittedAlarm() below updates the committed alarm
      // and alarmVersion so in-flight commits don't perform stale post-commit alarm scheduling.
      haveDeferredDelete = false;
    } else {
      // TODO(correctness): Since workerd doesn't have a separate durability step, in the unlikely
      // event of a failure here, between deleteAll() and setAlarm(), we could theoretically lose the
      // current alarm state when running under workerd.  Not sure if there's a practical way to avoid
      // this.
      metadata.setAlarm(localAlarmState, options.allowUnconfirmed);
    }
  }
  // A restored alarm is committed together with the deletion. So if it was committed before, it is
  // still the same alarm, and the scheduler doesn't have to be asked for it again. The exception is
  // one that a handler has set to the time that it runs for, see `committedAlarmIsOver`.
  recordCommittedAlarm();

  return {
    .backpressure = kj::none,
    .count = count,
  };
}

void ActorSqlite::abort(const kj::Exception& exception) {
  shutdown(exception);
  committer.abort(exception);
  abortCanceler.cancel(exception);
}

kj::Maybe<ActorCommitter&> ActorSqlite::tryGetCommitter() {
  return committer;
}
kj::Maybe<kj::Date> ActorSqlite::getStoredAlarm() {
  return metadata.getAlarm();
}
bool ActorSqlite::isExplicitTxnOpen() {
  return currentTxn.is<ExplicitTxn*>();
}
bool ActorSqlite::isCommitPending() {
  return currentTxn.is<ImplicitTxn*>() || deleteAllCommitScheduled;
}

void ActorSqlite::deleteFinishedAlarm(SpanParent span) {
  // metadata.setAlarm() doesn't go through the regular write path with a traceSpan parameter.
  currentCommitSpan = kj::mv(span);
  // the safe thing to do is to require confirmation.
  metadata.setAlarm(kj::none, /*allowUnconfirmed=*/false);
  haveDeferredDelete = false;
}

kj::Promise<void> ActorSqlite::deleteAbandonedAlarm() {
  setAlarm(kj::none, {}, nullptr);
  return kj::READY_NOW;
}

kj::Promise<kj::String> ActorSqlite::getCurrentBookmark(SpanParent parentSpan) {
  // This is an ersatz implementation that's good enough for local dev with D1's Session API.
  //
  // The returned bookmark satisfies the properties that D1 cares about:
  //
  // * Later bookmarks sort after earlier bookmarks.  We implement this by incrementing the bookmark
  // * whenever getCurrentBookmark() is called.
  //
  // * Bookmarks from the current workerd session sort after bookmarks from previous sessions.  We
  //   implement this by saving an ersatz bookmark in the SqliteMetadata table.

  requireNotBroken();
  uint64_t bookmark = 0;
  KJ_IF_SOME(b, metadata.getLocalDevelopmentBookmark()) {
    bookmark = b + 1;
  }
  metadata.setLocalDevelopmentBookmark(bookmark);

  // TODO(cleanup): Left-padded number stringification should maybe be in KJ?
  auto paddedHex = [](uint32_t n) {
    kj::FixedArray<char, 8> result;
    for (auto i = 0; i < result.size(); i++) {
      char digit = n % 16;
      n /= 16;
      digit += digit < 10 ? '0' : ('a' - 10);
      result[result.size() - 1 - i] = digit;
    }
    return result;
  };

  // Turn the bookmark into a format matching what Cloudflare's production returns.
  constexpr uint32_t uint32_max = kj::maxValue;
  kj::FixedArray<char, 32> pad;
  pad.fill('0');
  return kj::str(paddedHex(bookmark / uint32_max), '-', paddedHex(bookmark % uint32_max), '-',
      paddedHex(0), '-', pad);
}

void ActorSqlite::TxnCommitRegulator::onError(
    kj::Maybe<int> sqliteErrorCode, kj::StringPtr message) const {
  KJ_IF_SOME(c, sqliteErrorCode) {
    // We cannot `#include <sqlite3.h>` in the same compilation unit as `#include
    // <workerd/io/trace.h>` because the latter includes v8 and v8 seems to conflict with sqlite.
    // So we copy the value of SQLITE_CONSTRAINT from sqlite3.h
    constexpr int SQLITE_CONSTRAINT = 19;
    if (c == SQLITE_CONSTRAINT) {
      JSG_ASSERT(false, Error,
          "Durable Object was reset and rolled back to its last known good state because the "
          "application left the database in a state where constraints were violated: ",
          message);
    }
  }

  // For any other type of error, fall back to the default behavior (throwing a non-JSG exception)
  // as we don't know for sure that the problem is the application's fault.
}

kj::OneOf<kj::Maybe<ActorCacheOps::Value>, kj::Promise<kj::Maybe<ActorCacheOps::Value>>>
ActorSqlite::ExplicitTxn::get(Key key, ReadOptions options) {
  return actorSqlite.get(kj::mv(key), options);
}
kj::OneOf<ActorCacheOps::GetResultList, kj::Promise<ActorCacheOps::GetResultList>> ActorSqlite::
    ExplicitTxn::get(kj::Array<Key> keys, ReadOptions options) {
  return actorSqlite.get(kj::mv(keys), options);
}
kj::OneOf<kj::Maybe<kj::Date>, kj::Promise<kj::Maybe<kj::Date>>> ActorSqlite::ExplicitTxn::getAlarm(
    ReadOptions options) {
  return actorSqlite.getAlarm(options);
}
kj::OneOf<ActorCacheOps::GetResultList, kj::Promise<ActorCacheOps::GetResultList>> ActorSqlite::
    ExplicitTxn::list(Key begin, kj::Maybe<Key> end, kj::Maybe<uint> limit, ReadOptions options) {
  return actorSqlite.list(kj::mv(begin), kj::mv(end), limit, options);
}
kj::OneOf<ActorCacheOps::GetResultList, kj::Promise<ActorCacheOps::GetResultList>> ActorSqlite::
    ExplicitTxn::listReverse(
        Key begin, kj::Maybe<Key> end, kj::Maybe<uint> limit, ReadOptions options) {
  return actorSqlite.listReverse(kj::mv(begin), kj::mv(end), limit, options);
}
kj::Maybe<kj::Promise<void>> ActorSqlite::ExplicitTxn::put(
    Key key, Value value, WriteOptions options, SpanParent traceSpan) {
  return actorSqlite.put(kj::mv(key), kj::mv(value), options, kj::mv(traceSpan));
}
kj::Maybe<kj::Promise<void>> ActorSqlite::ExplicitTxn::put(
    kj::Array<KeyValuePair> pairs, WriteOptions options, SpanParent traceSpan) {
  return actorSqlite.put(kj::mv(pairs), options, kj::mv(traceSpan));
}
kj::OneOf<bool, kj::Promise<bool>> ActorSqlite::ExplicitTxn::delete_(
    Key key, WriteOptions options, SpanParent traceSpan) {
  return actorSqlite.delete_(kj::mv(key), options, kj::mv(traceSpan));
}
kj::OneOf<uint, kj::Promise<uint>> ActorSqlite::ExplicitTxn::delete_(
    kj::Array<Key> keys, WriteOptions options, SpanParent traceSpan) {
  return actorSqlite.delete_(kj::mv(keys), options, kj::mv(traceSpan));
}
kj::Maybe<kj::Promise<void>> ActorSqlite::ExplicitTxn::setAlarm(
    kj::Maybe<kj::Date> newAlarmTime, WriteOptions options, SpanParent traceSpan) {
  return actorSqlite.setAlarm(newAlarmTime, options, kj::mv(traceSpan));
}

}  // namespace workerd
