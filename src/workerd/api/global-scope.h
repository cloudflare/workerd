// Copyright (c) 2017-2022 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#pragma once

#include "basics.h"
#include "cache-context-ref.h"
#include "filesystem.h"
#include "http.h"
#include "performance.h"
// EW_BASICS_ISOLATE_TYPES names AbortSignalHandle and the C++ Scheduler's types, so the isolate
// type lists, which include this header, need abort-signal-handle.h and scheduler.h too.
// include-cleaner doesn't count a symbol that only a macro from another header uses.
// NOLINTNEXTLINE(misc-include-cleaner)
#include "abort-signal-handle.h"
// NOLINTNEXTLINE(misc-include-cleaner)
#include "scheduler.h"

#include <workerd/api/hibernation-event-params.h>
#ifdef WORKERD_FUZZILLI
#include "unsafe.h"

#include <workerd/api/fuzzilli.h>
#endif

#include <workerd/io/io-own.h>
#include <workerd/io/io-timers.h>
#include <workerd/io/observer.h>
#include <workerd/io/worker-interface.h>
#include <workerd/jsg/jsg.h>

namespace workerd::jsg {
class DOMException;
}  // namespace workerd::jsg

namespace workerd {
class AccessInfo;
class DatagramChannel;
}  // namespace workerd

namespace workerd::api {

class Tracing;
class TailEvent;
class Cache;
class CacheStorage;
class JsRpcPromise;
class JsRpcProperty;
class Crypto;
class CryptoKey;
class ErrorEvent;
class FixedLengthStream;
class SubtleCrypto;
class TextDecoder;
class HTMLRewriter;
class IdentityTransformStream;
class Response;
class TraceItem;
class TransformStream;
class ScheduledController;
class ScheduledEvent;
class ReadableStream;
class ReadableStreamDefaultReader;
class ReadableStreamBYOBReader;
class ReadableStreamBYOBRequest;
class WritableStream;
class WritableStreamDefaultWriter;
class ReadableStreamBYOBRequest;
class ReadableStreamDefaultController;
class ReadableByteStreamController;
class WritableStreamDefaultController;
class CompressionStream;
class DecompressionStream;
class TextEncoderStream;
class TextDecoderStream;
class Blob;
class File;
class FormData;

// A subset of the standard Navigator API.
class Navigator final: public jsg::Object {
 public:
  // Stateless object, safe to recreate for a worker started from a snapshot.
  static constexpr bool jsgSnapshotStateless = true;

  Navigator(jsg::Lock&) {}

  kj::StringPtr getUserAgent() {
    return "Cloudflare-Workers"_kj;
  }

  bool sendBeacon(jsg::Lock& js, kj::String url, jsg::Optional<Body::Initializer> body);

  kj::uint getHardwareConcurrency() {
    // Workers does not expose hardware concurrency to users.
    // From the user code perspective there's only one core.
    return 1;
  }

  kj::StringPtr getPlatform() {
    return ""_kj;
  }

  kj::StringPtr getLanguage() {
    // Some packages depend on navigator.language being set to a specific value.
    return "en"_kj;
  }

  kj::Array<kj::StringPtr> getLanguages() {
    auto builder = kj::heapArrayBuilder<kj::StringPtr>(1);
    builder.add("en"_kjc);
    return builder.finish();
  }

  jsg::Ref<StorageManager> getStorage(jsg::Lock& js);

  JSG_RESOURCE_TYPE(Navigator, CompatibilityFlags::Reader reader) {
    JSG_METHOD(sendBeacon);
    JSG_READONLY_INSTANCE_PROPERTY(userAgent, getUserAgent);
    JSG_READONLY_INSTANCE_PROPERTY(hardwareConcurrency, getHardwareConcurrency);
    JSG_READONLY_INSTANCE_PROPERTY(platform, getPlatform);

    if (reader.getEnableNavigatorLanguage()) {
      JSG_READONLY_INSTANCE_PROPERTY(language, getLanguage);
      JSG_READONLY_INSTANCE_PROPERTY(languages, getLanguages);
    }

    if (reader.getWebFileSystem()) {
      JSG_LAZY_READONLY_INSTANCE_PROPERTY(storage, getStorage);
    }

    JSG_TS_OVERRIDE({
      sendBeacon(url: string, body?: BodyInit): boolean;
    });
  }
};

// The native half of the TypeScript Navigator (src/per_isolate/navigator.ts, under the
// TS_NAVIGATOR autogate): what needs an IoContext, JSG's conversion of a request body, or a C++
// object. Obtained only from the bootstrap's nativeOps('navigator').createNavigatorNative(); the
// bootstrap never lets one reach user code.
class NavigatorNative final: public jsg::Object {
 public:
  // Stateless object, safe to recreate for a worker started from a snapshot.
  static constexpr bool jsgSnapshotStateless = true;

  // Navigator::sendBeacon() for a URL already converted to a string.
  bool sendBeacon(jsg::Lock& js, kj::String url, jsg::Optional<Body::Initializer> body);

  // A new StorageManager, as each Navigator's `storage` is.
  jsg::Ref<StorageManager> createStorage(jsg::Lock& js);

  JSG_RESOURCE_TYPE(NavigatorNative) {
    JSG_METHOD(sendBeacon);
    JSG_METHOD(createStorage);
    JSG_TS_OVERRIDE(type NavigatorNative = never);
  }
};

// Exposed as a global to provide access to certain Cloudflare-specific
// configuration details. This is not a standard API and great care should
// be taken when deciding to expose new properties or methods here.
class Cloudflare final: public jsg::Object {
 public:
  Cloudflare(jsg::Lock&) {}

  // Return an object containing the state of all compatibility flags known to the runtime.
  jsg::JsObject getCompatibilityFlags(jsg::Lock& js);

  // Stateless (compatibilityFlags is a lazy property materialized on the JS object),
  // safe to recreate for a worker started from a snapshot.
  static constexpr bool jsgSnapshotStateless = true;

  JSG_RESOURCE_TYPE(Cloudflare) {
    JSG_LAZY_READONLY_INSTANCE_PROPERTY(compatibilityFlags, getCompatibilityFlags);

    JSG_TS_OVERRIDE({ readonly compatibilityFlags: Record<string, boolean>;
    });

    // The per-isolate bootstrap installs the `Cloudflare` global (src/per_isolate/main.ts),
    // which the global scope's TypeScript override declares. Nothing in RTTI refers to Cloudflare,
    // so this keeps its declaration in the generated types.
    JSG_TS_ROOT();
  }
};

class WorkerGlobalScope: public EventTarget, public jsg::ContextGlobal {
 public:
  jsg::Unimplemented importScripts(kj::String s) {
    return {};
  };

  JSG_RESOURCE_TYPE(WorkerGlobalScope, CompatibilityFlags::Reader flags) {
    JSG_INHERIT(EventTarget);

    // *** WARNING ***: *Every* new export here must be treated as a potentially
    // breaking change. It doesn't matter if it's a new method, a new property,
    // or a new nested type. Adding anything to the global scope risks breaking
    // existing user code that is feature-sniffing or monkeypatching the global.
    // *Always* add new exports behind a new compatibility flag! And when in
    // doubt, don't add the new export on globalThis at all. The only things
    // that should be exported on globalThis should be standardized web APIs or
    // Node.js compat mode globals.

    // The per-isolate bootstrap (src/per_isolate/main-post.ts) installs EventTarget, from
    // GlobalNestedTypes, on both prototypes JSG builds for this class: the global's and that of
    // the exposed WorkerGlobalScope class. The override below declares it.

    if (!flags.getNoImportScripts()) {
      JSG_METHOD(importScripts);
    }

    JSG_TS_DEFINE(type WorkerGlobalScopeEventMap = {
      fetch: FetchEvent;
      scheduled: ScheduledEvent;
      queue: QueueEvent;
      unhandledrejection: PromiseRejectionEvent;
      rejectionhandled: PromiseRejectionEvent;
    });
    JSG_TS_OVERRIDE(extends EventTarget<WorkerGlobalScopeEventMap> {
      EventTarget: typeof EventTarget;
    });
  }

