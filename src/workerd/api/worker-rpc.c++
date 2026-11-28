// Copyright (c) 2017-2023 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include <workerd/api/actor-state.h>
#include <workerd/api/global-scope.h>
#include <workerd/api/sockets.h>
#include <workerd/api/worker-rpc.h>
#include <workerd/io/features.h>
#include <workerd/io/stored-value.h>
#include <workerd/io/tracer.h>
#include <workerd/io/worker-interface.h>
#include <workerd/jsg/ser.h>
#include <workerd/util/autogate.h>
#include <workerd/util/completion-membrane.h>
#include <workerd/util/settled-capability.h>
#include <workerd/util/strong-bool.h>

#include <capnp/membrane.h>

namespace workerd::api {

namespace {

kj::Maybe<kj::String> getCurrentDurableObjectId() {
  KJ_IF_SOME(context, IoContext::tryCurrent()) {
    KJ_IF_SOME(actor, context.getActor()) {
      KJ_IF_SOME(id, actor.getId().tryGet<kj::Own<ActorIdFactory::ActorId>>()) {
        return id->toString();
      }
    }
  }
  return kj::none;
}

void maybeAddDurableObjectId(kj::Exception& exception, kj::Maybe<kj::StringPtr> durableObjectId) {
  if (jsg::isExceptionFromInputGateBroken(exception.getDescription())) return;
  KJ_IF_SOME(id, durableObjectId) {
    jsg::addDurableObjectId(exception, id);
  }
}

// callPipeline rejects from the JS error path before js.exceptionToKj() creates a KJ exception,
// so this overload annotates the live Error object directly.
void maybeAddDurableObjectId(
    jsg::Lock& js, jsg::Value& error, kj::Maybe<kj::StringPtr> durableObjectId) {
  if (!error.getHandle(js)->IsObject()) return;
  KJ_IF_SOME(id, durableObjectId) {
    jsg::check(error.getHandle(js).As<v8::Object>()->Set(js.v8Context(),
        jsg::v8StrIntern(js.v8Isolate, "durableObjectId"_kj), jsg::v8Str(js.v8Isolate, id)));
  }
}

}  // namespace

capnp::Orphan<capnp::List<rpc::JsValue::External>> RpcSerializerExternalHandler::build(
    capnp::Orphanage orphanage) {
  auto result = orphanage.newOrphan<capnp::List<rpc::JsValue::External>>(externals.size());
  auto builder = result.get();
  for (auto i: kj::indices(externals)) {
    externals[i](builder[i]);
  }
  return result;
}

rpc::JsValue::ExternalPusher::DelayedChannelToken::Client RpcSerializerExternalHandler::
    pushDelayedChannelToken(kj::Promise<kj::Array<byte>> token) {
  // The capability owns the push, so a returned stub stays usable after the sending request ends.
  // The pending event keeps hang detection from canceling the request while the token is produced.
  auto cap = sendDelayedChannelToken(
      getExternalPusher(), token.attach(IoContext::current().registerPendingEvent()));
  pendingExternals.add(cap.whenResolved());
  return cap;
}

namespace {

// Whether one external-table entry could be sent again unchanged on a later attempt. No current
// kind can: streams, sockets, and signals are consumed by the first attempt; RPC targets and
// channel tokens are bound to the first attempt's destination session. The switch is exhaustive so
// that a new union member must be classified here before it can become replayable.
RpcSerializerExternalHandler::Replayability classifyExternalReplayability(
    rpc::JsValue::External::Reader external) {
  using External = rpc::JsValue::External;
  using Replayability = RpcSerializerExternalHandler::Replayability;

  switch (external.which()) {
    case External::INVALID:
    case External::RPC_TARGET:
    case External::WRITABLE_STREAM:
    case External::READABLE_STREAM:
    case External::OBSOLETE7:
    case External::ABORT_SIGNAL:
    case External::SUBREQUEST_CHANNEL_TOKEN:
    case External::ACTOR_CLASS_CHANNEL_TOKEN:
    case External::DELAYED_SUBREQUEST_CHANNEL_TOKEN:
    case External::DELAYED_ACTOR_CLASS_CHANNEL_TOKEN:
    case External::SOCKET:
    case External::DURABLE_OBJECT_SNAPSHOT:
    case External::EMAIL_FWDR:
      return Replayability::INELIGIBLE;
  }
  // A discriminant outside the known range, e.g. from a newer schema.
  return Replayability::INELIGIBLE;
}

}  // namespace

JsRpcCallPlan::JsRpcCallPlan(kj::Own<capnp::MallocMessageBuilder> message,
    kj::Array<const byte> serializedData,
    size_t serializedDataCapacity,
    RpcSerializerExternalHandler::Replayability serializerReplayability)
    : message(kj::mv(message)),
      serializedData(kj::mv(serializedData)),
      serializedDataCapacity(serializedDataCapacity),
      replayable(false) {
  using Replayability = RpcSerializerExternalHandler::Replayability;

  KJ_REQUIRE(this->serializedData.size() <= this->serializedDataCapacity,
      "serialized RPC data exceeds its buffer capacity");

  auto operation = getParams().getOperation();
  if (operation.isGetProperty()) {
    // For a retryable target, undelivered property reads count as eligible in the retry metrics
    // even when replay memory reservation prevents retry requests.
    KJ_REQUIRE(this->serializedData.size() == 0,
        "RPC property call plan unexpectedly contains serialized arguments");
    replayable = true;
    return;
  }

  KJ_REQUIRE(operation.hasCallWithArgs() == (this->serializedData.size() > 0),
      "RPC call plan has inconsistent serialized arguments");
  if (serializerReplayability != Replayability::REPLAYABLE) return;
  for (auto external: operation.getCallWithArgs().getExternals()) {
    if (classifyExternalReplayability(external) != Replayability::REPLAYABLE) return;
  }
  replayable = true;
}

void JsRpcCallPlan::copyTo(rpc::JsRpcTarget::CallParams::Builder builder) {
  auto params = getParams();
  switch (params.which()) {
    case rpc::JsRpcTarget::CallParams::METHOD_NAME:
      builder.setMethodName(params.getMethodName());
      break;
    case rpc::JsRpcTarget::CallParams::METHOD_PATH:
      builder.setMethodPath(params.getMethodPath());
      break;
  }

  auto operation = params.getOperation();
  if (operation.isCallWithArgs()) {
    if (operation.hasCallWithArgs()) {
      builder.getOperation().setCallWithArgs(operation.getCallWithArgs());
      builder.getOperation().getCallWithArgs().setV8Serialized(serializedData);
    }
  } else {
    builder.getOperation().setGetProperty();
  }
}

RpcDeserializerExternalHandler::~RpcDeserializerExternalHandler() noexcept(false) {
  KJ_DTOR_ASSERT(i == externals.size(), "deserialization did not consume all of the externals");
}

rpc::JsValue::External::Reader RpcDeserializerExternalHandler::read() {
  KJ_ASSERT(i < externals.size());
  return externals[i++];
}

void RpcDeserializerExternalHandler::prepare(jsg::Lock& js, IoContext& ioctx) {
  KJ_ASSERT(!prepared, "prepare() may only be called once");

  slots.resize(externals.size());
  for (uint index = 0; index < externals.size(); index++) {
    auto external = externals[index];
    switch (external.which()) {
      case rpc::JsValue::External::READABLE_STREAM:
        slots[index].value = hydrateRpcReadableStream(js, ioctx, external.getReadableStream());
        break;
      case rpc::JsValue::External::WRITABLE_STREAM:
        slots[index].value = hydrateRpcWritableStream(js, ioctx, external.getWritableStream());
        break;
      case rpc::JsValue::External::SOCKET: {
        KJ_REQUIRE(index + 2 < externals.size(),
            "socket external is missing its stream externals, possible corruption");
        auto socket =
            hydrateRpcSocket(js, ioctx, external, externals[index + 1], externals[index + 2]);
        auto& handler = KJ_ASSERT_NONNULL(js.tryGetTypeHandler<jsg::Ref<Socket>>());
        slots[index].value = jsg::JsRef(js,
            KJ_ASSERT_NONNULL(
                jsg::JsValue(handler.wrap(js, kj::mv(socket))).tryCast<jsg::JsObject>()));
        // The socket subsumed its two adjacent stream externals: record the span for the
        // claim's index advance and skip them here so they are not hydrated again (the ++
        // covers the second one).
        slots[index].span = 3;
        index += 2;
        break;
      }
      default:
        // Every other external type deserializes without executing JavaScript, directly under
        // the graph read; no hydration needed.
        break;
    }
  }
  prepared = true;
}

template <typename T>
T RpcDeserializerExternalHandler::claimPrebuilt() {
  // prepare() runs whenever the value has externals, so it can only have been skipped if the
  // message carries a stream or socket tag with an empty external table.
  KJ_REQUIRE(prepared, "external table slot type doesn't match serialization tag");
  KJ_ASSERT(i < slots.size());
  auto& slot = slots[i];
  auto& value =
      KJ_REQUIRE_NONNULL(slot.value, "external table slot type doesn't match serialization tag");
  KJ_REQUIRE(value.template is<T>(), "external table slot type doesn't match serialization tag");
  T result = kj::mv(value.template get<T>());
  slot.value = kj::none;
  i += slot.span;
  return kj::mv(result);
}

JsReadableStream RpcDeserializerExternalHandler::claimPrebuiltReadable() {
  return claimPrebuilt<JsReadableStream>();
}

JsWritableStream RpcDeserializerExternalHandler::claimPrebuiltWritable() {
  return claimPrebuilt<JsWritableStream>();
}

jsg::JsRef<jsg::JsObject> RpcDeserializerExternalHandler::claimPrebuiltSocket() {
  return claimPrebuilt<jsg::JsRef<jsg::JsObject>>();
}

namespace {

struct SerializedJsValue {
  kj::Array<const byte> data;
  size_t dataCapacity;
  capnp::MessageSize sizeHint;
};

SerializedJsValue serializeJsValue(
    jsg::Lock& js, jsg::JsValue value, RpcSerializerExternalHandler& externalHandler) {
  jsg::Serializer serializer(js,
      jsg::Serializer::Options{
        .version = 15,
        .omitHeader = false,
        .treatClassInstancesAsPlainObjects = false,
        .externalHandler = externalHandler,
      });
  serializer.write(js, value);
  auto released = serializer.release();
  kj::Array<const byte> data = kj::mv(released.data);
  JSG_ASSERT(data.size() <= MAX_JS_RPC_MESSAGE_SIZE, Error,
      "Serialized RPC arguments or return values are limited to 32MiB, but the size of this value "
      "was: ",
      data.size(), " bytes.");

  capnp::MessageSize hint{0, 0};
  hint.wordCount += (data.size() + sizeof(capnp::word) - 1) / sizeof(capnp::word);
  hint.wordCount += capnp::sizeInWords<rpc::JsValue>();
  hint.wordCount += externalHandler.size() * capnp::sizeInWords<rpc::JsValue::External>();
  hint.capCount += externalHandler.size();

  return {
    .data = kj::mv(data),
    .dataCapacity = released.dataCapacity,
    .sizeHint = hint,
  };
}

void buildJsValueExternals(
    rpc::JsValue::Builder builder, RpcSerializerExternalHandler& externalHandler) {
  if (externalHandler.size() > 0) {
    builder.adoptExternals(
        externalHandler.build(capnp::Orphanage::getForMessageContaining(builder)));
  }
}

struct DeserializeResult {
  jsg::JsValue value;
  kj::Own<RpcStubDisposalGroup> disposalGroup;
};

// Call to construct a JS value from an `rpc::JsValue`.
DeserializeResult deserializeJsValue(jsg::Lock& js,
    rpc::JsValue::Reader reader,
    kj::Maybe<TraceContextParent> originatingCall,
    kj::StringPtr diagnosticContext) {
  auto disposalGroup = kj::heap<RpcStubDisposalGroup>();

  RpcDeserializerExternalHandler externalHandler(
      reader.getExternals(), *disposalGroup, kj::mv(originatingCall));
  if (reader.getExternals().size() > 0) {
    // Materialize the externals that need JavaScript execution (streams, sockets) before
    // readValue() begins the graph read, during which JS execution is forbidden. See
    // RpcDeserializerExternalHandler::prepare().
    externalHandler.prepare(js, IoContext::current());
  }

  jsg::Deserializer deserializer(js, reader.getV8Serialized(), kj::none, kj::none,
      jsg::Deserializer::Options{
        .version = 15,
        .readHeader = true,
        // Errors passed through rather than thrown drop the received stack and use the local
        // one; see preserveStackInErrors for which errors this applies to.
        .preserveStackInErrors = false,
        .externalHandler = externalHandler,
        .diagnosticContext = diagnosticContext,
      });

  return {
    .value = deserializer.readValue(js),
    .disposalGroup = kj::mv(disposalGroup),
  };
}

// Does deserializeJsValue() and then adds a `dispose()` method to the returned object (if it is
// an object) which disposes all stubs therein.
jsg::JsValue deserializeRpcReturnValue(jsg::Lock& js,
    rpc::JsRpcTarget::CallResults::Reader callResults,
    kj::Maybe<TraceContextParent> originatingCall) {
  auto [value, disposalGroup] =
      deserializeJsValue(js, callResults.getResult(), kj::mv(originatingCall), "RPC result");

  // If the object had a disposer on the callee side, it will run when we discard the callPipeline,
  // so attach that to the disposal group on the caller side. If the returned object did NOT have
  // a disposer then we should discard callPipeline so that we don't hold open the callee's
  // context for no reason.
  if (callResults.getHasDisposer()) {
    disposalGroup->setCallPipeline(
        IoContext::current().addObject(kj::heap(callResults.getCallPipeline())));
  }

  KJ_IF_SOME(obj, value.tryCast<jsg::JsObject>()) {
    if (obj.isInstanceOf<JsRpcStub>(js)) {
      // We're returning a plain stub. We don't need to override its `dispose` method.
      disposalGroup->disownAll();
    } else {
      // Add a dispose method to the return object that disposes the DisposalGroup.
      v8::Local<v8::Value> func = js.wrapSimpleFunction(js.v8Context(),
          [disposalGroup = kj::mv(disposalGroup)](jsg::Lock&,
              const v8::FunctionCallbackInfo<v8::Value>&) mutable { disposalGroup->disposeAll(); });
      obj.setNonEnumerable(js, js.symbolDispose(), jsg::JsValue(func));
    }
  } else {
    // Result wasn't an object, so it must not contain any stubs.
    KJ_ASSERT(disposalGroup->empty());
  }

  return value;
}

// A membrane which attaches some object until it is destroyed.
//
// TODO(cleanup): This is generally useful, should it be part of capnp?
class AttachmentMembrane final: public capnp::MembranePolicy, public kj::Refcounted {
 public:
  explicit AttachmentMembrane(kj::Own<void> attachment): attachment(kj::mv(attachment)) {}

  kj::Maybe<capnp::Capability::Client> inboundCall(
      uint64_t interfaceId, uint16_t methodId, capnp::Capability::Client target) override {
    return kj::none;
  }

  kj::Maybe<capnp::Capability::Client> outboundCall(
      uint64_t interfaceId, uint16_t methodId, capnp::Capability::Client target) override {
    return kj::none;
  }

  kj::Own<MembranePolicy> addRef() override {
    return kj::addRef(*this);
  }

 private:
  kj::Own<void> attachment;
};

// Given a value, check if it has a dispose method and, if so, invoke it.
void tryCallDisposeMethod(jsg::Lock& js, jsg::JsValue value) {
  js.withinHandleScope([&]() {
    KJ_IF_SOME(obj, value.tryCast<jsg::JsObject>()) {
      auto dispose = obj.get(js, js.symbolDispose());
      if (dispose.isFunction()) {
        jsg::check(v8::Local<v8::Value>(dispose).As<v8::Function>()->Call(
            js.v8Context(), value, 0, nullptr));
      }
    }
  });
}

kj::Maybe<IoOwn<TraceContextParent>> ownOriginatingCall(
    IoContext& ioCtx, kj::Maybe<TraceContextParent> originatingCall) {
  KJ_IF_SOME(call, originatingCall) {
    return ioCtx.addObject(kj::heap(kj::mv(call)));
  }
  return kj::none;
}

kj::Maybe<IoOwn<TraceContextParent>> ownOriginatingCall(
    kj::Maybe<TraceContextParent> originatingCall) {
  KJ_IF_SOME(call, originatingCall) {
    return IoContext::current().addObject(kj::heap(kj::mv(call)));
  }
  return kj::none;
}

}  // namespace

// Whether a disconnect before pipeline commitment waits for a retry decision before it is
// classified, since pipeline use can still commit the call until then.
WD_STRONG_BOOL(DeferActorRpcFailure);

class JsRpcCallAttemptObserver final: public kj::Refcounted {
 public:
  explicit JsRpcCallAttemptObserver(DeferActorRpcFailure deferFailure)
      : deferFailure(deferFailure) {}

  void markPipelineCommitted() {
    pipelineCommitted = true;
    KJ_IF_SOME(observer, pendingFailureObserver) {
      observer->markPipelineCommitted();
      pendingFailureObserver = kj::none;
    }
  }

  void recordSuccess(OutgoingActorCallObserver& observer) {
    if (pipelineCommitted) observer.markPipelineCommitted();
    observer.recordSuccess();
  }

  void recordFailure(kj::Own<OutgoingActorCallObserver> observer, kj::Exception& exception) {
    if (pipelineCommitted) {
      observer->markPipelineCommitted();
    }
    if (deferFailure.toBool() && !pipelineCommitted &&
        exception.getType() == kj::Exception::Type::DISCONNECTED) {
      observer->recordFailureAwaitingRetryDecision(exception);
      pendingFailureObserver = kj::mv(observer);
    } else {
      observer->recordFailure(exception);
    }
  }

 private:
  DeferActorRpcFailure deferFailure;
  kj::Maybe<kj::Own<OutgoingActorCallObserver>> pendingFailureObserver;
  bool pipelineCommitted = false;
};

class JsRpcCallRetryState final: public kj::Refcounted {
 public:
  struct StartedAttempt {
    kj::Promise<capnp::Response<rpc::JsRpcTarget::CallResults>> promise;
    TraceContext callSpan;
  };

  JsRpcCallRetryState(jsg::Ref<JsRpcClientProvider> parent,
      kj::Maybe<kj::String> name,
      JsRpcOperation operation,
      JsRpcCallPlan callPlan,
      kj::Rc<ActorCallRetryState> retryState,
      kj::Own<JsRpcReplayMemoryTracker> replayMemoryTracker,
      rpc::JsRpcTarget::CallResults::Pipeline pipeline,
      kj::Maybe<kj::Rc<JsRpcCallAttemptObserver>> attemptObserver,
      kj::Maybe<TraceContextParent> callSpanParents,
      kj::Maybe<kj::Rc<kj::Canceler>> callCanceler,
      kj::Maybe<rpc::JsRpcTarget::Client> sentOn)
      : parent(kj::mv(parent)),
        name(kj::mv(name)),
        operation(operation),
        callPlan(kj::mv(callPlan)),
        retryState(kj::mv(retryState)),
        replayMemoryTracker(kj::mv(replayMemoryTracker)),
        pipeline(nullptr),
        attemptObserver(kj::mv(attemptObserver)),
        callSpanParents(kj::mv(callSpanParents)),
        callCanceler(kj::mv(callCanceler)),
        sentOn(kj::mv(sentOn)) {
    setPipeline(kj::mv(pipeline));
  }

  // Commitment only prevents replay; the logical call is still in flight until it settles, so
  // dropping a committed attempt is still a cancellation.
  ~JsRpcCallRetryState() noexcept(false) {
    KJ_IF_SOME(state, retryState) {
      state->recordCanceled();
    }
  }

  JsRpcClientProvider::ClientForOneCall commitToCurrentAttempt() {
    KJ_IF_SOME(observer, attemptObserver) {
      observer->markPipelineCommitted();
    }
    KJ_IF_SOME(fulfiller, backoffCommitFulfiller) {
      setBrokenPipeline(KJ_ASSERT_NONNULL(retryState)->getOriginalFailure());
      fulfiller->fulfill();
      backoffCommitFulfiller = kj::none;
    }
    committed = true;
    releaseReplayState();
    return {
      .client = pipeline.getCallPipeline(),
      .callSpanParents =
          callSpanParents.map([](TraceContextParent& value) { return value.addRef(); }),
    };
  }

  bool isCommitted() const {
    return committed;
  }

  // The capability that the current attempt was sent on, if it was sent with
  // `callPipelineOptional`.
  kj::Maybe<rpc::JsRpcTarget::Client> getSentOn() {
    return sentOn;
  }

  kj::Promise<void> beginBackoff() {
    KJ_REQUIRE(!committed && retryState != kj::none && backoffCommitFulfiller == kj::none);
    auto paf = kj::newPromiseAndFulfiller<void>();
    backoffCommitFulfiller = kj::mv(paf.fulfiller);
    return kj::mv(paf.promise);
  }

  void finishBackoffWait() {
    backoffCommitFulfiller = kj::none;
  }

  void finishSuccess() {
    pipelineMembrane->retainRevoker(kj::mv(pipelineRevoker));
    releaseReplayState();
    retryState = kj::none;
  }

  void finishFailure(const kj::Exception& exception) {
    if (!committed) {
      setBrokenPipeline(exception.clone());
    }
    releaseReplayState();
    retryState = kj::none;
  }

  ActorCallRetryState& getRetryState() {
    return *KJ_ASSERT_NONNULL(retryState);
  }

  kj::Exception handleCommittedFailure(kj::Exception exception) {
    auto result = getRetryState().handleCommittedAttemptFailure(kj::mv(exception));
    pipelineRevoker->reject(result.clone());
    return result;
  }

  void cancelAttempt(const kj::Exception& exception) {
    KJ_IF_SOME(canceler, attemptCanceler) {
      canceler->cancel(exception.clone());
      attemptCanceler = kj::none;
    }
    pipelineRevoker->reject(exception.clone());
    setBrokenPipeline(exception.clone());
  }

  // Frees the retained call plan and its memory reservation. Holds no JS heap references, so it
  // may run at native settlement, before the isolate lock is reacquired.
  void releaseReplayPayload() {
    name = kj::none;
    callPlan = kj::none;
    replayMemoryTracker->release();
  }

  void onRetryAccepted() {
    KJ_ASSERT_NONNULL(parent)->onActorCallRetry();
  }

  StartedAttempt startAttempt(jsg::Lock& js, ActorCallRetryState::Attempt attempt);

  // Lets disposing the JsRpcPromise cancel `promise`, an attempt or a backoff wait. The canceled
  // promise rejects past the retry logic, so a canceled call is never retried.
  template <typename T>
  kj::Promise<T> wrapCancelable(kj::Promise<T> promise) {
    KJ_IF_SOME(exception, canceledWith) {
      return exception.clone();
    }
    KJ_IF_SOME(canceler, callCanceler) {
      return canceler->wrap(kj::mv(promise)).attach(canceler.addRef());
    }
    return kj::mv(promise);
  }

  // Called when the JsRpcPromise is disposed. The JsRpcPromise cancels the canceler itself; this
  // covers the gaps between one attempt or backoff wait settling and the next one starting, when
  // the canceler wraps nothing.
  void cancelCall(kj::Exception exception) {
    canceledWith = kj::mv(exception);
  }

