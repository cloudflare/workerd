// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#pragma once

#include <workerd/io/worker-interface.h>
#include <workerd/rust/kj/ffi.h>
#include <workerd/rust/kj/http.rs.h>

#include <kj-rs/date.h>

#include <kj/compat/http.h>

namespace workerd::rust::worker {

using kj::HttpHeaders;
using HttpServiceResponse = kj::HttpService::Response;
using kj::AsyncInputStream;
using kj::AsyncIoStream;
using ConnectResponse = kj::HttpService::ConnectResponse;

using CustomEvent = workerd::WorkerInterface::CustomEvent;
using workerd::WorkerInterface;
using WorkerPromise = kj::Promise<kj::Own<WorkerInterface>>;

// Shared result structs, defined in the generated bridge header (which includes this file). Forward
// declared here so the out-of-line shim declarations below can name them.
struct ScheduledResult;
struct AlarmResult;
struct AlarmOutcome;
struct CustomEventResult;
struct Wrapper;

kj::Own<WorkerInterface> wrapper_into_kj(::rust::Box<Wrapper> wrapper);

// Reverse-direction shims: call a C++ WorkerInterface from Rust. Methods returning shared result
// structs (run_scheduled / run_alarm / custom_event) are declared here but defined out-of-line in
// ffi.c++, since those structs are only complete in the generated bridge header.

inline kj::Promise<void> worker_request(WorkerInterface& worker,
    kj::rust::HttpMethod method,
    ::rust::Slice<const kj::byte> url,
    const HttpHeaders& headers,
    AsyncInputStream& requestBody,
    HttpServiceResponse& response) {
  auto kjMethod = kj::rust::httpMethodFromRust(method);
  auto urlStr = kj::str(url.as<kj_rs::Kj>().asChars());
  co_await worker.request(kjMethod, urlStr, headers, requestBody, response);
}

inline kj::Promise<void> worker_connect(WorkerInterface& worker,
    ::rust::Slice<const kj::byte> host,
    const HttpHeaders& headers,
    AsyncIoStream& connection,
    ConnectResponse& response,
    kj::rust::HttpConnectSettings settings) {
  auto hostStr = kj::str(host.as<kj_rs::Kj>().asChars());
  co_await worker.connect(hostStr, headers, connection, response,
      {
        .useTls = settings.use_tls,
        .tlsStarter = settings.tls_starter,
      });
}

inline kj::Promise<void> worker_prewarm(
    WorkerInterface& worker, ::rust::Slice<const kj::byte> url) {
  auto urlStr = kj::str(url.as<kj_rs::Kj>().asChars());
  co_await worker.prewarm(urlStr);
}

inline kj::Promise<bool> worker_test(WorkerInterface& worker) {
  return worker.test();
}

inline kj::Promise<kj::Maybe<int64_t>> worker_abandon_alarm(
    WorkerInterface& worker, int64_t scheduledTimeNanos) {
  auto stored = co_await worker.abandonAlarm(kj_rs::repr::fromNanos(scheduledTimeNanos));
  co_return stored.map([](kj::Date date) { return kj_rs::repr::toNanos(date); });
}

inline kj::Promise<kj::Own<WorkerInterface>> worker_promise_await(kj::Own<WorkerPromise> promise) {
  return kj::mv(*promise);
}

using AlarmFulfiller = workerd::WorkerInterface::AlarmFulfiller;
using ScheduleAlarmResult = workerd::WorkerInterface::ScheduleAlarmResult;

void alarm_fulfiller_fulfill(AlarmFulfiller& fulfiller, AlarmOutcome outcome);

inline void alarm_fulfiller_reject(AlarmFulfiller& fulfiller, kj::Exception exception) {
  fulfiller.reject(exception);
}

inline void alarm_fulfiller_cancel(AlarmFulfiller& fulfiller) {
  fulfiller.cancel();
}

inline bool schedule_alarm_result_is_outcome(const ScheduleAlarmResult& result) {
  return result.is<WorkerInterface::AlarmOutcome>();
}

AlarmOutcome schedule_alarm_result_outcome(const ScheduleAlarmResult& result);

inline kj::Own<AlarmFulfiller> schedule_alarm_result_into_fulfiller(
    kj::Own<ScheduleAlarmResult> result) {
  return kj::heap(kj::mv(result->get<AlarmFulfiller>()));
}

kj::Promise<ScheduledResult> worker_run_scheduled(
    WorkerInterface& worker, int64_t scheduledTimeNanos, ::rust::Slice<const kj::byte> cron);
kj::Promise<AlarmResult> worker_run_alarm(
    WorkerInterface& worker, int64_t scheduledTimeNanos, uint32_t retryCount);
kj::Promise<CustomEventResult> worker_custom_event(
    WorkerInterface& worker, kj::Own<CustomEvent> event);
kj::Promise<::rust::Vec<uint64_t>> worker_bench(
    WorkerInterface& worker, ::rust::Slice<const uint64_t> params);
kj::Promise<CustomEventResult> custom_event_not_supported(kj::Own<CustomEvent> event);
void custom_event_failed(kj::Own<CustomEvent> event, kj::Exception exception);

}  // namespace workerd::rust::worker
