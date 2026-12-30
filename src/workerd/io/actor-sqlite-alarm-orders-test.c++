// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Takes an actor's alarm through random orders of events: the actor changes the alarm, commits
// finish, requests to the alarm scheduler finish or fail, and the scheduler runs the alarm and then
// drops it. After each event, it checks that the actor could die now without losing its alarm. See
// AlarmHistory::checkDeath().
//
// actor-sqlite-test.c++ has a test for each order that went wrong once. This one is for those that
// nobody has thought of. After a change to how alarms are committed or requested, run it once with
// many more HISTORIES.

#include "actor-sqlite.h"
#include "io-gate.h"

#include <workerd/util/sqlite-metadata.h>
#include <workerd/util/sqlite.h>

#include <kj/debug.h>
#include <kj/test.h>

#include <random>

namespace workerd {
namespace {

// Each history has its number as its seed. This many take a second or two, also with ASan. They have
// to leave room for a busy machine: 4000 took over 10 of the test's 15 seconds on macOS in CI.
constexpr uint HISTORIES = 1000;
constexpr uint MAX_FAILURES_TO_PRINT = 2;

constexpr auto REQUEST_FAILURE = "connection to the alarm scheduler lost"_kj;

kj::Date atMs(uint ms) {
  return ms * kj::MILLISECONDS + kj::UNIX_EPOCH;
}

kj::String show(kj::Maybe<kj::Date> alarm) {
  return alarm.map([](kj::Date time) { return kj::str(time); }).orDefault(kj::str("none"));
}

template <typename T>
T removeAt(kj::Vector<T>& items, size_t index) {
  auto removed = kj::mv(items[index]);
  kj::Vector<T> rest;
  for (auto i: kj::indices(items)) {
    if (i != index) rest.add(kj::mv(items[i]));
  }
  items = kj::mv(rest);
  return removed;
}

// One actor and its alarm scheduler. Which event comes next depends only on the seed, and on what
// the actor does.
class AlarmHistory final: private ActorSqlite::Hooks {
 public:
  explicit AlarmHistory(uint seed)
      : random(seed),
        ws(loop),
        vfsDir(kj::newInMemoryDirectory(kj::nullClock())),
        vfs(*vfsDir),
        db(vfs, kj::Path({"db"}), kj::WriteMode::CREATE | kj::WriteMode::MODIFY),
        restartedDb(vfs, kj::Path({"db"})),
        actor(kj::attachRef(db), gate, KJ_BIND_METHOD(*this, commitCallback), *this),
        gateBroken(gate.onBroken()
                       .catch_([this](kj::Exception&& e) {
                         isBroken = true;
                         brokenBy = kj::str(e.getDescription());
                       })
                       .eagerlyEvaluate(nullptr)) {}

  ~AlarmHistory() noexcept(false) {
    // The handler doesn't end well, so its alarm isn't deleted.
    if (deferredDelete != kj::none) actor.cancelDeferredAlarmDeletion();
  }
  KJ_DISALLOW_COPY_AND_MOVE(AlarmHistory);

  // Throws if the actor or the scheduler is ever in a state that isn't allowed.
  void run() {
    latestTime = 2 << pick(4);
    for (auto& weight: weights) weight = 1 << pick(4);
    requestsMayFail = pick(2) == 0;
    if (pick(2) == 0) {
      schedulerClockAhead = latestTime;
      // The actor's own clock then doesn't have to go on.
      if (pick(2) == 0) weights[6] = 0;
    }
    auto length = 10 + pick(40);
    KJ_IF_SOME(e, kj::runCatchingExceptions([&]() {
      for (uint i = 0; i < length; ++i) {
        doRandomEvent();
        if (pick(2) == 0) {
          settle();
        } else {
          // The next event comes while the actor is still busy with this one.
          runTurns(pick(5));
        }
        check();
      }
      settle();
      check();
    })) {
      // An actor whose request failed before a commit is broken, and refuses to go on.
      if (!e.getDescription().startsWith(REQUEST_FAILURE)) kj::throwFatalException(kj::mv(e));
      refusesToGoOn = true;
    }
  }

  // Whether the actor would have lost its alarm if it had died at some point, in one of the ways
  // that checkDeath() knows of.
  bool losesAlarmBeforeRequest = false;
  bool losesAlarmAfterFailedRequest = false;
  // Whether the history ended early, because the actor was broken.
  bool refusesToGoOn = false;

