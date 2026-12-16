// Copyright (c) 2017-2022 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#pragma once

#include "basics.h"
#include "cache-context-ref.h"
#include "filesystem.h"
#include "http.h"
#include "performance.h"

#include <workerd/api/hibernation-event-params.h>
#include <workerd/api/streams/common.h>
#ifdef WORKERD_FUZZILLI
#include "unsafe.h"

#include <workerd/api/fuzzilli.h>
#endif

#include <workerd/io/io-timers.h>
#include <workerd/io/observer.h>
#include <workerd/io/worker-interface.h>
#include <workerd/jsg/jsg.h>
#include <workerd/util/autogate.h>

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
class JsRpcProperty;
class Crypto;
class CryptoKey;
class ErrorEvent;
class FixedLengthStream;
class SubtleCrypto;
class TextDecoder;
class TextEncoder;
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

class URLPattern;
namespace urlpattern {
class URLPattern;
}  // namespace urlpattern

class URL;
class URLSearchParams;
namespace url {
class URL;
class URLSearchParams;
}  // namespace url

// A subset of the standard Navigator API.
class Navigator final: public jsg::Object {
 public:
  // Stateless object, safe to recreate for a worker started from a snapshot.
  static constexpr bool jsgSnapshotStateless = true;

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
  // Return an object containing the state of all compatibility flags known to the runtime.
  jsg::JsObject getCompatibilityFlags(jsg::Lock& js);

  // Stateless (compatibilityFlags is a lazy property materialized on the JS object),
  // safe to recreate for a worker started from a snapshot.
  static constexpr bool jsgSnapshotStateless = true;

