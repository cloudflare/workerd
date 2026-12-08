// Copyright (c) 2017-2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include "service-target.h"

#include <workerd/api/global-scope.h>
#include <workerd/io/features.h>
#include <workerd/io/io-context.h>
#include <workerd/util/entropy.h>

#include <kj/compat/url.h>
#include <kj/encoding.h>

namespace workerd::api {

kj::Maybe<ServiceTarget::ChannelSnapshot> ServiceTarget::channelForSnapshot() const {
  // A Fetcher bound to a live channel or an IoContext-bound factory belongs to one IoContext (a
  // cross-context factory is copyForSnapshot()'s concern). One that registered a connect override
  // (ctx.mapVirtualHost()) left that override on the zygote's global scope, which the restored
  // Worker's fresh global scope does not have.
  if (registeredConnectOverride) return kj::none;
  KJ_IF_SOME(channel, channelOrClientFactory.tryGet<uint>()) {
    return ChannelSnapshot{channel, requiresHost, inHouse, rpcCompatGateBypassed};
  }
  return kj::none;
}

kj::Maybe<ServiceTarget> ServiceTarget::copyForSnapshot() const {
  KJ_IF_SOME(c, channelForSnapshot()) {
    ServiceTarget copy(c.channel, c.requiresHost, c.inHouse, c.rpcCompatGateBypassed);
    copy.port = port;
    return kj::mv(copy);
  }
  if (registeredConnectOverride) return kj::none;
  // A cross-context factory is not tied to one IoContext; it transfers if it can copy itself.
  KJ_IF_SOME(factory, channelOrClientFactory.tryGet<kj::Own<CrossContextOutgoingFactory>>()) {
    KJ_IF_SOME(factoryCopy, factory->cloneForSnapshot()) {
      ServiceTarget copy(kj::mv(factoryCopy), requiresHost, inHouse);
      copy.port = port;
      return kj::mv(copy);
    }
  }
  return kj::none;
}

void ServiceTarget::registerOverride(jsg::Lock& js, uint16_t overridePort, ConnectFn connect) {
  if (registeredConnectOverride) {
    return;
  }
  KJ_DASSERT(host == kj::none);
  kj::FixedArray<kj::byte, 16> randomBytes;
  workerd::getEntropy(randomBytes);
  host = kj::str(kj::encodeHex(randomBytes), ".workers.alt");

  // Register an entry in the global scope connectOverrides HashMap so that cloudflare:sockets's
  // connect() will route connections to this magic hostname through the fetcher. The global scope
  // is per-isolate, so this also works outside of a request, e.g. while constructing bindings.
  auto context = js.v8Context();
  auto& globalScope = jsg::extractInternalPointer<ServiceWorkerGlobalScope, true>(
      js.v8Isolate, context, context->Global(), jsg::kNonResourceWrappableTagRange);
  globalScope.setConnectOverride(
      kj::str(KJ_ASSERT_NONNULL(host), ":", overridePort), kj::mv(connect));
  // port may already be set for extended fetchers, in that case this is a no-op
  port = overridePort;
  registeredConnectOverride = true;
}

JsRpcClientProvider::ClientForOneCall ServiceTarget::getClientForOneCall(
    kj::Maybe<ActorCallRetryState::Attempt> actorCallAttempt) {
  auto& ioContext = IoContext::current();

  kj::Maybe<kj::Rc<kj::Canceler>> attemptCanceler;
  KJ_IF_SOME(attempt, actorCallAttempt) {
    if (attempt.getIsFirstAttempt() == IsFirstActorCallAttempt::NO) {
      attemptCanceler = kj::rc<kj::Canceler>();
    }
  }

  // The "jsRpcSession" trace context is attached to the customEvent task below so it covers the
  // whole session. The first jsRpcCall span is opened before the session client so its user span
  // can also become the callee invocation's parent.
  kj::Maybe<TraceContext> callSpan;
  auto makeUserSpanParent = [&](TraceContext& sessionSpan) -> kj::Maybe<SpanParent> {
    callSpan = sessionSpan.getSpanParents().newChild("jsRpcCall"_kjc);
    return KJ_ASSERT_NONNULL(callSpan).getUserSpanParent();
  };
  ClientWithTracing clientWithTracing;
  KJ_IF_SOME(attempt, actorCallAttempt) {
    clientWithTracing = getClientForActorCallAttempt(
        ioContext, kj::none, "jsRpcSession"_kjc, kj::mv(attempt), kj::mv(makeUserSpanParent));
  } else {
    clientWithTracing =
        buildClient(ioContext, kj::none, "jsRpcSession"_kjc, kj::mv(makeUserSpanParent));
  }
  KJ_IF_SOME(sessionSpan, clientWithTracing.traceContext) {
    // The session span covers the session task, not any one awaitIo(); the jsRpcCall span is the
    // one the call's awaitIo() should adopt.
    sessionSpan.detachAsync();
  }
  auto callSpanParents =
      clientWithTracing.traceContext.map([](TraceContext& tc) { return tc.getSpanParents(); });
  auto worker = kj::mv(clientWithTracing.client);
  auto event =
      kj::refcounted<api::JsRpcSessionCustomEvent>(JsRpcSessionCustomEvent::WORKER_RPC_EVENT_TYPE);

  // Arrange to cancel the CustomEvent if our I/O context is destroyed. But otherwise, we don't
  // actually care about the result of the event. If it throws, the membrane will already have
  // propagated the exception to any RPC calls that we're waiting on, so we even ignore errors here
  // -- otherwise they'll end up logged as "uncaught exceptions" even if they were, in fact, caught
  // elsewhere.
  auto eventPromise = worker->customEvent(kj::addRef(*event));
  // Taken after the event is dispatched: a session sent to an RPC peer is set up by now, so with
  // the JSRPC_SESSION_DIRECT_CAPABILITY autogate the call about to be made on it is sent before
  // any request made on this stub after it.
  auto result = event->getCap();
  KJ_IF_SOME(canceler, attemptCanceler) {
    eventPromise = canceler->wrap(kj::mv(eventPromise)).attach(canceler.addRef());
  }
  ioContext.addTask(kj::mv(eventPromise)
                        .attach(kj::mv(worker), kj::mv(clientWithTracing.traceContext))
                        .then([](auto&&) {}, [](kj::Exception&&) {}));

  return {.client = kj::mv(result),
    .callSpanParents = kj::mv(callSpanParents),
    .callSpan = kj::mv(callSpan),
    .attemptCanceler = kj::mv(attemptCanceler)};
}

kj::Own<WorkerInterface> ServiceTarget::getClient(
    IoContext& ioContext, kj::Maybe<kj::String> cfStr, kj::ConstString operationName) {
  auto clientWithTracing = getClientWithTracing(ioContext, kj::mv(cfStr), kj::mv(operationName));
  return clientWithTracing.client.attach(kj::mv(clientWithTracing.traceContext));
}

ServiceTarget::ClientWithTracing ServiceTarget::getClientWithTracing(IoContext& ioContext,
    kj::Maybe<kj::String> cfStr,
    kj::ConstString operationName,
    OmitUserSpan omitUserSpan) {
  return buildClient(ioContext, kj::mv(cfStr), kj::mv(operationName), omitUserSpan);
}

ServiceTarget::ClientWithTracing ServiceTarget::getClientWithTracing(IoContext& ioContext,
    kj::Maybe<kj::String> cfStr,
    kj::ConstString operationName,
    MakeUserSpanParent makeUserSpanParent,
    OmitUserSpan omitUserSpan) {
  return buildClient(
      ioContext, kj::mv(cfStr), kj::mv(operationName), kj::mv(makeUserSpanParent), omitUserSpan);
}

ServiceTarget::ClientWithTracing ServiceTarget::getClientForActorCallAttempt(IoContext& ioContext,
    kj::Maybe<kj::String> cfStr,
    kj::ConstString operationName,
    ActorCallRetryState::Attempt attempt) {
  return getClientForActorCallAttempt(ioContext, kj::mv(cfStr), kj::mv(operationName),
      kj::mv(attempt), [](TraceContext& traceContext) -> kj::Maybe<SpanParent> {
    return traceContext.getUserSpanParent();
  });
}

ServiceTarget::ClientWithTracing ServiceTarget::getClientForActorCallAttempt(IoContext& ioContext,
    kj::Maybe<kj::String> cfStr,
    kj::ConstString operationName,
    ActorCallRetryState::Attempt attempt,
    MakeUserSpanParent makeUserSpanParent) {
  if (!attempt.hasMetadata()) {
    return buildClient(ioContext, kj::mv(cfStr), kj::mv(operationName), kj::mv(makeUserSpanParent));
  }

  auto& outgoingFactory =
      KJ_REQUIRE_NONNULL(channelOrClientFactory.tryGet<IoOwn<OutgoingFactory>>(),
          "actor call attempt supplied to an unsupported Fetcher");
  KJ_REQUIRE(outgoingFactory->supportsActorCallRetries(),
      "actor call attempt supplied to an unsupported Fetcher");
  kj::Maybe<TraceContext> traceContext;
  auto result = outgoingFactory->newActorCallAttempt(kj::mv(cfStr), kj::mv(attempt),
      [&](TraceContext& outerTraceContext) -> kj::Maybe<SpanParent> {
    if (!outerTraceContext.isObserved()) return kj::none;
    traceContext = outerTraceContext.getSpanParents().newChild(operationName.clone());
    return makeUserSpanParent(KJ_ASSERT_NONNULL(traceContext));
  });
  return ClientWithTracing{kj::mv(result.client), kj::mv(traceContext)};
}

ServiceTarget::ClientWithTracing ServiceTarget::wrapWithInnerSpan(
    OutgoingFactory::Result result, kj::ConstString operationName, OmitUserSpan omitUserSpan) {
  KJ_IF_SOME(parents, result.spanParents) {
    // Factories populate `spanParents` unconditionally. Only build the inner span when tracing is
    // actually observed; otherwise returning a (non-recording) TraceContext would still force the
    // fetch hot path to eagerly evaluate span tags (method, URL, etc.) that end up discarded.
    if (parents.isObserved()) {
      return ClientWithTracing{kj::mv(result.client),
        omitUserSpan ? parents.newChildWithoutUserSpan(kj::mv(operationName))
                     : parents.newChild(kj::mv(operationName))};
    }
  }
  return ClientWithTracing{kj::mv(result.client), kj::none};
}

ServiceTarget::ClientWithTracing ServiceTarget::buildClient(IoContext& ioContext,
    kj::Maybe<kj::String> cfStr,
    kj::ConstString operationName,
    OmitUserSpan omitUserSpan) {
  auto makeTraceContext = [&]() {
    return omitUserSpan ? ioContext.makeTraceSpanWithoutUserSpan(kj::mv(operationName))
                        : ioContext.makeUserTraceSpan(kj::mv(operationName));
  };
  KJ_SWITCH_ONEOF(channelOrClientFactory) {
    KJ_CASE_ONEOF(channel, uint) {
      auto traceContext = makeTraceContext();
      auto client =
          ioContext.getSubrequestChannel(channel, inHouse.toBool(), kj::mv(cfStr), traceContext);
      return ClientWithTracing{kj::mv(client), kj::mv(traceContext)};
    }
    KJ_CASE_ONEOF(channel, IoOwn<IoChannelFactory::SubrequestChannel>) {
      auto traceContext = makeTraceContext();
      auto client = ioContext.getSubrequest(
          [&](TraceContext& tracing, IoChannelFactory& ioChannelFactory) {
        return channel->startRequest({.cfBlobJson = kj::mv(cfStr),
          .parentSpan = tracing.getInternalSpanParent(),
          .userSpanParent = tracing.getUserSpanParent()});
      },
          {
            .inHouse = inHouse.toBool(),
            .wrapMetrics = !inHouse,
            .existingTraceContext = traceContext,
          });
      return ClientWithTracing{kj::mv(client), kj::mv(traceContext)};
    }
    KJ_CASE_ONEOF(outgoingFactory, IoOwn<OutgoingFactory>) {
      // The factory creates its own outer dispatch span (e.g. durable_object_subrequest)
      // and exposes it as `result.spanParents`. Nest our inner span under it so the trace
      // tree shows `outerSpan -> operationName`.
      auto result = outgoingFactory->newSingleUseClient(
          kj::mv(cfStr), [](TraceContext&) -> kj::Maybe<SpanParent> { return kj::none; });
      return wrapWithInnerSpan(kj::mv(result), kj::mv(operationName), omitUserSpan);
    }
    KJ_CASE_ONEOF(outgoingFactory, kj::Own<CrossContextOutgoingFactory>) {
      auto result = outgoingFactory->newSingleUseClient(ioContext, kj::mv(cfStr),
          [](TraceContext&) -> kj::Maybe<SpanParent> { return kj::none; });
      return wrapWithInnerSpan(kj::mv(result), kj::mv(operationName), omitUserSpan);
    }
  }
  KJ_UNREACHABLE;
}

kj::Maybe<ActorCallTargetRetryable> ServiceTarget::getActorTargetRetryability() {
  KJ_IF_SOME(outgoingFactory, channelOrClientFactory.tryGet<IoOwn<OutgoingFactory>>()) {
    return outgoingFactory->getActorTargetRetryability();
  }
  return kj::none;
}

kj::Maybe<UserDefinedRetryPolicy> ServiceTarget::getUserDefinedRetryPolicy() {
  auto& outgoingFactory =
      KJ_REQUIRE_NONNULL(channelOrClientFactory.tryGet<IoOwn<OutgoingFactory>>(),
          "actor retry policy requested from an unsupported Fetcher");
  KJ_REQUIRE(outgoingFactory->supportsActorCallRetries(),
      "actor retry policy requested from an unsupported Fetcher");
  return outgoingFactory->getUserDefinedRetryPolicy();
}

void ServiceTarget::onActorCallRetry() {
  auto& outgoingFactory =
      KJ_REQUIRE_NONNULL(channelOrClientFactory.tryGet<IoOwn<OutgoingFactory>>(),
          "actor call retry requested from an unsupported Fetcher");
  KJ_REQUIRE(outgoingFactory->supportsActorCallRetries(),
      "actor call retry requested from an unsupported Fetcher");
  outgoingFactory->onActorCallRetry();
}

ServiceTarget::ClientWithTracing ServiceTarget::buildClient(IoContext& ioContext,
    kj::Maybe<kj::String> cfStr,
    kj::ConstString operationName,
    MakeUserSpanParent makeUserSpanParent,
    OmitUserSpan omitUserSpan) {
  auto makeTraceContext = [&](TraceContextParent parents) {
    return omitUserSpan
        ? parents.newChildWithoutUserSpan(operationName.clone(), ioContext.tryGetAsyncTracker())
        : parents.newChild(operationName.clone(), ioContext.tryGetAsyncTracker());
  };
  KJ_SWITCH_ONEOF(channelOrClientFactory) {
    KJ_CASE_ONEOF(channel, uint) {
      auto traceContext = omitUserSpan
          ? ioContext.makeTraceSpanWithoutUserSpan(kj::mv(operationName))
          : ioContext.makeUserTraceSpan(kj::mv(operationName));
      auto userSpanParent = makeUserSpanParent(traceContext);
      kj::Own<WorkerInterface> client;
      KJ_IF_SOME(parent, userSpanParent) {
        client = ioContext.getSubrequestChannel(
            channel, inHouse.toBool(), kj::mv(cfStr), traceContext, kj::mv(parent));
      } else {
        client =
            ioContext.getSubrequestChannel(channel, inHouse.toBool(), kj::mv(cfStr), traceContext);
      }
      return ClientWithTracing{kj::mv(client), kj::mv(traceContext)};
    }
    KJ_CASE_ONEOF(channel, IoOwn<IoChannelFactory::SubrequestChannel>) {
      auto traceContext = omitUserSpan
          ? ioContext.makeTraceSpanWithoutUserSpan(kj::mv(operationName))
          : ioContext.makeUserTraceSpan(kj::mv(operationName));
      auto propagatedUserSpanParent = traceContext.getUserSpanParent();
      KJ_IF_SOME(parent, makeUserSpanParent(traceContext)) {
        propagatedUserSpanParent = kj::mv(parent);
      }
      auto client = ioContext.getSubrequest(
          [&](TraceContext& tracing, IoChannelFactory& ioChannelFactory) {
        return channel->startRequest({.cfBlobJson = kj::mv(cfStr),
          .parentSpan = tracing.getInternalSpanParent(),
          .userSpanParent = kj::mv(propagatedUserSpanParent)});
      },
          {
            .inHouse = inHouse.toBool(),
            .wrapMetrics = !inHouse,
            .existingTraceContext = traceContext,
          });
      return ClientWithTracing{kj::mv(client), kj::mv(traceContext)};
    }
    KJ_CASE_ONEOF(outgoingFactory, IoOwn<OutgoingFactory>) {
      kj::Maybe<TraceContext> traceContext;
      auto result = outgoingFactory->newSingleUseClient(
          kj::mv(cfStr), [&](TraceContext& outerTraceContext) -> kj::Maybe<SpanParent> {
        if (!outerTraceContext.isObserved()) return kj::none;
        traceContext = makeTraceContext(outerTraceContext.getSpanParents());
        return makeUserSpanParent(KJ_ASSERT_NONNULL(traceContext));
      });
      return ClientWithTracing{kj::mv(result.client), kj::mv(traceContext)};
    }
    KJ_CASE_ONEOF(outgoingFactory, kj::Own<CrossContextOutgoingFactory>) {
      kj::Maybe<TraceContext> traceContext;
      auto result = outgoingFactory->newSingleUseClient(
          ioContext, kj::mv(cfStr), [&](TraceContext& outerTraceContext) -> kj::Maybe<SpanParent> {
        if (!outerTraceContext.isObserved()) return kj::none;
        traceContext = makeTraceContext(outerTraceContext.getSpanParents());
        return makeUserSpanParent(KJ_ASSERT_NONNULL(traceContext));
      });
      return ClientWithTracing{kj::mv(result.client), kj::mv(traceContext)};
    }
  }
  KJ_UNREACHABLE;
}

kj::Rc<IoChannelFactory::SubrequestChannel> ServiceTarget::getSubrequestChannel(
    IoContext& ioContext) {
  KJ_SWITCH_ONEOF(channelOrClientFactory) {
    KJ_CASE_ONEOF(channel, uint) {
      return ioContext.getIoChannelFactory().getSubrequestChannel(channel);
    }
    KJ_CASE_ONEOF(channel, IoOwn<IoChannelFactory::SubrequestChannel>) {
      return channel->addRef();
    }
    KJ_CASE_ONEOF(outgoingFactory, IoOwn<OutgoingFactory>) {
      return outgoingFactory->getSubrequestChannel();
    }
    KJ_CASE_ONEOF(outgoingFactory, kj::Own<CrossContextOutgoingFactory>) {
      return outgoingFactory->getSubrequestChannel(ioContext);
    }
  }
  KJ_UNREACHABLE;
}

kj::Url ServiceTarget::parseUrl(jsg::Lock& js, kj::StringPtr url) {
  // We need to prep the request's URL for transmission over HTTP. fetch() accepts URLs that have
  // "." and ".." components as well as fragments (stuff after '#'), all of which needs to be
  // removed/collapsed before the URL is HTTP-ready. Luckily our URL parser does all this if we
  // tell it the context is REMOTE_HREF.
  constexpr auto urlOptions = kj::Url::Options{.percentDecode = false, .allowEmpty = true};
  kj::Maybe<kj::Url> maybeParsed;
  if (this->requiresHost == RequiresHostAndProtocol::YES) {
    maybeParsed = kj::Url::tryParse(url, kj::Url::REMOTE_HREF, urlOptions);
  } else {
    // We don't require a protocol nor hostname, but we accept them. The easiest way to implement
    // this is to parse relative to a dummy URL.
    static const kj::Url FAKE =
        kj::Url::parse("https://fake-host/", kj::Url::REMOTE_HREF, urlOptions);
    maybeParsed = FAKE.tryParseRelative(url);
  }

  KJ_IF_SOME(p, maybeParsed) {
    if (p.scheme != "http" && p.scheme != "https") {
      // A non-HTTP scheme was requested. We should probably throw an exception, but historically
      // we actually went ahead and passed `X-Forwarded-Proto: whatever` to FL, which it happily
      // ignored if the protocol specified was not "https". Whoops. Unfortunately, some workers
      // in production have grown dependent on the bug. We'll have to use a runtime versioning flag
      // to fix this.

      if (FeatureFlags::get(js).getFetchRefusesUnknownProtocols()) {
        // Backwards-compatibility flag not enabled, so just fail.
        JSG_FAIL_REQUIRE(TypeError, kj::str("Fetch API cannot load: ", url));
      }

      if (p.scheme != nullptr && '0' <= p.scheme[0] && p.scheme[0] <= '9') {
        // First character of the scheme is a digit. This is a weird case: Normally the KJ URL
        // parser would treat a scheme starting with a digit as invalid. But, due to a bug,
        // `tryParseRelative()` does NOT treat it as invalid. So, we know we took the branch above
        // that used `tryParseRelative()` above. In any case, later stages of the runtime will
        // definitely try to parse this URL again and will reject it at that time, producing an
        // internal error. We might as well throw a transparent error here instead so that we don't
        // log a garbage sentry alert.
        JSG_FAIL_REQUIRE(TypeError, kj::str("Fetch API cannot load: ", url));
      }

      // In preview, log a warning in hopes that people fix this.
      kj::StringPtr more = nullptr;
      if (p.scheme == "ws" || p.scheme == "wss") {
        // Include some extra text for ws:// and wss:// specifically, since this is the most common
        // mistake.
        more = " Note that fetch() treats WebSockets as a special kind of HTTP request, "
               "therefore WebSockets should use 'http:'/'https:', not 'ws:'/'wss:'.";
      } else if (p.scheme == "ftp") {
        // Include some extra text for ftp://, since we see this sometimes.
        more = " fetch() does not support the FTP protocol.";
      }
      IoContext::current().logWarning(
          kj::str("Worker passed an invalid URL to fetch(). URLs passed to fetch() must begin with "
                  "either 'http:' or 'https:', not '",
              p.scheme,
              ":'. Due to a historical bug, any "
              "other protocol used here will be treated the same as 'http:'. We plan to correct "
              "this bug in the future, so please update your Worker to use 'http:' or 'https:' for "
              "all fetch() URLs.",
              more));
    }

    return kj::mv(p);
  } else {
    JSG_FAIL_REQUIRE(TypeError, kj::str("Fetch API cannot load: ", url));
  }
}

}  // namespace workerd::api
