// Copyright (c) 2017-2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include "scheduler.h"

#include "global-scope.h"
#include "scheduler-bootstrap.h"

#include <workerd/io/io-context.h>

namespace workerd::api {

jsg::Promise<void> Scheduler::wait(
    jsg::Lock& js, double delay, jsg::Optional<WaitOptions> maybeOptions) {
  kj::Maybe<JsAbortSignal> maybeSignal;
  KJ_IF_SOME(options, maybeOptions) {
    maybeSignal = kj::mv(options.signal);
  }
  return waitImpl(js, delay, kj::mv(maybeSignal));
}

jsg::Promise<void> Scheduler::waitImpl(
    jsg::Lock& js, double delay, kj::Maybe<JsAbortSignal> maybeSignal) {
  auto context = js.v8Context();
  auto& global = jsg::extractInternalPointer<ServiceWorkerGlobalScope, true>(
      js.v8Isolate, context, context->Global(), jsg::kNonResourceWrappableTagRange);

  // The timer callback already runs under the isolate lock. Resolve here so the
  // continuation runs during this turn's microtask checkpoint.
  auto waitForTimer = [&]() {
    auto [promise, resolver] = js.newPromiseAndResolver<void>();
    global.setTimeoutInternal([resolver = kj::mv(resolver)](jsg::Lock& lock) mutable {
      resolver.resolve(lock);
    }, delay, "scheduler.wait"_kj);
    return kj::mv(promise);
  };

  KJ_IF_SOME(s, maybeSignal) {
    if (s.getNeverAborts(js)) return waitForTimer();
    auto& ioContext = IoContext::current();
    if (s.getAborted(js)) {
      return js.rejectedPromise<void>(s.getReason(js));
    }

    // JsAbortSignal::wrap cancels a KJ promise in the originating IoContext.
    // TODO(cleanup): Use addAbortAction to settle the JS promise directly on abort too.
    auto paf = kj::newPromiseAndFulfiller<void>();
    auto timeoutId = global.setTimeoutInternal(
        [fulfiller = ioContext.addObject(kj::mv(paf.fulfiller))](jsg::Lock&) mutable {
      fulfiller->fulfill();
    }, delay, "scheduler.wait"_kj);
    auto promise = s.wrap(js, kj::mv(paf.promise));
    // When the signal aborts and the canceler drops the promise, clear the underlying
    // timeout to free the quota slot. clearTimeoutImpl is a no-op if the timeout has
    // already fired, so this is safe on the normal completion path as well.
    return ioContext.awaitIo(js, promise.attach(kj::defer([timeoutId, &ioContext]() {
      ioContext.clearTimeoutImpl(TimeoutId::fromNumber(timeoutId));
    })));
  }

  return waitForTimer();
}

jsg::JsValue schedulerWaitForBootstrap(jsg::Lock& js, double delay, jsg::JsValue signal) {
  kj::Maybe<JsAbortSignal> maybeSignal;
  if (!signal.isUndefined()) {
    maybeSignal = JSG_REQUIRE_NONNULL(JsAbortSignal::tryUnwrap(js, signal), TypeError,
        "Incorrect type for the 'signal' field on 'WaitOptions': the provided value is not of "
        "type 'AbortSignal'.");
  }
  return jsg::JsValue(Scheduler::waitImpl(js, delay, kj::mv(maybeSignal)).consumeHandle(js));
}

}  // namespace workerd::api
