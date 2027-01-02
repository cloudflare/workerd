// Copyright (c) 2017-2022 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#pragma once

#include <workerd/io/actor-id.h>
#include <workerd/io/compatibility-date.capnp.h>
#include <workerd/io/frankenvalue.h>
#include <workerd/io/io-util.h>
#include <workerd/io/trace.h>
#include <workerd/io/worker-interface.capnp.h>
#include <workerd/io/worker-source.h>
#include <workerd/util/strong-bool.h>

#include <capnp/capability.h>  // for Capability
#include <kj/debug.h>
#include <kj/string.h>

namespace kj {
class HttpClient;
class Network;
}  // namespace kj

namespace workerd {

class WorkerInterface;

// Indicates whether the target worker of a stub had the `allow_irrevocable_stub_storage` compat
// flag enabled when the stub was minted. Only stubs minted from `ctx.exports` ("loopback")
// bindings of a flag-enabled worker are `Persistent::YES`; everything else is `Persistent::NO`.
// A `Persistent::YES` channel/token may be stored in long-term storage; `Persistent::NO` may not.
WD_STRONG_BOOL(Persistent);
WD_STRONG_BOOL(ReresolveActorPipeline);

// Whether an actor request is a retry of an earlier attempt.
WD_STRONG_BOOL(IsActorRetry);

// Whether the sender's enforce gate is enabled for this logical call.
WD_STRONG_BOOL(ActorRetryGateEnabled);

// Whether a request comes from the work of a Durable Object being handed off
// (`SubrequestMetadata::fromHandoff`).
WD_STRONG_BOOL(FromHandoff);

// Interface for talking to the Cache API. Needs to be declared here so that IoContext can
// contain it.
class CacheClient {
 public:
  struct SubrequestMetadata {
    // The `request.cf` blob, JSON-encoded.
    kj::Maybe<kj::String> cfBlobJson;

    // Specifies the parent span for the subrequest for tracing purposes.
    SpanParent parentSpan;

    // Serialized JSON value to pass in ew_compat field of control header to FL. This has the same
    // semantics as the field in IoChannelFactory::SubrequestMetadata.
    kj::Maybe<kj::String> featureFlagsForFl;

    // User span parent for trace propagation, as in IoChannelFactory::SubrequestMetadata.
    SpanParent userSpanParent = SpanParent(nullptr);
  };

  // Get the default namespace, i.e. the one that fetch() will use for caching.
  //
  // The returned client is intended to be used for one request.
  virtual kj::Own<kj::HttpClient> getDefault(SubrequestMetadata metadata) = 0;

  // Get an HttpClient for the given cache namespace.
  virtual kj::Own<kj::HttpClient> getNamespace(kj::StringPtr name, SubrequestMetadata metadata) = 0;
};

// A timer instance, used to back Date.now(), setTimeout(), etc. This object may implement
// Spectre mitigations.
class TimerChannel {
 public:
  // Call each time control enters the isolate to set up the clock.
  virtual void syncTime() = 0;

  // Return the current time. `clockClamp` is the earliest timeout deadline on the active input-gate
  // scope, including fired timers whose callbacks have not completed. At callback delivery it is
  // the delivered timer's own deadline. Implementations performing Spectre mitigations should clamp
  // to this value. IoContext preserves monotonicity across scope changes, where a parent scope can
  // have deadlines older than the time observed in its child.
  virtual kj::Date now(kj::Maybe<kj::Date> clockClamp = kj::none) = 0;

  // Returns a promise that resolves once `now() >= when`.
  virtual kj::Promise<void> atTime(kj::Date when) = 0;

  // Returns a promise that resolves after some time. This is intended to be used for implementing
  // time limits on some sort of operation, not for implementing application-driven timing, as it does
  // not implement any Spectre mitigations.
  virtual kj::Promise<void> afterLimitTimeout(kj::Duration t) = 0;

  // Returns the precise monotonic time used to calculate deadlines for afterLimitTimeout().
  virtual kj::TimePoint nowForLimitTimeout() {
    return kj::systemPreciseMonotonicClock().now();
  }

  // Returns a promise that resolves at an absolute deadline on the same clock as
  // nowForLimitTimeout().
  virtual kj::Promise<void> atLimitTimeout(kj::TimePoint deadline) {
    auto now = nowForLimitTimeout();
    if (deadline <= now) return kj::READY_NOW;
    return afterLimitTimeout(deadline - now);
  }
};

class WorkerStubChannel;
struct DynamicWorkerSource;

// TLS metadata associated with a logical socket. Presence of this object means the transport
// reported TLS, even when none of the optional properties are present.
struct SocketTlsInfo {
  // Unverified server name offered in the client's TLS ClientHello. Absent when the ClientHello
  // did not carry SNI.
  jsg::Optional<kj::String> sni;