  // The exception the call was canceled with, if its JsRpcPromise was disposed.
  kj::Maybe<kj::Exception> getCancellation() const {
    return canceledWith.map([](const kj::Exception& exception) { return exception.clone(); });
  }

 private:
  void releaseReplayState() {
    parent = kj::none;
    attemptObserver = kj::none;
    releaseReplayPayload();
  }

  void setBrokenPipeline(kj::Exception exception) {
    auto broken = capnp::newBrokenPipeline(kj::mv(exception));
    pipeline = rpc::JsRpcTarget::CallResults::Pipeline(capnp::AnyPointer::Pipeline(kj::mv(broken)));
  }

  void setPipeline(rpc::JsRpcTarget::CallResults::Pipeline value) {
    auto paf = kj::newPromiseAndFulfiller<void>();
    auto membrane = kj::refcounted<RevokerMembrane>(kj::mv(paf.promise));
    pipeline = capnp::membranePipeline(kj::mv(value), membrane->addRef());
    pipelineMembrane = kj::mv(membrane);
    pipelineRevoker = kj::mv(paf.fulfiller);
  }

  kj::Maybe<jsg::Ref<JsRpcClientProvider>> parent;
  kj::Maybe<kj::String> name;
  JsRpcOperation operation;
  kj::Maybe<JsRpcCallPlan> callPlan;
  kj::Maybe<kj::Rc<ActorCallRetryState>> retryState;
  kj::Own<JsRpcReplayMemoryTracker> replayMemoryTracker;
  rpc::JsRpcTarget::CallResults::Pipeline pipeline;
  kj::Own<RevokerMembrane> pipelineMembrane;
  kj::Own<kj::PromiseFulfiller<void>> pipelineRevoker;
  kj::Maybe<kj::Rc<JsRpcCallAttemptObserver>> attemptObserver;
  kj::Maybe<kj::Rc<kj::Canceler>> attemptCanceler;
  kj::Maybe<TraceContextParent> callSpanParents;
  kj::Maybe<kj::Own<kj::PromiseFulfiller<void>>> backoffCommitFulfiller;
  kj::Maybe<kj::Rc<kj::Canceler>> callCanceler;
  kj::Maybe<kj::Exception> canceledWith;
  kj::Maybe<rpc::JsRpcTarget::Client> sentOn;
  bool committed = false;
};

JsRpcPromise::JsRpcPromise(jsg::JsRef<jsg::JsPromise> inner,
    kj::Own<WeakRef> weakRefParam,
    PendingPipeline pipeline,
    kj::Maybe<TraceContextParent> originatingCall,
    kj::Maybe<ActorCallTargetRetryable> actorTargetRetryability,
    kj::Maybe<IoOwn<JsRpcReplayMemoryTracker>> replayMemoryTracker,
    kj::Maybe<IoOwn<JsRpcCallAttemptObserver>> attemptObserver,
    kj::Maybe<IoOwn<kj::Canceler>> callCanceler,
    kj::Maybe<IoOwn<JsRpcPipelinedCall>> pipelinedCall,
    kj::Maybe<IoOwn<rpc::JsRpcTarget::Client>> sentOn)
    : inner(kj::mv(inner)),
      weakRef(kj::mv(weakRefParam)),
      originatingCall(ownOriginatingCall(kj::mv(originatingCall))),
      actorTargetRetryability(actorTargetRetryability),
      replayMemoryTracker(kj::mv(replayMemoryTracker)),
      attemptObserver(kj::mv(attemptObserver)),
      state(
          Pending{kj::mv(pipeline), kj::mv(callCanceler), kj::mv(pipelinedCall), kj::mv(sentOn)}) {
  KJ_REQUIRE(weakRef->ref == kj::none);
  weakRef->ref = *this;
}
JsRpcPromise::~JsRpcPromise() noexcept(false) {
  weakRef->ref = kj::none;
}

void JsRpcPromise::resolve(jsg::Lock& js, jsg::JsValue result) {
  if (state.is<Pending>()) {
    bool isStub = false;
    KJ_IF_SOME(object, result.tryCast<jsg::JsObject>()) {
      KJ_IF_SOME(_, object.tryUnwrapAs<JsRpcStub>(js)) {
        isStub = true;
      }
    }
    if (!isStub) {
      actorTargetRetryability = kj::none;
    }
    state = Resolved{
      .result = jsg::Value(js.v8Isolate, result),
      .ctxCheck = IoContext::current().addObject(*this),
    };
  } else {
    // We'd better dispose this.
    tryCallDisposeMethod(js, result);
  }
}

void JsRpcPromise::reject(kj::Exception exception) {
  if (state.is<Pending>()) {
    state = Rejected{
      .exception = kj::mv(exception),
      .ctxCheck = IoContext::current().addObject(*this),
    };
  }
}

void JsRpcPromise::setOriginatingCall(kj::Maybe<TraceContextParent> value) {
  originatingCall = ownOriginatingCall(kj::mv(value));
}

void JsRpcPromise::dispose(jsg::Lock& js) {
  KJ_SWITCH_ONEOF(state) {
    KJ_CASE_ONEOF(pending, Pending) {
      KJ_IF_SOME(canceler, pending.callCanceler) {
        // The caller doesn't want the result, so cancel the call. Dropping the pipeline below
        // releases the call's answer, which lets the callee cancel its side. If the response
        // has already arrived, the canceler wraps nothing and the result is disposed on delivery.
        auto exception = JSG_KJ_EXCEPTION(DISCONNECTED, DOMAbortError,
            "The RPC call was canceled because its promise was disposed.");
        KJ_IF_SOME(retryState, pending.pipeline.tryGet<IoOwn<JsRpcCallRetryState>>()) {
          retryState->cancelCall(exception.clone());
        }
        // Whoever awaits the promise sees the rejection. Nobody else asked to be told.
        inner.getHandle(js).markAsHandled(js);
        canceler->cancel(exception);
      }
    }
    KJ_CASE_ONEOF(resolved, Resolved) {
      // Disposing the promise implies disposing the final result.
      tryCallDisposeMethod(js, jsg::JsValue(resolved.result.getHandle(js)));
    }
    KJ_CASE_ONEOF(rejected, Rejected) {}
    KJ_CASE_ONEOF(disposed, Disposed) {}
  }

  state = Disposed();
  weakRef->disposed = true;
  originatingCall = kj::none;
  actorTargetRetryability = kj::none;
}

// See comment at call site for explanation.
static rpc::JsRpcTarget::Client makeJsRpcTargetForSingleLoopbackCall(
    jsg::Lock& js, jsg::JsObject obj);

// Returns a target that wraps an empty object, so that every call on it fails the way a call for
// a property that an object lacks does. What a call made on a result that cannot be pipelined on
// is delivered to.
static rpc::JsRpcTarget::Client makeEmptyObjectJsRpcTarget(jsg::Lock& js);

JsRpcClientProvider::ClientForOneCall JsRpcPromise::getClientForOneCall(
    jsg::Lock& js, kj::Maybe<ActorCallRetryState::Attempt> actorCallAttempt) {
  KJ_REQUIRE(actorCallAttempt == kj::none, "actor call attempt supplied to a transient RPC target");
  auto callSpanParents =
      originatingCall.map([](IoOwn<TraceContextParent>& p) { return p->addRef(); });
  KJ_SWITCH_ONEOF(state) {
    KJ_CASE_ONEOF(pending, Pending) {
      KJ_IF_SOME(tracker, replayMemoryTracker) {
        tracker->release();
      }
      KJ_SWITCH_ONEOF(pending.pipeline) {
        KJ_CASE_ONEOF(pipeline, IoOwn<rpc::JsRpcTarget::CallResults::Pipeline>) {
          KJ_IF_SOME(observer, attemptObserver) {
            observer->markPipelineCommitted();
          }
          ClientForOneCall result{
            .client = pipeline->getCallPipeline(),
            .callSpanParents = kj::mv(callSpanParents),
          };
          KJ_IF_SOME(sentOn, pending.sentOn) {
            result.pipelineOf = JsRpcPipelinedCall::Target{
              .returnedPipeline = whenPipelineReturned(pending),
              .sentOn = *sentOn,
              .pipelinedCall = pending.pipelinedCall.map(
                  [](IoOwn<JsRpcPipelinedCall>& call) { return call->addRef(); }),
            };
          }
          return result;
        }
        KJ_CASE_ONEOF(retryState, IoOwn<JsRpcCallRetryState>) {
          auto result = retryState->commitToCurrentAttempt();
          KJ_IF_SOME(sentOn, retryState->getSentOn()) {
            // A call that is retried was not itself pipelined.
            result.pipelineOf = JsRpcPipelinedCall::Target{
              .returnedPipeline = whenPipelineReturned(pending),
              .sentOn = kj::mv(sentOn),
            };
          }
          return result;
        }
      }
      KJ_UNREACHABLE;
    }
    KJ_CASE_ONEOF(resolved, Resolved) {
      // Dereference `ctxCheck` just to verify we're running in the correct context. (If not,
      // this will throw.)
      *resolved.ctxCheck;

      // A value was already returned, and we closed the original RPC pipeline. But the application
      // kept the promise around and is still trying to pipeline on it. What do we do?
      //
      // A naive answer would be: We just return the actual value that was returned originally.
      // Like if someone asked for `promise.foo.bar`, we just give them `returnValue.foo.bar`.
      //
      // That doesn't quite work, for a couple reasons:
      // * If the caller is awaiting a property, they expect the result will have a `dispose()`
      //   method added to it, and that any stubs in the result will be independently disposable.
      //   This essentially means we need to clone the value so that we can dup() all the stubs and
      //   modify the result.
      // * If the caller is trying to make a pipelined RPC call, they expect this call to go
      //   through all the usual RPC machinery. They do NOT expect that this is going to be a local
      //   call.
      //
      // The easiest way to make this all just work is... to actually wrap the value in a one-off
      // RPC stub, and make a real RPC on it.

      return {
        .client = js.withinHandleScope([&]() -> rpc::JsRpcTarget::Client {
        auto value = jsg::JsValue(resolved.result.getHandle(js));

        KJ_IF_SOME(obj, value.tryCast<jsg::JsObject>()) {
          KJ_IF_SOME(stub, obj.tryUnwrapAs<JsRpcStub>(js)) {
            // Oh, the return value is actually a stub itself. Just use it.
            return stub->getClient();
          } else {
            // Must be a plain object.
            return makeJsRpcTargetForSingleLoopbackCall(js, obj);
          }
        } else {
          JSG_FAIL_REQUIRE(TypeError, "Can't pipeline on RPC that did not return an object.");
        }
      }),
        .callSpanParents = kj::mv(callSpanParents),
      };
    }
    KJ_CASE_ONEOF(rejected, Rejected) {
      // Dereference `ctxCheck` just to verify we're running in the correct context. (If not,
      // this will throw.)
      *rejected.ctxCheck;
      return {
        .client = rejected.exception.clone(),
        .callSpanParents = kj::mv(callSpanParents),
      };
    }
    KJ_CASE_ONEOF(disposed, Disposed) {
      return {.client = JSG_KJ_EXCEPTION(FAILED, Error, "RPC promise used after being disposed.")};
    }
  }
  KJ_UNREACHABLE;
}

kj::Promise<bool> JsRpcPromise::whenPipelineReturned(Pending& pending) {
  if (!weakRef->callInFlight) {
    // The call failed before it was sent. Its pipeline is broken, and calls made on it fail with
    // the reason.
    return true;
  }
  KJ_IF_SOME(promise, pending.pipelineReturned) {
    return promise->addBranch();
  }
  auto paf = kj::newPromiseAndFulfiller<bool>();
  auto& ioContext = IoContext::current();
  weakRef->pipelineReturned = ioContext.addObject(kj::mv(paf.fulfiller));
  return pending.pipelineReturned.emplace(ioContext.addObject(kj::heap(paf.promise.fork())))
      ->addBranch();
}

kj::Maybe<ActorCallTargetRetryable> JsRpcPromise::getActorTargetRetryability() {
  return actorTargetRetryability;
}

void JsRpcProperty::appendPath(kj::Vector<kj::StringPtr>& path) {
  parent->appendPath(path);
  path.add(name);
}

JsRpcClientProvider::ClientForOneCall JsRpcProperty::getClientForOneCall(
    jsg::Lock& js, kj::Maybe<ActorCallRetryState::Attempt> actorCallAttempt) {
  return parent->getClientForOneCall(js, kj::mv(actorCallAttempt));
}

namespace {

struct JsRpcPromiseAndPipeline {
  jsg::JsPromise promise;
  kj::Own<JsRpcPromise::WeakRef> weakRef;
  kj::OneOf<rpc::JsRpcTarget::CallResults::Pipeline, kj::Rc<JsRpcCallRetryState>> pipeline;

  // The jsRpcCall of the call that produced this promise, so calls pipelined on the promise
  // nest under it. Absent when untraced, and on the error paths where no call span was opened.
  kj::Maybe<TraceContextParent> originatingCall;
  kj::Maybe<ActorCallTargetRetryable> actorTargetRetryability;
  kj::Maybe<IoOwn<JsRpcReplayMemoryTracker>> replayMemoryTracker;
  kj::Maybe<kj::Rc<JsRpcCallAttemptObserver>> attemptObserver;
  kj::Maybe<kj::Rc<kj::Canceler>> callCanceler;

  // Set if the call was made on the result of a call that had not returned yet.
  kj::Maybe<kj::Rc<JsRpcPipelinedCall>> pipelinedCall;

  // The capability that the call was sent on, if the call was sent with `callPipelineOptional`
  // and is not retried.
  kj::Maybe<rpc::JsRpcTarget::Client> sentOn;

  jsg::Ref<JsRpcPromise> asJsRpcPromise(jsg::Lock& js) && {
    auto makePromise = [&](JsRpcPromise::PendingPipeline pendingPipeline) {
      auto ownAttemptObserver = attemptObserver.map([](kj::Rc<JsRpcCallAttemptObserver>& observer) {
        return IoContext::current().addObject(observer.addRef());
      });
      auto ownCallCanceler = callCanceler.map([](kj::Rc<kj::Canceler>& canceler) {
        return IoContext::current().addObject(canceler.addRef().toOwn());
      });
      auto ownPipelinedCall = pipelinedCall.map([](kj::Rc<JsRpcPipelinedCall>& call) {
        return IoContext::current().addObject(call.addRef());
      });
      auto ownSentOn = sentOn.map([](rpc::JsRpcTarget::Client& client) {
        return IoContext::current().addObject(kj::heap(kj::mv(client)));
      });
      return js.alloc<JsRpcPromise>(jsg::JsRef<jsg::JsPromise>(js, promise), kj::mv(weakRef),
          kj::mv(pendingPipeline), kj::mv(originatingCall), actorTargetRetryability,
          kj::mv(replayMemoryTracker), kj::mv(ownAttemptObserver), kj::mv(ownCallCanceler),
          kj::mv(ownPipelinedCall), kj::mv(ownSentOn));
    };
    KJ_SWITCH_ONEOF(pipeline) {
      KJ_CASE_ONEOF(pipeline, rpc::JsRpcTarget::CallResults::Pipeline) {
        return makePromise(IoContext::current().addObject(kj::heap(kj::mv(pipeline))));
      }
      KJ_CASE_ONEOF(retryState, kj::Rc<JsRpcCallRetryState>) {
        return makePromise(IoContext::current().addObject(kj::mv(retryState)));
      }
    }
    KJ_UNREACHABLE;
  }
};

static void setJsRpcCallSpanTags(TraceContext& span,
    JsRpcClientProvider& parent,
    kj::Maybe<const kj::String&> name,
    kj::ArrayPtr<const kj::StringPtr> path,
    JsRpcOperation operation) {
  // Guard tag population on observation: `setTag` no-ops when unobserved, but its arguments
  // (notably the `kj::strArray` join below) are evaluated eagerly, so skip them entirely on
  // the untraced hot path.
  if (span.isObserved()) {
    span.setTag("jsrpc.target_kind"_kjc, parent.getRpcTargetKind());
    span.setTag(
        "jsrpc.operation"_kjc, operation == JsRpcOperation::CALL ? "call"_kjc : "getProperty"_kjc);
    // Empty path and no name means the stub itself is being invoked as a function.
    if (path.size() == 0 && name == kj::none) {
      span.setTag("jsrpc.method"_kjc, "(this)"_kjc);
    } else if (path.size() == 0) {
      KJ_IF_SOME(n, name) {
        span.setTag("jsrpc.method"_kjc, n.asPtr());
      }
    } else {
      kj::Vector<kj::StringPtr> fullPath(path.size() + 1);
      fullPath.addAll(path);
      KJ_IF_SOME(n, name) {
        fullPath.add(n);
      }
      span.setTag("jsrpc.method"_kjc, kj::strArray(fullPath, "."));
    }
  }
}

// Creates the per-call client-side `jsRpcCall` span, nested under `callSpanParents` when
// provided (set by Fetcher for root sessions and by JsRpcStub for follow-up calls on returned
// stubs/promises) or under the current async context's spans otherwise.
static TraceContext makeJsRpcCallSpan(IoContext& ioContext,
    JsRpcClientProvider& parent,
    kj::Maybe<const kj::String&> name,
    kj::ArrayPtr<const kj::StringPtr> path,
    kj::Maybe<TraceContextParent> callSpanParents,
    JsRpcOperation operation) {
  TraceContextParent parents = kj::mv(callSpanParents).orDefault([&] {
    return TraceContextParent(ioContext.getCurrentTraceSpan(), ioContext.getCurrentUserTraceSpan());
  });
  TraceContext span = parents.newChild("jsRpcCall"_kjc);
  setJsRpcCallSpanTags(span, parent, name, path, operation);
  return span;
}

TraceContext prepareJsRpcCallAttempt(IoContext& ioContext,
    JsRpcClientProvider& parent,
    kj::Maybe<const kj::String&> name,
    kj::ArrayPtr<const kj::StringPtr> path,
    JsRpcOperation operation,
    JsRpcClientProvider::ClientForOneCall& oneCall) {
  TraceContext callSpan;
  KJ_IF_SOME(span, oneCall.callSpan) {
    callSpan = kj::mv(span);
    setJsRpcCallSpanTags(callSpan, parent, name, path, operation);
  } else {
    callSpan = makeJsRpcCallSpan(
        ioContext, parent, name, path, kj::mv(oneCall.callSpanParents), operation);
  }
  return callSpan;
}

kj::Promise<capnp::Response<rpc::JsRpcTarget::CallResults>> observeActorRpcCallAttempt(
    kj::Own<OutgoingActorCallObserver> observer,
    kj::Rc<JsRpcCallAttemptObserver> observerState,
    kj::Promise<capnp::Response<rpc::JsRpcTarget::CallResults>> promise);

struct JsRpcCallDispatch {
  kj::Promise<capnp::Response<rpc::JsRpcTarget::CallResults>> promise;
  rpc::JsRpcTarget::CallResults::Pipeline pipeline;
  kj::Maybe<kj::Rc<JsRpcCallAttemptObserver>> attemptObserver;

