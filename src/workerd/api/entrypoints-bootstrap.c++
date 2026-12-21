// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include "entrypoints-bootstrap.h"

#include <workerd/api/actor-state.h>
#include <workerd/api/exported-handler-ctx.h>
#include <workerd/api/global-scope.h>
#include <workerd/api/per-isolate-bootstrap.h>

namespace workerd::api {

namespace {

// The name of the export of entrypoints.ts that `which` names.
kj::StringPtr exportNameOf(EntrypointsBootstrap::Class which) {
  using Class = EntrypointsBootstrap::Class;
  switch (which) {
    case Class::WORKER_ENTRYPOINT:
      return "WorkerEntrypoint"_kj;
    case Class::DURABLE_OBJECT:
      return "DurableObject"_kj;
    case Class::WORKFLOW_ENTRYPOINT:
      return "WorkflowEntrypoint"_kj;
  }
  KJ_UNREACHABLE;
}

}  // namespace

jsg::JsObject EntrypointsBootstrap::getClass(jsg::Lock& js, Class which) {
  auto exports = KJ_ASSERT_NONNULL(
      tryGetBootstrapExport(js, "entrypoints"_kj), "main-post.ts has not loaded entrypoints.ts");
  auto name = exportNameOf(which);
  return KJ_ASSERT_NONNULL(
      KJ_ASSERT_NONNULL(exports.tryCast<jsg::JsObject>()).get(js, name).tryCast<jsg::JsObject>(),
      "entrypoints.ts does not export this", name);
}

bool EntrypointsBootstrap::isDurableObjectState(jsg::Lock& js, jsg::JsValue value) {
  // DurableObjectState is registered in EW_ACTOR_STATE_ISOLATE_TYPES.
  auto& handler = KJ_ASSERT_NONNULL(js.tryGetTypeHandler<jsg::Ref<DurableObjectState>>(),
      "DurableObjectState is missing from the isolate type list");
  return handler.tryUnwrap(js, value) != kj::none;
}

bool EntrypointsBootstrap::isExecutionContext(jsg::Lock& js, jsg::JsValue value) {
  // As exportedhandler::ExecutionContext::jsgTryUnwrap() does: the C++ class, else the Rust one.
  auto& handler = KJ_ASSERT_NONNULL(js.tryGetTypeHandler<jsg::Ref<ExecutionContext>>(),
      "ExecutionContext is missing from the isolate type list");
  if (handler.tryUnwrap(js, value) != kj::none) return true;
  return exportedhandler::ExecutionContext::tryUnwrapRust(js, value) != kj::none;
}

}  // namespace workerd::api