  kj::String describe() const {
    return kj::strArray(events, "\n    ");
  }

 private:
  struct CommittedAlarm {
    kj::Maybe<kj::Date> time;
    // Each commit that changes the alarm has the next one.
    uint version = 0;
  };
  struct Request {
    kj::Maybe<kj::Date> time;
    // The version of the alarm, if its commit was durable when the actor made the request.
    kj::Maybe<uint> version;
    kj::Own<kj::PromiseFulfiller<void>> fulfiller;
    // The alarms that had been committed when the actor made the request, but weren't known to be
    // durable, have versions from the first of these up to, but not including, the second. The
    // alarm that the request is for isn't among them.
    uint firstUnconfirmed;
    uint endOfUnconfirmed;
    // Whether the scheduler has handled it. The actor only knows once it gets the reply.
    bool isHandled = false;
  };
  struct FailedRequest {
    // How the actor sees the failure. No two are the same.
    kj::String description;
    // See Request.
    uint firstUnconfirmed;
    uint endOfUnconfirmed;
  };
  struct Commit {
    // The alarm that the actor has if it restarts with this as its last commit.
    CommittedAlarm alarm;
    kj::Own<kj::PromiseFulfiller<void>> fulfiller;
  };

  std::mt19937 random;
  // How often each event comes, compared to the others. This differs between histories, so that in
  // some of them requests are slow, for example, or the actor changes its alarm all the time.
  uint weights[8]{};
  uint latestTime = 0;
  // The alarm that the actor set last, or 0 if it deleted it.
  uint lastSetMs = 0;
  bool requestsMayFail = false;
  // How many milliseconds too early the scheduler may run an alarm.
  uint schedulerClockAhead = 0;
  kj::Vector<kj::String> events;

  // What the actor waits for. These outlive it, so that it doesn't see their fulfillers go away.
  kj::Vector<Request> requests;
  kj::Vector<Commit> commits;
  kj::Vector<FailedRequest> failedRequests;

  // The actor.
  kj::EventLoop loop;
  kj::WaitScope ws;
  OutputGate gate;
  kj::Own<const kj::Directory> vfsDir;
  SqliteDatabase::Vfs vfs;
  SqliteDatabase db;
  // Sees only what is committed, like an actor that starts.
  SqliteDatabase restartedDb;
  ActorSqlite actor;
  bool isBroken = false;
  // The description of the failure that broke it.
  kj::String brokenBy;
  kj::Promise<void> gateBroken;
  // The alarm in the last commit.
  CommittedAlarm committedAlarm;
  // The alarm in the last commit that is known to be durable.
  CommittedAlarm durableAlarm;

  // The scheduler. It has one alarm for the actor, runs it once it is due, and then drops it,
  // unless the actor has requested another one in the meantime. It runs an alarm again whose
  // handler failed. Sometimes it hasn't noticed yet that an alarm was replaced, and runs the old
  // one.
  kj::Date now = kj::UNIX_EPOCH;
  kj::Maybe<kj::Date> scheduled;
  kj::Maybe<kj::Date> scheduledBefore;
  kj::Maybe<kj::Date> running;
  // Whether the run is for an alarm that the scheduler doesn't have any more. How it ends doesn't
  // matter then.
  bool isRunOutdated = false;
  // Whether the actor hasn't heard of the run yet. It may change its alarm in the meantime.
  bool isRunOnTheWay = false;
  // Whether it has dropped an alarm, and got no request since.
  bool hasDropped = false;
  // Whether it may have an alarm that the actor has replaced or deleted, because a request failed
  // or because it runs an alarm again whose handler failed.
  bool mayHaveOldAlarm = false;
  // The version of a durable alarm whose request failed when the scheduler had no alarm, or was
  // running the only one it had. It has got no request since.
  kj::Maybe<uint> failedReplacement;

  // The handler runs until this is gone.
  kj::Maybe<kj::Own<void>> deferredDelete;
  // What the scheduler waits for after that, or if the actor refuses to run the handler.
  kj::Maybe<kj::Promise<void>> runEnd;

  // Whether the actor has done everything that it can do without another event.
  bool isSettled = true;

  uint pick(uint count) {
    return random() % count;
  }

  template <typename... Params>
  void record(Params&&... params) {
    events.add(kj::str(kj::fwd<Params>(params)...));
  }