  // Because EventTarget has a constructor(), we have to explicitly delete
  // the constructor() here or we'll end up with compilation errors
  // (EventTarget's constructor confuses the hasConstructorMethod in resource.h)
  static jsg::Ref<WorkerGlobalScope> constructor() = delete;
};

// Structured types for the cache purge APIs (ctx.cache.purge() and ctx.cache.invalidate()).
// These match the coreless-purge-ingest WorkersCachePurgeEntrypoint types.
// NOTE: TypeScript stubs for CachePurgeError, CachePurgeResult, CachePurgeOptions, and
// CacheContext are manually maintained in src/cloudflare/internal/workers.d.ts. If you change
// these types, update that file to match.
struct CachePurgeError {
  int code;
  kj::String message;
  JSG_STRUCT(code, message);
};

struct CachePurgeResult {
  bool success;
  kj::Array<CachePurgeError> errors;
  JSG_STRUCT(success, errors);
};

struct CachePurgeOptions {
  jsg::Optional<kj::Array<kj::String>> tags;
  jsg::Optional<kj::Array<kj::String>> pathPrefixes;
  jsg::Optional<bool> purgeEverything;
  JSG_STRUCT(tags, pathPrefixes, purgeEverything);
};

// Base class for the ctx.cache object on cache enabled Workers.
// Subclass when embedding to provide an implementation.
class CacheContext: public jsg::Object {
 public:
  // Purge cached content.
  //
  // The default implementation throws without an overriding IoContext.
  virtual jsg::Promise<CachePurgeResult> purge(jsg::Lock& js,
      CachePurgeOptions options,
      const jsg::TypeHandler<CachePurgeOptions>& optionsHandler,
      const jsg::TypeHandler<CachePurgeResult>& resultHandler,
      const jsg::TypeHandler<jsg::Ref<JsRpcProperty>>& rpcPropHandler);

  // Mark cached content matching `options` as stale without deleting it. Accepts the same options
  // as purge(). The next matching request is revalidated: the Worker receives a conditional
  // request built from the stored validators (e.g. `If-None-Match` from the cached `ETag`). If
  // the Worker responds with `304 Not Modified`, the stored body is kept and served; a full
  // response replaces the cached one.
  //
  // The default implementation throws without an overriding IoContext.
  virtual jsg::Promise<CachePurgeResult> invalidate(jsg::Lock& js,
      CachePurgeOptions options,
      const jsg::TypeHandler<CachePurgeOptions>& optionsHandler,
      const jsg::TypeHandler<CachePurgeResult>& resultHandler,
      const jsg::TypeHandler<jsg::Ref<JsRpcProperty>>& rpcPropHandler);

  JSG_RESOURCE_TYPE(CacheContext) {
    JSG_METHOD(purge);
    JSG_METHOD(invalidate);
  }
};

// Concrete wrapper exposing per-request Cloudflare Access authentication info to JavaScript
// as `ctx.access`. The actual auth data is supplied by the embedding application via
// `workerd::AccessInfo`, which is plumbed through `newWorkerEntrypoint()` onto
// `IoContext::IncomingRequest`.
//
// An AccessContext belongs to one IncomingRequest, and nothing about it depends on which request
// of the IoContext is current when it is used: an actor's IoContext serves interleaved requests,
// and its current request is the one that arrived last, not the one whose code is running. So it
// holds the request's AccessInfo, and reaches the identity service through the request's own
// IoChannelFactory, which identifies that request to it.
//
// Embedders that supply no `AccessInfo`, such as standalone workerd without an
// `accessBlobHeader`, never construct one of these, so `ctx.access` is `undefined`.
class AccessContext: public jsg::Object {
 public:
  AccessContext(IoOwn<AccessInfo> info, IoOwn<IoChannelFactory> channels)
      : info(kj::mv(info)),
        channels(kj::mv(channels)) {}

  // The AccessContext for a request's Access information, in the current IoContext, if the
  // request has any.
  static kj::Maybe<jsg::Ref<AccessContext>> forRequest(
      jsg::Lock& js, kj::Maybe<IncomingRequestAccess> access);

  // Returns the audience claim from the Access JWT.
  kj::StringPtr getAud();

  // Fetches the full identity information for the authenticated user. Resolves to `undefined`
  // if no identity is associated with the request (e.g. service-token authentication).
  //
  // Returns `jsg::Promise<jsg::Value>` (a persistent V8 ref) rather than `jsg::JsValue`: the
  // resolved value must survive across microtask boundaries until the awaiting code runs, and a
  // transient `jsg::JsValue` (a `v8::Local`) would dangle. The `undefined` case is represented as a
  // JS `undefined` value. The TS type is pinned to `CloudflareAccessIdentity | undefined` via the
  // JSG_TS_OVERRIDE below.
  //
  // `rpcPromiseHandler`, which JSG injects, wraps the `JsRpcPromise` of the call made with
  // `Fetcher::callRpcMethodInternal` into a JS value.
  jsg::Promise<jsg::Value> getIdentity(
      jsg::Lock& js, const jsg::TypeHandler<jsg::Ref<JsRpcPromise>>& rpcPromiseHandler);

  JSG_RESOURCE_TYPE(AccessContext) {
    JSG_READONLY_INSTANCE_PROPERTY(aud, getAud);
    JSG_METHOD(getIdentity);
    JSG_TS_OVERRIDE(CloudflareAccessContext {
      /**
       * The audience tag (AUD) of the Access application protecting this Worker,
       * taken from the validated Access JWT.
       */
      readonly aud: string;
      /**
       * Fetches the authenticated user's identity information from Cloudflare
       * Access, equivalent to calling `/cdn-cgi/access/get-identity`.
       * Resolves to `undefined` when no identity is associated with the request
       * (e.g. service-token authentication).
       */
      getIdentity(): Promise<CloudflareAccessIdentity | undefined>;
    });
  }

 private:
  IoOwn<AccessInfo> info;
  // The channels of the request `info` belongs to.
  IoOwn<IoChannelFactory> channels;
};

class ExecutionContext: public jsg::Object {
 public:
  ExecutionContext(jsg::Lock& js, jsg::JsValue exports)
      : ExecutionContext(js,
            kj::mv(exports),
            /*props=*/js.obj(),
            /*versionInfo=*/kj::none,
            /*access=*/kj::none) {}

  // `access` is the Access information of the request this `ctx` belongs to, if it has any.
  ExecutionContext(jsg::Lock& js,
      jsg::JsValue exports,
      jsg::JsValue props,
      kj::Maybe<Worker::VersionInfo> versionInfo,
      kj::Maybe<IncomingRequestAccess> access);

  // The value of `ctx.version` for `versionInfo`: none unless the `enable_version_api`
  // compatibility flag is on and there is version information.
  static kj::Maybe<jsg::JsValue> versionToJs(
      jsg::Lock& js, kj::Maybe<Worker::VersionInfo> versionInfo);

  void waitUntil(kj::Promise<void> promise);
  void passThroughOnException();

  // Cancels the current execution context with the given exception, causing all execution to stop
  // and throwing an error at the client.
  void abort(jsg::Lock& js, jsg::Optional<jsg::Value> reason);

  jsg::JsValue getExports(jsg::Lock& js) {
    return exports.getHandle(js);
  }

  jsg::JsValue getProps(jsg::Lock& js) {
    return props.getHandle(js);
  }

  // Call the `[restore]()` method of the current entrypoint with the given params object and
  // return its result, except that the returned value is able to be persisted in storage.
  // Persistence works by replaying the restore call whenever the value is loaded from storage
  // again. Hence, the contents of `params` must themselves be storable. The returned type must
  // be a Fetcher or RpcStub; ActorClass is intentionally not supported. The value itself
  // doesn't need to be inherently storable since the replay mechanism can restore it instead.
  // For example, RpcStubs are never storable by default, nor are ServiceStubs coming from
  // Dynamic Workers or Facets.
  jsg::Promise<jsg::Value> restore(jsg::Lock& js,
      jsg::JsObject params,
      const jsg::TypeHandler<jsg::Ref<JsRpcStub>>& rpcStubHandler);

  // Returns the embedder's ctx.cache for the current request (currentCacheContext()), or empty
  // jsg::Optional if it supplies none, as standalone workerd doesn't.
  jsg::Optional<RustCacheContext> getCache(jsg::Lock& js);

