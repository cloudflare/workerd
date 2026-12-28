// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include "worker-factory-impl.h"

#include <workerd/api/actor-call-retry.h>
#include <workerd/api/sockets.h>
#include <workerd/api/trace.h>
#include <workerd/api/worker-rpc.h>
#include <workerd/io/trace-stream.h>
#include <workerd/rust/worker/bridge.h>
#include <workerd/server/actor-id-impl.h>
#include <workerd/util/mimetype.h>

#include <capnp/rpc.capnp.h>
#include <capnp/serialize-async.h>
#include <kj/compat/http.h>
#include <kj/encoding.h>
#include <kj/sticky-flag.h>

namespace workerd::server {

// =======================================================================================
// WorkerdBootstrap

namespace {
// A span context without a trace or a span continues no trace, as an in-process caller without a
// trace passes none.
bool isValidUserSpanContext(const tracing::SpanContext& context) {
  auto spanId = context.getSpanId().orDefault(tracing::SpanId::nullId);
  return context.getTraceId() != tracing::TraceId::nullId && spanId != tracing::SpanId::nullId;
}

void setValidUserSpanContext(
    rpc::WorkerdBootstrap::StartEventParams::Builder request, RequestMetadata& metadata) {
  KJ_IF_SOME(context, metadata.userSpanParent.toSpanContext()) {
    if (isValidUserSpanContext(context)) {
      context.toCapnp(request.initUserSpanContext());
    }
  }
}
}  // namespace

// Dispatches one event to the bootstrap's service.
class WorkerdBootstrapImpl::EventDispatcherImpl final: public rpc::EventDispatcher::Server {
 public:
  EventDispatcherImpl(capnp::HttpOverCapnpFactory& httpOverCapnpFactory,
      kj::Rc<IoChannelFactory::SubrequestChannel> service,
      kj::Maybe<kj::String> cfBlobJson,
      Persistent fromPersistentStub,
      FromHandoff fromHandoff,
      kj::Maybe<kj::String> forwardedBy,
      kj::Array<kj::String> causedBy,
      kj::Maybe<tracing::SpanContext> userSpanContext,
      kj::Maybe<kj::TimePoint> actorRetryBy)
      : httpOverCapnpFactory(httpOverCapnpFactory),
        service(kj::mv(service)),
        cfBlobJson(kj::mv(cfBlobJson)),
        fromPersistentStub(fromPersistentStub),
        fromHandoff(fromHandoff),
        forwardedBy(kj::mv(forwardedBy)),
        causedBy(kj::mv(causedBy)),
        userSpanContext(kj::mv(userSpanContext)),
        actorRetryBy(actorRetryBy) {}

  kj::Promise<void> getHttpService(GetHttpServiceContext context) override {
    IoChannelFactory::SubrequestMetadata metadata;
    metadata.cfBlobJson = cfBlobJson.clone();
    metadata.fromPersistentStub = fromPersistentStub;
    metadata.fromHandoff = fromHandoff;
    metadata.forwardedBy = kj::mv(forwardedBy);
    metadata.causedBy = kj::mv(causedBy);
    metadata.userSpanParent = takeUserSpanParent();
    metadata.actorRetryBy = actorRetryBy;
    context.initResults(capnp::MessageSize{4, 1})
        .setHttp(httpOverCapnpFactory.kjToCapnp(getService()->startRequest(kj::mv(metadata))));
    return kj::READY_NOW;
  }

  kj::Promise<void> sendTraces(SendTracesContext context) override {
    auto event = api::TraceCustomEvent::fromRpc(api::TraceCustomEvent::TYPE, context.getParams());
    auto worker = getWorker();
    auto result = co_await worker->customEvent(kj::mv(event));
    context.initResults(capnp::MessageSize{4, 0}).initResult().setOutcome(result.outcome);
  }

  kj::Promise<void> prewarm(PrewarmContext context) override {
    throwUnsupported();
  }
  kj::Promise<void> runScheduled(RunScheduledContext context) override {
    throwUnsupported();
  }
  kj::Promise<void> runAlarm(RunAlarmContext context) override {
    throwUnsupported();
  }
  kj::Promise<void> abandonAlarm(AbandonAlarmContext context) override {
    throwUnsupported();
  }
  kj::Promise<void> queue(QueueContext context) override {
    throwUnsupported();
  }

  kj::Promise<void> jsRpcSession(JsRpcSessionContext context) override {
    return api::JsRpcSessionCustomEvent::receiveRpc(context, getWorker());
  }

  kj::Promise<void> udpConnect(UdpConnectContext context) override {
    auto worker = getWorker();
    auto& workerRef = *worker;
    return api::UdpConnectCustomEvent::receiveRpc(context, workerRef).attach(kj::mv(worker));
  }

  kj::Promise<void> openUdp(OpenUdpContext context) override {
    return api::UdpEgressCustomEvent::receiveRpc(context, getWorker());
  }

  kj::Promise<void> tailStreamSession(TailStreamSessionContext context) override {
    auto customEvent = tracing::TailStreamCustomEvent::fromRpc(context.getParams());
    auto cap = customEvent->getCap();
    capnp::PipelineBuilder<TailStreamSessionResults> pipelineBuilder;
    pipelineBuilder.setTopLevel(cap);
    context.setPipeline(pipelineBuilder.build());
    // The results message lives as long as the session, so size it to fit rather than taking
    // the default 8 KiB first segment.
    context.initResults(capnp::MessageSize{4, 1}).setTopLevel(kj::mv(cap));

    auto worker = getWorker();
    auto result = co_await worker->customEventReportingFailure(*customEvent).attach(kj::mv(worker));
    context.getResults().setResult(result.outcome);
  }

