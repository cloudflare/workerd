// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0
//
// Tests for IoContext::IncomingRequest lifecycle behavior.

#include <workerd/io/frankenvalue.h>
#include <workerd/io/io-context.h>
#include <workerd/io/on-hibernate-event.h>
#include <workerd/io/trace-stream.h>
#include <workerd/io/tracer-test-util.h>
#include <workerd/io/tracer.h>
#include <workerd/io/worker.h>
#include <workerd/tests/test-fixture.h>

#include <capnp/compat/byte-stream.h>
#include <capnp/compat/http-over-capnp.h>
#include <kj/async.h>
#include <kj/test.h>

namespace workerd {
namespace {

class ErrorHandlerImpl: public kj::TaskSet::ErrorHandler {
 public:
  void taskFailed(kj::Exception&& exception) override {
    KJ_FAIL_EXPECT(exception);
  }
};

class ThrowOnDestruction: private kj::UnwindDetector {
 public:
  ~ThrowOnDestruction() noexcept(false) {
    catchExceptionsIfUnwinding([]() { KJ_FAIL_REQUIRE("test cancellation failure"); });
  }
};

class FrozenTimerChannel final: public TimerChannel {
 public:
  void syncTime() override {
    currentTime = wallTime;
  }

  kj::Date now(kj::Maybe<kj::Date>) override {
    return currentTime;
  }

  kj::Promise<void> atTime(kj::Date) override {
    return kj::NEVER_DONE;
  }

  kj::Promise<void> afterLimitTimeout(kj::Duration) override {
    return kj::NEVER_DONE;
  }

  void advance(kj::Duration duration) {
    wallTime += duration;
  }

  kj::Date getWallTime() const {
    return wallTime;
  }