  jsg::JsValue getVersion(jsg::Lock& js) {
    // TODO(soon): We should be able to assert for `version != kj::none` in the constructor when the
    //   `enable_version_api` compat flag is enabled, but currently dynamic workers and "reusable
    //   `ctx` object instantiation" do not pass information to populate `ctx.version` with,
    //   `ctx.version` is currently optional so we can return undefined for now.
    KJ_IF_SOME(someVersion, version) {
      return someVersion.getHandle(js);
    }
    return js.undefined();
  }

  jsg::Ref<Tracing> getTracing(jsg::Lock& js);

  // Returns the AccessContext of the request this `ctx` was created for, whichever request reads
  // it, or empty jsg::Optional if Access did not run on that request, or if this `ctx` was
  // created outside any request (as the `ctx` shared by every request under
  // `nonclass_entrypoint_reuses_ctx_across_invocations` is). Like other I/O objects, its members
  // throw when used under another IoContext.
  jsg::Optional<jsg::Ref<AccessContext>> getAccess(jsg::Lock& js);

  // Maps a virtual host to the given fetcher on the specified port. This is a no-op if an override
  // has already been installed. Returns the string <host:port> for the override.
  kj::String mapVirtualHost(jsg::Lock& js, ServiceStub fetcher, uint16_t port);

  JSG_RESOURCE_TYPE(ExecutionContext, CompatibilityFlags::Reader flags) {
    JSG_METHOD(waitUntil);
    JSG_METHOD(passThroughOnException);
    if (flags.getEnableCtxExports()) {
      JSG_LAZY_INSTANCE_PROPERTY(exports, getExports);
    }
    JSG_LAZY_INSTANCE_PROPERTY(props, getProps);
    if (flags.getAllowIrrevocableStubStorage()) {
      JSG_METHOD(restore);
    }
    JSG_LAZY_INSTANCE_PROPERTY(cache, getCache);
    if (flags.getEnableVersionApi()) {
      JSG_LAZY_INSTANCE_PROPERTY(version, getVersion);
    }
    JSG_LAZY_INSTANCE_PROPERTY(access, getAccess);
    JSG_METHOD(mapVirtualHost);

    // ctx.tracing - user tracing API. Always available; the Tracing object is stateless
    // and enterSpan() is a no-op when called outside a traced request.
    JSG_LAZY_INSTANCE_PROPERTY(tracing, getTracing);

    JSG_METHOD(abort);

    // TestController, the first argument of a test() handler, is a Rust resource (api/test-api).
    // Rust RTTI reaches the type generator only through module registration, so it can't join
    // the global scope's types and is declared by hand. It sits here, before ExecutionContext,
    // where the generated declarations had it.
    JSG_TS_DEFINE(interface TestController {});

    // TODO(soon): This is getting unwieldy.
    if (flags.getEnableCtxExports()) {
      if (flags.getEnableVersionApi()) {
        JSG_TS_OVERRIDE(<Props = unknown> {
          readonly props: Props;
          readonly exports: Cloudflare.Exports;
          readonly version?: {
            readonly metadata?: { readonly id: string; };
            readonly cohort?: string;
            readonly key?: string;
            readonly override?: string;
          };
          readonly access?: CloudflareAccessContext;
        });
      } else {
        JSG_TS_OVERRIDE(<Props = unknown> {
          readonly props: Props;
          readonly exports: Cloudflare.Exports;
          readonly access?: CloudflareAccessContext;
        });
      }
    } else {
      if (flags.getEnableVersionApi()) {
        JSG_TS_OVERRIDE(<Props = unknown> {
          readonly props: Props;
          readonly version?: {
            readonly metadata?: { readonly id: string; };
            readonly cohort?: string;
            readonly key?: string;
            readonly override?: string;
          };
          readonly access?: CloudflareAccessContext;
        });
      } else {
        JSG_TS_OVERRIDE(<Props = unknown> {
          readonly props: Props;
          readonly access?: CloudflareAccessContext;
        });
      }
    }
  }

  void visitForMemoryInfo(jsg::MemoryTracker& tracker) const {
    tracker.trackField("props", props);
    tracker.trackField("version", version);
    tracker.trackField("access", access);
  }

 private:
  jsg::JsRef<jsg::JsValue> exports;
  jsg::JsRef<jsg::JsValue> props;
  kj::Maybe<jsg::JsRef<jsg::JsValue>> version;
  // The AccessContext of the request the `ctx` belongs to.
  kj::Maybe<jsg::Ref<AccessContext>> access;

  void visitForGc(jsg::GcVisitor& visitor) {
    visitor.visit(exports);
    visitor.visit(props);
    visitor.visit(version);
    visitor.visit(access);
  }
};

// AlarmEventInfo is a jsg::Object used to pass alarm invocation info to an alarm handler.
class AlarmInvocationInfo: public jsg::Object {
 public:
  AlarmInvocationInfo(kj::Date scheduledTime, uint32_t retry)
      : scheduledTime(static_cast<double>((scheduledTime - kj::UNIX_EPOCH) / kj::MILLISECONDS)),
        retryCount(retry) {}

  bool getIsRetry() {
    return retryCount > 0;
  }
  uint32_t getRetryCount() {
    return retryCount;
  }
  double getScheduledTime() {
    return scheduledTime;
  }

  JSG_RESOURCE_TYPE(AlarmInvocationInfo) {
    JSG_READONLY_INSTANCE_PROPERTY(isRetry, getIsRetry);
    JSG_READONLY_INSTANCE_PROPERTY(retryCount, getRetryCount);
    JSG_READONLY_INSTANCE_PROPERTY(scheduledTime, getScheduledTime);
  }

 private:
  double scheduledTime;
  uint32_t retryCount = 0;
};

// Type signature for handlers exported from the root module.
//
// We define each handler method as a LenientOptional rather than as a plain Optional in order to
// treat incorrect types as if the field is undefined. Without this, Durable Object class
// constructors that set a field with one of these names would cause confusing type errors.
struct ExportedHandler {
  using FetchHandler = jsg::Promise<jsg::Ref<api::Response>>(jsg::Ref<api::Request> request,
      jsg::Value env,
      jsg::Optional<exportedhandler::ExecutionContext> ctx);
  jsg::LenientOptional<jsg::Function<FetchHandler>> fetch;

  using ConnectHandler = jsg::Promise<void>(jsg::Ref<Socket> socket,
      jsg::Value env,
      jsg::Optional<exportedhandler::ExecutionContext> ctx);
  jsg::LenientOptional<jsg::Function<ConnectHandler>> connect;

  using TailHandler = kj::Promise<void>(kj::Array<jsg::Ref<TraceItem>> events,
      jsg::Value env,
      jsg::Optional<exportedhandler::ExecutionContext> ctx);
  jsg::LenientOptional<jsg::Function<TailHandler>> tail;
  jsg::LenientOptional<jsg::Function<TailHandler>> trace;

  using TailStreamHandler = kj::Promise<void>(
      jsg::JsObject obj, jsg::Value env, jsg::Optional<exportedhandler::ExecutionContext> ctx);
  jsg::LenientOptional<jsg::Function<TailStreamHandler>> tailStream;

  using ScheduledHandler = kj::Promise<void>(jsg::Ref<ScheduledController> controller,
      jsg::Value env,
      jsg::Optional<exportedhandler::ExecutionContext> ctx);
  jsg::LenientOptional<jsg::Function<ScheduledHandler>> scheduled;

  using AlarmHandler = kj::Promise<void>(jsg::Ref<AlarmInvocationInfo> alarmInfo);
  // Alarms are only exported on DOs, which receive env bindings from the constructor
  jsg::LenientOptional<jsg::Function<AlarmHandler>> alarm;

  // A test event calls it with a TestController, which is a Rust resource (api/test-api) that a
  // jsg::Function signature can't name, so it is held untyped and called from Rust
  // (src/workerd/io/entrypoint/test.rs). See ServiceWorkerGlobalScope::getTestHandler().
  jsg::LenientOptional<jsg::V8Ref<v8::Function>> test;

  using HibernatableWebSocketMessageHandler = kj::Promise<void>(
      jsg::Ref<WebSocket>, kj::OneOf<kj::String, kj::Array<byte>> message);
  jsg::LenientOptional<jsg::Function<HibernatableWebSocketMessageHandler>> webSocketMessage;