  // The capability that the call was sent on, if it was sent with `callPipelineOptional`. A call
  // pipelined on a result that came back without a pipeline is sent to it again, to be failed.
  kj::Maybe<rpc::JsRpcTarget::Client> sentOn;
};

JsRpcCallDispatch dispatchJsRpcCall(IoContext& ioContext,
    rpc::JsRpcTarget::Client client,
    JsRpcCallPlan& callPlan,
    TraceContext& callSpan,
    kj::Maybe<ActorCallTargetRetryable> targetRetryability,
    DeferActorRpcFailure deferFailure,
    kj::Maybe<kj::Rc<JsRpcPipelinedCall>> pipelinedCall = kj::none) {
  auto builder = client.callRequest();
  callPlan.copyTo(builder);
  KJ_IF_SOME(callerSpanContext, callSpan.getUserSpanParent().toSpanContext()) {
    callerSpanContext.toCapnp(builder.initCallerSpanContext());
  }
  builder.getResultsStreamHandler().setExternalPusher(ioContext.getExternalPusher());
  kj::Maybe<rpc::JsRpcTarget::Client> sentOn;
  if (util::Autogate::isEnabled(util::AutogateKey::JSRPC_OPTIONAL_CALL_PIPELINE)) {
    builder.setCallPipelineOptional(true);
    sentOn = client;
  }

  auto parts = builder.send().releaseParts();
  KJ_IF_SOME(call, pipelinedCall) {
    parts.promise = JsRpcPipelinedCall::orFailAsOnEmptyObject(kj::mv(call), kj::mv(parts.promise));
  }
  KJ_IF_SOME(targetRetryable, targetRetryability) {
    KJ_IF_SOME(observer,
        ioContext.getMetrics().observeOutgoingActorRpcCall(
            ActorCallPayloadReplayable(callPlan.getReplayable()), targetRetryable)) {
      auto attemptObserver = kj::rc<JsRpcCallAttemptObserver>(deferFailure);
      parts.promise = observeActorRpcCallAttempt(
          kj::mv(observer), attemptObserver.addRef(), kj::mv(parts.promise));
      return {.promise = kj::mv(parts.promise),
        .pipeline = kj::mv(parts.pipeline),
        .attemptObserver = kj::mv(attemptObserver),
        .sentOn = kj::mv(sentOn)};
    }
  }
  return {
    .promise = kj::mv(parts.promise), .pipeline = kj::mv(parts.pipeline), .sentOn = kj::mv(sentOn)};
}

struct JsRpcRetrySetup {
  kj::Maybe<kj::Own<JsRpcReplayMemoryTracker>> replayMemoryTracker;
  kj::Maybe<kj::Rc<ActorCallRetryState>> state;
  kj::Maybe<ActorCallRetryState::Attempt> attempt;
};

// A stub's own policy applies when it was given one. Otherwise the runtime's default applies.
ActorRetryPolicy getJsRpcRetryPolicy(JsRpcClientProvider& parent) {
  KJ_IF_SOME(userPolicy, parent.getUserDefinedRetryPolicy()) {
    return ActorRetryPolicy::userDefined(userPolicy);
  }
  return ActorRetryPolicy::systemDefault();
}

JsRpcRetrySetup setupJsRpcRetries(IoContext& ioContext,
    JsRpcClientProvider& parent,
    bool destinationSupportsRetries,
    JsRpcCallPlan& callPlan,
    kj::Maybe<const kj::String&> name) {
  JsRpcRetrySetup result;
  if (!destinationSupportsRetries || !callPlan.getReplayable()) {
    return result;
  }

  auto policy = getJsRpcRetryPolicy(parent);
  auto enforcementEnabled = ActorRetryGateEnabled::YES;
  // A policy without retries never retains the call, so it neither reserves nor tracks memory.
  if (policy.allowsRetries()) {
    auto replayMemoryBytes = callPlan.getReplayReservationBytes() + sizeof(JsRpcCallRetryState) +
        sizeof(RevokerMembrane) + sizeof(ActorCallRetryState);
    KJ_IF_SOME(value, name) {
      replayMemoryBytes += value.size();
    }
    auto reservation =
        ioContext.getLimitEnforcer().tryReserveActorCallReplayMemory(replayMemoryBytes);
    if (reservation == kj::none) {
      ioContext.getMetrics().recordActorCallReplayMemoryRejected();
    }
    enforcementEnabled = ActorRetryGateEnabled(reservation != kj::none);
    // Tracked whether or not the reservation was granted, so demand does not depend on the budget.
    result.replayMemoryTracker = kj::refcounted<JsRpcReplayMemoryTracker>(
        ioContext.getMetrics().trackActorCallReplayMemory(replayMemoryBytes), kj::mv(reservation));
  }
  // The retry timeout restarts once the first attempt clears the output gate.
  auto& timer = ioContext.getIoChannelFactory().getTimer();
  result.state = kj::rc<ActorCallRetryState>(timer, ioContext.getMetrics(),
      ActorCallRetryState::Config{
        .callType = ActorRetryCallType::JSRPC,
        .enforcementEnabled = enforcementEnabled,
        .payloadReplayable = ActorCallPayloadReplayable::YES,
      },
      policy, timer.nowForLimitTimeout());
  auto attemptOrException = KJ_ASSERT_NONNULL(result.state)->startAttempt();
  result.attempt =
      kj::mv(KJ_ASSERT_NONNULL(attemptOrException.tryGet<ActorCallRetryState::Attempt>()));
  return result;
}

}  // namespace

JsRpcCallRetryState::StartedAttempt JsRpcCallRetryState::startAttempt(
    jsg::Lock& js, ActorCallRetryState::Attempt attempt) {
  attemptObserver = kj::none;
  auto& ioContext = IoContext::current();
  auto& parent = KJ_ASSERT_NONNULL(this->parent);
  auto oneCall = parent->getClientForOneCall(js, kj::mv(attempt));
  attemptCanceler = kj::mv(oneCall.attemptCanceler);
  kj::Vector<kj::StringPtr> pathViews;
  parent->appendPath(pathViews);
  auto callSpan =
      prepareJsRpcCallAttempt(ioContext, *parent, name, pathViews.asPtr(), operation, oneCall);

  auto dispatch = dispatchJsRpcCall(ioContext, kj::mv(oneCall.client), KJ_ASSERT_NONNULL(callPlan),
      callSpan, parent->getActorTargetRetryability(), DeferActorRpcFailure::YES);
  callSpanParents = callSpan.getSpanParentsIfObserved();
  setPipeline(kj::mv(dispatch.pipeline));
  sentOn = kj::mv(dispatch.sentOn);
  attemptObserver = kj::mv(dispatch.attemptObserver);
  return {
    .promise = kj::mv(dispatch.promise),
    .callSpan = kj::mv(callSpan),
  };
}

namespace {

// The response and span are KJ I/O state (the span observer may own an RPC client), so this struct
// only crosses onto the JS heap wrapped in an `IoOwn`.
struct JsRpcCallAttemptSuccess {
  capnp::Response<rpc::JsRpcTarget::CallResults> response;
  TraceContext callSpan;
};

struct JsRpcCallAttemptFailure {
  kj::Exception exception;
};

using JsRpcCallAttemptResult = kj::OneOf<JsRpcCallAttemptSuccess, JsRpcCallAttemptFailure>;
using JsRpcCallAttemptPromise = jsg::Promise<IoOwn<JsRpcCallAttemptResult>>;

kj::Promise<JsRpcCallAttemptResult> captureJsRpcCallAttempt(
    kj::Promise<capnp::Response<rpc::JsRpcTarget::CallResults>> promise,
    TraceContext callSpan,
    kj::Rc<JsRpcCallRetryState> state) {
  try {
    auto response = co_await promise;
    // The call can no longer be replayed, so drop its payload now rather than after reentry,
    // which another critical section may delay.
    state->releaseReplayPayload();
    co_return JsRpcCallAttemptSuccess{kj::mv(response), kj::mv(callSpan)};
  } catch (...) {
    auto exception = kj::getCaughtExceptionAsKj();
    if (state->isCommitted()) {
      co_return JsRpcCallAttemptFailure{state->handleCommittedFailure(kj::mv(exception))};
    }
    state->getRetryState().maybeStartRetryLatencyTimer(exception);
    co_return JsRpcCallAttemptFailure{kj::mv(exception)};
  }
}

JsRpcCallAttemptPromise awaitJsRpcCallAttempt(jsg::Lock& js,
    kj::Rc<JsRpcCallRetryState> state,
    kj::Promise<capnp::Response<rpc::JsRpcTarget::CallResults>> promise,
    TraceContext callSpan);

JsRpcCallAttemptPromise finishFailedJsRpcCall(
    jsg::Lock& js, JsRpcCallRetryState& state, kj::Exception exception) {
  state.finishFailure(exception);
  return js.resolvedPromise(IoContext::current().addObject(
      kj::heap<JsRpcCallAttemptResult>(JsRpcCallAttemptFailure{kj::mv(exception)})));
}

JsRpcCallAttemptPromise handleFailedJsRpcCallAttempt(
    jsg::Lock& js, kj::Rc<JsRpcCallRetryState> state, JsRpcCallAttemptFailure failure) {
  if (state->isCommitted()) {
    auto exception = state->handleCommittedFailure(kj::mv(failure.exception));
    return finishFailedJsRpcCall(js, *state, kj::mv(exception));
  }

  auto delayOrException = state->getRetryState().handleAttemptFailure(kj::mv(failure.exception));
  KJ_IF_SOME(exception, delayOrException.tryGet<kj::Exception>()) {
    return finishFailedJsRpcCall(js, *state, kj::mv(exception));
  }

  auto backoffCommitted = state->beginBackoff();
  state->onRetryAccepted();
  auto delay = KJ_ASSERT_NONNULL(delayOrException.tryGet<kj::Duration>());
  auto backoff = state->wrapCancelable(
      IoContext::current().afterLimitTimeout(delay).exclusiveJoin(kj::mv(backoffCommitted)));
  return IoContext::current().awaitIo(js, kj::mv(backoff),
      [state = kj::mv(state)](jsg::Lock& js) mutable -> JsRpcCallAttemptPromise {
    state->finishBackoffWait();
    // The promise may have been disposed after the backoff finished. Don't send another attempt
    // only to cancel it.
    KJ_IF_SOME(exception, state->getCancellation()) {
      return finishFailedJsRpcCall(js, *state, kj::mv(exception));
    }
    if (state->isCommitted()) {
      auto exception = state->getRetryState().handleCommittedAttemptFailure(
          state->getRetryState().getOriginalFailure());
      return finishFailedJsRpcCall(js, *state, kj::mv(exception));
    }

    auto attemptOrException = state->getRetryState().startAttempt();
    KJ_IF_SOME(exception, attemptOrException.tryGet<kj::Exception>()) {
      return finishFailedJsRpcCall(js, *state, kj::mv(exception));
    }
    auto attempt =
        kj::mv(KJ_ASSERT_NONNULL(attemptOrException.tryGet<ActorCallRetryState::Attempt>()));
    // `awaitJsRpcCallAttempt()` takes its own reference so `state` stays valid for the handler.
    // Termination exceptions propagate unchanged; the retry state is torn down with the context.
    try {
      auto started = state->startAttempt(js, kj::mv(attempt));
      return awaitJsRpcCallAttempt(
          js, state.addRef(), kj::mv(started.promise), kj::mv(started.callSpan));
    } catch (jsg::JsExceptionThrown&) {
      throw;
    } catch (...) {
      auto exception = kj::getCaughtExceptionAsKj();
      state->finishFailure(exception);
      kj::throwException(kj::mv(exception));
    }
  });
}

JsRpcCallAttemptPromise awaitJsRpcCallAttempt(jsg::Lock& js,
    kj::Rc<JsRpcCallRetryState> state,
    kj::Promise<capnp::Response<rpc::JsRpcTarget::CallResults>> promise,
    TraceContext callSpan) {
  // Built before the callback below moves `state`; argument evaluation order is unspecified.
  auto timedAttempt = state->getRetryState().enforceRetryTimeout(
      kj::mv(promise), [state = state.addRef()](const kj::Exception& exception) mutable {
    state->cancelAttempt(exception);
  });
  auto attempt = state->wrapCancelable(
      captureJsRpcCallAttempt(kj::mv(timedAttempt), kj::mv(callSpan), state.addRef()));
  return IoContext::current().awaitIo(js, kj::mv(attempt),
      [state = kj::mv(state)](
          jsg::Lock& js, JsRpcCallAttemptResult result) mutable -> JsRpcCallAttemptPromise {
    KJ_SWITCH_ONEOF(result) {
      KJ_CASE_ONEOF(success, JsRpcCallAttemptSuccess) {
        state->getRetryState().recordRecovered();
        state->finishSuccess();
        return js.resolvedPromise(
            IoContext::current().addObject(kj::heap<JsRpcCallAttemptResult>(kj::mv(success))));
      }
      KJ_CASE_ONEOF(failure, JsRpcCallAttemptFailure) {
        return handleFailedJsRpcCallAttempt(js, kj::mv(state), kj::mv(failure));
      }
    }
    KJ_UNREACHABLE;
  });
}

// Reports the settlement of one `JsRpcTarget.call()` attempt to `observer`. Dropping the returned
// promise drops the observer without a result, which it reports as cancellation.
kj::Promise<capnp::Response<rpc::JsRpcTarget::CallResults>> observeActorRpcCallAttempt(
    kj::Own<OutgoingActorCallObserver> observer,
    kj::Rc<JsRpcCallAttemptObserver> observerState,
    kj::Promise<capnp::Response<rpc::JsRpcTarget::CallResults>> promise) {
  KJ_TRY {
    auto response = co_await promise;
    observerState->recordSuccess(*observer);
    co_return kj::mv(response);
  }
  KJ_CATCH(exception) {
    observerState->recordFailure(kj::mv(observer), exception);
    kj::throwException(kj::mv(exception));
  }
}

// Settles like `call`, except that it rejects as soon as one of `pendingExternals` does, with its
// error, and resolves only after they have all been delivered. An argument whose external could
// not be delivered, such as a stub whose channel's owner refused to issue a token for it, is
// unusable on the other side, so the caller gets the reason instead of the call's result. The
// call is canceled in that case.
//
// `pipelinedCall` is set if the call was made on the result of a call that had not returned yet.
// Externals that could not be delivered because that result has no pipeline do not count: the
// call settles with the error to report.
kj::Promise<capnp::Response<rpc::JsRpcTarget::CallResults>> awaitCallAndPendingExternals(
    kj::Promise<capnp::Response<rpc::JsRpcTarget::CallResults>> call,
    kj::Array<kj::Promise<void>> pendingExternals,
    kj::Maybe<kj::Rc<JsRpcPipelinedCall>> pipelinedCall) {
  auto pushed = kj::joinPromisesFailFast(kj::mv(pendingExternals));
  KJ_IF_SOME(c, pipelinedCall) {
    pushed = JsRpcPipelinedCall::unlessCallFailsOnEmptyObject(kj::mv(c), kj::mv(pushed));
  }
  auto delivered = pushed.fork();
  auto response = co_await call.exclusiveJoin(delivered.addBranch().then(
      []() -> kj::Promise<capnp::Response<rpc::JsRpcTarget::CallResults>> {
    return kj::NEVER_DONE;
  }));
  co_await delivered.addBranch();
  co_return kj::mv(response);
}

// Core implementation of making an RPC call, reusable for many cases below.
JsRpcPromiseAndPipeline callImpl(jsg::Lock& js,
    jsg::Ref<JsRpcClientProvider> parent,
    kj::Maybe<const kj::String&> name,
    // If `maybeArgs` is provided, this is a call, otherwise it is a property access.
    kj::Maybe<const v8::FunctionCallbackInfo<v8::Value>&> maybeArgs) {
  // Note: We used to enforce that RPC methods had to be called with the correct `this`. That is,
  // we prevented people from doing:
  //
  //   let obj = {foo: someRpcStub.foo};
  //   obj.foo();
  //
  // This would throw "Illegal invocation", as is the norm when pulling methods of a native object.
  // That worked as long as RPC methods were implemented as `jsg::Function`. However, when we
  // switched to RPC methods being implemented as callable objects (JsRpcProperty), this became
  // impossible, because V8's SetCallAsFunctionHandler() arranges that `this` is bound to the
  // callable object itself, regardless of how it was invoked. So now we cannot detect the
  // situation above, because V8 never tells us about `obj` at all.
  //
  // Oh well. It's not a big deal. Just annoying that we have to forever support tearing RPC
  // methods off their source object, even if we change implementations to something where that's
  // less convenient.

  try {
    return js.tryCatch([&]() -> JsRpcPromiseAndPipeline {
      auto& ioContext = IoContext::current();

      // `path` is filled in with the chain of property names leading to the method.
      kj::Vector<kj::StringPtr> path;
      parent->appendPath(path);

      auto operation = maybeArgs != kj::none ? JsRpcOperation::CALL : JsRpcOperation::GET_PROPERTY;
      auto actorTargetRetryability = parent->getActorTargetRetryability();
      auto destinationSupportsRetries =
          actorTargetRetryability.orDefault(ActorCallTargetRetryable::NO).toBool();

      TraceContext jsRpcCallSpan;
      kj::Maybe<JsRpcClientProvider::ClientForOneCall> oneCall;
      JsRpcRetrySetup retrySetup;
      // Only the first attempt waits for the output gate. Retries resend the same payload, which
      // that wait already cleared, as fetch retries do.
      kj::Maybe<kj::ForkedPromise<void>> outputLock;
      auto resolveOneCall = [&]() -> JsRpcClientProvider::ClientForOneCall& {
        if (oneCall == kj::none) {
          oneCall = parent->getClientForOneCall(js, kj::mv(retrySetup.attempt));
          auto& result = KJ_ASSERT_NONNULL(oneCall);
          jsRpcCallSpan =
              prepareJsRpcCallAttempt(ioContext, *parent, name, path.asPtr(), operation, result);
          KJ_IF_SOME(lock, ioContext.waitForOutputLocksIfNecessary()) {
            kj::Promise<void> clientLock = kj::mv(lock);
            if (destinationSupportsRetries) {
              clientLock = outputLock.emplace(kj::mv(clientLock).fork()).addBranch();
            }
            result.client = clientLock.then(
                [client = kj::mv(result.client)]() mutable { return kj::mv(client); });
          }
        }
        return KJ_ASSERT_NONNULL(oneCall);
      };

      if (!destinationSupportsRetries) {
        resolveOneCall();
      }

      auto planMessage = kj::heap<capnp::MallocMessageBuilder>(
          JsRpcCallPlan::METADATA_SEGMENT_WORDS, capnp::AllocationStrategy::FIXED_SIZE);
      auto planBuilder = planMessage->initRoot<rpc::JsRpcTarget::CallParams>();
      if (path.empty()) {
        KJ_IF_SOME(n, name) {
          planBuilder.setMethodName(n);
        } else {
          // No name and no path, must be directly calling a stub.
          planBuilder.initMethodPath(0);
        }
      } else {
        auto pathBuilder = planBuilder.initMethodPath(path.size() + (name != kj::none));
        for (auto i: kj::indices(path)) {
          pathBuilder.set(i, path[i]);
        }
        KJ_IF_SOME(n, name) {
          pathBuilder.set(path.size(), n);
        }
      }

      kj::Array<const byte> serializedData;
      size_t serializedDataCapacity = 0;
      auto serializerReplayability = RpcSerializerExternalHandler::Replayability::REPLAYABLE;
      kj::Array<kj::Promise<void>> pendingExternals;
      KJ_IF_SOME(args, maybeArgs) {
        // If we have arguments, serialize them.
        // Note that we may fail to serialize some element, in which case this will throw back to
        // JS.
        if (args.Length() > 0) {
          // This is a function call with arguments.
          v8::LocalVector<v8::Value> argv(js.v8Isolate, args.Length());
          for (int n = 0; n < args.Length(); n++) {
            argv[n] = args[n];
          }
          auto arr = v8::Array::New(js.v8Isolate, argv.data(), argv.size());

          auto stubOwnership = FeatureFlags::get(js).getRpcParamsDupStubs()
              ? RpcSerializerExternalHandler::DUPLICATE
              : RpcSerializerExternalHandler::TRANSFER;

          RpcSerializerExternalHandler externalHandler(stubOwnership,
              RpcSerializerExternalHandler::GetExternalPusher(
                  [&]() { return resolveOneCall().client; }),
              RpcSerializerExternalHandler::ResolveDestinationAndGetSpanParents([&]() {
            resolveOneCall();
            return jsRpcCallSpan.getSpanParentsIfObserved();
          }));
          auto serialized = serializeJsValue(js, jsg::JsValue(arr), externalHandler);
          auto argsBuilder = planBuilder.getOperation().initCallWithArgs();
          buildJsValueExternals(argsBuilder, externalHandler);
          serializedData = kj::mv(serialized.data);
          serializedDataCapacity = serialized.dataCapacity;
          serializerReplayability = externalHandler.getReplayability();
          pendingExternals = externalHandler.releasePendingExternals();
        }
      } else {
        // This is a property access.
        planBuilder.getOperation().setGetProperty();
      }

      JsRpcCallPlan callPlan(kj::mv(planMessage), kj::mv(serializedData), serializedDataCapacity,
          serializerReplayability);

      retrySetup =
          setupJsRpcRetries(ioContext, *parent, destinationSupportsRetries, callPlan, name);

      auto retriesEnabled = false;
      KJ_IF_SOME(state, retrySetup.state) {
        retriesEnabled = state->isRetryEnabled();
      }
      kj::Maybe<kj::Rc<JsRpcPipelinedCall>> pipelinedCall;
      KJ_IF_SOME(pipelineOf, resolveOneCall().pipelineOf) {
        auto methodPath = kj::heapArrayBuilder<kj::String>(path.size() + (name != kj::none));
        for (auto& element: path) {
          methodPath.add(kj::str(element));
        }
        KJ_IF_SOME(n, name) {
          methodPath.add(kj::str(n));
        }
        pipelinedCall = kj::rc<JsRpcPipelinedCall>(kj::mv(pipelineOf), methodPath.finish(),
            operation, jsRpcCallSpan.getUserSpanParent().toSpanContext());
      }
      auto dispatch = dispatchJsRpcCall(ioContext, kj::mv(resolveOneCall().client), callPlan,
          jsRpcCallSpan, actorTargetRetryability, DeferActorRpcFailure(retriesEnabled),
          pipelinedCall.map([](kj::Rc<JsRpcPipelinedCall>& call) { return call.addRef(); }));
      auto resultPromise = kj::mv(dispatch.promise);
      if (pendingExternals.size() > 0) {
        // Pending externals make the call ineligible for replay (see JsRpcCallPlan), so this
        // wraps the only attempt.
        resultPromise =
            awaitCallAndPendingExternals(kj::mv(resultPromise), kj::mv(pendingExternals),
                pipelinedCall.map([](kj::Rc<JsRpcPipelinedCall>& call) { return call.addRef(); }));
      }

      // A follow-up call through this result's pending pipeline still targets the actor, but cannot
      // create a fresh attempt without replaying the call that produced the pipeline.
      kj::Maybe<ActorCallTargetRetryable> pipelineActorTargetRetryability;
      KJ_IF_SOME(_, actorTargetRetryability) {
        pipelineActorTargetRetryability = ActorCallTargetRetryable::NO;
      }

      // We need to arrange that our JsRpcPromise will updated in-place with the final settlement
      // of this RPC promise. However, we can't actually construct the JsRpcPromise until we have
      // the final promise to give it. To resolve the cycle, we only create a JsRpcPromise::WeakRef
      // here, which is filled in later on to point at the JsRpcPromise, if and when one is created.
      auto weakRef = kj::atomicRefcounted<JsRpcPromise::WeakRef>();

      // Capture this call's span parents (adds refs, doesn't consume the span) so that calls
      // pipelined on the returned promise nest under it, mirroring the stub handling below. Only
      // retained when traced, so the untraced path holds no span state.
      auto originatingCall = jsRpcCallSpan.getSpanParentsIfObserved();

      kj::Maybe<kj::Rc<kj::Canceler>> callCanceler;
      if (FeatureFlags::get(js).getRpcDisposeCancelsCall()) {
        callCanceler = kj::rc<kj::Canceler>();
      }

      kj::Maybe<kj::Rc<JsRpcCallRetryState>> callRetryState;
      KJ_IF_SOME(retryState, retrySetup.state) {
        if (retryState->isRetryEnabled()) {
          auto ownedName = name.map([](const kj::String& value) { return kj::str(value); });
          callRetryState = kj::rc<JsRpcCallRetryState>(parent.addRef(), kj::mv(ownedName),
              operation, kj::mv(callPlan), retryState.addRef(),
              kj::mv(KJ_ASSERT_NONNULL(retrySetup.replayMemoryTracker)), kj::mv(dispatch.pipeline),
              dispatch.attemptObserver.map(
                  [](kj::Rc<JsRpcCallAttemptObserver>& observer) { return observer.addRef(); }),
              originatingCall.map([](TraceContextParent& value) { return value.addRef(); }),
              callCanceler.map([](kj::Rc<kj::Canceler>& canceler) { return canceler.addRef(); }),
              kj::mv(dispatch.sentOn));
          // As with fetch, the retry timeout excludes the output-gate wait. The first attempt
          // cannot settle before its gate clears, so the restart precedes any retry decision. If
          // the gate breaks, the attempt fails through its client instead.
          KJ_IF_SOME(lock, outputLock) {
            resultPromise = lock.addBranch()
                                .then([state = retryState.addRef()]() mutable {
              state->restartCallStart();
            }, [](kj::Exception&&) {
            }).then([promise = kj::mv(resultPromise)]() mutable { return kj::mv(promise); });
          }
        }
      }

      if (callRetryState == kj::none) {
        KJ_IF_SOME(tracker, retrySetup.replayMemoryTracker) {
          resultPromise = resultPromise.attach(
              kj::defer([tracker = kj::addRef(*tracker)]() mutable { tracker->release(); }));
        }
        // With retries, the retry state wraps each attempt and backoff wait instead.
        KJ_IF_SOME(canceler, callCanceler) {
          resultPromise = canceler->wrap(kj::mv(resultPromise)).attach(canceler.addRef());
        }
      }

      kj::Maybe<IoOwn<JsRpcReplayMemoryTracker>> promiseReplayMemoryTracker;
      if (callRetryState == kj::none) {
        KJ_IF_SOME(tracker, retrySetup.replayMemoryTracker) {
          promiseReplayMemoryTracker = ioContext.addObject(kj::mv(tracker));
        }
      }

      weakRef->callInFlight = true;

      auto resolveResult = [weakRef = kj::atomicAddRef(*weakRef)](jsg::Lock& js,
                               rpc::JsRpcTarget::CallResults::Reader response,
                               TraceContext& jsRpcCallSpan) mutable -> jsg::Value {
        weakRef->callEnded(response.hasCallPipeline());

        // Stubs in the response record this call as their originating call so that
        // follow-up calls on those stubs nest under it (only when traced).
        auto originatingCall = jsRpcCallSpan.getSpanParentsIfObserved();
        auto jsResult = deserializeRpcReturnValue(js, response,
            originatingCall.map([](TraceContextParent& value) { return value.addRef(); }));

        if (weakRef->disposed) {
          // The promise was explicitly disposed before it even resolved. This means we must dispose
          // the returned object as well.
          tryCallDisposeMethod(js, jsResult);
        } else {
          KJ_IF_SOME(r, weakRef->ref) {
            r.setOriginatingCall(kj::mv(originatingCall));
            r.resolve(js, jsResult);
          }
        }

        return jsg::Value(js.v8Isolate, jsResult);
      };

      auto rejectResult = [weakRef = kj::atomicAddRef(*weakRef)](
                              jsg::Lock& js, jsg::Value error) mutable -> jsg::Value {
        // A failed call's pipeline is broken, not missing.
        weakRef->callEnded(true);
        if (weakRef->ref != kj::none) {
          // exceptionToKj() can run application code, such as getters on Error.prototype. That
          // code can throw, or let GC destroy the promise, so look the promise up again after.
          auto exception = [&]() -> kj::Exception {
            JSG_TRY(js) {
              return js.exceptionToKj(jsg::JsValue(error.getHandle(js)));
            }
            JSG_CATCH(_) {
              // Only pipelined operations report this error. The caller still receives `error`,
              // which is rethrown below.
              return JSG_KJ_EXCEPTION(
                  FAILED, Error, "The RPC call failed with an error that could not be serialized.");
            }
          }();
          KJ_IF_SOME(r, weakRef->ref) {
            r.reject(kj::mv(exception));
          }
        }
        js.throwException(kj::mv(error));
      };

      auto jsPromise = [&]() -> jsg::Promise<jsg::Value> {
        KJ_IF_SOME(retryState, callRetryState) {
          return awaitJsRpcCallAttempt(
              js, retryState.addRef(), kj::mv(resultPromise), kj::mv(jsRpcCallSpan))
              .then(js,
                  [resolveResult = kj::mv(resolveResult)](
                      jsg::Lock& js, IoOwn<JsRpcCallAttemptResult> result) mutable {
            KJ_SWITCH_ONEOF(*result) {
              KJ_CASE_ONEOF(success, JsRpcCallAttemptSuccess) {
                // `result` is released when this continuation returns, closing the call span.
                return resolveResult(js, success.response, success.callSpan);
              }
              KJ_CASE_ONEOF(failure, JsRpcCallAttemptFailure) {
                js.throwException(kj::mv(failure.exception));
              }
            }
            KJ_UNREACHABLE;
          });
        }
        return ioContext.awaitIo(js, kj::mv(resultPromise),
            [resolveResult = kj::mv(resolveResult), jsRpcCallSpan = kj::mv(jsRpcCallSpan)](
                jsg::Lock& js, capnp::Response<rpc::JsRpcTarget::CallResults> response) mutable
            -> jsg::Value { return resolveResult(js, response, jsRpcCallSpan); });
      }().catch_(js, kj::mv(rejectResult));

      auto pendingPipeline =
          [&]() -> kj::OneOf<rpc::JsRpcTarget::CallResults::Pipeline, kj::Rc<JsRpcCallRetryState>> {
        KJ_IF_SOME(retryState, callRetryState) {
          return retryState.addRef();
        }
        return kj::mv(dispatch.pipeline);
      }();
      kj::Maybe<kj::Rc<JsRpcCallAttemptObserver>> pendingAttemptObserver;
      if (callRetryState == kj::none) {
        pendingAttemptObserver = kj::mv(dispatch.attemptObserver);
      }

      return {
        .promise = jsg::JsPromise(js.wrapSimplePromise(kj::mv(jsPromise))),
        .weakRef = kj::mv(weakRef),
        .pipeline = kj::mv(pendingPipeline),
        .originatingCall = kj::mv(originatingCall),
        .actorTargetRetryability = pipelineActorTargetRetryability,
        .replayMemoryTracker = kj::mv(promiseReplayMemoryTracker),
        .attemptObserver = kj::mv(pendingAttemptObserver),
        .callCanceler = kj::mv(callCanceler),
        .pipelinedCall = kj::mv(pipelinedCall),
        .sentOn = kj::mv(dispatch.sentOn),
      };
    }, [&](jsg::Value error) -> JsRpcPromiseAndPipeline {
      // Probably a serialization error. Need to convert to an async error since we never throw
      // synchronously from async functions.
      auto jsError = jsg::JsValue(error.getHandle(js));
      auto pipeline = capnp::newBrokenPipeline(js.exceptionToKj(jsError));
      return {.promise = js.rejectedJsPromise(jsError),
        .weakRef = kj::atomicRefcounted<JsRpcPromise::WeakRef>(),
        .pipeline =
            rpc::JsRpcTarget::CallResults::Pipeline(capnp::AnyPointer::Pipeline(kj::mv(pipeline)))};
    });
  } catch (jsg::JsExceptionThrown&) {
    // This must be a termination exception, or we would have caught it above.
    throw;
  } catch (...) {
    // Catch KJ exceptions and make them async, since we don't want async calls to throw
    // synchronously.
    auto e = kj::getCaughtExceptionAsKj();
    auto pipeline = capnp::newBrokenPipeline(e.clone());
    return {
      .promise = jsg::JsPromise(js.wrapSimplePromise(js.rejectedPromise<jsg::Value>(kj::mv(e)))),
      .weakRef = kj::atomicRefcounted<JsRpcPromise::WeakRef>(),
      .pipeline =
          rpc::JsRpcTarget::CallResults::Pipeline(capnp::AnyPointer::Pipeline(kj::mv(pipeline)))};
  }
}

}  // namespace

jsg::Ref<JsRpcPromise> JsRpcProperty::call(const v8::FunctionCallbackInfo<v8::Value>& args) {
  jsg::Lock& js = jsg::Lock::from(args.GetIsolate());

  return callImpl(js, parent.addRef(), name, args).asJsRpcPromise(js);
}

jsg::Ref<JsRpcPromise> JsRpcStub::call(const v8::FunctionCallbackInfo<v8::Value>& args) {
  jsg::Lock& js = jsg::Lock::from(args.GetIsolate());

  return callImpl(js, JSG_THIS, kj::none, args).asJsRpcPromise(js);
}

jsg::Ref<JsRpcPromise> JsRpcPromise::call(const v8::FunctionCallbackInfo<v8::Value>& args) {
  jsg::Lock& js = jsg::Lock::from(args.GetIsolate());

  return callImpl(js, JSG_THIS, kj::none, args).asJsRpcPromise(js);
}

namespace {

jsg::JsValue thenImpl(jsg::Lock& js,
    v8::Local<v8::Promise> promise,
    v8::Local<v8::Function> handler,
    jsg::Optional<v8::Local<v8::Function>> errorHandler) {
  KJ_IF_SOME(e, errorHandler) {
    // Note that we intentionally propagate any exception from promise->Then() synchronously since
    // if V8's native Promise threw synchronously from `then()`, we might as well too. Anyway it's
    // probably a termination exception.
    return jsg::JsPromise(jsg::check(promise->Then(js.v8Context(), handler, e)));
  } else {
    return jsg::JsPromise(jsg::check(promise->Then(js.v8Context(), handler)));
  }
}

jsg::JsValue catchImpl(
    jsg::Lock& js, v8::Local<v8::Promise> promise, v8::Local<v8::Function> errorHandler) {
  return jsg::JsPromise(jsg::check(promise->Catch(js.v8Context(), errorHandler)));
}

jsg::JsValue finallyImpl(
    jsg::Lock& js, v8::Local<v8::Promise> promise, v8::Local<v8::Function> onFinally) {
  // HACK: `finally()` is not exposed as a C++ API, so we have to manually read it from JS.
  jsg::JsObject obj(promise);
  auto func = obj.get(js, "finally");
  KJ_ASSERT(func.isFunction());
  v8::Local<v8::Value> param = onFinally;
  return jsg::JsValue(jsg::check(
      v8::Local<v8::Value>(func).As<v8::Function>()->Call(js.v8Context(), obj, 1, &param)));
}

}  // namespace

jsg::JsValue JsRpcProperty::then(jsg::Lock& js,
    v8::Local<v8::Function> handler,
    jsg::Optional<v8::Local<v8::Function>> errorHandler) {
  auto promise = callImpl(js, parent.addRef(), name, kj::none).promise;

  return thenImpl(js, promise, handler, errorHandler);
}

jsg::JsValue JsRpcProperty::catch_(jsg::Lock& js, v8::Local<v8::Function> errorHandler) {
  auto promise = callImpl(js, parent.addRef(), name, kj::none).promise;

  return catchImpl(js, promise, errorHandler);
}

jsg::JsValue JsRpcProperty::finally(jsg::Lock& js, v8::Local<v8::Function> onFinally) {
  auto promise = callImpl(js, parent.addRef(), name, kj::none).promise;

  return finallyImpl(js, promise, onFinally);
}

jsg::JsValue JsRpcPromise::then(jsg::Lock& js,
    v8::Local<v8::Function> handler,
    jsg::Optional<v8::Local<v8::Function>> errorHandler) {
  return thenImpl(js, inner.getHandle(js), handler, errorHandler);
}

jsg::JsValue JsRpcPromise::catch_(jsg::Lock& js, v8::Local<v8::Function> errorHandler) {
  return catchImpl(js, inner.getHandle(js), errorHandler);
}

jsg::JsValue JsRpcPromise::finally(jsg::Lock& js, v8::Local<v8::Function> onFinally) {
  return finallyImpl(js, inner.getHandle(js), onFinally);
}

kj::Maybe<jsg::Ref<JsRpcProperty>> JsRpcProperty::getProperty(jsg::Lock& js, kj::String name) {
  JSG_REQUIRE(depth < MAX_PROPERTY_DEPTH, TypeError,
      "RPC pipelined property path is too deep (max ", MAX_PROPERTY_DEPTH, ").");
  return js.alloc<JsRpcProperty>(JSG_THIS, kj::mv(name), depth + 1);
}

kj::Maybe<jsg::Ref<JsRpcProperty>> JsRpcPromise::getProperty(jsg::Lock& js, kj::String name) {
  return js.alloc<JsRpcProperty>(JSG_THIS, kj::mv(name));
}

JsRpcStub::JsRpcStub(IoOwn<rpc::JsRpcTarget::Client> capnpClient,
    RpcStubDisposalGroup& disposalGroup,
    jsg::ExternalMemoryAdjustment externalMemoryAdjustment,
    kj::Maybe<TraceContextParent> originatingCall)
    : capnpClient(kj::mv(capnpClient)),
      disposalGroup(disposalGroup),
      externalMemoryAdjustment(kj::mv(externalMemoryAdjustment)),
      originatingCall(ownOriginatingCall(kj::mv(originatingCall))) {
  disposalGroup.list.add(*this);
}

JsRpcStub::JsRpcStub(IoOwn<rpc::JsRpcTarget::Client> capnpClient,
    IoOwn<IoChannelFactory::RpcChannel> rpcChannel,
    RpcStubDisposalGroup& disposalGroup,
    jsg::ExternalMemoryAdjustment externalMemoryAdjustment,
    kj::Maybe<TraceContextParent> originatingCall)
    : capnpClient(kj::mv(capnpClient)),
      rpcChannel(kj::mv(rpcChannel)),
      disposalGroup(disposalGroup),
      externalMemoryAdjustment(kj::mv(externalMemoryAdjustment)),
      originatingCall(ownOriginatingCall(kj::mv(originatingCall))) {
  disposalGroup.list.add(*this);
}

JsRpcStub::~JsRpcStub() noexcept(false) {
  KJ_IF_SOME(d, disposalGroup) {
    d.list.remove(*this);
  }

  KJ_IF_SOME(c, capnpClient) {
    // The app failed to dispose the stub; it leaked. We'd rather not make GC observable, so we
    // must pass the capnp capability off to the I/O context to be dropped when the I/O context
    // itself shuts down.
    kj::mv(c).deferGcToContext();

    // In preview, let's try to warn the developer about the problem. Logged later: this destructor
    // runs inside a GC callback, where logging is not allowed to touch V8.
    //
    // TODO(cleanup): Instead of logging this warning at GC time, it would be better if we logged
    //   it at the time that the client is destroyed, i.e. when the IoContext is torn down,
    //   which is usually sooner (and more deterministic). But logging a warning during
    //   IoContext tear-down is problematic since logWarningOnce() is a method on
    //   IoContext...
    KJ_IF_SOME(ioContext, IoContext::tryCurrent()) {
      ioContext.logWarningOnceLater(kj::str(
          "An RPC stub was not disposed properly. You must call dispose() on all stubs in order to "
          "let the other side know that you are no longer using them. You cannot rely on "
          "the garbage collector for this because it may take arbitrarily long before actually "
          "collecting unreachable objects. As a shortcut, calling dispose() on the result of "
          "an RPC call disposes all stubs within it."));
    }
  }

  // (No need to defer `rpcChannel` GC because its disposal isn't normally observable.)
}

RpcStubDisposalGroup::~RpcStubDisposalGroup() noexcept(false) {
  if (jsg::isInGcDestructor()) {
    // If the disposal group was dropped as a result of garbage collection, we should NOT actually
    // dispose any stubs. In particular:
    // * If an application never invokes dispose() on an RPC result and the result is GC'ed, the
    //   app could still be holding onto stubs that came from that result. We don't want to
    //   dispose those unexpectedly.
    // * If an incoming RPC call does something like `await new Promise(() => {})` to hang
    //   forever, the promise reaction can be GC'ed even though the call didn't really complete.
    //   We don't want to dispose param stubs in this case.
    disownAll();

    // If we have a `callPipeline`, it means we called an RPC that returned an object, and that
    // object had a dispose method defined on the server side. We don't want it to observe GC,
    // so we'll defer dropping the pipeline until the IoContext is destroyed.
    //
    // (We don't do this as part of disownAll() because the one other call site of disownAll()
    // is only invoked in cases where there shouldn't be a `callPipeline` anyway...)
    KJ_IF_SOME(c, callPipeline) {
      kj::mv(c).deferGcToContext();

      // In preview, let's try to warn the developer about the problem.
      //
      // TODO(cleanup): Same comment as in ~JsRpcStub().
      KJ_IF_SOME(ioContext, IoContext::tryCurrent()) {
        ioContext.logWarningOnceLater(kj::str(
            "An RPC result was not disposed properly. One of the RPC calls you made expects you "
            "to call dispose() on the return value, but you didn't do so. You cannot rely on "
            "the garbage collector for this because it may take arbitrarily long before actually "
            "collecting unreachable objects."));
      }
    }
  } else {
    // However, if we're destroying the RpcStubDisposalGroup NOT as a result of GC, this probably
    // means one of:
    // * This is the disposal group for an incoming RPC call, and that call completed. The group
    //   was attached to the completion continuation, which executed, and is now being destroyed.
    //   This is the normal completion case, and we should dispose all the param stubs.
    // * An exception was thrown in the RPC implementation before stubs could be passed to
    //   JavaScript in the first place, resulting in the disposal group being destroyed during
    //   exception unwind. The stubs should be disposed proactively since they were never
    //   received.
    disposeAll();
  }
}

rpc::JsRpcTarget::Client JsRpcStub::getClient() {
  auto& ioctx = IoContext::current();

  KJ_IF_SOME(c, capnpClient) {
    return *c;
  } else KJ_IF_SOME(c, getRpcChannel(ioctx)) {
    auto session = c->restore();
    ioctx.addTask(session.task.attach(kj::mv(c)));

    // Keep the live capability permanently ONLY if we created it from `rpcChannel` and not
    // `channelNumber`. In the latter case, this stub needs to remain IoContext-independent as
    // it likely came from `env`.
    if (rpcChannel != kj::none) {
      capnpClient = ioctx.addObject(kj::heap(kj::cp(session.cap)));
    }

    return kj::mv(session.cap);
  } else {
    // TODO(soon): Improve the error message to describe why it was disposed.
    return JSG_KJ_EXCEPTION(FAILED, Error, "RPC stub used after being disposed.");
  }
}

kj::Maybe<kj::Rc<IoChannelFactory::RpcChannel>> JsRpcStub::getRpcChannel(IoContext& ioctx) {
  KJ_IF_SOME(c, rpcChannel) {
    return c->addRef();
  } else KJ_IF_SOME(c, channelNumber) {
    return ioctx.getIoChannelFactory().getRpcChannel(c);
  } else {
    return kj::none;
  }
}

JsRpcClientProvider::ClientForOneCall JsRpcStub::getClientForOneCall(
    jsg::Lock& js, kj::Maybe<ActorCallRetryState::Attempt> actorCallAttempt) {
  KJ_REQUIRE(actorCallAttempt == kj::none, "actor call attempt supplied to a transient RPC target");
  return {
    .client = getClient(),
    .callSpanParents =
        originatingCall.map([](IoOwn<TraceContextParent>& p) { return p->addRef(); }),
  };
}

jsg::Ref<JsRpcStub> JsRpcStub::dup(jsg::Lock& js) {
  // Reading and re-owning the parent both need the originating IoContext, which the
  // channel-number-only branch below may lack. Such stubs never carry an originating call.
  auto callParent = ownOriginatingCall(
      originatingCall.map([](IoOwn<TraceContextParent>& p) { return p->addRef(); }));
  KJ_IF_SOME(cap, capnpClient) {
    auto& ioctx = IoContext::current();
    KJ_IF_SOME(chan, rpcChannel) {
      // Both cap and channel.
      return js.alloc<JsRpcStub>(
          ioctx.addObject(kj::heap(*cap)), ioctx.addObject(kj::addRef(*chan)), kj::mv(callParent));
    } else {
      // Cap only.
      return js.alloc<JsRpcStub>(ioctx.addObject(kj::heap(*cap)), kj::mv(callParent));
    }
  } else KJ_IF_SOME(chan, rpcChannel) {
    // Channel only.
    auto& ioctx = IoContext::current();
    return js.alloc<JsRpcStub>(ioctx.addObject(kj::addRef(*chan)), kj::mv(callParent));
  } else KJ_IF_SOME(num, channelNumber) {
    // Neither cap nor channel, only channel number. Note: We may have no IoContext in this
    // case.
    return js.alloc<JsRpcStub>(num);
  } else {
    KJ_FAIL_ASSERT("JsRpcStub has none of capnpClient, rpcChannel, nor channelNumber?");
  }
}

void JsRpcStub::dispose() {
  capnpClient = kj::none;
  rpcChannel = kj::none;
  externalMemoryAdjustment = kj::none;
  originatingCall = kj::none;
  KJ_IF_SOME(d, disposalGroup) {
    d.list.remove(*this);
    disposalGroup = kj::none;
  }
}

void RpcStubDisposalGroup::disownAll() {
  for (auto& stub: list) {
    stub.disposalGroup = kj::none;
    list.remove(stub);
  }
}

void RpcStubDisposalGroup::disposeAll() {
  for (auto& stub: list) {
    stub.dispose();
  }
  callPipeline = kj::none;

  // Each stub should have removed itself.
  KJ_ASSERT(list.empty());
}

kj::Maybe<jsg::Ref<JsRpcProperty>> JsRpcStub::getRpcMethod(jsg::Lock& js, kj::String name) {
  // Do not return a method for `then`, otherwise JavaScript decides this is a thenable, i.e. a
  // custom Promise, which will mean a Promise that resolves to this object will attempt to chain
  // with it, which is not what you want!
  if (name == "then"_kj) return kj::none;

  return js.alloc<JsRpcProperty>(JSG_THIS, kj::mv(name));
}

void JsRpcStub::serialize(jsg::Lock& js, jsg::Serializer& serializer) {
  KJ_IF_SOME(handler, serializer.getExternalHandler()) {
    auto& ioctx = IoContext::current();
    KJ_IF_SOME(frankenvalueHandler, kj::tryDowncast<Frankenvalue::CapTableBuilder>(handler)) {
      auto channel = JSG_REQUIRE_NONNULL(getRpcChannel(ioctx), DOMDataCloneError,
          "RpcStub cannot be serialized in this context because it is not a persistent stub.");
      channel->requireAllowsTransfer();
      serializer.writeRawUint32(frankenvalueHandler.add(channel.toOwn()));
      return;
    } else KJ_IF_SOME(externalHandler, kj::tryDowncast<RpcSerializerExternalHandler>(handler)) {
      // Confirm that the destination can be opened before serialization can consume this stub.
      externalHandler.resolveDestinationAndGetSpanParents();

      // We may be forwarding a stub that points to some other isolate. Consider the case where we
      // are returning the stub to our client. The RPC session remains live as long as the client is
      // holding any remaining stubs obtained from this session, due to CompletionMembrane. However,
      // if the only remaining stubs point on to different isolates, and we don't have anything left
      // to do in this IoContext, then the pending event mechanism would abort the IoContext early
      // with "The script will never generate a response." To avoid that, we need to attach a
      // pending event to this stub, using a membrane.
      //
      // TODO(someday): Ideally, we would not need to keep the IoContext live just because stubs
      // pass through it. It would be nice to implement a sort of "deferred proxying" for RPC,
      // where we shut down the IoContext when it has nothing left to do. Note, though, that if the
      // IoContext is explicitly *aborted*, we probably should revoke all capabilities obtained
      // through it. That actually doesn't quite happen today: aborting the IoContext is likely to
      // cancel all subrequests which probably has the effect of breaking any stubs obtained from
      // them, but not necessarily (the subrequests could use waitUntil() to extend themselves).
      // Anyway, this will be trickier to get right, so I'm punting with this work-around for now.
      //
      // TODO(someday): If `capnpClient` is null (because we only have an `RpcChannel`), this call
      // to getClient() will force it to be created, invoking the restore chain, just so the stub
      // can be sent over RPC. Maybe we should actually leave it null and leave it up to the
      // receiving end to invoke the restore chain if desired?
      auto cap = capnp::membrane(
          getClient(), kj::refcounted<AttachmentMembrane>(ioctx.registerPendingEvent()));

      // If a channel is present, send a channel token for it.
      kj::Maybe<kj::OneOf<kj::Array<byte>, kj::Promise<kj::Array<byte>>>> channelToken;
      KJ_IF_SOME(channel, getRpcChannel(ioctx)) {
        // Note: RpcChannels are always transferrable (there wouldn't be any reason to create one
        //   that isn't), but we still call requireAllowsTransfer() for good measure.
        channel->requireAllowsTransfer();
        auto tokenOrPromise = channel->getTokenMaybeSync(IoChannelFactory::ChannelTokenUsage::RPC);
        KJ_IF_SOME(promise, tokenOrPromise.tryGet<kj::Promise<kj::Array<byte>>>()) {
          promise = promise.attach(kj::mv(channel));
        }
        channelToken = kj::mv(tokenOrPromise);
      }

      KJ_IF_SOME(token, channelToken) {
        KJ_SWITCH_ONEOF(token) {
          KJ_CASE_ONEOF(token, kj::Array<byte>) {
            externalHandler.write([cap = kj::mv(cap), token = kj::mv(token)](
                                      rpc::JsValue::External::Builder builder) mutable {
              auto target = builder.initRpcTarget();
              target.setCap(kj::mv(cap));
              target.setChannelToken(token);
            });
          }
          KJ_CASE_ONEOF(promise, kj::Promise<kj::Array<byte>>) {
            // Token isn't available synchronously, so we have to send a promise.
            externalHandler.write(
                [cap = kj::mv(cap),
                    delayed = externalHandler.pushDelayedChannelToken(kj::mv(promise))](
                    rpc::JsValue::External::Builder builder) mutable {
              auto target = builder.initRpcTarget();
              target.setCap(kj::mv(cap));
              target.setDelayedChannelToken(kj::mv(delayed));
            });
          }
        }
      } else {
        // No channel token.
        externalHandler.write([cap = kj::mv(cap)](rpc::JsValue::External::Builder builder) mutable {
          builder.initRpcTarget().setCap(kj::mv(cap));
        });
      }

      if (externalHandler.getStubOwnership() == RpcSerializerExternalHandler::TRANSFER) {
        // Instead of disposing the stub immediately, we add a disposer to the serializer
        // that will be executed when the pipeline is finished. This ensures the stub
        // remains valid for the duration of any pipelined operations.
        externalHandler.addStubDisposer(
            kj::heap(kj::defer([self = JSG_THIS]() mutable { self->dispose(); })));
      }

      return;
    } else KJ_IF_SOME(storedHandler, kj::tryDowncast<StoredExternalHandler::Serializer>(handler)) {
      JSG_REQUIRE(FeatureFlags::get(js).getAllowIrrevocableStubStorage(), DOMDataCloneError,
          "RpcStub cannot be serialized in this context.");
      auto channel = JSG_REQUIRE_NONNULL(getRpcChannel(ioctx), DOMDataCloneError,
          "RpcStub cannot be serialized in this context because it is not a persistent stub.");
      channel->requireAllowsTransfer();
      auto tokenPromise = channel->getToken(IoChannelFactory::ChannelTokenUsage::STORAGE);
      storedHandler.writeChannel(kj::mv(channel), kj::mv(tokenPromise));
      return;
    }
  }

  JSG_FAIL_REQUIRE(DOMDataCloneError, "RpcStub cannot be serialized in this context.");
}

jsg::Ref<JsRpcStub> JsRpcStub::deserialize(
    jsg::Lock& js, rpc::SerializationTag tag, jsg::Deserializer& deserializer) {
  KJ_IF_SOME(handler, deserializer.getExternalHandler()) {
    KJ_IF_SOME(frankenvalueHandler, kj::tryDowncast<Frankenvalue::CapTableReader>(handler)) {
      auto& cap = KJ_REQUIRE_NONNULL(frankenvalueHandler.get(deserializer.readRawUint32()),
          "serialized RpcStub had invalid cap table index");

      KJ_IF_SOME(channel, kj::tryDowncast<IoChannelFactory::RpcChannel>(cap)) {
        return js.alloc<JsRpcStub>(IoContext::current().addObject(channel.addRef()), kj::none);
      } else KJ_IF_SOME(channel, kj::tryDowncast<IoChannelCapTableEntry>(cap)) {
        // NOTE: In this case we are quite possibly not in any I/O context! This case happens
        //   when a JsRpcStub is in the `env` object (e.g. of a Dynamic Worker) and refers to a
        //   channel number.
        return js.alloc<JsRpcStub>(channel.getChannelNumber(IoChannelCapTableEntry::Type::RPC));
      } else {
        KJ_FAIL_REQUIRE("RpcStub capability in Frankenvalue is not an RpcChannel?");
      }
    } else KJ_IF_SOME(externalHandler, kj::tryDowncast<RpcDeserializerExternalHandler>(handler)) {
      auto reader = externalHandler.read();
      KJ_REQUIRE(reader.isRpcTarget(), "external table slot type doesn't match serialization tag");
      auto rpcTarget = reader.getRpcTarget();

      // Account for membrane/promise memory in the KJ heap (~1600 bytes per stub from profiling).
      static constexpr size_t ESTIMATED_EXTERNAL_MEMORY_PER_STUB = 1600;
      auto externalMemory = js.getExternalMemoryAdjustment(ESTIMATED_EXTERNAL_MEMORY_PER_STUB);

      auto& ioctx = IoContext::current();
      kj::Maybe<kj::Rc<IoChannelFactory::RpcChannel>> channel;
      if (rpcTarget.isDelayedChannelToken()) {
        auto promise = ioctx.getExternalPusher()->unwrapDelayedChannelToken(
            rpcTarget.getDelayedChannelToken());
        channel = ioctx.getIoChannelFactory().rpcChannelFromToken(
            IoChannelFactory::ChannelTokenUsage::RPC, kj::mv(promise));
      } else if (rpcTarget.hasChannelToken()) {
        channel = ioctx.getIoChannelFactory().rpcChannelFromToken(
            IoChannelFactory::ChannelTokenUsage::RPC, rpcTarget.getChannelToken());
      }

      KJ_IF_SOME(c, channel) {
        return js.alloc<JsRpcStub>(ioctx.addObject(kj::heap(rpcTarget.getCap())),
            ioctx.addObject(kj::mv(c)), externalHandler.getDisposalGroup(), kj::mv(externalMemory),
            externalHandler.getOriginatingCall());
      } else {
        return js.alloc<JsRpcStub>(ioctx.addObject(kj::heap(rpcTarget.getCap())),
            externalHandler.getDisposalGroup(), kj::mv(externalMemory),
            externalHandler.getOriginatingCall());
      }
    } else KJ_IF_SOME(storedHandler,
        kj::tryDowncast<StoredExternalHandler::Deserializer>(handler)) {
      JSG_REQUIRE(FeatureFlags::get(js).getAllowIrrevocableStubStorage(), DOMDataCloneError,
          "RpcStub cannot be deserialized in this context.");
      auto& ioctx = IoContext::current();
      auto channel = storedHandler.readRpcChannel(ioctx.getIoChannelFactory());
      return js.alloc<JsRpcStub>(ioctx.addObject(kj::mv(channel)), kj::none);
    }
  }

  JSG_FAIL_REQUIRE(DOMDataCloneError, "RpcStub cannot be deserialized in this context.");
}

static bool isFunctionForRpc(jsg::Lock& js, v8::Local<v8::Function> func) {
  jsg::JsObject obj(func);
  if (obj.isInstanceOf<JsRpcProperty>(js) || obj.isInstanceOf<JsRpcPromise>(js)) {
    // Don't allow JsRpcProperty or JsRpcPromise to be treated as plain functions, even though they
    // are technically callable. These types need to be treated specially (if we decide to let
    // them be passed over RPC at all).
    return false;
  }
  return true;
}

static bool isFunctionForRpc(jsg::Lock& js, jsg::JsValue value) {
  if (!value.isFunction()) return false;
  return isFunctionForRpc(js, v8::Local<v8::Value>(value).As<v8::Function>());
}

// `makeCallPipeline()` has a bit of a complicated result type..
namespace MakeCallPipeline {
// The value is an object, which may have stubs inside it.
struct Object {
  rpc::JsRpcTarget::Client cap;