  JSG_STRUCT(sni);
  JSG_STRUCT_TS_OVERRIDE(SocketTlsInfo);

  SocketTlsInfo clone() const {
    return SocketTlsInfo{
      .sni = sni.clone(),
    };
  }

  static SocketTlsInfo fromCapnp(rpc::SocketTlsInfo::Reader reader) {
    SocketTlsInfo info;
    if (reader.hasSni()) {
      info.sni = kj::str(reader.getSni());
    }
    return info;
  }

  void toCapnp(rpc::SocketTlsInfo::Builder builder) const {
    KJ_IF_SOME(value, sni) {
      builder.setSni(value);
    }
  }
};

// Each IoContext has a set of "channels" on which outgoing I/O can be initiated. All outgoing
// I/O occurs through these channels. Think of these kind of like file descriptors. They are
// often associated with bindings.
//
// For example, any call to fetch() uses a subrequest channel. The global fetch() specifically
// uses subrequest channel zero. Each service binding (aka worker-to-worker binding) is assigned
// a unique subrequest channel number, and calling `binding.fetch()` sends the request to the
// given channel.
//
// While most channels are SubrequestChannels, other channel types exist to handle I/O that is
// not subrequest-shaped. For example, a Workers Analytics Engine binding uses a logging channel.
//
// Note that each type of channel has its own number space. That is, subrequest channel 5 and
// logging channel 5 are not related.
//
// The reason we have channels, rather than binding API objects directly holding the I/O objects,
// is because binding API objects live across multiple requests, but the I/O objects may differ
// from request to request.
//
// This class encapsulates all outgoing I/O that a Worker can perform. It does not cover incoming
// I/O, i.e. the event that started the Worker. If IoChannelFactory is implemented such that
// all methods throw exceptions, then the Worker will be completely unable to communicate with
// anything in the world except for the client -- this is a useful property for sandboxing!
class IoChannelFactory: public virtual kj::Refcounted {
 public:
  enum class EvictWebSocketMode {
    HIBERNATE,
    CLOSE,
  };

  // Opaque, IoContext-independent handle that knows how to construct a channel token referring to
  // the current entrypoint ("self"). Used to implement `ctx.restore()`: the implementation of
  // `ctx.restore()` passes this back into `makeRestored*()` so that the resulting restored channel
  // can build a token chaining back to the current entrypoint.
  //
  // This is intentionally an empty interface. It is only ever consumed by the `makeRestored*()`
  // implementation belonging to the same runtime, which downcasts it to a runtime-specific
  // subtype.
  //
  // Token construction is deferred until actually needed, so that we avoid wasted work when
  // `ctx.restore()` is never used, and so that any exceptions thrown while constructing the token
  // surface only when the token is genuinely required.
  class SelfTokenFactory: public kj::Refcounted {};

  // The sender-selected retry token and retry flag for one logical actor call attempt.
  struct ActorRetryRequestMetadata {
    uint64_t nonce;
    kj::Date createdAt;
    IsActorRetry isRetry;
    ActorRetryGateEnabled retryGateEnabled;
  };

  // Contains metadata attached to an outgoing subrequest from a worker, independent of the type
  // of request.
  struct SubrequestMetadata {
    // The `request.cf` blob, JSON-encoded.
    kj::Maybe<kj::String> cfBlobJson;

    // Specifies the parent span for the subrequest for tracing purposes.
    SpanParent parentSpan = SpanParent(nullptr);

    // User Span Parent for trace propagation. Call toSpanContext() to serialize.
    SpanParent userSpanParent = SpanParent(nullptr);

    // Serialized JSON value to pass in ew_compat field of control header to FL. If this subrequest
    // does not go directly to FL, this value is ignored. Flags marked with `$neededByFl` in
    // `compatibility-date.capnp` end up here.
    kj::Maybe<kj::String> featureFlagsForFl;

    // Timestamp for when a subrequest is started. (ms since the Unix Epoch)
    double startTime = dateNow();