 private:
  kj::Date wallTime = kj::UNIX_EPOCH;
  kj::Date currentTime = kj::UNIX_EPOCH;
};

SpanParent traceScopeParent(uint64_t id) {
  return SpanParent::fromSpanContext(
      tracing::SpanContext(tracing::TraceId(1, 2), tracing::SpanId(id)));
}

uint64_t traceScopeSpanId(SpanParent parent) {
  auto context = parent.toSpanContext();
  return KJ_ASSERT_NONNULL(KJ_ASSERT_NONNULL(context).getSpanId()).getId();
}

class TraceScopeRequestObserver final: public RequestObserver {
 public:
  SpanParent getSpan() override {
    return traceScopeParent(11);
  }
};

KJ_TEST("request trace scopes capture both roots and restore enclosing tracing and storage") {
  for (bool observeUser: {false, true}) {
    TestFixture fixture({
      .useRealTimers = false,
      .requestObserverFactory = kj::Function<kj::Own<RequestObserver>()>(
          []() -> kj::Own<RequestObserver> { return kj::refcounted<TraceScopeRequestObserver>(); }),
    });
    auto context = fixture.newIoContext();
    kj::Maybe<kj::Rc<BaseTracer>> tracer;
    if (observeUser) {
      auto trace = kj::refcounted<Trace>(kj::none, kj::none, kj::none, kj::none, kj::none,
          kj::Array<kj::String>(), kj::none, ExecutionModel::STATELESS);
      auto workerTracer =
          kj::rc<WorkerTracer>(kj::none, kj::mv(trace), PipelineLogLevel::NONE, kj::none, kj::none);
      workerTracer->setUserSpanSubmitter(kj::refcounted<NullSpanSubmitter>(tracing::SpanId(0x77)));
      tracer = kj::Rc<BaseTracer>(kj::mv(workerTracer));
    }
    auto request = fixture.newUndeliveredIncomingRequest(*context, kj::mv(tracer));
    request->delivered();
    auto expectedUserSpanId = request->getInvocationSpanContext().getSpanId().getId();
    fixture.enterContext(*request, [&](const TestFixture::Environment& env) {
      auto key = kj::arc<jsg::AsyncContextFrame::StorageKey>();
      jsg::AsyncContextFrame::StorageScope storageScope(
          env.js, key.addRef(), env.js.v8Ref(v8::Integer::New(env.isolate, 55).As<v8::Value>()));
      auto internalScope = context->makeAsyncTraceScope(env.lock, traceScopeParent(33));
      auto userScope = context->makeUserAsyncTraceScope(env.lock, traceScopeParent(44));
      auto& prior = KJ_ASSERT_NONNULL(jsg::AsyncContextFrame::current(env.js));
      kj::Maybe<jsg::Ref<jsg::AsyncContextFrame>> captured;
      auto checkRequestScope = [&]() {
        KJ_EXPECT(traceScopeSpanId(context->getCurrentTraceSpan()) == 11);
        auto userParent = context->getCurrentUserTraceSpan();
        KJ_EXPECT(userParent.isObserved() == observeUser);
        if (observeUser) {
          KJ_EXPECT(traceScopeSpanId(kj::mv(userParent)) == expectedUserSpanId);
        }
        auto& current = KJ_ASSERT_NONNULL(jsg::AsyncContextFrame::current(env.js));
        auto value = KJ_ASSERT_NONNULL(current.get(*key)).getHandle(env.js);
        KJ_EXPECT(value.As<v8::Int32>()->Value() == 55);
      };
      {
        auto scope = context->makeRequestTraceScope(env.lock);
        checkRequestScope();
        captured = jsg::AsyncContextFrame::currentRef(env.js);
      }
      KJ_EXPECT(&KJ_ASSERT_NONNULL(jsg::AsyncContextFrame::current(env.js)) == &prior);
      KJ_EXPECT(traceScopeSpanId(context->getCurrentTraceSpan()) == 33);
      KJ_EXPECT(traceScopeSpanId(context->getCurrentUserTraceSpan()) == 44);
      {
        jsg::AsyncContextFrame::Scope scope(env.js, captured);
        checkRequestScope();
      }
    });
    fixture.drainAndDestroy(kj::mv(request));
  }
}

KJ_TEST("trace onset synchronizes an idle actor's clock before reading it") {
  FrozenTimerChannel timer;
  kj::Function<kj::Rc<IoChannelFactory>(TimerChannel&)> makeChannelFactory =
      [&timer](TimerChannel&) -> kj::Rc<IoChannelFactory> {
    return kj::rc<TestFixture::DummyIoChannelFactory>(timer);
  };
  TestFixture fixture({
    .actorId = Worker::Actor::Id(kj::str("trace-timing-test")),
    .useRealTimers = false,
    .ioChannelFactory = kj::mv(makeChannelFactory),
  });

  auto context = fixture.newIoContext();
  auto previousRequest = fixture.newIncomingRequest(*context);
  fixture.drainAndDestroy(kj::mv(previousRequest));

  timer.advance(3 * kj::SECONDS);

  auto trace = kj::refcounted<Trace>(kj::none, kj::none, kj::none, kj::none, kj::none,
      kj::Array<kj::String>(), kj::none, ExecutionModel::DURABLE_OBJECT);
  auto traceRef = kj::addRef(*trace);
  kj::Rc<BaseTracer> tracer =
      kj::rc<WorkerTracer>(kj::none, kj::mv(trace), PipelineLogLevel::FULL, kj::none, kj::none);
  auto request = fixture.newUndeliveredIncomingRequest(*context, kj::mv(tracer));

  KJ_EXPECT(request->now() == kj::UNIX_EPOCH);
  KJ_ASSERT_NONNULL(request->getWorkerTracer()).setEventInfo(*request, tracing::CustomEventInfo());
  KJ_EXPECT(traceRef->eventTimestamp == timer.getWallTime());

  request->delivered();
  fixture.drainAndDestroy(kj::mv(request));
}

KJ_TEST("cloning an incoming request tracer keeps it alive until the clone is dropped") {
  TestFixture fixture;
  auto context = fixture.newIoContext();
  auto trace = kj::refcounted<Trace>(kj::none, kj::none, kj::none, kj::none, kj::none,
      kj::Array<kj::String>(), kj::none, ExecutionModel::STATELESS);
  auto tracer =
      kj::rc<WorkerTracer>(kj::none, kj::mv(trace), PipelineLogLevel::FULL, kj::none, kj::none);
  auto complete = tracer->onComplete();
  auto request = fixture.newUndeliveredIncomingRequest(*context, kj::mv(tracer));
  KJ_ASSERT_NONNULL(request->getWorkerTracer()).setEventInfo(*request, tracing::CustomEventInfo());
  request->delivered();

  auto clone = request->getWorkerTracer().clone();
  KJ_ASSERT_NONNULL(clone);
  fixture.drainAndDestroy(kj::mv(request));
  KJ_EXPECT(!complete.poll(fixture.getWaitScope()));

  clone = kj::none;
  KJ_ASSERT(complete.poll(fixture.getWaitScope()));
  complete.wait(fixture.getWaitScope());
}

KJ_TEST("final request cancels context tasks before it stops being current") {
  TestFixture fixture;
  auto request = fixture.newIncomingRequest();
  auto& context = request->getContext();

  bool taskWasCanceledWhileRequestWasCurrent = false;
  context.addTask(kj::Promise<void>(kj::NEVER_DONE).attach(kj::defer([&]() {
    taskWasCanceledWhileRequestWasCurrent = context.hasCurrentIncomingRequest();
  })));

  fixture.drainAndDestroy(kj::mv(request));

  KJ_EXPECT(taskWasCanceledWhileRequestWasCurrent);
}

KJ_TEST(
    "request owning the final IoContext reference cancels reentry before it stops being current") {
  TestFixture fixture;
  auto request = fixture.newIncomingRequest();
  auto& context = request->getContext();
  auto& waitScope = fixture.getWaitScope();

  // Value-initialized to false.
  kj::Pin<bool> callbackWasCanceledWhileRequestWasCurrent;
  kj::Function<kj::Promise<void>()> callback;
  context
      .run([&](Worker::Lock&, IoContext& context) {
    callback = context.makeReentryCallback(
        [canceled = callbackWasCanceledWhileRequestWasCurrent.addWeak()](
            Worker::Lock&, IoContext& context) {
      return kj::Promise<void>(kj::NEVER_DONE).attach(kj::defer([&context, canceled]() {
        KJ_REQUIRE_NONNULL(canceled.tryGet(), "test ended before callback was canceled") =
            context.hasCurrentIncomingRequest();
      }));
    });
  }).wait(waitScope);
  auto pendingTask = callback();
  KJ_EXPECT(!pendingTask.poll(waitScope));

  fixture.drainAndDestroy(kj::mv(request));

  KJ_EXPECT(*callbackWasCanceledWhileRequestWasCurrent);
  KJ_EXPECT_THROW_MESSAGE(
      "The execution context responding to this call was canceled", pendingTask.wait(waitScope));
}

KJ_TEST("request owning the final IoContext reference preserves its abort reason") {
  TestFixture fixture;
  auto request = fixture.newIncomingRequest();
  auto& context = request->getContext();
  auto& waitScope = fixture.getWaitScope();

  kj::Function<kj::Promise<void>()> callback;
  context
      .run([&callback](Worker::Lock&, IoContext& context) {
    callback = context.makeReentryCallback(
        [](Worker::Lock&, IoContext&) { return kj::Promise<void>(kj::NEVER_DONE); });
  }).wait(waitScope);
  auto pendingTask = callback();
  KJ_EXPECT(!pendingTask.poll(waitScope));
  context.abort(KJ_EXCEPTION(FAILED, "jsg.Error: test abort reason"));

  fixture.drainAndDestroy(kj::mv(request));

  KJ_EXPECT_THROW_MESSAGE("test abort reason", pendingTask.wait(waitScope));
}

KJ_TEST("final request cancels wait-until tasks before it stops being current") {
  TestFixture fixture;
  auto request = fixture.newIncomingRequest();
  auto& context = request->getContext();

  bool waitUntilWasCanceledWhileRequestWasCurrent = false;
  context.addWaitUntil(kj::Promise<void>(kj::NEVER_DONE).attach(kj::defer([&]() {
    waitUntilWasCanceledWhileRequestWasCurrent = context.hasCurrentIncomingRequest();
  })));
  context.abort(KJ_EXCEPTION(FAILED, "test abort reason"));

  fixture.drainAndDestroy(kj::mv(request));

  KJ_EXPECT(waitUntilWasCanceledWhileRequestWasCurrent);
}

KJ_TEST("final request cancels pending timers before it stops being current") {
  // Counts the timers it arms, and those canceled while the context still had a current request.
  struct RecordingTimerChannel final: public TimerChannel {
    void syncTime() override {}
    kj::Date now(kj::Maybe<kj::Date>) override {
      return kj::UNIX_EPOCH;
    }
    kj::Promise<void> atTime(kj::Date) override {
      ++armed;
      return kj::Promise<void>(kj::NEVER_DONE).attach(kj::defer([this]() {
        if (KJ_ASSERT_NONNULL(context).hasCurrentIncomingRequest())
          ++canceledWhileRequestWasCurrent;
      }));
    }
    kj::Promise<void> afterLimitTimeout(kj::Duration) override {
      return kj::NEVER_DONE;
    }

    kj::Maybe<IoContext&> context;
    uint armed = 0;
    uint canceledWhileRequestWasCurrent = 0;
  };

  RecordingTimerChannel timer;
  kj::Function<kj::Rc<IoChannelFactory>(TimerChannel&)> makeChannelFactory =
      [&timer](TimerChannel&) -> kj::Rc<IoChannelFactory> {
    return kj::rc<TestFixture::DummyIoChannelFactory>(timer);
  };
  TestFixture fixture({.useRealTimers = false, .ioChannelFactory = kj::mv(makeChannelFactory)});
  auto request = fixture.newIncomingRequest();
  timer.context = request->getContext();

  fixture.enterContext(*request, [](const TestFixture::Environment& env) {
    for (auto delayMs: {1000.0, 2000.0}) {
      env.context.setTimeoutImpl(env.lock.getTimeoutIdGenerator(), false,
          jsg::Function<void()>([](jsg::Lock&) {}), delayMs);
    }
  });
  KJ_ASSERT(timer.armed > 0);
  KJ_ASSERT(timer.canceledWhileRequestWasCurrent == 0);

  fixture.drainAndDestroy(kj::mv(request));

  KJ_EXPECT(timer.canceledWhileRequestWasCurrent == timer.armed, timer.armed,
      timer.canceledWhileRequestWasCurrent);
}

KJ_TEST("final request completes cleanup after cancellation throws") {
  TestFixture fixture;
  auto request = fixture.newIncomingRequest();
  auto& context = request->getContext();
  auto& waitScope = fixture.getWaitScope();

  // Value-initialized to false.
  kj::Pin<bool> callbackWasCanceledWhileRequestWasCurrent;
  bool taskWasCanceledWhileRequestWasCurrent = false;
  kj::Function<kj::Promise<void>()> callback;
  kj::Function<kj::Promise<void>()> throwingCallback;
  context
      .run([&](Worker::Lock&, IoContext& context) {
    callback = context.makeReentryCallback(
        [canceled = callbackWasCanceledWhileRequestWasCurrent.addWeak()](
            Worker::Lock&, IoContext& context) {
      return kj::Promise<void>(kj::NEVER_DONE).attach(kj::defer([&context, canceled]() {
        KJ_REQUIRE_NONNULL(canceled.tryGet(), "test ended before callback was canceled") =
            context.hasCurrentIncomingRequest();
      }));
    });
    throwingCallback = context.makeReentryCallback([](Worker::Lock&, IoContext&) {
      return kj::Promise<void>(kj::NEVER_DONE).attach(kj::heap<ThrowOnDestruction>());
    });
  }).wait(waitScope);
  auto pendingTask = callback();
  auto throwingPendingTask = throwingCallback();
  KJ_EXPECT(!pendingTask.poll(waitScope));
  KJ_EXPECT(!throwingPendingTask.poll(waitScope));

  context.addTask(kj::Promise<void>(kj::NEVER_DONE).attach(kj::defer([&]() {
    taskWasCanceledWhileRequestWasCurrent = context.hasCurrentIncomingRequest();
  })));

  KJ_EXPECT_THROW_MESSAGE("test cancellation failure", [&]() { request = nullptr; }());

  KJ_EXPECT(*callbackWasCanceledWhileRequestWasCurrent);
  KJ_EXPECT(taskWasCanceledWhileRequestWasCurrent);
}

KJ_TEST("external references are detached when IoContext cancellation throws") {
  TestFixture fixture;
  auto context = fixture.newStatelessIoContext();
  auto request = fixture.newIncomingRequest(*context);
  auto event = context->registerPendingEvent();
  auto weakRef = context->getWeakRef();
  auto reverseOwned = context->addObjectReverse(kj::heap<uint>(42));
  kj::Promise<void> inFlight = nullptr;
  {
    auto callback = context
                        ->run([](Worker::Lock&, IoContext& ctx) {
      return ctx.makeReentryCallbackWeak([](Worker::Lock&, IoContext&) {
        return kj::Promise<void>(kj::NEVER_DONE).attach(kj::heap<ThrowOnDestruction>());
      });
    }).wait(fixture.getWaitScope());
    inFlight = callback();
    KJ_ASSERT(!inFlight.poll(fixture.getWaitScope()));
  }

  kj::Maybe<bool> reverseValidDuringTaskTeardown;
  context->addTask(kj::Promise<void>(kj::NEVER_DONE).attach(kj::defer([&]() {
    reverseValidDuringTaskTeardown = reverseOwned.tryGet() != kj::none;
  })));

  // The separate context owner keeps request teardown from canceling the callback or task.
  // Cancellation and task teardown happen in ~IoContext(), with external references still held.
  fixture.drainAndDestroy(kj::mv(request));
  KJ_EXPECT(reverseValidDuringTaskTeardown == kj::none);
  KJ_EXPECT_THROW_MESSAGE("test cancellation failure", [&]() { context = nullptr; }());
  KJ_EXPECT(KJ_ASSERT_NONNULL(reverseValidDuringTaskTeardown) == false);
  KJ_EXPECT(weakRef->tryGet() == kj::none);
  KJ_EXPECT(reverseOwned.tryGet() == kj::none);
  reverseOwned = nullptr;
  event = nullptr;
}

KJ_TEST("request on an aborted shared context completes cleanup after cancellation throws") {
  TestFixture fixture;
  auto& waitScope = fixture.getWaitScope();
  kj::Pin<bool> callbackCanceled;  // Value-initialized to false.
  bool taskCanceled = false;
  bool waitUntilCanceled = false;
  // The fixture's own reference keeps the context shared after the request is destroyed.
  auto context = fixture.newIoContext();
  auto request = fixture.newIncomingRequest(*context);

  kj::Function<kj::Promise<void>()> callback;
  kj::Function<kj::Promise<void>()> throwingCallback;
  context
      ->run([&](Worker::Lock&, IoContext& context) {
    callback = context.makeReentryCallback(
        [canceled = callbackCanceled.addWeak()](Worker::Lock&, IoContext&) {
      return kj::Promise<void>(kj::NEVER_DONE).attach(kj::defer([canceled]() {
        KJ_REQUIRE_NONNULL(canceled.tryGet(), "test ended before callback was canceled") = true;
      }));
    });
    throwingCallback = context.makeReentryCallback([](Worker::Lock&, IoContext&) {
      return kj::Promise<void>(kj::NEVER_DONE).attach(kj::heap<ThrowOnDestruction>());
    });
  }).wait(waitScope);
  // The canceler cancels the most recent callback first, so the throwing one goes first.
  auto pendingTask = callback();
  auto throwingPendingTask = throwingCallback();
  KJ_EXPECT(!pendingTask.poll(waitScope));
  KJ_EXPECT(!throwingPendingTask.poll(waitScope));
  context->addTask(
      kj::Promise<void>(kj::NEVER_DONE).attach(kj::defer([&]() { taskCanceled = true; })));
  context->addWaitUntil(
      kj::Promise<void>(kj::NEVER_DONE).attach(kj::defer([&]() { waitUntilCanceled = true; })));

  context->abort(KJ_EXCEPTION(FAILED, "test abort reason"));
  request = nullptr;

  KJ_EXPECT(*callbackCanceled);
  KJ_EXPECT(taskCanceled);
  KJ_EXPECT(waitUntilCanceled);
}

// Regression test: two IncomingRequests share a single actor IoContext, as happens when a Durable
// Object receives overlapping requests. Draining the older, superseded request hits drain()'s
// "a newer request has taken over" early return.
//
// drain() takes ownership of the request via an rvalue-reference `self` parameter, but it must
// actually consume `self` on *every* return path — including the early return. Otherwise the
// caller's owner lingers for as long as the caller holds its kj::Own. In production the caller is
// a hibernatable WebSocket's deferred-proxy task, whose owner lives for the entire connection, so
// failing to release it here pins the IncomingRequest (and the actor ActiveRequest it carries) and
// prevents the Durable Object from ever hibernating.
KJ_TEST("IoContext::IncomingRequest::drain() releases a superseded (non-front) request") {
  TestFixture fixture({.actorId = Worker::Actor::Id(kj::str("drain-test"))});

  // One IoContext (the actor) with two IncomingRequests delivered against it. delivered() adds the
  // request to the front of the list, so `second` becomes the front and `first` is superseded.
  auto context = fixture.newIoContext();
  auto first = fixture.newIncomingRequest(*context);
  auto second = fixture.newIncomingRequest(*context);

  ErrorHandlerImpl errorHandler;
  kj::TaskSet waitUntilTasks(errorHandler);

  // Drain the superseded request. `kj::mv(first)` only casts to an rvalue reference; the Own is
  // not cleared unless drain() moves out of it. So `first` being null afterwards proves that
  // drain() took ownership on the early-return path.
  first->drain(waitUntilTasks, kj::mv(first));
  KJ_EXPECT(first.get() == nullptr,
      "drain() must consume `self` even when a newer request has already taken over");

  // The early-return path schedules no background work.
  KJ_EXPECT(waitUntilTasks.isEmpty());

  // Tidy up the still-live front request so its destructor doesn't warn about undrained tasks.
  fixture.drainAndDestroy(kj::mv(second));
}

// An IoChannelFactory numbered in the order the fixture's incoming requests were created.
struct NumberedChannelFactory final: public TestFixture::DummyIoChannelFactory {
  NumberedChannelFactory(TimerChannel& timer, uint number)
      : DummyIoChannelFactory(timer),
        number(number) {}
  uint number;
};

uint channelFactoryNumber(IoContext& context) {
  return kj::downcast<NumberedChannelFactory>(context.getIoChannelFactory()).number;
}

// Delivers two requests to one actor, the older numbered 0 and the newer 1, and has the newer
// return while the actor has background work, so that it stays current. Calls `body` with the
// actor's context and a function that has the older request return too.
void withReturnedNewerRequest(TestFixture::SetupParams params,
    kj::FunctionParam<void(IoContext&, kj::FunctionParam<void()> returnOlder)> body) {
  uint created = 0;
  params.actorId = Worker::Actor::Id(kj::str("io-channels-test"));
  params.ioChannelFactory = kj::Function<kj::Rc<IoChannelFactory>(TimerChannel&)>(
      [&created](TimerChannel& timer) -> kj::Rc<IoChannelFactory> {
    return kj::rc<NumberedChannelFactory>(timer, created++);
  });
  TestFixture fixture(kj::mv(params));
  auto context = fixture.newIoContext();
  auto older = fixture.newIncomingRequest(*context);
  auto newer = fixture.newIncomingRequest(*context);
  context->addWaitUntil(kj::NEVER_DONE);

  ErrorHandlerImpl errorHandler;
  kj::TaskSet waitUntilTasks(errorHandler);
  newer->drain(waitUntilTasks, kj::mv(newer));

  auto returnOlder = [&]() {
    if (older.get() != nullptr) older->drain(waitUntilTasks, kj::mv(older));
  };
  body(*context, returnOlder);
  returnOlder();
}

KJ_TEST("an actor's calls use the channels of its newest running request") {
  withReturnedNewerRequest(
      {.autogateKeys = kj::arr(util::AutogateKey::IO_CHANNELS_FROM_RUNNING_REQUEST)},
      [](IoContext& context, kj::FunctionParam<void()> returnOlder) {
    KJ_EXPECT(channelFactoryNumber(context) == 0);

    // Once every request has returned, the calls use the current request's channels.
    returnOlder();
    KJ_EXPECT(channelFactoryNumber(context) == 1);
  });
}

KJ_TEST("without IO_CHANNELS_FROM_RUNNING_REQUEST, an actor's calls use its current request's "
        "channels") {
  withReturnedNewerRequest(
      {.ignoreAllAutogatesEnv = true}, [](IoContext& context, kj::FunctionParam<void()>) {
    KJ_EXPECT(channelFactoryNumber(context) == 1);
  });
}

KJ_TEST("cancelPendingWorkForHibernation() cancels pending work but keeps abort watchers armed") {
  TestFixture fixture({.actorId = Worker::Actor::Id(kj::str("hibernate-test"))});
  auto& waitScope = fixture.getWaitScope();
  // Declared before the context, whose destructor cancels the watcher.
  bool taskCanceled = false;
  bool watcherCanceled = false;
  auto context = fixture.newIoContext();
  auto request = fixture.newIncomingRequest(*context);

  context->addTask(
      kj::Promise<void>(kj::NEVER_DONE).attach(kj::defer([&]() { taskCanceled = true; })));

  kj::Function<kj::Promise<void>()> callback;
  context
      ->run([&callback](Worker::Lock&, IoContext& context) {
    callback = context.makeReentryCallback(
        [](Worker::Lock&, IoContext&) { return kj::Promise<void>(kj::NEVER_DONE); });
  }).wait(waitScope);
  auto pendingCallback = callback();
  KJ_EXPECT(!pendingCallback.poll(waitScope));

  context->abortWhen(
      kj::Promise<void>(kj::NEVER_DONE).attach(kj::defer([&]() { watcherCanceled = true; })));

  request->cancelPendingWorkForHibernation();

  KJ_EXPECT(taskCanceled);
  KJ_EXPECT_THROW_MESSAGE("The Durable Object is hibernating.", pendingCallback.wait(waitScope));
  KJ_EXPECT(!watcherCanceled);

  // A callback that is still held, e.g. by an RPC target, can't start new work either.
  KJ_EXPECT_THROW_MESSAGE("The Durable Object is hibernating.", callback());
}

KJ_TEST("cancelPendingWorkForHibernation() drops cross-context actions") {
  TestFixture fixture({.actorId = Worker::Actor::Id(kj::str("hibernate-cross-context-test"))});
  auto context = fixture.newIoContext();
  auto request = fixture.newIncomingRequest(*context);
  auto executor = context->getCrossContextExecutor();

  // Cross-context promise resolution delivers reactions this way, on the context's next turn.
  bool ranBefore = false;
  KJ_ASSERT(executor.tryExecute([&](jsg::Lock&) { ranBefore = true; }));
  fixture.pollEventLoop();
  KJ_EXPECT(ranBefore);

  request->cancelPendingWorkForHibernation();

  bool ranAfter = false;
  KJ_ASSERT(executor.tryExecute([&](jsg::Lock&) { ranAfter = true; }));
  fixture.pollEventLoop();
  KJ_EXPECT(!ranAfter);
}

KJ_TEST("cancelPendingWorkForHibernation() logs a throwing destructor and keeps canceling") {
  TestFixture fixture({.actorId = Worker::Actor::Id(kj::str("hibernate-throw-test"))});
  auto& waitScope = fixture.getWaitScope();
  kj::Pin<bool> callbackCanceled;  // Value-initialized to false.
  bool waitUntilCanceled = false;
  auto context = fixture.newIoContext();
  auto request = fixture.newIncomingRequest(*context);

  kj::Function<kj::Promise<void>()> callback;
  kj::Function<kj::Promise<void>()> throwingCallback;
  context
      ->run([&](Worker::Lock&, IoContext& context) {
    callback = context.makeReentryCallback(
        [canceled = callbackCanceled.addWeak()](Worker::Lock&, IoContext&) {
      return kj::Promise<void>(kj::NEVER_DONE).attach(kj::defer([canceled]() {
        KJ_REQUIRE_NONNULL(canceled.tryGet(), "test ended before callback was canceled") = true;
      }));
    });
    throwingCallback = context.makeReentryCallback([](Worker::Lock&, IoContext&) {
      return kj::Promise<void>(kj::NEVER_DONE).attach(kj::heap<ThrowOnDestruction>());
    });
  }).wait(waitScope);
  // The canceler cancels the most recent callback first, so the throwing one goes first.
  auto pendingCallback = callback();
  auto throwingPendingCallback = throwingCallback();
  KJ_EXPECT(!pendingCallback.poll(waitScope));
  KJ_EXPECT(!throwingPendingCallback.poll(waitScope));

  context->addWaitUntil(
      kj::Promise<void>(kj::NEVER_DONE).attach(kj::defer([&]() { waitUntilCanceled = true; })));

  KJ_EXPECT_LOG(ERROR, "test cancellation failure");
  request->cancelPendingWorkForHibernation();

  KJ_EXPECT(*callbackCanceled);
  KJ_EXPECT(waitUntilCanceled);
}

// Constructs the fixture's actor from `source`, a Durable Object class with an onHibernate
// handler that appends to `globalThis.events`, then calls `body`. The fixture is set up with
// `params`, apart from its module and actor, which this sets.
void withOnHibernateActor(kj::StringPtr source,
    kj::StringPtr actorId,
    kj::FunctionParam<void(TestFixture&, IoContext&, Worker::Actor&)> body,
    TestFixture::SetupParams params = {}) {
  params.mainModuleSource = source;
  params.actorId = Worker::Actor::Id(kj::str(actorId));
  params.actorClassName = "default"_kj;
  TestFixture fixture(kj::mv(params));
  auto& actor = fixture.getActor();
  auto context = fixture.newIoContext();
  actor.setIoContext(kj::addRef(*context));

  // Delivering a request constructs the class instance, which reads the handler.
  auto constructRequest = fixture.newIncomingRequest(*context);
  fixture.pollEventLoop();
  fixture.drainAndDestroy(kj::mv(constructRequest));
  KJ_ASSERT(actor.hasOnHibernateHandler());

  body(fixture, *context, actor);
}

kj::String readEvents(TestFixture& fixture) {
  kj::String events;
  fixture.enterWorkerLock([&](Worker::Lock& lock) {
    jsg::Lock& js = lock;
    js.withinHandleScope([&]() {
      v8::Context::Scope contextScope(lock.getContext());
      events = js.global().get(js, "events"_kj).toString(js);
    });
  });
  return events;
}

// Runs `actor`'s onHibernate handler in a new request, as WorkerEntrypoint::customEvent() does for
// an OnHibernateCustomEvent: it reports the event's onset to `tracer`, and abort() cancels it.
kj::Promise<EventOutcome> runOnHibernate(TestFixture& fixture,
    Worker::Actor& actor,
    kj::Maybe<TimerChannel&> timer = kj::none,
    kj::Maybe<kj::Rc<BaseTracer>> tracer = kj::none,
    kj::Maybe<tracing::InvocationSpanContext> triggerContext = kj::none) {
  auto reason = Worker::Actor::HibernationReason::INACTIVE;
  auto request =
      kj::heap<IoContext::IncomingRequest>(kj::addRef(KJ_ASSERT_NONNULL(actor.getIoContext())),
          kj::rc<TestFixture::DummyIoChannelFactory>(timer.orDefault(fixture.getTimerChannel())),
          kj::refcounted<RequestObserver>(), kj::mv(tracer), kj::mv(triggerContext),
          kj::none /* accessInfo */, kj::none /* selfTokenFactory */);
  KJ_IF_SOME(t, request->getWorkerTracer()) {
    t.setEventInfo(*request, OnHibernateCustomEvent(reason).getEventInfo());
  }
  return actor.getAbortCanceler().wrap(actor.runOnHibernate(kj::mv(request), reason));
}

// An actor whose onHibernate handler never settles, leaving a timer behind.
constexpr kj::StringPtr PENDING_ON_HIBERNATE_SOURCE = R"SCRIPT(
  import { DurableObject } from "cloudflare:workers";
  import { onHibernate } from "cloudflare:durable-objects";
  globalThis.events = "";
  export default class extends DurableObject {
    async [onHibernate]() {
      globalThis.events += "onHibernate;";
      setTimeout(() => { globalThis.events += "timer;"; }, 1000);
      await new Promise(() => {});
    }
  }
)SCRIPT"_kj;

// Starts the onHibernate handler of an actor running PENDING_ON_HIBERNATE_SOURCE, then calls
// `body` while the handler is pending.
void withPendingOnHibernate(kj::StringPtr actorId,
    kj::FunctionParam<void(TestFixture&, IoContext&, Worker::Actor&, kj::Promise<EventOutcome>&)>
        body) {
  withOnHibernateActor(PENDING_ON_HIBERNATE_SOURCE, actorId,
      [&](TestFixture& fixture, IoContext& context, Worker::Actor& actor) {
    auto promise = runOnHibernate(fixture, actor);
    KJ_EXPECT(!promise.poll(fixture.getWaitScope()));
    auto events = readEvents(fixture);
    KJ_ASSERT(events == "onHibernate;", events);

    body(fixture, context, actor, promise);
  });
}

KJ_TEST("runOnHibernate() runs the handler with the reason and returns its outcome") {
  constexpr kj::StringPtr source = R"SCRIPT(
    import { DurableObject } from "cloudflare:workers";
    import { onHibernate } from "cloudflare:durable-objects";
    globalThis.events = "";
    export default class extends DurableObject {
      async [onHibernate](info) {
        globalThis.events += `onHibernate:${info.reason}:${Object.isFrozen(info)};`;
      }
    }
  )SCRIPT"_kj;
  withOnHibernateActor(source, "on-hibernate-success-test"_kj,
      [](TestFixture& fixture, IoContext&, Worker::Actor& actor) {
    auto outcome = runOnHibernate(fixture, actor).wait(fixture.getWaitScope());

    KJ_EXPECT(outcome == EventOutcome::OK);
    KJ_EXPECT(readEvents(fixture) == "onHibernate:inactive:true;");
    actor.flushAfterOnHibernate().wait(fixture.getWaitScope());
  });
}

