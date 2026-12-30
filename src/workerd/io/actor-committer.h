// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#pragma once

#include "actor-cache.h"

#include <workerd/io/trace.h>

#include <kj/async.h>
#include <kj/function.h>
#include <kj/time.h>

namespace workerd {

// What happens around the local SQLite commits of an actor, whichever way it runs SQLite: the actor's
// alarm is scheduled before a commit that needs it earlier, the embedder makes the commit durable, and
// the alarm is moved later afterwards.
//
// It does not touch the database. Its owner tells it which alarm each commit has.
class ActorCommitter final: public kj::PtrTarget {
 public:
  // Hooks to configure the behavior, right now only used to allow plugging in a backend for alarm
  // operations.
  class Hooks {
   public:
    // Makes a request to the alarm manager to run the alarm handler at the given time, returning
    // a promise that resolves when the scheduling has succeeded. `priorTask` is any work we must
    // wait on prior to scheduling the new request, so that the alarm manager gets the requests one
    // after the other.
    //
    // The default implementation throws, since there is no alarm manager to talk to. An embedder
    // that constructs an actor's storage which can never schedule alarms should override this to
    // throw a JSG error explaining why alarms aren't available in that context, since the default
    // exception is an internal error, not something the application can act on.
    //
    // This may throw synchronously; the caller relies on that to roll back the write that
    // requested the alarm. Don't return a rejected promise instead.
    virtual kj::Promise<void> scheduleRun(
        kj::Maybe<kj::Date> newAlarmTime, kj::Promise<void> priorTask);

    static const Hooks DEFAULT;

    static constexpr inline Hooks& getDefaultHooks() {
      // Hooks has no member variables, so const_cast is acceptable.
      return const_cast<Hooks&>(Hooks::DEFAULT);
    }
  };

  // `commitCallback` makes a local commit durable. `alarm` is the alarm in the database as it was
  // opened. `tasks` gets the background work, which must end before this is destroyed.
  ActorCommitter(kj::Function<kj::Promise<void>(SpanParent)> commitCallback,
      Hooks& hooks,
      kj::TaskSet& tasks,
      kj::Maybe<kj::Date> alarm);
  KJ_DISALLOW_COPY_AND_MOVE(ActorCommitter);

  kj::Weak<ActorCommitter> addWeak() {
    return addWeakToThis();
  }

  struct PrecommitAlarmState {
    // Promise for the completion of precommit alarm scheduling
    kj::Maybe<kj::Promise<void>> schedulingPromise;
  };

  // To be called just before committing the local sqlite db, to synchronously start any necessary
  // alarm scheduling for `alarmToCommit`:
  PrecommitAlarmState startPrecommit(kj::Maybe<kj::Date> alarmToCommit);

  // Updates committedAlarm to the alarm of a local SQLite commit or deleteAll() that just happened,
  // and increments alarmVersion if it changed.
  void recordCommittedAlarm(kj::Maybe<kj::Date> newAlarm);

  // Performs the rest of the asynchronous commit, to be waited on after committing the local
  // sqlite db.  Should be called in the same turn of the event loop as startPrecommit() and passed
  // the state that it returned.
  kj::Promise<void> commit(PrecommitAlarmState precommitAlarmState, SpanParent parentSpan);

  // Requests the committed alarm, which must be confirmed, from the alarm scheduler again, after
  // any tracked request in flight. Tracks the request in `alarmLaterInFlight` (with errors caught
  // so the chain stays usable) while returning an uncaught branch so the caller observes any
  // scheduling failure.
  kj::Promise<void> rescheduleTrackedAlarm();

  // Resolves once any currently in-flight tracked request — and any pending one coalesced
  // behind it — has finished, without waiting for requests queued by later commits.
  kj::Promise<void> whenCurrentLaterAlarmRequestsFinished();

  // Run the alarm handler. `deferDelete` says whether the alarm is to be deleted once the handler
  // succeeds, which it isn't if a newer one, not confirmed yet, has replaced it. When set,
  // `scheduledTime` overrides the scheduler's timestamp with the authoritative alarm time stored
  // in SQLite (used when an overdue alarm runs despite a timestamp mismatch).
  struct RunAlarm {
    bool deferDelete;
    kj::Maybe<kj::Date> scheduledTime = kj::none;
  };
  // Decides whether to run the handler for an alarm that the scheduler has for `scheduledTime`, when
  // the database has `localAlarm`. See ActorCacheInterface::armAlarmHandler().
  kj::OneOf<ActorCacheInterface::CancelAlarmHandler, RunAlarm> armAlarm(
      kj::Maybe<kj::Date> localAlarm,
      kj::Date scheduledTime,
      kj::Date currentTime,
      kj::StringPtr actorId);

