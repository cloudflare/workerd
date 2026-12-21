// Copyright (c) 2023 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#pragma once

#include "actor-cache.h"

#include <workerd/io/trace.h>
#include <workerd/util/sqlite-kv.h>
#include <workerd/util/sqlite-metadata.h>

namespace workerd {

// An implementation of ActorCacheOps that is backed by SqliteKv.
class ActorSqlite final: public ActorCacheInterface, private kj::TaskSet::ErrorHandler {
  // TODO(perf): This interface is not designed ideally for wrapping SqliteKv. In particular, we
  //   end up allocating extra copies of all the results. It would be nicer if we could actually
  //   parse the V8-serialized values directly from the blob pointers that SQLite spits out.
  //   However, that probably requires rewriting `DurableObjectStorageOperations`. For now, hooking
  //   here is easier and not too costly.

 public:
  // Hooks to configure ActorSqlite behavior, right now only used to allow plugging in a backend
  // for alarm operations.
  class Hooks {
   public:
    // Makes a request to the alarm manager to run the alarm handler at the given time, returning
    // a promise that resolves when the scheduling has succeeded. `priorTask` is any work we must
    // wait on prior to scheduling the new request, as of this writing, this would be the
    // alarmLaterInFlight promise, which tracks any in-flight request to move the alarm "later"
    // than is currently set.
    //
    // The default implementation throws, since there is no alarm manager to talk to. An embedder
    // that constructs an ActorSqlite which can never schedule alarms should override this to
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

  // Constructs ActorSqlite, arranging to honor the output gate, that is, any writes to the
  // database which occur without any `await`s in between will automatically be combined into a
  // single atomic write. This is accomplished using transactions. In addition to ensuring
  // atomicity, this tends to improve performance, as SQLite is able to coalesce writes across
  // statements that modify the same page.
  //
  // `commitCallback` will be invoked after committing a transaction. The output gate will block on
  // the returned promise. This can be used e.g. when the database needs to be replicated to other
  // machines before being considered durable.
  explicit ActorSqlite(kj::Own<SqliteDatabase> dbParam,
      OutputGate& outputGate,
      kj::Function<kj::Promise<void>(SpanParent)> commitCallback,
      Hooks& hooks = Hooks::getDefaultHooks(),
      bool debugAlarmSync = false);

  bool isCommitScheduled() {
    return !currentTxn.is<NoTxn>() || deleteAllCommitScheduled;
  }

  // Schedules a commit without writing to the database, treating the call as a write that requires
  // confirmation: `commitCallback` is invoked even if nothing else was written, and the output
  // gate waits for it as it does for such a write. If no transaction is open, an implicit
  // transaction is started. This is for an embedder whose `commitCallback` also makes durable some
  // state that it keeps outside the database. The embedder calls this after changing that state.
  //
  // `commitCallback` is always invoked after this call returns, even if a commit is already in
  // flight: only a callback that starts after the embedder's change is sure to cover it.
  //
  // The returned promise resolves when the commit completes. In an explicit transaction, it
  // resolves immediately instead, because the application may be waiting for this promise before
  // it ends the transaction. The commit then happens when the outermost transaction ends. If that
  // transaction's commit starts after this call, it is the one. Otherwise a commit is scheduled
  // when the transaction is destroyed: it rolled back, which doesn't undo the embedder's change, or
  // failed to commit, or its commit had already started.
  //
  // Throws synchronously if the actor is broken. No commit is scheduled then and the output gate
  // is not locked, so an embedder that must not release output for its change has to break the
  // gate itself. If the actor instead breaks after the call, before the explicit transaction it
  // was made in ends, the commit can't be scheduled either, and the output gate is broken when
  // the transaction is destroyed.
  //
  // `traceSpan` is the parent of the commit's spans, as for a write.
  kj::Promise<void> scheduleCommit(SpanParent traceSpan);

