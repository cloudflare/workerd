// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#pragma once

#include "actor-cache.h"
#include "actor-committer.h"

#include <workerd/io/io-gate.h>
#include <workerd/io/trace.h>

namespace workerd {

// The storage of an actor that has a local SQLite database, whichever way SQLite runs: what happens
// around the handler of the actor's alarm, sync(), and shutting down. Together with ActorCommitter,
// this is all of the storage that doesn't touch the database.
class ActorSqliteBase: public ActorCacheInterface {
 public:
  // Whether there is something to commit, or a transaction open that may have.
  bool isCommitScheduled() {
    return isExplicitTxnOpen() || isCommitPending();
  }

  // Schedules a commit without writing to the database, treating the call as a write that requires
  // confirmation: `commitCallback` is invoked even if nothing else was written, and the output
  // gate waits for it as it does for such a write. This is for an embedder whose `commitCallback`
  // also makes durable some state that it keeps outside the database. The embedder calls this after
  // changing that state.
  //
  // `commitCallback` is always invoked after this call returns, even if a commit is already in
  // flight: only a callback that starts after the embedder's change is sure to cover it.
  //
  // The returned promise resolves when the commit completes, unless an explicit transaction is open,
  // in which case it may resolve at once: the application may be waiting for this promise before it
  // ends the transaction.
  //
  // Throws synchronously if the actor is broken. No commit is scheduled then and the output gate
  // is not locked, so an embedder that must not release output for its change has to break the
  // gate itself.
  //
  // `traceSpan` is the parent of the commit's spans, as for a write.
  virtual kj::Promise<void> scheduleCommit(SpanParent traceSpan) = 0;

  kj::Maybe<kj::Promise<void>> evictStale(kj::Date now) override;
  void shutdown(kj::Maybe<const kj::Exception&> maybeException) override;
  kj::OneOf<CancelAlarmHandler, RunAlarmHandler> armAlarmHandler(kj::Date scheduledTime,
      SpanParent parentSpan,
      kj::Date currentTime,
      bool noCache = false,
      kj::StringPtr actorId = "") override;
  void cancelDeferredAlarmDeletion() override;
  kj::Promise<kj::Maybe<kj::Date>> abandonAlarm(kj::Date scheduledTime) override;
  kj::Maybe<kj::Promise<void>> onNoPendingFlush(SpanParent parentSpan) override;
  kj::Promise<void> waitForBookmark(kj::StringPtr bookmark, SpanParent parentSpan) override;

 protected:
  explicit ActorSqliteBase(OutputGate& outputGate): outputGate(outputGate) {}

  OutputGate& outputGate;

  // Set once the storage can no longer be used.
  kj::Maybe<kj::Exception> broken;

  // State for tracking completion of all commits (both confirmed and unconfirmed) for implementing
  // sync() in onNoPendingFlush.
  //
  // If this can hold something that uses members of a subclass, the subclass's destructor must reset
  // it, since those are destroyed first.
  kj::ForkedPromise<void> lastCommit = kj::Promise<void>(kj::READY_NOW).fork();

  // We need to track some additional alarm state to guarantee at-least-once alarm delivery:
  // Within an alarm handler, we want the observable alarm state to look like the running alarm
  // was deleted at the start of the handler (when armAlarmHandler() is called), but we don't
  // actually want to persist that deletion until after the handler has successfully completed.
  bool haveDeferredDelete = false;

  void requireNotBroken();
  ActorCommitter& getCommitter();

  // Tells the committer which alarm a local commit has. To be called right after the commit.
  void recordCommittedAlarm();

  // None if the database hasn't been opened.
  virtual kj::Maybe<ActorCommitter&> tryGetCommitter() = 0;
  // The alarm that the database has, including one that isn't committed.
  virtual kj::Maybe<kj::Date> getStoredAlarm() = 0;
  virtual bool isExplicitTxnOpen() = 0;
  // Whether something is written that lastCommit doesn't cover, outside of an explicit transaction.
  virtual bool isCommitPending() = 0;

  // Deletes the alarm, whose handler has succeeded, and clears haveDeferredDelete with it. `span` is
  // the parent of the commit's spans.
  virtual void deleteFinishedAlarm(SpanParent span) = 0;
  // Deletes the alarm, which was given up. The caller waits for the commit, which must be pending or
  // done once the result resolves.
  virtual kj::Promise<void> deleteAbandonedAlarm() = 0;

 private:
  // Trace span for the deferred alarm deletion, captured from armAlarmHandler and used when the
  // alarm is actually deleted, which is an internal write that has no span of its own.
  SpanParent deferredAlarmSpan = nullptr;

  // Whether the next local commit that has an alarm has a new one, even if its time is that of the
  // last commit's. That is so if the last commit's alarm is the one whose handler runs, or if the
  // actor had already changed it, without committing that, when the scheduler ran an outdated one.
  bool committedAlarmIsOver = false;

  // Some state only used for tracking calling invariants.
  bool inAlarmHandler = false;

  // Backs the `kj::Own<void>` returned by `armAlarmHandler()`, which points to this object, but with
  // a disposer that deletes the alarm rather than the whole object.
  class DeferredAlarmDeleter;

  // Called when DeferredAlarmDeleter is destroyed, to delete alarm if not reset or cancelled during
  // handler.
  void maybeDeleteDeferredAlarm();
};

}  // namespace workerd