    // If the subrequest was originally made on a channel that was itself created by calling a
    // `[restore]()` method on some other service, `restoredSelfTokenFactory` is able to construct a
    // token referring to that channel. In the case that the target is a dynamic worker or facet
    // (contexts which aren't inherently tokenizeable), then `restoredSelfTokenFactory` is
    // appropriate to pass down to the IoContext as the `selfTokenFactory`, for use by the
    // implementation of `ctx.restore()`, so that it can determine its own base token.
    kj::Maybe<kj::Rc<SelfTokenFactory>> restoredSelfTokenFactory;

    // Present when the caller classified this as a retry-eligible actor request and selected its
    // logical-call token.
    kj::Maybe<ActorRetryRequestMetadata> actorRetryRequestMetadata;

    // Set on an attempt of an actor call whose caller sends it again if it fails before it reaches
    // the actor (`REQUEST_NOT_DELIVERED_TO_ACTOR_DETAIL_ID`), and the caller can still do so: a
    // failure the caller sees at a time `t` before this one, by `kj::systemPreciseMonotonicClock()`,
    // is sent again, and the retry has at least the time from `t` to this one to finish.
    kj::Maybe<kj::TimePoint> actorRetryBy;

    // A hibernatable WebSocket event wakes an actor over a loopback that outlives it. With no live
    // actor owning the manager, the pipeline that loopback holds can name a version that is no
    // longer current, so runtimes with mutable actor code should re-resolve it from its script ID.
    ReresolveActorPipeline reresolveActorPipeline = ReresolveActorPipeline::NO;

    // True if this request was started on a channel that was reconstructed from a stored
    // ("persistent") stub. The target worker re-verifies that it still has the
    // `allow_irrevocable_stub_storage` compat flag enabled; if not, it rejects the request. See
    // `WorkerEntrypoint::construct()`.
    Persistent fromPersistentStub = Persistent::NO;

    // The draining cluster node that sent this request on to a peer, which may pass it on further.
    // As that node is letting its Durable Objects go, the peers do not route the request back there
    // on a route from before its handoff.
    kj::Maybe<kj::String> forwardedBy;

    // Whether the work of a Durable Object being handed off made this request, directly or through
    // other Durable Objects' requests. A cluster node handing an object off admits such requests
    // to it, and holds the others until the object has moved.
    FromHandoff fromHandoff = FromHandoff::NO;

    // The Durable Objects whose work made this request, directly or through other Durable Objects'
    // requests, named as the server names them. A cluster node also admits a request to an object
    // it hands off if one of these is an object it hands off.
    kj::Array<kj::String> causedBy;

    // Address of the client as IP:port on whose behalf this request is being made.
    kj::Maybe<kj::String> clientAddress;
  };

  // Parameters that can influence the version of a worker that is used to serve a subrequest.
  struct VersionRequest {
    // Request a version within the given cohort.
    kj::Maybe<kj::String> cohort;

    VersionRequest clone() const {
      return {
        .cohort = cohort.map([](const kj::String& s) { return kj::str(s); }),
      };
    }
  };

  virtual kj::Own<WorkerInterface> startSubrequest(uint channel, SubrequestMetadata metadata) = 0;

  // Get a Cap'n Proto RPC capability. Various binding types are backed by capabilities.
  //
  // Note that some other channel types, like actor channels, may actually be wrappers around
  // capability channels, and so may share the same channel number space, but this shouldn't be
  // assumed.
  virtual capnp::Capability::Client getCapability(uint channel) = 0;

  // Get a CacheClient, used to implement the Cache API.
  virtual kj::Own<CacheClient> getCache() = 0;

  // Get the singleton timer instance, used to back Date.now(), setTimeout(), etc. This object
  // may implement Spectre mitigations.
  virtual TimerChannel& getTimer() = 0;

  // Write a log message to a logfwdr channel. Each log binding has its own channel number.
  //
  // The IoChannelFactory already knows which member of the overall message union is expected to
  // be filled in for this channel. That member will be initialized as a pointer, and then
  // `buildMessage` will be invoked to fill in the pointer's content. The callback is always
  // executed immediately, before `writeLogfwdr()` returns a promise.
  virtual kj::Promise<void> writeLogfwdr(
      uint channel, kj::FunctionParam<void(capnp::AnyPointer::Builder)> buildMessage) = 0;

  enum ChannelTokenUsage {
    // Token is to be sent over RPC and hence will be converted back into a SubrequestChannel
    // soon. Such tokens have limited lifetime but are otherwise irrevocable.
    RPC,

