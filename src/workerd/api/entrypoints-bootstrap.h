// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#pragma once

#include <workerd/jsg/jsg.h>

namespace workerd::api {

// The C++ side of src/per_isolate/entrypoints.ts, the bootstrap module that defines the
// TypeScript entrypoint base classes.
//
// This declaration mentions none of the C++ classes' types, so the header needs neither
// actor-state.h nor global-scope.h.
struct EntrypointsBootstrap {
  // What entrypoints.ts exports to the runtime.
  enum class Class {
    WORKER_ENTRYPOINT,
    DURABLE_OBJECT,
    WORKFLOW_ENTRYPOINT,
  };

  // The export of entrypoints.ts that `which` names. main-post.ts loads the module under the
  // TS_RPC_ENTRYPOINTS autogate; only call this under it.
  //
  // Worker::Script runs main-post.ts before any user code, in a zygote too, so the module is
  // always loaded by the time this is read, and a snapshot carries its exports, the classes user
  // code extended. The module reads the compatibility flags as it loads, so if main-post.ts ever
  // ran only after a snapshot is restored (see the TODOs in Worker::Script), a zygote's user code
  // reaching cloudflare:workers would find the module not loaded.
  static jsg::JsObject getClass(jsg::Lock& js, Class which);

  // The checks the TypeScript entrypoint base classes make of their `ctx` argument, which accept
  // what the C++ constructors' parameter types in workers-module.h accept.

  // Whether `value` is a DurableObjectState, as DurableObject's constructor requires.
  static bool isDurableObjectState(jsg::Lock& js, jsg::JsValue value);

  // Whether `value` is an ExecutionContext, the C++ one or the Rust one, as WorkflowEntrypoint's
  // constructor requires.
  static bool isExecutionContext(jsg::Lock& js, jsg::JsValue value);
};

}  // namespace workerd::api