 private:
  capnp::HttpOverCapnpFactory& httpOverCapnpFactory;
  kj::Maybe<kj::Rc<IoChannelFactory::SubrequestChannel>> service;
  kj::Maybe<kj::String> cfBlobJson;
  Persistent fromPersistentStub;
  FromHandoff fromHandoff;
  kj::Maybe<kj::String> forwardedBy;
  kj::Array<kj::String> causedBy;
  kj::Maybe<tracing::SpanContext> userSpanContext;
  kj::Maybe<kj::TimePoint> actorRetryBy;

  kj::Rc<IoChannelFactory::SubrequestChannel> getService() {
    auto result =
        kj::mv(KJ_ASSERT_NONNULL(service, "EventDispatcher can only be used for one request"));
    service = kj::none;
    return result;
  }

  // Events other than HTTP carry no cf blob.
  kj::Own<WorkerInterface> getWorker() {
    IoChannelFactory::SubrequestMetadata metadata;
    metadata.fromPersistentStub = fromPersistentStub;
    metadata.fromHandoff = fromHandoff;
    metadata.forwardedBy = kj::mv(forwardedBy);
    metadata.causedBy = kj::mv(causedBy);
    metadata.userSpanParent = takeUserSpanParent();
    metadata.actorRetryBy = actorRetryBy;
    return getService()->startRequest(kj::mv(metadata));
  }

  // The caller's user span, which the event's spans continue, or none.
  SpanParent takeUserSpanParent() {
    KJ_IF_SOME(context, userSpanContext) {
      auto parent = SpanParent::fromSpanContext(kj::mv(context));
      userSpanContext = kj::none;
      return parent;
    }
    return SpanParent(nullptr);
  }

  [[noreturn]] void throwUnsupported() {
    JSG_FAIL_REQUIRE(Error, "RPC connections don't yet support this event type.");
  }
};

WorkerdBootstrapImpl::WorkerdBootstrapImpl(kj::Rc<IoChannelFactory::SubrequestChannel> service,
    capnp::HttpOverCapnpFactory& httpOverCapnpFactory,
    TrustCallerTrace trustCallerTrace)
    : service(kj::mv(service)),
      httpOverCapnpFactory(httpOverCapnpFactory),
      trustCallerTrace(trustCallerTrace) {}

kj::Promise<void> WorkerdBootstrapImpl::startEvent(StartEventContext context) {
  auto params = context.getParams();
  kj::Maybe<kj::String> cfBlobJson;
  if (params.hasCfBlobJson()) cfBlobJson = kj::str(params.getCfBlobJson());
  kj::Maybe<kj::String> forwardedBy;
  if (params.hasForwardedBy()) forwardedBy = kj::str(params.getForwardedBy());
  kj::Maybe<tracing::SpanContext> userSpanContext;
  if (trustCallerTrace && params.hasUserSpanContext()) {
    auto spanContext = tracing::SpanContext::fromCapnp(params.getUserSpanContext());
    if (isValidUserSpanContext(spanContext)) {
      userSpanContext = kj::mv(spanContext);
    }
  }
  kj::Maybe<kj::TimePoint> actorRetryBy;
  if (auto within = params.getActorRetryWithinNs(); within > 0) {
    // No call retries for longer than the longest retry timeout a stub can set.
    constexpr uint64_t MAX_NS =
        api::UserDefinedRetryPolicy::MAX_CONFIGURABLE_TIMEOUT / kj::NANOSECONDS;
    actorRetryBy =
        kj::systemPreciseMonotonicClock().now() + kj::min(within, MAX_NS) * kj::NANOSECONDS;
  }
  context.initResults(capnp::MessageSize{4, 1})
      .setDispatcher(
          kj::heap<EventDispatcherImpl>(httpOverCapnpFactory, service->addRef(), kj::mv(cfBlobJson),
              Persistent(params.getFromPersistentStub()), FromHandoff(params.getFromHandoff()),
              kj::mv(forwardedBy), KJ_MAP(object, params.getCausedBy()) { return kj::str(object); },
              kj::mv(userSpanContext), actorRetryBy));
  return kj::READY_NOW;
}

kj::Promise<void> factory_accept_bootstrap(const WorkerFactory& factory,
    kj::Own<kj::AsyncIoStream> stream,
    ::rust::Box<SubrequestChannel> target) {
  capnp::TwoPartyServer server(
      kj::heap<WorkerdBootstrapImpl>(subrequest_channel_into_kj(kj::mv(target)),
          factory.getImpl().httpOverCapnpFactory, TrustCallerTrace::NO));
  co_await server.accept(*stream);
}

// =======================================================================================
// Debug port

WorkerdDebugPortImpl::WorkerdDebugPortImpl(
    ::rust::Box<ServerHandle> server, capnp::HttpOverCapnpFactory& httpOverCapnpFactory)
    : server(kj::mv(server)),
      httpOverCapnpFactory(httpOverCapnpFactory) {}

kj::Promise<void> WorkerdDebugPortImpl::getEntrypoint(GetEntrypointContext context) {
  auto params = context.getParams();
  kj::Maybe<kj::Own<Frankenvalue>> props;
  if (params.hasProps()) props = toOwn(Frankenvalue::fromCapnp(params.getProps()));
  kj::Maybe<kj::StringPtr> entrypoint;
  if (params.hasEntrypoint()) entrypoint = params.getEntrypoint();
  auto target = subrequest_channel_into_kj(server->resolve_debug_entrypoint(
      toRust(params.getService()), toRust(entrypoint), kj::mv(props)));
  context.initResults(capnp::MessageSize{4, 1})
      .setEntrypoint(kj::heap<WorkerdBootstrapImpl>(
          kj::mv(target), httpOverCapnpFactory, TrustCallerTrace::NO));
  return kj::READY_NOW;
}

kj::Promise<void> WorkerdDebugPortImpl::getActor(GetActorContext context) {
  auto params = context.getParams();
  auto target = subrequest_channel_into_kj(server->resolve_debug_actor(
      toRust(params.getService()), toRust(params.getEntrypoint()), toRust(params.getActorId())));
  context.initResults(capnp::MessageSize{4, 1})
      .setActor(kj::heap<WorkerdBootstrapImpl>(
          kj::mv(target), httpOverCapnpFactory, TrustCallerTrace::NO));
  return kj::READY_NOW;
}

kj::Promise<void> factory_accept_debug_port(
    const WorkerFactory& factory, kj::Own<kj::AsyncIoStream> stream) {
  auto& impl = factory.getImpl();
  capnp::TwoPartyServer rpcServer(rpc::WorkerdDebugPort::Client(
      kj::heap<WorkerdDebugPortImpl>(impl.getServer().server_clone(), impl.httpOverCapnpFactory)));
  co_await rpcServer.accept(*stream);
}

// =======================================================================================
// Cluster peers

namespace {
// What a cluster peer's session serves: the debug port's interface, its `getActor` for the actors
// of clustered namespaces and its `getEntrypoint` for the cluster's `cache` services. Every
// request is counted on the session, so that a stopping instance knows which it started
// (`ClusterNode::stop_peer_sessions`).
class ClusterPeerPortImpl final: public rpc::WorkerdDebugPort::Server {
 public:
  ClusterPeerPortImpl(::rust::Box<ServerHandle> server,
      ::rust::Box<PeerSession> session,
      capnp::HttpOverCapnpFactory& httpOverCapnpFactory)
      : server(kj::mv(server)),
        session(kj::mv(session)),
        httpOverCapnpFactory(httpOverCapnpFactory) {}

