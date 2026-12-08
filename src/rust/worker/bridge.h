// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#pragma once

#include <workerd/rust/worker/ffi.rs.h>

namespace workerd::rust::worker {

// Converts the bridge's shared EventOutcome enum to a C++ EventOutcome. A named function
// rather than an `as<>()` conversion because cxx shared enums are `enum class`es, which cannot
// carry the member.
inline workerd::EventOutcome toKjOutcome(EventOutcome outcome) {
  switch (outcome) {
    case workerd::rust::worker::EventOutcome::Unknown:
      return workerd::EventOutcome::UNKNOWN;
    case workerd::rust::worker::EventOutcome::Ok:
      return workerd::EventOutcome::OK;
    case workerd::rust::worker::EventOutcome::Exception:
      return workerd::EventOutcome::EXCEPTION;
    case workerd::rust::worker::EventOutcome::ExceededCpu:
      return workerd::EventOutcome::EXCEEDED_CPU;
    case workerd::rust::worker::EventOutcome::KillSwitch:
      return workerd::EventOutcome::KILL_SWITCH;
    case workerd::rust::worker::EventOutcome::DaemonDown:
      return workerd::EventOutcome::DAEMON_DOWN;
    case workerd::rust::worker::EventOutcome::ScriptNotFound:
      return workerd::EventOutcome::SCRIPT_NOT_FOUND;
    case workerd::rust::worker::EventOutcome::Canceled:
      return workerd::EventOutcome::CANCELED;
    case workerd::rust::worker::EventOutcome::ExceededMemory:
      return workerd::EventOutcome::EXCEEDED_MEMORY;
    case workerd::rust::worker::EventOutcome::LoadShed:
      return workerd::EventOutcome::LOAD_SHED;
    case workerd::rust::worker::EventOutcome::ResponseStreamDisconnected:
      return workerd::EventOutcome::RESPONSE_STREAM_DISCONNECTED;
    case workerd::rust::worker::EventOutcome::InternalError:
      return workerd::EventOutcome::INTERNAL_ERROR;
    case workerd::rust::worker::EventOutcome::ExceededWallTime:
      return workerd::EventOutcome::EXCEEDED_WALL_TIME;
    case workerd::rust::worker::EventOutcome::Aborted:
      return workerd::EventOutcome::ABORTED;
  }
  KJ_UNREACHABLE;
}

// Converts a C++ EventOutcome to the bridge's shared EventOutcome enum.
inline EventOutcome toRustOutcome(workerd::EventOutcome outcome) {
  switch (outcome) {
    case workerd::EventOutcome::UNKNOWN:
      return EventOutcome::Unknown;
    case workerd::EventOutcome::OK:
      return EventOutcome::Ok;
    case workerd::EventOutcome::EXCEPTION:
      return EventOutcome::Exception;
    case workerd::EventOutcome::EXCEEDED_CPU:
      return EventOutcome::ExceededCpu;
    case workerd::EventOutcome::KILL_SWITCH:
      return EventOutcome::KillSwitch;
    case workerd::EventOutcome::DAEMON_DOWN:
      return EventOutcome::DaemonDown;
    case workerd::EventOutcome::SCRIPT_NOT_FOUND:
      return EventOutcome::ScriptNotFound;
    case workerd::EventOutcome::CANCELED:
      return EventOutcome::Canceled;
    case workerd::EventOutcome::EXCEEDED_MEMORY:
      return EventOutcome::ExceededMemory;
    case workerd::EventOutcome::LOAD_SHED:
      return EventOutcome::LoadShed;
    case workerd::EventOutcome::RESPONSE_STREAM_DISCONNECTED:
      return EventOutcome::ResponseStreamDisconnected;
    case workerd::EventOutcome::INTERNAL_ERROR:
      return EventOutcome::InternalError;
    case workerd::EventOutcome::EXCEEDED_WALL_TIME:
      return EventOutcome::ExceededWallTime;
    case workerd::EventOutcome::ABORTED:
      return EventOutcome::Aborted;
  }
  KJ_UNREACHABLE;
}

// Converts a C++ AlarmOutcome to the bridge's shared AlarmOutcome struct.
inline AlarmOutcome toRustAlarmOutcome(const workerd::WorkerInterface::AlarmOutcome& outcome) {
  return AlarmOutcome{
    .retry = outcome.retry,
    .retry_counts_against_limit = outcome.retryCountsAgainstLimit,
    .outcome = toRustOutcome(outcome.outcome),
  };
}

inline workerd::WorkerInterface::ScheduledResult asImpl(
    kj_rs::Kj*, workerd::rust::worker::ScheduledResult result) {
  return workerd::WorkerInterface::ScheduledResult{
    .retry = result.retry,
    .outcome = toKjOutcome(result.outcome),
  };
}

inline workerd::WorkerInterface::AlarmResult asImpl(
    kj_rs::Kj*, workerd::rust::worker::AlarmResult result) {
  return workerd::WorkerInterface::AlarmResult{
    .retry = result.retry,
    .retryCountsAgainstLimit = result.retry_counts_against_limit,
    .outcome = toKjOutcome(result.outcome),
    .errorDescription =
        result.error_description.map([](const ::rust::String& desc) { return kj::str(desc); }),
  };
}

inline workerd::WorkerInterface::AlarmOutcome asImpl(
    kj_rs::Kj*, workerd::rust::worker::AlarmOutcome outcome) {
  return workerd::WorkerInterface::AlarmOutcome{
    .retry = outcome.retry,
    .retryCountsAgainstLimit = outcome.retry_counts_against_limit,
    .outcome = toKjOutcome(outcome.outcome),
  };
}

inline workerd::WorkerInterface::CustomEvent::Result asImpl(
    kj_rs::Kj*, workerd::rust::worker::CustomEventResult result) {
  return workerd::WorkerInterface::CustomEvent::Result{
    .outcome = toKjOutcome(result.outcome),
  };
}

class RustWorkerInterface final: public workerd::WorkerInterface {
 public:
  using Impl = workerd::rust::worker::Wrapper;
  RustWorkerInterface(::rust::Box<Impl> impl): impl(kj::mv(impl)) {}

