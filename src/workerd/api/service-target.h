// Copyright (c) 2017-2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#pragma once

#include <workerd/api/actor-call-retry.h>
#include <workerd/api/worker-rpc.h>
#include <workerd/io/io-channels.h>
#include <workerd/io/io-own.h>
#include <workerd/io/observer.h>
#include <workerd/io/trace.h>
#include <workerd/io/worker-interface.h>
#include <workerd/jsg/jsg.h>
#include <workerd/util/strong-bool.h>

#include <kj/compat/url.h>
#include <kj/function.h>
#include <kj/memory.h>
#include <kj/one-of.h>

namespace workerd::api {

class Socket;
struct SocketOptions;

// Whether a Fetcher is exempt from the `fetcher_rpc` compatibility gate that Fetcher::getRpcMethod
// applies, so its JSRPC wildcard resolves regardless of the worker's compatibility date.

// For fetchers a `cloudflare-internal:` wrapper module keeps private. An ungated wildcard makes
// every otherwise-missing property resolve to an RPC method, which user code can observe.
WD_STRONG_BOOL(RpcCompatGateBypassed);
WD_STRONG_BOOL(OmitUserSpan);

// Whether a service stub's target is an "in house" endpoint, an API provided by the Workers
// platform such as a KV namespace. See IoContext::getSubrequestChannel() for what it affects.
WD_STRONG_BOOL(InHouse);

// The destination of a service stub (`Fetcher` and its subclasses): the channel or client factory
// that requests made through the stub are sent to, and how they are sent. It is not a JavaScript
// object; the JS-facing stub owns one and forwards to it.
class ServiceTarget {
 public:
  // Called synchronously while constructing a WorkerInterface, after its outer dispatch span has
  // been opened but before SubrequestMetadata is consumed. Returning kj::none preserves the
  // factory's usual user span parent.
  using MakeUserSpanParent =
      kj::FunctionParam<kj::Maybe<SpanParent>(TraceContext& outerTraceContext)>;

  // Should we use a fake https base url if we lack a scheme+authority?
  enum class RequiresHostAndProtocol { YES, NO };

  // Used by Fetchers that use ad-hoc, single-use WorkerInterface instances, such as ones
  // created for Actors.
  //
  // Implementations that create HTTP connections should route through
  // IoContext::getSubrequestNoChecks() (or getSubrequest()) internally, to ensure external memory
  // adjustment and other subrequest accounting are applied.
  //
  // TODO(cleanup): Consider removing this in favor of `IoChannelFactory::SubrequestChannel`, which
  //   is almost the same thing.
  class OutgoingFactory {
   public:
    using MakeUserSpanParent = ServiceTarget::MakeUserSpanParent;

    struct Result {
      kj::Own<WorkerInterface> client;
      // Parents of the dispatch-site span (e.g. durable_object_subrequest) that the
      // caller can use to nest an inner operation span underneath. SpanParent holds an
      // owning refcount on the underlying SpanObserver, so these are independently
      // valid regardless of `client`'s lifetime. kj::none if no span was created.
      kj::Maybe<TraceContextParent> spanParents;
    };
    virtual Result newSingleUseClient(
        kj::Maybe<kj::String> cfStr, MakeUserSpanParent makeUserSpanParent) = 0;

    // Whether this factory dispatches to a Durable Object, and whether that target can create fresh
    // retry attempts. Actor calls are observed whether or not the target supports retries.
    virtual kj::Maybe<ActorCallTargetRetryable> getActorTargetRetryability() const {
      return kj::none;
    }

    bool supportsActorCallRetries() const {
      return getActorTargetRetryability().orDefault(ActorCallTargetRetryable::NO).toBool();
    }

    virtual void onActorCallRetry() {
      KJ_FAIL_REQUIRE("actor call retry requested from an unsupported Fetcher");
    }

    // The retry policy passed to `get()` when this factory's stub was minted, if any. None means
    // the runtime's default applies.
    virtual kj::Maybe<UserDefinedRetryPolicy> getUserDefinedRetryPolicy() const {
      return kj::none;
    }

    // Factories that support actor call retries override this method. The default rejects the
    // attempt rather than silently starting a new logical call.
    virtual Result newActorCallAttempt(kj::Maybe<kj::String> cfStr,
        ActorCallRetryState::Attempt attempt,
        MakeUserSpanParent makeUserSpanParent) {
      KJ_FAIL_REQUIRE("actor call attempt supplied to an unsupported Fetcher");
    }