// Records, in order, the onset and return events reported to it, and the trace of the invocation
// whose onset it last saw.
class RecordingTracer final: public BaseTracer {
 public:
  kj::String events;
  kj::Maybe<tracing::TraceId> traceId;

  void setEventInfo(IoContext::IncomingRequest& request, tracing::EventInfo&& info) override {
    traceId = request.getInvocationSpanContext().getTraceId();
    KJ_IF_SOME(onHibernate, info.tryGet<tracing::OnHibernateEventInfo>()) {
      events = kj::str(events, "onHibernateOnset:", onHibernate.reason, ";");
    } else {
      events = kj::str(events, "onset;");
    }
  }
  void setReturn(kj::Maybe<kj::Date>, kj::Maybe<tracing::FetchResponseInfo>) override {
    events = kj::str(events, "return;");
  }

  void addLog(const tracing::InvocationSpanContext&,
      kj::Date,
      LogLevel,
      kj::String,
      tracing::LogErrorInfo) override {}
  void addSpanOpen(tracing::SpanId, tracing::SpanId, kj::ConstString, kj::Date) override {}
  void addSpanClose(tracing::SpanEndData&&, kj::Maybe<kj::Date>) override {}
  void addSpanUpdate(tracing::SpanId, tracing::SpanUpdate&&) override {}
  void addSpanAttribute(
      const tracing::InvocationSpanContext&, kj::ConstString, tracing::Attribute::Value) override {}
  void addException(const tracing::InvocationSpanContext&,
      kj::Date,
      kj::String,
      kj::String,
      kj::Maybe<kj::String>) override {}
  void addSpanException(tracing::SpanId,
      kj::Date,
      kj::Maybe<tracing::Exception::Code>,
      kj::String,
      kj::String,
      kj::Maybe<kj::String>) override {}
  void addDiagnosticChannelEvent(
      const tracing::InvocationSpanContext&, kj::Date, kj::String, kj::Array<kj::byte>) override {}
  void setOutcome(EventOutcome, kj::Duration, kj::Duration) override {}
  void recordTimestamp(kj::Date) override {}
  void setJsRpcInfo(
      const tracing::InvocationSpanContext&, kj::Date, const kj::ConstString&) override {}
  void markUnused() override {}
};