    // Token is to be stored in long-term storage. At present this must only be allowed to be
    // used in workers that have the allow_irrevocable_stub_storage compat flag (checked by the
    // caller). In the future the format for such tokens will change.
    STORAGE,
  };

  // Base class for all channel types that can be tokenized, e.g. SubrequestChannel,
  // ActorClassChannel.
  class TokenizableChannel: public virtual kj::Refcounted, public Frankenvalue::CapTableEntry {
   public:
    kj::Own<CapTableEntry> clone() override final {
      return kj::addRef(*this);
    }

    // Returns a new strong reference to this channel, typed as the static type of the receiver.
    auto addRef(this auto& self) {
      return self.addRefToThis();
    }

    // Throws a JSG error if an object backed by this channel should not be serialized and passed
    // to other workers. The default implementation throws a generic error, but subclasses may
    // specialize with better errror messages -- or override to just return in order to permit the
    // serialization.
    //
    // This check is necessary especially in workerd in order to block serialization of types that,
    // in production, would be difficult or impossible to serialize. In particular,
    // dynamically-loaded workers cannot be serialized because the system does not know how to
    // reconstruct a dynamically-loaded worker from scratch.
    //
    // TODO(cleanup): Maybe we can remove this by having everyone call getToken() as a way to check
    //   transferrability, even in cases where we don't necessarily use the token?
    virtual void requireAllowsTransfer() = 0;

    // Get a token representing this TokenizableChannel which can be converted back into a
    // channel object using `IoChannelFactory::*FromToken()`. This is a convenience wrapper around
    // getTokenMaybeSync() for callers that don't care about the synchronous optimization.
    kj::Promise<kj::Array<byte>> getToken(ChannelTokenUsage usage);

    // Like getToken() but may return the token synchronously. This is what subclasses must
    // implement. The synchronous optimization is important because there is significant additional
    // overhead in the RPC system when the token cannot be created synchronously (need to use
    // ExternalPusher to send a DelayedChannelToken).
    virtual kj::OneOf<kj::Array<byte>, kj::Promise<kj::Array<byte>>> getTokenMaybeSync(
        ChannelTokenUsage usage) = 0;

    // If this TokenizableChannel is just a wrapper around a promise for some later
    // TokenizableChannel, return the inner channel -- synchronously if the promise has resolved
    // already, otherwise asynchronously.
    //
    // The resolved channel is *always* the same kind (e.g. SubrequestChannel) as this one, so can
    // be safely downcast without a runtime check.
    //
    // Note that the various `IoChannelFactory` methods that take `props` or `env` objects all
    // automatically resolve all channel objects *before* passing off to the underlying
    // implementation. In the internal codebase, implementations end up needing to downcast these
    // objects to implementation-specific types, and handling the need to call getResolved()
    // in every use case would be painful, so it is taken care of in this layer.
    //
    // Default implementation returns self.
    virtual kj::OneOf<kj::Rc<TokenizableChannel>, kj::Promise<kj::Rc<TokenizableChannel>>>
    getResolved() {
      return addRefToThis();
    }
  };

  // Object representing somehere where generic workers subrequests can be sent. Multiple requests
  // may be sent. This is an I/O type so it is only valid within the `IoContext` where it was
  // created.
  class SubrequestChannel: public TokenizableChannel {
   public:
    // Start a new request to this target.
    //
    // Note that not all `metadata` properties make sense here, but it didn't seem worth defining
    // a new struct type. `cfBlobJson` and `parentSpan` make sense, but `featureFlagsForFl` and
    // `dynamicDispatchTarget` do not.
    //
    // Note that the caller is expected to keep the SubrequestChannel alive until it is done with
    // the returned WorkerInterface.
    virtual kj::Own<WorkerInterface> startRequest(SubrequestMetadata metadata) = 0;

    // Test-only: forcibly evict the target of this channel from its isolate, simulating the
    // runtime tearing it down when it goes idle. For a Durable Object stub this destroys the actor
    // instance while durable storage survives, so the next request rebuilds it. Depending on
    // webSocketMode, hibernatable WebSockets are either hibernated first or closed. Only channels
    // that point at an actor support this; others throw.
    //
    // Throws if the target Durable Object is not currently running (never instantiated, or
    // already evicted/hibernated).
    virtual kj::Promise<void> evictForTest(EvictWebSocketMode webSocketMode) {
      JSG_FAIL_REQUIRE(Error, "evict() can only be used on a Durable Object stub.");
    }
  };

