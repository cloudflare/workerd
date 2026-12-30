// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include <workerd/io/io-context.h>
#include <workerd/tests/test-fixture.h>

#include <kj/test.h>

namespace workerd {
namespace {

struct TaskState final: public kj::Refcounted {
  uint activeTasks = 0;
  uint attempts = 0;
  uint destroyedTrackers = 0;
};

class TestWaitUntilTaskHandle final: public Worker::Actor::WaitUntilTaskHandle {
 public:
  explicit TestWaitUntilTaskHandle(kj::Own<TaskState> state): state(kj::mv(state)) {
    ++this->state->activeTasks;
  }
  ~TestWaitUntilTaskHandle() noexcept override {
    --state->activeTasks;
  }

 private:
  kj::Own<TaskState> state;
};

class TestWaitUntilTaskTracker final: public Worker::Actor::WaitUntilTaskTracker {
 public:
  explicit TestWaitUntilTaskTracker(kj::Own<TaskState> state): state(kj::mv(state)) {}

  ~TestWaitUntilTaskTracker() noexcept(false) override {
    KJ_EXPECT(state->activeTasks == 0);
    ++state->destroyedTrackers;
  }

  kj::Own<Worker::Actor::WaitUntilTaskHandle> registerTask() override {
    ++state->attempts;
    return kj::heap<TestWaitUntilTaskHandle>(kj::addRef(*state));
  }

 private:
  kj::Own<TaskState> state;
};

class FailedWaitUntilTaskTracker final: public Worker::Actor::WaitUntilTaskTracker {
 public:
  explicit FailedWaitUntilTaskTracker(kj::Own<TaskState> state): state(kj::mv(state)) {}

  kj::Own<Worker::Actor::WaitUntilTaskHandle> registerTask() override {
    ++state->attempts;
    kj::throwExceptionUnlessUnwinding(KJ_EXCEPTION(FAILED, "synthetic tracking failure"));
    KJ_UNREACHABLE;
  }

 private:
  kj::Own<TaskState> state;
};

kj::Function<kj::Own<Worker::Actor::WaitUntilTaskTracker>()> makeTaskTrackerFactory(
    TaskState& state) {
  return [state = kj::addRef(state)]() mutable -> kj::Own<Worker::Actor::WaitUntilTaskTracker> {
    return kj::heap<TestWaitUntilTaskTracker>(kj::addRef(*state));
  };
}

// Counts the log messages that contain `substring` and swallows them, passing the others on.
// Enables INFO logs while installed, since that is the level of a warning logged with the
// fixture's console mode (INSPECTOR_ONLY).
class LogCounter final: public kj::ExceptionCallback {
 public:
  explicit LogCounter(kj::StringPtr substring)
      : substring(substring),
        infoWasLogged(kj::_::Debug::shouldLog(kj::LogSeverity::INFO)) {
    kj::_::Debug::setLogLevel(kj::LogSeverity::INFO);
  }
  ~LogCounter() noexcept(false) {
    if (!infoWasLogged) kj::_::Debug::setLogLevel(kj::LogSeverity::WARNING);
  }

  void logMessage(kj::LogSeverity severity,
      const char* file,
      int line,
      int contextDepth,
      kj::String&& text) override {
    if (text.contains(substring)) {
      ++count;
    } else {
      next.logMessage(severity, file, line, contextDepth, kj::mv(text));
    }
  }

  uint count = 0;