KJ_TEST("runOnHibernate() reports the handler to the tracer as an onHibernate event") {
  constexpr kj::StringPtr source = R"SCRIPT(
    import { DurableObject } from "cloudflare:workers";
    import { onHibernate } from "cloudflare:durable-objects";
    export default class extends DurableObject {
      async [onHibernate]() {}
    }
  )SCRIPT"_kj;
  withOnHibernateActor(source, "on-hibernate-trace-test"_kj,
      [](TestFixture& fixture, IoContext&, Worker::Actor& actor) {
    auto tracer = kj::rc<RecordingTracer>();
    runOnHibernate(fixture, actor, kj::none, kj::Rc<BaseTracer>(tracer.addRef()))
        .wait(fixture.getWaitScope());

    KJ_EXPECT(tracer->events == "onHibernateOnset:inactive;return;", tracer->events);
  });
}

KJ_TEST("runOnHibernate() runs the handler in the trace it's given") {
  constexpr kj::StringPtr source = R"SCRIPT(
    import { DurableObject } from "cloudflare:workers";
    import { onHibernate } from "cloudflare:durable-objects";
    export default class extends DurableObject {
      async [onHibernate]() {}
    }
  )SCRIPT"_kj;
  withOnHibernateActor(source, "on-hibernate-trigger-context-test"_kj,
      [](TestFixture& fixture, IoContext&, Worker::Actor& actor) {
    constexpr tracing::TraceId traceId(0x1234, 0x5678);
    auto tracer = kj::rc<RecordingTracer>();
    runOnHibernate(fixture, actor, kj::none, kj::Rc<BaseTracer>(tracer.addRef()),
        tracing::InvocationSpanContext(
            traceId, tracing::TraceId::nullId, tracing::SpanId::nullId, kj::none))
        .wait(fixture.getWaitScope());

    KJ_EXPECT(KJ_ASSERT_NONNULL(tracer->traceId) == traceId);
  });
}