  kj::Promise<void> getActor(GetActorContext context) override {
    auto params = context.getParams();
    kj::Maybe<::rust::Slice<const uint8_t>> actorName;
    if (params.hasActorName()) {
      auto bytes = params.getActorName().asBytes();
      actorName = ::rust::Slice<const uint8_t>(bytes.begin(), bytes.size());
    }
    auto target =
        subrequest_channel_into_kj(server->resolve_peer_actor(*session, toRust(params.getService()),
            toRust(params.getEntrypoint()), toRust(params.getActorId()), actorName));
    context.initResults(capnp::MessageSize{4, 1})
        .setActor(kj::heap<WorkerdBootstrapImpl>(
            kj::mv(target), httpOverCapnpFactory, TrustCallerTrace::YES));
    return kj::READY_NOW;
  }

  kj::Promise<void> getEntrypoint(GetEntrypointContext context) override {
    auto params = context.getParams();
    auto target = subrequest_channel_into_kj(server->resolve_peer_entrypoint(
        *session, toRust(params.getService()), toRust(params.getEntrypoint())));
    context.initResults(capnp::MessageSize{4, 1})
        .setEntrypoint(kj::heap<WorkerdBootstrapImpl>(
            kj::mv(target), httpOverCapnpFactory, TrustCallerTrace::YES));
    return kj::READY_NOW;
  }

 private:
  ::rust::Box<ServerHandle> server;
  ::rust::Box<PeerSession> session;
  capnp::HttpOverCapnpFactory& httpOverCapnpFactory;
};

// What an in-process multithreaded loop session serves: `getActor` for Durable Objects owned by
// this worker thread (preserving `hasActorName()` so `idFromName("")` stays distinct from an
// unnamed id), and `getEntrypoint` for coordinator-hosted services (such as clustered caches).
class LoopPortImpl final: public rpc::WorkerdDebugPort::Server {
 public:
  LoopPortImpl(::rust::Box<ServerHandle> server,
      LoopOrigin origin,
      capnp::HttpOverCapnpFactory& httpOverCapnpFactory)
      : server(kj::mv(server)),
        origin(origin),
        httpOverCapnpFactory(httpOverCapnpFactory) {}

  kj::Promise<void> getActor(GetActorContext context) override {
    auto params = context.getParams();
    kj::Maybe<::rust::Slice<const uint8_t>> actorName;
    if (params.hasActorName()) {
      auto bytes = params.getActorName().asBytes();
      actorName = ::rust::Slice<const uint8_t>(bytes.begin(), bytes.size());
    }
    auto target = subrequest_channel_into_kj(server->resolve_loop_actor(toRust(params.getService()),
        toRust(params.getEntrypoint()), toRust(params.getActorId()), actorName, origin));
    context.initResults(capnp::MessageSize{4, 1})
        .setActor(kj::heap<WorkerdBootstrapImpl>(
            kj::mv(target), httpOverCapnpFactory, TrustCallerTrace::YES));
    return kj::READY_NOW;
  }

  kj::Promise<void> getEntrypoint(GetEntrypointContext context) override {
    auto target = subrequest_channel_into_kj(
        server->resolve_loop_service(toRust(context.getParams().getService())));
    context.initResults(capnp::MessageSize{4, 1})
        .setEntrypoint(kj::heap<WorkerdBootstrapImpl>(
            kj::mv(target), httpOverCapnpFactory, TrustCallerTrace::YES));
    return kj::READY_NOW;
  }