  // The alarm state as of the last local SQLite commit (or wipe by deleteAll()). Unlike the
  // database's, this excludes uncommitted writes in open transactions and savepoints.
  kj::Maybe<kj::Date> getCommittedAlarm() const {
    return committedAlarm;
  }
  // Whether every local commit that changed the alarm is confirmed to be durable. If not, the actor
  // may come back with an older alarm.
  bool isAlarmConfirmed() const {
    return confirmedAlarmVersion == alarmVersion;
  }

  // Synchronously cancels in-flight alarm scheduling requests and pending commit merges, and
  // prevents new alarm requests or commit callbacks from starting.
  void abort(const kj::Exception& exception);

 private:
  kj::Function<kj::Promise<void>(SpanParent)> commitCallback;
  Hooks& hooks;
  kj::TaskSet& commitTasks;

  kj::Maybe<kj::Date> committedAlarm;

  // Every locally committed alarm change has its own version. Its time doesn't tell whether an
  // alarm is still the same: the actor may have changed it and set it back since.
  uint64_t alarmVersion = 0;

  // The version in the last commit that is confirmed to be durable.
  uint64_t confirmedAlarmVersion = 0;

  // The version that the scheduler was last asked for, whether or not it has succeeded.
  uint64_t requestedAlarmVersion = 0;

  struct CommittedAlarm {
    kj::Maybe<kj::Date> time;
    uint64_t version;
  };

  // A confirmed alarm that is requested once the request in flight has finished, even if a later
  // one is committed by then, whose confirmation may take long. No alarm committed since is
  // earlier.
  kj::Maybe<CommittedAlarm> parkedAlarm;

  // The latest time we'd expect a scheduled alarm to fire, given the current set of in-flight
  // scheduling requests, without yet knowing if any of them succeeded or failed.  We use this
  // value to maintain the invariant that the scheduled alarm is always equal to or earlier than
  // the alarm value in the persisted database state.
  kj::Maybe<kj::Date> alarmScheduledNoLaterThan;

  // Numbers the requests to the alarm scheduler. One that moves the alarm later changes
  // `alarmScheduledNoLaterThan` when it is made. Any other changes it when it finishes, but only if
  // it is still the latest.
  uint64_t latestAlarmRequest = 0;

  // Set by abort(). Declared alongside `abortCanceler` before `alarmLaterInFlight` so normal
  // destruction drops `alarmLaterInFlight` first.
  kj::Maybe<kj::Exception> abortException;
  kj::Canceler abortCanceler;

  // A promise for an in-progress alarm notification update and database commit.
  kj::Maybe<kj::ForkedPromise<void>> pendingCommit;

  // Promise for the latest tracked request for an alarm that is committed already (and every
  // earlier one), resolving once it finishes and laterAlarmRequestsFinished has counted it. Every
  // later request waits for it, and so does sync(). Most of these move the alarm later, since a
  // commit that needs an earlier one requests it first.
  kj::ForkedPromise<void> alarmLaterInFlight = kj::Promise<void>(kj::READY_NOW).fork();

  // True while a request that requestInBackground() made is in flight. An alarm that is confirmed
  // meanwhile waits in `parkedAlarm`.
  bool alarmLaterIsInFlight = false;

  // How many tracked requests have started, and how many of them have finished, successfully or
  // not. sync() counts these rather than waiting for alarmLaterIsInFlight to clear, which may never
  // happen while commits keep changing the alarm, and can clear while an armAlarm() request is
  // still in flight.
  uint64_t laterAlarmRequestsStarted = 0;
  uint64_t laterAlarmRequestsFinished = 0;

  // Issues a request to the alarm scheduler for the given time, returning a promise that resolves
  // when the request is confirmed. `priorTask` must be a branch of `alarmLaterInFlight`, unless no
  // other request can be in flight.
  kj::Promise<void> requestScheduledAlarm(
      kj::Maybe<kj::Date> requestedTime, kj::Promise<void> priorTask);

  // The same for the committed alarm.
  kj::Promise<void> requestCommittedAlarm(kj::Promise<void> priorTask);

  // Requests the committed alarm in the background, if it is confirmed and hasn't been requested
  // yet.
  void requestConfirmedAlarm(SpanParent parentSpan);

  // Requests a confirmed alarm in the background. If such a request is in flight, that happens once
  // it has finished.
  void requestInBackground(CommittedAlarm alarm, SpanParent parentSpan);

  // Tracks a request (catching and logging errors so the chain stays usable) so sync() can wait for
  // it and later requests serialize behind it through alarmLaterInFlight.
  void trackLaterAlarmRequest(kj::Promise<void> request);

  // Resolves once `count` tracked requests have finished, or once none is in flight.
  kj::Promise<void> whenLaterAlarmRequestsFinished(uint64_t count);
};

}  // namespace workerd
