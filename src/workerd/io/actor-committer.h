// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#pragma once

#include "actor-cache.h"

#include <workerd/io/trace.h>
#include <workerd/util/strong-bool.h>

#include <kj/async.h>
#include <kj/function.h>
#include <kj/time.h>

namespace workerd {

// Whether to log each step of synchronizing the alarm with the alarm scheduler.
WD_STRONG_BOOL(DebugAlarmSync);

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
    // wait on prior to scheduling the new request, as of this writing, this would be the
    // alarmLaterInFlight promise, which tracks any in-flight request to move the alarm "later"
    // than is currently set.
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
      kj::Maybe<kj::Date> alarm,
      DebugAlarmSync debugAlarmSync);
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

  // Requests `targetTime` from the alarm scheduler after any in-flight move-later request,
  // tracking the request in `alarmLaterInFlight` (with errors caught so the chain stays usable)
  // while returning an uncaught branch so the caller observes any scheduling failure.
  kj::Promise<void> rescheduleTrackedAlarm(kj::Maybe<kj::Date> targetTime);

  // Resolves once any currently in-flight move-later request — and any pending one coalesced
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
  // The alarm state for which we last received confirmation that the db was durably stored.
  kj::Maybe<kj::Date> getConfirmedAlarm() const {
    return lastConfirmedAlarmDbState;
  }
  // Increments on every locally committed alarm change.
  uint64_t getAlarmVersion() const {
    return alarmVersion;
  }

 private:
  kj::Function<kj::Promise<void>(SpanParent)> commitCallback;
  Hooks& hooks;
  kj::TaskSet& commitTasks;

  kj::Maybe<kj::Date> committedAlarm;
  kj::Maybe<kj::Date> lastConfirmedAlarmDbState;

  // The latest time we'd expect a scheduled alarm to fire, given the current set of in-flight
  // scheduling requests, without yet knowing if any of them succeeded or failed.  We use this
  // value to maintain the invariant that the scheduled alarm is always equal to or earlier than
  // the alarm value in the persisted database state.
  kj::Maybe<kj::Date> alarmScheduledNoLaterThan;

  // A promise for an in-progress alarm notification update and database commit.
  kj::Maybe<kj::ForkedPromise<void>> pendingCommit;

  // Promise for the latest tracked "move alarm later" operation (and every earlier one), resolving
  // once it finishes and laterAlarmRequestsFinished has counted it. Used to serialize move-earlier
  // and later move-later operations, and waited on by sync().
  kj::ForkedPromise<void> alarmLaterInFlight = kj::Promise<void>(kj::READY_NOW).fork();

  // True when a "move alarm later" request is currently in-flight via scheduleLaterAlarm().
  bool alarmLaterIsInFlight = false;

  // How many move-later requests scheduleLaterAlarm() and armAlarm() have started, and how many of
  // them have finished, successfully or not. sync() counts these rather than waiting for
  // alarmLaterIsInFlight to clear, which may never happen while commits keep moving the alarm
  // later, and can clear while an armAlarm() request is still in flight.
  uint64_t laterAlarmRequestsStarted = 0;
  uint64_t laterAlarmRequestsFinished = 0;

  // When a "move alarm later" request is already in-flight and we need to schedule
  // another one, we store the desired alarm time here. When the in-flight request
  // completes, it checks this variable and starts a new request if needed. The outer
  // Maybe indicates whether there is a pending time at all; the inner Maybe<Date> is
  // the alarm time to set (where kj::none means "clear the alarm").
  kj::Maybe<kj::Maybe<kj::Date>> pendingLaterAlarmTime;

  // Used to detect if another commit modified the alarm while we were async, allowing us to skip
  // redundant post-commit alarm syncs and avoid overwriting a newer commit's alarm.
  uint64_t alarmVersion = 0;

  // Debug flag for tracing alarm synchronization issues for specific namespaces
  DebugAlarmSync debugAlarmSync;

  // Issues a request to the alarm scheduler for the given time, returning a promise that resolves
  // when the request is confirmed.
  kj::Promise<void> requestScheduledAlarm(
      kj::Maybe<kj::Date> requestedTime, kj::Promise<void> priorTask);

  // Schedules a "move alarm later" operation. If no move-later is currently in-flight, starts one
  // immediately. If one is already in-flight, stores the desired time in `pendingLaterAlarmTime`
  // so it will be picked up when the current in-flight operation completes.
  void scheduleLaterAlarm(kj::Maybe<kj::Date> newAlarmTime, SpanParent parentSpan);

  // Tracks a settled move-later request so sync() can wait for it and later requests serialize
  // behind it through alarmLaterInFlight.
  void trackLaterAlarmRequest(kj::Promise<void> settled);

  // Resolves once `count` tracked move-later requests have finished, or once none is in flight.
  kj::Promise<void> whenLaterAlarmRequestsFinished(uint64_t count);
};

// Makes a kj::Maybe<kj::Date> loggable: the date, or kj::maxValue for none.
kj::Date logDate(kj::Maybe<kj::Date> maybeDate);

}  // namespace workerd
