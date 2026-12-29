// Copyright (c) 2017-2025 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#pragma once

#include <workerd/api/cache-context-ref.h>
#include <workerd/api/http.h>
#include <workerd/api/worker-rpc.h>
#include <workerd/util/autogate.h>

namespace workerd::api {

class CacheContext;
namespace exportedhandler {
class ExecutionContext;
}  // namespace exportedhandler

// Base class for exported RPC services.
//
// When the worker's top-level module exports a class that extends this class, it means that it
// is a stateless service.
//
//     import {WorkerEntrypoint} from "cloudflare:workers";
//     export class MyService extends WorkerEntrypoint {
//       async fetch(req) { ... }
//       async someRpcMethod(a, b) { ... }
//     }
//
// `env` and `ctx` are automatically available as `this.env` and `this.ctx`, without the need to
// define a constructor.
class WorkerEntrypoint: public jsg::Object {
 public:
  static jsg::Ref<WorkerEntrypoint> constructor(
      const v8::FunctionCallbackInfo<v8::Value>& args, jsg::JsObject ctx, jsg::JsObject env);

  JSG_RESOURCE_TYPE(WorkerEntrypoint) {}
};

// Like WorkerEntrypoint, but this is the base class for Durable Object classes.
//
// Note that the name of this class as seen by JavaScript is `DurableObject`, but using that name
// in C++ would conflict with the type name currently used by DO stubs.
// TODO(cleanup): Rename DO stubs to `DurableObjectStub`?
//
// Historically, DO classes were not expected to inherit anything. However, this made it impossible
// to tell whether an exported class was intended to be a DO class vs. something else. Originally
// there were no other kinds of exported classes so this was fine. Going forward, we encourage
// everyone to be explicit by inheriting this, and we require it if you want to use RPC.
class DurableObjectBase: public jsg::Object {
 public:
  static jsg::Ref<DurableObjectBase> constructor(const v8::FunctionCallbackInfo<v8::Value>& args,
      jsg::Ref<DurableObjectState> ctx,
      jsg::JsObject env);

  JSG_RESOURCE_TYPE(DurableObjectBase) {}
};

// Base class for Workflows
//
// When the worker's top-level module exports a class that extends this class, it means that it
// is a Workflow.
//
//     import { WorkflowEntrypoint } from "cloudflare:workers";
//     export class MyWorkflow extends WorkflowEntrypoint {
//       async run(batch, fns) { ... }
//     }
//
// `env` and `ctx` are automatically available as `this.env` and `this.ctx`, without the need to
// define a constructor.
class WorkflowEntrypoint: public jsg::Object {
 public:
  static jsg::Ref<WorkflowEntrypoint> constructor(const v8::FunctionCallbackInfo<v8::Value>& args,
      exportedhandler::ExecutionContext ctx,
      jsg::JsObject env);

  JSG_RESOURCE_TYPE(WorkflowEntrypoint) {}
};

// The "cloudflare:workers" module, which exposes the WorkerEntrypoint, WorkflowEntrypoint and DurableObject types
// for extending.
class EntrypointsModule final: public jsg::Object {
 public:
  EntrypointsModule() = default;
  EntrypointsModule(jsg::Lock&, const jsg::Url&) {}

  // Stateless module object, safe to recreate for a worker started from a snapshot.
  static constexpr bool jsgSnapshotStateless = true;

  void waitUntil(kj::Promise<void> promise);

  // Returns the current request's CacheContext (ctx.cache), or kj::none if there is no active
  // IoContext or cache is not available. Used by the cloudflare:workers TypeScript wrapper to
  // expose an importable `cache` proxy.
  jsg::Optional<RustCacheContext> getCtxCache(jsg::Lock& js);

  struct MapVirtualHostOptions {
    // Drop the socket options passed to `connect()` for the virtual host instead of forwarding
    // them to `fetcher`.
    jsg::Optional<bool> ignoreSocketOptions;
    JSG_STRUCT(ignoreSocketOptions);
  };

  // Equivalent of ctx.mapVirtualHost() for internal modules, which have no access to ctx. Returns
  // `host:port`. Can be called outside of a request, so bindings can map their host when they are
  // constructed.
  kj::String mapVirtualHost(jsg::Lock& js,
      ServiceStub fetcher,
      uint16_t port,
      jsg::Optional<MapVirtualHostOptions> options);

  // Immediately condemn and terminate the current isolate. In workerd for now this just aborts the
  // process.
  void abortIsolate(jsg::Lock& js, jsg::Optional<kj::String> reason);

  // Marks each function in `methods` as safe to execute more than once when the runtime retries a
  // Durable Object call. The marker is on the function object itself, so it applies wherever that
  // function is found as a handler or method, and not to a function that wraps or replaces it.
  void retryable(jsg::Lock& js, jsg::Arguments<jsg::Value> methods);