  using HibernatableWebSocketCloseHandler = kj::Promise<void>(
      jsg::Ref<WebSocket>, int code, kj::String reason, bool wasClean);
  jsg::LenientOptional<jsg::Function<HibernatableWebSocketCloseHandler>> webSocketClose;

  using HibernatableWebSocketErrorHandler = kj::Promise<void>(jsg::Ref<WebSocket>, jsg::Value);
  jsg::LenientOptional<jsg::Function<HibernatableWebSocketErrorHandler>> webSocketError;

  // Self-ref potentially allows extracting other custom handlers from the object.
  jsg::SelfRef self;

  JSG_STRUCT(fetch,
      connect,
      tail,
      trace,
      tailStream,
      scheduled,
      alarm,
      test,
      webSocketMessage,
      webSocketClose,
      webSocketError,
      self);

  JSG_STRUCT_TS_ROOT();
  // ExportedHandler isn't included in the global scope, but we still want to
  // include it in type definitions.

  JSG_STRUCT_TS_DEFINE(
    type ExportedHandlerFetchHandler<Env = unknown, CfHostMetadata = unknown, Props = unknown> = (request: Request<CfHostMetadata, IncomingRequestCfProperties<CfHostMetadata>>, env: Env, ctx: ExecutionContext<Props>) => Response | Promise<Response>;
    type ExportedHandlerConnectHandler<Env = unknown, Props = unknown> = (socket: Socket, env: Env, ctx: ExecutionContext<Props>) => void | Promise<void>;
    type ExportedHandlerTailHandler<Env = unknown, Props = unknown> = (events: TraceItem[], env: Env, ctx: ExecutionContext<Props>) => void | Promise<void>;
    type ExportedHandlerTraceHandler<Env = unknown, Props = unknown> = (traces: TraceItem[], env: Env, ctx: ExecutionContext<Props>) => void | Promise<void>;
    type ExportedHandlerTailStreamHandler<Env = unknown, Props = unknown> = (event : TailStream.TailEvent<TailStream.Onset>, env: Env, ctx: ExecutionContext<Props>) => TailStream.TailEventHandlerType | undefined | Promise<TailStream.TailEventHandlerType | undefined>;
    type ExportedHandlerScheduledHandler<Env = unknown, Props = unknown> = (controller: ScheduledController, env: Env, ctx: ExecutionContext<Props>) => void | Promise<void>;
    type ExportedHandlerQueueHandler<Env = unknown, Message = unknown, Props = unknown> = (batch: MessageBatch<Message>, env: Env, ctx: ExecutionContext<Props>) => void | Promise<void>;
    type ExportedHandlerTestHandler<Env = unknown, Props = unknown> = (controller: TestController, env: Env, ctx: ExecutionContext<Props>) => void | Promise<void>;
  );
  JSG_STRUCT_TS_OVERRIDE(<Env = unknown, QueueHandlerMessage = unknown, CfHostMetadata = unknown, Props = unknown> {
    email?: EmailExportedHandler<Env, Props>;
    fetch?: ExportedHandlerFetchHandler<Env, CfHostMetadata, Props>;
    connect?: ExportedHandlerConnectHandler<Env, Props>;
    tail?: ExportedHandlerTailHandler<Env, Props>;
    trace?: ExportedHandlerTraceHandler<Env, Props>;
    tailStream?: ExportedHandlerTailStreamHandler<Env, Props>;
    scheduled?: ExportedHandlerScheduledHandler<Env, Props>;
    alarm: never;
    webSocketMessage: never;
    webSocketClose: never;
    webSocketError: never;
    queue?: ExportedHandlerQueueHandler<Env, QueueHandlerMessage, Props>;
    test?: ExportedHandlerTestHandler<Env, Props>;
  });
  // Make `env` parameter generic

  // Values to pass for `env` and `ctx` when calling handlers. Note these have to be the last members
  // so that they don't interfere with `JSG_STRUCT`'s machinations.

  // env and ctx values that need to be passed to the handler function. If the ExportedHandler
  // represents a class instance (e.g. Durable Object instance), then `env` is is the JS value
  // `undefined` and `ctx` is `kj::none`.
  // TODO(cleanup): Why isn't `env` a `jsg::Optional` too? Or maybe the pair should be wrapped in
  //   a struct that is `Maybe`?
  jsg::Value env = nullptr;
  jsg::Optional<exportedhandler::ExecutionContext> ctx = kj::none;
  // TODO(cleanup): These are shoved here as a bit of a hack. At present, this is convenient and
  //   works for all use cases. If we have bindings or things on ctx that vary on a per-request basis,
  //   this won't work as well, I guess, but we can cross that bridge when we come to it.

  // If true, this is a Durable Object class that failed to extend `DurableObject`. We will not
  // permit RPC to this class.
  bool missingSuperclass = false;

  jsg::Optional<exportedhandler::ExecutionContext> getCtx(jsg::Lock& js) {
    return ctx.map([&](exportedhandler::ExecutionContext& p) { return p.addRef(js); });
  }

  ExportedHandler clone(jsg::Lock& js);

  // YES if `fetch` was marked with retryable().
  IsRetryableHandler isFetchRetryable(jsg::Lock& js);
};

// V8 private key set on functions marked with retryable() from "cloudflare:durable-objects".
// Reading it runs no user code, so a claim can check it before the handler or method runs.
inline constexpr auto RETRYABLE_METHOD_PRIVATE_KEY = "cloudflare:durable-objects:retryable"_kjc;

// Key of the internal symbol exported as `onHibernate` from "cloudflare:durable-objects". A
// Durable Object class defines its hibernation handler as the method keyed by this symbol.
inline constexpr auto ON_HIBERNATE_SYMBOL_KEY = "cloudflare:durable-objects:onHibernate"_kjc;

// An approximation of Node.js setImmediate `Immediate` object.
// This is used only when the `nodejs_compat_v2` compatibility flag is enabled.
class Immediate final: public jsg::Object {
 public:
  Immediate(IoContext& context, TimeoutId timeoutId);

  // In Node.js, the "ref" mechanism refers to whether or not an i/o object
  // will keep the libuv event loop alive (and therefore keep the process alive).
  // We do not implement a similar mechanism in workerd. These are here only to
  // satisfy the API contract for the `Immediate` object but are never expected
  // to actually do anything.
  bool hasRef() {
    return false;
  }
  void ref() { /* non-op */ }
  void unref() { /* non-op */ }

  void dispose();

  JSG_RESOURCE_TYPE(Immediate, CompatibilityFlags::Reader flags) {
    JSG_METHOD(ref);
    JSG_METHOD(unref);
    JSG_METHOD(hasRef);
    JSG_DISPOSE(dispose);

    // The global scope's nodejs_compat_v2 override names Immediate, which none of its registered
    // methods returns, so it is a root of the generated types.
    if (flags.getNodeJsCompatV2()) {
      JSG_TS_ROOT();
    }
  }

 private:
  // Note: We cannot use IoContext::WeakRef here because it's not thread-safe (it's only intended
  // to be held from KJ I/O objects, but this is a JSG object which can be accessed by V8's GC
  // on different threads). Instead, we use IoPtr<IoContext> which is safe to hold from JSG objects.
  IoPtr<IoContext> ioContext;
  TimeoutId timeoutId;
};

// The signals consumed by alarmRetryCountsAgainstLimit(), gathered in runAlarm().
struct AlarmRetryFailureInfo {
  // Output gate broke, i.e. a storage commit failed (IoContext::isOutputGateBroken()).
  bool outputGateBroken;
  // Failure is the worker's fault (isAlarmFailureUserError()).
  bool isUserError;
  // A CPU/memory/wall-time limit was exceeded (LimitEnforcer::getLimitsExceeded()).
  bool resourceLimitExceeded;
};

// Whether a failed alarm's retry counts against the retry limit (true: abandon after a few tries;
// false: retry forever). Only an unattributable broken gate retries forever; everything else counts.
// resourceLimitExceeded matters because the CPU limiter can interrupt an in-flight SQLite query
// (SQLITE_INTERRUPT), breaking the gate with a non-user error that's really the worker's fault, so
// we count it instead of retrying forever (STOR-5337).
constexpr bool alarmRetryCountsAgainstLimit(AlarmRetryFailureInfo info) {
  return !info.outputGateBroken || info.isUserError || info.resourceLimitExceeded;
}

// Global object API exposed to JavaScript.
class ServiceWorkerGlobalScope: public WorkerGlobalScope {
 public:
  ServiceWorkerGlobalScope();

