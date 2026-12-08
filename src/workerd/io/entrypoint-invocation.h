// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#pragma once

#include <workerd/io/frankenvalue.h>
#include <workerd/io/io-context.h>
#include <workerd/io/worker.h>

namespace workerd::entrypoint {

// One invocation of a WorkerEntrypoint for an event, which WorkerEntrypoint hands to Rust to
// deliver: the request the event was made for, and what finds the handler that receives it. Rust
// owns it from then on, and operates on it through the calls in `entrypoint/ffi.h`.
struct Invocation {
  kj::Own<IoContext::IncomingRequest> request;
  // The WorkerEntrypoint's waitUntil tasks, which outlive it, and in which draining the request
  // waits for its own waitUntil tasks (IoContext::IncomingRequest::drain()).
  kj::TaskSet& waitUntilTasks;
  kj::Maybe<kj::String> entrypointName;
  kj::Maybe<Worker::VersionInfo> versionInfo;
  Frankenvalue props;
};

// Starts the scheduled handler of the exported handler that `entrypointName`, `versionInfo` and
// `props` find, with `access` for its `ctx.access`, for `scheduledTime` and the cron pattern
// `cron`, in a waitUntil task of `context`:
// ServiceWorkerGlobalScope::startScheduled() runs in IoContext::run(). The task fails with the
// exception the handler throws, or with the KJ exception that startScheduled() throws when there
// is no handler. WorkerEntrypoint::runScheduled() calls it, and so does Rust, through
// `invocation_start_scheduled_in_wait_until()` in `entrypoint/ffi.h`.
void startScheduledInWaitUntil(IoContext& context,
    kj::Date scheduledTime,
    kj::String cron,
    kj::Maybe<kj::String> entrypointName,
    kj::Maybe<Worker::VersionInfo> versionInfo,
    Frankenvalue props,
    kj::Maybe<IncomingRequestAccess> access);

// What finds the exported handler that an event is delivered to, taken out of an Invocation for
// the function that runs the handler, as a C++ event's lambda captures it.
struct HandlerLookup {
  kj::Maybe<kj::String> entrypointName;
  kj::Maybe<Worker::VersionInfo> versionInfo;
  Frankenvalue props;
  // The Access information of the event's request, for the handler's `ctx.access`.
  kj::Maybe<IncomingRequestAccess> access;
};

// The handles that a test event calls its handler with: the handler's test() function, the
// exported handler it is a method of, env, and ctx, which is undefined if the handler has none.
struct TestHandles {
  v8::Local<v8::Value> test;
  v8::Local<v8::Value> handler;
  v8::Local<v8::Value> env;
  v8::Local<v8::Value> ctx;
};

// Finds the exported handler that `lookup` names with Worker::Lock::getExportedHandler(), in
// IoContext::run() for `context`, and its test() function with
// ServiceWorkerGlobalScope::getTestHandler(), and returns their handles, in the lock's HandleScope.
// JavaScript that finding the handler runs, such as a class entrypoint's constructor, can throw,
// and so does getTestHandler(), under Service Workers syntax or without a test() function; the
// exception is thrown on. The entrypoint crate runs it as the C++ prelude of a run in a waitUntil
// task (`io_context::RunPrelude`), before Rust holds the lock.
TestHandles getTestHandles(Worker::Lock& lock, IoContext& context, HandlerLookup lookup);

// Finds the exported handler that `lookup` names, as getTestHandles() does, and starts its
// bench() handler with `params`, an encoded `BenchParams` message, through
// Worker::Api::runBench(), which only `workerd bench` implements. Returns the promise for the
// group: an ArrayBuffer that holds its `BenchReport.Group`, without its name, as an encoded
// message. Throws a JavaScript Error, as a KJ exception, under Service Workers syntax, and throws
// on what finding or starting the handler throws. The entrypoint crate runs it as the C++ prelude
// of the run that waits for the group, before Rust holds the lock.
v8::Local<v8::Promise> startBench(Worker::Lock& lock,
    IoContext& context,
    HandlerLookup lookup,
    kj::ArrayPtr<const capnp::word> params);

// Runs the alarm handler of the exported handler that `lookup` names, for `scheduledTime` and
// `retryCount`, in IoContext::run() for the context of `request`, the alarm's own request, which
// must outlive the returned promise: ServiceWorkerGlobalScope::runAlarm() calls its alarm(), with
// the alarm time limit of the context's LimitEnforcer, or 15 minutes if that is zero. Resolves
// with the alarm's result, and fails with what the run throws.
// WorkerEntrypoint::runAlarmImpl() calls it, and so does Rust, through
// `invocation_run_alarm_handler()` in `entrypoint/ffi.h`.
kj::Promise<WorkerInterface::AlarmResult> runAlarmHandler(IoContext::IncomingRequest& request,
    kj::Date scheduledTime,
    uint32_t retryCount,
    HandlerLookup lookup);

}  // namespace workerd::entrypoint