    // Get a `SubrequestChannel` representing this Fetcher. This is used especially when the
    // Fetcher is being passed to another isolate.
    virtual kj::Rc<IoChannelFactory::SubrequestChannel> getSubrequestChannel() {
      // TODO(soon): Update all implementations and remove this default implementation.
      KJ_UNIMPLEMENTED("this Fetcher doesn't yet implement getSubrequestChannel()");
    }
  };

  // Used by Fetchers that obtain their HttpClient in a custom way, but which aren't tied
  // to a specific I/O context. The factory object moves with the isolate across threads and
  // contexts, and must work from any context.
  //
  // Same as OutgoingFactory: implementations that create HTTP connections should route through
  // IoContext::getSubrequestNoChecks() internally.
  class CrossContextOutgoingFactory {
   public:
    using MakeUserSpanParent = ServiceTarget::MakeUserSpanParent;

    virtual OutgoingFactory::Result newSingleUseClient(
        IoContext& context, kj::Maybe<kj::String> cfStr, MakeUserSpanParent makeUserSpanParent) = 0;

    virtual kj::Rc<IoChannelFactory::SubrequestChannel> getSubrequestChannel(IoContext& context) {
      // TODO(soon): Update all implementations and remove this default implementation.
      KJ_UNIMPLEMENTED("this Fetcher doesn't yet implement getSubrequestChannel()");
    }

    // A copy of this factory for the Fetcher's snapshotClone(), made and used outside any isolate
    // or IoContext. A factory whose state cannot be copied returns none, and the Fetcher does not
    // transfer through a startup snapshot.
    virtual kj::Maybe<kj::Own<CrossContextOutgoingFactory>> cloneForSnapshot() const {
      return kj::none;
    }
  };

  // `channel` is what to pass to IoContext::getSubrequestChannel() to get a WorkerInterface
  // representing this target. Note that different requests potentially have different client
  // objects because a WorkerInterface is a KJ I/O object and therefore tied to a thread.
  // Abstractly, within a worker instance, the same channel always refers to the same target, even
  // though the WorkerInterface object changes from request to request.
  //
  // If `requiresHost` is false, then requests to this target are allowed to specify a URL that
  // has no protocol or host.
  //
  // See InHouse for an explanation of `inHouse`.
  //
  // See RpcCompatGateBypassed for an explanation of `rpcCompatGateBypassed`. It is fixed at
  // construction so that a fetcher cannot be ungated after user code can already reach it.
  explicit ServiceTarget(uint channel,
      RequiresHostAndProtocol requiresHost,
      InHouse inHouse = InHouse::NO,
      RpcCompatGateBypassed rpcCompatGateBypassed = RpcCompatGateBypassed::NO)
      : channelOrClientFactory(channel),
        requiresHost(requiresHost),
        inHouse(inHouse),
        rpcCompatGateBypassed(rpcCompatGateBypassed) {}

  // A target bound to an IoChannelFactory::SubrequestChannel object rather than a numeric
  // channel. This target will inherently be bound to the current I/O context.
  explicit ServiceTarget(IoOwn<IoChannelFactory::SubrequestChannel> subrequestChannel,
      RequiresHostAndProtocol requiresHost = RequiresHostAndProtocol::YES,
      InHouse inHouse = InHouse::NO,
      RpcCompatGateBypassed rpcCompatGateBypassed = RpcCompatGateBypassed::NO)
      : channelOrClientFactory(kj::mv(subrequestChannel)),
        requiresHost(requiresHost),
        inHouse(inHouse),
        rpcCompatGateBypassed(rpcCompatGateBypassed) {}

  // `outgoingFactory` is used for targets that use ad-hoc WorkerInterface instances, such as ones
  // created for Actors.
  ServiceTarget(IoOwn<OutgoingFactory> outgoingFactory,
      RequiresHostAndProtocol requiresHost,
      InHouse inHouse = InHouse::NO)
      : channelOrClientFactory(kj::mv(outgoingFactory)),
        requiresHost(requiresHost),
        inHouse(inHouse) {}

  // `outgoingFactory` is used for targets that use ad-hoc WorkerInterface instances, but doesn't
  // require an IoContext
  ServiceTarget(kj::Own<CrossContextOutgoingFactory> outgoingFactory,
      RequiresHostAndProtocol requiresHost,
      InHouse inHouse = InHouse::NO)
      : channelOrClientFactory(kj::mv(outgoingFactory)),
        requiresHost(requiresHost),
        inHouse(inHouse) {}