KJ_TEST("canceling runOnHibernate() reports the handler's onset but no return") {
  withOnHibernateActor(PENDING_ON_HIBERNATE_SOURCE, "on-hibernate-trace-cancel-test"_kj,
      [](TestFixture& fixture, IoContext&, Worker::Actor& actor) {
    auto tracer = kj::rc<RecordingTracer>();
    auto promise = runOnHibernate(fixture, actor, kj::none, kj::Rc<BaseTracer>(tracer.addRef()));
    KJ_EXPECT(!promise.poll(fixture.getWaitScope()));

    promise = nullptr;

    KJ_EXPECT(tracer->events == "onHibernateOnset:inactive;", tracer->events);
  });
}

KJ_TEST("runOnHibernate() resolves when the handler throws, returning EXCEPTION") {
  constexpr kj::StringPtr source = R"SCRIPT(
    import { DurableObject } from "cloudflare:workers";
    import { onHibernate } from "cloudflare:durable-objects";
    globalThis.events = "";
    export default class extends DurableObject {
      async [onHibernate]() {
        throw new Error("handler failed");
      }
    }
  )SCRIPT"_kj;
  withOnHibernateActor(source, "on-hibernate-throw-test"_kj,
      [](TestFixture& fixture, IoContext&, Worker::Actor& actor) {
    auto outcome = runOnHibernate(fixture, actor).wait(fixture.getWaitScope());

    KJ_EXPECT(outcome == EventOutcome::EXCEPTION);
  });
}

// A TimerChannel whose limit timeouts have already expired.
struct ExpiredLimitTimerChannel final: public TimerChannel {
  explicit ExpiredLimitTimerChannel(TimerChannel& inner): inner(inner) {}
  void syncTime() override {
    inner.syncTime();
  }
  kj::Date now(kj::Maybe<kj::Date> clockClamp) override {
    return inner.now(clockClamp);
  }
  kj::Promise<void> atTime(kj::Date when) override {
    return inner.atTime(when);
  }
  kj::Promise<void> afterLimitTimeout(kj::Duration) override {
    return kj::READY_NOW;
  }
  TimerChannel& inner;
};

KJ_TEST("runOnHibernate() resolves when the handler exceeds its budget") {
  withOnHibernateActor(PENDING_ON_HIBERNATE_SOURCE, "on-hibernate-timeout-test"_kj,
      [](TestFixture& fixture, IoContext& context, Worker::Actor& actor) {
    ExpiredLimitTimerChannel timer(fixture.getTimerChannel());
    auto outcome = runOnHibernate(fixture, actor, timer).wait(fixture.getWaitScope());

    KJ_EXPECT(outcome == EventOutcome::EXCEEDED_WALL_TIME);
    KJ_EXPECT(readEvents(fixture) == "onHibernate;");
    KJ_EXPECT(context.getTimeoutCount() == 0);
  });
}

KJ_TEST("flushAfterOnHibernate() rejects when the handler's writes can't be flushed") {
  // The fixture's actor storage is read-only, so the flush of the write fails.
  constexpr kj::StringPtr source = R"SCRIPT(
    import { DurableObject } from "cloudflare:workers";
    import { onHibernate } from "cloudflare:durable-objects";
    globalThis.events = "";
    export default class extends DurableObject {
      async [onHibernate]() {
        this.ctx.storage.put("key", "value");
      }
    }
  )SCRIPT"_kj;
  withOnHibernateActor(source, "on-hibernate-flush-test"_kj,
      [](TestFixture& fixture, IoContext&, Worker::Actor& actor) {
    auto outcome = runOnHibernate(fixture, actor).wait(fixture.getWaitScope());
    KJ_EXPECT(outcome == EventOutcome::OK);

    KJ_EXPECT_LOG(ERROR, "actorCacheFlush");
    KJ_EXPECT_THROW_MESSAGE(
        "broken.outputGateBroken", actor.flushAfterOnHibernate().wait(fixture.getWaitScope()));
  }, {.flushActorStorage = true});
}