  // Drop all references to JavaScript objects so that the context can be garbage-collected. Call
  // this when the context will never be used again and should be disposed.
  void clear(jsg::Lock& js);
  // TODO(someday): We should instead implement V8's GC visitor interface so that we don't have
  //   to hold persistent references.

  // Received request (called from C++, not JS).
  //
  // If `exportedHandler` is provided, the request will be delivered to it rather than to event
  // listeners.
  kj::Promise<DeferredProxy<void>> request(kj::HttpMethod method,
      kj::StringPtr url,
      const kj::HttpHeaders& headers,
      kj::AsyncInputStream& requestBody,
      kj::HttpService::Response& response,
      kj::Maybe<kj::StringPtr> cfBlobJson,
      Worker::Lock& lock,
      kj::Maybe<ExportedHandler&> exportedHandler,
      kj::Maybe<JsAbortSignal> abortSignal);
  // TODO(cleanup): Factor out the shared code used between old-style event listeners vs. module
  //   exports and move that code somewhere more appropriate.

  // Received TCP/socket ingress (called from C++, not JS).
  kj::Promise<void> connect(kj::String host,
      kj::Maybe<kj::String> clientAddress,
      kj::Maybe<SocketTlsInfo> clientTls,
      const kj::HttpHeaders& headers,
      kj::AsyncIoStream& connection,
      kj::HttpService::ConnectResponse& response,
      kj::HttpConnectSettings settings,
      Worker::Lock& lock,
      kj::Maybe<ExportedHandler&> exportedHandler);

  // Received UDP/datagram ingress (called from C++, not JS, via UdpConnectCustomEvent). Dispatches
  // to the same exported `connect(socket)` handler as TCP, but the delivered Socket's readable and
  // writable streams are value-mode (see setupDatagramSocket()) and its `protocol` is "udp".
  //
  // `channel` is borrowed, not owned.
  kj::Promise<void> connectUdp(kj::String host,
      kj::Maybe<kj::String> clientAddress,
      DatagramChannel& channel,
      Worker::Lock& lock,
      kj::Maybe<ExportedHandler&> exportedHandler);

  // Received sendTraces (called from C++, not JS).
  void sendTraces(kj::ArrayPtr<kj::Own<Trace>> traces,
      Worker::Lock& lock,
      kj::Maybe<ExportedHandler&> exportedHandler);

  // Start a scheduled event (called from C++, not JS). It is the caller's responsibility to wait
  // for waitUntil()s in order to construct the final ScheduledResult.
  void startScheduled(kj::Date scheduledTime,
      kj::StringPtr cron,
      Worker::Lock& lock,
      kj::Maybe<ExportedHandler&> exportedHandler);

  // Received runAlarm (called from C++, not JS). `incomingRequest` is the alarm's own incoming
  // request, which must outlive the returned promise.
  kj::Promise<WorkerInterface::AlarmResult> runAlarm(kj::Date scheduledTime,
      kj::Duration timeout,
      uint32_t retryCount,
      IoContext_IncomingRequest& incomingRequest,
      Worker::Lock& lock,
      kj::Maybe<ExportedHandler&> exportedHandler);

  // The test() function of `exportedHandler`, which a test event calls (called from C++, not JS).
  // See WorkerInterface::test(). Throws a JavaScript Error, as a KJ exception, under Service
  // Workers syntax and when the export has no test() function; WorkerEntrypoint reports it as the
  // test's failure.
  v8::Local<v8::Function> getTestHandler(
      jsg::Lock& js, kj::Maybe<ExportedHandler&> exportedHandler);

  kj::Promise<void> eventTimeoutPromise(uint32_t timeoutMs);
  kj::Promise<void> setHibernatableEventTimeout(
      kj::Promise<void> event, kj::Maybe<uint32_t> eventTimeoutMs);

  void sendHibernatableWebSocketMessage(IoContext& context,
      kj::OneOf<kj::String, kj::Array<byte>> message,
      kj::Maybe<uint32_t> eventTimeoutMs,
      kj::String websocketId,
      Worker::Lock& lock,
      kj::Maybe<ExportedHandler&> exportedHandler);

  void sendHibernatableWebSocketClose(IoContext& context,
      HibernatableSocketParams::Close close,
      kj::Maybe<uint32_t> eventTimeoutMs,
      kj::String websocketId,
      Worker::Lock& lock,
      kj::Maybe<ExportedHandler&> exportedHandler);

  void sendHibernatableWebSocketError(IoContext& context,
      kj::Exception e,
      kj::Maybe<uint32_t> eventTimeoutMs,
      kj::String websocketId,
      Worker::Lock& lock,
      kj::Maybe<ExportedHandler&> exportedHandler);

  // Under TS_EVENT_TARGET, the bootstrap, which holds the listeners, calls this whenever the number
  // of 'unhandledrejection' and 'rejectionhandled' listeners, together, changes.
  // emitPromiseRejection() runs in a V8 callback for every rejection, so it must not call into
  // JavaScript to count them.
  void setRejectionListenerCount(size_t count) {
    rejectionListenerCount = count;
  }

  // Counts those listeners in a Worker started from a startup snapshot, which carries the
  // bootstrap's listeners but not this object's count of them.
  void restoreRejectionListenerCount(jsg::Lock& js);

  void emitPromiseRejection(jsg::Lock& js,
      v8::PromiseRejectEvent event,
      jsg::V8Ref<v8::Promise> promise,
      jsg::Value value);

  // Track a set of address->callback overrides for which the connect(address) behavior should be
  // overridden via callbacks rather than using the default Socket connect() logic.
  // This is useful for allowing generic client libraries to connect to private local services using
  // just a provided address (rather than requiring them to support being passed a binding to call
  // binding.connect() on).
  using ConnectFn = kj::Function<jsg::Ref<api::Socket>(jsg::Lock&)>;
  void setConnectOverride(kj::String networkAddress, ConnectFn connectFn);
  kj::Maybe<ConnectFn&> getConnectOverride(kj::StringPtr networkAddress);

  // hostname->IP overrides so node:dns can resolve magic hostnames (e.g. Hyperdrive's) to a
  // synthetic IP that has a corresponding connect override registered above.
  void setDnsOverride(kj::String hostname, kj::String ip);
  kj::Maybe<kj::StringPtr> getDnsOverride(kj::StringPtr hostname);

  // Whether a connect or DNS override is registered. The overrides live in this object, which a
  // Worker started from a startup snapshot does not get: its global scope is a fresh one.
  bool hasConnectOrDnsOverrides() const {
    return connectOverrides.size() > 0 || dnsOverrides.size() > 0;
  }

  // ---------------------------------------------------------------------------
  // JS API

  void queueMicrotask(jsg::Lock& js, jsg::Function<void()> task);

#ifdef WORKERD_FUZZILLI
  void fuzzilli(jsg::Lock& js, jsg::Arguments<jsg::Value> args);
#endif

  TimeoutId::NumberType setTimeout(jsg::Lock& js,
      jsg::Function<void(jsg::Arguments<jsg::Value>)> function,
      jsg::Optional<double> msDelay,
      jsg::Arguments<jsg::Value> args);
  void clearTimeout(jsg::Lock& js, kj::Maybe<jsg::JsNumber> timeoutId);

  // `asyncTraceName` names the timer's async trace resource (see IoContext::setTimeoutImpl()).
  TimeoutId::NumberType setTimeoutInternal(
      jsg::Function<void()> function, double msDelay, kj::StringPtr asyncTraceName);

  TimeoutId::NumberType setInterval(jsg::Lock& js,
      jsg::Function<void(jsg::Arguments<jsg::Value>)> function,
      jsg::Optional<double> msDelay,
      jsg::Arguments<jsg::Value> args);

  jsg::Promise<jsg::Ref<Response>> fetch(jsg::Lock& js,
      kj::OneOf<jsg::Ref<Request>, kj::String> request,
      jsg::Optional<Request::Initializer> requestInitr);