  ServiceTarget(ServiceTarget&&) = default;
  KJ_DISALLOW_COPY(ServiceTarget);

  // Returns a `WorkerInterface` that is only valid for the lifetime of the current
  // `IoContext`.
  kj::Own<WorkerInterface> getClient(
      IoContext& ioContext, kj::Maybe<kj::String> cfStr, kj::ConstString operationName);

  // Result of getClient call that includes optional trace context
  struct ClientWithTracing {
    kj::Own<WorkerInterface> client;
    kj::Maybe<TraceContext> traceContext;
  };

  // Get client and optionally create trace context, all in one call.
  //
  // With `omitUserSpan`, the operation gets only an internal span, and the subrequest's user span
  // parent is the current user span.
  [[nodiscard]] ClientWithTracing getClientWithTracing(IoContext& ioContext,
      kj::Maybe<kj::String> cfStr,
      kj::ConstString operationName,
      OmitUserSpan omitUserSpan = OmitUserSpan::NO);

  [[nodiscard]] ClientWithTracing getClientWithTracing(IoContext& ioContext,
      kj::Maybe<kj::String> cfStr,
      kj::ConstString operationName,
      MakeUserSpanParent makeUserSpanParent,
      OmitUserSpan omitUserSpan = OmitUserSpan::NO);

  [[nodiscard]] ClientWithTracing getClientForActorCallAttempt(IoContext& ioContext,
      kj::Maybe<kj::String> cfStr,
      kj::ConstString operationName,
      ActorCallRetryState::Attempt attempt);

  [[nodiscard]] ClientWithTracing getClientForActorCallAttempt(IoContext& ioContext,
      kj::Maybe<kj::String> cfStr,
      kj::ConstString operationName,
      ActorCallRetryState::Attempt attempt,
      MakeUserSpanParent makeUserSpanParent);

  // Opens a JS RPC session to this target for one call, in the current IoContext.
  JsRpcClientProvider::ClientForOneCall getClientForOneCall(
      kj::Maybe<ActorCallRetryState::Attempt> actorCallAttempt);

  kj::Maybe<ActorCallTargetRetryable> getActorTargetRetryability();
  bool supportsActorCallRetries() {
    return getActorTargetRetryability().orDefault(ActorCallTargetRetryable::NO).toBool();
  }
  kj::Maybe<UserDefinedRetryPolicy> getUserDefinedRetryPolicy();
  void onActorCallRetry();

  // Get a SubrequestChannel representing this target.
  kj::Rc<IoChannelFactory::SubrequestChannel> getSubrequestChannel(IoContext& ioContext);

  // Wraps kj::Url::parse to take into account whether the target requires a host to be
  // specified on URLs, Fetcher-specific URL decoding options, and error handling.
  kj::Url parseUrl(jsg::Lock& js, kj::StringPtr url);

  bool isRpcCompatGateBypassed() const {
    return rpcCompatGateBypassed.toBool();
  }

  // What a copy of a target bound to a channel number is built from, for snapshotClone(). None
  // for one bound to a live channel or factory, or that registered a connect override.
  struct ChannelSnapshot {
    uint channel;
    RequiresHostAndProtocol requiresHost;
    InHouse inHouse;
    RpcCompatGateBypassed rpcCompatGateBypassed;
  };
  kj::Maybe<ChannelSnapshot> channelForSnapshot() const;

  // A copy of this target for a stub's snapshotClone(), made outside any IoContext: a channel
  // number, or a CrossContextOutgoingFactory that copies itself, with the port set by
  // setConnectOverridePort(). None if the target does not transfer through a startup snapshot,
  // which includes a target that registered its connect override.
  kj::Maybe<ServiceTarget> copyForSnapshot() const;

  // Opens a socket to the connection string override's `host:port` with the options passed to
  // connect(), for the global scope's connect overrides.
  using ConnectFn = kj::Function<jsg::Ref<Socket>(jsg::Lock&, jsg::Optional<SocketOptions>)>;

  // Set up a connection string override for a random `.workers.alt` host and the given port.
  // `connect` is what cloudflare:sockets's connect() calls for that address.
  void registerOverride(jsg::Lock& js, uint16_t overridePort, ConnectFn connect);

  // Sets the port of the connection string override before it is registered, for bindings whose
  // port is configured.
  void setConnectOverridePort(uint16_t overridePort) {
    port = overridePort;
  }

  kj::Maybe<uint16_t> getPortInternal() const {
    return port;
  }
  kj::Maybe<kj::StringPtr> getHostInternal() const {
    return host;
  }
  bool hasConnectOverride() const {
    return registeredConnectOverride;
  }