  // Prevents the current transaction from being committed until `promise` resolves. This is used
  // when storing an external capability that requires performing some async RPC to obtain the
  // token -- the transaction must be held open until the token is obtained and stored.
  //
  // For implicit transactions (or explicit synchronous transactions nested within an implicit
  // transaction), extending the transaction lifetime may mean that several independent events get
  // coalesced into a single transaction that normally wouldn't. That's fine, as long as the output
  // gate stays closed until the commit actually happens.
  //
  // For explicit, asynchronous transactions, the input gate is locked until the transaction
  // completes. This just means that the promise extends the input gate lock, preventing any other
  // events from arriving until the transaction can finish.
  //
  // If no transaction is currently open, an implicit transaction is started.
  //
  // NOTE: It's important that canceling this promise early cancels all work as this means the
  //   transaction is being rolled back.
  void blockTransaction(kj::Promise<void> promise) override;

  kj::Maybe<SqliteDatabase&> getSqliteDatabase() override {
    return *db;
  }

  kj::Maybe<SqliteKv&> getSqliteKv() override {
    requireNotBroken();
    return kv;
  }

  kj::OneOf<kj::Maybe<Value>, kj::Promise<kj::Maybe<Value>>> get(
      Key key, ReadOptions options) override;
  kj::OneOf<GetResultList, kj::Promise<GetResultList>> get(
      kj::Array<Key> keys, ReadOptions options) override;
  kj::OneOf<kj::Maybe<kj::Date>, kj::Promise<kj::Maybe<kj::Date>>> getAlarm(
      ReadOptions options) override;
  kj::OneOf<GetResultList, kj::Promise<GetResultList>> list(
      Key begin, kj::Maybe<Key> end, kj::Maybe<uint> limit, ReadOptions options) override;
  kj::OneOf<GetResultList, kj::Promise<GetResultList>> listReverse(
      Key begin, kj::Maybe<Key> end, kj::Maybe<uint> limit, ReadOptions options) override;
  kj::Maybe<kj::Promise<void>> put(
      Key key, Value value, WriteOptions options, SpanParent traceSpan) override;
  kj::Maybe<kj::Promise<void>> put(
      kj::Array<KeyValuePair> pairs, WriteOptions options, SpanParent traceSpan) override;
  kj::OneOf<bool, kj::Promise<bool>> delete_(
      Key key, WriteOptions options, SpanParent traceSpan) override;
  kj::OneOf<uint, kj::Promise<uint>> delete_(
      kj::Array<Key> keys, WriteOptions options, SpanParent traceSpan) override;
  kj::Maybe<kj::Promise<void>> setAlarm(
      kj::Maybe<kj::Date> newAlarmTime, WriteOptions options, SpanParent traceSpan) override;
  // See ActorCacheOps.

  kj::OneOf<kj::Own<ActorCacheInterface::Transaction>, kj::Promise<void>> startTransaction()
      override;
  DeleteAllResults deleteAll(
      WriteOptions options, SpanParent traceSpan, DeleteAllOptions deleteAllOptions = {}) override;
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
  kj::Promise<kj::String> getCurrentBookmark(SpanParent parentSpan) override;
  kj::Promise<void> waitForBookmark(kj::StringPtr bookmark, SpanParent parentSpan) override;
  // See ActorCacheInterface

 private:
  kj::Own<SqliteDatabase> db;
  OutputGate& outputGate;
  kj::Function<kj::Promise<void>(SpanParent)> commitCallback;
  Hooks& hooks;
  SqliteKv kv;
  SqliteMetadata metadata;

  // Define a SqliteDatabase::Regulator that is similar to TRUSTED but turns certain SQLite errors
  // into application errors as appropriate when committing an implicit transaction.
  class TxnCommitRegulator: public SqliteDatabase::Regulator {
   public:
    void onError(kj::Maybe<int> sqliteErrorCode, kj::StringPtr message) const override;
  };
  static constexpr TxnCommitRegulator TRUSTED_TXN_COMMIT;

  SqliteDatabase::Statement beginTxn = db->prepare("BEGIN TRANSACTION");
  SqliteDatabase::Statement commitTxn = db->prepare(TRUSTED_TXN_COMMIT, "COMMIT TRANSACTION");