KJ_TEST("flushAfterOnHibernate() rejects if the actor was aborted while a flush was in flight") {
  constexpr kj::StringPtr source = R"SCRIPT(
    import { DurableObject } from "cloudflare:workers";
    import { onHibernate } from "cloudflare:durable-objects";
    globalThis.events = "";
    export default class extends DurableObject {
      async [onHibernate]() {
        this.ctx.storage.put("key", "value", { allowUnconfirmed: true });
      }
    }
  )SCRIPT"_kj;
  withOnHibernateActor(source, "on-hibernate-flush-abort-test"_kj,
      [](TestFixture& fixture, IoContext&, Worker::Actor& actor) {
    auto outcome = runOnHibernate(fixture, actor).wait(fixture.getWaitScope());
    KJ_EXPECT(outcome == EventOutcome::OK);
    // Polling runs the event loop until the flush's put is in flight.
    KJ_ASSERT(!actor.flushAfterOnHibernate().poll(fixture.getWaitScope()));

    actor.abort(KJ_EXCEPTION(FAILED, "test abort"));

    auto promise = actor.flushAfterOnHibernate();
    KJ_ASSERT(promise.poll(fixture.getWaitScope()));
    KJ_EXPECT_THROW_MESSAGE("actor was shut down", promise.wait(fixture.getWaitScope()));
  }, {.flushActorStorage = true, .blockActorStoragePuts = true});
}

KJ_TEST("flushAfterOnHibernate() drains pending WebSocket pump tasks") {
  constexpr kj::StringPtr source = R"SCRIPT(
    import { DurableObject } from "cloudflare:workers";
    import { onHibernate } from "cloudflare:durable-objects";
    globalThis.events = "";
    export default class extends DurableObject {
      async [onHibernate]() {}
    }
  )SCRIPT"_kj;
  bool pumpCanceled = false;
  withOnHibernateActor(source, "on-hibernate-ws-drain-test"_kj,
      [&](TestFixture& fixture, IoContext& context, Worker::Actor& actor) {
    auto paf = kj::newPromiseAndFulfiller<void>();
    context.addWebSocketPumpTask(
        kj::mv(paf.promise).attach(kj::defer([&]() { pumpCanceled = true; })));
    KJ_EXPECT(context.hasPendingWebSocketPumps());

    auto outcome = runOnHibernate(fixture, actor).wait(fixture.getWaitScope());
    KJ_EXPECT(outcome == EventOutcome::OK);
    // cancelPendingWorkForHibernation() must preserve pending WebSocket pumps so
    // flushAfterOnHibernate() can drain them.
    KJ_EXPECT(!pumpCanceled);
    KJ_EXPECT(context.hasPendingWebSocketPumps());

    auto flush = actor.flushAfterOnHibernate();
    KJ_EXPECT(!flush.poll(fixture.getWaitScope()));

    paf.fulfiller->fulfill();
    flush.wait(fixture.getWaitScope());
    KJ_EXPECT(!context.hasPendingWebSocketPumps());
  });
}

KJ_TEST("canceling runOnHibernate() cancels pending work but keeps abort watchers armed") {
  // These outlive the fixture, whose actor owns the context that holds the task and watcher.
  bool taskCanceled = false;
  bool watcherCanceled = false;
  withPendingOnHibernate("on-hibernate-cancel-test"_kj,
      [&](TestFixture&, IoContext& context, Worker::Actor&, kj::Promise<EventOutcome>& promise) {
    context.addTask(
        kj::Promise<void>(kj::NEVER_DONE).attach(kj::defer([&]() { taskCanceled = true; })));
    context.abortWhen(
        kj::Promise<void>(kj::NEVER_DONE).attach(kj::defer([&]() { watcherCanceled = true; })));
    KJ_EXPECT(context.getTimeoutCount() == 1);

    promise = nullptr;

    KJ_EXPECT(taskCanceled);
    KJ_EXPECT(context.getTimeoutCount() == 0);
    KJ_EXPECT(!watcherCanceled);
  });
}

KJ_TEST("aborting the actor cancels a pending runOnHibernate()") {
  bool pumpCanceled = false;
  withPendingOnHibernate("on-hibernate-abort-test"_kj,
      [&](TestFixture& fixture, IoContext& context, Worker::Actor& actor,
          kj::Promise<EventOutcome>& promise) {
    context.addWebSocketPumpTask(
        kj::Promise<void>(kj::NEVER_DONE).attach(kj::defer([&]() { pumpCanceled = true; })));
    KJ_EXPECT(context.hasPendingWebSocketPumps());

    actor.abort(KJ_EXCEPTION(FAILED, "test abort"));
    // abort() destroys the handler's IncomingRequest synchronously, so it can tear down the
    // IoContext.
    KJ_EXPECT(!context.hasCurrentIncomingRequest());
    KJ_EXPECT(pumpCanceled);
    KJ_EXPECT(!context.hasPendingWebSocketPumps());
    KJ_EXPECT_THROW_MESSAGE("test abort", promise.wait(fixture.getWaitScope()));
    // Without its IoContext, the actor can't run the handler again.
    KJ_EXPECT(!actor.hasOnHibernateHandler());
  });
}

KJ_TEST("runOnHibernate() is canceled if the actor was aborted after the event's dispatch") {
  struct Observer final: public RequestObserver {
    bool canceled = false;
    bool failed = false;
    void reportCanceled() override {
      canceled = true;
    }
    void reportFailure(const kj::Exception&, FailureSource) override {
      failed = true;
    }
  };
  withOnHibernateActor(PENDING_ON_HIBERNATE_SOURCE, "on-hibernate-abort-before-test"_kj,
      [](TestFixture& fixture, IoContext& context, Worker::Actor& actor) {
    auto observer = kj::refcounted<Observer>();
    // The request holds the IoContext, as that of the WorkerEntrypoint the event was dispatched to.
    auto request = kj::heap<IoContext::IncomingRequest>(kj::addRef(context),
        kj::rc<TestFixture::DummyIoChannelFactory>(fixture.getTimerChannel()),
        kj::addRef(*observer), kj::none /* workerTracer */, kj::none /* triggerContext */,
        kj::none /* accessInfo */, kj::none /* selfTokenFactory */);
    actor.abort(KJ_EXCEPTION(FAILED, "test abort"));

    KJ_EXPECT_THROW_MESSAGE("test abort",
        actor.runOnHibernate(kj::mv(request), Worker::Actor::HibernationReason::INACTIVE)
            .wait(fixture.getWaitScope()));
    KJ_EXPECT(readEvents(fixture) == "");
    KJ_EXPECT(observer->canceled);
    KJ_EXPECT(!observer->failed);
  });
}

KJ_TEST("ambient IoContext is hidden while another V8 isolate is entered") {
  auto io = kj::setupAsyncIo();
  TestFixture outer({.waitScope = io.waitScope, .useRealTimers = false});
  TestFixture inner({.waitScope = io.waitScope, .useRealTimers = false});

  outer.runInIoContext([&](const TestFixture::Environment& env) {
    KJ_EXPECT(IoContext::hasCurrent());
    KJ_EXPECT(&KJ_ASSERT_NONNULL(IoContext::tryCurrent()) == &env.context);
    KJ_EXPECT(env.context.isCurrent());
    KJ_EXPECT(env.context.getId().isCurrent());

    inner.enterWorkerLockSynchronously([&](Worker::Lock&) {
      KJ_EXPECT(!IoContext::hasCurrent());
      KJ_EXPECT(IoContext::tryCurrent() == kj::none);
      KJ_EXPECT(!env.context.isCurrent());
      KJ_EXPECT(!env.context.getId().isCurrent());
    });

    KJ_EXPECT(IoContext::hasCurrent());
    KJ_EXPECT(&KJ_ASSERT_NONNULL(IoContext::tryCurrent()) == &env.context);
    KJ_EXPECT(env.context.isCurrent());
    KJ_EXPECT(env.context.getId().isCurrent());
  });
}

// Expects `e` to be run()'s failure for lack of a current request: a JavaScript Error, so
// JavaScript sees its message rather than "internal error", carrying the detail callers check.
void expectNoCurrentIncomingRequestFailure(const kj::Exception& e) {
  KJ_EXPECT(e.getDetail(NO_CURRENT_INCOMING_REQUEST_DETAIL_ID) != kj::none, e);
  KJ_EXPECT(jsg::isTunneledException(e.getDescription()), e);
  KJ_EXPECT(e.getDescription().contains("no request in progress"), e);
}