  kj::Promise<void> scheduleRun(
      kj::Maybe<kj::Date> newAlarmTime, kj::Promise<void> priorTask) override {
    auto firstUnconfirmed = durableAlarm.version + 1;
    auto endOfUnconfirmed = committedAlarm.version + (newAlarmTime == committedAlarm.time ? 0 : 1);
    return priorTask.then([this, newAlarmTime, firstUnconfirmed, endOfUnconfirmed]() {
      auto [promise, fulfiller] = kj::newPromiseAndFulfiller<void>();
      record("  request for ", show(newAlarmTime));
      Request request{
        .time = newAlarmTime,
        .fulfiller = kj::mv(fulfiller),
        .firstUnconfirmed = firstUnconfirmed,
        .endOfUnconfirmed = endOfUnconfirmed,
      };
      if (newAlarmTime == durableAlarm.time) request.version = durableAlarm.version;
      requests.add(kj::mv(request));
      return kj::mv(promise);
    });
  }

  kj::Promise<void> commitCallback(SpanParent) {
    auto alarm = SqliteMetadata(restartedDb).getAlarm();
    auto [promise, fulfiller] = kj::newPromiseAndFulfiller<void>();
    record("  commit with ", show(alarm));
    if (alarm != committedAlarm.time) {
      committedAlarm = {.time = alarm, .version = committedAlarm.version + 1};
    }
    commits.add(Commit{.alarm = committedAlarm, .fulfiller = kj::mv(fulfiller)});
    return kj::mv(promise);
  }

  void runTurns(uint count) {
    record("  up to ", count, " turns of the event loop");
    ws.poll(count);
    isSettled = false;
  }

  // Lets the actor do everything that it can do without another event.
  void settle() {
    isSettled = true;
    for (;;) {
      ws.poll();
      auto& promise = KJ_UNWRAP_OR(runEnd, return);
      if (!promise.poll(ws)) return;
      endRun(succeeds(kj::mv(promise)));
    }
  }

  bool succeeds(kj::Promise<void> promise) {
    return kj::runCatchingExceptions([&]() { promise.wait(ws); }) == kj::none;
  }

  void doRandomEvent() {
    uint total = 0;
    for (auto weight: weights) total += weight;
    for (;;) {
      auto event = pick(total);
      uint i = 0;
      while (event >= weights[i]) event -= weights[i++];
      if (tryEvent(i)) return;
    }
  }

  // Returns false if the event can't happen now.
  bool tryEvent(uint i) {
    switch (i) {
      case 0:
        return setAlarm();
      case 1:
        return confirmCommit();
      case 2:
        return continueRequest();
      case 3:
        return startRun();
      case 4:
        return deliverRun();
      case 5:
        return endHandler();
      case 6:
        return advanceClock();
      case 7:
        return finishWork();
    }
    KJ_UNREACHABLE;
  }

  bool advanceClock() {
    if (now >= atMs(latestTime)) return false;
    now += 1 * kj::MILLISECONDS;
    record("it is ", now);
    return true;
  }

  bool setAlarm() {
    // A little earlier than the last time, or anything.
    lastSetMs = lastSetMs > 0 && pick(2) == 0 ? lastSetMs - 1 : pick(latestTime + 1);
    kj::Maybe<kj::Date> alarm;
    if (lastSetMs > 0) alarm = atMs(lastSetMs);
    record("the actor sets ", show(alarm), deferredDelete == kj::none ? "" : " in the handler");
    actor.setAlarm(alarm, {}, nullptr);
    return true;
  }

  bool confirmCommit() {
    if (commits.empty()) return false;
    auto commit = removeAt(commits, 0);
    record("the commit with ", show(commit.alarm.time), " is durable");
    durableAlarm = commit.alarm;
    commit.fulfiller->fulfill();
    return true;
  }

  // The actor gets to finish what it is doing before anything else happens.
  bool finishWork() {
    if (commits.empty() && requests.empty()) return false;
    settle();
    while (!isBroken && (continueRequest() || confirmCommit())) {
      settle();
      check();
    }
    return true;
  }