  kj::Maybe<kj::Exception> broken;

  struct NoTxn {};

  class ImplicitTxn {
   public:
    explicit ImplicitTxn(ActorSqlite& parent);
    ~ImplicitTxn() noexcept(false);
    KJ_DISALLOW_COPY_AND_MOVE(ImplicitTxn);

    void commit();
    void rollback();

    void setSomeWriteConfirmed(bool someWriteConfirmed);
    bool isSomeWriteConfirmed() const;

    kj::Promise<void> waitForCompletion();

   private:
    ActorSqlite& parent;

    bool committed = false;

    // True if any of the writes in this commit are confirmed writes.
    bool someWriteConfirmed = false;

    struct CompletionPaf {
      kj::Own<kj::PromiseFulfiller<void>> fulfiller;
      kj::ForkedPromise<void> promise;

      CompletionPaf(kj::PromiseFulfillerPair<void> paf = kj::newPromiseAndFulfiller<void>())
          : fulfiller(kj::mv(paf.fulfiller)),
            promise(paf.promise.fork()) {}
      ~CompletionPaf() noexcept(false) {
        fulfiller->fulfill();
      }
    };

    // Initialized if waitForCompletion() is ever called.
    kj::Maybe<CompletionPaf> completionPaf;
  };

  class ExplicitTxn: public ActorCacheInterface::Transaction, public kj::Refcounted {
   public:
    ExplicitTxn(ActorSqlite& actorSqlite);
    ~ExplicitTxn() noexcept(false);
    KJ_DISALLOW_COPY_AND_MOVE(ExplicitTxn);

    bool getAlarmDirty();
    void setAlarmDirty();

    void setSomeWriteConfirmed(bool someWriteConfirmed);
    bool isSomeWriteConfirmed() const;

    kj::Maybe<kj::Promise<void>> commit() override;
    kj::Promise<void> rollback() override;
    // Implements ActorCacheInterface::Transaction.

    kj::OneOf<kj::Maybe<Value>, kj::Promise<kj::Maybe<Value>>> get(
        Key key, ReadOptions options) override;
    kj::OneOf<GetResultList, kj::Promise<GetResultList>> get(
        kj::Array<Key> keys, ReadOptions options) override;
    kj::OneOf<kj::Maybe<kj::Date>, kj::Promise<kj::Maybe<kj::Date>>> getAlarm(
        ReadOptions options) override;
    kj::OneOf<GetResultList, kj::Promise<GetResultList>> list(
        Key begin, kj::Maybe<Key> end, kj::Maybe<uint> limit, ReadOptions options) override;
    kj::OneOf<GetResultList, kj::Promise<GetResultList>> listReverse(
        Key begin, kj::Maybe<Key> end, kj::Maybe<uint> limit, ReadOptions options) override;
    kj::Maybe<kj::Promise<void>> put(
        Key key, Value value, WriteOptions options, SpanParent traceSpan) override;
    kj::Maybe<kj::Promise<void>> put(
        kj::Array<KeyValuePair> pairs, WriteOptions options, SpanParent traceSpan) override;
    kj::OneOf<bool, kj::Promise<bool>> delete_(
        Key key, WriteOptions options, SpanParent traceSpan) override;
    kj::OneOf<uint, kj::Promise<uint>> delete_(
        kj::Array<Key> keys, WriteOptions options, SpanParent traceSpan) override;
    kj::Maybe<kj::Promise<void>> setAlarm(
        kj::Maybe<kj::Date> newAlarmTime, WriteOptions options, SpanParent traceSpan) override;
    // Implements ActorCacheOps. These will all forward to the ActorSqlite instance.

   private:
    ActorSqlite& actorSqlite;
    kj::Maybe<kj::Own<ExplicitTxn>> parent;
    uint depth = 0;
    bool hasChild = false;
    bool committed = false;
    bool alarmDirty = false;
    // True if any of the writes in this commit are confirmed writes.
    bool someWriteConfirmed = false;

    void rollbackImpl();
    void commitImpl();
  };