  // Obtain an object representing a particular subrequest channel.
  //
  // getSubrequestChannel(i).startRequest(meta) is exactly equivalent to startSubrequest(i, meta).
  // The reason to use this instead is when the channel is not necessarily going to be used to
  // start a subrequest immediately, but instead is going to be passed around as a capability.
  //
  // `props` and `versionRequest` can only be specified if this is a loopback channel (i.e. from
  // ctx.exports). For any other channel, they will throw.
  //
  // `persistent` records whether the current (target) worker had `allow_irrevocable_stub_storage`
  // enabled. For loopback channels this is the channel's persistent bit; non-loopback callers pass
  // `Persistent::NO`.
  //
  // The non-virtual method dispatches to getSubrequestChannelResolved(), but only after resolving
  // all channels embedded in `props` (that is, calling `getResolved()` on all of them, waiting
  // for the resolutions if necessary, and replacing the caps with the resolutions).
  //
  // TODO(cleanup): Consider getting rid of `startSubrequest()` in favor of this.
  kj::Rc<SubrequestChannel> getSubrequestChannel(uint channel,
      kj::Maybe<Frankenvalue> props = kj::none,
      kj::Maybe<VersionRequest> versionRequest = kj::none,
      Persistent persistent = Persistent::NO);

  // Underlying implementation of getSubrequestChannel(). The implementation can assume that `props`
  // contains strictly resolved channels.
  virtual kj::Rc<SubrequestChannel> getSubrequestChannelResolved(uint channel,
      kj::Maybe<Frankenvalue> props,
      kj::Maybe<VersionRequest> versionRequest,
      Persistent persistent) = 0;

  // ActorChannel used to be its own type, but no longer is.
  // TODO(cleanup): Update all references.
  using ActorChannel = SubrequestChannel;

  // Get an actor stub from the given namespace for the actor with the given ID.
  //
  // `id` must have been constructed using one of the `ActorIdFactory` instances corresponding to
  // one of the worker's bindings, however it doesn't necessarily have to be from the the correct
  // `ActorIdFactory` -- if it's from some other factory, the method will throw an appropriate
  // exception.
  //
  // `persistent` records whether stubs minted from this namespace may be stored in long-term
  // storage. This is `Persistent::YES` only when the namespace is a `ctx.exports` self-binding of a
  // worker that has `allow_irrevocable_stub_storage` enabled; regular env bindings pass
  // `Persistent::NO`.
  virtual kj::Rc<ActorChannel> getGlobalActor(uint channel,
      const ActorIdFactory::ActorId& id,
      kj::Maybe<kj::String> locationHint,
      ActorGetMode mode,
      bool enableReplicaRouting,
      ActorRoutingMode routingMode,
      SpanParent parentSpan,
      kj::Maybe<ActorVersion> version,
      Persistent persistent = Persistent::NO) = 0;

  // Get an actor stub from the given namespace for the actor with the given name.
  virtual kj::Rc<ActorChannel> getColoLocalActor(
      uint channel, kj::StringPtr id, SpanParent parentSpan) = 0;

  // ActorClassChannel is a reference to an actor class in another worker. This class acts as a
  // token which can be passed into other interfaces that might use the actor class, particularly
  // Worker::Actor::FacetManager.
  class ActorClassChannel: public TokenizableChannel {
   public:
    // This class has no functional methods, since it serves as a token to be passed to other
    // interfaces (namely the facets API).
  };

  // Get an actor class binding corresponding to the given channel number.
  //
  // `props` can only be specified if this is a loopback channel (i.e. from ctx.exports). For any
  // other channel, it will throw.
  //
  // `persistent` records whether the current (target) worker had `allow_irrevocable_stub_storage`
  // enabled. For loopback channels this is the channel's persistent bit; non-loopback callers pass
  // `Persistent::NO`.
  //
  // The non-virtual method dispatches to getActorClassResolved(), but only after resolving
  // all channels embedded in `props` (that is, calling `getResolved()` on all of them, waiting
  // for the resolutions if necessary, and replacing the caps with the resolutions).
  kj::Rc<ActorClassChannel> getActorClass(uint channel,
      kj::Maybe<Frankenvalue> props = kj::none,
      Persistent persistent = Persistent::NO);

  // Underlying implementation of getActorClass(). The implementation can assume that `props`
  // contains strictly resolved channels.
  virtual kj::Rc<ActorClassChannel> getActorClassResolved(
      uint channel, kj::Maybe<Frankenvalue> props, Persistent persistent) = 0;