  JSG_RESOURCE_TYPE(Cloudflare) {
    JSG_LAZY_READONLY_INSTANCE_PROPERTY(compatibilityFlags, getCompatibilityFlags);

    JSG_TS_OVERRIDE({ readonly compatibilityFlags: Record<string, boolean>;
    });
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

    JSG_NESTED_TYPE(EventTarget);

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
    JSG_TS_OVERRIDE(extends EventTarget<WorkerGlobalScopeEventMap>);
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
  // `rpcPropHandler` wraps the `JsRpcProperty` returned by `Fetcher::getRpcMethodInternal` into a
  // JS value; `getIdentityFnHandler` then adapts it into a `jsg::Function` so we can invoke the
  // RPC method as a C++ functor without hand-rolling raw `v8::Function` casts. Both are injected
  // automatically by JSG.
  jsg::Promise<jsg::Value> getIdentity(jsg::Lock& js,
      const jsg::TypeHandler<jsg::Ref<JsRpcProperty>>& rpcPropHandler,
      const jsg::TypeHandler<jsg::Function<jsg::Value()>>& getIdentityFnHandler);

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
    // Every branch declares `Exports`, even without `exports`, because the handler types pass it
    // at every compatibility date. `Exports` defaults to `never`, which stands for
    // `Cloudflare.Exports`: resolving that up front makes types circular when tooling infers
    // `GlobalProps` from the Worker's own module.
    if (flags.getEnableCtxExports()) {
      if (flags.getEnableVersionApi()) {
        JSG_TS_OVERRIDE(<Props = unknown, Exports = never> {
          readonly props: Props;
          readonly exports: [Exports] extends [never] ? Cloudflare.Exports : Exports;
          readonly version?: {
            readonly metadata?: { readonly id: string; };
            readonly cohort?: string;
            readonly key?: string;
            readonly override?: string;
          };
          readonly access?: CloudflareAccessContext;
        });
      } else {
        JSG_TS_OVERRIDE(<Props = unknown, Exports = never> {
          readonly props: Props;
          readonly exports: [Exports] extends [never] ? Cloudflare.Exports : Exports;
          readonly access?: CloudflareAccessContext;
        });
      }
    } else {
      if (flags.getEnableVersionApi()) {
        JSG_TS_OVERRIDE(<Props = unknown, Exports = never> {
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
        JSG_TS_OVERRIDE(<Props = unknown, Exports = never> {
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
    type ExportedHandlerFetchHandler<Env = unknown, CfHostMetadata = unknown, Props = unknown, Exports = never> = (request: Request<CfHostMetadata, IncomingRequestCfProperties<CfHostMetadata>>, env: Env, ctx: ExecutionContext<Props, Exports>) => Response | Promise<Response>;
    type ExportedHandlerConnectHandler<Env = unknown, Props = unknown, Exports = never> = (socket: Socket, env: Env, ctx: ExecutionContext<Props, Exports>) => void | Promise<void>;
    type ExportedHandlerTailHandler<Env = unknown, Props = unknown, Exports = never> = (events: TraceItem[], env: Env, ctx: ExecutionContext<Props, Exports>) => void | Promise<void>;
    type ExportedHandlerTraceHandler<Env = unknown, Props = unknown, Exports = never> = (traces: TraceItem[], env: Env, ctx: ExecutionContext<Props, Exports>) => void | Promise<void>;
    type ExportedHandlerTailStreamHandler<Env = unknown, Props = unknown, Exports = never> = (event : TailStream.TailEvent<TailStream.Onset>, env: Env, ctx: ExecutionContext<Props, Exports>) => TailStream.TailEventHandlerType | undefined | Promise<TailStream.TailEventHandlerType | undefined>;
    type ExportedHandlerScheduledHandler<Env = unknown, Props = unknown, Exports = never> = (controller: ScheduledController, env: Env, ctx: ExecutionContext<Props, Exports>) => void | Promise<void>;
    type ExportedHandlerQueueHandler<Env = unknown, Message = unknown, Props = unknown, Exports = never> = (batch: MessageBatch<Message>, env: Env, ctx: ExecutionContext<Props, Exports>) => void | Promise<void>;
    type ExportedHandlerTestHandler<Env = unknown, Props = unknown, Exports = never> = (controller: TestController, env: Env, ctx: ExecutionContext<Props, Exports>) => void | Promise<void>;
  );
  JSG_STRUCT_TS_OVERRIDE(<Env = unknown, QueueHandlerMessage = unknown, CfHostMetadata = unknown, Props = unknown, Exports = never> {
    email?: EmailExportedHandler<Env, Props, Exports>;
    fetch?: ExportedHandlerFetchHandler<Env, CfHostMetadata, Props, Exports>;
    connect?: ExportedHandlerConnectHandler<Env, Props, Exports>;
    tail?: ExportedHandlerTailHandler<Env, Props, Exports>;
    trace?: ExportedHandlerTraceHandler<Env, Props, Exports>;
    tailStream?: ExportedHandlerTailStreamHandler<Env, Props, Exports>;
    scheduled?: ExportedHandlerScheduledHandler<Env, Props, Exports>;
    alarm: never;
    webSocketMessage: never;
    webSocketClose: never;
    webSocketError: never;
    queue?: ExportedHandlerQueueHandler<Env, QueueHandlerMessage, Props, Exports>;
    test?: ExportedHandlerTestHandler<Env, Props, Exports>;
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

    // The global scope's nodejs_compat_v2 override names Immediate, but under the TS_TIMERS
    // autogate no registered method returns one, so it is then a root of the generated types.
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
  void clear();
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
      kj::Maybe<jsg::Ref<AbortSignal>> abortSignal);
  // TODO(cleanup): Factor out the shared code used between old-style event listeners vs. module
  //   exports and move that code somewhere more appropriate.

  // Received TCP/socket ingress (called from C++, not JS).
  kj::Promise<void> connect(kj::String host,
      kj::Maybe<kj::String> clientAddress,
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

  // ---------------------------------------------------------------------------
  // JS API

  jsg::JsString btoa(jsg::Lock& js, jsg::JsString data);
  jsg::JsString atob(jsg::Lock& js, kj::String data);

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
  void clearInterval(jsg::Lock& js, kj::Maybe<jsg::JsNumber> timeoutId);

  jsg::Promise<jsg::Ref<Response>> fetch(jsg::Lock& js,
      kj::OneOf<jsg::Ref<Request>, kj::String> request,
      jsg::Optional<Request::Initializer> requestInitr);

  // Implemented in global-scope.c++ to avoid including crypto.h
  jsg::Ref<Crypto> getCrypto(jsg::Lock& js);

  jsg::Ref<Scheduler> getScheduler(jsg::Lock& js) {
    return js.alloc<Scheduler>();
  }

  jsg::Ref<Navigator> getNavigator(jsg::Lock& js) {
    return js.alloc<Navigator>();
  }

  jsg::Ref<Performance> getPerformance(jsg::Lock& js) {
    return js.alloc<Performance>(Worker::Isolate::from(js).getLimitEnforcer());
  }

  jsg::Ref<Cloudflare> getCloudflare(jsg::Lock& js) {
    return js.alloc<Cloudflare>();
  }

  jsg::Ref<CacheStorage> getCaches(jsg::Lock& js);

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
  void clearImmediate(kj::Maybe<jsg::Ref<Immediate>> immediate);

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

    JSG_NESTED_TYPE(WorkerGlobalScope);
    if (flags.getSpecCompliantPropertyAttributes()) {
      // EventTarget is also declared on WorkerGlobalScope, but V8's
      // FunctionTemplate::Inherit() does not propagate instance-template
      // properties.  Redeclare here so it becomes an own property of globalThis.
      JSG_NESTED_TYPE(EventTarget);
    }

    // Under the TS_ATOB_BTOA autogate, the per-isolate bootstrap (src/per_isolate/main-post.ts)
    // installs the TypeScript atob() and btoa() instead. Their types come from
    // types/defines/atob-btoa.d.ts, not from these methods (the JSG_TS_OVERRIDE below omits them),
    // so they do not depend on whether these methods are registered.
    if (!util::Autogate::isEnabled(util::AutogateKey::TS_ATOB_BTOA)) {
      JSG_METHOD(btoa);
      JSG_METHOD(atob);
    }

    // Under the TS_TIMERS autogate, the per-isolate bootstrap (src/per_isolate/main.ts) installs
    // the TypeScript timers instead, which schedule through these methods (nativeOps('timers') in
    // per-isolate-native-ops.c++). Their types come from the JSG_TS_OVERRIDE below, not from
    // these methods.
    if (!util::Autogate::isEnabled(util::AutogateKey::TS_TIMERS)) {
      JSG_METHOD(setTimeout);
      JSG_METHOD(clearTimeout);
      JSG_METHOD(setInterval);
      JSG_METHOD(clearInterval);
      JSG_METHOD(queueMicrotask);
    }
    // structuredClone() is the per-isolate bootstrap's (src/per_isolate/structured-clone.ts),
    // which main.ts installs here, on the prototype. types/defines/structured-clone.d.ts declares
    // it.
    JSG_METHOD(reportError);

    JSG_METHOD(fetch);

    // Unlike regular interface attributes, which Web IDL requires us to
    // implement as prototype properties, the global scope is special --
    // interface attributes defined on the global scope must be implemented as
    // instance properties. As an additional wrinkle, many of these properties
    // are supposed to be readonly, but in practice most browsers do not fully
    // honor that part of the spec, and allow user scripts to override many of
    // the properties.
    //
    // Using JSG_LAZY_INSTANCE_PROPERTY here to expose new global properties
    // ensures that any new global property we expose can be monkeypatched by
    // user code without us having to handle any of the storage. The
    // first time the properties are accessed, the getter will be invoked
    // if the user has not already set the value for the property themselves.
    // This should be the default choice for all new global properties that
    // are not methods or nested types.

    JSG_LAZY_INSTANCE_PROPERTY(crypto, getCrypto);
    JSG_LAZY_INSTANCE_PROPERTY(caches, getCaches);
    JSG_LAZY_INSTANCE_PROPERTY(scheduler, getScheduler);
    JSG_LAZY_INSTANCE_PROPERTY(performance, getPerformance);
    // Under the TS_CLOUDFLARE_GLOBAL autogate, the per-isolate bootstrap (src/per_isolate/main.ts)
    // installs the `Cloudflare` global instead.
    if (!util::Autogate::isEnabled(util::AutogateKey::TS_CLOUDFLARE_GLOBAL)) {
      JSG_LAZY_INSTANCE_PROPERTY(Cloudflare, getCloudflare);
    }

#ifdef WORKERD_FUZZILLI
    if (flags.getWorkerdExperimental()) {
      JSG_METHOD(fuzzilli);
    }
#endif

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
    // When isTypeScriptStreamsEnabled(), the per-isolate bootstrap
    // (src/per_isolate/webstreams/installer.ts) installs the TypeScript implementations of every
    // Web Streams global, so the C++ classes are not exposed here. Type generation forces the
    // flag off (see clearImplementationOnlyFlags() in api/rtti.c++), so the generated declarations
    // still come from these C++ classes.
    // TODO(soon): Since the goal is to remove the C++ implementation, we will eventually need
    // to replace the type generation with a fixed type definition.
    if (!isTypeScriptStreamsEnabled(flags)) {
      JSG_NESTED_TYPE(ReadableStreamDefaultReader);
      JSG_NESTED_TYPE(ReadableStreamBYOBReader);
      JSG_NESTED_TYPE(ReadableStream);
      JSG_NESTED_TYPE(WritableStream);
      JSG_NESTED_TYPE(WritableStreamDefaultWriter);
      JSG_NESTED_TYPE(TransformStream);
      JSG_NESTED_TYPE(ByteLengthQueuingStrategy);
      JSG_NESTED_TYPE(CountQueuingStrategy);
    }
    JSG_NESTED_TYPE(ErrorEvent);

    // Under expose_global_message_channel, the per-isolate bootstrap
    // (src/per_isolate/main-post.ts) defines MessageChannel and MessagePort, loaded on first use;
    // the TypeScript override below declares them.

    if (flags.getWebFileSystem()) {
      JSG_NESTED_TYPE(FileSystemHandle);
      JSG_NESTED_TYPE(FileSystemFileHandle);
      JSG_NESTED_TYPE(FileSystemDirectoryHandle);
      JSG_NESTED_TYPE(FileSystemWritableFileStream);
      JSG_NESTED_TYPE(StorageManager);
    }

    // The per-isolate bootstrap (src/per_isolate/main-post.ts) defines EventSource; the TypeScript
    // override below declares it.

    // The bootstrap installs the TypeScript controllers regardless of streams_enable_constructors.
    if (flags.getStreamsJavaScriptControllers() && !isTypeScriptStreamsEnabled(flags)) {
      JSG_NESTED_TYPE(ReadableStreamBYOBRequest);
      JSG_NESTED_TYPE(ReadableStreamDefaultController);
      JSG_NESTED_TYPE(ReadableByteStreamController);
      JSG_NESTED_TYPE(WritableStreamDefaultController);
      JSG_NESTED_TYPE(TransformStreamDefaultController);
    }

    if (flags.getNodeJsCompatV2()) {
      JSG_INSTANCE_PROPERTY(Buffer, getBuffer, setBuffer);
      JSG_INSTANCE_PROPERTY(process, getProcess, setProcess);
      // Under the TS_TIMERS autogate, src/per_isolate/main-post.ts installs the TypeScript ones.
      if (!util::Autogate::isEnabled(util::AutogateKey::TS_TIMERS)) {
        JSG_METHOD(setImmediate);
        JSG_METHOD(clearImmediate);
      }
    }

    if (!isTypeScriptStreamsEnabled(flags)) {
      JSG_NESTED_TYPE(CompressionStream);
      JSG_NESTED_TYPE(DecompressionStream);
      JSG_NESTED_TYPE(TextEncoderStream);
      JSG_NESTED_TYPE(TextDecoderStream);
    }

    JSG_NESTED_TYPE(Headers);
    JSG_NESTED_TYPE(Body);
    JSG_NESTED_TYPE(Request);
    JSG_NESTED_TYPE(Response);
    JSG_NESTED_TYPE(WebSocket);
    JSG_NESTED_TYPE(WebSocketPair);
    JSG_NESTED_TYPE(WebSocketRequestResponsePair);

    JSG_NESTED_TYPE(AbortController);
    JSG_NESTED_TYPE(AbortSignal);

    JSG_NESTED_TYPE(TextDecoder);
    JSG_NESTED_TYPE(TextEncoder);

    // Under the TS_NAVIGATOR autogate, the per-isolate bootstrap (src/per_isolate/main-post.ts)
    // installs the `navigator` global and the TypeScript Navigator instead.
    if (flags.getGlobalNavigator() && !util::Autogate::isEnabled(util::AutogateKey::TS_NAVIGATOR)) {
      JSG_LAZY_INSTANCE_PROPERTY(navigator, getNavigator);
      JSG_NESTED_TYPE(Navigator);
    }

    // Under the TS_URL autogate, the per-isolate bootstrap (src/per_isolate/main-post.ts)
    // installs the TypeScript URL and URLSearchParams instead.
    if (!util::Autogate::isEnabled(util::AutogateKey::TS_URL)) {
      if (flags.getSpecCompliantUrl()) {
        JSG_NESTED_TYPE_NAMED(url::URL, URL);
        JSG_NESTED_TYPE_NAMED(url::URLSearchParams, URLSearchParams);
      } else {
        JSG_NESTED_TYPE(URL);
        JSG_NESTED_TYPE(URLSearchParams);
      }
    }

    // Under the TS_URL_PATTERN autogate, the per-isolate bootstrap installs the TypeScript
    // URLPattern instead.
    if (!util::Autogate::isEnabled(util::AutogateKey::TS_URL_PATTERN)) {
      if (flags.getSpecCompliantUrlpattern()) {
        JSG_NESTED_TYPE_NAMED(urlpattern::URLPattern, URLPattern);
      } else {
        JSG_NESTED_TYPE(URLPattern);
      }
    }

    JSG_NESTED_TYPE(Blob);
    JSG_NESTED_TYPE(File);
    JSG_NESTED_TYPE(FormData);

    JSG_NESTED_TYPE(Crypto);
    JSG_NESTED_TYPE(SubtleCrypto);
    JSG_NESTED_TYPE(CryptoKey);

    JSG_NESTED_TYPE(CacheStorage);
    JSG_NESTED_TYPE(Cache);

    // Off-spec extensions.
    if (!isTypeScriptStreamsEnabled(flags)) {
      JSG_NESTED_TYPE(FixedLengthStream);
      JSG_NESTED_TYPE(IdentityTransformStream);
    }
    JSG_NESTED_TYPE(HTMLRewriter);

    // Performance API
    if (flags.getEnableGlobalPerformanceClasses() || flags.getEnableNodeJsPerfHooksModule()) {
      JSG_NESTED_TYPE(Performance);
      JSG_NESTED_TYPE(PerformanceEntry);
      JSG_NESTED_TYPE(PerformanceMark);
      JSG_NESTED_TYPE(PerformanceMeasure);
      JSG_NESTED_TYPE(PerformanceResourceTiming);
      JSG_NESTED_TYPE(PerformanceObserver);
      JSG_NESTED_TYPE(PerformanceObserverEntryList);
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

    // atob() and btoa() are declared in types/defines/atob-btoa.d.ts, and setTimeout(),
    // clearTimeout(), setInterval(), clearInterval() and queueMicrotask() in
    // types/defines/timers.d.ts. setImmediate() and clearImmediate(), which only nodejs_compat_v2
    // installs, are declared by its override, which a define cannot be. These hold whether or not
    // the methods are registered, which they are not under the TS_TIMERS autogate.
    //
    // V8 installs DOMException and QuotaExceededError, so no nested type declares them here; the
    // override declares them.
    //
    // The per-isolate bootstrap installs `self` and `origin` (src/per_isolate/main.ts) and, under
    // nodejs_compat_v2, `global` (src/per_isolate/main-post.ts), so the override declares them.
    // The two overrides differ only in `global`.
    if (flags.getNodeJsCompatV2()) {
      JSG_TS_OVERRIDE({
        btoa: never;
        atob: never;

        setTimeout: never;
        clearTimeout: never;
        setInterval: never;
        clearInterval: never;
        queueMicrotask: never;

        setImmediate(callback: (...args: any[]) => void, ...args: any[]): Immediate;
        clearImmediate(immediate: Immediate | null): void;

        fetch(input: RequestInfo | URL, init?: RequestInit<RequestInitCfProperties>): Promise<Response>;

        DOMException: typeof DOMException;
        QuotaExceededError: typeof QuotaExceededError;
        MessageChannel: typeof MessageChannel;
        MessagePort: typeof MessagePort;
        EventSource: typeof EventSource;

        readonly origin: string;
        self: ServiceWorkerGlobalScope;
        global: ServiceWorkerGlobalScope;
      });
    } else {
      JSG_TS_OVERRIDE({
        btoa: never;
        atob: never;

        setTimeout: never;
        clearTimeout: never;
        setInterval: never;
        clearInterval: never;
        queueMicrotask: never;

        fetch(input: RequestInfo | URL, init?: RequestInit<RequestInitCfProperties>): Promise<Response>;

        DOMException: typeof DOMException;
        QuotaExceededError: typeof QuotaExceededError;
        MessageChannel: typeof MessageChannel;
        MessagePort: typeof MessagePort;
        EventSource: typeof EventSource;

        readonly origin: string;
        self: ServiceWorkerGlobalScope;
      });
    }
  }

  TimeoutId::Generator timeoutIdGenerator;
  // The generator for all timeout IDs associated with this scope.

  void visitForMemoryInfo(jsg::MemoryTracker& tracker) const {
    tracker.trackField("unhandledRejections", unhandledRejections);
  }

 private:
  jsg::UnhandledRejectionHandler unhandledRejections;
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

#define EW_GLOBAL_SCOPE_ISOLATE_TYPES                                                              \
  api::WorkerGlobalScope, api::ServiceWorkerGlobalScope, api::ExecutionContext,                    \
      api::ExportedHandler, api::Navigator, api::NavigatorNative, api::AlarmInvocationInfo,        \
      api::Immediate, api::Cloudflare, api::CachePurgeError, api::CachePurgeResult,                \
      api::CachePurgeOptions, api::CacheContext, api::AccessContext
// The list of global-scope.h types that are added to worker.c++'s JSG_DECLARE_ISOLATE_TYPE
}  // namespace workerd::api