  // When set to NoTxn, there is no transaction outstanding.
  //
  // When set to `ImplicitTxn*`, an implicit transaction is currently open, owned by `commitTasks`.
  // If there is a need to commit this early, e.g. to start an explicit transaction, that can be
  // done through this reference.
  //
  // When set to `ExplicitTxn*`, an explicit transaction is currently open, so no implicit
  // transactions should be used in the meantime.
  kj::OneOf<NoTxn, ImplicitTxn*, ExplicitTxn*> currentTxn = NoTxn();

  // If true, then a commit is scheduled as a result of deleteAll() having been called.
  bool deleteAllCommitScheduled = false;

  // True if scheduleCommit() was called in an explicit transaction and no commit has covered the
  // call yet. It is kept here rather than in ExplicitTxn because it must outlive a nested
  // transaction that rolls back.
  bool commitScheduledInExplicitTxn = false;

  // Called when the outermost explicit transaction is destroyed. If scheduleCommit() was called
  // during it and its commit did not cover the call, because it rolled back, failed to commit, or
  // had already committed, schedules a commit now, or breaks the output gate if it can't.
  void commitIfStillScheduled();

  // State for tracking completion of all commits (both confirmed and unconfirmed) for implementing
  // sync() in onNoPendingFlush.
  kj::ForkedPromise<void> lastCommit = kj::Promise<void>(kj::READY_NOW).fork();

  // Backs the `kj::Own<void>` returned by `armAlarmHandler()`.
  class DeferredAlarmDeleter: public kj::Disposer {
   public:
    // The `Own<void>` returned by `armAlarmHandler()` is actually set up to point to the
    // `ActorSqlite` itself, but with an alternate disposer that deletes the alarm rather than
    // the whole object.
    void disposeImpl(void* pointer) const override {
      reinterpret_cast<ActorSqlite*>(pointer)->maybeDeleteDeferredAlarm();
    }
  };

  // We need to track some additional alarm state to guarantee at-least-once alarm delivery:
  // Within an alarm handler, we want the observable alarm state to look like the running alarm
  // was deleted at the start of the handler (when armAlarmHandler() is called), but we don't
  // actually want to persist that deletion until after the handler has successfully completed.
  bool haveDeferredDelete = false;

  // Trace span for the deferred alarm deletion, captured from armAlarmHandler and used when
  // the alarm is actually deleted. This is separate from currentCommitSpan because the alarm
  // deletion is an internal write (via metadata.setAlarm) that doesn't go through the regular
  // write methods with a traceSpan parameter. If the alarm handler does no other writes,
  // currentCommitSpan would be null, so we need this saved span for the output gate lock trace.
  SpanParent deferredAlarmSpan = nullptr;

  // Some state only used for tracking calling invariants.
  bool inAlarmHandler = false;

  // The alarm state as of the last local SQLite commit (or wipe by deleteAll()). Unlike
  // metadata.getAlarm(), this excludes uncommitted writes in open transactions and savepoints.
  kj::Maybe<kj::Date> committedAlarm;

  // The alarm state for which we last received confirmation that the db was durably stored.
  kj::Maybe<kj::Date> lastConfirmedAlarmDbState;

  // The latest time we'd expect a scheduled alarm to fire, given the current set of in-flight
  // scheduling requests, without yet knowing if any of them succeeded or failed.  We use this
  // value to maintain the invariant that the scheduled alarm is always equal to or earlier than
  // the alarm value in the persisted database state.
  kj::Maybe<kj::Date> alarmScheduledNoLaterThan;

  // A promise for an in-progress alarm notification update and database commit.
  kj::Maybe<kj::ForkedPromise<void>> pendingCommit;

  kj::TaskSet commitTasks;

  // Tasks queued by blockTransaction().
  kj::TaskSet blockTasks;

  // Trace span for the current commit operation. Captured from each write and used
  // for the output gate lock hold trace when a non-allowUnconfirmed write occurs.
  SpanParent currentCommitSpan = nullptr;