  // RpcChannel points at a persistent RpcTarget implemented by some other worker. "Persistent"
  // means it can be saved as a channel token and restored later, recreating the same object,
  // possibly in an entirely new isolate.
  class RpcChannel: public TokenizableChannel {
   public:
    struct Session {
      rpc::JsRpcTarget::Client cap;

      // Cancelling this terminates the session. Typically you should pass this to
      // ioContext.addTask(), so that it is canceled naturally if the parent context is canceled.
      kj::Promise<void> task;
    };

    // Restoring the channel opens a fresh JS RPC session to the persistent target.
    virtual Session restore() = 0;
  };

  virtual kj::Rc<RpcChannel> getRpcChannel(uint channel) {
    KJ_UNIMPLEMENTED("This runtime doesn't support RPC channels.");
  }

  // Aborts all actors except those in namespaces marked with `preventEviction`.
  virtual void abortAllActors(kj::Maybe<kj::Exception&> reason) {
    KJ_UNIMPLEMENTED("Only implemented by single-tenant workerd runtime");
  }

  // Aborts all actors, cancels all alarms, and deletes all underlying storage for evictable
  // namespaces. After this, DOs can be recreated with clean state. Useful for test isolation.
  virtual void deleteAllActors(kj::Maybe<kj::Exception&> reason) {
    KJ_UNIMPLEMENTED("Only implemented by single-tenant workerd runtime");
  }

  // Test-only: gracefully evict every currently-running actor in the evictable namespaces this
  // worker can address, simulating idle teardown. Unlike abortAllActors(), this leaves durable
  // storage intact, so DOs rebuild on their next request. Depending on webSocketMode, hibernatable
  // WebSockets are either hibernated first or closed. Actors that aren't currently running are
  // skipped (no error).
  virtual kj::Promise<void> evictAllActorsForTest(EvictWebSocketMode webSocketMode) {
    KJ_UNIMPLEMENTED("Only implemented by single-tenant workerd runtime");
  }

  // In workerd, the handler aborts the process (unless used on a dynamic
  // worker). In the edge runtime it will condemn and terminate the current
  // isolate.
  virtual void abortIsolate(kj::StringPtr reason) = 0;

  // Use a dynamic Worker loader binding to obtain an Worker by name. If name is null, or if the named Worker doesn't already exist, the callback will be called to fetch the source code from which the Worker should be created.
  virtual kj::Own<WorkerStubChannel> loadIsolate(uint loaderChannel,
      kj::Maybe<kj::String> name,
      kj::Function<kj::Promise<DynamicWorkerSource>()> fetchSource) {
    JSG_FAIL_REQUIRE(Error, "Dynamic worker loading is not supported by this runtime.");
  }

  // Get the network for connecting to workerd debug ports.
  // This is used by the workerdDebugPort binding to connect to remote workerd instances.
  virtual kj::Network& getWorkerdDebugPortNetwork() {
    JSG_FAIL_REQUIRE(Error, "WorkerdDebugPort bindings are not supported by this runtime.");
  }

  // Get direct access to the current workerd process's debug port interface.
  virtual rpc::WorkerdDebugPort::Client getWorkerdDebugPort() {
    JSG_FAIL_REQUIRE(Error, "WorkerdDebugPort bindings are not supported by this runtime.");
  }

  // Converts a token created with {SubrequestChannel,ActorClassChannel}::getToken() back into a
  // live channel. Default implementations throw.
  virtual kj::Rc<SubrequestChannel> subrequestChannelFromToken(
      ChannelTokenUsage usage, kj::ArrayPtr<const byte> token);
  virtual kj::Rc<ActorClassChannel> actorClassFromToken(
      ChannelTokenUsage usage, kj::ArrayPtr<const byte> token);
  virtual kj::Rc<RpcChannel> rpcChannelFromToken(
      ChannelTokenUsage usage, kj::ArrayPtr<const byte> token);

  // Overloads which accept a promise. Any attempts to use the channel will have to wait for the
  // token to arrive first, but this should be transparent.
  kj::Rc<SubrequestChannel> subrequestChannelFromToken(
      ChannelTokenUsage usage, kj::Promise<kj::Array<byte>> token);
  kj::Rc<ActorClassChannel> actorClassFromToken(
      ChannelTokenUsage usage, kj::Promise<kj::Array<byte>> token);
  kj::Rc<RpcChannel> rpcChannelFromToken(
      ChannelTokenUsage usage, kj::Promise<kj::Array<byte>> token);