 private:
  ::rust::Box<ServerHandle> server;
  LoopOrigin origin;
  capnp::HttpOverCapnpFactory& httpOverCapnpFactory;
};

// The stream a peer's session runs over. Once `closing` fails, every read does, with its
// exception: the session then disconnects with it as its reason, which the RPC system sends the
// peer unless the session is idle (see below). Its write side then stays open, for the caller to
// end (`getReason()`).
class ClosingStream final: public kj::AsyncIoStream {
 public:
  ClosingStream(kj::AsyncIoStream& inner, kj::Promise<void> closing)
      : inner(inner),
        closing(closing.fork()) {}

  // Why the session was closed, if it was closed this way.
  kj::Maybe<const kj::Exception&> getReason() const {
    return reason;
  }

  kj::Promise<size_t> tryRead(void* buffer, size_t minBytes, size_t maxBytes) override {
    auto failed = closing.addBranch().then(
        []() -> size_t { KJ_FAIL_REQUIRE("a session's closing future resolved without a reason"); },
        // A stream outlives the reads it returns (kj::AsyncInputStream's contract).
        // NOLINTNEXTLINE(workerd-unsafe-continuation-capture)
        [this](kj::Exception&& e) -> size_t {
      if (reason == kj::none) reason = e.clone();
      kj::throwFatalException(kj::mv(e));
    });
    return inner.tryRead(buffer, minBytes, maxBytes).exclusiveJoin(kj::mv(failed));
  }
  kj::Promise<void> write(kj::ArrayPtr<const kj::byte> buffer) override {
    return inner.write(buffer);
  }
  kj::Promise<void> write(kj::ArrayPtr<const kj::ArrayPtr<const kj::byte>> pieces) override {
    return inner.write(pieces);
  }
  kj::Promise<void> whenWriteDisconnected() override {
    return inner.whenWriteDisconnected();
  }
  void shutdownWrite() override {
    if (reason == kj::none) inner.shutdownWrite();
  }
  void abortRead() override {
    inner.abortRead();
  }

