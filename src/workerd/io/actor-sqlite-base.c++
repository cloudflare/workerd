// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include "actor-sqlite-base.h"

#include <workerd/util/sentry.h>

#include <kj/debug.h>

namespace workerd {

void ActorSqliteBase::requireNotBroken() {
  KJ_IF_SOME(e, broken) {
    kj::throwException(e.clone());
  }
}

ActorCommitter& ActorSqliteBase::getCommitter() {
  KJ_IF_SOME(committer, tryGetCommitter()) {
    return committer;
  }
  // It may have failed to open.
  requireNotBroken();
  KJ_FAIL_REQUIRE("the database is not open");
}

void ActorSqliteBase::recordCommittedAlarm() {
  auto& committer = getCommitter();
  if (committedAlarmIsOver && !haveDeferredDelete) {
    // The actor has set or deleted its alarm since the last commit. To the actor, the one of that
    // commit was gone by then, and the scheduler drops the one that it has run. So if there is an
    // alarm, it is another one, even if it has the same time. It is requested once this commit is
    // confirmed, and that also holds if the handler fails after the commit, like for an alarm with
    // another time.
    committedAlarmIsOver = false;
    committer.recordCommittedAlarm(kj::none);
  }
  committer.recordCommittedAlarm(getStoredAlarm());
}

kj::Maybe<kj::Promise<void>> ActorSqliteBase::evictStale(kj::Date now) {
  // This implementation never needs to apply backpressure.
  return kj::none;
}

void ActorSqliteBase::shutdown(kj::Maybe<const kj::Exception&> maybeException) {
  // TODO(cleanup): Logic copied from ActorCache::shutdown(). Should they share somehow?

  if (broken == kj::none) {
    auto exception = [&]() {
      KJ_IF_SOME(e, maybeException) {
        // We were given an exception, use it.
        return e.clone();
      }

      // Use the direct constructor so that we can reuse the constexpr message variable for testing.
      auto exception = kj::Exception(kj::Exception::Type::DISCONNECTED, __FILE__, __LINE__,
          kj::heapString(ActorCache::SHUTDOWN_ERROR_MESSAGE));

      // Add trace info sufficient to tell us which operation caused the failure.
      exception.addTraceHere();
      exception.addTrace(__builtin_return_address(0));
      return exception;
    }();

    // Any scheduled flushes will fail once `flushImpl()` is invoked and notices that
    // `maybeTerminalException` has a value. Any in-flight flushes will continue to run in the
    // background. Remember that these in-flight flushes may or may not be awaited by the worker,
    // but they still hold the output lock as long as `allowUnconfirmed` wasn't used.
    broken.emplace(kj::mv(exception));

    // We explicitly do not schedule a flush to break the output gate. This means that if a request
    // is ongoing after the actor cache is shutting down, the output gate is only broken if they
    // had to send a flush after shutdown, either from a scheduled flush or a retry after failure.
  } else {
    // We've already experienced a terminal exception either from shutdown or OOM, there should
    // already be a flush scheduled that will break the output gate.
  }
}

class ActorSqliteBase::DeferredAlarmDeleter: public kj::Disposer {
 public:
  void disposeImpl(void* pointer) const override {
    reinterpret_cast<ActorSqliteBase*>(pointer)->maybeDeleteDeferredAlarm();
  }
};

kj::OneOf<ActorSqliteBase::CancelAlarmHandler, ActorSqliteBase::RunAlarmHandler> ActorSqliteBase::
    armAlarmHandler(kj::Date scheduledTime,
        SpanParent parentSpan,
        kj::Date currentTime,
        bool noCache,
        kj::StringPtr actorId) {
  KJ_ASSERT(!inAlarmHandler);

  if (haveDeferredDelete) {
    // Unlikely to happen, unless caller is starting new alarm handler before previous alarm
    // handler cleanup has completed.
    LOG_WARNING_ONCE("expected previous alarm handler to be cleaned up");
  }

  KJ_SWITCH_ONEOF(getCommitter().armAlarm(getStoredAlarm(), scheduledTime, currentTime, actorId)) {
    KJ_CASE_ONEOF(cancel, CancelAlarmHandler) {
      return kj::mv(cancel);
    }
    KJ_CASE_ONEOF(run, ActorCommitter::RunAlarm) {
      haveDeferredDelete = run.deferDelete;
      // Without a deferred delete, the actor has changed the alarm. If it hasn't committed that,
      // the handler may still undo it.
      committedAlarmIsOver =
          run.deferDelete || getCommitter().getCommittedAlarm() != getStoredAlarm();
      if (run.deferDelete) deferredAlarmSpan = kj::mv(parentSpan);
      inAlarmHandler = true;
      static const DeferredAlarmDeleter disposer;
      return RunAlarmHandler{
        .deferredDelete = kj::Own<void>(this, disposer), .scheduledTime = run.scheduledTime};
    }
  }
  KJ_UNREACHABLE;
}

void ActorSqliteBase::cancelDeferredAlarmDeletion() {
  if (!inAlarmHandler) {
    // Pretty sure this can't happen.
    LOG_WARNING_ONCE("expected to be in alarm handler when trying to cancel deleted alarm");
  }
  haveDeferredDelete = false;
  // The retry also covers an alarm that the handler has set to the same time, but that isn't
  // committed yet. One that is committed is requested anyway, see recordCommittedAlarm().
  committedAlarmIsOver = false;
}

void ActorSqliteBase::maybeDeleteDeferredAlarm() {
  if (!inAlarmHandler) {
    // Pretty sure this can't happen.
    LOG_WARNING_ONCE("expected to be in alarm handler when trying to delete alarm");
  }
  inAlarmHandler = false;

  if (!haveDeferredDelete) return;

  // If we have reached this point, the client is destroying its DeferredAlarmDeleter at the end
  // of an alarm handler run, and deletion hasn't been cancelled, indicating that the handler
  // returned success.
  auto span = kj::mv(deferredAlarmSpan);
  deferredAlarmSpan = nullptr;

  // If the output gate has somehow broken in the interim, attempting to write the deletion here
  // will cause the DeferredAlarmDeleter destructor to throw, which the caller probably isn't
  // expecting.  So we'll skip the deletion attempt, and let the caller detect the gate
  // brokenness through other means.
  if (broken == kj::none) {
    deleteFinishedAlarm(kj::mv(span));
  } else {
    haveDeferredDelete = false;
  }
}

kj::Promise<kj::Maybe<kj::Date>> ActorSqliteBase::abandonAlarm(kj::Date scheduledTime) {
  // Called when AlarmManager has given up retrying an alarm after too many counted failures.
  // Wait for any in-flight storage commits before inspecting the alarm so we neither dirty-read an
  // uncommitted write nor clear a commit that is about to replace the alarm.
  auto& committer = getCommitter();
  do {
    requireNotBroken();
    KJ_REQUIRE(
        !isExplicitTxnOpen(), "abandonAlarm() cannot run while an explicit transaction is open");
    if (inAlarmHandler) {
      // Shouldn't happen -- AlarmManager shouldn't call abandonAlarm while a handler is running.
      LOG_WARNING_ONCE("abandonAlarm called while alarm handler is still running");
      co_return kj::none;
    }
    co_await KJ_ASSERT_NONNULL(onNoPendingFlush(nullptr));
  } while (isCommitPending() || !committer.isAlarmConfirmed());

  requireNotBroken();
  KJ_REQUIRE(
      !isExplicitTxnOpen(), "abandonAlarm() cannot run while an explicit transaction is open");
  if (inAlarmHandler) {
    LOG_WARNING_ONCE("abandonAlarm called while alarm handler is still running");
    co_return kj::none;
  }

  KJ_IF_SOME(storedTime, getStoredAlarm()) {
    if (storedTime != scheduledTime) {
      // The actor holds a different committed alarm. Push it to the alarm scheduler before
      // replying so the scheduler's stored row cannot stay stuck at `scheduledTime` (for instance
      // if an earlier move-later sync failed or an overdue alarm bypassed sync in
      // armAlarmHandler()).
      co_await committer.rescheduleTrackedAlarm();
      co_return storedTime;
    }
    co_await deleteAbandonedAlarm();
    // Wait until clearing the alarm from SQLite has durably committed. If the commit fails, the
    // error propagates so AlarmManager retries rather than treating the alarm as cleared.
    co_await KJ_ASSERT_NONNULL(onNoPendingFlush(nullptr));
  }

  // The actor has no alarm: it cleared it above, or the scheduler ran this one from an entry that
  // outlived it, e.g. because the actor was aborted after committing the alarm's deletion and
  // before telling the scheduler. Delete the entry before replying, or the scheduler runs the alarm
  // from it again. The commit above requests the deletion too, but doesn't wait for it and drops
  // its failure.
  co_await committer.rescheduleTrackedAlarm();
  co_return kj::none;
}

kj::Maybe<kj::Promise<void>> ActorSqliteBase::onNoPendingFlush(SpanParent parentSpan) {
  // This implements sync().
  //
  // sync() should wait for ALL writes (both confirmed and unconfirmed) that are outstanding at the
  // time sync() is called. We use lastCommit which keeps track of the most recent commit to be
  // formed. We join with the outputGate because there are a lot of edge cases where we break the
  // output gate and it's easiest to catch all of those instances here rather than updating
  // everything to also break lastCommit.
  //
  // sync() also waits for the alarm scheduler to have the alarm as of that commit. A commit that
  // moves the alarm later requests the new time only once it has committed, so lastCommit can
  // resolve first. Until that request finishes, the scheduler may have only the earlier alarm. Once
  // that alarm's handler completes, or aborts without a retry, the scheduler drops it, so if the
  // request is then canceled, e.g. by an abort, or fails, the new alarm is left only in the
  // database.
  //
  // If a commit moves the alarm earlier before that request starts, the request is dropped, since
  // that commit requests its own alarm first. A later alarm replaces the requested one only once
  // its commit is confirmed. sync() doesn't wait for requests that later commits add, because the
  // alarm may keep changing.
  //
  // When the database has no alarm, sync() doesn't wait for the scheduler: if the scheduler still
  // runs an alarm that the database no longer has, armAlarmHandler() cancels its handler and
  // requests the deletion again.
  kj::Promise<void> committed = lastCommit.addBranch();
  KJ_IF_SOME(c, tryGetCommitter()) {
    if (c.getCommittedAlarm() != kj::none || getStoredAlarm() != kj::none) {
      committed = committed.then([weakCommitter = c.addWeak()]() -> kj::Promise<void> {
        KJ_IF_SOME(committer, weakCommitter.tryGet()) {
          if (committer.getCommittedAlarm() != kj::none) {
            return committer.whenCurrentLaterAlarmRequestsFinished();
          }
        }
        return kj::READY_NOW;
      });
    }
  }
  return kj::joinPromisesFailFast(kj::arr(kj::mv(committed), outputGate.wait(kj::mv(parentSpan))));
}

kj::Promise<void> ActorSqliteBase::waitForBookmark(kj::StringPtr bookmark, SpanParent parentSpan) {
  // This is an ersatz implementation that's good enough for local dev with D1's Session API.
  requireNotBroken();
  return kj::READY_NOW;
}

}  // namespace workerd
