// Copyright (c) 2017-2025 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include "workers-module.h"

#include <workerd/api/actor-state.h>
#include <workerd/api/entrypoints-bootstrap.h>
#include <workerd/api/global-scope.h>

namespace workerd::api {

jsg::Ref<WorkerEntrypoint> WorkerEntrypoint::constructor(
    const v8::FunctionCallbackInfo<v8::Value>& args, jsg::JsObject ctx, jsg::JsObject env) {
  // HACK: We take `FunctionCallbackInfo` mostly so that we can set properties directly on
  //   `This()`. There ought to be a better way to get access to `this` in a constructor.
  //   We *also* declare `ctx` and `env` params more explicitly just for the sake of type checking.
  jsg::Lock& js = jsg::Lock::from(args.GetIsolate());

  jsg::JsObject self(args.This());
  self.set(js, "ctx", jsg::JsValue(args[0]));
  self.set(js, "env", jsg::JsValue(args[1]));
  return js.alloc<WorkerEntrypoint>();
}

jsg::Ref<DurableObjectBase> DurableObjectBase::constructor(
    const v8::FunctionCallbackInfo<v8::Value>& args,
    jsg::Ref<DurableObjectState> ctx,
    jsg::JsObject env) {
  // HACK: We take `FunctionCallbackInfo` mostly so that we can set properties directly on
  //   `This()`. There ought to be a better way to get access to `this` in a constructor.
  //   We *also* declare `ctx` and `env` params more explicitly just for the sake of type checking.
  jsg::Lock& js = jsg::Lock::from(args.GetIsolate());

  jsg::JsObject self(args.This());
  self.set(js, "ctx", jsg::JsValue(args[0]));
  self.set(js, "env", jsg::JsValue(args[1]));
  return js.alloc<DurableObjectBase>();
}

jsg::Ref<WorkflowEntrypoint> WorkflowEntrypoint::constructor(
    const v8::FunctionCallbackInfo<v8::Value>& args,
    exportedhandler::ExecutionContext ctx,
    jsg::JsObject env) {
  // HACK: We take `FunctionCallbackInfo` mostly so that we can set properties directly on
  //   `This()`. There ought to be a better way to get access to `this` in a constructor.
  //   We *also* declare `ctx` and `env` params more explicitly just for the sake of type checking.
  jsg::Lock& js = jsg::Lock::from(args.GetIsolate());

  jsg::JsObject self(args.This());
  self.set(js, "ctx", jsg::JsValue(args[0]));
  self.set(js, "env", jsg::JsValue(args[1]));
  return js.alloc<WorkflowEntrypoint>();
}

void EntrypointsModule::waitUntil(kj::Promise<void> promise) {
  // No need to check if IoContext::hasCurrent since current() will throw
  // if there is no active request.
  IoContext::current().addWaitUntil(kj::mv(promise));
}

jsg::Optional<RustCacheContext> EntrypointsModule::getCtxCache(jsg::Lock& js) {
  return currentCacheContext(js);
}

kj::String EntrypointsModule::mapVirtualHost(jsg::Lock& js,
    ServiceStub fetcher,
    uint16_t port,
    jsg::Optional<MapVirtualHostOptions> options) {
  bool ignoreSocketOptions = false;
  KJ_IF_SOME(o, options) {
    ignoreSocketOptions = o.ignoreSocketOptions.orDefault(false);
  }
  return fetcher.mapVirtualHost(js, port, IgnoreSocketOptions(ignoreSocketOptions));
}

void EntrypointsModule::abortIsolate(jsg::Lock& js, jsg::Optional<kj::String> reason) {
  auto& r = reason.orDefault(nullptr);
  KJ_IF_SOME(context, IoContext::tryCurrent()) {
    context.abortIsolate(r);
  }
  js.terminateExecutionNow();
}

void EntrypointsModule::retryable(jsg::Lock& js, jsg::Arguments<jsg::Value> methods) {
  // Check every argument before marking any, so a call that throws marks nothing.
  for (auto& method: methods) {
    JSG_REQUIRE(jsg::JsValue(method.getHandle(js)).isFunction(), TypeError,
        "retryable() accepts only functions.");
  }
  for (auto& method: methods) {
    KJ_ASSERT_NONNULL(jsg::JsValue(method.getHandle(js)).tryCast<jsg::JsObject>())
        .setPrivate(js, RETRYABLE_METHOD_PRIVATE_KEY, js.boolean(true));
  }
}

EntrypointClasses getBootstrapEntrypointClasses(jsg::Lock& js) {
  return {
    .workerEntrypoint =
        EntrypointsBootstrap::getClass(js, EntrypointsBootstrap::Class::WORKER_ENTRYPOINT),
    .durableObject =
        EntrypointsBootstrap::getClass(js, EntrypointsBootstrap::Class::DURABLE_OBJECT),
    .workflowEntrypoint =
        EntrypointsBootstrap::getClass(js, EntrypointsBootstrap::Class::WORKFLOW_ENTRYPOINT),
  };
}

jsg::JsValue EntrypointsModule::getWorkerEntrypoint(jsg::Lock& js) {
  return EntrypointsBootstrap::getClass(js, EntrypointsBootstrap::Class::WORKER_ENTRYPOINT);
}

jsg::JsValue EntrypointsModule::getWorkflowEntrypoint(jsg::Lock& js) {
  return EntrypointsBootstrap::getClass(js, EntrypointsBootstrap::Class::WORKFLOW_ENTRYPOINT);
}

jsg::JsValue EntrypointsModule::getDurableObject(jsg::Lock& js) {
  return EntrypointsBootstrap::getClass(js, EntrypointsBootstrap::Class::DURABLE_OBJECT);
}

jsg::JsSymbol EntrypointsModule::getRestoreSymbol(jsg::Lock& js) {
  return js.symbolInternal("cloudflare:workers:restore");
}

jsg::JsSymbol EntrypointsModule::getOnHibernateSymbol(jsg::Lock& js) {
  return js.symbolInternal(ON_HIBERNATE_SYMBOL_KEY);
}

}  // namespace workerd::api