 private:
  kj::AsyncIoStream& inner;
  kj::ForkedPromise<void> closing;
  kj::Maybe<kj::Exception> reason;
};

// How long a session this instance closed waits for the peer to close its side, once the reason
// is sent, so a peer that does not close it holds up the stop little. About this long: the KJ
// timer advances only when the loop runs out of work, and on a loop that stays busy this runs
// past it. The connections deadline bounds the stop in any case.
constexpr kj::Duration PEER_CLOSE_TIMEOUT = 1 * kj::SECONDS;

// Reads `stream` until the peer closes it.
kj::Promise<void> readUntilClosed(kj::AsyncInputStream& stream) {
  auto scratch = kj::heapArray<kj::byte>(4096);
  while (co_await stream.tryRead(scratch.begin(), 1, scratch.size()) > 0) {}
}
}  // namespace

kj::Promise<void> factory_accept_cluster_peer(const WorkerFactory& factory,
    kj::Own<kj::AsyncIoStream> stream,
    ::rust::Box<PeerSession> peer,
    ::rust::Box<ResultTask> closing) {
  auto& impl = factory.getImpl();
  ClosingStream session(*stream, result_task_run(kj::mv(closing)));
  {
    capnp::TwoPartyServer rpcServer(rpc::WorkerdDebugPort::Client(kj::heap<ClusterPeerPortImpl>(
        impl.getServer().server_clone(), kj::mv(peer), impl.httpOverCapnpFactory)));
    co_await rpcServer.accept(session);
  }
  KJ_IF_SOME(reason, session.getReason()) {
    // Closed by this instance. The RPC system sends no reason when the session is idle, with no
    // call or capability outstanding either way. Idle on this side does not mean idle on the
    // peer's, which may have sent calls this side has not read, and fails those with a plain
    // disconnect if it reads no reason. So the reason goes again here; a peer that read it once
    // ignores what follows. The peer fails every call it still has out on the session with it,
    // and shuts its side too. Read on until then, so that the stream closes with nothing of the
    // peer's unread, which would reset the connection and might discard the reason before the
    // peer read it; but for about PEER_CLOSE_TIMEOUT at most.
    KJ_TRY {
      capnp::MallocMessageBuilder message;
      auto abort = message.initRoot<capnp::rpc::Message>().initAbort();
      abort.setReason(reason.getDescription());
      abort.setType(static_cast<capnp::rpc::Exception::Type>(reason.getType()));
      auto details = reason.getDetails();
      auto out = abort.initDetails(details.size());
      for (auto i: kj::indices(details)) {
        out[i].setDetailId(details[i].id);
        out[i].setData(details[i].value);
      }
      co_await capnp::writeMessage(*stream, message);
      stream->shutdownWrite();
      co_await readUntilClosed(*stream).exclusiveJoin(impl.timer.afterDelay(PEER_CLOSE_TIMEOUT));
    }
    KJ_CATCH(e) {
      // The peer is gone.
      (void)e;
    }
  }
}

kj::Promise<void> factory_accept_loop_port(
    const WorkerFactory& factory, kj::Own<kj::AsyncIoStream> stream, LoopOrigin origin) {
  auto& impl = factory.getImpl();
  capnp::TwoPartyServer rpcServer(rpc::WorkerdDebugPort::Client(
      kj::heap<LoopPortImpl>(impl.getServer().server_clone(), origin, impl.httpOverCapnpFactory)));
  co_await rpcServer.accept(*stream);
}

// =======================================================================================
// RPC client

RpcClient::RpcClient(kj::Own<Impl> impl): impl(kj::mv(impl)) {}
RpcClient::~RpcClient() noexcept(false) = default;
RpcClient::Impl& RpcClient::getImpl() const {
  return *impl;
}

kj::Own<RpcClient> new_rpc_client(const WorkerFactory& factory, kj::Own<kj::AsyncIoStream> stream) {
  auto session = kj::refcounted<RpcClient::Impl::Session>(kj::mv(stream));
  auto target = session->bootstrap.castAs<rpc::WorkerdBootstrap>();
  return kj::heap<RpcClient>(kj::heap<RpcClient::Impl>(factory, kj::mv(session), kj::mv(target)));
}

kj::Own<RpcClient> rpc_client_debug_actor(const RpcClient& session,
    ::rust::Str service,
    ::rust::Str className,
    ::rust::Str actorId,
    kj::Maybe<::rust::Slice<const uint8_t>> actorName) {
  auto& impl = session.getImpl();
  auto peer = impl.session->bootstrap.castAs<rpc::WorkerdDebugPort>();
  auto request = peer.getActorRequest();
  request.setService(kj::str(service));
  request.setEntrypoint(kj::str(className));
  request.setActorId(kj::str(actorId));
  KJ_IF_SOME(name, actorName) {
    // `Text` carries the name's bytes as they are, UTF-8 or not.
    request.setActorName(kj::heapString(reinterpret_cast<const char*>(name.data()), name.size()));
  }
  return kj::heap<RpcClient>(kj::heap<RpcClient::Impl>(
      impl.factory, kj::addRef(*impl.session), request.send().getActor()));
}

kj::Own<RpcClient> rpc_client_debug_entrypoint(const RpcClient& session, ::rust::Str service) {
  auto& impl = session.getImpl();
  auto peer = impl.session->bootstrap.castAs<rpc::WorkerdDebugPort>();
  auto request = peer.getEntrypointRequest();
  request.setService(kj::str(service));
  return kj::heap<RpcClient>(kj::heap<RpcClient::Impl>(
      impl.factory, kj::addRef(*impl.session), request.send().getEntrypoint()));
}

kj::Own<RpcClient> rpc_client_debug_system_alarms(const RpcClient& session) {
  auto& impl = session.getImpl();
  auto peer = impl.session->bootstrap.castAs<rpc::WorkerdDebugPort>();
  auto request = peer.getEntrypointRequest();
  request.setEntrypoint("system-alarms");
  return kj::heap<RpcClient>(kj::heap<RpcClient::Impl>(
      impl.factory, kj::addRef(*impl.session), request.send().getEntrypoint()));
}

kj::Promise<rust::worker::CustomEventResult> rpc_client_custom_event(const RpcClient& client,
    kj::Own<WorkerInterface::CustomEvent> event,
    kj::Maybe<::rust::Str> cfBlobJson) {
  auto& impl = client.getImpl();
  auto request = impl.target.startEventRequest(capnp::MessageSize{4, 0});
  KJ_IF_SOME(cf, cfBlobJson) request.setCfBlobJson(kj::str(cf));
  auto dispatcher = request.send().getDispatcher();
  // Workerd-to-workerd RPC does not support `restore()`, so Frankenvalues need no handler.
  auto& factory = impl.factory.getImpl();
  auto result = co_await event->sendRpc(factory.httpOverCapnpFactory, factory.byteStreamFactory,
      getUnsupportedFrankenvalueHandler(), kj::mv(dispatcher));
  co_return rust::worker::CustomEventResult{.outcome = rust::worker::toRustOutcome(result.outcome)};
}

namespace {
FrankenvalueHandler& getMultithreadUnsupportedFrankenvalueHandler() {
  class MultithreadUnsupportedFrankenvalueHandler final: public FrankenvalueHandler {
   public:
    void toCapnp(Frankenvalue& value, rpc::Frankenvalue::Builder builder) override {
      JSG_FAIL_REQUIRE(
          Error, "ctx.restore() is not supported across threads in --multithreaded mode.");
    }
  };
  static MultithreadUnsupportedFrankenvalueHandler instance;
  return instance;
}

kj::Own<WorkerInterface> startRpcRequest(const RpcClient& client,
    kj::Own<RequestMetadata> metadata,
    FrankenvalueHandler& frankenvalueHandler) {
  auto& impl = client.getImpl();
  auto request = impl.target.startEventRequest(capnp::MessageSize{4, 0});
  KJ_IF_SOME(cf, metadata->cfBlobJson) request.setCfBlobJson(cf);
  request.setFromPersistentStub(metadata->fromPersistentStub == Persistent::YES);
  request.setFromHandoff(metadata->fromHandoff.toBool());
  KJ_IF_SOME(node, metadata->forwardedBy) request.setForwardedBy(node);
  auto causedBy = request.initCausedBy(metadata->causedBy.size());
  for (auto i: kj::indices(metadata->causedBy)) causedBy.set(i, metadata->causedBy[i]);
  setValidUserSpanContext(request, *metadata);
  if (auto within = request_metadata_actor_retry_within_ns(*metadata); within > 0) {
    request.setActorRetryWithinNs(within);
  }
  auto dispatcher = request.send().getDispatcher();
  auto& factory = impl.factory.getImpl();
  return kj::heap<RpcWorkerInterface>(factory.httpOverCapnpFactory, factory.byteStreamFactory,
      frankenvalueHandler, kj::mv(dispatcher));
}
}  // namespace

kj::Own<WorkerInterface> rpc_client_start_request(
    const RpcClient& client, kj::Own<RequestMetadata> metadata) {
  return startRpcRequest(client, kj::mv(metadata), getUnsupportedFrankenvalueHandler());
}

kj::Own<WorkerInterface> rpc_client_start_loop_request(
    const RpcClient& client, kj::Own<RequestMetadata> metadata) {
  return startRpcRequest(client, kj::mv(metadata), getMultithreadUnsupportedFrankenvalueHandler());
}

kj::Own<HttpCall> http_call(kj::Own<WorkerInterface> interface,
    kj::rust::HttpMethod method,
    ::rust::Str url,
    const kj::HttpHeaders& headers,
    uint64_t length) {
  auto client = kj::newHttpClient(*interface).attach(kj::mv(interface));
  auto request =
      client->request(kj::rust::httpMethodFromRust(method), kj::str(url), headers, length);
  return kj::heap<HttpCall>(kj::mv(client), kj::mv(request));
}

kj::Promise<HttpAnswer> http_call_response(kj::Own<HttpCall> call, ::rust::Str header) {
  auto name = kj::str(header);
  call->request.body = nullptr;
  auto response = co_await kj::mv(call->request.response);
  ::rust::String value;
  response.headers->forEach([&](kj::StringPtr n, kj::StringPtr v) {
    if (n == name) value = toRustString(v);
  });
  co_return HttpAnswer{
    .status = response.statusCode,
    .status_text = toRustString(response.statusText),
    .header = kj::mv(value),
    .body = response.body.attach(kj::mv(call)),
  };
}

kj::Promise<void> rpc_client_on_disconnect(const RpcClient& client) {
  return client.getImpl().session->rpcSystem.onDisconnect();
}

// =======================================================================================
// Inspector
//
// The devtools inspector protocol starts with HTTP GETs to /json/version and /json (or
// /json/list), which list the isolates available for inspection, each with a URL and an id the
// client then opens a WebSocket to. The Cloudflare devtools show only the first service in the
// config; Chrome's devtools can inspect every one.

// A session's WebSocket, which reports a close from the client once `closing` is signaled. That
// ends the session as the client closing it does, which also resumes an isolate paused in the
// debugger: the paused thread waits for the session's next message, and the close wakes it.
class InspectorWebSocket final: public kj::WebSocket {
 public:
  InspectorWebSocket(kj::WebSocket& inner, kj::StickyFlag& closing)
      : inner(inner),
        closing(closing) {}