  // Was the value a plain JavaScript object which had a custom dispose() method?
  bool hasDispose;
};

// The value was something that should serialize to a single stub (e.g. it was an RpcTarget, a
// plain function, or already a stub). The callPipeline should simply be a copy of that stub.
struct SingleStub {};

// The value is not a type that supports pipelining. It may still be serializable, and it could
// even contain stubs (e.g. in a Map).
struct NonPipelinable {};

using Result = kj::OneOf<Object, SingleStub, NonPipelinable>;
};  // namespace MakeCallPipeline

template <typename Func>
MakeCallPipeline::Result serializeJsValueWithPipeline(jsg::Lock& js,
    jsg::JsValue value,
    Func makeBuilder,
    rpc::JsValue::ExternalPusher::Client externalPusher);

namespace {

// Where an incoming call's JavaScript continuation writes the call's result.
struct JsRpcCallResultTarget {
  capnp::CallContext<rpc::JsRpcTarget::CallParams, rpc::JsRpcTarget::CallResults> callContext;
  kj::Own<capnp::CallContextHook> ownCallContext;
  rpc::JsValue::ExternalPusher::Client externalPusher;

  // Whether a result that cannot be pipelined on is returned without a `callPipeline`.
  bool omitUnusablePipeline;
};

// Serializes `value` into the results of `target`'s call, setting the call's pipeline.
void writeJsRpcCallResult(jsg::Lock& js, jsg::JsValue value, JsRpcCallResultTarget& target) {
  rpc::JsRpcTarget::CallResults::Builder results = nullptr;
  auto maybePipeline = serializeJsValueWithPipeline(js, value, [&](capnp::MessageSize hint) {
    hint.wordCount += capnp::sizeInWords<rpc::JsRpcTarget::CallResults>();
    hint.capCount += 1;  // for callPipeline
    results = target.callContext.initResults(hint);
    return results.initResult();
  }, kj::mv(target.externalPusher));

  KJ_SWITCH_ONEOF(maybePipeline) {
    KJ_CASE_ONEOF(obj, MakeCallPipeline::Object) {
      results.setCallPipeline(kj::mv(obj.cap));

      // Note that hasDisposer is ONLY meant to indicate the presence of an
      // application-level disposer. It need not be true if we only have stub disposers.
      results.setHasDisposer(obj.hasDispose);
    }
    KJ_CASE_ONEOF(obj, MakeCallPipeline::SingleStub) {
      // Serialization should have produced a single stub. We can use that same stub as
      // the callPipeline.
      auto externals = results.asReader().getResult().getExternals();
      KJ_ASSERT(externals.size() == 1);
      auto external = externals[0];
      KJ_ASSERT(external.isRpcTarget());
      results.setCallPipeline(external.getRpcTarget().getCap());
    }
    KJ_CASE_ONEOF(_, MakeCallPipeline::NonPipelinable) {
      if (!target.omitUnusablePipeline) {
        // The caller did not ask to go without a pipeline, so return a fake one, just so that it
        // gets nice errors if it pipelines on the result. (With null it gets "called null
        // capability" out of Cap'n Proto, which is treated as an internal error. A caller that
        // sets `callPipelineOptional` turns that back into the nice error itself, see
        // JsRpcPipelinedCall.)
        results.setCallPipeline(makeEmptyObjectJsRpcTarget(js));
      }
      // leave hasDisposer false
    }
  }
}

// The stubs an incoming call received as arguments. The method's continuation owns them and
// disposes them when the method settles.
using JsRpcParamStubs = WeakOwner<kj::Own<RpcStubDisposalGroup>>;

// Disposes the argument stubs of a canceled call, if the method's continuation still holds them.
// Disposing stubs requires the isolate lock, which the frame teardown that detects the
// cancellation does not hold, so it runs in a waitUntil task; nothing waits for plain tasks once
// the request is done. If the IoContext is gone or no incoming request is left to run the task,
// the session has already ended and the stubs are left to the continuation.
void disposeParamStubsOfCanceledCall(
    IoContext::WeakRef& weakContext, kj::Weak<JsRpcParamStubs> paramStubs) {
  weakContext.runIfAlive([&](IoContext& context) {
    if (!context.hasCurrentIncomingRequest()) return;
    auto disposal = context.run([paramStubs = kj::mv(paramStubs)](Worker::Lock&) mutable {
      KJ_IF_SOME(stubs, paramStubs.tryGet()) {
        stubs.get()->disposeAll();
      }
    });
    context.addWaitUntil(disposal.catch_([](kj::Exception&&) {}));
  });
}

// Awaits the result of an incoming call. Dropping the returned promise before the method settles
// means the call was canceled. The frame's teardown then drops
// `target`, which holds the call context and with it the caller's ExternalPusher, and disposes the
// stubs the caller passed as arguments. Once the caller's capabilities are released, they no
// longer keep the session open, even though the method's JavaScript keeps running.
kj::Promise<void> awaitCancelableIncomingCall(IoContext& context,
    kj::Promise<void> result,
    kj::Own<WeakOwner<JsRpcCallResultTarget>> target,
    kj::Maybe<kj::Weak<JsRpcParamStubs>> paramStubs) {
  auto invocation = KJ_CO_MAGIC kj::CURRENT_INVOCATION;
  auto weakContext = context.getWeakRef();
  KJ_DEFER(if (invocation.isCanceling()) {
    KJ_IF_SOME(stubs, paramStubs) {
      disposeParamStubsOfCanceledCall(*weakContext, kj::mv(stubs));
    } else {
      // silence bogus clang warning about dangling else
    }
  });
  co_await result;
}

}  // namespace

// Callee-side implementation of JsRpcTarget.
//
// Most of the implementation is in this base class. There are subclasses specializing for the case
// of a top-level entrypoint vs. a transient object introduced by a previous RPC in the same
// session.
class JsRpcTargetBase: public rpc::JsRpcTarget::Server, public kj::PtrTarget {
 public:
  struct MayOutliveIncomingRequest {};
  struct CantOutliveIncomingRequest {};

