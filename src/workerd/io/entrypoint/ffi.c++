// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include "ffi.h"

#include <workerd/io/entrypoint/ffi.rs.h>
#include <workerd/rust/worker/bridge.h>

using namespace kj_rs;

namespace workerd::entrypoint {

IoContext::IncomingRequest& invocation_request(Invocation& invocation) {
  return *invocation.request;
}

kj::Own<IoContext::IncomingRequest> invocation_take_request(Invocation& invocation) {
  return kj::mv(invocation.request);
}

namespace {

// Finds the test event's handler, as the prelude of the run that calls it: its test() function,
// the handler, env and ctx, in that order.
class TestHandlerLookupPrelude final: public io_context::RunPrelude {
 public:
  explicit TestHandlerLookupPrelude(HandlerLookup lookup): lookup(kj::mv(lookup)) {}

  kj::Array<v8::Local<v8::Value>> run(Worker::Lock& lock, IoContext& context) override {
    auto handles = getTestHandles(lock, context, kj::mv(lookup));
    return kj::arr(handles.test, handles.handler, handles.env, handles.ctx);
  }

  kj::StringPtr spanName() const override {
    return "WorkerEntrypoint::test() run"_kj;
  }

 private:
  HandlerLookup lookup;
};

// Starts the bench event's handler with startBench(), as the prelude of the run that waits for
// its group, and returns the group's promise.
class BenchStartPrelude final: public io_context::RunPrelude {
 public:
  BenchStartPrelude(HandlerLookup lookup, kj::Array<capnp::word> params)
      : lookup(kj::mv(lookup)),
        params(kj::mv(params)) {}

  kj::Array<v8::Local<v8::Value>> run(Worker::Lock& lock, IoContext& context) override {
    return kj::arr<v8::Local<v8::Value>>(startBench(lock, context, kj::mv(lookup), params));
  }

  kj::StringPtr spanName() const override {
    return "WorkerEntrypoint::bench() run"_kj;
  }

 private:
  HandlerLookup lookup;
  kj::Array<capnp::word> params;
};

}  // namespace

kj::Own<io_context::RunPrelude> invocation_take_test_handler_lookup(Invocation& invocation) {
  return kj::heap<TestHandlerLookupPrelude>(HandlerLookup{
    .entrypointName = kj::mv(invocation.entrypointName),
    .versionInfo = kj::mv(invocation.versionInfo),
    .props = kj::mv(invocation.props),
    .access = invocation.request->getAccess(),
  });
}

kj::Own<io_context::RunPrelude> invocation_take_bench_start(
    Invocation& invocation, ::rust::Slice<const uint64_t> params) {
  static_assert(sizeof(capnp::word) == sizeof(uint64_t));
  auto words = kj::heapArray<capnp::word>(params.size());
  words.asBytes().copyFrom(kj::asBytes(params.data(), params.size()));
  return kj::heap<BenchStartPrelude>(
      HandlerLookup{
        .entrypointName = kj::mv(invocation.entrypointName),
        .versionInfo = kj::mv(invocation.versionInfo),
        .props = kj::mv(invocation.props),
        .access = invocation.request->getAccess(),
      },
      kj::mv(words));
}

kj::TaskSet& invocation_wait_until_tasks(Invocation& invocation) {
  return invocation.waitUntilTasks;
}

void invocation_start_scheduled_in_wait_until(
    Invocation& invocation, kj::Date scheduledTime, ::rust::Slice<const kj::byte> cron) {
  startScheduledInWaitUntil(invocation.request->getContext(), scheduledTime,
      kj::str(cron.as<Kj>().asChars()), kj::mv(invocation.entrypointName),
      kj::mv(invocation.versionInfo), kj::mv(invocation.props), invocation.request->getAccess());
}

kj::Promise<kj::Own<AlarmResult>> invocation_run_alarm_handler(
    Invocation& invocation, kj::Date scheduledTime, uint32_t retryCount) {
  // kj::evalNow() makes an exception that runAlarmHandler() throws reject the promise: cxx has no
  // way to carry a synchronous throw from an async function to Rust.
  return kj::evalNow([&]() {
    return runAlarmHandler(*invocation.request, scheduledTime, retryCount,
        HandlerLookup{
          .entrypointName = kj::mv(invocation.entrypointName),
          .versionInfo = kj::mv(invocation.versionInfo),
          .props = kj::mv(invocation.props),
          .access = invocation.request->getAccess(),
        });
  }).then([](AlarmResult result) { return kj::heap(kj::mv(result)); });
}

::workerd::rust::worker::AlarmOutcome alarm_result_outcome(const AlarmResult& result) {
  return ::workerd::rust::worker::toRustAlarmOutcome(result.asOutcome());
}

kj::Own<AlarmResult> alarm_result_from_outcome(::workerd::rust::worker::AlarmOutcome outcome) {
  auto kjOutcome = outcome.as<Kj>();
  return kj::heap(AlarmResult{
    .retry = kjOutcome.retry,
    .retryCountsAgainstLimit = kjOutcome.retryCountsAgainstLimit,
    .outcome = kjOutcome.outcome,
  });
}

kj::Own<AlarmResult> alarm_result_deduplicated(::workerd::rust::worker::AlarmOutcome outcome) {
  auto result = alarm_result_from_outcome(outcome);
  result->deduplicated = true;
  return result;
}

kj::Promise<WorkerInterface::ScheduledResult> runScheduled(
    kj::Own<Invocation> invocation, kj::Date scheduledTime, kj::StringPtr cron) {
  auto scheduled =
      scheduled_event_start(kj::mv(invocation), scheduledTime, cron.asBytes().as<Rust>());
  return scheduled_event_finish(kj::mv(scheduled))
      .then([](::workerd::rust::worker::ScheduledResult result) { return result.as<Kj>(); });
}

kj::Promise<WorkerInterface::AlarmResult> runAlarm(
    kj::Own<Invocation> invocation, kj::Date scheduledTime, uint32_t retryCount) {
  auto alarm = alarm_event_start(kj::mv(invocation), scheduledTime, retryCount);
  return alarm_event_finish(kj::mv(alarm)).then([](kj::Own<AlarmResult> result) {
    return kj::mv(*result);
  });
}

kj::Promise<bool> runTest(kj::Own<Invocation> invocation) {
  return test_event_finish(test_event_start(kj::mv(invocation)));
}

kj::Promise<kj::Array<capnp::word>> runBench(
    kj::Own<Invocation> invocation, kj::Array<capnp::word> params) {
  static_assert(sizeof(capnp::word) == sizeof(uint64_t));
  auto words = kj::arrayPtr(reinterpret_cast<const uint64_t*>(params.begin()), params.size());
  auto bench = bench_event_start(kj::mv(invocation), words.as<kj_rs::Rust>());
  return bench_event_finish(kj::mv(bench)).then([](::rust::Vec<uint64_t> words) {
    // The group's words stay in the Rust vector, which the array owns.
    auto group = kj::arrayPtr(reinterpret_cast<capnp::word*>(words.data()), words.size());
    return group.attach(kj::mv(words));
  });
}

}  // namespace workerd::entrypoint