  kj::Promise<Message> receive(size_t maxSize) override {
    return inner.receive(maxSize).exclusiveJoin(closing.whenSignaled().then([]() -> Message {
      return kj::WebSocket::Close{1001, kj::str("workerd is shutting down")};
    }));
  }

  kj::Promise<void> send(kj::ArrayPtr<const byte> message) override {
    return inner.send(message);
  }
  kj::Promise<void> send(kj::ArrayPtr<const char> message) override {
    return inner.send(message);
  }
  kj::Promise<void> close(uint16_t code, kj::StringPtr reason) override {
    return inner.close(code, reason);
  }
  void disconnect() override {
    inner.disconnect();
  }
  void abort() override {
    inner.abort();
  }
  kj::Promise<void> whenAborted() override {
    return inner.whenAborted();
  }
  uint64_t sentByteCount() override {
    return inner.sentByteCount();
  }
  uint64_t receivedByteCount() override {
    return inner.receivedByteCount();
  }
  kj::Maybe<kj::String> getPreferredExtensions(ExtensionsContext ctx) override {
    return inner.getPreferredExtensions(ctx);
  }

 private:
  kj::WebSocket& inner;
  kj::StickyFlag& closing;
};

class InspectorService final: public kj::HttpService, public kj::HttpServerErrorHandler {
 public:
  InspectorService(kj::Own<const kj::Executor> isolateThreadExecutor,
      kj::Timer& timer,
      kj::HttpHeaderTable::Builder& headerTableBuilder,
      InspectorServiceIsolateRegistrar& registrar)
      : executor(kj::getCurrentThreadExecutor().addRef()),
        isolateThreadExecutor(kj::mv(isolateThreadExecutor)),
        timer(timer),
        headerTable(headerTableBuilder.getFutureTable()),
        server(timer, headerTable, *this, kj::HttpServerSettings{.errorHandler = *this}),
        registrar(registrar) {
    registrar.attach(*this);
  }

  ~InspectorService() noexcept(false) {
    KJ_IF_SOME(r, registrar) r.detach();
  }

  void invalidateRegistrar() {
    registrar = kj::none;
  }

  kj::Promise<void> handleApplicationError(
      kj::Exception exception, kj::Maybe<kj::HttpService::Response&> response) override {
    if (exception.getType() == kj::Exception::Type::DISCONNECTED) {
      // Just close the connection.
      co_return;
    }
    KJ_LOG(ERROR, kj::str("Uncaught exception: ", exception));
    KJ_IF_SOME(r, response) {
      co_return co_await r.sendError(500, "Internal Server Error", headerTable);
    }
  }