  void reportError(jsg::Lock& js, jsg::JsValue error);

  // When the nodejs_compat_v2 compatibility flag is enabled, we expose the Node.js
  // compat Buffer and process at the global scope in all modules as lazy instance
  // properties.
  jsg::JsValue getBuffer(jsg::Lock& js);
  void setBuffer(jsg::Lock& js, jsg::JsValue newBuffer);
  jsg::JsValue getProcess(jsg::Lock& js);
  void setProcess(jsg::Lock& js, jsg::JsValue newProcess);

  // The state of this global scope's own that a Worker started from a startup snapshot must see:
  // the `process` and `Buffer` values the top level resolved or assigned, which live here rather
  // than on the global object. A null-prototype object, or none when the top level touched
  // neither. The caller has the context entered.
  kj::Maybe<jsg::JsObject> getSnapshotState(jsg::Lock& js);
  // Takes over the state getSnapshotState() returned in the zygote, on the fresh global scope of a
  // Worker started from the snapshot.
  void restoreSnapshotState(jsg::Lock& js, jsg::JsObject state);
  jsg::Ref<Immediate> setImmediate(jsg::Lock& js,
      jsg::Function<void(jsg::Arguments<jsg::Value>)> function,
      jsg::Arguments<jsg::Value> args);
  // Like Node.js, ignores a value that isn't an Immediate rather than throwing.
  void clearImmediate(kj::OneOf<jsg::Ref<Immediate>, jsg::JsValue> immediate);