// Expects the run() in startRun() to throw for lack of a current request, not return a promise.
template <typename StartRun>
void expectThrowsForNoCurrentIncomingRequest(StartRun&& startRun) {
  KJ_IF_SOME(e, kj::runCatchingExceptions([&]() { auto promise = startRun(); })) {
    expectNoCurrentIncomingRequestFailure(e);
  } else {
    KJ_FAIL_EXPECT("run() returned a promise without a current IncomingRequest");
  }
}

// Expects a run() whose request ended while it waited for a lock to reject.
void expectRejectsForNoCurrentIncomingRequest(kj::WaitScope& waitScope, kj::Promise<void> run) {
  KJ_IF_SOME(e, kj::runCatchingExceptions([&]() { run.wait(waitScope); })) {
    expectNoCurrentIncomingRequestFailure(e);
  } else {
    KJ_FAIL_EXPECT("run() succeeded without a current IncomingRequest");
  }
}

KJ_TEST("run() fails without running its callback when there is no current request") {
  TestFixture fixture;
  auto context = fixture.newIoContext();

  kj::Pin<bool> ran;  // Value-initialized to false.
  expectThrowsForNoCurrentIncomingRequest([&]() {
    return context->run([weakRan = ran.addWeak()](Worker::Lock&) {
      KJ_REQUIRE_NONNULL(weakRan.tryGet(), "test ended before run() settled") = true;
    });
  });
  KJ_EXPECT(!*ran);
}

KJ_TEST("run() in a critical section fails when there is no current request") {
  TestFixture fixture({.actorId = Worker::Actor::Id(kj::str("run-critical-section-test"))});
  auto& waitScope = fixture.getWaitScope();
  auto context = fixture.newIoContext();

  auto inputLock = fixture.getActor().getInputGate().wait(nullptr).wait(waitScope);
  auto criticalSection = inputLock.startCriticalSection();
  kj::Maybe<kj::Rc<InputGate::CriticalSection>> runIn = criticalSection->clone();
  kj::Pin<bool> ran;  // Value-initialized to false.
  expectThrowsForNoCurrentIncomingRequest([&]() {
    return context->run([weakRan = ran.addWeak()](Worker::Lock&) {
      KJ_REQUIRE_NONNULL(weakRan.tryGet(), "test ended before run() settled") = true;
    }, kj::mv(runIn));
  });
  KJ_EXPECT(!*ran);
}

KJ_TEST("run() fails if the request is gone once the input lock is acquired") {
  TestFixture fixture({.actorId = Worker::Actor::Id(kj::str("run-input-lock-test"))});
  auto& waitScope = fixture.getWaitScope();
  auto context = fixture.newIoContext();
  auto request = fixture.newIncomingRequest(*context);

  auto inputLock = fixture.getActor().getInputGate().wait(nullptr).wait(waitScope);
  kj::Pin<bool> ran;  // Value-initialized to false.
  auto run = context->run([weakRan = ran.addWeak()](Worker::Lock&) {
    KJ_REQUIRE_NONNULL(weakRan.tryGet(), "test ended before run() settled") = true;
  });
  KJ_EXPECT(!run.poll(waitScope));

  fixture.drainAndDestroy(kj::mv(request));
  { auto released = kj::mv(inputLock); }
  expectRejectsForNoCurrentIncomingRequest(waitScope, kj::mv(run));
  KJ_EXPECT(!*ran);
}

KJ_TEST("run() fails if the request is gone once the isolate lock is acquired") {
  auto io = kj::setupAsyncIo();
  TestFixture fixture({.waitScope = io.waitScope, .useRealTimers = false});
  TestFixture other({.waitScope = io.waitScope, .useRealTimers = false});
  auto context = fixture.newIoContext();
  auto request = fixture.newIncomingRequest(*context);

  // Holding another isolate's lock holds up the run, since a thread takes one at a time.
  auto asyncLock = other.takeAsyncLock();
  kj::Pin<bool> ran;  // Value-initialized to false.
  auto run = context->run([weakRan = ran.addWeak()](Worker::Lock&) {
    KJ_REQUIRE_NONNULL(weakRan.tryGet(), "test ended before run() settled") = true;
  });
  KJ_EXPECT(!run.poll(io.waitScope));

  fixture.drainAndDestroy(kj::mv(request));
  { auto released = kj::mv(asyncLock); }
  expectRejectsForNoCurrentIncomingRequest(io.waitScope, kj::mv(run));
  KJ_EXPECT(!*ran);
}

KJ_TEST("run() in a critical section fails with the abort reason of an aborted context") {
  TestFixture fixture({.actorId = Worker::Actor::Id(kj::str("run-critical-section-abort-test"))});
  auto& waitScope = fixture.getWaitScope();
  auto context = fixture.newIoContext();
  context->abort(KJ_EXCEPTION(FAILED, "test abort"));

  auto inputLock = fixture.getActor().getInputGate().wait(nullptr).wait(waitScope);
  auto criticalSection = inputLock.startCriticalSection();
  kj::Maybe<kj::Rc<InputGate::CriticalSection>> runIn = criticalSection->clone();
  bool ran = false;
  KJ_EXPECT_THROW_MESSAGE("test abort",
      auto promise = context->run([&ran](Worker::Lock&) { ran = true; }, kj::mv(runIn)));
  KJ_EXPECT(!ran);
}

KJ_TEST("runOnHibernate() drops the cross-context actions queued while the actor was idle") {
  constexpr kj::StringPtr source = R"SCRIPT(
    import { DurableObject } from "cloudflare:workers";
    import { onHibernate } from "cloudflare:durable-objects";
    globalThis.events = "";
    export default class extends DurableObject {
      async [onHibernate]() {
        globalThis.events += "onHibernate;";
      }
    }
  )SCRIPT"_kj;
  withOnHibernateActor(source, "on-hibernate-queued-actions-test"_kj,
      [](TestFixture& fixture, IoContext& context, Worker::Actor& actor) {
    auto executor = context.getCrossContextExecutor();
    uint ran = 0;
    KJ_ASSERT(executor.tryExecute([&ran](jsg::Lock&) { ++ran; }));
    fixture.pollEventLoop();

    auto outcome = runOnHibernate(fixture, actor).wait(fixture.getWaitScope());

    KJ_EXPECT(outcome == EventOutcome::OK);
    KJ_EXPECT(readEvents(fixture) == "onHibernate;", readEvents(fixture));
    KJ_EXPECT(ran == 0, ran);
    KJ_EXPECT(executor.getQueuedActionCountForTest() == 0, executor.getQueuedActionCountForTest());
    KJ_EXPECT(context.getAbortReason() == kj::none, context.getAbortReason());
  });
}

KJ_TEST("runOnHibernate() runs the cross-context actions queued during the handler, but not those "
        "queued while the actor was idle") {
  // The handler waits for the test to call resume() from a cross-context action.
  constexpr kj::StringPtr source = R"SCRIPT(
    import { DurableObject } from "cloudflare:workers";
    import { onHibernate } from "cloudflare:durable-objects";
    globalThis.events = "";
    export default class extends DurableObject {
      async [onHibernate]() {
        globalThis.events += "onHibernate;";
        await new Promise((resolve) => { globalThis.resume = resolve; });
        globalThis.events += "resumed;";
      }
    }
  )SCRIPT"_kj;
  withOnHibernateActor(source, "on-hibernate-handler-actions-test"_kj,
      [](TestFixture& fixture, IoContext& context, Worker::Actor& actor) {
    auto& waitScope = fixture.getWaitScope();
    auto executor = context.getCrossContextExecutor();

    // Queued just before the handler, so the context hasn't woken up for it yet.
    uint idleRan = 0;
    KJ_ASSERT(executor.tryExecute([&idleRan](jsg::Lock&) { ++idleRan; }));
    auto promise = runOnHibernate(fixture, actor);
    KJ_EXPECT(!promise.poll(waitScope));
    KJ_EXPECT(readEvents(fixture) == "onHibernate;", readEvents(fixture));

    KJ_ASSERT(executor.tryExecute([](jsg::Lock& js) {
      auto resume = KJ_ASSERT_NONNULL(js.global().get(js, "resume"_kj).tryCast<jsg::JsFunction>());
      resume.call(js, js.undefined(), js.undefined());
    }));
    auto outcome = promise.wait(waitScope);

    KJ_EXPECT(outcome == EventOutcome::OK);
    KJ_EXPECT(readEvents(fixture) == "onHibernate;resumed;", readEvents(fixture));
    KJ_EXPECT(idleRan == 0, idleRan);
    KJ_EXPECT(context.getAbortReason() == kj::none, context.getAbortReason());
  });
}