  // Promise for the latest tracked "move alarm later" operation (and every earlier one), resolving
  // once it finishes and laterAlarmRequestsFinished has counted it. Used to serialize move-earlier
  // and later move-later operations, and waited on by sync().
  kj::ForkedPromise<void> alarmLaterInFlight = kj::Promise<void>(kj::READY_NOW).fork();

  // True when a "move alarm later" request is currently in-flight via scheduleLaterAlarm().
  bool alarmLaterIsInFlight = false;

  // How many move-later requests scheduleLaterAlarm() and armAlarmHandler() have started, and
  // how many of them have finished, successfully or not. sync() counts these rather than waiting
  // for alarmLaterIsInFlight to clear, which may never happen while commits keep moving the alarm
  // later, and can clear while an armAlarmHandler() request is still in flight.
  uint64_t laterAlarmRequestsStarted = 0;
  uint64_t laterAlarmRequestsFinished = 0;

  // When a "move alarm later" request is already in-flight and we need to schedule
  // another one, we store the desired alarm time here. When the in-flight request
  // completes, it checks this variable and starts a new request if needed. The outer
  // Maybe indicates whether there is a pending time at all; the inner Maybe<Date> is
  // the alarm time to set (where kj::none means "clear the alarm").
  kj::Maybe<kj::Maybe<kj::Date>> pendingLaterAlarmTime;

  // Version counter that increments on every locally committed alarm change. Used to detect if
  // another commit modified the alarm while we were async, allowing us to skip redundant
  // post-commit alarm syncs and avoid overwriting a newer commit's alarm.
  uint64_t alarmVersion = 0;

  // Debug flag for tracing alarm synchronization issues for specific namespaces
  bool debugAlarmSync = false;

  void startImplicitTxn();

  kj::Promise<void> startImplicitTxnImpl(kj::Own<ImplicitTxn> txn);

  // The SqliteDatabase write callback. scheduleCommit() also calls it, for a write without data.
  // Unless a transaction is open, starts an implicit one, which schedules a commit. Unless
  // `allowUnconfirmed`, also has the output gate wait for the current transaction's commit.
  void onWrite(bool allowUnconfirmed);

  void onCriticalError(kj::StringPtr errorMessage, kj::Maybe<kj::Exception> maybeException);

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

  // Requests `targetTime` from the alarm scheduler after any in-flight move-later request,
  // tracking the request in `alarmLaterInFlight` (with errors caught so the chain stays usable)
  // while returning an uncaught branch so the caller observes any scheduling failure.
  kj::Promise<void> rescheduleTrackedAlarm(kj::Maybe<kj::Date> targetTime);

  // Resolves once any currently in-flight move-later request — and any pending one coalesced
  // behind it — has finished, without waiting for requests queued by later commits.
  kj::Promise<void> whenCurrentLaterAlarmRequestsFinished();

  // Resolves once `count` tracked move-later requests have finished, or once none is in flight.
  kj::Promise<void> whenLaterAlarmRequestsFinished(uint64_t count);

  struct PrecommitAlarmState {
    // Promise for the completion of precommit alarm scheduling
    kj::Maybe<kj::Promise<void>> schedulingPromise;
  };

  // To be called just before committing the local sqlite db, to synchronously start any necessary
  // alarm scheduling for `alarmToCommit`:
  PrecommitAlarmState startPrecommitAlarmScheduling(kj::Maybe<kj::Date> alarmToCommit);

  // Updates committedAlarm from the database after a local SQLite commit or deleteAll(), and
  // increments alarmVersion if it changed.
  void recordCommittedAlarm();

  // Performs the rest of the asynchronous commit, to be waited on after committing the local
  // sqlite db.  Should be called in the same turn of the event loop as
  // startPrecommitAlarmScheduling() and passed the state that it returned.
  kj::Promise<void> commitImpl(PrecommitAlarmState precommitAlarmState, SpanParent parentSpan);

  void taskFailed(kj::Exception&& exception) override;

  void requireNotBroken();

  // Called when DeferredAlarmDeleter is destroyed, to delete alarm if not reset or cancelled
  // during handler.
  void maybeDeleteDeferredAlarm();
};

}  // namespace workerd