  // Constructor used by TransientJsRpcTarget, which does not own the context. It needs to use
  // makeReentryCallback() to guard against the possibility that the IoContext is canceled before
  // or during a call.
  JsRpcTargetBase(IoContext& ctx, MayOutliveIncomingRequest)
      : durableObjectId(getCurrentDurableObjectId()),
        enterIsolateAndCall(ctx.makeReentryCallback<IoContext::TOP_UP>(
            [this](Worker::Lock& lock, IoContext& ctx, CallContext callContext) {
              return callImpl(lock, ctx, callContext);
            })),
        externalPusher(ctx.getExternalPusher()) {}

  // Constructor use by EntrypointJsRpcTarget, which is revoked and destroyed before the IoContext
  // can possibly be canceled. It can just use ctx.run().
  JsRpcTargetBase(IoContext& ctx, CantOutliveIncomingRequest)
      : durableObjectId(getCurrentDurableObjectId()),
        enterIsolateAndCall([this, &ctx](CallContext callContext) {
          // Note: No need to topUpActor() since this is the start of a top-level request, so the
          // actor will already have been topped up by IncomingRequest::delivered().
          return ctx.run([weakThis = addWeakToThis(), callContext](
                             Worker::Lock& lock, IoContext& ctx) mutable {
            return KJ_REQUIRE_NONNULL(weakThis.tryGet(), "RPC target destroyed before call ran")
                .callImpl(lock, ctx, callContext);
          });
        }),
        externalPusher(ctx.getExternalPusher()) {}

  struct EnvCtx {
    v8::Local<v8::Value> env;
    jsg::JsObject ctx;
  };

  struct TargetInfo {
    // The object on which the RPC method should be invoked.
    jsg::JsObject target;

    // If `env` and `ctx` need to be delivered as arguments to the method, these are the values
    // to deliver.
    kj::Maybe<EnvCtx> envCtx;

    bool allowInstanceProperties;
  };

  // Get the object on which the method is to be invoked. This is virtual so that we can have
  // separate subclasses handling the case of an entrypoint vs. a transient RPC object.
  virtual TargetInfo getTargetInfo(Worker::Lock& lock, IoContext& ioCtx) = 0;

  // Handles the delivery of JS RPC method calls.
  kj::Promise<void> call(CallContext callContext) override {
    co_await kj::yield();

    // Try to execute the requested method.
    co_return co_await enterIsolateAndCall(callContext).catch_([this](kj::Exception&& e) {
      maybeAddDurableObjectId(e, durableObjectId);
      if (jsg::isTunneledException(e.getDescription())) {
        // Annotate exceptions in RPC worker calls as remote exceptions.
        auto description = jsg::stripRemoteExceptionPrefix(e.getDescription());
        if (!description.startsWith("remote.")) {
          // If we already were annotated as remote from some other worker entrypoint, no point
          // adding an additional prefix.
          e.setDescription(kj::str("remote.", description));
        }
      }
      kj::throwException(kj::mv(e));
    });
  }

  // Implements ExternalPusher by forwarding to the shared implementation.
  //
  // Note JsRpcTarget has to implement `ExternalPusher` directly rather than providing a method
  // like `getExternalPusher()` because it's important that the pushes arrive before the call, and
  // the ordering can only be guaranteed if they're on the same object.
  kj::Promise<void> pushByteStream(PushByteStreamContext context) override {
    return externalPusher->pushByteStream(context);
  }
  kj::Promise<void> pushAbortSignal(PushAbortSignalContext context) override {
    return externalPusher->pushAbortSignal(context);
  }
  kj::Promise<void> pushDelayedChannelToken(PushDelayedChannelTokenContext context) override {
    return externalPusher->pushDelayedChannelToken(context);
  }

  KJ_DISALLOW_COPY_AND_MOVE(JsRpcTargetBase);

 private:
  virtual void maybeSetJsRpcInfo(IoContext& ctx, const kj::ConstString& methodNameForTrace) = 0;

  // Called after the target is resolved, and so after actor construction, but before the requested
  // method is looked up.
  virtual void maybeClaimRetryToken(
      jsg::Lock& js, const TargetInfo& targetInfo, rpc::JsRpcTarget::CallParams::Reader params) = 0;

  kj::Maybe<kj::String> durableObjectId;

  // Function which enters the isolate lock and IoContext and then invokes callImpl(). Created
  // using IoContext::makeReentryCallback().
  kj::Function<kj::Promise<void>(CallContext callContext)> enterIsolateAndCall;

  kj::Rc<ExternalPusherImpl> externalPusher;

  // Returns true if the given name cannot be used as a method on this type.
  virtual bool isReservedName(kj::StringPtr name) = 0;

  // Tracing tag value for jsrpc.target_kind on the server-side per-call span
  // (see JsRpcClientProvider::getRpcTargetKind for the client-side equivalent).
  virtual kj::LiteralStringConst getTargetKind() = 0;
  virtual kj::Maybe<TraceContextParent&> tryGetOriginatingCall() = 0;

  // Makes a call that is marked `onResultWithoutPipeline` on an empty object, where it fails the
  // way a call for a property that an object lacks does.
  static kj::Promise<void> callOnEmptyObject(jsg::Lock& js, CallContext callContext) {
    auto params = callContext.getParams();
    auto request = makeEmptyObjectJsRpcTarget(js).callRequest();
    switch (params.which()) {
      case rpc::JsRpcTarget::CallParams::METHOD_NAME:
        request.setMethodName(params.getMethodName());
        break;
      case rpc::JsRpcTarget::CallParams::METHOD_PATH:
        request.setMethodPath(params.getMethodPath());
        break;
    }
    if (params.getOperation().isGetProperty()) {
      request.getOperation().setGetProperty();
    }
    if (params.hasCallerSpanContext()) {
      request.setCallerSpanContext(params.getCallerSpanContext());
    }
    return callContext.tailCall(kj::mv(request));
  }