  JSG_RESOURCE_TYPE(ServiceWorkerGlobalScope, CompatibilityFlags::Reader flags) {
    JSG_INHERIT(WorkerGlobalScope);

    // *** WARNING ***: *Every* new export here must be treated as a potentially
    // breaking change. It doesn't matter if it's a new method, a new property,
    // or a new nested type. Adding anything to the global scope risks breaking
    // existing user code that is feature-sniffing or monkeypatching the global.
    // *Always* add new exports behind a new compatibility flag! And when in
    // doubt, don't add the new export on globalThis at all. The only things
    // that should be exported on globalThis should be standardized web APIs or
    // Node.js compat mode globals.

    // The per-isolate bootstrap (src/per_isolate/main-post.ts) installs the classes of the global
    // scope that are still C++, from GlobalNestedTypes below, as the flags say. The warning above
    // applies to them too.

    // atob() and btoa() are the per-isolate bootstrap's (src/per_isolate/atob-btoa.ts), which
    // main-post.ts installs here, on the prototype. types/defines/atob-btoa.d.ts declares them.

    // setTimeout(), clearTimeout(), setInterval(), clearInterval() and queueMicrotask() are the
    // per-isolate bootstrap's (src/per_isolate/timers.ts), which main.ts installs here, on the
    // prototype, and so are setImmediate() and clearImmediate(), which main-post.ts installs here
    // under nodejs_compat_v2. They schedule through the methods above (nativeOps('timers') in
    // per-isolate-native-ops.c++). The comment above the JSG_TS_OVERRIDE below says where their
    // types are declared.

    // structuredClone() is the per-isolate bootstrap's (src/per_isolate/structured-clone.ts),
    // which main.ts installs here, on the prototype. types/defines/structured-clone.d.ts declares
    // it. So is reportError(), which main.ts installs here too, and which calls the reportError()
    // below through nativeOps('util'). types/defines/report-error.d.ts declares it.

    JSG_METHOD(fetch);

#ifdef WORKERD_FUZZILLI
    if (flags.getWorkerdExperimental()) {
      JSG_METHOD(fuzzilli);
    }
#endif

    if (flags.getNodeJsCompatV2()) {
      JSG_INSTANCE_PROPERTY(Buffer, getBuffer, setBuffer);
      JSG_INSTANCE_PROPERTY(process, getProcess, setProcess);
    }

    JSG_TS_ROOT();
    // JSG_TS_DEFINE_LITERAL is used here instead of JSG_TS_DEFINE because the TypeScript definition
    // contains the `module` keyword, which Clang rejects as a C++20 module directive when it
    // appears inside macro arguments.
    JSG_TS_DEFINE_LITERAL(R"(
      interface Console {
        "assert"(condition?: boolean, ...data: any[]): void;
        clear(): void;
        count(label?: string): void;
        countReset(label?: string): void;
        debug(...data: any[]): void;
        dir(item?: any, options?: any): void;
        dirxml(...data: any[]): void;
        error(...data: any[]): void;
        group(...data: any[]): void;
        groupCollapsed(...data: any[]): void;
        groupEnd(): void;
        info(...data: any[]): void;
        log(...data: any[]): void;
        table(tabularData?: any, properties?: string[]): void;
        time(label?: string): void;
        timeEnd(label?: string): void;
        timeLog(label?: string, ...data: any[]): void;
        timeStamp(label?: string): void;
        trace(...data: any[]): void;
        warn(...data: any[]): void;
      }
      const console: Console;

      type BufferSource = ArrayBufferView | ArrayBuffer;
      type TypedArray =
        | Int8Array
        | Uint8Array
        | Uint8ClampedArray
        | Int16Array
        | Uint16Array
        | Int32Array
        | Uint32Array
        | Float32Array
        | Float64Array
        | BigInt64Array
        | BigUint64Array;

      namespace WebAssembly {
        class CompileError extends Error {
          constructor(message?: string);
        }
        class RuntimeError extends Error {
          constructor(message?: string);
        }

        type ValueType = "anyfunc" | "externref" | "f32" | "f64" | "i32" | "i64" | "v128";
        interface GlobalDescriptor {
          value: ValueType;
          mutable?: boolean;
        }
        class Global {
          constructor(descriptor: GlobalDescriptor, value?: any);
          value: any;
          valueOf(): any;
        }

        type ImportValue = ExportValue | number;
        type ModuleImports = Record<string, ImportValue>;
        type Imports = Record<string, ModuleImports>;
        type ExportValue = Function | Global | Memory | Table;
        type Exports = Record<string, ExportValue>;
        class Instance {
          constructor(module: Module, imports?: Imports);
          readonly exports: Exports;
        }

        interface MemoryDescriptor {
          initial: number;
          maximum?: number;
          shared?: boolean;
        }
        class Memory {
          constructor(descriptor: MemoryDescriptor);
          readonly buffer: ArrayBuffer;
          grow(delta: number): number;
        }

        type ImportExportKind = "function" | "global" | "memory" | "table";
        interface ModuleExportDescriptor {
          kind: ImportExportKind;
          name: string;
        }
        interface ModuleImportDescriptor {
          kind: ImportExportKind;
          module: string;
          name: string;
        }
        abstract class Module {
          static customSections(module: Module, sectionName: string): ArrayBuffer[];
          static exports(module: Module): ModuleExportDescriptor[];
          static imports(module: Module): ModuleImportDescriptor[];
        }

        type TableKind = "anyfunc" | "externref";
        interface TableDescriptor {
          element: TableKind;
          initial: number;
          maximum?: number;
        }
        class Table {
          constructor(descriptor: TableDescriptor, value?: any);
          readonly length: number;
          get(index: number): any;
          grow(delta: number, value?: any): number;
          set(index: number, value?: any): void;
        }

        function instantiate(module: Module, imports?: Imports): Promise<Instance>;
        function validate(bytes: BufferSource): boolean;
      }
    )");
    // workerd disables dynamic WebAssembly compilation, so `compile()`, `compileStreaming()`, the
    // `instantiate()` override taking a `BufferSource` and `instantiateStreaming()` are omitted.
    // `Module` is also declared `abstract` to disable its `BufferSource` constructor.

    // setTimeout(), clearTimeout(), setInterval(), clearInterval() and queueMicrotask() are
    // declared in types/defines/timers.d.ts. setImmediate() and clearImmediate(), which only
    // nodejs_compat_v2 installs, are declared by its override, which a define cannot be.
    //
    // V8 installs DOMException and QuotaExceededError, so no class of this type declares them; the
    // override declares them.
    //
    // The per-isolate bootstrap installs the C++ classes of the global scope, from
    // GlobalNestedTypes, which the override declares as members of `typeof` each class, in the
    // order GlobalNestedTypes lists them. GlobalNestedTypes is a TypeScript root, so each class is
    // declared whatever the flags. The override declares them all whatever the flags too, but for
    // `Navigator`.
    // The bootstrap also defines MessageChannel and MessagePort, under
    // expose_global_message_channel, and EventSource, URL, URLSearchParams and URLPattern
    // (src/per_isolate/main-post.ts), which the override declares.
    //
    // The per-isolate bootstrap installs `self` and `origin` (src/per_isolate/main.ts) and, under
    // nodejs_compat_v2, `global` (src/per_isolate/main-post.ts), so the override declares them.
    // It also installs `crypto`, `caches`, `scheduler`, `performance` and `Cloudflare`
    // (src/per_isolate/main.ts) and `navigator` (src/per_isolate/main-post.ts), which the override
    // declares too. RTTI does not follow the override's references, so their classes are emitted
    // as nested types of GlobalNestedTypes (`Crypto`, `CacheStorage`, `Navigator`, `Performance`)
    // or as TypeScript roots (`Scheduler`, `Performance`, `Cloudflare`).
    //
    // The override's members that depend on flags are the macro's parameters: `navigator` and
    // `Navigator`, which main-post.ts installs under global_navigator, and setImmediate(),
    // clearImmediate() and `global`, which only nodejs_compat_v2 installs. Each call makes a
    // separate override string.
#define WORKERD_GLOBAL_SCOPE_TS_OVERRIDE(NAVIGATOR, NODEJS_COMPAT_V2)                              \
  JSG_TS_OVERRIDE({                                                                                \
    fetch(input: RequestInfo | URL, init?: RequestInit<RequestInitCfProperties>): Promise<Response>; \
                                                                                                   \
    WorkerGlobalScope: typeof WorkerGlobalScope;                                                   \
    Event: typeof Event;                                                                           \
    ExtendableEvent: typeof ExtendableEvent;                                                       \
    CustomEvent: typeof CustomEvent;                                                               \
    PromiseRejectionEvent: typeof PromiseRejectionEvent;                                           \
    FetchEvent: typeof FetchEvent;                                                                 \
    TailEvent: typeof TailEvent;                                                                   \
    TraceEvent: typeof TailEvent;                                                                  \
    ScheduledEvent: typeof ScheduledEvent;                                                         \
    MessageEvent: typeof MessageEvent;                                                             \
    CloseEvent: typeof CloseEvent;                                                                 \
    ErrorEvent: typeof ErrorEvent;                                                                 \
    Headers: typeof Headers;                                                                       \
    Body: typeof Body;                                                                             \
    Request: typeof Request;                                                                       \
    Response: typeof Response;                                                                     \
    WebSocket: typeof WebSocket;                                                                   \
    WebSocketPair: typeof WebSocketPair;                                                           \
    WebSocketRequestResponsePair: typeof WebSocketRequestResponsePair;                             \
    AbortController: typeof AbortController;                                                       \
    AbortSignal: typeof AbortSignal;                                                               \
    TextDecoder: typeof TextDecoder;                                                               \
    Blob: typeof Blob;                                                                             \
    File: typeof File;                                                                             \
    FormData: typeof FormData;                                                                     \
    Crypto: typeof Crypto;                                                                         \
    SubtleCrypto: typeof SubtleCrypto;                                                             \
    CryptoKey: typeof CryptoKey;                                                                   \
    CacheStorage: typeof CacheStorage;                                                             \
    Cache: typeof Cache;                                                                           \
    HTMLRewriter: typeof HTMLRewriter;                                                             \
    ReadableStreamDefaultReader: typeof ReadableStreamDefaultReader;                               \
    ReadableStreamBYOBReader: typeof ReadableStreamBYOBReader;                                     \
    ReadableStream: typeof ReadableStream;                                                         \
    WritableStream: typeof WritableStream;                                                         \
    WritableStreamDefaultWriter: typeof WritableStreamDefaultWriter;                               \
    TransformStream: typeof TransformStream;                                                       \
    ByteLengthQueuingStrategy: typeof ByteLengthQueuingStrategy;                                   \
    CountQueuingStrategy: typeof CountQueuingStrategy;                                             \
    CompressionStream: typeof CompressionStream;                                                   \
    DecompressionStream: typeof DecompressionStream;                                               \
    TextEncoderStream: typeof TextEncoderStream;                                                   \
    TextDecoderStream: typeof TextDecoderStream;                                                   \
    FixedLengthStream: typeof FixedLengthStream;                                                   \
    IdentityTransformStream: typeof IdentityTransformStream;                                       \
    ReadableStreamBYOBRequest: typeof ReadableStreamBYOBRequest;                                   \
    ReadableStreamDefaultController: typeof ReadableStreamDefaultController;                       \
    ReadableByteStreamController: typeof ReadableByteStreamController;                             \
    WritableStreamDefaultController: typeof WritableStreamDefaultController;                       \
    TransformStreamDefaultController: typeof TransformStreamDefaultController;                     \
    FileSystemHandle: typeof FileSystemHandle;                                                     \
    FileSystemFileHandle: typeof FileSystemFileHandle;                                             \
    FileSystemDirectoryHandle: typeof FileSystemDirectoryHandle;                                   \
    FileSystemWritableFileStream: typeof FileSystemWritableFileStream;                             \
    StorageManager: typeof StorageManager;                                                         \
    Performance: typeof Performance;                                                               \
    PerformanceEntry: typeof PerformanceEntry;                                                     \
    PerformanceMark: typeof PerformanceMark;                                                       \
    PerformanceMeasure: typeof PerformanceMeasure;                                                 \
    PerformanceResourceTiming: typeof PerformanceResourceTiming;                                   \
    PerformanceObserver: typeof PerformanceObserver;                                               \
    PerformanceObserverEntryList: typeof PerformanceObserverEntryList;                             \
                                                                                                   \
    crypto: Crypto;                                                                                \
    caches: CacheStorage;                                                                          \
    scheduler: Scheduler;                                                                          \
    performance: Performance;                                                                      \
    Cloudflare: Cloudflare;                                                                        \
    NAVIGATOR                                                                                      \
                                                                                                   \
    DOMException: typeof DOMException;                                                             \
    QuotaExceededError: typeof QuotaExceededError;                                                 \
    TextEncoder: typeof TextEncoder;                                                               \
    URL: typeof URL;                                                                               \
    URLSearchParams: typeof URLSearchParams;                                                       \
    URLPattern: typeof URLPattern;                                                                 \
    MessageChannel: typeof MessageChannel;                                                         \
    MessagePort: typeof MessagePort;                                                               \
    EventSource: typeof EventSource;                                                               \
                                                                                                   \
    readonly origin: string;                                                                       \
    self: ServiceWorkerGlobalScope;                                                                \
    NODEJS_COMPAT_V2                                                                               \
  })
    bool hasNavigator = flags.getGlobalNavigator();
    // clang-format would split the arguments' TypeScript, such as `=>`, as it does C++.
    // clang-format off
    if (flags.getNodeJsCompatV2()) {
      if (hasNavigator) {
        WORKERD_GLOBAL_SCOPE_TS_OVERRIDE(navigator: Navigator; Navigator: typeof Navigator;,
            setImmediate(callback: (...args: any[]) => void, ...args: any[]): Immediate;
            clearImmediate(immediate: Immediate | null): void;
            global: ServiceWorkerGlobalScope;);
      } else {
        WORKERD_GLOBAL_SCOPE_TS_OVERRIDE(,
            setImmediate(callback: (...args: any[]) => void, ...args: any[]): Immediate;
            clearImmediate(immediate: Immediate | null): void;
            global: ServiceWorkerGlobalScope;);
      }
    } else {
      if (hasNavigator) {
        WORKERD_GLOBAL_SCOPE_TS_OVERRIDE(navigator: Navigator; Navigator: typeof Navigator;, );
      } else {
        WORKERD_GLOBAL_SCOPE_TS_OVERRIDE(, );
      }
    }
    // clang-format on
#undef WORKERD_GLOBAL_SCOPE_TS_OVERRIDE
  }

  TimeoutId::Generator timeoutIdGenerator;
  // The generator for all timeout IDs associated with this scope.

  void visitForMemoryInfo(jsg::MemoryTracker& tracker) const {
    tracker.trackField("unhandledRejections", unhandledRejections);
  }

