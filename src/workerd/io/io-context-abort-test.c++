// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0
//
// Tests of IoContext::abort() behavior.

#include <workerd/io/io-context.h>
#include <workerd/tests/test-fixture.h>

#include <kj/test.h>

namespace workerd {
namespace {

KJ_TEST("JS queued before abort() does not run after it") {
  TestFixture fixture;
  auto request = fixture.newIncomingRequest();
  auto& context = request->getContext();
  auto& waitScope = fixture.getWaitScope();

  bool firstRan = false;
  bool secondRan = false;

  // Simulate outstanding I/O, as in a real request that has pending subrequests, streams, etc.
  // (e.g. awaitIo() attaches a pending event to every promise it awaits). Without this, the
  // registerPendingEvent() call in runImpl() happens to throw the abort exception as a side
  // effect of hang detection, masking the gap this test covers. With an existing PendingEvent
  // alive -- or in an actor context, which doesn't use pending events at all -- it performs no
  // abort check.
  auto pendingEvent = context.registerPendingEvent();

  // Make two back-to-back calls to run(). Both pass the abort check at the top of runSingle()
  // before either has acquired the isolate lock and entered JS. The first run aborts the context,
  // so the second must be refused rather than executed.
  auto first = context.run([&firstRan](Worker::Lock&, IoContext& context) {
    firstRan = true;
    context.abort(KJ_EXCEPTION(FAILED, "jsg.Error: test abort reason"));
  });
  auto second = context.run([&secondRan](Worker::Lock&) { secondRan = true; });

  first.wait(waitScope);
  KJ_EXPECT(firstRan);

  KJ_EXPECT_THROW_MESSAGE("test abort reason", second.wait(waitScope));
  KJ_EXPECT(!secondRan);

  fixture.drainAndDestroy(kj::mv(request));
}

KJ_TEST("abort notifies current and future observers") {
  TestFixture fixture;
  auto request = fixture.newIncomingRequest();
  auto& context = request->getContext();
  auto& waitScope = fixture.getWaitScope();

  auto canceled = context.onAbort();
  canceled = nullptr;
  auto first = context.onAbort();
  auto second = context.onAbort();

  context.abort(KJ_EXCEPTION(FAILED, "first abort reason"));
  context.abort(KJ_EXCEPTION(FAILED, "ignored abort reason"));

  KJ_EXPECT_THROW_MESSAGE("first abort reason", first.wait(waitScope));
  KJ_EXPECT_THROW_MESSAGE("first abort reason", second.wait(waitScope));
  KJ_EXPECT_THROW_MESSAGE("first abort reason", context.onAbort().wait(waitScope));
  KJ_IF_SOME(reason, context.getAbortReason()) {
    KJ_EXPECT(reason.getDescription().contains("first abort reason"_kj));
  } else {
    KJ_FAIL_ASSERT("abort reason was not retained");
  }

  fixture.drainAndDestroy(kj::mv(request));
}

KJ_TEST("limit termination in run() aborts before a queued yield continuation runs") {
  TestFixture fixture;
  auto request = fixture.newIncomingRequest();
  auto& context = request->getContext();
  auto& waitScope = fixture.getWaitScope();

  bool yieldRan = false;
  bool abortedBeforeYield = false;
  kj::Maybe<kj::Promise<void>> yieldPromise;

  auto runPromise = context.run([&](Worker::Lock& lock, IoContext& ctx) {
    yieldPromise = kj::yield().then([&]() {
      yieldRan = true;
      abortedBeforeYield = ctx.getAbortReason() != kj::none;
    });

    // TestFixture's onLimitsExceeded() never resolves, mirroring an async/cross-thread limit
    // notification that has not yet been dispatched onto the local event loop.
    fixture.setLimitsExceeded(EventOutcome::EXCEEDED_MEMORY);
    lock.getIsolate()->TerminateExecution();
    auto script = jsg::check(
        v8::Script::Compile(lock.getContext(), jsg::v8StrIntern(lock.getIsolate(), "1 + 1")));
    jsg::check(script->Run(lock.getContext()));
  });

  KJ_EXPECT_THROW_MESSAGE("the test exceeded its limits", runPromise.wait(waitScope));
  KJ_ASSERT_NONNULL(yieldPromise).wait(waitScope);
  KJ_EXPECT(yieldRan);
  KJ_EXPECT(abortedBeforeYield);

  fixture.drainAndDestroy(kj::mv(request));
}

KJ_TEST("limit termination in microtasks aborts before a queued yield continuation runs") {
  TestFixture fixture;
  auto request = fixture.newIncomingRequest();
  auto& context = request->getContext();
  auto& waitScope = fixture.getWaitScope();

  bool yieldRan = false;
  bool abortedBeforeYield = false;
  kj::Maybe<kj::Promise<void>> yieldPromise;

  auto runPromise = context.run([&](Worker::Lock& lock, IoContext& ctx) {
    yieldPromise = kj::yield().then([&]() {
      yieldRan = true;
      abortedBeforeYield = ctx.getAbortReason() != kj::none;
    });

    jsg::Lock& js = lock;
    auto fn = js.wrapSimpleFunction(
        lock.getContext(), [&fixture](jsg::Lock& js, const v8::FunctionCallbackInfo<v8::Value>&) {
      fixture.setLimitsExceeded(EventOutcome::EXCEEDED_MEMORY);
      js.v8Isolate->TerminateExecution();
    }, jsg::Once::YES);
    lock.getContext()->GetMicrotaskQueue()->EnqueueMicrotask(lock.getIsolate(), fn);
  });

  runPromise.wait(waitScope);
  KJ_ASSERT_NONNULL(yieldPromise).wait(waitScope);
  KJ_EXPECT(yieldRan);
  KJ_EXPECT(abortedBeforeYield);

  fixture.drainAndDestroy(kj::mv(request));
}

}  // namespace
}  // namespace workerd