KJ_TEST("OnHibernateCustomEvent::sendRpc() delivers the reason, outcome and cancellation") {
  kj::Maybe<Worker::Actor::HibernationReason> seenReason;
  bool hang = false;
  bool started = false;
  bool canceled = false;

  class Server final: public rpc::EventDispatcher::Server {
   public:
    Server(kj::Maybe<Worker::Actor::HibernationReason>& seenReason,
        bool& hang,
        bool& started,
        bool& canceled)
        : seenReason(seenReason),
          hang(hang),
          started(started),
          canceled(canceled) {}

    kj::Promise<void> onHibernate(OnHibernateContext context) override {
      seenReason = context.getParams().getReason();
      started = true;
      if (hang) {
        return kj::Promise<void>(kj::NEVER_DONE).attach(kj::defer([&canceled = canceled]() {
          canceled = true;
        }));
      }
      context.getResults().setResult(EventOutcome::EXCEEDED_WALL_TIME);
      return kj::READY_NOW;
    }

   private:
    kj::Maybe<Worker::Actor::HibernationReason>& seenReason;
    bool& hang;
    bool& started;
    bool& canceled;
  };

  auto io = kj::setupAsyncIo();
  capnp::ByteStreamFactory byteStreamFactory;
  kj::HttpHeaderTable::Builder headerTableBuilder;
  capnp::HttpOverCapnpFactory httpOverCapnpFactory(byteStreamFactory,
      capnp::HttpOverCapnpFactory::HeaderIdBundle(headerTableBuilder),
      capnp::HttpOverCapnpFactory::LEVEL_2);
  rpc::EventDispatcher::Client dispatcher(kj::heap<Server>(seenReason, hang, started, canceled));

  // Not the default reason, so that the test fails if the reason isn't sent.
  OnHibernateCustomEvent event(Worker::Actor::HibernationReason::CODE_UPDATED);
  auto result = event
                    .sendRpc(httpOverCapnpFactory, byteStreamFactory,
                        getUnsupportedFrankenvalueHandler(), dispatcher)
                    .wait(io.waitScope);
  KJ_EXPECT(seenReason == Worker::Actor::HibernationReason::CODE_UPDATED);
  KJ_EXPECT(result.outcome == EventOutcome::EXCEEDED_WALL_TIME);

  hang = true;
  started = false;
  auto pending = event.sendRpc(
      httpOverCapnpFactory, byteStreamFactory, getUnsupportedFrankenvalueHandler(), dispatcher);
  KJ_EXPECT(!pending.poll(io.waitScope));
  KJ_EXPECT(started);
  KJ_EXPECT(!canceled);

  pending = nullptr;
  KJ_EXPECT(canceled);
}

KJ_TEST("prepareForOnHibernate() invalidates old reentry callbacks while allowing new ones") {
  constexpr kj::StringPtr source = R"SCRIPT(
    import { DurableObject } from "cloudflare:workers";
    import { onHibernate } from "cloudflare:durable-objects";
    globalThis.events = "";
    export default class extends DurableObject {
      async [onHibernate](info) {
        globalThis.events += `onHibernate-start:${info.reason};`;
        await new Promise((resolve) => { globalThis.finishHook = resolve; });
        globalThis.events += "onHibernate-end;";
      }
    }
  )SCRIPT"_kj;

  // Declared before fixture so they outlive the IoContext that holds the task and watcher.
  bool taskCanceled = false;
  bool watcherCanceled = false;
  withOnHibernateActor(source, "prepare-reentry-test"_kj,
      [&](TestFixture& fixture, IoContext& context, Worker::Actor& actor) {
    auto& waitScope = fixture.getWaitScope();
    auto req = fixture.newIncomingRequest(context);

    context.addWaitUntil(
        kj::Promise<void>(kj::NEVER_DONE).attach(kj::defer([&]() { taskCanceled = true; })));
    context.abortWhen(
        kj::Promise<void>(kj::NEVER_DONE).attach(kj::defer([&]() { watcherCanceled = true; })));

    kj::Function<kj::Promise<void>()> oldInFlight;
    kj::Function<kj::Promise<void>()> oldStrong;
    kj::Function<kj::Promise<void>()> oldWeak;
    context
        .run([&](Worker::Lock&, IoContext& ctx) {
      oldInFlight = ctx.makeReentryCallback(
          [](Worker::Lock&, IoContext&) { return kj::Promise<void>(kj::NEVER_DONE); });
      auto unexpected = [](Worker::Lock&, IoContext&) {
        KJ_FAIL_EXPECT("pre-retirement callback ran during onHibernate");
      };
      oldStrong = ctx.makeReentryCallback(unexpected);
      oldWeak = ctx.makeReentryCallbackWeak(unexpected);
    }).wait(waitScope);

    auto pendingOld = oldInFlight();
    KJ_EXPECT(!pendingOld.poll(waitScope));

    // Keep the active request inside abortCanceler (as WorkerEntrypoint does) and queue a
    // cross-context action right before prepareForOnHibernate().
    auto inFlightReq =
        actor.getAbortCanceler().wrap(kj::Promise<void>(kj::NEVER_DONE).attach(kj::mv(req)));
    KJ_EXPECT(!inFlightReq.poll(waitScope));

    bool prePrepareActionRan = false;
    auto executor = context.getCrossContextExecutor();
    KJ_ASSERT(executor.tryExecute([&](jsg::Lock&) { prePrepareActionRan = true; }));

    KJ_ASSERT(actor.prepareForOnHibernate(KJ_EXCEPTION(DISCONNECTED, "jsg.Error: superseded")));
    KJ_EXPECT(taskCanceled);
    KJ_EXPECT(!watcherCanceled);
    KJ_EXPECT(kj::runCatchingExceptions([&]() { inFlightReq.wait(waitScope); }) != kj::none);
    KJ_EXPECT_THROW_MESSAGE("The Durable Object is hibernating.", pendingOld.wait(waitScope));

    // Start onHibernate (using CODE_UPDATED) and suspend inside it.
    auto hookReq = fixture.newUndeliveredIncomingRequest(context);
    auto hookPromise = actor.getAbortCanceler().wrap(
        actor.runOnHibernate(kj::mv(hookReq), Worker::Actor::HibernationReason::CODE_UPDATED));
    KJ_EXPECT(!hookPromise.poll(waitScope));
    KJ_EXPECT(readEvents(fixture) == "onHibernate-start:codeUpdated;");
    KJ_EXPECT(!prePrepareActionRan);

    // Pre-retirement retained callbacks and cross-context executors must be rejected during
    // onHibernate.
    KJ_EXPECT_THROW_MESSAGE("The Durable Object is hibernating.", oldStrong());
    KJ_EXPECT_THROW_MESSAGE("The Durable Object is hibernating.", oldWeak());
    bool staleActionRan = false;
    KJ_EXPECT(!executor.tryExecute([&](jsg::Lock&) { staleActionRan = true; }));

    // New callbacks and cross-context actions created during onHibernate must still work.
    kj::Function<kj::Promise<bool>()> hookCallback;
    context
        .run([&](Worker::Lock&, IoContext& ctx) {
      hookCallback = ctx.makeReentryCallback([](Worker::Lock&, IoContext&) { return true; });
    }).wait(waitScope);
    KJ_EXPECT(hookCallback().wait(waitScope));

    bool hookActionRan = false;
    auto hookExecutor = context.getCrossContextExecutor();
    KJ_ASSERT(hookExecutor.tryExecute([&](jsg::Lock&) { hookActionRan = true; }));
    fixture.pollEventLoop();
    KJ_EXPECT(hookActionRan);
    KJ_EXPECT(!staleActionRan);

    // Finish onHibernate and verify the hook's own callback is now rejected too.
    context
        .run([](Worker::Lock& lock) {
      jsg::Lock& js = lock;
      js.withinHandleScope([&]() {
        KJ_ASSERT_NONNULL(js.global().get(js, "finishHook"_kj).tryCast<jsg::JsFunction>())
            .call(js, js.undefined());
      });
    }).wait(waitScope);
    KJ_EXPECT(hookPromise.wait(waitScope) == EventOutcome::OK);
    KJ_EXPECT(readEvents(fixture) == "onHibernate-start:codeUpdated;onHibernate-end;");
    KJ_EXPECT_THROW_MESSAGE("The Durable Object is hibernating.", hookCallback());
    actor.flushAfterOnHibernate().wait(waitScope);
  });
}

}  // namespace
}  // namespace workerd