  // Create a SubrequestChannel or RpcChannel representing the value returned by the
  // `[restore]()` method of the current entrypoint. `selfTokenFactory` is able to construct a
  // token referring to the current entrypoint (get this from `IoContext::getSelfTokenFactory()`).
  // These are called in the implementation of `ctx.restore()`. The returned channel's getToken()
  // will return a token of type `restored`.
  //
  // For `makeRestoredSubrequestChannel()`, the returned channel passes through all other calls
  // to `inner`, which should be the channel constructed by the original call to `[restore]()`.
  // The restoration process is only invoked when the token has been serialized and then restored.
  //
  // For `makeRestoredRpcChannel()`, the returned channel is expected to be paired with an
  // already-live `JsRpcTarget::Client`. Each call to its restore() method will actually perform
  // the restoration process again.
  // `persistent` is the `allow_irrevocable_stub_storage` flag of the worker invoking
  // `ctx.restore()`. It is ANDed with the vendor (self-token) bit to determine whether the
  // resulting restored stub may be stored.
  kj::Rc<SubrequestChannel> makeRestoredSubrequestChannel(kj::Rc<SelfTokenFactory> selfTokenFactory,
      Frankenvalue restoreParams,
      kj::Rc<SubrequestChannel> inner,
      Persistent persistent);
  kj::Rc<RpcChannel> makeRestoredRpcChannel(
      kj::Rc<SelfTokenFactory> selfTokenFactory, Frankenvalue restoreParams, Persistent persistent);

  // Similar to how `getSubrequestChannel()` is implemented in terms of
  // `getSubrequestChannelResolved()`, these also have "resolved" versions. The non-virtual
  // version first resolves all capabilities in `restoreParams`, then forwards.
  virtual kj::Rc<SubrequestChannel> makeRestoredSubrequestChannelResolved(
      kj::Rc<SelfTokenFactory> selfTokenFactory,
      Frankenvalue restoreParams,
      kj::Rc<SubrequestChannel> inner,
      Persistent persistent);
  virtual kj::Rc<RpcChannel> makeRestoredRpcChannelResolved(
      kj::Rc<SelfTokenFactory> selfTokenFactory, Frankenvalue restoreParams, Persistent persistent);
};

// ResourceLimits provides a means to control the resource allocation for a worker stage via a
// set of optionally overridden parameters.
struct ResourceLimits {
  jsg::Optional<uint32_t> cpuMs;
  jsg::Optional<uint32_t> subRequests;

  JSG_STRUCT(cpuMs, subRequests);

  ResourceLimits clone() const {
    return {cpuMs, subRequests};
  }
};

// Represents a dynamically-loaded Worker to which requests can be sent.
//
// This object is returned before the Worker actually loads, so if any errors occur while loading,
// any requests sent to the Worker will fail, propagating the exception.
class WorkerStubChannel: public kj::Refcounted {
 public:
  // As with IoChannelFactory::getSubrequestChannel(), the non-virtual method waits for `props` to
  // resolve first, then calls the virtual method.
  kj::Rc<IoChannelFactory::SubrequestChannel> getEntrypoint(
      kj::Maybe<kj::String> name, Frankenvalue props, kj::Maybe<ResourceLimits> limits);
  virtual kj::Rc<IoChannelFactory::SubrequestChannel> getEntrypointResolved(
      kj::Maybe<kj::String> name, Frankenvalue props, kj::Maybe<ResourceLimits> limits) = 0;

  // As with IoChannelFactory::getActorClass(), the non-virtual method waits for `props` to
  // resolve first, then calls the virtual method.
  kj::Rc<IoChannelFactory::ActorClassChannel> getActorClass(
      kj::Maybe<kj::String> name, Frankenvalue props, kj::Maybe<ResourceLimits> limits);
  virtual kj::Rc<IoChannelFactory::ActorClassChannel> getActorClassResolved(
      kj::Maybe<kj::String> name, Frankenvalue props, kj::Maybe<ResourceLimits> limits) = 0;

  // TODO(someday): Allow caller to enumerate entrypoints?
};

// Source code needed to dynamically load a Worker.
struct DynamicWorkerSource {
  WorkerSource source;
  CompatibilityFlags::Reader compatibilityFlags;

  kj::Maybe<ResourceLimits> limits;

  // `env` object to pass to the loaded worker. Can contain anything that can be serialized to
  // a `Frankenvalue` (which should eventually include all binding types, RPC stubs, etc.).
  Frankenvalue env;