  kj::Promise<void> request(kj::HttpMethod method,
      kj::StringPtr url,
      const kj::HttpHeaders& headers,
      kj::AsyncInputStream& requestBody,
      kj::HttpService::Response& response) override {
    kj::HttpHeaders responseHeaders(headerTable);
    if (headers.isWebSocket()) {
      KJ_IF_SOME(pos, url.findLast('/')) {
        // Worker names can contain '/' (e.g. Worker Loader names), so the whole path is tried
        // first. The last path segment is the fallback for clients that add a prefix.
        kj::ArrayPtr<const char> path = url.slice(1);
        KJ_IF_SOME(queryPos, path.findFirst('?')) {
          path = path.first(queryPos);
        }
        auto decoded = kj::decodeUriComponent(path);
        kj::StringPtr id = decoded;
        kj::Maybe<kj::Own<const Worker::Isolate::WeakIsolateRef>> found;
        {
          auto locked = isolates.lockShared();
          auto lookup = [&](kj::StringPtr name) {
            return locked->find(name).map([](auto& weak) { return weak->addRef(); });
          };
          if (!decoded.hadErrors) {
            found = lookup(id);
          }
          if (found == kj::none) {
            id = url.slice(pos + 1);
            found = lookup(id);
          }
        }
        KJ_IF_SOME(isolate, found) {
          // The isolate is held weakly so that it need not know about the inspector; a weak ref
          // that no longer upgrades means the isolate is gone and the entry is dropped.
          KJ_IF_SOME(ref, isolate->tryAddStrongRef()) {
            KJ_LOG(INFO, kj::str("Inspector client attaching [", id, "]"));
            auto webSocket = response.acceptWebSocket(responseHeaders);
            InspectorWebSocket session(*webSocket, closing);
            kj::Duration timerOffset = 0 * kj::MILLISECONDS;
            try {
              co_return co_await ref->attachInspector(
                  isolateThreadExecutor->addRef(), timer, timerOffset, session);
            } catch (...) {
              auto exception = kj::getCaughtExceptionAsKj();
              if (exception.getType() == kj::Exception::Type::DISCONNECTED) {
                KJ_LOG(INFO, "Inspector client detached"_kj);
                co_return;
              }
              kj::throwException(kj::mv(exception));
            }
          } else {
            removeIsolate(id, *isolate);
          }
        }
        KJ_LOG(INFO, kj::str("Unknown worker session [", id, "]"));
        co_return co_await response.sendError(404, "Unknown worker session", responseHeaders);
      }
      co_return co_await response.sendError(400, "Invalid request", responseHeaders);
    }

    if (method != kj::HttpMethod::GET) {
      co_return co_await response.sendError(501, "Unsupported Operation", responseHeaders);
    }

    if (url.endsWith("/json/version")) {
      responseHeaders.set(kj::HttpHeaderId::CONTENT_TYPE, MimeType::JSON.toString());
      auto content = kj::str("{\"Browser\": \"workerd\", \"Protocol-Version\": \"1.3\" }");
      auto out = response.send(200, "OK", responseHeaders, content.size());
      co_return co_await out->write(content.asBytes());
    } else if (url.endsWith("/json") || url.endsWith("/json/list") ||
        url.endsWith("/json/list?for_tab")) {
      responseHeaders.set(kj::HttpHeaderId::CONTENT_TYPE, MimeType::JSON.toString());
      auto baseWsUrl = KJ_UNWRAP_OR(headers.get(kj::HttpHeaderId::HOST),
          { co_return co_await response.sendError(400, "Bad Request", responseHeaders); });

      auto snapshot = KJ_MAP(entry, *isolates.lockShared()) {
        return IsolateMap::Entry{kj::str(entry.key), entry.value->addRef()};
      };
      kj::Vector<kj::String> entries(snapshot.size());
      for (auto& entry: snapshot) {
        // Upgrading the weak ref tells whether the isolate still exists.
        KJ_IF_SOME(ref, entry.value->tryAddStrongRef()) {
          (void)ref;
          kj::Vector<kj::String> fields(9);
          fields.add(kj::str("\"id\":\"", entry.key, "\""));
          fields.add(kj::str("\"title\":\"workerd: worker ", entry.key, "\""));
          fields.add(kj::str("\"type\":\"node\""));
          fields.add(kj::str("\"description\":\"workerd worker\""));
          fields.add(kj::str("\"webSocketDebuggerUrl\":\"ws://", baseWsUrl, "/", entry.key, "\""));
          fields.add(kj::str(
              "\"devtoolsFrontendUrl\":\"devtools://devtools/bundled/js_app.html?experiments=true&v8only=true&ws=",
              baseWsUrl, "/\""));
          fields.add(kj::str(
              "\"devtoolsFrontendUrlCompat\":\"devtools://devtools/bundled/inspector.html?experiments=true&v8only=true&ws=",
              baseWsUrl, "/\""));
          fields.add(kj::str("\"faviconUrl\":\"https://workers.cloudflare.com/favicon.ico\""));
          fields.add(kj::str("\"url\":\"https://workers.dev\""));
          entries.add(kj::str('{', kj::strArray(fields, ","), '}'));
        } else {
          removeIsolate(entry.key, *entry.value);
        }
      }

      auto content = kj::str('[', kj::strArray(entries, ","), ']');
      auto out = response.send(200, "OK", responseHeaders, content.size());
      co_return co_await out->write(content.asBytes()).attach(kj::mv(content), kj::mv(out));
    }

    co_return co_await response.sendError(500, "Not yet implemented", responseHeaders);
  }

  // Inspector connections are long-lived WebSockets that must not hold the server open, so they
  // live on this HttpServer's own TaskSet and take no part in draining.
  kj::Promise<void> listen(kj::Own<kj::ConnectionReceiver> listener) {
    co_return co_await server.listenHttp(*listener);
  }

  void registerIsolate(kj::StringPtr name, Worker::Isolate& isolate) {
    isolates.lockExclusive()->upsert(kj::str(name), isolate.getWeakRef());
  }

  // Ends every session as its client closing it would, and stops listening. Resolves once the
  // sessions are gone, and with them their references to the isolates.
  kj::Promise<void> stop() {
    if (closing.signal()) {
      stopped = server.drain().fork();
    }
    return KJ_ASSERT_NONNULL(stopped).addBranch();
  }

