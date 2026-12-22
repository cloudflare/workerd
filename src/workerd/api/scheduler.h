// Copyright (c) 2017-2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#pragma once

#include <workerd/api/js-abort-signal.h>
#include <workerd/jsg/jsg.h>

namespace workerd::api {

// The scheduler class is an emerging web platform standard API that is meant
// to be global and provides task scheduling APIs. We currently only implement
// a subset of the API that is being defined.
class Scheduler final: public jsg::Object {
 public:
  // Stateless object, safe to recreate for a worker started from a snapshot.
  static constexpr bool jsgSnapshotStateless = true;

  Scheduler(jsg::Lock&) {}

  struct WaitOptions {
    jsg::Optional<JsAbortSignal> signal;
    JSG_STRUCT(signal);
  };

  // Returns a promise that resolves after the `delay` milliseconds.
  // Essentially an awaitable alternative to setTimeout(). The wait
  // can be canceled using an AbortSignal.
  jsg::Promise<void> wait(jsg::Lock& js, double delay, jsg::Optional<WaitOptions> maybeOptions);

  // wait() for a signal already taken out of the options. Also what the TypeScript
  // scheduler.wait() calls (scheduler-bootstrap.h).
  static jsg::Promise<void> waitImpl(
      jsg::Lock& js, double delay, kj::Maybe<JsAbortSignal> maybeSignal);

  JSG_RESOURCE_TYPE(Scheduler) {
    JSG_METHOD(wait);

    // The per-isolate bootstrap installs the `scheduler` global (src/per_isolate/main.ts), which
    // the global scope's TypeScript override declares. Nothing in RTTI refers to Scheduler, so
    // this keeps its declaration in the generated types.
    JSG_TS_ROOT();
  }
};

#define EW_SCHEDULER_ISOLATE_TYPES api::Scheduler, api::Scheduler::WaitOptions
// The list of scheduler.h types, which EW_BASICS_ISOLATE_TYPES includes.

}  // namespace workerd::api