  // Where should global fetch() (and connect()) be sent?
  kj::Maybe<kj::Rc<IoChannelFactory::SubrequestChannel>> globalOutbound;

  // Tail workers that should receive tail events for invocations of the dynamic worker.
  kj::Array<kj::Rc<IoChannelFactory::SubrequestChannel>> tails;
  kj::Array<kj::Rc<IoChannelFactory::SubrequestChannel>> streamingTails;

  // Owns any data structures pointed into by the other members. (E.g. `source` contains a lot of
  // `StringPtr`s; `ownContent` owns the backing buffer for them.)
  kj::Own<void> ownContent;

  // Indicates whether ownContent is holding onto a Cap'n Proto RPC response. This is important
  // to know because such an RPC response must be destroyed on the same thread where it was
  //  created, and generally should be destroyed "relatively soon", not kept around forever. If
  //  this is false, then it is perfectly safe to transfer ownership of ownContent between threads
  //  and keep it alive indefinitely long.
  bool ownContentIsRpcResponse = true;

  // Clone the DynamicWorkerSource. Caller must provide a new reference to use as `ownContent`,
  // which must be a refcount on the same content since the pointers will not be updated. Note
  // that if `ownContentIsRpcResponse` is false, then `ownContent` could be passed off to other
  // threads and as such the refcount had better be atomic.
  DynamicWorkerSource clone(kj::Own<void> newOwnContent) {
    return {
      .source = source.clone(),
      .compatibilityFlags = compatibilityFlags,
      .limits = limits.map([](auto& limits) { return limits.clone(); }),
      .env = env.clone(),
      .globalOutbound = globalOutbound.clone(),
      .tails = KJ_MAP(t, tails) { return t.addRef(); },
      .streamingTails = KJ_MAP(t, streamingTails) { return t.addRef(); },
      .ownContent = kj::mv(newOwnContent),
      .ownContentIsRpcResponse = ownContentIsRpcResponse,
    };
  }

  // Walks through all channels in `env` and other properties and ensures that they point at
  // resolved objects by calling their `getResolved()` methods.
  kj::Promise<void> ensureAllResolved();
};

// A Frankenvalue::CapTableEntry which directly references a numbered I/O channel. This is ONLY
// valid to use when the `Frankenvalue` is being deserialized as the `env` object of an isolate.
// The caller should use frankenvalue.rewriteCaps() to rewrite the cap table entries into
// IoChannelCapTableEntry, building the I/O channel table as it goes.
class IoChannelCapTableEntry final: public Frankenvalue::CapTableEntry {
 public:
  enum Type {
    SUBREQUEST,
    ACTOR_CLASS,
    RPC,
  };

  IoChannelCapTableEntry(Type type, uint channel): type(type), channel(channel) {}

  Type getType() const {
    return type;
  }

  // Throws if type doesn't match.
  uint getChannelNumber(Type expectedType);

  kj::Own<CapTableEntry> clone() override;
  kj::Own<CapTableEntry> threadSafeClone() const override;

 private:
  Type type;
  uint channel;
};

// Construct a channel based on a promise for a future channel. These channels' `getResolved()`
// methods will resolve to the underlying channel. `BaseChannelType` must be either
// `SubrequestChannel`, `ActorClassChannel`, or `RpcChannel`.
template <typename BaseChannelType>
kj::Rc<BaseChannelType> newPromisedChannel(kj::Promise<kj::Rc<BaseChannelType>> promise);

template <>
kj::Rc<IoChannelFactory::SubrequestChannel> newPromisedChannel<IoChannelFactory::SubrequestChannel>(
    kj::Promise<kj::Rc<IoChannelFactory::SubrequestChannel>> promise);

template <>
kj::Rc<IoChannelFactory::ActorClassChannel> newPromisedChannel<IoChannelFactory::ActorClassChannel>(
    kj::Promise<kj::Rc<IoChannelFactory::ActorClassChannel>> promise);

template <>
kj::Rc<IoChannelFactory::RpcChannel> newPromisedChannel<IoChannelFactory::RpcChannel>(
    kj::Promise<kj::Rc<IoChannelFactory::RpcChannel>> promise);

// Creates caller-owned metadata for the first attempt of a retry-eligible actor invocation.
IoChannelFactory::ActorRetryRequestMetadata generateActorRetryRequestMetadata(
    kj::Date createdAt, ActorRetryGateEnabled retryGateEnabled);

}  // namespace workerd