 private:
  kj::StringPtr substring;
  bool infoWasLogged;
};

KJ_TEST("actor wait-until task holds tracker handle") {
  auto state = kj::refcounted<TaskState>();
  TestFixture fixture(TestFixture::SetupParams{
    .actorId = Worker::Actor::Id(kj::str("task-test")),
    .useRealTimers = false,
    .waitUntilTaskTrackerFactory = makeTaskTrackerFactory(*state),
  });
  auto context = fixture.newIoContext();
  auto request = fixture.newIncomingRequest(*context);

  context->addWaitUntil(kj::evalLater([]() {}));
  KJ_EXPECT(state->activeTasks == 1);

  fixture.pollEventLoop();
  KJ_EXPECT(state->activeTasks == 0);

  context->addTask(kj::evalLater([]() {}));
  KJ_EXPECT(state->activeTasks == 1);

  fixture.pollEventLoop();
  KJ_EXPECT(state->activeTasks == 0);

  kj::Canceler firstCanceler;
  kj::Canceler secondCanceler;
  context->addWaitUntil(firstCanceler.wrap(kj::Promise<void>(kj::NEVER_DONE)));
  KJ_EXPECT(state->activeTasks == 1);
  context->addWaitUntil(secondCanceler.wrap(kj::Promise<void>(kj::NEVER_DONE)));
  KJ_EXPECT(state->activeTasks == 2);

  firstCanceler.cancel("first test cancellation");
  fixture.pollEventLoop();
  KJ_EXPECT(state->activeTasks == 1);

  secondCanceler.cancel("second test cancellation");
  fixture.pollEventLoop();
  KJ_EXPECT(state->activeTasks == 0);

  context->addWaitUntil(kj::evalLater(
      []() { kj::throwExceptionUnlessUnwinding(KJ_EXCEPTION(FAILED, "expected task failure")); }));
  KJ_EXPECT(state->activeTasks == 1);

  KJ_EXPECT_LOG(ERROR, "expected task failure");
  fixture.pollEventLoop();
  KJ_EXPECT(state->activeTasks == 0);

  fixture.drainAndDestroy(kj::mv(request));
}

KJ_TEST("actor wait-until task runs without a tracker") {
  TestFixture fixture(TestFixture::SetupParams{
    .actorId = Worker::Actor::Id(kj::str("no-op-task-test")),
    .useRealTimers = false,
  });
  auto context = fixture.newIoContext();
  auto request = fixture.newIncomingRequest(*context);

  kj::Pin<bool> taskRan;  // Value-initialized to false.
  context->addWaitUntil(kj::evalLater([weakRan = taskRan.addWeak()]() {
    KJ_REQUIRE_NONNULL(weakRan.tryGet(), "test ended before the task ran") = true;
  }));
  fixture.pollEventLoop();
  KJ_EXPECT(*taskRan);

  kj::Pin<bool> taskCanceled;  // Value-initialized to false.
  kj::Canceler canceler;
  context->addWaitUntil(canceler.wrap(kj::Promise<void>(kj::NEVER_DONE))
                            .catch_([weakCanceled = taskCanceled.addWeak()](kj::Exception&&) {
    KJ_REQUIRE_NONNULL(weakCanceled.tryGet(), "test ended before the task was canceled") = true;
  }));
  canceler.cancel("expected task cancellation");
  fixture.pollEventLoop();
  KJ_EXPECT(*taskCanceled);

  context->addWaitUntil(kj::evalLater([]() {
    kj::throwExceptionUnlessUnwinding(KJ_EXCEPTION(FAILED, "expected base task failure"));
  }));
  KJ_EXPECT_LOG(ERROR, "expected base task failure");
  fixture.pollEventLoop();

  fixture.drainAndDestroy(kj::mv(request));
}

KJ_TEST("logWarningLater doesn't touch V8 when called") {
  TestFixture fixture(TestFixture::SetupParams{
    .actorId = Worker::Actor::Id(kj::str("log-warning-later-test")),
    .useRealTimers = false,
  });
  auto context = fixture.newIoContext();
  auto request = fixture.newIncomingRequest(*context);
  LogCounter warnings("deferred warning");

  fixture.enterContext(*request, [&](const TestFixture::Environment& env) {
    // The GC may run the caller, a destructor, where creating a handle is not allowed. Debug
    // builds of V8 abort on any handle created under a SealHandleScope.
    v8::SealHandleScope noHandles(env.isolate);
    env.context.logWarningLater(kj::str("deferred warning"));
    KJ_EXPECT(warnings.count == 0);
  });
  fixture.pollEventLoop();
  KJ_EXPECT(warnings.count == 1);

  fixture.drainAndDestroy(kj::mv(request));
}

KJ_TEST("logWarningLater drops the warning if the request ends first") {
  TestFixture fixture(TestFixture::SetupParams{
    .actorId = Worker::Actor::Id(kj::str("log-warning-later-ended-test")),
    .useRealTimers = false,
  });
  auto context = fixture.newIoContext();
  auto request = fixture.newIncomingRequest(*context);
  LogCounter warnings("dropped warning");
  LogCounter runsWithoutRequest("without a current IncomingRequest");

  context->logWarningLater(kj::str("dropped warning"));
  {
    // End the request before the warning's task runs. A canceled drain drops the request without
    // waiting for its tasks, which an actor's request doesn't own.
    struct NoErrors final: public kj::TaskSet::ErrorHandler {
      void taskFailed(kj::Exception&& e) override {
        KJ_FAIL_EXPECT(e);
      }
    } noErrors;
    kj::TaskSet drains(noErrors);
    request->drain(drains, kj::mv(request));
  }
  KJ_EXPECT(!context->hasCurrentIncomingRequest());
  fixture.pollEventLoop();

  KJ_EXPECT(warnings.count == 0);
  KJ_EXPECT(runsWithoutRequest.count == 0);
  KJ_EXPECT(context->waitUntilStatus() == EventOutcome::OK);
}

KJ_TEST("logWarningOnceLater logs a warning once") {
  TestFixture fixture(TestFixture::SetupParams{
    .actorId = Worker::Actor::Id(kj::str("log-warning-once-later-test")),
    .useRealTimers = false,
  });
  auto context = fixture.newIoContext();
  auto request = fixture.newIncomingRequest(*context);
  LogCounter warnings("repeated warning");

  context->logWarningOnceLater(kj::str("repeated warning"));
  context->logWarningOnceLater(kj::str("repeated warning"));
  fixture.pollEventLoop();
  KJ_EXPECT(warnings.count == 1);

  fixture.drainAndDestroy(kj::mv(request));
}

KJ_TEST("tracking failure does not affect actor wait-until task") {
  auto state = kj::refcounted<TaskState>();
  kj::Function<kj::Own<Worker::Actor::WaitUntilTaskTracker>()> factory =
      [state = kj::addRef(*state)]() mutable -> kj::Own<Worker::Actor::WaitUntilTaskTracker> {
    return kj::heap<FailedWaitUntilTaskTracker>(kj::addRef(*state));
  };
  TestFixture fixture(TestFixture::SetupParams{
    .actorId = Worker::Actor::Id(kj::str("failed-tracking-test")),
    .useRealTimers = false,
    .waitUntilTaskTrackerFactory = kj::mv(factory),
  });
  auto context = fixture.newIoContext();
  auto request = fixture.newIncomingRequest(*context);

  kj::Pin<bool> taskRan;  // Value-initialized to false.
  {
    KJ_EXPECT_LOG(ERROR, "Actor::addedWaitUntilTask() threw an exception");
    context->addWaitUntil(kj::evalLater([weakRan = taskRan.addWeak()]() {
      KJ_REQUIRE_NONNULL(weakRan.tryGet(), "test ended before the task ran") = true;
    }));
  }
  fixture.pollEventLoop();

  KJ_EXPECT(state->attempts == 1);
  KJ_EXPECT(*taskRan);

  kj::Pin<bool> taskCanceled;  // Value-initialized to false.
  kj::Canceler canceler;
  {
    KJ_EXPECT_LOG(ERROR, "Actor::addedWaitUntilTask() threw an exception");
    context->addWaitUntil(canceler.wrap(kj::Promise<void>(kj::NEVER_DONE))
                              .catch_([weakCanceled = taskCanceled.addWeak()](kj::Exception&&) {
      KJ_REQUIRE_NONNULL(weakCanceled.tryGet(), "test ended before the task was canceled") = true;
    }));
  }
  canceler.cancel("expected task cancellation");
  fixture.pollEventLoop();
  KJ_EXPECT(*taskCanceled);

  {
    KJ_EXPECT_LOG(ERROR, "Actor::addedWaitUntilTask() threw an exception");
    context->addWaitUntil(kj::evalLater([]() {
      kj::throwExceptionUnlessUnwinding(KJ_EXCEPTION(FAILED, "expected untracked task failure"));
    }));
  }
  {
    KJ_EXPECT_LOG(ERROR, "expected untracked task failure");
    fixture.pollEventLoop();
  }
  KJ_EXPECT(state->attempts == 3);

  fixture.drainAndDestroy(kj::mv(request));
}

KJ_TEST("actor teardown releases task handles before the tracker is destroyed") {
  auto state = kj::refcounted<TaskState>();
  bool taskCanceled = false;
  TestFixture fixture(TestFixture::SetupParams{
    .actorId = Worker::Actor::Id(kj::str("teardown-task-test")),
    .useRealTimers = false,
    .waitUntilTaskTrackerFactory = makeTaskTrackerFactory(*state),
  });

  {
    auto& actor = fixture.getActor();
    auto context = fixture.newIoContext();
    auto request = fixture.newIncomingRequest(*context);
    actor.setIoContext(kj::addRef(*context));
    context->addWaitUntil(kj::Promise<void>(kj::NEVER_DONE).attach(kj::defer([&taskCanceled]() {
      taskCanceled = true;
    })));
    KJ_EXPECT(state->activeTasks == 1);

    actor.shutdown(0);
    fixture.drainAndDestroy(kj::mv(request));
  }

  // The actor is the context's sole owner after the request and local reference are released.
  KJ_EXPECT(state->activeTasks == 1);
  KJ_EXPECT(state->attempts == 1);
  KJ_EXPECT(!taskCanceled);
  KJ_EXPECT(state->destroyedTrackers == 0);
  fixture.resetActor();
  KJ_EXPECT(state->activeTasks == 0);
  KJ_EXPECT(taskCanceled);
  KJ_EXPECT(state->destroyedTrackers == 1);
}

}  // namespace
}  // namespace workerd
