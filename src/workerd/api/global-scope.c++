// Copyright (c) 2017-2022 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include "global-scope.h"

#include <workerd/api/cache.h>
#include <workerd/api/crypto/crypto.h>
#include <workerd/api/events.h>
#ifdef WORKERD_FUZZILLI
#include <workerd/api/fuzzilli.h>
#endif
#include <workerd/api/hibernatable-web-socket.h>
#include <workerd/api/http.h>
#include <workerd/api/js-event-target.h>
#include <workerd/api/navigator-bootstrap.h>
#include <workerd/api/per-isolate-bootstrap.h>
#include <workerd/api/restore.h>
#include <workerd/api/scheduled.h>
#include <workerd/api/sockets.h>
#include <workerd/api/system-streams.h>
#include <workerd/api/trace.h>
#include <workerd/api/tracing.h>
#include <workerd/api/util.h>
#include <workerd/api/worker-rpc.h>
#include <workerd/io/access-info.h>
#include <workerd/io/compatibility-date.h>
#include <workerd/io/features.h>
#include <workerd/io/io-context.h>
#include <workerd/io/tracer.h>
#include <workerd/jsg/async-context.h>
#include <workerd/jsg/ser.h>
#include <workerd/jsg/util.h>
#include <workerd/util/sentry.h>
#include <workerd/util/stream-utils.h>
#include <workerd/util/thread-scopes.h>
#include <workerd/util/uncaught-exception-source.h>
#include <workerd/util/use-perfetto-categories.h>

#include <v8-microtask-queue.h>

#include <kj/encoding.h>

namespace workerd::api {

namespace {

enum class NeuterReason { SENT_RESPONSE, THREW_EXCEPTION, CLIENT_DISCONNECTED };

kj::Exception makeNeuterException(NeuterReason reason) {
  switch (reason) {
    case NeuterReason::SENT_RESPONSE:
      return JSG_KJ_EXCEPTION(
          FAILED, TypeError, "Can't read from request stream after response has been sent.");
    case NeuterReason::THREW_EXCEPTION:
      return JSG_KJ_EXCEPTION(
          FAILED, TypeError, "Can't read from request stream after responding with an exception.");
    case NeuterReason::CLIENT_DISCONNECTED:
      return JSG_KJ_EXCEPTION(
          DISCONNECTED, TypeError, "Can't read from request stream because client disconnected.");
  }
  KJ_UNREACHABLE;
}

}  // namespace

void ExecutionContext::waitUntil(kj::Promise<void> promise) {
  IoContext::current().addWaitUntil(kj::mv(promise));
}

void ExecutionContext::passThroughOnException() {
  IoContext::current().setFailOpen();
}

jsg::Promise<jsg::Value> ExecutionContext::restore(jsg::Lock& js,
    jsg::JsObject params,
    const jsg::TypeHandler<jsg::Ref<JsRpcStub>>& rpcStubHandler) {
  return restoreCurrentEntrypoint(js, params, rpcStubHandler);
}

jsg::Optional<RustCacheContext> currentCacheContext(jsg::Lock& js) {
  if (!IoContext::hasCurrent()) return kj::none;
  return Worker::Isolate::from(js).getApi().getCtxCacheRustProperty(js);
}

jsg::Optional<RustCacheContext> ExecutionContext::getCache(jsg::Lock& js) {
  return currentCacheContext(js);
}

kj::Maybe<bool> CacheContextTag::isInstance(v8::Isolate* isolate, rust::jsg_cpp::Local value) {
  auto& js = jsg::Lock::from(isolate);
  return Worker::Isolate::from(js).getApi().isCtxCacheRustInstance(
      isolate, rust::jsg::local_from_ffi<v8::Value>(kj::mv(value)));
}

jsg::Promise<CachePurgeResult> CacheContext::purge(jsg::Lock& js,
    CachePurgeOptions options,
    const jsg::TypeHandler<CachePurgeOptions>& optionsHandler,
    const jsg::TypeHandler<CachePurgeResult>& resultHandler,
    const jsg::TypeHandler<jsg::Ref<JsRpcProperty>>& rpcPropHandler) {
  JSG_FAIL_REQUIRE(Error, "Cache purge is not available in this context.");
}

jsg::Promise<CachePurgeResult> CacheContext::invalidate(jsg::Lock& js,
    CachePurgeOptions options,
    const jsg::TypeHandler<CachePurgeOptions>& optionsHandler,
    const jsg::TypeHandler<CachePurgeResult>& resultHandler,
    const jsg::TypeHandler<jsg::Ref<JsRpcProperty>>& rpcPropHandler) {
  JSG_FAIL_REQUIRE(Error, "Cache invalidation is not available in this context.");
}

jsg::Ref<Tracing> ExecutionContext::getTracing(jsg::Lock& js) {
  // A new Tracing handle is allocated on first access only - `JSG_LAZY_INSTANCE_PROPERTY`
  // uses V8's SetLazyDataProperty, which caches the getter result on the instance after the
  // first call. So `ctx.tracing === ctx.tracing` and only one allocation per
  // ExecutionContext. Tracing itself is stateless (no fields); the per-request state lives
  // on IoContext::getCurrentUserTraceSpan(), which enterSpan consults at call time.
  return js.alloc<Tracing>();
}

kj::StringPtr AccessContext::getAud() {
  return info->getAudience();
}

kj::Maybe<jsg::Ref<AccessContext>> AccessContext::forRequest(
    jsg::Lock& js, kj::Maybe<IncomingRequestAccess> access) {
  return access.map([&js](IncomingRequestAccess& a) {
    auto& ioctx = IoContext::current();
    return js.alloc<AccessContext>(
        ioctx.addObject(kj::mv(a.info)), ioctx.addObject(kj::mv(a.channels)));
  });
}

namespace {

// The Access identity service, reached through the channels of the request an AccessContext
// belongs to, so that the IoChannelFactory identifies that request to it rather than the one
// current in the IoContext. Internal to ctx.access.getIdentity(), so never transferred.
//
// It calls startSubrequest() rather than wrapping getSubrequestChannel(): an embedder attaches
// the request's identity to the identity service channel in startSubrequest(), and needn't do so
// in a SubrequestChannel it hands out. It fills in `featureFlagsForFl` as IoContext does for a
// subrequest on a numbered channel.
class AccessIdentityChannel final: public IoChannelFactory::SubrequestChannel {
 public:
  AccessIdentityChannel(
      kj::Own<IoChannelFactory> channels, uint channel, kj::Maybe<kj::String> featureFlagsForFl)
      : channels(kj::mv(channels)),
        channel(channel),
        featureFlagsForFl(kj::mv(featureFlagsForFl)) {}

  kj::Own<WorkerInterface> startRequest(IoChannelFactory::SubrequestMetadata metadata) override {
    metadata.featureFlagsForFl = featureFlagsForFl.map([](kj::String& f) { return kj::str(f); });
    return channels->startSubrequest(channel, kj::mv(metadata));
  }

  void requireAllowsTransfer() override {
    JSG_FAIL_REQUIRE(Error, "The Access identity service cannot be transferred.");
  }

  kj::OneOf<kj::Array<byte>, kj::Promise<kj::Array<byte>>> getTokenMaybeSync(
      IoChannelFactory::ChannelTokenUsage usage) override {
    JSG_FAIL_REQUIRE(Error, "The Access identity service cannot be transferred.");
  }