  // stop(), from another thread.
  kj::Promise<void> stopFromAnotherThread() {
    return executor->executeAsync([this]() { return stop(); });
  }

 private:
  kj::Own<const kj::Executor> executor;
  kj::Own<const kj::Executor> isolateThreadExecutor;
  kj::Timer& timer;
  kj::HttpHeaderTable& headerTable;
  using IsolateMap = kj::HashMap<kj::String, kj::Own<const Worker::Isolate::WeakIsolateRef>>;
  kj::MutexGuarded<IsolateMap> isolates;
  kj::HttpServer server;
  kj::Maybe<InspectorServiceIsolateRegistrar&> registrar;
  kj::StickyFlag closing;
  kj::Maybe<kj::ForkedPromise<void>> stopped;

  void removeIsolate(kj::StringPtr id, const Worker::Isolate::WeakIsolateRef& isolate) {
    auto locked = isolates.lockExclusive();
    KJ_IF_SOME(current, locked->find(id)) {
      if (current.get() == &isolate) {
        locked->erase(id);
      }
    }
  }
};

InspectorServiceIsolateRegistrar::~InspectorServiceIsolateRegistrar() noexcept(true) {
  KJ_IF_SOME(service, *inspectorService.lockExclusive()) {
    service.invalidateRegistrar();
  }
}

void InspectorServiceIsolateRegistrar::registerIsolate(
    kj::StringPtr name, Worker::Isolate& isolate) {
  KJ_IF_SOME(service, *inspectorService.lockExclusive()) {
    service.registerIsolate(name, isolate);
  }
}

kj::Promise<void> InspectorServiceIsolateRegistrar::stop() {
  KJ_IF_SOME(service, *inspectorService.lockExclusive()) {
    return service.stopFromAnotherThread();
  }
  return kj::READY_NOW;
}

void InspectorServiceIsolateRegistrar::attach(InspectorService& service) {
  *inspectorService.lockExclusive() = service;
}

void InspectorServiceIsolateRegistrar::detach() {
  *inspectorService.lockExclusive() = kj::none;
}

uint startInspector(kj::String inspectorAddress,
    InspectorServiceIsolateRegistrar& registrar,
    StopOnDrainSignal stopOnDrainSignal) {
  static constexpr uint UNASSIGNED_PORT = 0;
  static constexpr uint DEFAULT_PORT = 9229;
  kj::MutexGuarded<uint> inspectorPort(UNASSIGNED_PORT);

  // V8 requires CPU profiling to start and stop on the thread that runs JavaScript, so inspector
  // messages are dispatched on this (the isolate) thread: its executor goes to the inspector
  // service, which `Isolate::attachInspector()` uses to run its dispatch loop here.
  auto isolateThreadExecutor = kj::getCurrentThreadExecutor().addRef();

  kj::Thread thread(
      [inspectorAddress = kj::mv(inspectorAddress), &inspectorPort, &registrar,
          isolateThreadExecutor = kj::mv(isolateThreadExecutor), stopOnDrainSignal]() mutable {
    kj::AsyncIoContext io = kj::setupAsyncIo();
    kj::HttpHeaderTable::Builder headerTableBuilder;
    auto inspectorService = kj::heap<InspectorService>(
        kj::mv(isolateThreadExecutor), io.provider->getTimer(), headerTableBuilder, registrar);
    auto ownHeaderTable = headerTableBuilder.build();
    auto& network = io.provider->getNetwork();

    // A failure to listen is not reported: the port is never assigned, and the starting thread
    // keeps waiting for it.
    auto listen = (kj::coCapture(
        [&network, &inspectorAddress, &inspectorPort, &inspectorService]() -> kj::Promise<void> {
      auto parsed = co_await network.parseAddress(inspectorAddress, DEFAULT_PORT);
      auto listener = parsed->listen();
      // Signals the starting thread that the inspector is ready.
      *inspectorPort.lockExclusive() = listener->getPort();
      KJ_LOG(INFO, "Inspector is listening");
      co_await inspectorService->listen(kj::mv(listener));
    }))();

    // An isolate paused in the debugger blocks its thread, which would take the drain signal and
    // drain. Stopping the inspector here resumes the isolate, so the drain can go on.
    kj::Promise<void> stopOnSignal = kj::NEVER_DONE;
    if (stopOnDrainSignal) {
      stopOnSignal = drain_signal().then([&inspectorService]() {
        return inspectorService->stop();
      }).eagerlyEvaluate(nullptr);
    }

    kj::NEVER_DONE.wait(io.waitScope);
  });
  thread.detach();

  return inspectorPort.when([](const uint& port) { return port != UNASSIGNED_PORT; },
      [](const uint& port) { return port; });
}

uint16_t factory_start_inspector(
    const WorkerFactory& factory, ::rust::Str address, bool stop_on_drain_signal) {
  auto& impl = factory.getImpl();
  KJ_REQUIRE(impl.inspectorRegistrar == kj::none, "the inspector is already running");
  auto& registrar = *impl.inspectorRegistrar.emplace(kj::heap<InspectorServiceIsolateRegistrar>());
  return startInspector(kj::str(address), registrar, StopOnDrainSignal(stop_on_drain_signal));
}

kj::Promise<void> factory_stop_inspector(const WorkerFactory& factory) {
  KJ_IF_SOME(registrar, factory.getImpl().inspectorRegistrar) {
    return registrar->stop();
  }
  return kj::READY_NOW;
}

}  // namespace workerd::server