  jsg::JsSymbol getRestoreSymbol(jsg::Lock& js);
  jsg::JsSymbol getOnHibernateSymbol(jsg::Lock& js);

  // Under the TS_RPC_ENTRYPOINTS autogate, the module's WorkerEntrypoint, WorkflowEntrypoint and
  // DurableObject properties are the TypeScript classes (src/per_isolate/entrypoints.ts), which
  // these return, in place of the C++ classes that JSG_NESTED_TYPE makes them otherwise. The module
  // has the same three properties either way; cloudflare:workers re-exports their values.
  jsg::JsValue getWorkerEntrypoint(jsg::Lock& js);
  jsg::JsValue getWorkflowEntrypoint(jsg::Lock& js);
  jsg::JsValue getDurableObject(jsg::Lock& js);

  JSG_RESOURCE_TYPE(EntrypointsModule) {
    if (util::Autogate::isEnabled(util::AutogateKey::TS_RPC_ENTRYPOINTS)) {
      JSG_LAZY_READONLY_INSTANCE_PROPERTY(WorkerEntrypoint, getWorkerEntrypoint);
      JSG_LAZY_READONLY_INSTANCE_PROPERTY(WorkflowEntrypoint, getWorkflowEntrypoint);
      JSG_LAZY_READONLY_INSTANCE_PROPERTY(DurableObject, getDurableObject);
    } else {
      JSG_NESTED_TYPE(WorkerEntrypoint);
      JSG_NESTED_TYPE(WorkflowEntrypoint);
      JSG_NESTED_TYPE_NAMED(DurableObjectBase, DurableObject);
    }
    JSG_NESTED_TYPE_NAMED(JsRpcPromise, RpcPromise);
    JSG_NESTED_TYPE_NAMED(JsRpcProperty, RpcProperty);
    JSG_NESTED_TYPE_NAMED(JsRpcStub, RpcStub);
    JSG_NESTED_TYPE_NAMED(JsRpcTarget, RpcTarget);
    JSG_NESTED_TYPE_NAMED(Fetcher, ServiceStub);

    JSG_METHOD(waitUntil);
    JSG_METHOD(getCtxCache);
    JSG_METHOD(mapVirtualHost);
    JSG_LAZY_INSTANCE_PROPERTY(restore, getRestoreSymbol);
    JSG_METHOD(abortIsolate);
    JSG_METHOD(retryable);
    JSG_LAZY_INSTANCE_PROPERTY(onHibernate, getOnHibernateSymbol);
  }
};

#define EW_WORKERS_MODULE_ISOLATE_TYPES                                                            \
  api::WorkerEntrypoint, api::WorkflowEntrypoint, api::DurableObjectBase, api::EntrypointsModule,  \
      api::EntrypointsModule::MapVirtualHostOptions

// The TypeScript base classes (src/per_isolate/entrypoints.ts), which main-post.ts loads under
// the TS_RPC_ENTRYPOINTS autogate.
EntrypointClasses getBootstrapEntrypointClasses(jsg::Lock& js);

// The classes that a Worker's exported classes extend to be entrypoints, for
// Worker::Api::getEntrypointClasses(): the TypeScript ones under the TS_RPC_ENTRYPOINTS autogate,
// else the C++ ones, which `lock`, the isolate's typed jsg::Lock, has the constructors of.
template <typename TypedLock>
EntrypointClasses getEntrypointClasses(TypedLock& lock) {
  if (util::Autogate::isEnabled(util::AutogateKey::TS_RPC_ENTRYPOINTS)) {
    return getBootstrapEntrypointClasses(lock);
  }
  return {
    .workerEntrypoint = lock.template getConstructor<WorkerEntrypoint>(lock.v8Context()),
    .durableObject = lock.template getConstructor<DurableObjectBase>(lock.v8Context()),
    .workflowEntrypoint = lock.template getConstructor<WorkflowEntrypoint>(lock.v8Context()),
  };
}

template <class Registry>
void registerWorkersModule(Registry& registry, CompatibilityFlags::Reader flags) {
  registry.template addBuiltinModule<EntrypointsModule>(
      "cloudflare-internal:workers", workerd::jsg::ModuleRegistry::Type::INTERNAL);
}

template <typename TypeWrapper>
kj::Own<jsg::modules::ModuleBundle> getInternalRpcModuleBundle(auto featureFlags) {
  jsg::modules::ModuleBundle::BuiltinBuilder builder(
      jsg::modules::ModuleBundle::BuiltinBuilder::Type::BUILTIN_ONLY);
  static const auto kSpecifier = "cloudflare-internal:workers"_url;
  builder.addObject<EntrypointsModule, TypeWrapper>(kSpecifier);
  return builder.finish();
}
};  // namespace workerd::api