  bool continueRequest() {
    if (requests.empty()) return false;
    // Mostly the latest one, so that others are left behind.
    auto index = pick(2) == 0 ? requests.size() - 1 : pick(requests.size());
    auto& request = requests[index];
    if (request.isHandled) {
      record("the actor hears that the scheduler has ", show(request.time));
      removeAt(requests, index).fulfiller->fulfill();
    } else if (requestsMayFail && pick(5) == 0) {
      record("the request for ", show(request.time), " fails");
      mayHaveOldAlarm = true;
      auto isDropping = running != kj::none && !isRunOutdated;
      if (request.time != kj::none && request.version != kj::none &&
          (scheduled == kj::none || isDropping)) {
        failedReplacement = request.version;
      }
      auto& failed = failedRequests.add(FailedRequest{
        .description = kj::str(REQUEST_FAILURE, ", failure ", failedRequests.size()),
        .firstUnconfirmed = request.firstUnconfirmed,
        .endOfUnconfirmed = request.endOfUnconfirmed,
      });
      removeAt(requests, index)
          .fulfiller->reject(kj::Exception(
              kj::Exception::Type::DISCONNECTED, __FILE__, __LINE__, kj::str(failed.description)));
    } else {
      record("the scheduler gets ", show(request.time));
      request.isHandled = true;
      hasDropped = false;
      failedReplacement = kj::none;
      // The scheduler only deletes an alarm that runs once the run has ended well.
      if (request.time != kj::none) isRunOutdated = true;
      scheduledBefore = scheduled;
      scheduled = request.time;
    }
    return true;
  }

  bool startRun() {
    if (running != kj::none) return false;
    auto runsOldAlarm = scheduledBefore != kj::none && pick(4) > 0;
    auto time = KJ_UNWRAP_OR(runsOldAlarm ? scheduledBefore : scheduled, return false);
    if (time > now + schedulerClockAhead * kj::MILLISECONDS) return false;
    record("the scheduler runs ", time, runsOldAlarm ? ", which has been replaced" : "");
    running = time;
    isRunOutdated = runsOldAlarm;
    isRunOnTheWay = true;
    return true;
  }

  bool deliverRun() {
    if (!isRunOnTheWay) return false;
    isRunOnTheWay = false;
    auto time = KJ_ASSERT_NONNULL(running);
    KJ_SWITCH_ONEOF(actor.armAlarmHandler(time, nullptr, now)) {
      KJ_CASE_ONEOF(run, ActorSqlite::RunAlarmHandler) {
        record("the handler for ", time, " starts");
        deferredDelete = kj::mv(run.deferredDelete);
      }
      KJ_CASE_ONEOF(cancel, ActorSqlite::CancelAlarmHandler) {
        record("the actor refuses to run ", time);
        runEnd = kj::mv(cancel.waitBeforeCancel);
      }
    }
    return true;
  }

  bool endHandler() {
    if (deferredDelete == kj::none) return false;
    if (pick(4) == 0) {
      record("the handler fails");
      actor.cancelDeferredAlarmDeletion();
      deferredDelete = kj::none;
      endRun(false);
    } else {
      record("the handler succeeds");
      deferredDelete = kj::none;
      runEnd = gate.wait(nullptr);
    }
    return true;
  }

  void endRun(bool succeeded) {
    record("  the scheduler hears that the run ", succeeded ? "succeeded" : "failed");
    if (!isRunOutdated) {
      if (succeeded) {
        scheduled = kj::none;
        hasDropped = true;
      } else {
        // The actor may have deleted it in the meantime.
        if (scheduled == kj::none) mayHaveOldAlarm = true;
        scheduled = running;
      }
    }
    running = kj::none;
    isRunOutdated = false;
    runEnd = kj::none;
  }

  void check() {
    // A broken actor restarts, which is no different from dying.
    checkDeath(durableAlarm);
    for (auto& commit: commits) checkDeath(commit.alarm);
    if (isSettled && !isBroken && isIdle()) checkIdle();
  }

  // If the actor died now, would it come back with an alarm that the scheduler doesn't run in time?
  // It comes back with `alarm`, that of the last durable commit, or of any commit after it, which
  // may have become durable although the actor hasn't heard of that. Nobody tells the scheduler
  // about it then: until something else wakes the actor, it depends on what the scheduler has
  // already.
  void checkDeath(const CommittedAlarm& alarm) {
    if (alarm.time == kj::none) return;
    // A run fails if the actor dies, and then the scheduler runs the alarm again. The actor gets to
    // say what its alarm is.
    if (running == kj::none || isRunOutdated) checkAtScheduler(scheduled, alarm);
    // The requests on the way may still arrive, or only the first ones.
    for (auto& request: requests) {
      if (!request.isHandled) checkAtScheduler(request.time, alarm);
    }
  }