  kj::Promise<void> callImpl(Worker::Lock& lock, IoContext& ctx, CallContext callContext) {
    jsg::Lock& js = lock;
    auto params = callContext.getParams();
    if (params.getOnResultWithoutPipeline()) {
      return callOnEmptyObject(js, callContext);
    }
    // Method name suitable for use in trace and error messages. May be a pointer into the RPC
    // params reader.
    kj::ConstString methodNameForTrace;

    // Retrieve the method name and report onset event info if tracing is enabled.
    switch (params.which()) {
      case rpc::JsRpcTarget::CallParams::METHOD_NAME: {
        methodNameForTrace = kj::ConstString(kj::str(params.getMethodName()));
        break;
      }
      case rpc::JsRpcTarget::CallParams::METHOD_PATH: {
        auto path = params.getMethodPath();
        auto n = path.size();

        if (n == 0) {
          // Call the target itself as a function.
          methodNameForTrace = "(this)"_kjc;
        } else {
          methodNameForTrace = kj::ConstString(kj::strArray(path, "."));
        }
        break;
      }
    }

    // Server-side jsRpcCall, nested under an exported capability's origin when available.
    // It stays open through JS invocation and result serialization via the dispatch promise.
    TraceContext jsRpcCallSpan = [&]() -> TraceContext {
      KJ_IF_SOME(parent, tryGetOriginatingCall()) {
        return parent.newChild("jsRpcCall"_kjc);
      }
      return ctx.makeUserTraceSpan("jsRpcCall"_kjc);
    }();
    // Its lifetime is the dispatch promise, which is not awaited from JavaScript; the method's own
    // awaits must not adopt it.
    jsRpcCallSpan.detachAsync();
    jsRpcCallSpan.setTag("jsrpc.method"_kjc, methodNameForTrace.asPtr());
    jsRpcCallSpan.setTag("jsrpc.target_kind"_kjc, getTargetKind());
    jsRpcCallSpan.setTag("jsrpc.operation"_kjc,
        params.getOperation().isGetProperty() ? "getProperty"_kjc : "call"_kjc);

    // Link this dispatch to the caller's per-call span. This span stays a child of its own
    // invocation root, so that a consumer reading this invocation's tail stream can always
    // resolve the parent.
    if (jsRpcCallSpan.isObserved() && params.hasCallerSpanContext()) {
      auto callerContext = tracing::SpanContext::fromCapnp(params.getCallerSpanContext());
      KJ_IF_SOME(callerSpanId, callerContext.getSpanId()) {
        jsRpcCallSpan.setTag("jsrpc.caller_span_id"_kjc, callerSpanId.toGoString());
      }
    }

    maybeSetJsRpcInfo(ctx, methodNameForTrace);

    auto handleResult = [&](InvocationResult&& invocationResult) {
      // Given a handle for the result, if it's a promise, await the promise, then serialize the
      // final result for return.

      auto externalPusher = [&]() -> rpc::JsValue::ExternalPusher::Client {
        auto resultStreamHandler = params.getResultsStreamHandler();
        if (resultStreamHandler.hasExternalPusher()) {
          return resultStreamHandler.getExternalPusher();
        } else if (resultStreamHandler.hasObsolete4()) {
          // A StreamSink was provided -- that's the old approach, which should have been
          // eliminated from prod before this rolled out.
          return KJ_EXCEPTION(FAILED, "Caller using obsolete StreamSink API?");
        } else {
          // The caller simply failed provide an ExternalPusher. This shouldn't happen in prod but
          // there are some tests that don't set anything. If we return an exception here, it'll
          // only show up if we actually try to use the ExternalPusher to encode our return value.
          return KJ_EXCEPTION(
              FAILED, "Couldn't return stream because caller didn't provide an ExternalPusher.");
        }
      }();

      // HACK: Cap'n Proto call contexts are documented as being pointer-like types where the
      // backing object's lifetime is that of the RPC call, but in reality they are refcounted
      // under the hood. Since we'll be executing the call in the JS microtask queue, we have no
      // ability to actually cancel execution if a cancellation arrives over RPC, and at the end of
      // that execution we're going to access the call context to write the results. So the
      // result target holds a refcount on the call context object itself.
      //
      // The call context's params include the caller's ExternalPusher, and the argument stubs
      // also point back at the caller, so holding either keeps the session open. So the call's
      // promise owns the target and the continuation only refers to it weakly, and canceling the
      // call disposes the argument stubs (see awaitCancelableIncomingCall()). This way a canceled
      // call doesn't keep the session open until the method settles.
      auto resultTarget = kj::heap<WeakOwner<JsRpcCallResultTarget>>(JsRpcCallResultTarget{
        .callContext = callContext,
        .ownCallContext = capnp::CallContextHook::from(callContext).addRef(),
        .externalPusher = kj::mv(externalPusher),
        // Only for a Durable Object. While the caller holds the fake pipeline, the pipeline keeps
        // this IoContext from being canceled as hung, and the caller holds it until it is done
        // with the call, which can be after the method returns: it may still be delivering an
        // argument, such as a stub whose channel token was not ready. A stateless Worker that
        // returns no pipeline has nothing pending in that time, and is canceled. A Durable
        // Object's IoContext is never canceled for that.
        //
        // And only where jsrpc-session-ends-after-call is on. The caller holds `session` until
        // no capability of the session is left on its side, counting the ExternalPusher that it
        // sent in the call's params. With a capability in the results, the RPC system keeps the
        // params until the caller's Finish arrives, so the caller releases `session` a round trip
        // after it has released `topLevel` and the pipeline. With none, the params are released
        // when the call returns, and the caller releases `topLevel` and `session` back to back.
        // The hops between do not deliver the two releases in order: `session`'s can take effect
        // here first, and without that gate it cancels a session whose call returned its result,
        // which is then reported as canceled.
        //
        // The gate is read for the process, not for the session that the call arrived in. It
        // covers the sessions that JsRpcSessionCustomEvent::receiveRpc() receives. A call on a
        // stub that RestoreRpcStubCustomEvent::receiveRpc() returned leaves the pipeline out too,
        // and there the release of `session` cancels the event with the gate on or off.
        .omitUnusablePipeline = params.getCallPipelineOptional() && ctx.getActor() != kj::none &&
            util::Autogate::isEnabled(util::AutogateKey::JSRPC_SESSION_ENDS_AFTER_CALL),
      });
      auto weakResultTarget = resultTarget->addWeak();
      auto paramStubs =
          invocationResult.paramDisposalGroup.map([](kj::Own<RpcStubDisposalGroup>& group) {
        return kj::heap<JsRpcParamStubs>(kj::mv(group));
      });
      auto weakParamStubs =
          paramStubs.map([](kj::Own<JsRpcParamStubs>& stubs) { return stubs->addWeak(); });

      auto result = ctx.awaitJs(js,
          js.toPromise(invocationResult.returnValue)
              .then(js,
                  ctx.addFunctor(
                      // Warning: Be careful about captures here! If the incoming RPC is canceled,
                      // this continuation will still execute, sice it's a JS promise continuation.
                      // But `this` could have been destroyed in the meantime. So all our captures
                      // must take full ownership.
                      [weakResultTarget = kj::mv(weakResultTarget),
                          paramStubs = kj::mv(paramStubs)](
                          jsg::Lock& js, jsg::Value value) mutable {
        jsg::JsValue resultValue(value.getHandle(js));

        KJ_IF_SOME(target, weakResultTarget.tryGet()) {
          writeJsRpcCallResult(js, resultValue, target.get());
        } else {
          // The call was canceled, so nobody will receive the result. Dispose it as the
          // caller would have.
          tryCallDisposeMethod(js, resultValue);
        }

        // paramStubs will be destroyed when we return (or when this lambda is destroyed as a
        // result of the promise being rejected). This will implicitly dispose the param stubs.
      }),
                  ctx.addFunctor([durableObjectId = getCurrentDurableObjectId()](
                                     jsg::Lock& js, jsg::Value&& error) {
        maybeAddDurableObjectId(js, error, durableObjectId);
        js.throwException(kj::mv(error));
      })));
      result = awaitCancelableIncomingCall(
          ctx, kj::mv(result), kj::mv(resultTarget), kj::mv(weakParamStubs));

      if (ctx.hasOutputGate()) {
        // Note: If `ctx` is destroyed, the entire call to `callImpl()` will be canceled
        // (makeReentryCallback() ensures this). This does NOT cancel the JavaScript (because JS
        // promises are not RAII-cancelable), but it will cancel this trailing .then(), which is
        // why it's safe to capture `&ctx` here.
        //
        // An exception must wait for the output gate as well. The method may have read (or
        // written) state whose write has not been confirmed yet, and the error it throws can carry
        // that state to the caller as easily as a return value can. This matches
        // WorkerEntrypoint::request(), which does not let a fetch handler's exception escape the
        // isolate before the output gate opens. If the gate is broken, its exception replaces
        // the method's, as it does there.
        return result.then([weakCtx = ctx.getWeakRef()]() mutable {
          return KJ_REQUIRE_NONNULL(weakCtx->tryGet(), "IoContext destroyed before RPC returned")
              .waitForOutputLocks();
        }, [weakCtx = ctx.getWeakRef()](kj::Exception&& e) mutable -> kj::Promise<void> {
          return KJ_REQUIRE_NONNULL(weakCtx->tryGet(), "IoContext destroyed before RPC threw")
              .waitForOutputLocks()
              .then([e = kj::mv(e)]() mutable { kj::throwException(kj::mv(e)); });
        });
      } else {
        return result;
      }
    };

    auto dispatch = [&]() -> kj::Promise<void> {
      auto targetInfo = getTargetInfo(lock, ctx);

      // Must precede tryGetProperty(), which can run user getters and Proxy traps.
      maybeClaimRetryToken(lock, targetInfo, params);

      // Look up the requested property. If it is unavailable, tryGetProperty() throws an error
      // that is returned to the client.
      auto [propHandle, thisArg] =
          tryGetProperty(lock, targetInfo.target, params, targetInfo.allowInstanceProperties, ctx);

      auto op = params.getOperation();
      switch (op.which()) {
        case rpc::JsRpcTarget::CallParams::Operation::CALL_WITH_ARGS: {
          // Note that using isFunctionForRpc(js, propHandle) here would be incorrect, since that
          // decides whether it is a function *that can be serialized as a stub*. JsRpcProperty
          // is (at present) considered non-serializable in itself, but when traversing the
          // pipeline path, we may have descended into a stub and its properties, thus we could
          // actually be invoking a JsRpcProperty here. As long as it is in fact callable, we will
          // allow it.
          JSG_REQUIRE(propHandle->IsFunction(), TypeError,
              kj::str("\"", methodNameForTrace, "\" is not a function."));
          auto fn = propHandle.As<v8::Function>();

          kj::Maybe<rpc::JsValue::Reader> args;
          if (op.hasCallWithArgs()) {
            args = op.getCallWithArgs();
          }

          // Record this call's span on any stubs/callbacks passed as arguments, so that if the
          // callee invokes them, the follow-up jsRpcCall nests under this call's span (mirrors the
          // return-value handling in callImpl). Only recorded when traced.
          //
          // A method that throws synchronously answers with a rejected promise, so that its
          // exception reaches the caller by the same path as an asynchronous one, behind the
          // output gate (see handleResult()). Only JavaScript exceptions are caught: a KJ
          // exception here comes from decoding the arguments, not from the method, and keeps
          // propagating unchanged rather than being converted to JavaScript and back. This is why
          // JSG_TRY/JSG_CATCH is not used: JSG_CATCH converts KJ exceptions too.
          auto invocationResult = [&]() -> InvocationResult {
            jsg::Value error = nullptr;
            {
              // NOLINTNEXTLINE(custom-raw-v8-trycatch): its scope ends before the error is used.
              v8::TryCatch tryCatch(js.v8Isolate);
              try {
                KJ_IF_SOME(envCtx, targetInfo.envCtx) {
                  return invokeFnInsertingEnvCtx(js, methodNameForTrace, fn, thisArg, args,
                      envCtx.env, envCtx.ctx, jsRpcCallSpan.getSpanParentsIfObserved());
                } else {
                  return invokeFn(js, fn, thisArg, args, jsRpcCallSpan.getSpanParentsIfObserved());
                }
              } catch (jsg::JsExceptionThrown&) {
                // As in jsg::Lock::tryCatch(): a termination cannot become a rejection.
                if (!tryCatch.CanContinue() || !tryCatch.HasCaught() ||
                    tryCatch.Exception().IsEmpty()) {
                  tryCatch.ReThrow();
                  throw;
                }
                error = jsg::Value(js.v8Isolate, tryCatch.Exception());
              }
            }
            // Reject outside the TryCatch, so that it cannot swallow an exception from here.
            auto resolver = jsg::check(v8::Promise::Resolver::New(js.v8Context()));
            jsg::check(resolver->Reject(js.v8Context(), error.getHandle(js)));
            return {.returnValue = resolver->GetPromise()};
          }();

          // We have a function, so let's call it and serialize the result for RPC.
          // If the function returns a promise we will wait for the promise to finish so we can
          // serialize the result.
          return handleResult(kj::mv(invocationResult));
        }

        case rpc::JsRpcTarget::CallParams::Operation::GET_PROPERTY:
          return handleResult({.returnValue = propHandle});
      }

      KJ_FAIL_ASSERT("unknown JsRpcTarget::CallParams::Operation", (uint)op.which());
    };

    auto jsRpcCallSpanIsObserved = jsRpcCallSpan.isObserved();
    SpanParent traceParent =
        jsRpcCallSpanIsObserved ? jsRpcCallSpan.getInternalSpanParent() : ctx.getCurrentTraceSpan();
    SpanParent userTraceParent =
        jsRpcCallSpanIsObserved ? jsRpcCallSpan.getUserSpanParent() : ctx.getCurrentUserTraceSpan();

    jsg::AsyncContextFrame::StorageScope traceScope =
        ctx.makeAsyncTraceScope(lock, kj::mv(traceParent));
    jsg::AsyncContextFrame::StorageScope userTraceScope =
        ctx.makeUserAsyncTraceScope(lock, kj::mv(userTraceParent));
    return dispatch().attach(kj::mv(jsRpcCallSpan));
  }

  struct GetPropResult {
    v8::Local<v8::Value> handle;
    v8::Local<v8::Object> thisArg;
  };

  [[noreturn]] static void failLookup(kj::StringPtr kjName) {
    JSG_FAIL_REQUIRE(
        TypeError, kj::str("The RPC receiver does not implement the method \"", kjName, "\"."));
  }

  GetPropResult tryGetProperty(jsg::Lock& js,
      jsg::JsObject object,
      rpc::JsRpcTarget::CallParams::Reader callParams,
      bool allowInstanceProperties,
      IoContext& ctx) {
    auto prototypeOfObject = KJ_ASSERT_NONNULL(js.obj().getPrototype(js).tryCast<jsg::JsObject>());

    // Get the named property of `object`.
    auto getProperty = [&](kj::StringPtr kjName) {
      JSG_REQUIRE(!isReservedName(kjName), TypeError,
          kj::str("'", kjName, "' is a reserved method and cannot be called over RPC."));

      jsg::JsValue jsName = js.strIntern(kjName);

      if (allowInstanceProperties) {
        // This is a simple object. Its own properties are considered to be accessible over RPC, but
        // inherited properties (i.e. from Object.prototype) are not.
        if (!object.has(js, jsName, jsg::JsObject::HasOption::OWN)) {
          failLookup(kjName);
        }
        return object.get(js, jsName);
      } else {
        // This is an instance of a valid RPC target class.
        if (object.has(js, jsName, jsg::JsObject::HasOption::OWN)) {
          // We do NOT allow own properties, only class properties.
          failLookup(kjName);
        }

        auto value = object.get(js, jsName);
        if (value == prototypeOfObject.get(js, jsName)) {
          // This property is inherited from the prototype of `Object`. Don't allow.
          failLookup(kjName);
        }

        return value;
      }
    };

    kj::Maybe<jsg::JsValue> result;

    switch (callParams.which()) {
      case rpc::JsRpcTarget::CallParams::METHOD_NAME: {
        result = getProperty(callParams.getMethodName());
        break;
      }

      case rpc::JsRpcTarget::CallParams::METHOD_PATH: {
        auto path = callParams.getMethodPath();
        auto n = path.size();

        if (n == 0) {
          // Call the target itself as a function.
          result = object;
        } else {
          bool inStub = false;
          for (auto i: kj::zeroTo(n - 1)) {
            // For each property name except the last, look up the property and replace `object`
            // with it.
            kj::StringPtr name = path[i];
            auto next = getProperty(name);

            KJ_IF_SOME(o, next.tryCast<jsg::JsObject>()) {
              object = o;
            } else {
              // Not an object, doesn't have further properties.
              failLookup(name);
            }

            // If the object is a Proxy, then `isInstanceOf<JsRpcTarget>()` won't actually work,
            // because the Proxy is not an instance of any native type. But for our purposes,
            // RpcTarget is only a marker used to indicate what semantics are desired.
            bool isProxyOfRpcTarget = false;
            if (jsg::JsValue(object).isProxy()) {
              // Unfortunatley in this case we need to follow the prototype chain manually, looking
              // for `JsRpcTarget`.
              js.withinHandleScope([&]() {
                auto proto = object.getPrototype(js);
                auto prototypeOfRpcTarget = js.getPrototypeFor<JsRpcTarget>();

                for (;;) {
                  auto objProto = KJ_UNWRAP_OR(proto.tryCast<jsg::JsObject>(), break);
                  if (objProto == prototypeOfRpcTarget) {
                    isProxyOfRpcTarget = true;
                    break;
                  }
                  proto = objProto.getPrototype(js);
                }
              });
            }

            // Decide whether the new object is a suitable RPC target.
            if (object.getPrototype(js) == prototypeOfObject) {
              // Yes. It's a simple object.
              allowInstanceProperties = true;
            } else if (isProxyOfRpcTarget || object.isInstanceOf<JsRpcTarget>(js)) {
              // Yes. It's a JsRpcTarget.
              allowInstanceProperties = false;
            } else if (object.isInstanceOf<JsRpcStub>(js) || object.isInstanceOf<Fetcher>(js) ||
                (inStub && object.isInstanceOf<JsRpcProperty>(js))) {
              // Yes. It's a JsRpcStub or Fetcher. We should allow descending into the stub.
              // Note that the wildcard property of a stub is a prototype property, not an instance
              // property, so setting allowInstanceProperties = false here gets the behavior we
              // want.
              // TODO(someday): We'll need to support JsRpcPromise here if someday we allow it to
              //    be serialized.
              allowInstanceProperties = false;

              // We will only traverse JsRpcProperty if we got there by descending through a
              // JsRpcStub. At present you can't just pull a property of a stub and return it.
              inStub = true;
            } else if (isFunctionForRpc(js, object)) {
              // Yes. It's a function.
              allowInstanceProperties = true;
            } else {
              failLookup(name);
            }
          }

          result = getProperty(path[n - 1]);
        }

        break;
      }
    }

    return {
      .handle = KJ_ASSERT_NONNULL(result, "unknown CallParams type", (uint)callParams.which()),
      .thisArg = object,
    };
  }

  struct InvocationResult {
    v8::Local<v8::Value> returnValue;
    kj::Maybe<kj::Own<RpcStubDisposalGroup>> paramDisposalGroup;
  };

  // Deserializes the arguments and passes them to the given function.
  static InvocationResult invokeFn(jsg::Lock& js,
      v8::Local<v8::Function> fn,
      v8::Local<v8::Object> thisArg,
      kj::Maybe<rpc::JsValue::Reader> args,
      kj::Maybe<TraceContextParent> originatingCall) {
    // We received arguments from the client, deserialize them back to JS.
    KJ_IF_SOME(a, args) {
      auto [value, disposalGroup] =
          deserializeJsValue(js, a, kj::mv(originatingCall), "RPC arguments");
      auto args = KJ_REQUIRE_NONNULL(
          value.tryCast<jsg::JsArray>(), "expected JsArray when deserializing arguments.");
      // Call() expects a `Local<Value> []`... so we populate an array.

      v8::LocalVector<v8::Value> arguments(js.v8Isolate, args.size());
      for (size_t i = 0; i < args.size(); ++i) {
        arguments[i] = args.get(js, i);
      }

      InvocationResult result{
        .returnValue =
            jsg::check(fn->Call(js.v8Context(), thisArg, arguments.size(), arguments.data())),
      };
      if (!disposalGroup->empty()) {
        result.paramDisposalGroup = kj::mv(disposalGroup);
      }
      return result;
    } else {
      return {.returnValue = jsg::check(fn->Call(js.v8Context(), thisArg, 0, nullptr))};
    }
  };

  // Like `invokeFn`, but inject the `env` and `ctx` values between the first and second
  // parameters. Used for service bindings that use functional syntax.
  static InvocationResult invokeFnInsertingEnvCtx(jsg::Lock& js,
      kj::StringPtr methodName,
      v8::Local<v8::Function> fn,
      v8::Local<v8::Object> thisArg,
      kj::Maybe<rpc::JsValue::Reader> args,
      v8::Local<v8::Value> env,
      jsg::JsObject ctx,
      kj::Maybe<TraceContextParent> originatingCall) {
    // Determine the function arity (how many parameters it was declared to accept) by reading the
    // `.length` attribute.
    auto arity = js.withinHandleScope([&]() {
      auto length = jsg::check(fn->Get(js.v8Context(), js.strIntern("length")));
      return jsg::check(length->IntegerValue(js.v8Context()));
    });

    // Avoid excessive allocation from a maliciously-set `length`.
    JSG_REQUIRE(arity >= 0 && arity < 256, TypeError,
        "RPC function has unreasonable length attribute: ", arity);

    if (arity < 3) {
      // If a function has fewer than three arguments, reproduce the historical behavior where
      // we'd pass the main argument followed by `env` and `ctx` and the undeclared parameters
      // would just be truncated.
      arity = 3;
    }

    kj::Maybe<kj::Own<RpcStubDisposalGroup>> paramDisposalGroup;

    // We're going to pass all the arguments from the client to the function, but we are going to
    // insert `env` and `ctx`. We assume the last two arguments that the function declared are
    // `env` and `ctx`, so we can determine where to insert them based on the function's arity.
    kj::Maybe<jsg::JsArray> argsArrayFromClient;
    size_t argCountFromClient = 0;
    KJ_IF_SOME(a, args) {
      auto [value, disposalGroup] =
          deserializeJsValue(js, a, kj::mv(originatingCall), "RPC arguments");

      auto array = KJ_REQUIRE_NONNULL(
          value.tryCast<jsg::JsArray>(), "expected JsArray when deserializing arguments.");
      argCountFromClient = array.size();
      argsArrayFromClient = kj::mv(array);

      if (!disposalGroup->empty()) {
        paramDisposalGroup = kj::mv(disposalGroup);
      }
    }

    // For now, we are disallowing multiple arguments with bare function syntax, due to a footgun:
    // if you forget to add `env, ctx` to your arg list, then the last arguments from the client
    // will be replaced with `env` and `ctx`. Probably this would be quickly noticed in testing,
    // but if you were to accidentally reflect `env` back to the client, it would be a severe
    // security flaw.
    JSG_REQUIRE(arity == 3, TypeError, "Cannot call handler function \"", methodName,
        "\" over RPC because it has the wrong "
        "number of arguments. A simple function handler can only be called over RPC if it has "
        "exactly the arguments (arg, env, ctx), where only the first argument comes from the "
        "client. To support multi-argument RPC functions, use class-based syntax (extending "
        "WorkerEntrypoint) instead.");
    JSG_REQUIRE(argCountFromClient == 1, TypeError, "Attempted to call RPC function \"", methodName,
        "\" with the wrong number of arguments. "
        "When calling a top-level handler function that is not declared as part of a class, you "
        "must always send exactly one argument. In order to support variable numbers of "
        "arguments, the server must use class-based syntax (extending WorkerEntrypoint) "
        "instead.");

    v8::LocalVector<v8::Value> arguments(js.v8Isolate, kj::max(argCountFromClient + 2, arity));

    for (auto i: kj::zeroTo(arity - 2)) {
      if (argCountFromClient > i) {
        arguments[i] = KJ_ASSERT_NONNULL(argsArrayFromClient).get(js, i);
      } else {
        arguments[i] = js.undefined();
      }
    }

    arguments[arity - 2] = env;
    arguments[arity - 1] = ctx;

    KJ_IF_SOME(a, argsArrayFromClient) {
      for (size_t i = arity - 2; i < argCountFromClient; ++i) {
        arguments[i + 2] = a.get(js, i);
      }
    }

    return {
      .returnValue =
          jsg::check(fn->Call(js.v8Context(), thisArg, arguments.size(), arguments.data())),
      .paramDisposalGroup = kj::mv(paramDisposalGroup),
    };
  };
};

WD_STRONG_BOOL(AllowInstanceProperties);

class TransientJsRpcTarget final: public JsRpcTargetBase {
 public:
  TransientJsRpcTarget(jsg::Lock& js,
      IoContext& ioCtx,
      jsg::JsObject object,
      AllowInstanceProperties allowInstanceProperties,
      kj::Maybe<TraceContextParent> originatingCall)
      : JsRpcTargetBase(ioCtx, MayOutliveIncomingRequest()),
        originatingCall(ownOriginatingCall(ioCtx, kj::mv(originatingCall))),
        handles(ioCtx.addObjectReverse(kj::heap<Handles>(js, object))),
        allowInstanceProperties(allowInstanceProperties.toBool()) {
    // Check for the existence of a dispose function now so that the destructor doesn't have to
    // take an isolate lock if there isn't one.
    auto getResult = object.get(js, js.symbolDispose());
    if (getResult.isFunction()) {
      auto dispose = jsg::V8Ref<v8::Function>(
          js.v8Isolate, v8::Local<v8::Value>(getResult).As<v8::Function>());
      disposeFulfiller = addDisposeTask(js, ioCtx, object, kj::mv(dispose), {});
    }
  }

  // Use this version of the constructor to pass the dispose function separately.
  TransientJsRpcTarget(jsg::Lock& js,
      IoContext& ioCtx,
      jsg::JsObject object,
      kj::Maybe<jsg::V8Ref<v8::Function>> dispose,
      kj::Vector<kj::Own<void>> stubDisposers,
      AllowInstanceProperties allowInstanceProperties = AllowInstanceProperties::NO)
      : JsRpcTargetBase(ioCtx, MayOutliveIncomingRequest()),
        handles(ioCtx.addObjectReverse(kj::heap<Handles>(js, object))),
        disposeFulfiller(addDisposeTask(js, ioCtx, object, kj::mv(dispose), kj::mv(stubDisposers))),
        allowInstanceProperties(allowInstanceProperties.toBool()) {}

  ~TransientJsRpcTarget() noexcept(false) {
    KJ_IF_SOME(f, kj::mv(disposeFulfiller)) {
      f->fulfill();
    }
  }

  TargetInfo getTargetInfo(Worker::Lock& lock, IoContext& ioCtx) override {
    return {
      .target = handles->object.getHandle(lock),
      .envCtx = kj::none,
      .allowInstanceProperties = allowInstanceProperties,
    };
  }

 private:
  // The caller-side jsRpcCall that exported this capability, so that re-entrant calls back into
  // this target nest under it. Held via IoOwn because the target may outlive the IoContext.
  kj::Maybe<IoOwn<TraceContextParent>> originatingCall;

  struct Handles {
    jsg::JsRef<jsg::JsObject> object;

    Handles(jsg::Lock& js, jsg::JsObject object): object(js, object) {}
  };

  // This object could outlive the IoContext (that's why `JsRpcTargetBase` holds a `WeakRef` to the
  // context). That means hypothetically it could also outlive the isolate. We therefore need to
  // place these handles in a `ReverseIoOwn` so that if the `IoContext` dies before we do, they are
  // dropped at that point.
  ReverseIoOwn<Handles> handles;

  // When fulfilled, calls the original object's dispose function.
  kj::Maybe<kj::Own<kj::PromiseFulfiller<void>>> disposeFulfiller;

  static kj::Maybe<kj::Own<kj::PromiseFulfiller<void>>> addDisposeTask(jsg::Lock& js,
      IoContext& ctx,
      jsg::JsObject object,
      kj::Maybe<jsg::V8Ref<v8::Function>> dispose,
      kj::Vector<kj::Own<void>> stubDisposers) {
    if (dispose == kj::none && stubDisposers.empty()) {
      // Don't bother scheduling disposal if we have neither.
      return kj::none;
    }

    auto obj = jsg::JsRef<jsg::JsObject>(js, object);
    auto [promise, fulfiller] = kj::newPromiseAndFulfiller<void>();
    auto jsPromise = ctx.awaitIo(js, kj::mv(promise),
        [obj = kj::mv(obj), dispose = kj::mv(dispose), stubDiposers = kj::mv(stubDisposers)](
            jsg::Lock& js) {
      KJ_IF_SOME(d, dispose) {
        jsg::check(d.getHandle(js)->Call(js.v8Context(), obj.getHandle(js), 0, nullptr));
      }

      // Our stub disposers are dropped at the end of this task.
    });
    ctx.addTask(ctx.awaitJs(js, kj::mv(jsPromise)));
    return kj::mv(fulfiller);
  }