 private:
  jsg::UnhandledRejectionHandler unhandledRejections;
  // Under TS_EVENT_TARGET, the number of 'unhandledrejection' and 'rejectionhandled' listeners.
  size_t rejectionListenerCount = 0;
  kj::Maybe<jsg::JsRef<jsg::JsValue>> processValue;
  kj::Maybe<jsg::JsRef<jsg::JsValue>> bufferValue;

  // HTML's "in error reporting mode" flag: set while reportError() is dispatching the
  // 'error' event, so that a nested report (e.g. from a throwing 'error' listener) logs
  // directly instead of recursing.
  bool inErrorReportingMode = false;
  kj::Maybe<ServiceStub> defaultFetcher;
  kj::HashMap<kj::String, ConnectFn> connectOverrides;
  kj::HashMap<kj::String, kj::String> dnsOverrides;

  void visitForGc(jsg::GcVisitor& visitor) {
    visitor.visit(processValue, bufferValue, defaultFetcher);
  }

  // Global properties such as scheduler, crypto, caches, self, and origin should
  // be monkeypatchable / mutable at the global scope.
};

// The classes of the global scope that are still C++. Each is a nested type of this type, and so a
// property of its prototype, whatever the flags. The per-isolate bootstrap gets an instance from
// nativeOps('globals').getGlobalNestedTypes(): src/per_isolate/main-post.ts installs each class,
// as the flags say, where JSG_NESTED_TYPE on the global scope installed it, and
// runtime-primordials.ts captures some of them. Neither runs in the main phase of the bootstrap,
// since how JSG builds these classes depends on the compatibility flags, and getGlobalNestedTypes()
// throws there. per-isolate-bootstrap-test.c++ checks that main-post.ts installs every class.
//
// A class listed here is not a global until the bootstrap installs it. The warning in
// ServiceWorkerGlobalScope's JSG_RESOURCE_TYPE applies to installing one.
//
// This type is a TypeScript root, so type generation declares every class here whatever the flags.
// The overrides of WorkerGlobalScope and ServiceWorkerGlobalScope declare the properties that hold
// them, and this type is left out.
//
// TODO(soon): Remove each class from here as it moves to TypeScript.
class GlobalNestedTypes final: public jsg::Object {
 public:
  explicit GlobalNestedTypes(jsg::Lock&) {}

  // An instance holds no state, so a startup snapshot may hold one.
  static constexpr bool jsgSnapshotStateless = true;

  JSG_RESOURCE_TYPE(GlobalNestedTypes) {
    // main-post.ts installs EventTarget on WorkerGlobalScope.prototype, and the rest of those
    // below up to HTMLRewriter on ServiceWorkerGlobalScope.prototype, whatever the flags.
    JSG_NESTED_TYPE(EventTarget);

    JSG_NESTED_TYPE(WorkerGlobalScope);
    JSG_NESTED_TYPE(Event);
    JSG_NESTED_TYPE(ExtendableEvent);
    JSG_NESTED_TYPE(CustomEvent);
    JSG_NESTED_TYPE(PromiseRejectionEvent);
    JSG_NESTED_TYPE(FetchEvent);
    JSG_NESTED_TYPE(TailEvent);
    JSG_NESTED_TYPE_NAMED(TailEvent, TraceEvent);
    JSG_NESTED_TYPE(ScheduledEvent);
    JSG_NESTED_TYPE(MessageEvent);
    JSG_NESTED_TYPE(CloseEvent);
    JSG_NESTED_TYPE(ErrorEvent);

    JSG_NESTED_TYPE(Headers);
    JSG_NESTED_TYPE(Body);
    JSG_NESTED_TYPE(Request);
    JSG_NESTED_TYPE(Response);
    JSG_NESTED_TYPE(WebSocket);
    JSG_NESTED_TYPE(WebSocketPair);
    JSG_NESTED_TYPE(WebSocketRequestResponsePair);

    // Registering the global constructors takes the C++ classes, not the JsAbortSignal bridge.
    JSG_NESTED_TYPE(AbortController);  // NOLINT(workerd-legacy-abort-signal)
    JSG_NESTED_TYPE(AbortSignal);      // NOLINT(workerd-legacy-abort-signal)

    JSG_NESTED_TYPE(TextDecoder);

    JSG_NESTED_TYPE(Blob);
    JSG_NESTED_TYPE(File);
    JSG_NESTED_TYPE(FormData);

    JSG_NESTED_TYPE(Crypto);
    JSG_NESTED_TYPE(SubtleCrypto);
    JSG_NESTED_TYPE(CryptoKey);

    JSG_NESTED_TYPE(CacheStorage);
    JSG_NESTED_TYPE(Cache);

    // Off-spec extension.
    JSG_NESTED_TYPE(HTMLRewriter);

    // It installs the rest on ServiceWorkerGlobalScope.prototype, as the flags say.

    // Web Streams, unless the TypeScript implementation (src/per_isolate/webstreams/) replaces
    // them. Type generation declares these classes rather than the TypeScript ones.
    // TODO(soon): Since the goal is to remove the C++ implementation, we will eventually need
    // to replace the type generation with a fixed type definition.
    JSG_NESTED_TYPE(ReadableStreamDefaultReader);
    JSG_NESTED_TYPE(ReadableStreamBYOBReader);
    JSG_NESTED_TYPE(ReadableStream);
    JSG_NESTED_TYPE(WritableStream);
    JSG_NESTED_TYPE(WritableStreamDefaultWriter);
    JSG_NESTED_TYPE(TransformStream);
    JSG_NESTED_TYPE(ByteLengthQueuingStrategy);
    JSG_NESTED_TYPE(CountQueuingStrategy);
    JSG_NESTED_TYPE(CompressionStream);
    JSG_NESTED_TYPE(DecompressionStream);
    JSG_NESTED_TYPE(TextEncoderStream);
    JSG_NESTED_TYPE(TextDecoderStream);
    // Off-spec extensions.
    JSG_NESTED_TYPE(FixedLengthStream);
    JSG_NESTED_TYPE(IdentityTransformStream);

    // Also under streams_enable_constructors.
    JSG_NESTED_TYPE(ReadableStreamBYOBRequest);
    JSG_NESTED_TYPE(ReadableStreamDefaultController);
    JSG_NESTED_TYPE(ReadableByteStreamController);
    JSG_NESTED_TYPE(WritableStreamDefaultController);
    JSG_NESTED_TYPE(TransformStreamDefaultController);

    // Under enable_web_file_system.
    JSG_NESTED_TYPE(FileSystemHandle);
    JSG_NESTED_TYPE(FileSystemFileHandle);
    JSG_NESTED_TYPE(FileSystemDirectoryHandle);
    JSG_NESTED_TYPE(FileSystemWritableFileStream);
    JSG_NESTED_TYPE(StorageManager);

    // Under global_navigator, unless the TypeScript Navigator (src/per_isolate/navigator.ts)
    // replaces it.
    JSG_NESTED_TYPE(Navigator);

    // Under enable_global_performance_classes or enable_nodejs_perf_hooks_module.
    JSG_NESTED_TYPE(Performance);
    JSG_NESTED_TYPE(PerformanceEntry);
    JSG_NESTED_TYPE(PerformanceMark);
    JSG_NESTED_TYPE(PerformanceMeasure);
    JSG_NESTED_TYPE(PerformanceResourceTiming);
    JSG_NESTED_TYPE(PerformanceObserver);
    JSG_NESTED_TYPE(PerformanceObserverEntryList);

    JSG_TS_ROOT();
    JSG_TS_OVERRIDE(type GlobalNestedTypes = never);
  }
};

#define EW_GLOBAL_SCOPE_ISOLATE_TYPES                                                              \
  api::WorkerGlobalScope, api::ServiceWorkerGlobalScope, api::ExecutionContext,                    \
      api::ExportedHandler, api::Navigator, api::NavigatorNative, api::AlarmInvocationInfo,        \
      api::Immediate, api::Cloudflare, api::CachePurgeError, api::CachePurgeResult,                \
      api::CachePurgeOptions, api::CacheContext, api::AccessContext, api::GlobalNestedTypes
// The list of global-scope.h types that are added to worker.c++'s JSG_DECLARE_ISOLATE_TYPE
}  // namespace workerd::api
