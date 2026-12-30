// Copyright (c) 2023 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#pragma once

#include "actor-sqlite-base.h"

#include <workerd/io/trace.h>
#include <workerd/util/sqlite-kv.h>
#include <workerd/util/sqlite-metadata.h>

namespace workerd {

// An implementation of ActorCacheOps that is backed by SqliteKv.
class ActorSqlite final: public ActorSqliteBase, private kj::TaskSet::ErrorHandler {
  // TODO(perf): This interface is not designed ideally for wrapping SqliteKv. In particular, we
  //   end up allocating extra copies of all the results. It would be nicer if we could actually
  //   parse the V8-serialized values directly from the blob pointers that SQLite spits out.
  //   However, that probably requires rewriting `DurableObjectStorageOperations`. For now, hooking
  //   here is easier and not too costly.

 public:
  using Hooks = ActorCommitter::Hooks;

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
      Hooks& hooks = Hooks::getDefaultHooks());
  ~ActorSqlite() noexcept(false);

  // If no transaction is open, this starts an implicit one, whose commit it is.
  //
  // In an explicit transaction, the promise resolves immediately. The commit then happens when the
  // outermost transaction ends. If that transaction's commit starts after this call, it is the one.
  // Otherwise a commit is scheduled when the transaction is destroyed: it rolled back, which doesn't
  // undo the embedder's change, or failed to commit, or its commit had already started. If the actor
  // breaks before the transaction ends, the commit can't be scheduled either, and the output gate is
  // broken when the transaction is destroyed.
  kj::Promise<void> scheduleCommit(SpanParent traceSpan) override;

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
  void abort(const kj::Exception& exception) override;
  kj::Promise<kj::String> getCurrentBookmark(SpanParent parentSpan) override;
  // See ActorCacheInterface

 private:
  kj::Own<SqliteDatabase> db;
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

  ActorCommitter committer;

  // Canceled on abort() to stop in-flight commits, deleteAll() commits, and blocked transactions
  // synchronously. Declared before `commitTasks` and `blockTasks` so normal destruction drops those
  // tasks first.
  kj::Canceler abortCanceler;

  // Declared after `committer` and `abortCanceler`, whose work these are.
  kj::TaskSet commitTasks;

  // Tasks queued by blockTransaction().
  kj::TaskSet blockTasks;

  // Trace span for the current commit operation. Captured from each write and used
  // for the output gate lock hold trace when a non-allowUnconfirmed write occurs.
  SpanParent currentCommitSpan = nullptr;

  void startImplicitTxn();

  kj::Promise<void> startImplicitTxnImpl(kj::Own<ImplicitTxn> txn);

  // The SqliteDatabase write callback. scheduleCommit() also calls it, for a write without data.
  // Unless a transaction is open, starts an implicit one, which schedules a commit. Unless
  // `allowUnconfirmed`, also has the output gate wait for the current transaction's commit.
  void onWrite(bool allowUnconfirmed);

  void onCriticalError(kj::StringPtr errorMessage, kj::Maybe<kj::Exception> maybeException);

  void taskFailed(kj::Exception&& exception) override;

  // implements ActorSqliteBase
  kj::Maybe<ActorCommitter&> tryGetCommitter() override;
  kj::Maybe<kj::Date> getStoredAlarm() override;
  bool isExplicitTxnOpen() override;
  bool isCommitPending() override;
  void deleteFinishedAlarm(SpanParent span) override;
  kj::Promise<void> deleteAbandonedAlarm() override;
};

}  // namespace workerd