 private:
  kj::Own<IoChannelFactory> channels;
  uint channel;
  kj::Maybe<kj::String> featureFlagsForFl;
};

}  // namespace

jsg::Promise<jsg::Value> AccessContext::getIdentity(
    jsg::Lock& js, const jsg::TypeHandler<jsg::Ref<JsRpcPromise>>& rpcPromiseHandler) {
  // Dispatch `getIdentity` JS-RPC on the Access binding worker's subrequest channel, through the
  // channels of this AccessContext's request, which add that request's identity as the binding's
  // props. Resolves to `undefined` when no identity service channel is configured.
  auto& context = IoContext::current();
  auto span = context.makeTraceSpan("access_get_identity"_kjc);

  KJ_IF_SOME(channel, info->getIdentityServiceChannel()) {
    span.setTag("access.has_identity_service"_kjc, true);
    auto identityService = context.addObject(kj::Own<IoChannelFactory::SubrequestChannel>(
        kj::refcounted<AccessIdentityChannel>(kj::addRef(*channels), channel,
            context.getWorker().getIsolate().getFeatureFlagsForFl().clone())));
    auto fetcher = newServiceStub(js,
        ServiceTarget(kj::mv(identityService), Fetcher::RequiresHostAndProtocol::NO, InHouse::YES));

    auto rpcPromise = fetcher.callRpcMethodInternal(js, "getIdentity"_kj, nullptr);

    // The RPC method returns a `JsRpcPromise` (custom thenable). Normalize it into a real promise
    // via a resolver so we're independent of the `unwrapCustomThenables` compat flag.
    auto paf = js.newPromiseAndResolver<jsg::Value>();
    paf.resolver.resolve(
        js, jsg::Value(js.v8Isolate, rpcPromiseHandler.wrap(js, kj::mv(rpcPromise))));
    return context.attachSpans(js, kj::mv(paf.promise), kj::mv(span));
  }

  span.setTag("access.has_identity_service"_kjc, false);
  return js.resolvedPromise(jsg::Value(js.v8Isolate, v8::Undefined(js.v8Isolate)));
}

ExecutionContext::ExecutionContext(jsg::Lock& js,
    jsg::JsValue exports,
    jsg::JsValue props,
    kj::Maybe<Worker::VersionInfo> versionInfo,
    kj::Maybe<IncomingRequestAccess> access)
    : exports(js, exports),
      props(js, props),
      version(versionToJs(js, kj::mv(versionInfo)).map([&js](jsg::JsValue v) {
        return jsg::JsRef<jsg::JsValue>(js, v);
      })),
      access(AccessContext::forRequest(js, kj::mv(access))) {}

jsg::Optional<jsg::Ref<AccessContext>> ExecutionContext::getAccess(jsg::Lock& js) {
  KJ_IF_SOME(a, access) {
    return a.addRef();
  }
  return kj::none;
}

kj::String ExecutionContext::mapVirtualHost(jsg::Lock& js, ServiceStub fetcher, uint16_t port) {
  // Set up override, or return existing magic hostname if override already exists.
  return fetcher.mapVirtualHost(js, port);
}

void ExecutionContext::abort(jsg::Lock& js, jsg::Optional<jsg::Value> reason) {
  KJ_IF_SOME(r, reason) {
    IoContext::current().abort(js.exceptionToKj(kj::mv(r)));
  } else {
    IoContext::current().abort(IoContext::abortWithoutReasonException());
  }

  js.terminateExecutionNow();
}

kj::Maybe<jsg::JsValue> ExecutionContext::versionToJs(
    jsg::Lock& js, kj::Maybe<Worker::VersionInfo> versionInfo) {
  auto featureFlags = FeatureFlags::get(js);
  if (!featureFlags.getEnableVersionApi()) return kj::none;
  return kj::mv(versionInfo).map([&js, &featureFlags](Worker::VersionInfo v) {
    return v.toJs(js,
        featureFlags.getEnableCtxVersionMetadata() ? PopulateVersionInfoMetadata::YES
                                                   : PopulateVersionInfoMetadata::NO);
  });
}

namespace exportedhandler {

ExecutionContext::ExecutionContext(jsg::Ref<api::ExecutionContext> ctx): impl(kj::mv(ctx)) {}
ExecutionContext::ExecutionContext(jsg::JsRef<jsg::JsObject> rust): impl(kj::mv(rust)) {}
ExecutionContext::ExecutionContext(ExecutionContext&& other) = default;
ExecutionContext& ExecutionContext::operator=(ExecutionContext&& other) = default;
ExecutionContext::~ExecutionContext() noexcept(false) = default;

ExecutionContext ExecutionContext::fromRust(jsg::Lock& js, jsg::JsObject wrapper) {
  return ExecutionContext(jsg::JsRef<jsg::JsObject>(js, wrapper));
}

kj::Maybe<ExecutionContext> ExecutionContext::tryUnwrapRust(
    jsg::Lock& js, v8::Local<v8::Value> handle) {
  // Like JSG's unwrapping of the C++ class, this accepts an object that inherits from the ctx,
  // such as `Object.create(ctx)`, which instrumentation libraries pass to a Workflow's constructor.
  auto& api = Worker::Isolate::from(js).getApi();
  auto isInstance = [&](v8::Isolate*, v8::Local<v8::Object> object) {
    return api.isRustExecutionContext(js, object);
  };
  return rust::jsg_cpp::findRustInstance(js.v8Isolate, handle, isInstance)
      .map([&](v8::Local<v8::Object> instance) { return fromRust(js, jsg::JsObject(instance)); });
}

ExecutionContext ExecutionContext::addRef(jsg::Lock& js) {
  KJ_SWITCH_ONEOF(impl) {
    KJ_CASE_ONEOF(cpp, jsg::Ref<api::ExecutionContext>) {
      return ExecutionContext(cpp.addRef());
    }
    KJ_CASE_ONEOF(rust, jsg::JsRef<jsg::JsObject>) {
      return ExecutionContext(rust.addRef(js));
    }
  }
  KJ_UNREACHABLE;
}

jsg::JsObject ExecutionContext::getHandle(jsg::Lock& js) {
  KJ_SWITCH_ONEOF(impl) {
    KJ_CASE_ONEOF(cpp, jsg::Ref<api::ExecutionContext>) {
      auto& handler = KJ_ASSERT_NONNULL(js.tryGetTypeHandler<jsg::Ref<api::ExecutionContext>>(),
          "ExecutionContext is missing from the isolate type list");
      return jsg::JsObject(handler.wrap(js, cpp.addRef()).As<v8::Object>());
    }
    KJ_CASE_ONEOF(rust, jsg::JsRef<jsg::JsObject>) {
      return rust.getHandle(js);
    }
  }
  KJ_UNREACHABLE;
}

void ExecutionContext::visitForGc(jsg::GcVisitor& visitor) {
  KJ_SWITCH_ONEOF(impl) {
    KJ_CASE_ONEOF(cpp, jsg::Ref<api::ExecutionContext>) {
      visitor.visit(cpp);
    }
    KJ_CASE_ONEOF(rust, jsg::JsRef<jsg::JsObject>) {
      visitor.visit(rust);
    }
  }
}

}  // namespace exportedhandler

namespace {
template <typename T>
jsg::LenientOptional<T> cloneFunction(jsg::Lock& js, jsg::LenientOptional<T>& function) {
  return function.map([&](T& a) { return a.addRef(js); });
}
}  // namespace

ExportedHandler ExportedHandler::clone(jsg::Lock& js) {
  return ExportedHandler{
    .fetch{cloneFunction(js, fetch)},
    .connect{cloneFunction(js, connect)},
    .tail{cloneFunction(js, tail)},
    .trace{cloneFunction(js, trace)},
    .tailStream{cloneFunction(js, tailStream)},
    .scheduled{cloneFunction(js, scheduled)},
    .alarm{cloneFunction(js, alarm)},
    .test{cloneFunction(js, test)},
    .webSocketMessage{cloneFunction(js, webSocketMessage)},
    .webSocketClose{cloneFunction(js, webSocketClose)},
    .webSocketError{cloneFunction(js, webSocketError)},
    .self{js.v8Isolate, self.getHandle(js.v8Isolate)},
    .env{env.addRef(js)},
    .ctx{getCtx(js)},
    .missingSuperclass = missingSuperclass,
  };
}

IsRetryableHandler ExportedHandler::isFetchRetryable(jsg::Lock& js) {
  KJ_IF_SOME(f, fetch) {
    KJ_IF_SOME(handle, f.tryGetHandle(js.v8Isolate)) {
      return IsRetryableHandler(jsg::JsObject(handle).hasPrivate(js, RETRYABLE_METHOD_PRIVATE_KEY));
    }
  }
  return IsRetryableHandler::NO;
}

ServiceWorkerGlobalScope::ServiceWorkerGlobalScope()
    // The handler only stores this callback, and runs it once V8 reports a rejected promise.
    // NOLINTNEXTLINE(workerd-ctor-initializer-this-capture)
    : unhandledRejections([this](jsg::Lock& js,
                              v8::PromiseRejectEvent event,
                              jsg::V8Ref<v8::Promise> promise,
                              jsg::Value value) {
        // If async context tracking is enabled, then we need to ensure that we enter the frame
        // associated with the promise before we invoke the unhandled rejection callback handling.
        JsEventTarget::from(js, *this).dispatch(
            js, JsEvent::createPromiseRejectionEvent(js, event, kj::mv(promise), kj::mv(value)));
      }) {}

void ServiceWorkerGlobalScope::clear(jsg::Lock& js) {
  // Under TS_EVENT_TARGET the listeners are state of the context's bootstrap, which goes with the
  // context and has already been cleaned up when it is disposed, and which a zygote's snapshot of
  // the context must keep.
  if (!util::Autogate::isEnabled(util::AutogateKey::TS_EVENT_TARGET)) {
    JsEventTarget::from(js, *this).removeAllListeners(js);
  }
  unhandledRejections.clear();
}

kj::Promise<void> ServiceWorkerGlobalScope::connect(kj::String host,
    kj::Maybe<kj::String> clientAddress,
    kj::Maybe<SocketTlsInfo> clientTls,
    const kj::HttpHeaders& headers,
    kj::AsyncIoStream& connection,
    kj::HttpService::ConnectResponse& response,
    kj::HttpConnectSettings settings,
    Worker::Lock& lock,
    kj::Maybe<ExportedHandler&> exportedHandler) {
  ExportedHandler& eh = JSG_REQUIRE_NONNULL(exportedHandler, Error,
      "Connect ingress is not currently supported with Service Workers syntax.");

  KJ_IF_SOME(handler, eh.connect) {
    // Has a connect handler!
    auto& ioContext = IoContext::current();
    jsg::Lock& js = lock;

    // A peer that asked for TLS from the start must not see the connection open before it is
    // secure. The handler can't run that handshake, so it accepts the connection itself once it
    // has made it secure further along. WorkerEntrypoint::connect() lets such a connection through
    // only when connect_handler_immediate_tls is enabled.
    kj::Maybe<kj::Rc<ConnectAcceptance>> acceptance;
    if (settings.useTls) {
      KJ_ASSERT(FeatureFlags::get(js).getConnectHandlerImmediateTls());
      acceptance = kj::rc<ConnectAcceptance>(response, ioContext.getHeaderTable());
    } else {
      response.accept(200, "OK", headers);
    }
    kj::ConstString unacceptedReason =
        "The connect() handler finished without accepting a connection that requested "
        "secureTransport 'on'. Call socket.accept() once the connection is secure."_kjc;
    // `response` goes away once this request is over, and the handler's socket can outlive it, so
    // the acceptance must give `response` up however the handler finishes: by returning or
    // throwing, synchronously or asynchronously, or by being canceled. Set up before anything below
    // can throw. On a normal return, it moves into the returned promise's attachments.
    auto abandonAcceptance = kj::defer(
        [acceptance = acceptance.map([](kj::Rc<ConnectAcceptance>& a) { return a.addRef(); }),
            reason = unacceptedReason.clone()]() mutable {
      KJ_IF_SOME(a, acceptance) {
        a->abandon(reason);
      }
    });

    // Using neuterable stream to manage lifetime of stream promises. We MUST neuter this when the
    // promise returned to the caller resolves because `connection` is owned by the caller and will
    // be destroyed when that happens, while the JS Socket can outlive us via ctx.waitUntil().
    auto ownConnection = newNeuterableIoStream(connection);
    auto deferredNeuter = kj::defer([ref = ownConnection.addRef()]() mutable {
      ref->neuter(makeNeuterException(NeuterReason::CLIENT_DISCONNECTED));
    });
    KJ_ON_SCOPE_FAILURE(ownConnection->neuter(makeNeuterException(NeuterReason::THREW_EXCEPTION)));

    // A peer that asked for TLS from the start shows up as secureTransport 'on', which tells the
    // handler to call accept() once it has made the connection secure. Otherwise, support startTls
    // if the transport that delivered this CONNECT offered a tlsStarter slot.
    auto tlsStarter = kj::heap<kj::TlsStarterCallback>();
    auto secureTransport = SecureTransportKind::OFF;
    if (settings.useTls) {
      secureTransport = SecureTransportKind::ON;
    } else KJ_IF_SOME(starter, settings.tlsStarter) {
      if (FeatureFlags::get(lock).getConnectHandlerStartTls()) {
        KJ_IF_SOME(s, starter) {
          // The transport can run a real handshake on this connection -- a TCP listener holding a
          // server-side TLS context, for instance. Take its callback over; only the application
          // knows the point in the protocol where the upgrade belongs.
          *tlsStarter = kj::mv(s);
          // The callback is ours now, so leave nothing behind for the peer to invoke.
          starter = kj::none;
          secureTransport = SecureTransportKind::STARTTLS;
        } else {
          // The slot is here but empty: the peer is another Socket on one of our internal
          // transports, waiting to hear when we upgrade and to tell us when it does.
          tlsStarter = setupInternalTlsRendezvous(starter).toOwn();
          secureTransport = SecureTransportKind::STARTTLS;
        }
      }
    }

    kj::Own<kj::AsyncIoStream> socketConnection = ownConnection.addRef().toOwn();
    KJ_IF_SOME(a, acceptance) {
      // Nothing crosses the connection until the handler accepts it. See whenAccepted().
      socketConnection = kj::newPromisedStream(a->whenAccepted().then(
          [connection = kj::mv(socketConnection)]() mutable { return kj::mv(connection); }));
    }

    // We set isDefaultFetchPort to false here – sockets.c++ sets it for ports 443 and 8080 to
    // provide a more descriptive error message for HTTP, but this is not relevant on the TCP server
    // side.
    // The handler is the server side of this connection: the peer half-closing means it has
    // finished sending, not that the reply is over, so the write side stays open until the handler
    // closes it or returns. If the handler relays the socket with proxyTo(), the connection stays
    // open after the handler returns, until the relay ends.
    // The handler is also the server side of any TLS upgrade, so there is no peer name to verify:
    // both starters set up above ignore the hostname they are given. `host` is passed as the
    // domain only because startTls() refuses to upgrade a socket that has none.
    jsg::Ref<Socket> jsSocket = setupSocket(js, kj::mv(socketConnection), kj::mv(clientAddress),
        kj::str(host), kj::mv(clientTls), SocketOptions{.allowHalfOpen = true}, kj::mv(tlsStarter),
        secureTransport, SocketProtocol::TCP, kj::str(host) /* domain */,
        false /* isDefaultFetchPort */, kj::none);
    // handleProxyStatus() is required to indicate that the socket was opened properly. Since the
    // connection is already open at this point, exception handling is not required. This holds
    // even while the connection waits for accept(): the handler needs its socket to make the
    // connection secure, and the peer's `opened` is what waits.
    jsSocket->handleProxyStatus(js, kj::Promise<kj::Maybe<kj::Exception>>(kj::none));
    KJ_IF_SOME(a, acceptance) {
      jsSocket->setAcceptance(ioContext.addObject(a.addRef()));
    }
    auto relay = kj::rc<ConnectHandlerRelay>();
    jsSocket->setHandlerRelay(ioContext.addObject(relay.addRef()));
    // However the handler finishes, its connection is neutered then, unless it started a relay.
    auto markFinished =
        kj::defer([relay = relay.addRef()]() mutable { relay->markHandlerFinished(); });

    kj::Maybe<SpanBuilder> span = ioContext.makeTraceSpan("connect_handler"_kjc);
    auto promise = handler(js, kj::mv(jsSocket), eh.env.addRef(js), eh.getCtx(js));
    auto result = ioContext.awaitJs(js, kj::mv(promise)).attach(kj::mv(span));
    KJ_IF_SOME(a, acceptance) {
      // A handler that returns normally without accepting is an error in the handler: throwing
      // fails the connection and reports it like any other exception the handler throws.
      result = result.then([a = a.addRef(), reason = kj::mv(unacceptedReason)]() mutable {
        JSG_REQUIRE(!a->abandon(reason), Error, reason);
      });
    }
    // A relay the handler started with proxyTo() keeps using the connection after the handler
    // has finished, so the connection is neutered only once the relay has ended too. The relay's
    // outcome is the sockets' `closed` to report, not the handler's request.
    result = result.then([relay = kj::mv(relay)]() mutable { return relay->whenEnded(); });
    return result.attach(kj::mv(abandonAcceptance), kj::mv(markFinished), kj::mv(deferredNeuter));
  }
  lock.logWarningOnce("Received a connect event but we lack a handler. "
                      "Did you remember to export a connect() function?");
  JSG_FAIL_REQUIRE(Error, "Handler does not export a connect() function.");
}

kj::Promise<void> ServiceWorkerGlobalScope::connectUdp(kj::String host,
    kj::Maybe<kj::String> clientAddress,
    DatagramChannel& channel,
    Worker::Lock& lock,
    kj::Maybe<ExportedHandler&> exportedHandler) {
  ExportedHandler& eh = JSG_REQUIRE_NONNULL(exportedHandler, Error,
      "Connect ingress is not currently supported with Service Workers syntax.");
  KJ_REQUIRE(isUdpIngressEnabled(FeatureFlags::get(lock)),
      "UDP ingress is disabled. Enable the udp_ingress compatibility flag.");

  KJ_IF_SOME(handler, eh.connect) {
    // Using a neuterable wrapper to manage lifetime, exactly like connect()'s NeuterableIoStream:
    // we MUST neuter this when the promise returned to the caller resolves, since `channel` is
    // only guaranteed valid for that long, while the JS Socket can outlive us via ctx.waitUntil().
    auto ownChannel = newNeuterableDatagramChannel(channel);
    auto deferredNeuter = kj::defer([ref = ownChannel.addRef()]() mutable {
      ref->neuter(makeNeuterException(NeuterReason::CLIENT_DISCONNECTED));
    });
    KJ_ON_SCOPE_FAILURE(ownChannel->neuter(makeNeuterException(NeuterReason::THREW_EXCEPTION)));

    auto& ioContext = IoContext::current();
    jsg::Lock& js = lock;

    jsg::Ref<Socket> jsSocket = setupDatagramSocket(js, ownChannel.addRef().toOwn(),
        kj::mv(clientAddress), kj::mv(host), kj::Maybe<kj::Exception>(kj::none));

    kj::Maybe<SpanBuilder> span = ioContext.makeTraceSpan("connect_handler"_kjc);
    auto promise = handler(js, kj::mv(jsSocket), eh.env.addRef(js), eh.getCtx(js));
    return ioContext.awaitJs(js, kj::mv(promise)).attach(kj::mv(span), kj::mv(deferredNeuter));
  }
  lock.logWarningOnce("Received a connect event but we lack a handler. "
                      "Did you remember to export a connect() function?");
  JSG_FAIL_REQUIRE(Error, "Handler does not export a connect() function.");
}

kj::Promise<DeferredProxy<void>> ServiceWorkerGlobalScope::request(kj::HttpMethod method,
    kj::StringPtr url,
    const kj::HttpHeaders& headers,
    kj::AsyncInputStream& requestBody,
    kj::HttpService::Response& response,
    kj::Maybe<kj::StringPtr> cfBlobJson,
    Worker::Lock& lock,
    kj::Maybe<ExportedHandler&> exportedHandler,
    kj::Maybe<JsAbortSignal> abortSignal) {
  TRACE_EVENT("workerd", "ServiceWorkerGlobalScope::request()");
  // To construct a ReadableStream object, we're supposed to pass in an Own<AsyncInputStream>, so
  // that it can drop the reference whenever it gets GC'ed. But in this case the stream's lifetime
  // is not under our control -- it's attached to the request. So, we wrap it in a
  // NeuterableInputStream which allows us to disconnect the stream before it becomes invalid.
  auto ownRequestBody = newNeuterableInputStream(requestBody);
  auto deferredNeuter = kj::defer([ownRequestBody = kj::addRef(*ownRequestBody)]() mutable {
    // Make sure to cancel the request body stream since the native stream is no longer valid once
    // the returned promise completes. Note that the KJ HTTP library deals with the fact that we
    // haven't consumed the entire request body. After a normal response the stream is already
    // neutered, so skip building an exception that would be discarded.
    if (!ownRequestBody->isNeutered()) {
      ownRequestBody->neuter(makeNeuterException(NeuterReason::CLIENT_DISCONNECTED));
    }
  });
  KJ_ON_SCOPE_FAILURE(ownRequestBody->neuter(makeNeuterException(NeuterReason::THREW_EXCEPTION)));

  auto& ioContext = IoContext::current();
  jsg::Lock& js = lock;

  CfProperty cf(cfBlobJson);

  // We only create the body stream if there is a body to read.
  kj::Maybe<JsReadableStream> maybeJsStream = kj::none;

  // If the request has "no body", we want `request.body` to be null. But, this is not the same
  // thing as the request having a body that happens to be empty. Unfortunately, KJ HTTP gives us
  // a zero-length AsyncInputStream either way, so we can't just check the stream length.
  //
  // The HTTP spec says: "The presence of a message body in a request is signaled by a
  // Content-Length or Transfer-Encoding header field." RFC 7230, section 3.3.
  // https://tools.ietf.org/html/rfc7230#section-3.3
  //
  // But, the request was not necessarily received over HTTP! It could be from another worker in
  // a pipeline, or it could have been received over RPC. In either case, the headers don't
  // necessarily mean anything; the calling worker can fill them in however it wants.
  //
  // So, we decide if the body is null if both headers are missing AND the stream is known to have
  // zero length. And on the sending end (fetchImpl() in http.c++), if we're sending a request with
  // a non-null body that is known to be empty, we explicitly set Content-Length: 0. This should
  // mean that in all worker-to-worker interactions, if the sender provided a non-null body, the
  // receiver will receive a non-null body, independent of anything else.
  //
  // TODO(cleanup): Should KJ HTTP interfaces explicitly communicate the difference between a
  //   missing body and an empty one?
  kj::Maybe<Body::ExtractedBody> body;
  if (headers.get(kj::HttpHeaderId::CONTENT_LENGTH) != kj::none ||
      headers.get(kj::HttpHeaderId::TRANSFER_ENCODING) != kj::none ||
      requestBody.tryGetLength().orDefault(1) > 0) {
    // We do not automatically decode gzipped request bodies because the fetch() standard doesn't
    // specify any automatic encoding of requests. https://github.com/whatwg/fetch/issues/589
    auto b = newSystemStream(kj::addRef(*ownRequestBody), StreamEncoding::IDENTITY);
    auto jsStream = JsReadableStream::create(js, ioContext, kj::mv(b));
    body = Body::ExtractedBody(js, jsStream.addRef(js));
    maybeJsStream = kj::mv(jsStream);
  }

  auto jsHeaders = js.alloc<Headers>(js, headers, Headers::Guard::REQUEST);

  // If the request doesn't specify "Content-Length" or "Transfer-Encoding", set "Content-Length"
  // to the body length if it's known. This ensures handlers for worker-to-worker requests can
  // access known body lengths if they're set, without buffering bodies.
  if (body != kj::none && !jsHeaders->hasCommon(capnp::CommonHeaderName::CONTENT_LENGTH) &&
      !jsHeaders->hasCommon(capnp::CommonHeaderName::TRANSFER_ENCODING)) {
    KJ_IF_SOME(l, requestBody.tryGetLength()) {
      jsHeaders->setCommon(capnp::CommonHeaderName::CONTENT_LENGTH, kj::str(l));
    } else {
      jsHeaders->setCommon(capnp::CommonHeaderName::TRANSFER_ENCODING, kj::str("chunked"));
    }
  }

  if (defaultFetcher == kj::none) {
    // The default fetcher can be shared across requests since it does not persist any
    // request-specific state. We can create one lazily here for the first request
    // handled by this global scope and avoid the extra allocations on subsequence requests.
    // We could also consider creating it lazily when first accessed, but Fetcher is very
    // lightweight so this seems sufficient for now.
    defaultFetcher = newServiceStub(
        js, ServiceTarget(IoContext::NEXT_CLIENT_CHANNEL, Fetcher::RequiresHostAndProtocol::YES));
  }

  auto jsRequest = js.alloc<Request>(js, method, url, Request::Redirect::MANUAL, kj::mv(jsHeaders),
      KJ_ASSERT_NONNULL(defaultFetcher).addRef(),
      /* signal */ kj::mv(abortSignal), kj::mv(cf), kj::mv(body),
      /* thisSignal */ kj::none, Request::CacheMode::NONE);

  // signal vs thisSignal
  // --------------------
  // The fetch spec definition of Request has a distinction between the
  // "signal" (which is an optional AbortSignal passed in with the options), and "this' signal",
  // which is an AbortSignal that is always available via the request.signal accessor.
  //
  // redirect
  // --------
  // I set the redirect mode to manual here, so that by default scripts that just pass requests
  // through to a fetch() call will behave the same as scripts which don't call .respondWith(): if
  // the request results in a redirect, the visitor will see that redirect.

  auto event = js.alloc<FetchEvent>(kj::mv(jsRequest));

  uint tasksBefore = ioContext.taskCount();

  // We'll drop our span once the promise (fetch handler result) resolves.
  kj::Maybe<SpanBuilder> span = ioContext.makeTraceSpan("fetch_handler"_kjc);
  bool useDefaultHandling;
  KJ_IF_SOME(h, exportedHandler) {
    KJ_IF_SOME(f, h.fetch) {
      auto promise = f(lock, event->getRequest(), h.env.addRef(js), h.getCtx(js));
      event->respondWith(lock, kj::mv(promise));
      useDefaultHandling = false;
    } else {
      // In modules mode we don't have a concept of "default handling".
      lock.logWarningOnce("Received a FetchEvent but we lack a handler for FetchEvents. "
                          "Did you remember to export a fetch() function?");
      JSG_FAIL_REQUIRE(Error, "Handler does not export a fetch() function.");
    }
  } else {
    // Fire off the handlers.
    useDefaultHandling = JsEventTarget::from(lock, *this).dispatch(lock, event.addRef()).result;
  }

  if (useDefaultHandling) {
    // No one called respondWith() or preventDefault(). Go directly to subrequest.

    if (ioContext.taskCount() > tasksBefore) {
      lock.logWarning(
          "FetchEvent handler did not call respondWith() before returning, but initiated some "
          "asynchronous task. That task will be canceled and default handling will occur -- the "
          "request will be sent unmodified to your origin. Remember that you must call "
          "respondWith() *before* the event handler returns, if you don't want default handling. "
          "You cannot call it asynchronously later on. If you need to wait for I/O (e.g. a "
          "subrequest) before generating a Response, then call respondWith() with a Promise (for "
          "the eventual Response) as the argument.");
    }

    KJ_IF_SOME(jsStream, maybeJsStream) {
      if (jsStream.isDisturbed(js)) {
        lock.logUncaughtException(
            "Script consumed request body but didn't call respondWith(). Can't forward request.");
        return addNoopDeferredProxy(
            response.sendError(500, "Internal Server Error", ioContext.getHeaderTable()));
      }
      maybeJsStream = kj::none;  // Release our reference; we don't need it anymore.
    }

    auto client = ioContext.getHttpClient(
        IoContext::NEXT_CLIENT_CHANNEL, false, cfBlobJson.clone(), "fetch_default"_kjc);
    auto adapter = kj::newHttpService(*client);
    auto promise = adapter->request(method, url, headers, requestBody, response);
    // Default handling doesn't rely on the IoContext at all so we can return it as a
    // deferred proxy task.
    return DeferredProxy<void>{promise.attach(kj::mv(adapter), kj::mv(client))};
  } else KJ_IF_SOME(promise, event->getResponsePromise(lock)) {
    maybeJsStream = kj::none;  // Release reference to request body stream. We don't need it.
    auto body2 = kj::addRef(*ownRequestBody);

    // The response is sent from within awaitJs()'s own continuation so that the promise returned
    // by send(), which owns the response body stream or the accepted WebSocket, is handed to the
    // KJ promise chain in the same microtask that created it. See awaitJs() for why. awaitJs()
    // also skips the continuation if this request was canceled, such as when the client
    // disconnected, in which case `response` would be a dangling reference.
    return ioContext
        .awaitJs(lock, kj::mv(promise),
            [&response, allowWebSocket = headers.isWebSocket(), &headers, span = kj::mv(span)](
                jsg::Lock& js,
                jsg::Ref<Response> innerResponse) mutable -> kj::Promise<DeferredProxy<void>> {
      JSG_REQUIRE(innerResponse->getType() != "error"_kj, TypeError,
          "Return value from serve handler must not be an error response (like Response.error())");

      // Drop our fetch_handler span now that the promise has resolved.
      span = kj::none;
      return innerResponse->send(js, response, {.allowWebSocket = allowWebSocket}, headers);
    })
        .then(
            [ownRequestBody = kj::mv(ownRequestBody), deferredNeuter = kj::mv(deferredNeuter)](
                DeferredProxy<void> deferredProxy) mutable {
      // In the case of bidirectional streaming, the request body stream needs to remain valid
      // while proxying the response. So, arrange for neutering to happen only after the proxy
      // task finishes.
      deferredProxy.proxyTask = deferredProxy.proxyTask
                                    .then([body = kj::addRef(*ownRequestBody)]() mutable {
        body->neuter(makeNeuterException(NeuterReason::SENT_RESPONSE));
      }, [body = kj::addRef(*ownRequestBody)](kj::Exception&& e) mutable {
        body->neuter(makeNeuterException(NeuterReason::THREW_EXCEPTION));
        kj::throwException(kj::mv(e));
      }).attach(kj::mv(deferredNeuter));

      return deferredProxy;
    },
            [body = kj::mv(body2)](kj::Exception&& e) mutable -> DeferredProxy<void> {
      // HACK: We depend on the fact that the success-case lambda above hasn't been destroyed yet
      //   so `deferredNeuter` hasn't been destroyed yet.
      body->neuter(makeNeuterException(NeuterReason::THREW_EXCEPTION));
      kj::throwException(kj::mv(e));
    });
  } else {
    // The service worker API says that if default handling is prevented and respondWith() wasn't
    // called, the request should result in "a network error".
    return KJ_EXCEPTION(DISCONNECTED, "preventDefault() called but respondWith() not called");
  }
}

void ServiceWorkerGlobalScope::sendTraces(kj::ArrayPtr<kj::Own<Trace>> traces,
    Worker::Lock& lock,
    kj::Maybe<ExportedHandler&> exportedHandler) {
  auto isolate = lock.getIsolate();
  jsg::Lock& js = lock;

  KJ_IF_SOME(h, exportedHandler) {
    KJ_IF_SOME(f, h.tail) {
      auto tailEvent = js.alloc<TailEvent>(lock, "tail"_kjc, traces);
      auto promise = f(lock, tailEvent->getEvents(), h.env.addRef(isolate), h.getCtx(js));
      tailEvent->waitUntil(kj::mv(promise));
    } else KJ_IF_SOME(f, h.trace) {
      auto traceEvent = js.alloc<TailEvent>(lock, "trace"_kjc, traces);
      auto promise = f(lock, traceEvent->getEvents(), h.env.addRef(isolate), h.getCtx(js));
      traceEvent->waitUntil(kj::mv(promise));
    } else {
      lock.logWarningOnce("Attempted to send events but we lack a handler, "
                          "did you remember to export a tail() function?");
      JSG_FAIL_REQUIRE(Error, "Handler does not export a tail() function.");
    }
  } else {
    // Fire off the handlers.
    // We only create both events here.
    auto tailEvent = js.alloc<TailEvent>(lock, "tail"_kjc, traces);
    auto traceEvent = js.alloc<TailEvent>(lock, "trace"_kjc, traces);
    auto target = JsEventTarget::from(lock, *this);
    target.dispatch(lock, tailEvent.addRef());
    target.dispatch(lock, traceEvent.addRef());

    // We assume no action is necessary for "default" trace handling.
  }
}

void ServiceWorkerGlobalScope::startScheduled(kj::Date scheduledTime,
    kj::StringPtr cron,
    Worker::Lock& lock,
    kj::Maybe<ExportedHandler&> exportedHandler) {
  auto& context = IoContext::current();
  jsg::Lock& js = lock;

  double eventTime = (scheduledTime - kj::UNIX_EPOCH) / kj::MILLISECONDS;

  auto event = js.alloc<ScheduledEvent>(eventTime, cron);

  auto isolate = lock.getIsolate();

  KJ_IF_SOME(h, exportedHandler) {
    KJ_IF_SOME(f, h.scheduled) {
      auto promise = f(
          lock, js.alloc<ScheduledController>(event.addRef()), h.env.addRef(isolate), h.getCtx(js))
                         .then([weakContext = context.getWeakRef()]() {
        auto& context = KJ_REQUIRE_NONNULL(
            weakContext->tryGet(), "IoContext destroyed before handler completed");
        KJ_IF_SOME(t, context.getWorkerTracer()) {
          t.setReturn(context.now());
        }
      });
      event->waitUntil(kj::mv(promise));
    } else {
      lock.logWarningOnce(
          "Received a ScheduledEvent but we lack a handler for ScheduledEvents "
          "(a.k.a. Cron Triggers). Did you remember to export a scheduled() function?");
      context.setNoRetryScheduled();
      JSG_FAIL_REQUIRE(Error, "Handler does not export a scheduled() function");
    }
  } else {
    // Fire off the handlers after confirming there is at least one.
    auto target = JsEventTarget::from(lock, *this);
    if (target.getListenerCount(lock, "scheduled"_kj) == 0) {
      lock.logWarningOnce(
          "Received a ScheduledEvent but we lack an event listener for scheduled events "
          "(a.k.a. Cron Triggers). Did you remember to call addEventListener(\"scheduled\", ...)?");
      context.setNoRetryScheduled();
      JSG_FAIL_REQUIRE(Error, "No event listener registered for scheduled events.");
    }
    target.dispatch(lock, event.addRef());
  }
}

namespace {
// Returns true if an alarm failure should count against the user's retry limit.
// A failure is user-generated if any of:
//   - The exception was explicitly tagged with EXCEPTION_IS_USER_ERROR at construction time
//     (e.g. state.abort(), exceededCpu, exceededMemory, exceededWallTime, overload queue).
//   - The exception originated from user code throwing inside blockConcurrencyWhile, which
//     breaks the input gate as a secondary side-effect.
//   - The exception is a plain jsg.* error without broken.* or jsg-internal.* prefixes,
//     meaning the user's handler threw directly.
bool isAlarmFailureUserError(kj::StringPtr description, bool hasUserErrorDetail) {
  if (hasUserErrorDetail) return true;
  if (jsg::isExceptionFromInputGateBroken(description)) return true;
  auto tunneled = jsg::tunneledErrorType(description);
  return tunneled.isJsgError && !tunneled.isInternal && !tunneled.isDurableObjectReset;
}

struct AlarmExceptionInfo {
  bool isAbort;
  bool retry;
};

AlarmExceptionInfo inspectAlarmException(const kj::Exception& exception, IoContext& context) {
  // `exception` is the immediate promise rejection, which may differ from the original context
  // abort reason after V8 termination or an output-gate failure. Details may survive on only one
  // of these exceptions, so inspect both.
  AlarmExceptionInfo result{
    .isAbort = exception.getDetail(jsg::EXCEPTION_DURABLE_OBJECT_ABORT) != kj::none,
    .retry = exception.getDetail(jsg::EXCEPTION_DURABLE_OBJECT_ABORT_NO_RETRY) == kj::none,
  };
  KJ_IF_SOME(abortReason, context.getAbortReason()) {
    result.isAbort =
        result.isAbort || abortReason.getDetail(jsg::EXCEPTION_DURABLE_OBJECT_ABORT) != kj::none;
    result.retry = result.retry &&
        abortReason.getDetail(jsg::EXCEPTION_DURABLE_OBJECT_ABORT_NO_RETRY) == kj::none;
  }
  return result;
}
}  // namespace

kj::Promise<WorkerInterface::AlarmResult> ServiceWorkerGlobalScope::runAlarm(kj::Date scheduledTime,
    kj::Duration timeout,
    uint32_t retryCount,
    IoContext_IncomingRequest& incomingRequest,
    Worker::Lock& lock,
    kj::Maybe<ExportedHandler&> exportedHandler) {

  auto& context = IoContext::current();
  auto& actor = KJ_ASSERT_NONNULL(context.getActor());
  auto& persistent = KJ_ASSERT_NONNULL(actor.getPersistent());

  kj::String actorId;
  KJ_SWITCH_ONEOF(actor.getId()) {
    KJ_CASE_ONEOF(f, kj::Own<ActorIdFactory::ActorId>) {
      actorId = f->toString();
    }
    KJ_CASE_ONEOF(s, kj::String) {
      actorId = kj::str(s);
    }
  }

  auto currentTime = context.now();
  KJ_SWITCH_ONEOF(persistent.armAlarmHandler(
                      scheduledTime, context.getCurrentTraceSpan(), currentTime, false, actorId)) {
    KJ_CASE_ONEOF(armResult, ActorCacheInterface::RunAlarmHandler) {
      auto& handler = KJ_REQUIRE_NONNULL(exportedHandler);
      if (handler.alarm == kj::none) {

        lock.logWarningOnce("Attempted to run a scheduled alarm without a handler, "
                            "did you remember to export an alarm() function?");
        return WorkerInterface::AlarmResult{
          .retry = false, .outcome = EventOutcome::SCRIPT_NOT_FOUND};
      }

      return context
          .run([exportedHandler, timeout, retryCount, scheduledTime,
                   weakRequest = incomingRequest.addWeak(),
                   maybeAsyncContext = jsg::AsyncContextFrame::currentRef(lock)](Worker::Lock& lock,
                   IoContext& context) mutable -> kj::Promise<WorkerInterface::AlarmResult> {
        jsg::AsyncContextFrame::Scope asyncScope(lock, maybeAsyncContext);
        // We want to limit alarm handler walltime to 15 minutes at most. If the timeout promise
        // completes we want to cancel the alarm handler. If the alarm handler promise completes
        // first timeout will be canceled.
        jsg::Lock& js = lock;
        auto timeoutPromise = context.afterLimitTimeout(timeout).then(
            [weakContext = context.getWeakRef(),
                weakRequest]() -> kj::Promise<WorkerInterface::AlarmResult> {
          auto& context = KJ_REQUIRE_NONNULL(
              weakContext->tryGet(), "IoContext destroyed before alarm timeout fired");
          // We don't want to delete the alarm since we have not successfully completed the alarm
          // execution.
          auto& actor = KJ_ASSERT_NONNULL(context.getActor());
          auto& persistent = KJ_ASSERT_NONNULL(actor.getPersistent());
          persistent.cancelDeferredAlarmDeletion();

          LOG_NOSENTRY(WARNING, "Alarm exceeded its allowed execution time");
          // Report alarm handler failure and log it.
          auto e = KJ_EXCEPTION(OVERLOADED,
              "broken.dropped; worker_do_not_log; jsg.Error: Alarm exceeded its allowed execution time");
          e.setDetail(jsg::EXCEPTION_IS_USER_ERROR, kj::heapArray<kj::byte>(0));
          e.setDetail(WALL_TIME_LIMIT_DETAIL_ID, kj::heapArray<kj::byte>(0));
          KJ_REQUIRE_NONNULL(
              weakRequest.tryGet(), "IncomingRequest destroyed before alarm timeout fired")
              .getMetrics()
              .reportFailure(e);

          // We don't want the handler to keep running after timeout.
          context.abort(kj::mv(e));
          // We want timed out alarms to be treated as user errors. As such, we'll mark them as
          // retriable, and we'll count the retries against the alarm retries limit. This will ensure
          // that the handler will attempt to run for a number of times before giving up and deleting
          // the alarm.
          return WorkerInterface::AlarmResult{.retry = true,
            .retryCountsAgainstLimit = true,
            .outcome = EventOutcome::EXCEEDED_WALL_TIME};
        });

        auto& alarm = KJ_ASSERT_NONNULL(KJ_ASSERT_NONNULL(exportedHandler).alarm);
        return alarm(lock, js.alloc<AlarmInvocationInfo>(scheduledTime, retryCount))
            .then([]() -> kj::Promise<WorkerInterface::AlarmResult> {
          return WorkerInterface::AlarmResult{.retry = false, .outcome = EventOutcome::OK};
        }).exclusiveJoin(kj::mv(timeoutPromise));
      })
          .catch_(
              [weakContext = context.getWeakRef(), weakRequest = incomingRequest.addWeak(),
                  deferredDelete = kj::mv(armResult.deferredDelete)](kj::Exception&& e) mutable {
        auto& context = KJ_REQUIRE_NONNULL(
            weakContext->tryGet(), "IoContext destroyed before alarm failure was handled");
        auto& actor = KJ_ASSERT_NONNULL(context.getActor());
        auto& persistent = KJ_ASSERT_NONNULL(actor.getPersistent());
        persistent.cancelDeferredAlarmDeletion();

        auto& incomingRequest = KJ_REQUIRE_NONNULL(
            weakRequest.tryGet(), "IncomingRequest destroyed before alarm failure was handled");
        incomingRequest.getMetrics().reportFailure(e);

        auto description = kj::str(e.getDescription());  // because e is moved before this is used
        auto log = !jsg::isTunneledException(description) && !jsg::isDoNotLogException(description);
        auto isUserError = e.getDetail(jsg::EXCEPTION_IS_USER_ERROR) != kj::none;
        auto alarmException = inspectAlarmException(e, context);

        // This will include the error in inspector/tracers and log to syslog if internal.
        context.logUncaughtExceptionAsync(
            UncaughtExceptionSource::ALARM_HANDLER, kj::mv(e), incomingRequest);

        auto limitsExceeded = context.getLimitEnforcer().getLimitsExceeded();
        EventOutcome outcome = EventOutcome::ABORTED;
        if (!alarmException.isAbort) {
          outcome = EventOutcome::EXCEPTION;
          KJ_IF_SOME(status, limitsExceeded) {
            outcome = status;
          }
        }

        kj::String actorId;
        KJ_SWITCH_ONEOF(actor.getId()) {
          KJ_CASE_ONEOF(f, kj::Own<ActorIdFactory::ActorId>) {
            actorId = f->toString();
          }
          KJ_CASE_ONEOF(s, kj::String) {
            actorId = kj::str(s);
          }
        }

        auto isUserGeneratedError = isAlarmFailureUserError(description, isUserError);
        auto shouldRetryCountsAgainstLimits = alarmRetryCountsAgainstLimit({
          .outputGateBroken = context.isOutputGateBroken(),
          .isUserError = isUserGeneratedError,
          .resourceLimitExceeded = limitsExceeded != kj::none,
        });

        // We want to alert if we aren't going to count this alarm retry against limits, since an
        // uncounted broken-output-gate failure can retry forever. Skip logging when the retry IS
        // counted: a user-generated error, or a resource-limit breach that broke the gate (e.g.
        // SQLITE_INTERRUPT from the CPU limiter), is expected behaviour.
        if (!shouldRetryCountsAgainstLimits && log && context.isOutputGateBroken()) {
          LOG_NOSENTRY(ERROR, "output lock broke during alarm execution", actorId, description);
        } else if (!shouldRetryCountsAgainstLimits && context.isOutputGateBroken()) {
          // Tunneled or do-not-log non-user error with a broken output gate. Log for diagnostics
          // so we can investigate stuck alarms.
          LOG_NOSENTRY(ERROR,
              "output lock broke during alarm execution without an interesting error description",
              actorId, description, shouldRetryCountsAgainstLimits);
        }
        return WorkerInterface::AlarmResult{.retry = alarmException.retry,
          .retryCountsAgainstLimit = shouldRetryCountsAgainstLimits,
          .outcome = outcome,
          .errorDescription = kj::str(description)};
      })
          .then([weakContext = context.getWeakRef(), weakRequest = incomingRequest.addWeak()](
                    WorkerInterface::AlarmResult result)
                    -> kj::Promise<WorkerInterface::AlarmResult> {
        auto& context = KJ_REQUIRE_NONNULL(
            weakContext->tryGet(), "IoContext destroyed before alarm output locks were awaited");
        return context.waitForOutputLocks().then([result = kj::mv(result)]() mutable {
          return kj::mv(result);
        }, [weakContext = context.getWeakRef(), weakRequest](kj::Exception&& e) {
          auto& context = KJ_REQUIRE_NONNULL(
              weakContext->tryGet(), "IoContext destroyed before alarm output lock failure");
          auto& actor = KJ_ASSERT_NONNULL(context.getActor());
          kj::String actorId;
          KJ_SWITCH_ONEOF(actor.getId()) {
            KJ_CASE_ONEOF(f, kj::Own<ActorIdFactory::ActorId>) {
              actorId = f->toString();
            }
            KJ_CASE_ONEOF(s, kj::String) {
              actorId = kj::str(s);
            }
          }
          KJ_REQUIRE_NONNULL(
              weakRequest.tryGet(), "IncomingRequest destroyed before alarm output lock failure")
              .getMetrics()
              .reportFailure(e);
          auto isUserGeneratedError = isAlarmFailureUserError(
              e.getDescription(), e.getDetail(jsg::EXCEPTION_IS_USER_ERROR) != kj::none);
          auto shouldRetryCountsAgainstLimits = alarmRetryCountsAgainstLimit({
            // This continuation only runs when waitForOutputLocks() failed, i.e. the output gate
            // is broken.
            .outputGateBroken = true,
            .isUserError = isUserGeneratedError,
            .resourceLimitExceeded = context.getLimitEnforcer().getLimitsExceeded() != kj::none,
          });
          if (auto desc = e.getDescription();
              !jsg::isTunneledException(desc) && !jsg::isDoNotLogException(desc)) {
            if (!shouldRetryCountsAgainstLimits) {
              if (isInterestingException(e)) {
                LOG_EXCEPTION("alarmOutputLock"_kj, e);
              } else {
                LOG_NOSENTRY(ERROR, "output lock broke after executing alarm", actorId, e);
              }
            }
          } else if (!shouldRetryCountsAgainstLimits) {
            // Tunneled or do-not-log exception that is neither a user error nor a resource-limit
            // breach, so it is not counted against the retry limit.
            LOG_NOSENTRY(ERROR,
                "output lock broke after executing alarm with tunneled non-user error", actorId,
                e.getDescription());
          }
          auto alarmException = inspectAlarmException(e, context);
          return WorkerInterface::AlarmResult{.retry = alarmException.retry,
            .retryCountsAgainstLimit = shouldRetryCountsAgainstLimits,
            .outcome = alarmException.isAbort ? EventOutcome::ABORTED : EventOutcome::EXCEPTION,
            .errorDescription = kj::str(e.getDescription())};
        });
      });
    }
    KJ_CASE_ONEOF(armResult, ActorCacheInterface::CancelAlarmHandler) {
      return armResult.waitBeforeCancel.then([]() {
        return WorkerInterface::AlarmResult{.retry = false, .outcome = EventOutcome::CANCELED};
      });
    }
  }
  KJ_UNREACHABLE;
}

v8::Local<v8::Function> ServiceWorkerGlobalScope::getTestHandler(
    jsg::Lock& js, kj::Maybe<ExportedHandler&> exportedHandler) {
  // TODO(someday): For Service Workers syntax, do we want addEventListener("test")? Not supporting
  //   it for now.
  ExportedHandler& eh = JSG_REQUIRE_NONNULL(
      exportedHandler, Error, "Tests are not currently supported with Service Workers syntax.");

  auto& testHandler =
      JSG_REQUIRE_NONNULL(eh.test, Error, "Entrypoint does not export a test() function.");

  return testHandler.getHandle(js);
}

// This promise is used to set the timeout for hibernatable websocket events. It's expected to be
// dropped in most cases, as long as the hibernatable websocket event promise completes before it.
kj::Promise<void> ServiceWorkerGlobalScope::eventTimeoutPromise(uint32_t timeoutMs) {
  auto& actor = KJ_ASSERT_NONNULL(IoContext::current().getActor());
  co_await IoContext::current().afterLimitTimeout(timeoutMs * kj::MILLISECONDS);
  // This is the ActorFlushReason for eviction in Cloudflare's internal implementation.
  auto evictionCode = 2;
  auto e = KJ_EXCEPTION(DISCONNECTED,
      "broken.dropped; jsg.Error: Actor exceeded event execution time and was disconnected.");
  e.setDetail(jsg::EXCEPTION_IS_USER_ERROR, kj::heapArray<kj::byte>(0));
  actor.shutdown(evictionCode, kj::mv(e));
}

kj::Promise<void> ServiceWorkerGlobalScope::setHibernatableEventTimeout(
    kj::Promise<void> event, kj::Maybe<uint32_t> eventTimeoutMs) {
  // If we have a maximum event duration timeout set, we should prevent the actor from running
  // for more than the user selected duration.
  auto timeoutMs = eventTimeoutMs.orDefault(static_cast<uint32_t>(0));
  if (timeoutMs > 0) {
    return event.exclusiveJoin(eventTimeoutPromise(timeoutMs));
  }
  return event;
}

// TODO(cleanup): the hibernatable websocket handler functions here are largely identical – consider
// folding them.
//
// Note: The hibernatable WebSocket message path passes kj::OneOf<kj::String, kj::Array<byte>>
// directly to the webSocketMessage() handler, so binary data is always delivered as ArrayBuffer.
// The WebSocket binaryType property (and the websocket_standard_binary_type compat flag) has no
// effect here — this is by design for the Durable Object handler API, which bypasses the
// normal WebSocket read loop and its Blob/ArrayBuffer dispatch logic.
void ServiceWorkerGlobalScope::sendHibernatableWebSocketMessage(IoContext& context,
    kj::OneOf<kj::String, kj::Array<byte>> message,
    kj::Maybe<uint32_t> eventTimeoutMs,
    kj::String websocketId,
    Worker::Lock& lock,
    kj::Maybe<ExportedHandler&> exportedHandler) {
  jsg::Lock& js = lock;
  auto event = js.alloc<HibernatableWebSocketEvent>();
  // Even if no handler is exported, we need to claim the websocket so it's removed from the map.
  auto websocket = event->claimWebSocket(lock, websocketId);

  KJ_IF_SOME(h, exportedHandler) {
    KJ_IF_SOME(handler, h.webSocketMessage) {
      event->waitUntil(setHibernatableEventTimeout(
          handler(lock, kj::mv(websocket), kj::mv(message)), eventTimeoutMs)
                           .then([weakContext = context.getWeakRef()]() {
        auto& context = KJ_REQUIRE_NONNULL(
            weakContext->tryGet(), "IoContext destroyed before handler completed");
        KJ_IF_SOME(t, context.getWorkerTracer()) {
          t.setReturn(context.now());
        }
      }));
    }
    // We want to deliver a message, but if no webSocketMessage handler is exported, we shouldn't fail
  }
}

void ServiceWorkerGlobalScope::sendHibernatableWebSocketClose(IoContext& context,
    HibernatableSocketParams::Close close,
    kj::Maybe<uint32_t> eventTimeoutMs,
    kj::String websocketId,
    Worker::Lock& lock,
    kj::Maybe<ExportedHandler&> exportedHandler) {
  jsg::Lock& js = lock;
  auto event = js.alloc<HibernatableWebSocketEvent>();

  // Even if no handler is exported, we need to claim the websocket so it's removed from the map.
  //
  // We won't be dispatching any further events because we've received a close, so copy the
  // websocket's tags before the manager drops them.
  auto releasePackage = event->prepareForRelease(lock, websocketId);
  auto websocket = kj::mv(releasePackage.webSocketRef);
  websocket->initiateHibernatableRelease(
      lock, kj::mv(releasePackage.tags), api::WebSocket::HibernatableReleaseState::CLOSE);
  KJ_IF_SOME(h, exportedHandler) {
    KJ_IF_SOME(handler, h.webSocketClose) {
      event->waitUntil(setHibernatableEventTimeout(
          handler(lock, kj::mv(websocket), close.code, kj::mv(close.reason), close.wasClean),
          eventTimeoutMs)
                           .then([weakContext = context.getWeakRef()]() {
        auto& context = KJ_REQUIRE_NONNULL(
            weakContext->tryGet(), "IoContext destroyed before handler completed");
        KJ_IF_SOME(t, context.getWorkerTracer()) {
          t.setReturn(context.now());
        }
      }));
    }
    // We want to deliver close, but if no webSocketClose handler is exported, we shouldn't fail
  }
}

void ServiceWorkerGlobalScope::sendHibernatableWebSocketError(IoContext& context,
    kj::Exception e,
    kj::Maybe<uint32_t> eventTimeoutMs,
    kj::String websocketId,
    Worker::Lock& lock,
    kj::Maybe<ExportedHandler&> exportedHandler) {
  jsg::Lock& js = lock;
  auto event = js.alloc<HibernatableWebSocketEvent>();

  // Even if no handler is exported, we need to claim the websocket so it's removed from the map.
  //
  // We won't be dispatching any further events because we've encountered an error, so copy the
  // websocket's tags before the manager drops them.
  auto releasePackage = event->prepareForRelease(lock, websocketId);
  auto& websocket = releasePackage.webSocketRef;
  websocket->initiateHibernatableRelease(
      lock, kj::mv(releasePackage.tags), WebSocket::HibernatableReleaseState::ERROR);

  KJ_IF_SOME(h, exportedHandler) {
    KJ_IF_SOME(handler, h.webSocketError) {
      event->waitUntil(setHibernatableEventTimeout(
          handler(js, kj::mv(websocket), js.exceptionToJs(kj::mv(e))), eventTimeoutMs)
                           .then([weakContext = context.getWeakRef()]() {
        auto& context = KJ_REQUIRE_NONNULL(
            weakContext->tryGet(), "IoContext destroyed before handler completed");
        KJ_IF_SOME(t, context.getWorkerTracer()) {
          t.setReturn(context.now());
        }
      }));
    }
    // We want to deliver an error, but if no webSocketError handler is exported, we shouldn't fail
  }
}

namespace {

constexpr kj::StringPtr REJECTION_EVENT_TYPES[] = {"unhandledrejection"_kj, "rejectionhandled"_kj};

}  // namespace

void ServiceWorkerGlobalScope::restoreRejectionListenerCount(jsg::Lock& js) {
  if (util::Autogate::isEnabled(util::AutogateKey::TS_EVENT_TARGET)) {
    rejectionListenerCount =
        JsEventTarget::from(js, *this).getListenerCount(js, REJECTION_EVENT_TYPES);
  }
}

void ServiceWorkerGlobalScope::emitPromiseRejection(jsg::Lock& js,
    v8::PromiseRejectEvent event,
    jsg::V8Ref<v8::Promise> promise,
    jsg::Value value) {

  const auto hasHandlers = [this, &js] {
    if (util::Autogate::isEnabled(util::AutogateKey::TS_EVENT_TARGET)) {
      return rejectionListenerCount > 0;
    }
    return JsEventTarget::from(js, *this).getListenerCount(js, REJECTION_EVENT_TYPES) > 0;
  };

  const auto hasInspector = [] {
    KJ_IF_SOME(ioContext, IoContext::tryCurrent()) {
      return ioContext.isInspectorEnabled();
    } else {
      return false;
    }
  };

  if (hasHandlers() || hasInspector()) {
    unhandledRejections.setUseMicrotasksCompletedCallback(
        FeatureFlags::get(js).getUnhandledRejectionAfterMicrotaskCheckpoint());
    unhandledRejections.report(js, event, kj::mv(promise), kj::mv(value));
  }
}

void ServiceWorkerGlobalScope::setConnectOverride(kj::String networkAddress, ConnectFn connectFn) {
  connectOverrides.upsert(kj::mv(networkAddress), kj::mv(connectFn));
}

kj::Maybe<ServiceWorkerGlobalScope::ConnectFn&> ServiceWorkerGlobalScope::getConnectOverride(
    kj::StringPtr networkAddress) {
  return connectOverrides.find(networkAddress);
}

void ServiceWorkerGlobalScope::setDnsOverride(kj::String hostname, kj::String ip) {
  dnsOverrides.upsert(kj::mv(hostname), kj::mv(ip));
}

kj::Maybe<kj::StringPtr> ServiceWorkerGlobalScope::getDnsOverride(kj::StringPtr hostname) {
  return dnsOverrides.find(hostname);
}

#ifdef WORKERD_FUZZILLI
void ServiceWorkerGlobalScope::fuzzilli(jsg::Lock& js, jsg::Arguments<jsg::Value> args) {
  // Delegate to the fuzzilli handler in fuzzilli.c++
  fuzzilli_handler(js, args);
}
#endif

void ServiceWorkerGlobalScope::queueMicrotask(jsg::Lock& js, jsg::Function<void()> task) {
  // Nests inside the turn that runs it, rather than causing a turn.
  AsyncResource asyncTraceResource;
  KJ_IF_SOME(context, IoContext::tryCurrent()) {
    KJ_IF_SOME(tracker, context.tryGetAsyncTracker()) {
      asyncTraceResource = tracker.create(AsyncKind::MICROTASK, "queueMicrotask"_kj);
    }
  }

  // TODO(perf): Enqueue the task with the MicrotaskQueue::EnqueueMicrotask() overload that takes a
  //   MicrotaskCallbackWithData and a v8::Data, instead of wrapping it in a new function. Every
  //   v8::Function::New() call allocates a FunctionTemplateInfo in old space, so each call to
  //   queueMicrotask() leaves objects behind that only a full GC frees.
  auto fn = js.wrapSimpleFunction(js.v8Context(),
      JSG_VISITABLE_LAMBDA(
          (this, fn = kj::mv(task), asyncTraceResource = kj::mv(asyncTraceResource)), (fn),
          (jsg::Lock& js, const v8::FunctionCallbackInfo<v8::Value>& args) {
            // Released after the callback rather than when the closure is collected, to keep
            // tracker calls out of GC.
            KJ_DEFER(asyncTraceResource.release());
            asyncTraceResource.settle(AsyncOutcome::OK);
            AsyncTracker::CallbackScope asyncTraceScope(asyncTraceResource);
            JSG_TRY(js) {
            // The function won't be called with any arguments, so we can
            // safely ignore anything passed in to args.
            fn(js);
            }
            JSG_CATCH(exception) {
            // The reportError call itself can potentially throw errors. Let's catch
            // and report them as well.
            JSG_TRY(js) {
            reportError(js, jsg::JsValue(exception.getHandle(js)));
            }
            JSG_CATCH(exception) {
            // An error was thrown by the 'error' event handler. That's unfortunate.
            // Let's log the error and just continue. It won't be possible to actually
            // catch or handle this error so logging is really the only way to notify
            // folks about it.
            auto val = jsg::JsValue(exception.getHandle(js));
            // If the value is an object that has a stack property, log that so we get
            // the stack trace if it is an exception.
            KJ_IF_SOME(obj, val.tryCast<jsg::JsObject>()) {
            auto stack = obj.get(js, "stack"_kj);
            if (!stack.isUndefined()) {
            js.reportError(stack);
            return;
            }
            } else {
            }  // To squash the lint warning
            // Otherwise just log the stringified value generically.
            js.reportError(val);
            };
            };
          }),
      jsg::Once::YES);

  js.v8Context()->GetMicrotaskQueue()->EnqueueMicrotask(js.v8Isolate, fn);
}

TimeoutId::NumberType ServiceWorkerGlobalScope::setTimeoutInternal(
    jsg::Function<void()> function, double msDelay, kj::StringPtr asyncTraceName) {
  auto timeoutId = IoContext::current().setTimeoutImpl(timeoutIdGenerator,
      /* repeat */ false, kj::mv(function), msDelay, asyncTraceName);
  return timeoutId.toNumber();
}

TimeoutId::NumberType ServiceWorkerGlobalScope::setTimeout(jsg::Lock& js,
    jsg::Function<void(jsg::Arguments<jsg::Value>)> function,
    jsg::Optional<double> msDelay,
    jsg::Arguments<jsg::Value> args) {
  function.setReceiver(js.v8Ref<v8::Value>(js.v8Context()->Global()));
  auto fn = [function = kj::mv(function), args = kj::mv(args),
                context = jsg::AsyncContextFrame::currentRef(js)](jsg::Lock& js) mutable {
    jsg::AsyncContextFrame::Scope scope(js, context);
    function(js, kj::mv(args));
  };
  auto timeoutId = IoContext::current().setTimeoutImpl(timeoutIdGenerator,
      /* repeat */ false, [function = kj::mv(fn)](jsg::Lock& js) mutable { function(js); },
      msDelay.orDefault(0));
  return timeoutId.toNumber();
}

void ServiceWorkerGlobalScope::clearTimeout(jsg::Lock& js, kj::Maybe<jsg::JsNumber> timeoutId) {
  KJ_IF_SOME(rawId, timeoutId) {
    // Browsers does not throw an error when "unsafe" integers are passed to the clearTimeout method.
    // Let's make sure we ignore those values, just like browsers and other runtimes. Ids are
    // positive, and TimeoutId can't represent a negative number.
    KJ_IF_SOME(id, rawId.toSafeInteger(js)) {
      if (id > 0) {
        IoContext::current().clearTimeoutImpl(TimeoutId::fromNumber(id));
      }
    }
  }
}

TimeoutId::NumberType ServiceWorkerGlobalScope::setInterval(jsg::Lock& js,
    jsg::Function<void(jsg::Arguments<jsg::Value>)> function,
    jsg::Optional<double> msDelay,
    jsg::Arguments<jsg::Value> args) {
  function.setReceiver(js.v8Ref<v8::Value>(js.v8Context()->Global()));
  auto fn = [function = kj::mv(function), args = kj::mv(args),
                context = jsg::AsyncContextFrame::currentRef(js)](jsg::Lock& js) mutable {
    jsg::AsyncContextFrame::Scope scope(js, context);
    // Because the fn is called multiple times, we will clone the args on each call.
    auto argv = KJ_MAP(i, args) { return i.addRef(js); };
    function(js, jsg::Arguments(kj::mv(argv)));
  };
  auto timeoutId = IoContext::current().setTimeoutImpl(timeoutIdGenerator,
      /* repeat */ true, [function = kj::mv(fn)](jsg::Lock& js) mutable { function(js); },
      msDelay.orDefault(0));
  return timeoutId.toNumber();
}

jsg::Promise<jsg::Ref<Response>> ServiceWorkerGlobalScope::fetch(jsg::Lock& js,
    kj::OneOf<jsg::Ref<Request>, kj::String> requestOrUrl,
    jsg::Optional<Request::Initializer> requestInit) {
  return fetchImpl(js, kj::none, kj::mv(requestOrUrl), kj::mv(requestInit));
}

namespace {

// Whether `resourceName`, a script's name as V8 reports it, names a per-isolate bootstrap script.
bool isBootstrapScript(jsg::Lock& js, v8::Local<v8::Value> resourceName) {
  KJ_IF_SOME(name, jsg::JsValue(resourceName).tryCast<jsg::JsString>()) {
    return name.toString(js).startsWith(PER_ISOLATE_SCRIPT_ORIGIN_PREFIX);
  }
  return false;
}

// Whether `message` is located at `frame`.
bool isLocatedAt(jsg::Lock& js, v8::Local<v8::Message> message, v8::Local<v8::StackFrame> frame) {
  return message->GetScriptOrigin().ScriptId() == frame->GetScriptId() &&
      jsg::check(message->GetLineNumber(js.v8Context())) == frame->GetLineNumber() &&
      // A StackFrame counts columns from 1, a Message from 0.
      jsg::check(message->GetStartColumn(js.v8Context())) == frame->GetColumn() - 1;
}

// Sets the location in `init` to the innermost frame of `stack` outside the bootstrap, or to no
// location if there is no such frame.
void setLocationOutsideBootstrap(
    jsg::Lock& js, ErrorEvent::ErrorEventInit& init, v8::Local<v8::StackTrace> stack) {
  for (auto i: kj::zeroTo(stack->GetFrameCount())) {
    auto frame = stack->GetFrame(js.v8Isolate, i);
    // A frame gives an unnamed script's name as an empty handle, a Message as undefined.
    v8::Local<v8::Value> scriptName = frame->GetScriptName();
    if (scriptName.IsEmpty()) {
      scriptName = js.v8Undefined();
    }
    if (!isBootstrapScript(js, scriptName)) {
      init.filename = kj::str(scriptName);
      init.lineno = frame->GetLineNumber();
      // A StackFrame counts columns from 1, a Message from 0.
      init.colno = frame->GetColumn() - 1;
      return;
    }
  }

  // What a Message without a location reports.
  init.filename = kj::str(js.v8Undefined());
  init.lineno = int32_t{v8::Message::kNoLineNumberInfo};
  init.colno = -1;
}

// Sets the location in `init` from `message`, V8's message about the error. V8 takes the location
// of a value with a stack of its own, such as an Error, from the innermost frame of that stack,
// and the location of any other value, such as a string, from the innermost frame of the current
// stack. When the bootstrap's reportError() reports such a value, that frame is the bootstrap's,
// standing in for the C++ method it replaced, which had no frame. So a location V8 took from the
// current stack, if it is in the bootstrap, is moved to the innermost frame outside it, where the
// C++ method's location came from. A location from the value's own stack is kept, even in the
// bootstrap, as the C++ method kept it. Skipping the bootstrap's frames there would need that
// stack's frames, which v8::Exception::GetStackTrace() returns only while V8 captures detailed
// stack traces, as it does for the inspector.
void setErrorEventLocation(
    jsg::Lock& js, ErrorEvent::ErrorEventInit& init, v8::Local<v8::Message> message) {
  auto resourceName = message->GetScriptResourceName();
  if (isBootstrapScript(js, resourceName)) {
    // The bootstrap's frames are a few calls deep at most.
    constexpr int MAX_FRAMES = 10;
    auto stack = v8::StackTrace::CurrentStackTrace(js.v8Isolate, MAX_FRAMES);
    // A location from the value's own stack is at that frame only if the stack was captured at the
    // very call that is reporting the value.
    if (stack->GetFrameCount() > 0 && isLocatedAt(js, message, stack->GetFrame(js.v8Isolate, 0))) {
      setLocationOutsideBootstrap(js, init, stack);
      return;
    }
  }
  init.filename = kj::str(resourceName);
  init.lineno = jsg::check(message->GetLineNumber(js.v8Context()));
  init.colno = jsg::check(message->GetStartColumn(js.v8Context()));
}

}  // namespace

void ServiceWorkerGlobalScope::reportError(jsg::Lock& js, jsg::JsValue error) {
  // Per the spec, we are going to first emit an error event on the global object.
  // If that event is not prevented, we will log the error to the console. Note
  // that we do not throw the error at all.
  const auto logError = [&](const jsg::JsValue& error) {
    // This helper must not throw: it is reached from dispatch paths with a no-throw contract
    // (a REPORT-policy dispatch, and the re-entrancy branch below). Reading `stack` can run
    // arbitrary user code — a getter or proxy trap — so a failure there falls back to the
    // generic logging, which is side-effect-free (ToDetailString; no user code).
    JSG_TRY(js) {
      // If the value is an object that has a stack property, log that so we get
      // the stack trace if it is an exception.
      KJ_IF_SOME(obj, error.tryCast<jsg::JsObject>()) {
        auto stack = obj.get(js, "stack"_kj);
        if (!stack.isUndefined()) {
          js.reportError(stack);
          return;
        }
      }
      // Otherwise just log the stringified value generically.
      js.reportError(error);
    }
    JSG_CATCH(exception KJ_UNUSED) {
      // Getting the stack property can throw an error if the accessor is
      // overridden by user code, etc. We don't want to propagate that error
      // because it violates the no-throw contract of this function, but we
      // don't want to just swallow it either. Let's log so we can at least
      // have a record of it happening at all. We dont want to log every case
      // or spam sentry, so let's log periodically with NOSENTRY.
      LOG_PERIODICALLY(
          WARNING, "NOSENTRY Error while reporting error to console", exception.getHandle(js));
      js.reportError(error);
    };
  };

  // Per HTML's "report an exception" re-entrancy guard (the global's "in error reporting
  // mode" flag): an exception reported while the 'error' event is being dispatched — e.g.
  // an 'error' listener that itself throws, which the REPORT dispatch policy routes right
  // back here — skips the event and goes straight to the console. Without this, a throwing
  // 'error' listener would either propagate out of whatever REPORT dispatch triggered the
  // report (violating its no-throw contract) or recurse indefinitely.
  if (inErrorReportingMode) {
    logError(error);
    return;
  }
  inErrorReportingMode = true;
  KJ_DEFER(inErrorReportingMode = false);

  // Technically speaking, the jsg::checks below can also trigger a throw, but
  // these aren't triggering user code so it's unlikely unless we're in a fatal
  // state. Just allow the error to propagate in these cases.
  auto message = v8::Exception::CreateMessage(js.v8Isolate, error);
  ErrorEvent::ErrorEventInit init{
    .message = kj::str(message->Get()),
    .error = jsg::JsRef(js, error),
  };
  setErrorEventLocation(js, init, message);
  auto policy =
      JsEventTarget::effectiveExceptionPolicy(js, JsEventTarget::DispatchExceptionPolicy::REPORT);
  if (JsEventTarget::from(js, *this)
          .dispatch(js, JsEvent::createErrorEvent(js, kj::mv(init)), policy)
          .result) {
    logError(error);
  }
}

jsg::JsValue ServiceWorkerGlobalScope::getBuffer(jsg::Lock& js) {
  KJ_IF_SOME(p, bufferValue) {
    return p.getHandle(js);
  }
  constexpr auto kSpecifier = "node:buffer"_kj;
  // This loads the module on first access. With the new module registry, a require() at
  // evaluation depth 0 drains the microtask queue, so a first access during a request would run
  // the Worker's pending microtasks inside this getter. node:buffer is a synchronous built-in
  // that settles without a drain, so it is resolved as if nested in a module evaluation.
  kj::Maybe<jsg::Lock::ModuleEvaluationScope> scope;
  if (isNewModuleRegistryEnabled(FeatureFlags::get(js))) {
    scope.emplace(js);
  }
  KJ_IF_SOME(module, js.resolveModule(kSpecifier)) {
    KJ_IF_SOME(p, bufferValue) {
      // There's a chance that resolving the module caused side-effects
      // that set the bufferValue, we let's check again.
      return p.getHandle(js);
    }
    // When requireReturnsDefaultExport flag is enabled, resolveModule returns the
    // default export directly. Otherwise it returns the module namespace.
    auto obj = module.has(js, "default"_kj)
        ? KJ_ASSERT_NONNULL(module.get(js, "default"_kj).tryCast<jsg::JsObject>())
        : module;
    auto buffer = obj.get(js, "Buffer"_kj);
    JSG_REQUIRE(buffer.isFunction(), TypeError, "Invalid node:buffer implementation");
    bufferValue = jsg::JsRef(js, buffer);
    return buffer;
  } else {
    // If we are unable to resolve the node:buffer module here, it likely
    // means that we don't actually have a module registry installed. Just
    // return undefined in this case.
    bufferValue = jsg::JsRef(js, js.undefined());
    return js.undefined();
  }
}

kj::Maybe<jsg::JsObject> ServiceWorkerGlobalScope::getSnapshotState(jsg::Lock& js) {
  if (processValue == kj::none && bufferValue == kj::none) return kj::none;
  auto state = js.objNoProto();
  KJ_IF_SOME(p, processValue) {
    state.set(js, "process"_kj, p.getHandle(js));
  }
  KJ_IF_SOME(b, bufferValue) {
    state.set(js, "Buffer"_kj, b.getHandle(js));
  }
  return state;
}

void ServiceWorkerGlobalScope::restoreSnapshotState(jsg::Lock& js, jsg::JsObject state) {
  if (state.has(js, "process"_kj)) {
    processValue = jsg::JsRef(js, state.get(js, "process"_kj));
  }
  if (state.has(js, "Buffer"_kj)) {
    bufferValue = jsg::JsRef(js, state.get(js, "Buffer"_kj));
  }
}

void ServiceWorkerGlobalScope::setProcess(jsg::Lock& js, jsg::JsValue newProcess) {
  processValue = jsg::JsRef(js, newProcess);
}

void ServiceWorkerGlobalScope::setBuffer(jsg::Lock& js, jsg::JsValue newBuffer) {
  bufferValue = jsg::JsRef(js, newBuffer);
}

jsg::JsValue ServiceWorkerGlobalScope::getProcess(jsg::Lock& js) {
  KJ_IF_SOME(p, processValue) {
    return p.getHandle(js);
  }
  // Handle process module redirection based on enable_nodejs_process_v2 flag. This reads
  // the process object's own module rather than node:process, whose named exports include
  // the stdio streams and so force them to be built.
  auto specifier = ([&]() -> kj::StringPtr {
    if (FeatureFlags::get(js).getEnableNodeJsProcessV2()) {
      return "node-internal:public_process"_kj;
    } else {
      return "node-internal:legacy_process"_kj;
    }
  })();

  // Resolved as if nested in a module evaluation, for the reason given in getBuffer().
  kj::Maybe<jsg::Lock::ModuleEvaluationScope> scope;
  if (isNewModuleRegistryEnabled(FeatureFlags::get(js))) {
    scope.emplace(js);
  }
  KJ_IF_SOME(module, js.resolveInternalModule(specifier)) {
    KJ_IF_SOME(p, processValue) {
      // There's a chance that resolving the module caused side-effects
      // that set the processValue, we let's check again.
      return p.getHandle(js);
    }
    // When requireReturnsDefaultExport flag is enabled, resolveInternalModule returns the
    // default export directly. Otherwise it returns the module namespace.
    auto def = module.has(js, "default"_kj) ? module.get(js, "default"_kj) : jsg::JsValue(module);
    JSG_REQUIRE(def.isObject(), TypeError, "Invalid node:process implementation");
    processValue = jsg::JsRef(js, def);
    return def;
  } else {
    // If we are unable to resolve the internal module here, it likely
    // means that we don't actually have a module registry installed. Just
    // return undefined in this case.
    processValue = jsg::JsRef(js, js.undefined());
    return js.undefined();
  }
}

jsg::Ref<StorageManager> Navigator::getStorage(jsg::Lock& js) {
  return js.alloc<StorageManager>();
}

namespace {

// Schedules a POST of `body` to `url` that the current request waits for, and returns whether it
// did: there is no request to schedule it on outside of one.
bool sendBeaconImpl(jsg::Lock& js, kj::String url, jsg::Optional<Body::Initializer> body) {
  KJ_IF_SOME(context, IoContext::tryCurrent()) {
    auto v8Context = js.v8Context();
    auto& global = jsg::extractInternalPointer<ServiceWorkerGlobalScope, true>(
        js.v8Isolate, v8Context, v8Context->Global(), jsg::kNonResourceWrappableTagRange);
    auto promise = global.fetch(js, kj::mv(url),
        Request::InitializerDict{
          .method = kj::str("POST"),
          .body = kj::mv(body),
        });

    context.addWaitUntil(context.awaitJs(js, kj::mv(promise)).ignoreResult());
    return true;
  }

  // We cannot schedule a beacon to be sent outside of a request context.
  return false;
}

}  // namespace

bool Navigator::sendBeacon(jsg::Lock& js, kj::String url, jsg::Optional<Body::Initializer> body) {
  return sendBeaconImpl(js, kj::mv(url), kj::mv(body));
}

bool NavigatorNative::sendBeacon(
    jsg::Lock& js, kj::String url, jsg::Optional<Body::Initializer> body) {
  return sendBeaconImpl(js, kj::mv(url), kj::mv(body));
}

jsg::Ref<StorageManager> NavigatorNative::createStorage(jsg::Lock& js) {
  return js.alloc<StorageManager>();
}

jsg::JsValue createNavigatorNative(jsg::Lock& js) {
  // NavigatorNative is registered in EW_GLOBAL_SCOPE_ISOLATE_TYPES.
  auto& handler = KJ_ASSERT_NONNULL(js.tryGetTypeHandler<jsg::Ref<NavigatorNative>>(),
      "NavigatorNative is missing from the isolate type list");
  return jsg::JsValue(handler.wrap(js, js.alloc<NavigatorNative>()));
}

// ======================================================================================

Immediate::Immediate(IoContext& context, TimeoutId timeoutId)
    : ioContext(context.addObject(context)),
      timeoutId(timeoutId) {}

void Immediate::dispose() {
  // IoPtr will throw if the IoContext is no longer valid, which is fine - accessing the Immediate
  // from the wrong IoContext should throw an error, just as accessing the Immediate when it's
  // owning IoContext is gone.
  ioContext->clearTimeoutImpl(timeoutId);
}

jsg::Ref<Immediate> ServiceWorkerGlobalScope::setImmediate(jsg::Lock& js,
    jsg::Function<void(jsg::Arguments<jsg::Value>)> function,
    jsg::Arguments<jsg::Value> args) {

  // This is an approximation of the Node.js setImmediate global API.
  // We implement it in terms of setting a 0 ms timeout. This is not
  // how Node.js does it so there will be some edge cases where the
  // timing of the callback will differ relative to the equivalent
  // operations in Node.js. For the vast majority of cases, users
  // really shouldn't be able to tell a difference. It would likely
  // only be somewhat pathological edge cases that could be affected
  // by the differences. Unfortunately, changing this later to match
  // Node.js would likely be a breaking change for some users that
  // would require a compat flag... but that's OK for now?

  auto& context = IoContext::current();
  auto fn = [function = kj::mv(function), args = kj::mv(args),
                context = jsg::AsyncContextFrame::currentRef(js)](jsg::Lock& js) mutable {
    jsg::AsyncContextFrame::Scope scope(js, context);
    function(js, kj::mv(args));
  };
  auto timeoutId = context.setTimeoutImpl(timeoutIdGenerator,
      /* repeat */ false, [function = kj::mv(fn)](jsg::Lock& js) mutable { function(js); }, 0,
      "setImmediate"_kj);
  return js.alloc<Immediate>(context, timeoutId);
}

void ServiceWorkerGlobalScope::clearImmediate(
    kj::OneOf<jsg::Ref<Immediate>, jsg::JsValue> maybeImmediate) {
  KJ_IF_SOME(immediate, maybeImmediate.tryGet<jsg::Ref<Immediate>>()) {
    immediate->dispose();
  }
}

jsg::JsObject Cloudflare::getCompatibilityFlags(jsg::Lock& js) {
  auto flags = FeatureFlags::get(js);
  auto obj = js.objNoProto();
  auto dynamic = capnp::toDynamic(flags);
  auto schema = dynamic.getSchema();

  for (auto field: schema.getFields()) {
    auto annotations = field.getProto().getAnnotations();

    // Note that disable flags are not exposed.
    for (auto annotation: annotations) {
      if (annotation.getId() == COMPAT_ENABLE_FLAG_ANNOTATION_ID) {
        obj.setReadOnly(
            js, annotation.getValue().getText(), js.boolean(dynamic.get(field).as<bool>()));
      }
    }
  }

  obj.seal(js);
  return obj;
}

}  // namespace workerd::api