  void checkAtScheduler(kj::Maybe<kj::Date> alarm, const CommittedAlarm& stored) {
    auto storedTime = KJ_ASSERT_NONNULL(stored.time);
    KJ_IF_SOME(time, alarm) {
      KJ_ASSERT(
          time <= kj::max(storedTime, now), "the scheduler runs the alarm too late", storedTime);
      return;
    }
    // The actor would lose its alarm. That happens in three known cases, all because the scheduler
    // drops an alarm once it has run, and the actor requests a later one only after its commit. In
    // the first two, the actor dies before the scheduler gets that request, or that request fails.
    if (failedReplacement == stored.version) {
      losesAlarmAfterFailedRequest = true;
      return;
    }
    auto isRequestComing =
        !isSettled || actor.isCommitScheduled() || !commits.empty() || !requests.empty();
    // In the third, a request for another alarm breaks the actor before it can make that request:
    //
    // 1. The scheduler runs an alarm, and drops it at some point from here on.
    // 2. The actor sets a new one, and commits it.
    // 3. Before it hears that this commit is durable, it sets an earlier one, which it requests
    //    before the commit.
    // 4. That request fails, so the actor breaks. The alarm from step 2 is or becomes durable, but
    //    the actor never requests it. If it hears of that before the request fails, it doesn't
    //    either, because it has a newer alarm by then.
    //
    // Only about one history in 10,000 gets here, so the test doesn't check that any does.
    if (hasDropped && !isRequestComing && isLeftBehind(stored)) return;
    KJ_ASSERT(hasDropped && isRequestComing, "the scheduler doesn't have the alarm", storedTime);
    losesAlarmBeforeRequest = true;
  }

  // Whether the actor broke because a request for another alarm failed that it had made before it
  // heard that this one is durable.
  bool isLeftBehind(const CommittedAlarm& alarm) const {
    for (auto& request: failedRequests) {
      if (request.description == brokenBy) {
        return alarm.version >= request.firstUnconfirmed &&
            alarm.version < request.endOfUnconfirmed;
      }
    }
    return false;
  }

  bool isIdle() const {
    return commits.empty() && requests.empty() && running == kj::none;
  }

  // Nothing is left to do, so the scheduler must have what the actor says.
  void checkIdle() {
    auto alarm = KJ_ASSERT_NONNULL(actor.getAlarm({}).tryGet<kj::Maybe<kj::Date>>());
    KJ_IF_SOME(stored, alarm) {
      if (scheduled == kj::none && failedReplacement == committedAlarm.version) return;
      auto time = KJ_ASSERT_NONNULL(scheduled, "the scheduler never gets the alarm", stored);
      KJ_ASSERT(time <= kj::max(stored, now), "the scheduler keeps a later alarm", stored);
    }
    // An old alarm that is due does no harm: the actor sets it right when it runs. The same goes
    // for any other one that is too early, but that needs an excuse.
    KJ_IF_SOME(time, scheduled) {
      KJ_ASSERT(mayHaveOldAlarm || time <= now || alarm == time, "the scheduler keeps an old alarm",
          show(alarm));
    }
  }
};

KJ_TEST("an actor can die after any event without losing its alarm") {
  uint failures = 0;
  uint lostBeforeRequest = 0;
  uint lostAfterFailedRequest = 0;
  uint refusedToGoOn = 0;
  for (auto seed: kj::zeroTo(HISTORIES)) {
    AlarmHistory history(seed);
    KJ_IF_SOME(e, kj::runCatchingExceptions([&]() { history.run(); })) {
      if (++failures <= MAX_FAILURES_TO_PRINT) {
        KJ_LOG(WARNING, "history went wrong", seed, e, history.describe());
      }
    }
    if (history.losesAlarmBeforeRequest) ++lostBeforeRequest;
    if (history.losesAlarmAfterFailedRequest) ++lostAfterFailedRequest;
    if (history.refusesToGoOn) ++refusedToGoOn;
  }
  KJ_EXPECT(failures == 0, failures, HISTORIES);

  // The known ways to lose an alarm, except for the third, which is too rare. If a change closes
  // one of them, checkDeath() must no longer allow it.
  KJ_EXPECT(lostBeforeRequest > 0);
  KJ_EXPECT(lostAfterFailedRequest > 0);
  // Some actors break, too.
  KJ_EXPECT(refusedToGoOn > 0);
}

}  // namespace
}  // namespace workerd