  kj::Promise<void> request(kj::HttpMethod method,
      kj::StringPtr url,
      const kj::HttpHeaders& headers,
      kj::AsyncInputStream& requestBody,
      Response& response) override {
    // The Rust bridge carries only the methods kj lists.
    KJ_REQUIRE(method.known() != kj::HttpMethod::Known::OTHER, "unknown method", method);
    return impl->request(
        method.known(), url.asBytes().as<kj_rs::Rust>(), headers, requestBody, response);
  }

  kj::Promise<void> connect(kj::StringPtr host,
      const kj::HttpHeaders& headers,
      kj::AsyncIoStream& connection,
      ConnectResponse& tunnel,
      kj::HttpConnectSettings settings) override {
    return impl->connect(host.asBytes().as<kj_rs::Rust>(), headers, connection, tunnel,
        kj::rust::HttpConnectSettings{
          .use_tls = settings.useTls,
          .tls_starter = settings.tlsStarter,
        });
  }

  kj::Promise<void> prewarm(kj::StringPtr url) override {
    return impl->prewarm(url.asBytes().as<kj_rs::Rust>());
  }

  kj::Promise<ScheduledResult> runScheduled(kj::Date scheduledTime, kj::StringPtr cron) override {
    co_return (co_await impl->run_scheduled(scheduledTime, cron.asBytes().as<kj_rs::Rust>()))
        .as<kj_rs::Kj>();
  }

  kj::Promise<AlarmResult> runAlarm(kj::Date scheduledTime, uint32_t retryCount) override {
    co_return (co_await impl->run_alarm(scheduledTime, retryCount)).as<kj_rs::Kj>();
  }

  kj::Promise<kj::Maybe<kj::Date>> abandonAlarm(kj::Date scheduledTime) override {
    auto stored = co_await impl->abandon_alarm(scheduledTime);
    co_return stored.map([](int64_t nanos) { return kj_rs::repr::fromNanos(nanos); });
  }

  kj::Promise<CustomEvent::Result> customEvent(kj::Own<CustomEvent> event) override {
    co_return (co_await impl->custom_event(kj::mv(event))).as<kj_rs::Kj>();
  }

  kj::Promise<bool> test() override {
    return impl->test();
  }

  kj::Promise<void> bench(workerd::bench::BenchParams::Reader params,
      workerd::bench::BenchReport::Group::Builder report) override;

 private:
  ::rust::Box<Impl> impl;
};

inline kj::Own<workerd::WorkerInterface> asImpl(
    kj_rs::Kj*, ::rust::Box<RustWorkerInterface::Impl> impl) {
  return kj::heap<RustWorkerInterface>(kj::mv(impl));
}

// Wraps a worker that is still starting in the Rust `PromisedInterface`, the counterpart of
// `newPromisedWorkerInterface`. Every event waits for `start`, then runs on the worker it
// resolves to.
inline kj::Own<workerd::WorkerInterface> newPromisedInterface(WorkerPromise start) {
  return new_promised_interface(kj::heap<WorkerPromise>(kj::mv(start))).as<kj_rs::Kj>();
}

}  // namespace workerd::rust::worker