 private:
  [[nodiscard]] ClientWithTracing buildClient(IoContext& ioContext,
      kj::Maybe<kj::String> cfStr,
      kj::ConstString operationName,
      OmitUserSpan omitUserSpan = OmitUserSpan::NO);
  [[nodiscard]] ClientWithTracing buildClient(IoContext& ioContext,
      kj::Maybe<kj::String> cfStr,
      kj::ConstString operationName,
      MakeUserSpanParent makeUserSpanParent,
      OmitUserSpan omitUserSpan = OmitUserSpan::NO);

  // Wraps an OutgoingFactory result, nesting an inner operation span under the factory's outer
  // dispatch span when it created one. Factories that create no dispatch span
  // (result.spanParents == kj::none) yield no inner span and no trace context.
  [[nodiscard]] static ClientWithTracing wrapWithInnerSpan(OutgoingFactory::Result result,
      kj::ConstString operationName,
      OmitUserSpan omitUserSpan = OmitUserSpan::NO);

  kj::OneOf<uint,
      IoOwn<IoChannelFactory::SubrequestChannel>,
      kj::Own<CrossContextOutgoingFactory>,
      IoOwn<OutgoingFactory>>
      channelOrClientFactory;
  RequiresHostAndProtocol requiresHost;
  InHouse inHouse;

  // Generic stubs use the receiving isolate's compat flags. Wrapped bindings explicitly bypass
  // the gate while rebuilding their private inner fetcher.
  const RpcCompatGateBypassed rpcCompatGateBypassed = RpcCompatGateBypassed::NO;

  // The connection string override is lazily initialized (when ctx.mapVirtualHost is invoked for
  // the fetcher or when host is accessed for ExtendedFetcher), so the host/port may be none.
  bool registeredConnectOverride = false;
  kj::Maybe<kj::String> host;
  kj::Maybe<uint16_t> port;
};

// An object that holds a ServiceTarget for a service stub: for a C++ stub, the stub itself. It
// must not move or be destroyed while a kj::Ptr to it is alive.
class ServiceTargetHolder: public kj::PtrTarget {
 public:
  virtual ServiceTarget& getServiceTarget() = 0;

  kj::Ptr<ServiceTargetHolder> addServiceTargetHolderPtr() {
    return addPtrToThis();
  }

 protected:
  ~ServiceTargetHolder() noexcept(false) = default;
};

// The parent of a service stub's RPC properties (JsRpcProperty). It forwards to the stub's
// ServiceTarget, so the stub need not be a JsRpcClientProvider itself, nor a C++ object at all.
//
// It holds the stub's object, which keeps the target alive, and reaches the target only through
// the holder inside that object. JSG_RESOURCE_TYPE gives it GC tracing and heap snapshot support;
// no isolate registers the type, so JavaScript never sees it.
class ServiceStubRpcProvider final: public JsRpcClientProvider {
 public:
  // `holder` must be part of `owner`, so that `owner` keeps it alive.
  ServiceStubRpcProvider(jsg::Ref<jsg::Object> owner, kj::Ptr<ServiceTargetHolder> holder)
      : owner(kj::mv(owner)),
        holder(kj::mv(holder)) {}

  kj::Maybe<ActorCallTargetRetryable> getActorTargetRetryability() override {
    return holder->getServiceTarget().getActorTargetRetryability();
  }
  void onActorCallRetry() override {
    holder->getServiceTarget().onActorCallRetry();
  }
  kj::Maybe<UserDefinedRetryPolicy> getUserDefinedRetryPolicy() override {
    return holder->getServiceTarget().getUserDefinedRetryPolicy();
  }
  ClientForOneCall getClientForOneCall(
      jsg::Lock& js, kj::Maybe<ActorCallRetryState::Attempt> actorCallAttempt) override {
    return holder->getServiceTarget().getClientForOneCall(kj::mv(actorCallAttempt));
  }
  kj::LiteralStringConst getRpcTargetKind() override {
    return "fetcher"_kjc;
  }

  JSG_RESOURCE_TYPE(ServiceStubRpcProvider) {}

  void visitForMemoryInfo(jsg::MemoryTracker& tracker) const {
    tracker.trackField("owner", owner);
  }

 private:
  jsg::Ref<jsg::Object> owner;
  kj::Ptr<ServiceTargetHolder> holder;

  void visitForGc(jsg::GcVisitor& visitor) {
    visitor.visit(owner);
  }
};

}  // namespace workerd::api