  bool allowInstanceProperties;

  bool isReservedName(kj::StringPtr name) override {
    if (  // dup() is reserved to duplicate the stub itself, pointing to the same object.
        name == "dup" ||

        // All JS classes define a method `constructor` on the prototype, but we don't actually
        // want this to be callable over RPC!
        name == "constructor") {
      return true;
    }
    return false;
  }

  kj::LiteralStringConst getTargetKind() override {
    return "transient"_kjc;
  }

  kj::Maybe<TraceContextParent&> tryGetOriginatingCall() override {
    KJ_IF_SOME(parent, originatingCall) {
      return *parent;
    }
    return kj::none;
  }

  void maybeSetJsRpcInfo(IoContext& ctx, const kj::ConstString& methodNameForTrace) override {}

  // Calls on a returned stub or pipeline are covered by the session's top-level claim. They need
  // no retryable() check even when that claim admitted a duplicate: the sender replays only the
  // top-level call, and calling through its pending result commits the attempt so it is never
  // replayed. A call made here therefore runs for the first time, even in a duplicate session.
  void maybeClaimRetryToken(
      jsg::Lock&, const TargetInfo&, rpc::JsRpcTarget::CallParams::Reader) override {}
};

// See comment at call site for explanation.
static rpc::JsRpcTarget::Client makeJsRpcTargetForSingleLoopbackCall(
    jsg::Lock& js, jsg::JsObject obj) {
  // We intentionally do not want to hook up the disposer here since we're not taking ownership
  // of the object.
  return rpc::JsRpcTarget::Client(kj::heap<TransientJsRpcTarget>(js, IoContext::current(), obj,
      kj::none, kj::Vector<kj::Own<void>>(), AllowInstanceProperties::YES));
}

static rpc::JsRpcTarget::Client makeEmptyObjectJsRpcTarget(jsg::Lock& js) {
  return js.withinHandleScope([&]() { return makeJsRpcTargetForSingleLoopbackCall(js, js.obj()); });
}

template <typename Func>
MakeCallPipeline::Result serializeJsValueWithPipeline(jsg::Lock& js,
    jsg::JsValue value,
    Func makeBuilder,
    rpc::JsValue::ExternalPusher::Client externalPusher) {
  auto maybeDispose = js.withinHandleScope([&]() -> kj::Maybe<jsg::V8Ref<v8::Function>> {
    jsg::JsObject obj = KJ_UNWRAP_OR(value.tryCast<jsg::JsObject>(), { return kj::none; });

    if (obj.getPrototype(js) == js.obj().getPrototype(js)) {
      // It's a plain object.
      jsg::JsValue disposeProperty = obj.get(js, js.symbolDispose());

      // We don't want the disposer to be serialized, so delete it from the object. (Remember
      // that a new `dispose()` method will always be added on the client side).
      obj.delete_(js, js.symbolDispose());

      if (disposeProperty.isFunction()) {
        auto localDispose = v8::Local<v8::Value>(disposeProperty).As<v8::Function>();
        return jsg::V8Ref<v8::Function>(js.v8Isolate, localDispose);
      }
    }

    return kj::none;
  });
  auto hasDispose = maybeDispose != kj::none;

  // Now that we've extracted our dispose function, we can serialize our value.
  RpcSerializerExternalHandler externalHandler(
      RpcSerializerExternalHandler::TRANSFER, kj::mv(externalPusher), kj::none);
  auto serialized = serializeJsValue(js, value, externalHandler);
  auto builder = makeBuilder(serialized.sizeHint);
  builder.setV8Serialized(serialized.data);
  buildJsValueExternals(builder, externalHandler);

  auto stubDisposers = externalHandler.releaseStubDisposers();

  // There is no call left to fail when a returned external can't be delivered. The recipient gets
  // the error when it uses the external, and the IoContext reports it as an uncaught exception.
  for (auto& pending: externalHandler.releasePendingExternals()) {
    IoContext::current().addTask(kj::mv(pending));
  }

  return js.withinHandleScope([&]() -> MakeCallPipeline::Result {
    jsg::JsObject obj = KJ_UNWRAP_OR(value.tryCast<jsg::JsObject>(), {
      // Primitive value.
      return MakeCallPipeline::NonPipelinable{};
    });

    if (obj.getPrototype(js) == js.obj().getPrototype(js)) {
      // It's a plain object.
      auto pipeline = kj::heap<TransientJsRpcTarget>(js, IoContext::current(), obj,
          kj::mv(maybeDispose), kj::mv(stubDisposers), AllowInstanceProperties::YES);

      return MakeCallPipeline::Object{
        .cap = rpc::JsRpcTarget::Client(kj::mv(pipeline)), .hasDispose = hasDispose};
    } else if (obj.isInstanceOf<JsRpcStub>(js)) {
      // It's just a stub. It'll serialize as a single stub, obviously.
      return MakeCallPipeline::SingleStub();
    } else if (obj.isInstanceOf<JsRpcTarget>(js)) {
      // It's an RPC target. It will be serialized as a single stub.
      return MakeCallPipeline::SingleStub();
    } else if (isFunctionForRpc(js, obj)) {
      // It's a plain function. It will be serialized as a single stub.
      return MakeCallPipeline::SingleStub();
    } else if (obj.isInstanceOf<Fetcher>(js)) {
      // It's a plain fetcher. We want to allow pipelining on it, but we also actually need to
      // serialize it, so we can't use `SingleStub()`. Note we set `allowInstanceProperties` to
      // `false` here because the wildcard property of a `Fetcher` is a prototype property, and
      // that's what we want to expose for pipelining.
      auto pipeline = kj::heap<TransientJsRpcTarget>(js, IoContext::current(), obj,
          kj::mv(maybeDispose), kj::mv(stubDisposers), AllowInstanceProperties::NO);

      return MakeCallPipeline::Object{
        .cap = rpc::JsRpcTarget::Client(kj::mv(pipeline)), .hasDispose = hasDispose};
    } else {
      // Not an RPC object. Could be a String or other serializable types that derive from Object.
      // As with primitive types, there is nothing to pipeline on.
      // TODO(soon): What if someone returns e.g. a Map with a disposer on it? Should we honor that
      //   disposer?
      return MakeCallPipeline::NonPipelinable{};
    }
  });
}

// RpcStub are allowed to wrap:
// * RpcTargets
// * Functions
// * Plain objects (only when created explicitly via `new RpcStub`)
//
// This function checks for these and returns:
// * kj::none if it's not a valid type to be wrapped in as tub.
// * The value for allowInstanceProperties if it is.
kj::Maybe<bool> checkStubType(jsg::Lock& js, jsg::JsObject handle) {
  return js.withinHandleScope([&]() -> kj::Maybe<bool> {
    // TODO(perf): We should really cache `prototypeOfObject` somewhere so we don't have to create
    //   an object to get it. (We do this other places in this file, too...)
    auto prototypeOfObject = KJ_ASSERT_NONNULL(js.obj().getPrototype(js).tryCast<jsg::JsObject>());
    auto prototypeOfRpcTarget = js.getPrototypeFor<JsRpcTarget>();
    auto proto = handle.getPrototype(js);
    if (proto == prototypeOfObject) {
      // A regular object. Allow access to instance properties.
      return true;
    } else {
      // Walk the prototype chain looking for RpcTarget.
      //
      // (Note we can't simply use handle.isInstanceOf<JsRpcTarget>() because that doesn't work
      // correctly for proxies. Since RpcTarget is only used as a marker, we don't really need
      // the object to be an instance of it -- we just care if it's in the prototype chain, even
      // if the prototype chain is faked by the Proxy.)
      //
      // TODO(someday): Consider whether `new RpcStub(obj)` should work on arbitrary types. This
      //   could be a useful way to say: "I am explicitly opting into treating this like an
      //   RpcTarget even though I do not have the ability to make its type extend RpcTarget."
      for (;;) {
        if (proto == prototypeOfRpcTarget) {
          // An RpcTarget, don't allow instance properties.
          return false;
        }

        KJ_IF_SOME(protoObj, proto.tryCast<jsg::JsObject>()) {
          proto = protoObj.getPrototype(js);
        } else if (isFunctionForRpc(js, handle)) {
          // This is NOT an RpcTarget, but it IS callable as a function, so treat it as such.
          return true;
        } else {
          // End of prototype chain, and didn't find RpcTarget.
          return kj::none;
        }
      }
    }
  });
}

jsg::Ref<JsRpcStub> JsRpcStub::constructor(jsg::Lock& js, jsg::JsObject object) {
  auto& ioctx = IoContext::current();

  bool allowInstanceProperties = JSG_REQUIRE_NONNULL(checkStubType(js, object), TypeError,
      "RpcStubs can only wrap plain objects, functions, and RpcTarget derivatives.");

  rpc::JsRpcTarget::Client cap = kj::heap<TransientJsRpcTarget>(
      js, ioctx, object, AllowInstanceProperties(allowInstanceProperties), kj::none);

  return js.alloc<JsRpcStub>(ioctx.addObject(kj::heap(kj::mv(cap))), kj::none);
}

bool JsRpcStub::shouldImplicitlyStubify(jsg::Lock& js, jsg::JsObject object) {
  return object.isInstanceOf<JsRpcTarget>(js) || isFunctionForRpc(js, object);
}

void JsRpcTarget::serialize(jsg::Lock& js, jsg::Serializer& serializer) {
  // Serialize by effectively creating a `JsRpcStub` around this object and serializing that.
  // Except we don't actually want to do _exactly_ that, because we do not want to actually create
  // a `JsRpcStub` locally. So do the important parts of `JsRpcStub::constructor()` followed by
  // `JsRpcStub::serialize()`.

  auto& handler = JSG_REQUIRE_NONNULL(serializer.getExternalHandler(), DOMDataCloneError,
      "Remote RPC references can only be serialized for RPC.");
  auto externalHandler = dynamic_cast<RpcSerializerExternalHandler*>(&handler);
  JSG_REQUIRE(externalHandler != nullptr, DOMDataCloneError,
      "Remote RPC references can only be serialized for RPC.");

  // Handle can't possibly be missing during serialization, it's how we got here.
  auto handle = jsg::JsObject(KJ_ASSERT_NONNULL(JSG_THIS.tryGetHandle(js)));
  auto originatingCall = externalHandler->resolveDestinationAndGetSpanParents();

  if (externalHandler->getStubOwnership() == RpcSerializerExternalHandler::DUPLICATE) {
    // This message isn't supposed to take ownership of stubs. What does that mean for an
    // RpcTarget? You might argue that it means we should never call the disposer. But that's not
    // really enough: what if the real owner *does* call the disposer, before our stub is done
    // with it? How do we make sure the RpcTarget stays alive?
    //
    // Things get clearer if we look at a real use case: pure-JS Cap'n Web stubs. We don't see
    // them as stubs (since they are not instances of JsRpcStub). Instead, we see them as
    // RpcTargets. But we need the semantics to come out the same: when passed as a parameter
    // to a native RPC call, we need to duplicate the stub, because the original copy might very
    // well be disposed before we use it.
    //
    // How do we duplicate this non-native stub? Well... proper way to duplicate a pure-JS Cap'n
    // Web stub is, of course, to call its `dup()` method.
    //
    // So how about we just do that? If the target has a `dup()` method, we call it, and we take
    // ownership of the result, instead of taking ownership of the original object.
    auto dup = handle.get(js, "dup");
    KJ_IF_SOME(dupFunc, dup.tryCast<jsg::JsFunction>()) {
      auto replacement = dupFunc.call(js, handle);
      bool replaced = false;

      // We got a duplicate. Is it still an RpcTarget?
      KJ_IF_SOME(replacementObj, replacement.tryCast<jsg::JsObject>()) {
        if (replacementObj.isInstanceOf<JsRpcTarget>(js)) {
          // It is! Let's replace our handle with the duplicate!
          handle = replacementObj;
          replaced = true;
        }
      }

      JSG_REQUIRE(replaced, DOMDataCloneError,
          "Couldn't create a stub for the RcpTarget because it has a dup() method which did not "
          "return another RpcTarget. Either remove the dup() method or make sure it returns an "
          "RpcTarget.");
    } else {
      // If no dup() method was present, then what?
      //
      // The pedantic argument would say: we need to throw an exception. But that would lead to a
      // pretty poor development experience as people would have to mess with adding dup()
      // methods to all their RpcTargets.
      //
      // Another argument might say: we should just use the RpcTarget but never call the disposer
      // since we don't own it. But that would probably be confusing. People would wonder why their
      // disposers are never called.
      //
      // If someone passes an RpcTarget with no dup() method, but which does have a disposer, as
      // the argument to an RPC method, *probably* they just want the disposer to be called when
      // the callee is done with the object. That is, they want us to take ownership after all. If
      // that is *not* what they want, then they can always implement a dup() method to make it
      // clear.
      //
      // So, we will just "take ownership" of the target after all, and call its disposer.
    }
  }

  rpc::JsRpcTarget::Client cap = kj::heap<TransientJsRpcTarget>(
      js, IoContext::current(), handle, AllowInstanceProperties::NO, kj::mv(originatingCall));

  externalHandler->write([cap = kj::mv(cap)](rpc::JsValue::External::Builder builder) mutable {
    builder.initRpcTarget().setCap(kj::mv(cap));
  });
}

void RpcSerializerExternalHandler::serializeFunction(
    jsg::Lock& js, jsg::Serializer& serializer, v8::Local<v8::Function> func) {
  serializer.writeRawUint32(static_cast<uint>(rpc::SerializationTag::JS_RPC_STUB));

  auto handle = jsg::JsObject(func);
  auto originatingCall = resolveDestinationAndGetSpanParents();

  // Similar to JsRpcTarget::serialize(), we may need to dup() the function.
  if (stubOwnership == RpcSerializerExternalHandler::DUPLICATE) {
    auto dup = handle.get(js, "dup");
    KJ_IF_SOME(dupFunc, dup.tryCast<jsg::JsFunction>()) {
      auto replacement = dupFunc.call(js, handle);
      bool replaced = false;

      // We got a duplicate. Is it still a Function?
      KJ_IF_SOME(replacementObj, replacement.tryCast<jsg::JsObject>()) {
        if (isFunctionForRpc(js, replacementObj)) {
          // It is! Let's replace our handle with the duplicate!
          handle = replacementObj;
          replaced = true;
        }
      }

      JSG_REQUIRE(replaced, DOMDataCloneError,
          "Couldn't create a stub for the function because it has a dup() method which did not "
          "return another function. Either remove the dup() method or make sure it returns a "
          "function.");
    }
  }

  rpc::JsRpcTarget::Client cap = kj::heap<TransientJsRpcTarget>(
      js, IoContext::current(), handle, AllowInstanceProperties::YES, kj::mv(originatingCall));
  write([cap = kj::mv(cap)](rpc::JsValue::External::Builder builder) mutable {
    builder.initRpcTarget().setCap(kj::mv(cap));
  });
}

void RpcSerializerExternalHandler::serializeProxy(
    jsg::Lock& js, jsg::Serializer& serializer, v8::Local<v8::Proxy> proxy) {
  auto handle = jsg::JsObject(proxy);
  auto originatingCall = resolveDestinationAndGetSpanParents();

  // Proxies are allowed to present themselves as anything that you could pass to `new RpcStub`.
  //
  // Note there's an intentional quirk here: If the Proxy presents itself as a plain object, we
  // wrap it in a stub, rather than serialize the object. This enables the Proxy to continue
  // intercepting property accesses when they happen, rather than have all the properties accessed
  // and serialized upfront. However, in retrospect, this may haev been a bad choice, as it means a
  // Proxy on a plain object cannot have exactly the same behavior as a plain object would have.
  // Note that apps which explicitly want to prevent a plain object from being serialized over
  // RPC can simply use `new RpcStub(object)` to explicitly wrap it in a stub -- no need to use
  // a Proxy for that.
  auto allowInstanceProperties = JSG_REQUIRE_NONNULL(checkStubType(js, handle), DOMDataCloneError,
      "Proxy could not be serialized because it is not a valid RPC receiver type. The "
      "Proxy must emulate either a plain object or an RpcTarget, as indicated by the "
      "Proxy's prototype chain.");

  // Similar to JsRpcTarget::serialize(), we may need to dup() the proxy.
  if (stubOwnership == RpcSerializerExternalHandler::DUPLICATE) {
    auto dup = handle.get(js, "dup");
    KJ_IF_SOME(dupFunc, dup.tryCast<jsg::JsFunction>()) {
      auto replacement = dupFunc.call(js, handle);
      bool replaced = false;

      // We got a duplicate. Is it still the same type?
      KJ_IF_SOME(replacementObj, replacement.tryCast<jsg::JsObject>()) {
        KJ_IF_SOME(stubType, checkStubType(js, replacementObj)) {
          if (stubType == allowInstanceProperties) {
            // It is! Let's replace our handle with the duplicate!
            handle = replacementObj;
            replaced = true;
          }
        }
      }

      JSG_REQUIRE(replaced, DOMDataCloneError,
          "Couldn't create a stub for the Proxy because it has a dup() method which did not "
          "return the same underlying type (RpcTarget or Function) as the Proxy itself represents. "
          "Either remove the dup() method or make sure it returns an RpcTarget.");
    }
  }

  // Great, we've concluded we can indeed point a stub at this proxy.
  serializer.writeRawUint32(static_cast<uint>(rpc::SerializationTag::JS_RPC_STUB));

  rpc::JsRpcTarget::Client cap = kj::heap<TransientJsRpcTarget>(js, IoContext::current(), handle,
      AllowInstanceProperties(allowInstanceProperties), kj::mv(originatingCall));
  write([cap = kj::mv(cap)](rpc::JsValue::External::Builder builder) mutable {
    builder.initRpcTarget().setCap(kj::mv(cap));
  });
}

bool RpcSerializerExternalHandler::trySerializeClassInstance(
    jsg::Lock& js, jsg::Serializer& serializer, v8::Local<v8::Object> object) {
  // TypeScript-implemented streams are recognized by the implementation's private brand.
  // tryUnwrapTs answers kj::none whenever the typescript_implemented_streams flag is off (the
  // brand-check export does not exist then), so legacy isolates are unaffected. The serialized
  // form is written with the same tag and wire protocol as the legacy JSG-wrapped streams, so
  // the peer needs no knowledge of which implementation the sender runs.
  KJ_IF_SOME(stream, JsReadableStream::tryUnwrapTs(js, object)) {
    serializer.writeRawUint32(static_cast<uint>(rpc::SerializationTag::READABLE_STREAM));
    stream.serialize(js, serializer);
    return true;
  }
  KJ_IF_SOME(stream, JsWritableStream::tryUnwrapTs(js, object)) {
    serializer.writeRawUint32(static_cast<uint>(rpc::SerializationTag::WRITABLE_STREAM));
    stream.serialize(js, serializer);
    return true;
  }
  return false;
}

static void markJsRpcExceptionAsDelivered(IoContext& ioctx, kj::Exception& exception) {
  markExceptionAsDelivered(exception);
  if (ioctx.getActor() != kj::none && !jsg::isActorPredecessorRejection(exception)) {
    exception.releaseDetail(jsg::REQUEST_NOT_DELIVERED_TO_ACTOR_DETAIL_ID);
    exception.setDetail(jsg::REQUEST_DELIVERED_TO_ACTOR_DETAIL_ID, kj::heapArray<kj::byte>(0));
  }
}

namespace {

// The name of the method a call invokes directly on its target. None for a property get or a call
// through a nested path, which could run user code to resolve.
kj::Maybe<kj::StringPtr> directMethodName(rpc::JsRpcTarget::CallParams::Reader params) {
  if (!params.getOperation().isCallWithArgs()) return kj::none;
  switch (params.which()) {
    case rpc::JsRpcTarget::CallParams::METHOD_NAME:
      return params.getMethodName();
    case rpc::JsRpcTarget::CallParams::METHOD_PATH: {
      auto path = params.getMethodPath();
      if (path.size() != 1) return kj::none;
      return path[0];
    }
    default:
      return kj::none;
  }
}

struct OwnProperty {
  // None for an accessor, whose value only a user getter can produce.
  kj::Maybe<jsg::JsValue> dataValue;
};

// Reads an own property from its descriptor, so a getter is never called. `object` must not be a
// Proxy, whose descriptor trap is user code.
kj::Maybe<OwnProperty> getOwnPropertyWithoutUserCode(
    jsg::Lock& js, jsg::JsObject object, v8::Local<v8::String> key) {
  auto context = js.v8Context();
  v8::Local<v8::Object> handle = object;
  auto descriptor = jsg::check(handle->GetOwnPropertyDescriptor(context, key));
  if (!descriptor->IsObject()) return kj::none;
  // A data descriptor has an own `value`; reading it cannot reach a user getter.
  auto d = descriptor.As<v8::Object>();
  v8::Local<v8::String> valueKey = js.strIntern("value"_kj);
  if (!jsg::check(d->HasOwnProperty(context, valueKey))) return OwnProperty{};
  return OwnProperty{.dataValue = jsg::JsValue(jsg::check(d->Get(context, valueKey)))};
}

// Finds the function tryGetProperty() would call for `key`, without running user code. None if
// finding it could run user code, such as a Proxy or an accessor on the prototype chain, or if
// tryGetProperty() would reject it.
kj::Maybe<jsg::JsObject> findMethodWithoutUserCode(
    jsg::Lock& js, jsg::JsObject target, bool allowInstanceProperties, v8::Local<v8::String> key) {
  auto prototypeOfObject = KJ_ASSERT_NONNULL(js.obj().getPrototype(js).tryCast<jsg::JsObject>());

  // For a class instance, tryGetProperty() also reads `Object.prototype[name]`, so an accessor
  // there would run user code even when the method itself is found safely. It also rejects a
  // method that is the same value as `Object.prototype[name]`.
  kj::Maybe<jsg::JsValue> objectPrototypeValue;
  if (!allowInstanceProperties) {
    KJ_IF_SOME(property, getOwnPropertyWithoutUserCode(js, prototypeOfObject, key)) {
      objectPrototypeValue = KJ_UNWRAP_OR_RETURN(property.dataValue, kj::none);
    }
  }

  jsg::JsValue current = target;
  for (bool own = true;; own = false) {
    auto object = KJ_UNWRAP_OR_RETURN(current.tryCast<jsg::JsObject>(), kj::none);
    if (current.isProxy() || current == prototypeOfObject) return kj::none;
    KJ_IF_SOME(property, getOwnPropertyWithoutUserCode(js, object, key)) {
      // tryGetProperty() rejects own properties of a class instance.
      if (own && !allowInstanceProperties) return kj::none;
      auto value = KJ_UNWRAP_OR_RETURN(property.dataValue, kj::none);
      if (!value.isFunction() || objectPrototypeValue == value) return kj::none;
      return value.tryCast<jsg::JsObject>();
    }
    // tryGetProperty() accepts only own properties of a plain object.
    if (allowInstanceProperties) return kj::none;
    current = object.getPrototype(js);
  }
}

}  // namespace

// JsRpcTarget implementation specific to entrypoints. This is used to deliver the first, top-level
// call of an RPC session.
class EntrypointJsRpcTarget final: public JsRpcTargetBase {
 public:
  EntrypointJsRpcTarget(IoContext& ioCtx,
      kj::Own<RequestObserver> metrics,
      kj::Maybe<kj::StringPtr> entrypointName,
      kj::Maybe<Worker::VersionInfo> versionInfo,
      Frankenvalue props,
      kj::Maybe<kj::String> wrapperModule,
      kj::Maybe<kj::Rc<BaseTracer>> tracer,
      IoContext::IncomingRequest& incomingRequest,
      bool isDynamicDispatch,
      kj::Maybe<kj::Rc<JsRpcSessionCustomEvent::RemoteCaller>> remoteCaller)
      : JsRpcTargetBase(ioCtx, CantOutliveIncomingRequest()),
        ioCtx(ioCtx),
        metrics(kj::mv(metrics)),
        // Most of the time we don't really have to clone this but it's hard to fully prove, so
        // let's be safe.
        entrypointName(entrypointName.map([](kj::StringPtr s) { return kj::str(s); })),
        versionInfo(kj::mv(versionInfo)),
        props(kj::mv(props)),
        wrapperModule(kj::mv(wrapperModule)),
        tracer(kj::mv(tracer)),
        incomingRequest(incomingRequest),
        isDynamicDispatch(isDynamicDispatch),
        remoteCaller(kj::mv(remoteCaller)) {}

