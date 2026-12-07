// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include "entrypoint-invocation.h"

#include <workerd/api/global-scope.h>
#include <workerd/util/sentry.h>
#include <workerd/util/use-perfetto-categories.h>

namespace workerd::entrypoint {

void startScheduledInWaitUntil(IoContext& context,
    kj::Date scheduledTime,
    kj::String cron,
    kj::Maybe<kj::String> entrypointName,
    kj::Maybe<Worker::VersionInfo> versionInfo,
    Frankenvalue props,
    kj::Maybe<IncomingRequestAccess> access) {
  // Scheduled handlers run entirely in waitUntil() tasks.
  context.addWaitUntil(
      context.run([scheduledTime, cron = kj::mv(cron), entrypointName = kj::mv(entrypointName),
                      versionInfo = kj::mv(versionInfo), props = kj::mv(props),
                      access = kj::mv(access)](Worker::Lock& lock, IoContext& context) mutable {
    TRACE_EVENT("workerd", "WorkerEntrypoint::runScheduled() run");
    auto traceScope = context.makeRequestTraceScope(lock);

    lock.getGlobalScope().startScheduled(scheduledTime, cron, lock,
        lock.getExportedHandler(entrypointName, kj::mv(versionInfo), kj::mv(props),
            context.getActor(), kj::mv(access)));
  }));
}

TestHandles getTestHandles(Worker::Lock& lock, IoContext& context, HandlerLookup lookup) {
  jsg::Lock& js = lock;
  auto exportedHandler = lock.getExportedHandler(
      lookup.entrypointName.map([](kj::String& name) -> kj::StringPtr { return name; }),
      kj::mv(lookup.versionInfo), kj::mv(lookup.props), context.getActor(), kj::mv(lookup.access));
  auto test = lock.getGlobalScope().getTestHandler(js,
      exportedHandler.map(
          [](kj::Own<api::ExportedHandler>& h) -> api::ExportedHandler& { return *h; }));
  // getTestHandler() has thrown if there is no exported handler.
  auto& h = *KJ_ASSERT_NONNULL(exportedHandler);
  // The handles stay valid in the lock's HandleScope once the ExportedHandler is gone.
  TestHandles handles{
    .test = test,
    .handler = h.self.getHandle(js),
    .env = h.env.getHandle(js),
    .ctx = js.v8Undefined(),
  };
  KJ_IF_SOME(c, h.getCtx(js)) {
    handles.ctx = c.getHandle(js);
  }
  return handles;
}

v8::Local<v8::Promise> startBench(Worker::Lock& lock,
    IoContext& context,
    HandlerLookup lookup,
    kj::ArrayPtr<const capnp::word> params) {
  jsg::Lock& js = lock;
  auto exportedHandler = lock.getExportedHandler(
      lookup.entrypointName.map([](kj::String& name) -> kj::StringPtr { return name; }),
      kj::mv(lookup.versionInfo), kj::mv(lookup.props), context.getActor(), kj::mv(lookup.access));
  auto& h = *JSG_REQUIRE_NONNULL(exportedHandler, Error,
      "Benchmarks are not currently supported with Service Workers syntax.");
  v8::Local<v8::Value> ctx = js.v8Undefined();
  KJ_IF_SOME(c, h.getCtx(js)) {
    ctx = c.getHandle(js);
  }
  return lock.getWorker().getIsolate().getApi().runBench(
      js, h.self.getHandle(js), h.env.getHandle(js), ctx, params);
}

kj::Promise<WorkerInterface::AlarmResult> runAlarmHandler(IoContext::IncomingRequest& request,
    kj::Date scheduledTime,
    uint32_t retryCount,
    HandlerLookup lookup) {
  return request.getContext().run([scheduledTime, retryCount, &request, lookup = kj::mv(lookup)](
                                      Worker::Lock& lock, IoContext& context) mutable {
    auto traceScope = context.makeRequestTraceScope(lock);

    // If we have an invalid timeout, set it to the default value of 15 minutes.
    auto timeout = context.getLimitEnforcer().getAlarmLimit();
    if (timeout == 0 * kj::MILLISECONDS) {
      LOG_NOSENTRY(WARNING, "Invalid alarm timeout value. Using 15 minutes", timeout);
      timeout = 15 * kj::MINUTES;
    }

    auto handler = lock.getExportedHandler(lookup.entrypointName, kj::mv(lookup.versionInfo),
        kj::mv(lookup.props), context.getActor(), kj::mv(lookup.access));
    // runAlarm()'s continuation refers to the handler, which may be a per-event heap copy.
    return lock.getGlobalScope()
        .runAlarm(scheduledTime, timeout, retryCount, request, lock, handler)
        .attach(kj::mv(handler));
  });
}

}  // namespace workerd::entrypoint
