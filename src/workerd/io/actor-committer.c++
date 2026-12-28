// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include "actor-committer.h"

#include <workerd/jsg/exception.h>
#include <workerd/util/sentry.h>

#include <kj/debug.h>

namespace workerd {

namespace {

// Returns true if a given (set or unset) alarm will fire earlier than another.
bool willFireEarlier(kj::Maybe<kj::Date> alarm1, kj::Maybe<kj::Date> alarm2) {
  // Intuitively, an unset alarm is effectively indistinguishable from an alarm set at infinity.
  return alarm1.orDefault(kj::maxValue) < alarm2.orDefault(kj::maxValue);
}

}  // namespace

kj::Date logDate(kj::Maybe<kj::Date> maybeDate) {
  return maybeDate.orDefault(kj::maxValue);
}

ActorCommitter::ActorCommitter(kj::Function<kj::Promise<void>(SpanParent)> commitCallback,
    Hooks& hooks,
    kj::TaskSet& tasks,
    kj::Maybe<kj::Date> alarm,
    DebugAlarmSync debugAlarmSync)
    : commitCallback(kj::mv(commitCallback)),
      hooks(hooks),
      commitTasks(tasks),
      committedAlarm(alarm),
      lastConfirmedAlarmDbState(alarm),
      // Because we preserve an invariant that scheduled alarms are always at or earlier than
      // persisted db alarm state, it should be OK to populate our idea of the latest scheduled alarm
      // using the current db alarm state.  At worst, it may perform one unnecessary scheduling
      // request in cases where a previous alarm-state-altering transaction failed.
      alarmScheduledNoLaterThan(alarm),
      debugAlarmSync(debugAlarmSync) {}

kj::Promise<void> ActorCommitter::requestScheduledAlarm(
    kj::Maybe<kj::Date> requestedTime, kj::Promise<void> priorTask) {
  // Not using coroutines here, because it's important for correctness in workerd that a
  // synchronously thrown exception in scheduleRun() can escape synchronously to the caller.

  bool movingAlarmLater = willFireEarlier(alarmScheduledNoLaterThan, requestedTime);
  if (movingAlarmLater) {
    // Since we are setting the alarm to be later, we can update alarmScheduledNoLaterThan
    // immediately and still preserve the invariant that the scheduled alarm time is equal to or
    // earlier than the persisted db alarm value.  Doing the immediate update ensures that
    // subsequent invocations of commit() will compare against the correct value in their
    // precommit alarm checks, even if other later-setting requests are still in-flight, without
    // needing to wait for them to complete.
    alarmScheduledNoLaterThan = requestedTime;
  }

  return hooks.scheduleRun(requestedTime, kj::mv(priorTask))
      .then([weakThis = addWeakToThis(), movingAlarmLater, requestedTime]() {
    if (!movingAlarmLater) {
      KJ_REQUIRE_NONNULL(weakThis.tryGet(), "ActorCommitter destroyed before alarm was scheduled")
          .alarmScheduledNoLaterThan = requestedTime;
    }
  });
}

void ActorCommitter::trackLaterAlarmRequest(kj::Promise<void> settled) {
  ++laterAlarmRequestsStarted;
  // Wait for any earlier tracked request too, so `alarmLaterInFlight` resolves only once both
  // finish, even if a scheduler completes a later request before an earlier one.
  auto done = laterAlarmRequestsFinished < laterAlarmRequestsStarted - 1
      ? kj::joinPromises(kj::arr(alarmLaterInFlight.addBranch(), kj::mv(settled)))
      : kj::mv(settled);
  alarmLaterInFlight = kj::mv(done)
                           .then([weakThis = addWeakToThis()]() {
    // Counted before the fork resolves, so that every branch sees it.
    KJ_IF_SOME(self, weakThis.tryGet()) {
      ++self.laterAlarmRequestsFinished;
    }
  }).fork();
}

kj::Promise<void> ActorCommitter::rescheduleTrackedAlarm(kj::Maybe<kj::Date> targetTime) {
  // Issue a single requestScheduledAlarm call, fork it, and use one branch for tracking (with
  // error catching so the chain remains usable) and the other for the caller (which propagates
  // errors). We track it directly here rather than using scheduleLaterAlarm() because callers
  // need that separate uncaught branch.
  auto schedulingPromise = requestScheduledAlarm(targetTime, alarmLaterInFlight.addBranch()).fork();
  // Clear any stale pending time so that when the existing completion handler fires it does not
  // start a redundant scheduleLaterAlarm for the same time that we are already scheduling.
  pendingLaterAlarmTime = kj::none;
  trackLaterAlarmRequest(schedulingPromise.addBranch().catch_([](kj::Exception&& e) {
    // If an exception occurs when scheduling the alarm later, it's OK -- the alarm will
    // eventually fire at the earlier time, and the rescheduling will be retried.
    // We catch here to prevent the chain from breaking on errors.
    LOG_WARNING_PERIODICALLY("NOSENTRY SQLite reschedule later alarm failed", e);
  }));
  commitTasks.add(alarmLaterInFlight.addBranch());
  return schedulingPromise.addBranch();
}

void ActorCommitter::scheduleLaterAlarm(kj::Maybe<kj::Date> newAlarmTime, SpanParent parentSpan) {
  if (alarmLaterIsInFlight) {
    // There's already a move-later request in-flight. Just store the desired time; the in-flight
    // request's completion handler will pick it up and start a new request. This overwrites any
    // previously pending time, which is fine -- only the latest value matters.
    pendingLaterAlarmTime = newAlarmTime;
    return;
  }

  // Requested before the state below changes, so that if scheduleRun() throws synchronously, no
  // request is left in flight that later commits and sync() would wait on forever.
  auto request = requestScheduledAlarm(newAlarmTime, alarmLaterInFlight.addBranch());
  alarmLaterIsInFlight = true;
  auto settled = kj::mv(request)
                     .attach(parentSpan.newChild("actor_sqlite_alarm_sync"_kjc))
                     .catch_([](kj::Exception&& e) {
    // If an exception occurs when scheduling the alarm later, it's OK -- the alarm will
    // eventually fire at the earlier time, and the rescheduling will be retried.
    // We catch here to prevent the chain from breaking on errors.
    LOG_WARNING_PERIODICALLY("NOSENTRY SQLite reschedule later alarm failed", e);
  });
  trackLaterAlarmRequest(kj::mv(settled));

  commitTasks.add(alarmLaterInFlight.addBranch()
                      .then([this]() {
    alarmLaterIsInFlight = false;
    KJ_IF_SOME(nextTime, kj::mv(pendingLaterAlarmTime)) {
      if (!willFireEarlier(committedAlarm, nextTime)) {
        scheduleLaterAlarm(nextTime, nullptr);
      }
    }
  }).catch_([](kj::Exception&& e) {
    // Move-later alarm failures are non-fatal; catch here to prevent taskFailed() from
    // breaking the output gate.
    LOG_WARNING_PERIODICALLY("NOSENTRY SQLite reschedule later alarm drain failed", e);
  }));
}

kj::Promise<void> ActorCommitter::whenCurrentLaterAlarmRequestsFinished() {
  // A commit either started a request, or, if one was in flight, left its time in
  // pendingLaterAlarmTime for the request that starts once that one finishes.
  return whenLaterAlarmRequestsFinished(
      laterAlarmRequestsStarted + (pendingLaterAlarmTime == kj::none ? 0 : 1));
}

kj::Promise<void> ActorCommitter::whenLaterAlarmRequestsFinished(uint64_t count) {
  // The request counted on may never start, e.g. when a commit that moves the alarm earlier drops
  // the pending time. That commit requests its own alarm before it commits.
  if (laterAlarmRequestsFinished >= count ||
      (laterAlarmRequestsFinished == laterAlarmRequestsStarted && !alarmLaterIsInFlight)) {
    return kj::READY_NOW;
  }
  return alarmLaterInFlight.addBranch().then(
      [weakThis = addWeakToThis(), count]() -> kj::Promise<void> {
    KJ_IF_SOME(self, weakThis.tryGet()) {
      return self.whenLaterAlarmRequestsFinished(count);
    }
    return kj::READY_NOW;
  });
}

ActorCommitter::PrecommitAlarmState ActorCommitter::startPrecommit(
    kj::Maybe<kj::Date> alarmToCommit) {
  PrecommitAlarmState state;
  if (pendingCommit == kj::none && willFireEarlier(alarmToCommit, alarmScheduledNoLaterThan)) {
    // We must wait on the `alarmLaterInFlight` promise here, otherwise, if there is an in-flight
    // "move later" alarm task and it fails, our "move earlier" alarm might interleave, succeed,
    // and be followed by a retry of the in-flight "move later" alarm. This happens because "move later"
    // alarms complete after we commit to local SQLite.
    //
    // By waiting on any in-flight "move later" alarm, we correctly serialize our `scheduleRun()`
    // calls to the alarm manager.
    // Clear any pending move-later alarm time. Since we are about to move the alarm
    // earlier, any coalesced later time is now obsolete. This also prevents the
    // scheduleLaterAlarm completion handler from starting a concurrent scheduleRun
    // when it drains pendingLaterAlarmTime after the current in-flight request resolves.
    pendingLaterAlarmTime = kj::none;
    state.schedulingPromise = requestScheduledAlarm(alarmToCommit, alarmLaterInFlight.addBranch());
  }
  return kj::mv(state);
}

void ActorCommitter::recordCommittedAlarm(kj::Maybe<kj::Date> newAlarm) {
  if (newAlarm != committedAlarm) {
    committedAlarm = kj::mv(newAlarm);
    ++alarmVersion;
    if (debugAlarmSync) {
      KJ_LOG(WARNING, "NOSENTRY DEBUG_ALARM: committed alarm changed", logDate(committedAlarm),
          alarmVersion);
    }
  }
}

kj::Promise<void> ActorCommitter::commit(
    ActorCommitter::PrecommitAlarmState precommitAlarmState, SpanParent parentSpan) {
  auto commitSpan = parentSpan.newChild("actor_sqlite_commit"_kjc);

  // We assume that exceptions thrown during commit will propagate to the caller, such that they
  // will ensure cancelDeferredAlarmDeletion() is called, if necessary.

  bool haveAlarmForDebug = false;

  if (debugAlarmSync) {
    KJ_LOG(WARNING, "NOSENTRY DEBUG_ALARM: commit entered", (pendingCommit != kj::none),
        alarmVersion, logDate(committedAlarm));
  }

  KJ_IF_SOME(pending, pendingCommit) {
    // If an earlier commit() invocation is already in the process of updating precommit
    // alarms but has not yet made the commitCallback() call, it should be OK to wait on it to
    // perform the precommit alarm update and db commit for this invocation, too.
    //
    // scheduleCommit() depends on that callback not having started yet: it promises a callback
    // that starts after the call. `pendingCommit` is cleared in the same turn that invokes the
    // callback, so a commit never merges with one whose callback is already in flight.
    kj::Maybe<kj::Date> alarmBeforeMerge;
    if (debugAlarmSync) {
      alarmBeforeMerge = committedAlarm;
      KJ_LOG(WARNING, "NOSENTRY DEBUG_ALARM: Commit merge waiting", logDate(alarmBeforeMerge),
          alarmVersion);
    }
    commitSpan.setTag("merged_with_pending_commit"_kjc, true);
    co_await pending.addBranch();
    if (debugAlarmSync) {
      auto alarmAfterMerge = committedAlarm;
      KJ_LOG(WARNING, "NOSENTRY DEBUG_ALARM: Commit merge resumed", logDate(alarmBeforeMerge),
          logDate(alarmAfterMerge), alarmVersion);
    }
    co_return;
  }

  // There are no pending commits in-flight, so we set up a forked promise that other callers can
  // wait on, to perform the alarm scheduling and database persistence work for all of them.  Note
  // that the fulfiller is owned by this coroutine context, so if an exception is thrown below,
  // the fulfiller's destructor will detect that the stack is unwinding and will automatically
  // propagate the thrown exception to the other waiters.
  auto [promise, fulfiller] = kj::newPromiseAndFulfiller<void>();
  pendingCommit = promise.fork();

  // Wait for the first precommit alarm scheduling request to complete, if any.  This was set up
  // in startPrecommit() and is essentially the first iteration of the below
  // while() loop, but needed to be initiated synchronously before the local database commit to
  // ensure correctness in workerd.
  KJ_IF_SOME(p, precommitAlarmState.schedulingPromise) {
    auto alarmSpan = commitSpan.newChild("actor_sqlite_alarm_sync"_kjc);
    haveAlarmForDebug = true;
    co_await p;
  }

  // While the local db state requires an earlier alarm than is known might be scheduled, issue an
  // alarm update request for the earlier time and wait for it to complete.  This helps ensure
  // that the successfully scheduled alarm time is always earlier or equal to the alarm state in
  // the successfully persisted db.
  int syncIterations = 0;
  auto startAlarmState = committedAlarm;
  while (willFireEarlier(committedAlarm, alarmScheduledNoLaterThan)) {
    auto alarmSpan = commitSpan.newChild("actor_sqlite_alarm_sync"_kjc);
    if (debugAlarmSync) {
      haveAlarmForDebug = true;
      auto currentAlarmState = committedAlarm;
      KJ_LOG(WARNING, "NOSENTRY DEBUG_ALARM: Move earlier loop iteration", syncIterations,
          logDate(currentAlarmState), logDate(alarmScheduledNoLaterThan), alarmVersion);
    }
    // Note that we do not pass alarmLaterInFlight here. We don't need to for the following
    // reasons:
    //
    //  1. We already waited for it in the precommitAlarmState promise above.
    //  2. We set the `pendingCommit` prior to yielding to the event loop earlier, so any subsequent
    //     commits have to wait for us to fulfill the pendingCommit promise. In short, no one could
    //     have started another "move-later" alarm, not until we finish.
    //
    // While we *could* pass the alarmLaterInFlight promise (it wouldn't be incorrect), when
    // calling addBranch() on a resolved ForkedPromise, the continuation would be evaluated on a
    // future turn of the event loop. That means we're going to suspend, even if the promise is
    // ready, which means we'd take a performance hit.
    co_await requestScheduledAlarm(committedAlarm, kj::READY_NOW);
    syncIterations++;
  }
  if (debugAlarmSync && syncIterations > 0) {
    KJ_LOG(WARNING, "NOSENTRY DEBUG_ALARM: Move earlier loop complete", logDate(startAlarmState),
        "ended_with", logDate(committedAlarm), "iterations", syncIterations, alarmVersion);
  }

  // Issue the commitCallback() request to persist the db state, then synchronously clear the
  // pending commit so that the next commit() invocation starts its own set of precommit alarm
  // updates and db commit.
  auto alarmStateForCommit = committedAlarm;

  // Capture the alarm version before going async to detect concurrent alarm changes. If the
  // alarmVersion changes while we are in-flight, we should skip attempting any move-later alarm
  // update.
  auto alarmVersionBeforeAsync = alarmVersion;

  if (debugAlarmSync) {
    KJ_LOG(WARNING, "NOSENTRY DEBUG_ALARM: Captured state before persisting to SQLite async",
        logDate(alarmStateForCommit), alarmVersionBeforeAsync);
  }

  auto commitCallbackPromise = commitCallback(SpanParent(commitSpan));
  pendingCommit = kj::none;

  // Wait for the db to persist.
  co_await commitCallbackPromise;
  lastConfirmedAlarmDbState = alarmStateForCommit;

  if (debugAlarmSync && haveAlarmForDebug) {
    KJ_LOG(WARNING, "NOSENTRY DEBUG_ALARM: Persisted in SQLite", "sqlite_has",
        logDate(alarmStateForCommit), "alarmScheduledNoLaterThan",
        logDate(alarmScheduledNoLaterThan), alarmVersion);
  }

  // Notify any merged commit() requests that the db persistence completed.
  fulfiller->fulfill();

  if (debugAlarmSync) {
    KJ_LOG(WARNING, "NOSENTRY DEBUG_ALARM: Version check", alarmVersionBeforeAsync, alarmVersion,
        "match", (alarmVersion == alarmVersionBeforeAsync));
  }
  // If another commit modified the alarm while we were async, skip post-commit alarm sync.
  //
  // We do this for a few reasons:
  //  1. The other commit will handle its own alarm sync
  //  2. Post-commit syncs are inherently optional (the alarm will self-correct)
  //  3. This coalesces redundant alarm updates for better performance
  //  4. This avoids race conditions where a later commit moved the alarm earlier, requiring a
  //     pre-commit alarm update, and this update may have already been made before we get here.
  if (alarmVersion == alarmVersionBeforeAsync) {
    // No intervening alarm changes, it is safe to schedule a move-later alarm update if needed.
    if (willFireEarlier(alarmScheduledNoLaterThan, alarmStateForCommit)) {
      if (debugAlarmSync) {
        KJ_LOG(WARNING, "NOSENTRY DEBUG_ALARM: Moving alarm later", "sqlite_has",
            logDate(alarmStateForCommit), logDate(alarmScheduledNoLaterThan), alarmVersion);
      }
      scheduleLaterAlarm(alarmStateForCommit, commitSpan);
    }
  }
}

const ActorCommitter::Hooks ActorCommitter::Hooks::DEFAULT = ActorCommitter::Hooks{};

kj::Promise<void> ActorCommitter::Hooks::scheduleRun(
    kj::Maybe<kj::Date> newAlarmTime, kj::Promise<void> priorTask) {
  JSG_FAIL_REQUIRE(Error, "Alarms have not been configured for this Durable Object.");
}

kj::OneOf<ActorCacheInterface::CancelAlarmHandler, ActorCommitter::RunAlarm> ActorCommitter::
    armAlarm(kj::Maybe<kj::Date> localAlarmState,
        kj::Date scheduledTime,
        kj::Date currentTime,
        kj::StringPtr actorId) {
  if (localAlarmState != scheduledTime) {
    if (localAlarmState == lastConfirmedAlarmDbState) {
      // If the local alarm time is already in the past, just run the handler now. This avoids
      // blocking alarm execution on the AlarmManager sync when storage is overloaded. The alarm
      // will either delete itself on success or reschedule on failure.
      if ((willFireEarlier(localAlarmState, currentTime))) {
        auto localAlarmTime = KJ_ASSERT_NONNULL(localAlarmState);
        LOG_WARNING_PERIODICALLY(
            "NOSENTRY SQLite alarm overdue, running despite AlarmManager mismatch", scheduledTime,
            localAlarmTime, currentTime, actorId);
        return RunAlarm{.deferDelete = true, .scheduledTime = localAlarmTime};
      }

      // If there's a clean db time that differs from the requested handler's scheduled time, this
      // run should be canceled.
      if (willFireEarlier(scheduledTime, localAlarmState)) {
        // If the handler's scheduled time is earlier than the clean scheduled time, we may be
        // recovering from a failed db commit or scheduling request, so we need to request that
        // the alarm be rescheduled for the current db time, and tell the caller to wait for
        // successful rescheduling before cancelling the current handler invocation.
        //
        // TODO(perf): If we already have such a rescheduling request in-flight, might want to
        // coalesce with the existing request?
        LOG_WARNING_PERIODICALLY(
            "NOSENTRY SQLite alarm handler canceled with requestScheduledAlarm.", scheduledTime,
            localAlarmState.orDefault(kj::UNIX_EPOCH), actorId);

        return ActorCacheInterface::CancelAlarmHandler{
          .waitBeforeCancel = rescheduleTrackedAlarm(localAlarmState)};
      } else {
        // We have a clean local alarm time that is earlier than the handler's scheduled time,
        // which suggests that either the alarm manager is working with stale data or that local
        // alarm time has somehow gotten out of sync with the scheduled alarm time.

        // We know localAlarmState has a value here because we're in the branch where it's earlier
        // than scheduledTime (not equal, and not later).
        auto localTime = KJ_ASSERT_NONNULL(localAlarmState);

        // Only log if the alarm manager is significantly late (>10 seconds behind SQLite)
        if (scheduledTime - localTime > 10 * kj::SECONDS) {
          LOG_WARNING_PERIODICALLY(
              "NOSENTRY SQLite alarm handler canceled.", scheduledTime, actorId, localTime);
        }

        // Tell the caller to wait for successful rescheduling before cancelling the current
        // handler invocation.
        //
        // We pass kj::READY_NOW because being in this branch (SQLite is ahead of the alarm manager)
        // means there's no recent move-later operation to wait for, so no need for alarmLaterInFlight.
        return ActorCacheInterface::CancelAlarmHandler{
          .waitBeforeCancel = requestScheduledAlarm(localAlarmState, kj::READY_NOW)};
      }
    } else {
      // There's a alarm write that hasn't been set yet pending for a time different than ours --
      // We won't cancel the alarm because it hasn't been confirmed, but we shouldn't delete
      // the pending write.
      return RunAlarm{.deferDelete = false};
    }
  }
  return RunAlarm{.deferDelete = true};
}

}  // namespace workerd