  // Override call() to emit the Return event when the top-level RPC call completes, and to note
  // whether it completed.
  // The Return event marks when the handler returned a value, NOT when all data has been streamed
  // or all capabilities released.
  kj::Promise<void> call(CallContext callContext) override {
    if (callContext.getParams().getOnResultWithoutPipeline()) {
      // Not the top-level call, but a call on its result.
      co_return co_await JsRpcTargetBase::call(kj::mv(callContext));
    }
    topLevelCallStarted = true;
    auto weakThis = addWeakToThis();
    KJ_TRY {
      co_await JsRpcTargetBase::call(kj::mv(callContext));
    }
    KJ_CATCH(exception) {
      auto& self = KJ_REQUIRE_NONNULL(weakThis.tryGet(), "RPC target destroyed before exception");
      self.noteTopLevelCallCompleted();
      markJsRpcExceptionAsDelivered(self.ioCtx, exception);
      kj::throwException(kj::mv(exception));
    }
    auto& self = KJ_REQUIRE_NONNULL(weakThis.tryGet(), "RPC target destroyed before return");
    self.noteTopLevelCallCompleted();
    KJ_IF_SOME(t, self.tracer) {
      t->setReturn(self.ioCtx.now());
    }
  }

  // Whether the session's top-level call was canceled before it completed, for example because the
  // caller disposed its promise. (If the caller goes away before the call completes, the session's
  // event is torn down rather than completing, so nothing asks.)
  bool wasTopLevelCallCanceled() const {
    return topLevelCallStarted && !topLevelCallCompleted;
  }

  TargetInfo getTargetInfo(Worker::Lock& lock, IoContext& ioCtx) override {
    jsg::Lock& js = lock;

    auto handler = KJ_REQUIRE_NONNULL(lock.getExportedHandler(entrypointName, kj::mv(versionInfo),
                                          kj::mv(props), ioCtx.getActor(), isDynamicDispatch),
        "Failed to get handler to worker.");

    if (handler->missingSuperclass && wrapperModule == kj::none) {
      // JS RPC is not enabled on the server side, we cannot call any methods.
      JSG_REQUIRE(FeatureFlags::get(js).getJsRpc(), TypeError,
          "The receiving Durable Object does not support RPC, because its class was not declared "
          "with `extends DurableObject`. In order to enable RPC, make sure your class "
          "extends the special class `DurableObject`, which can be imported from the module "
          "\"cloudflare:workers\".");
    }

    auto target = jsg::JsObject(handler->self.getHandle(lock));

    KJ_IF_SOME(moduleName, wrapperModule) {
      // We've been asked to apply a wrapper module to the handler. This is a builtin module whose
      // default export is a class. The class is constructed with the constructor arguments being
      // the ctx and env objects and the original DO instance.

      // This mechanism probably won't work very well on anything other than Durable Objects, so
      // block such usage for now. We could reconsider this if we have a use case in the future.
      auto& actor = JSG_REQUIRE_NONNULL(
          ioCtx.getActor(), Error, "Wrapper modules can only be applied to Durable Objects.");

      auto module = JSG_REQUIRE_NONNULL(
          js.resolveInternalModule(moduleName), Error, "Unknown internal module: ", moduleName);
      v8::Local<v8::Value> defaultExport = module.get(js, "default"_kj);
      JSG_REQUIRE(defaultExport->IsFunction(), TypeError,
          "Internal module's default export is not a function.");
      auto func = defaultExport.As<v8::Function>();

      v8::Local<v8::Value> args[3] = {actor.getCtx(js), actor.getEnv(js), target};
      auto jsContext = js.v8Context();
      v8::Local<v8::Value> result = jsg::check(func->NewInstance(jsContext, 3, args));
      JSG_REQUIRE(result->IsObject(), TypeError,
          "Internal module wrapper function did not return an object.");
      target = jsg::JsObject(result.As<v8::Object>());
    }

    // clang-format off
    TargetInfo targetInfo{
      .target = target,
      .envCtx = handler->ctx.map([&](exportedhandler::ExecutionContext& execCtx) -> EnvCtx {
        return {
          .env = handler->env.getHandle(js),
          .ctx = execCtx.getHandle(js),
        };
      })
    };
    // clang-format on

    // `targetInfo.envCtx` is present when we're invoking a freestanding function, and therefore
    // `env` and `ctx` need to be passed as parameters. In that case, we our method lookup
    // should obviously permit instance properties, since we expect the export is a plain object.
    // Otherwise, though, the export is a class. In that case, we have set the rule that we will
    // only allow class properties (aka prototype properties) to be accessed, to avoid
    // programmers shooting themselves in the foot by forgetting to make their members private.
    targetInfo.allowInstanceProperties = targetInfo.envCtx != kj::none;

    return targetInfo;
  }

 private:
  IoContext& ioCtx;

  // The session's own observer. IoContext::getMetrics() may refer to a different request to the
  // same actor.
  kj::Own<RequestObserver> metrics;

  // The protocol permits one top-level call per session, but this target does not enforce that.
  // The observer can claim only once, so a rejection is kept to fail any later top-level call too.
  // `claimedRetryable` records whether the claim was made for a retryable method.
  kj::Maybe<IsRetryableHandler> claimedRetryable;
  kj::Maybe<kj::Exception> retryClaimRejection;

  kj::Maybe<kj::String> entrypointName;
  kj::Maybe<Worker::VersionInfo> versionInfo;
  Frankenvalue props;
  kj::Maybe<kj::String> wrapperModule;
  // The session's own tracer and incoming request. IoContext::getWorkerTracer() and
  // IoContext::getInvocationSpanContext() may refer to a different request to the same actor. The
  // incoming request outlives this target (see CantOutliveIncomingRequest).
  kj::Maybe<kj::Rc<BaseTracer>> tracer;
  IoContext::IncomingRequest& incomingRequest;
  bool isDynamicDispatch;
  kj::Maybe<kj::Rc<JsRpcSessionCustomEvent::RemoteCaller>> remoteCaller;
  bool topLevelCallStarted = false;
  bool topLevelCallCompleted = false;

  void noteTopLevelCallCompleted() {
    topLevelCallCompleted = true;
    KJ_IF_SOME(caller, remoteCaller) {
      caller->topLevelCallCompleted = true;
    }
  }

  bool isReservedName(kj::StringPtr name) override {
    if (  // "fetch" and "connect" are treated specially on entrypoints.
        name == "fetch" || name == "connect" ||

        // These methods are reserved by the Durable Objects implementation.
        // TODO(someday): Should they be reserved only for Durable Objects, not WorkerEntrypoint?
        name == "alarm" || name == "webSocketMessage" || name == "webSocketClose" ||
        name == "webSocketError" ||

        // dup() is reserved to duplicate the stub itself, pointing to the same object.
        name == "dup" ||

        // All JS classes define a method `constructor` on the prototype, but we don't actually
        // want this to be callable over RPC!
        name == "constructor") {
      return true;
    }
    return false;
  }

  kj::LiteralStringConst getTargetKind() override {
    return "entrypoint"_kjc;
  }

  kj::Maybe<TraceContextParent&> tryGetOriginatingCall() override {
    return kj::none;
  }

  void maybeSetJsRpcInfo(IoContext& ctx, const kj::ConstString& methodNameForTrace) override {
    KJ_IF_SOME(t, tracer) {
      // callImpl() runs without a user span in its async context, so the current request's
      // context would use its root user span. Do the same for this session's request.
      auto userSpan = incomingRequest.getRootUserTraceSpan();
      t->setJsRpcInfo(incomingRequest.getInvocationSpanContextForUserSpan(userSpan), ctx.now(),
          methodNameForTrace);
    }
  }

  void maybeClaimRetryToken(jsg::Lock& js,
      const TargetInfo& targetInfo,
      rpc::JsRpcTarget::CallParams::Reader params) override {
    KJ_IF_SOME(e, retryClaimRejection) {
      kj::throwException(e.clone());
    }
    KJ_IF_SOME(claim, claimedRetryable) {
      // A retryable claim may have admitted a duplicate, so it does not cover a later call to a
      // method that is not retryable.
      JSG_REQUIRE(claim == IsRetryableHandler::NO ||
              isRetryableMethod(js, targetInfo, params) == IsRetryableHandler::YES,
          Error,
          "After calling a method marked with retryable(), a Durable Object RPC session can only "
          "call methods marked with retryable().");
      return;
    }
    auto retryable = isRetryableMethod(js, targetInfo, params);
    claimedRetryable = retryable;
    KJ_IF_SOME(e,
        kj::runCatchingExceptions([&]() { metrics->claimRetryTokenBeforeUserCode(retryable); })) {
      auto rejection = disconnectRetryClaimRejection(kj::mv(e));
      retryClaimRejection = rejection.clone();
      kj::throwException(kj::mv(rejection));
    }
  }

  // YES if the call invokes a method marked with retryable(). This runs before the claim, so it
  // must run no user code.
  IsRetryableHandler isRetryableMethod(
      jsg::Lock& js, const TargetInfo& targetInfo, rpc::JsRpcTarget::CallParams::Reader params) {
    auto name = KJ_UNWRAP_OR(directMethodName(params), return IsRetryableHandler::NO);
    if (isReservedName(name)) return IsRetryableHandler::NO;
    auto method = KJ_UNWRAP_OR(findMethodWithoutUserCode(js, targetInfo.target,
                                   targetInfo.allowInstanceProperties, js.strIntern(name)),
        return IsRetryableHandler::NO);
    return IsRetryableHandler(method.hasPrivate(js, RETRYABLE_METHOD_PRIVATE_KEY));
  }
};

kj::Exception disconnectRetryClaimRejection(kj::Exception e) {
  KJ_IF_SOME(detail, e.getDetail(jsg::ACTOR_RETRY_CLAIM_REJECTED_DETAIL_ID)) {
    auto disconnect = KJ_EXCEPTION(DISCONNECTED, "retry claim rejected");
    disconnect.setDetail(jsg::ACTOR_RETRY_CLAIM_REJECTED_DETAIL_ID, kj::heapArray(detail));
    return disconnect;
  }
  return e;
}

kj::Promise<WorkerInterface::CustomEvent::Result> JsRpcSessionCustomEvent::run(
    kj::Own<IoContext::IncomingRequest> incomingRequest,
    kj::Maybe<kj::StringPtr> entrypointName,
    kj::Maybe<Worker::VersionInfo> versionInfo,
    Frankenvalue props,
    kj::TaskSet& waitUntilTasks,
    bool isDynamicDispatch) {
  IoContext& ioctx = incomingRequest->getContext();

  KJ_IF_SOME(caller, remoteCaller) {
    caller->waitUntilTasks = waitUntilTasks;
  }

  incomingRequest->delivered("jsrpc"_kj);

  KJ_DEFER({
    // waitUntil() should allow extending execution on the server side even when the client
    // disconnects.
    incomingRequest->drain(waitUntilTasks, kj::mv(incomingRequest));
  });

  // No server-side user span: the jsrpc-typed onset already represents the session. The internal
  // span is still emitted for the legacy buffered tail.
  auto jsRpcSessionInternalSpan = ioctx.makeTraceSpan("jsRpcSession"_kjc);

  EntrypointJsRpcTarget target(ioctx, kj::addRef(incomingRequest->getMetrics()), entrypointName,
      kj::mv(versionInfo), kj::mv(props), kj::mv(wrapperModule),
      incomingRequest->getWorkerTracer().clone(), *incomingRequest, isDynamicDispatch,
      remoteCaller.map([](kj::Rc<RemoteCaller>& caller) { return caller.addRef(); }));
  capnp::RevocableServer<rpc::JsRpcTarget> revocableTarget(target);

  KJ_DEFER({
    // If run() is canceled while a call is still in flight, then when the `RevocableServer` is
    // destroyed, the in-flight request will be canceled with a not-very-friendly error message.
    // If the cancellation occurred because the Actor or IoContext was aborted, we'd rather
    // propagate the abort error. So check for one, and revoke with that if present.
    KJ_IF_SOME(r, incomingRequest->getContext().getAbortReason()) {
      markJsRpcExceptionAsDelivered(ioctx, r);
      revocableTarget.revoke(kj::mv(r));
    } else {
      // silence bogus clang warning about dangling else
    }
  });

  try {
    auto [donePromise, doneFulfiller] = kj::newPromiseAndFulfiller<void>();

    auto cap = capnp::membrane(
        revocableTarget.getClient(), kj::refcounted<CompletionMembrane>(kj::mv(doneFulfiller)));
    setCap(kj::mv(cap), SentAs::SETTLED);

    // `donePromise` resolves once there are no longer any capabilities pointing between the client
    // and server as part of this session.
    auto ended = donePromise.exclusiveJoin(ioctx.onAbort());
    KJ_IF_SOME(caller, remoteCaller) {
      // A remote caller that drops `session` is gone, along with any capabilities it still held.
      ended = ended.exclusiveJoin(caller->done.whenSignaled());
    }
    co_await ended;

    // Like a fetch handler whose client went away, a session that ended before its top-level call
    // completed reports a canceled outcome.
    co_return WorkerInterface::CustomEvent::Result{
      .outcome = target.wasTopLevelCallCanceled() ? EventOutcome::CANCELED : EventOutcome::OK};
  } catch (...) {
    // Make sure the top-level capability is revoked with the same exception that `run()` is
    // throwing, rather than some generic revocation exception.
    auto e = kj::getCaughtExceptionAsKj();
    markJsRpcExceptionAsDelivered(ioctx, e);
    // These are exceptions for a top-level jsRpc call and will cause the jsRpc customEvent to have
    // an exception outcome – log the exception to avoid reporting an exception outcome without the
    // actual exception.
    KJ_IF_SOME(exc, kj::runCatchingExceptions([&]() {
      ioctx.logUncaughtExceptionAsync(
          UncaughtExceptionSource::ASYNC_TASK, e.clone(), *incomingRequest);
    })) {
      KJ_LOG(ERROR, "logUncaughtExceptionAsync() threw an exception?", exc);
    }
    revocableTarget.revoke(e.clone());
    kj::throwException(kj::mv(e));
  }
}

kj::Promise<WorkerInterface::CustomEvent::Result> JsRpcSessionCustomEvent::sendRpc(
    capnp::HttpOverCapnpFactory& httpOverCapnpFactory,
    capnp::ByteStreamFactory& byteStreamFactory,
    FrankenvalueHandler& frankenvalueHandler,
    rpc::EventDispatcher::Client dispatcher) {
  // We arrange to revoke all capabilities in this session as soon as `sendRpc()` completes or is
  // canceled. Normally, the server side doesn't return if any capabilities still exist, so this
  // only makes a difference in the case that some sort of an error occurred. We don't strictly
  // have to revoke the capabilities as they are probably already broken anyway, but revoking them
  // helps to ensure that the underlying transport isn't "held open" waiting for the JS garbage
  // collector to actually collect the JsRpcStub objects.
  auto revokePaf = kj::newPromiseAndFulfiller<void>();

  KJ_DEFER({
    if (revokePaf.fulfiller->isWaiting()) {
      revokePaf.fulfiller->reject(KJ_EXCEPTION(DISCONNECTED, "JS-RPC session canceled"));
    }
  });

  auto req = dispatcher.jsRpcSessionRequest();
  auto sent = req.send();

  rpc::JsRpcTarget::Client cap = sent.getTopLevel();

  cap = capnp::membrane(kj::mv(cap), kj::refcounted<RevokerMembrane>(kj::mv(revokePaf.promise)));

  // When no more capabilities exist on the connection, we want to proactively cancel the RPC.
  // This is needed in particular for the case where the client is dropped without making any calls
  // at all, e.g. because serializing the arguments failed. Unfortunately, simply dropping the
  // capability obtained through `sent.getTopLevel()` above will not be detected by the server,
  // because this is a pipeline capability on a call that is still running. So, if we don't
  // actually cancel the connection client-side, the server will hang open waiting for the initial
  // top-level call to arrive, and the event will appear never to complete at our end.
  //
  // TODO(cleanup): It feels like there's something wrong with the design here. Can we make this
  //   less ugly?
  auto completionPaf = kj::newPromiseAndFulfiller<void>();
  cap = capnp::membrane(
      kj::mv(cap), kj::refcounted<CompletionMembrane>(kj::mv(completionPaf.fulfiller)));

  setCap(kj::mv(cap), SentAs::PROMISE);

  auto session = sent.getSession();

  // We don't need to await the call itself as `session.whenResolved()` will already propagate any
  // errors from it. So we can drop the call promise now.
  //
  // Note that it would NOT work to use `req.sendForPipeline()` above, since pipelined capabilities
  // cannot resolve until the call returns, but `sendForPipeline()` explicitly inhibits the return
  // message.
  { auto drop = kj::mv(sent); }

  try {
    // Wait for `session` to resolve to a null capability.
    //
    // Note that this works even if the server is using the "old approach" where it doesn't return
    // a `session` at all, because in that case the return itself represents the end of the
    // session, and the response contains a null pointer for `session`, so this does the expected
    // thing: resolves `session` to null.
    co_await session.whenResolved().exclusiveJoin(kj::mv(completionPaf.promise));
  } catch (...) {
    auto e = kj::getCaughtExceptionAsKj();
    if (revokePaf.fulfiller->isWaiting()) {
      revokePaf.fulfiller->reject(e.clone());
    }
    kj::throwException(kj::mv(e));
  }

  co_return WorkerInterface::CustomEvent::Result{.outcome = EventOutcome::OK};
}

namespace {

// Returns the `session` capability of a session received over RPC, whose event is `event`. It
// resolves to a null capability when the event is complete. The caller drops it when it is done
// with the session, or when it is canceled itself.
//
// If the top-level call has not completed by then, `event` is canceled, thus canceling the
// session. If it has, the event is told to end and left to finish: the call ran to its end, so
// the session did not fail. A caller that is done drops `topLevel` along with `session`, and
// the event ends by itself once `topLevel` is gone, but the two drops can arrive in either order,
// and at once if the connection closes. Whether the call completed does not depend on that order.
//
// Only the top-level call counts, because a session's outcome is that of its top-level call (see
// run()). A call on a stub that the session returned, or a stream that it is still pumping, is
// abandoned when the caller drops `session`, as it is when the caller drops the stub or the
// stream, and the session ends as its top-level call did.
//
// The event finishes in the task set that run() was given, where the worker's requests finish
// what they have left when their client goes away. It is destroyed with that task set at the
// latest, and so before anything that the worker depends on.
rpc::JsRpcSession::Client sessionThatEndsAfterCall(
    kj::Promise<void> event, kj::Rc<JsRpcSessionCustomEvent::RemoteCaller> caller) {
  auto forked = event.fork();
  return forked.addBranch().then([]() {
    return rpc::JsRpcSession::Client(nullptr);
  }).attach(kj::defer([forked = kj::mv(forked), caller = kj::mv(caller)]() mutable {
    if (caller->topLevelCallCompleted) {
      caller->done.signal();
      KJ_IF_SOME(tasks, caller->waitUntilTasks) {
        // Whatever ran the event reports its failure. There is no caller left to tell.
        tasks.add(forked.addBranch().catch_([](kj::Exception&&) {}));
      }
    }
  }));
}

}  // namespace

kj::Promise<void> JsRpcSessionCustomEvent::receiveRpc(JsRpcSessionContext context,
    WorkerInterface& worker,
    kj::Own<void> ownWorker,
    kj::Maybe<kj::String> wrapperModule) {
  // Client wants to start a JS RPC session, we'll dispatch to the WorkerEntrypoint
  // here and read the capability off the event itself.
  kj::Maybe<kj::Rc<RemoteCaller>> caller;
  if (util::Autogate::isEnabled(util::AutogateKey::JSRPC_SESSION_ENDS_AFTER_CALL)) {
    caller = kj::rc<RemoteCaller>();
  }
  auto customEvent =
      kj::refcounted<api::JsRpcSessionCustomEvent>(WORKER_RPC_EVENT_TYPE, kj::mv(wrapperModule),
          caller.map([](kj::Rc<RemoteCaller>& value) { return value.addRef(); }));

  auto promise = worker.customEvent(kj::addRef(*customEvent));

  // If `worker` forwards the session to an RPC peer, this is the peer's capability itself, so
  // the caller's calls are forwarded as they arrive rather than a few turns of the event loop
  // later.
  auto cap = customEvent->getCap();

  if (customEvent->capSentAs == SentAs::PROMISE &&
      util::Autogate::isEnabled(util::AutogateKey::JSRPC_SETTLED_TOP_LEVEL)) {
    // To the RPC system `cap` is a promise: either the event has not started, or `worker`
    // forwarded the session and `cap` is pipelined on the peer's jsRpcSession() call, which has
    // not returned. The caller never waits for it and makes its one call through it either way,
    // so being told what it resolved to gains the caller nothing. The wrapper passes each call
    // on as it is made.
    cap = settledCapability(kj::mv(cap));
  }

  auto results = context.getResults(capnp::MessageSize{4, 2});
  results.setTopLevel(kj::mv(cap));

  KJ_IF_SOME(c, caller) {
    // The event owns the worker that it runs on. Once the event is gone, nothing says that the
    // worker's task set still exists, and there is nothing left to finish there. `eventGone` runs
    // when the event's promise is destroyed: as soon as the event has completed or failed, or
    // when it is canceled. It makes `caller` forget the task set, and only then is the worker
    // released.
    auto eventGone = kj::defer([ownWorker = kj::mv(ownWorker), caller = c.addRef()]() mutable {
      caller->waitUntilTasks = kj::none;
    });
    auto event = promise.then([eventGone = kj::mv(eventGone)](auto outcome) {});
    results.setSession(sessionThatEndsAfterCall(kj::mv(event), kj::mv(c)));
  } else {
    // Set the returned session capability to resolve to a null capability when the event is
    // complete. This also neatly arranges that if the session is dropped early, the
    // `customEvent()` promise is canceled, thus canceling the session.
    results.setSession(promise.then([ownWorker = kj::mv(ownWorker)](auto outcome) {
      return rpc::JsRpcSession::Client(nullptr);
    }));
  }

  return kj::READY_NOW;
}

};  // namespace workerd::api
