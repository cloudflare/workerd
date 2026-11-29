// Copyright (c) 2017-2023 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#pragma once
// Classes for calling a remote Worker/Durable Object's methods from the stub over RPC.
// This file contains the generic stub object (JsRpcStub), as well as classes for sending and
// delivering the RPC event.
//
// `JsRpcStub` specifically represents a capability that was introduced as part of some
// broader RPC session. `Fetcher`, on the other hand, also supports RPC methods, where each method
// call begins a new session (by dispatching a `jsRpcSession` custom event). Service bindings and
// Durable Object stubs both extend from `Fetcher`, and so allow such calls.
//
// See worker-interface.capnp for the underlying protocol.

#include <workerd/util/autogate.h>
#include <workerd/api/actor-call-retry.h>
#include <workerd/api/js-readable-stream.h>
#include <workerd/api/js-writable-stream.h>
#include <workerd/io/io-context.h>
#include <workerd/io/trace.h>
#include <workerd/io/worker-interface.capnp.h>
#include <workerd/jsg/jsg.h>
#include <workerd/jsg/ser.h>

#include <capnp/message.h>

namespace workerd::api {

// The 32MB limit is based on the fact that Cap'n Proto's default total message size limit is 64MB,
// and we want to stay clear of that.
// Additionally, considering total memory of the isolate is limited to 128MB a significantly larger
// memory might cause unwarrented condemnations and terminations.
// Applications which need to move large amounts of data should split the data into several smaller
// chunks transmitted through separate calls.
constexpr size_t MAX_JS_RPC_MESSAGE_SIZE = 1u << 25;

// ExternalHandler used when serializing RPC messages. Serialization functions with which to
// handle RPC specially should use this.
class RpcSerializerExternalHandler final: public jsg::Serializer::ExternalHandler {
 public:
  enum StubOwnership { TRANSFER, DUPLICATE };

  // Whether the serialized value could be sent again unchanged. Serialization functions mark a
  // value INELIGIBLE when it is consumed by the first send but leaves no external entry, such as a
  // terminal AbortSignal. Externals are classified separately by JsRpcCallPlan from the built
  // external table.
  enum class Replayability {
    REPLAYABLE,
    INELIGIBLE,
  };

  using GetExternalPusher = kj::Function<rpc::JsValue::ExternalPusher::Client()>;
  using ResolveDestinationAndGetSpanParents = kj::Function<kj::Maybe<TraceContextParent>()>;

  RpcSerializerExternalHandler(StubOwnership stubOwnership,
      rpc::JsValue::ExternalPusher::Client externalPusher,
      kj::Maybe<TraceContextParent> originatingCall)
      : stubOwnership(stubOwnership),
        getExternalPusherFunc(
            [externalPusher = kj::mv(externalPusher)]() mutable { return externalPusher; }),
        resolveDestinationAndGetSpanParentsFunc([originatingCall =
                                                        kj::mv(originatingCall)]() mutable {
          return originatingCall.map([](TraceContextParent& parent) { return parent.addRef(); });
        }) {}

  RpcSerializerExternalHandler(StubOwnership stubOwnership,
      GetExternalPusher getExternalPusher,
      ResolveDestinationAndGetSpanParents resolveDestinationAndGetSpanParents)
      : stubOwnership(stubOwnership),
        getExternalPusherFunc(kj::mv(getExternalPusher)),
        resolveDestinationAndGetSpanParentsFunc(kj::mv(resolveDestinationAndGetSpanParents)) {}

  inline StubOwnership getStubOwnership() {
    return stubOwnership;
  }

  using BuilderCallback = kj::Function<void(rpc::JsValue::External::Builder)>;

  // Returns the ExternalPusher for the remote side.
  rpc::JsValue::ExternalPusher::Client getExternalPusher() {
    return getExternalPusherFunc();
  }

  // Add an external. The value is a callback which will be invoked later to fill in the
  // JsValue::External in the Cap'n Proto structure. The external array cannot be allocated until
  // the number of externals are known, which is only after all calls to `add()` have completed,
  // hence the need for a callback.
  void write(BuilderCallback callback) {
    externals.add(kj::mv(callback));
  }

  // Build the final list.
  capnp::Orphan<capnp::List<rpc::JsValue::External>> build(capnp::Orphanage orphanage);

  size_t size() {
    return externals.size();
  }

  kj::Maybe<TraceContextParent> resolveDestinationAndGetSpanParents() {
    return resolveDestinationAndGetSpanParentsFunc();
  }

  void markReplayIneligible() {
    replayability = Replayability::INELIGIBLE;
  }

  Replayability getReplayability() {
    return replayability;
  }

  // Add an object that will be released once the serialized value is no longer needed to handle
  // pipelined calls (i.e. when we are serializing a return value). In particular, for each stub
  // that we found while serializing, we need to make sure its disposer is run later, so the
  // Own<void>'s destructor runs said disposer.
  //
  // NOTE: These are called "stub disposers" because they are most commonly used to dispose stubs
  //   that were part of the serialized value, but other kinds of serialized objects could use
  //   this as well.
  void addStubDisposer(kj::Own<void> disposer) {
    stubDisposers.add(kj::mv(disposer));
  }

  // Get the list of disposers to be attached to the pipeline
  kj::Vector<kj::Own<void>> releaseStubDisposers() {
    return kj::mv(stubDisposers);
  }

  // Returns a capability to write into an external whose channel token isn't available yet. When
  // `token` resolves, the token is pushed to the recipient's ExternalPusher and the capability
  // resolves to the result. If `token` rejects, for example because the channel's owner refused
  // to let the channel be transferred, the capability breaks with the same error, so the
  // recipient sees the owner's error rather than a generic one. The capability owns the push, so
  // it continues for as long as the recipient holds the capability, even if the sending request
  // ends first. The push is also tracked as a pending external, see releasePendingExternals().
  rpc::JsValue::ExternalPusher::DelayedChannelToken::Client pushDelayedChannelToken(
      kj::Promise<kj::Array<byte>> token);

  // Each promise resolves once an external that is completed after the message is sent, such as a
  // delayed channel token, has been delivered, and rejects with the reason it could not be. The
  // caller must keep them running until they settle, and should report their failure to whoever
  // sent the value, because the recipient can't use the external. Dropping them cancels the
  // deliveries.
  kj::Array<kj::Promise<void>> releasePendingExternals() {
    return pendingExternals.releaseAsArray();
  }

  // We serialize functions by turning them into RPC stubs.
  void serializeFunction(
      jsg::Lock& js, jsg::Serializer& serializer, v8::Local<v8::Function> func) override;

  // We can serialize a Proxy if it happens to wrap RpcTarget.
  void serializeProxy(
      jsg::Lock& js, jsg::Serializer& serializer, v8::Local<v8::Proxy> proxy) override;

  // TypeScript-implemented ReadableStream/WritableStream instances (present when the
  // typescript_implemented_streams compat flag is enabled) are plain JS class instances with
  // no JSG wrapper, so the serializer cannot route them to the stream serialization functions
  // the way it routes the legacy JSG-wrapped streams; instead they are recognized here by
  // brand check and transferred through the same wire protocol.
  bool trySerializeClassInstance(
      jsg::Lock& js, jsg::Serializer& serializer, v8::Local<v8::Object> object) override;

 private:
  StubOwnership stubOwnership;
  GetExternalPusher getExternalPusherFunc;
  ResolveDestinationAndGetSpanParents resolveDestinationAndGetSpanParentsFunc;

  kj::Vector<BuilderCallback> externals;
  kj::Vector<kj::Own<void>> stubDisposers;
  kj::Vector<kj::Promise<void>> pendingExternals;
  Replayability replayability = Replayability::REPLAYABLE;
};

// Owns one serialized call independently of any destination request and can copy it into attempts.
// `message` holds the method path, operation, and external metadata; the V8-serialized argument
// bytes are kept separately so the buffer released by the serializer is never copied into the
// metadata message.
class JsRpcCallPlan {
 public:
  static constexpr uint METADATA_SEGMENT_WORDS = 64;

  JsRpcCallPlan(kj::Own<capnp::MallocMessageBuilder> message,
      kj::Array<const byte> serializedData,
      size_t serializedDataCapacity,
      RpcSerializerExternalHandler::Replayability serializerReplayability);

  // True only for property reads and method calls whose arguments are absent or contain no
  // externals and no serializer-handled ineligible values.
  bool getReplayable() const {
    return replayable;
  }

  size_t getReplayReservationBytes() {
    size_t result = serializedDataCapacity;
    for (const auto& segment: message->getSegmentsForOutput()) {
      result += kj::max(segment.size(), static_cast<size_t>(METADATA_SEGMENT_WORDS)) *
          sizeof(capnp::word);
    }
    return result;
  }

  void copyTo(rpc::JsRpcTarget::CallParams::Builder builder);

 private:
  rpc::JsRpcTarget::CallParams::Reader getParams() {
    return message->getRoot<rpc::JsRpcTarget::CallParams>().asReader();
  }

  kj::Own<capnp::MallocMessageBuilder> message;
  kj::Array<const byte> serializedData;
  size_t serializedDataCapacity;
  bool replayable;
};

class RpcStubDisposalGroup;

// ExternalHandler used when deserializing RPC messages. Deserialization functions with which to
// handle RPC specially should use this.
class RpcDeserializerExternalHandler final: public jsg::Deserializer::ExternalHandler {
 public:
  // `originatingCall`, when present, is recorded on any stubs deserialized so that
  // follow-up calls on those stubs nest under the call that returned them.
  RpcDeserializerExternalHandler(capnp::List<rpc::JsValue::External>::Reader externals,
      RpcStubDisposalGroup& disposalGroup,
      kj::Maybe<TraceContextParent> originatingCall)
      : externals(externals),
        disposalGroup(disposalGroup),
        originatingCall(kj::mv(originatingCall)) {}
  ~RpcDeserializerExternalHandler() noexcept(false);

  // Read and return the next external.
  rpc::JsValue::External::Reader read();

  // Materialize the externals that require JavaScript execution to deserialize -- streams and
  // sockets -- BEFORE the V8 value graph is read. V8's deserializer forbids JS execution for the
  // duration of the graph read (v8::internal::DisallowJavascriptExecution in
  // ValueDeserializer::ReadObject), so anything JS-executing -- in particular constructing
  // TypeScript-implemented streams -- must happen in this earlier phase, where JS is legal. The
  // prebuilt objects are parked in per-external slots, and the corresponding deserialize
  // functions claim them (JS-free) via the claimPrebuilt*() methods below as the graph read
  // reaches them.
  //
  // Must be called before the value is deserialized, at most once, whenever the value has any
  // externals.
  void prepare(jsg::Lock& js, IoContext& ioctx);

  // Claim the prebuilt object for the next external, advancing past it (and, for sockets, past
  // the stream externals the socket subsumes). If prepare() did not run or the next external is
  // not of the claimed type, the message is malformed (the V8 tag stream disagrees with the
  // external table) and this throws. The socket slot holds the WRAPPED socket (Socket is
  // incomplete here); Socket::deserialize() unwraps it through its TypeHandler, which reads
  // internal fields only -- no JS.
  JsReadableStream claimPrebuiltReadable();
  JsWritableStream claimPrebuiltWritable();
  jsg::JsRef<jsg::JsObject> claimPrebuiltSocket();

  // All stubs deserialized as part of a particular parameter or result set are placed in a
  // common disposal group so that they can be disposed together.
  RpcStubDisposalGroup& getDisposalGroup() {
    return disposalGroup;
  }

  kj::Maybe<TraceContextParent> getOriginatingCall() {
    return originatingCall.map([](TraceContextParent& p) { return p.addRef(); });
  }

 private:
  capnp::List<rpc::JsValue::External>::Reader externals;
  uint i = 0;

  // Prebuilt values from prepare(), indexed to match `externals`. `span` records how many
  // externals the value subsumes (1 for streams; 3 for sockets, which consume their two
  // adjacent stream externals), so claiming advances `i` correctly. Slots for externals that
  // need no hydration hold kj::none.
  struct Slot {
    kj::Maybe<kj::OneOf<JsReadableStream, JsWritableStream, jsg::JsRef<jsg::JsObject>>> value;
    uint span = 1;
  };
  kj::Vector<Slot> slots;
  bool prepared = false;

  template <typename T>
  T claimPrebuilt();

  RpcStubDisposalGroup& disposalGroup;
  kj::Maybe<TraceContextParent> originatingCall;
};

// Base class for objects which can be sent over RPC, but doing so actually sends a stub which
// makes RPCs back to the original object.
class JsRpcTarget: public jsg::Object {
 public:
  static jsg::Ref<JsRpcTarget> constructor(jsg::Lock& js) {
    return js.alloc<JsRpcTarget>();
  }

  JSG_RESOURCE_TYPE(JsRpcTarget) {}

  // Serializes to JsRpcStub.
  void serialize(jsg::Lock& js, jsg::Serializer& serializer);
  JSG_ONEWAY_SERIALIZABLE(rpc::SerializationTag::JS_RPC_STUB);
};

// Common superclass of JsRpcStub and Fetcher, the two types that may serve as the basis for
// RPC calls.
//
// This class is NOT part of the JavaScript class hierarchy (it has no JSG_RESOURCE_TYPE block),
// it's only a C++ class used to abstract how to get a capnp client out of the object.
class JsRpcClientProvider: public jsg::Object {
 public:
  // Result of resolving a stub for one call's worth of dispatch.
  struct ClientForOneCall {
    rpc::JsRpcTarget::Client client;
    // Spans to parent the per-call jsRpcCall under. Root Fetchers use the newly-opened
    // jsRpcSession as the parent; follow-up calls on returned stubs/promises use the call that
    // produced them.
    kj::Maybe<TraceContextParent> callSpanParents;

    // The per-call span may be opened while resolving a root Fetcher so its user span can be
    // propagated as the callee invocation's parent before the session client is constructed.
    kj::Maybe<TraceContext> callSpan;

    // Present for retry attempts whose underlying JSRPC session must be canceled at the retry
    // timeout, even if capabilities derived from its result pipeline remain reachable.
    kj::Maybe<kj::Rc<kj::Canceler>> attemptCanceler;

    // Set if the provider holds back the session that `client` belongs to until the caller's
    // output gate opens and the caller's earlier outputs have been sent. The call made on `client`
    // then needs no wait of its own. See OutputGate::waitInOrder().
    struct HeldOutput {
      // Resolves when the session is sent.
      kj::Promise<void> ready;
      // Keeps the caller's later outputs waiting until the call has been passed on to the
      // session. Hold it for as long as the call is in flight.
      kj::Promise<void> turnRelease;
    };
    kj::Maybe<HeldOutput> heldOutput;
  };

  // Append this provider's property path, if any, without resolving the destination client.
  virtual void appendPath(kj::Vector<kj::StringPtr>&) {}

  // Whether this provider dispatches to a Durable Object, and whether that target can create fresh
  // retry attempts. Calls through a pending result pipeline remain actor calls but cannot create a
  // fresh attempt independently of the call that produced the pipeline.
  virtual kj::Maybe<ActorCallTargetRetryable> getActorTargetRetryability() {
    return kj::none;
  }

  bool supportsActorCallRetries() {
    return getActorTargetRetryability().orDefault(ActorCallTargetRetryable::NO).toBool();
  }

  virtual void onActorCallRetry() {
    KJ_FAIL_REQUIRE("actor call retry requested from an unsupported RPC target");
  }

  // The retry policy of the stub this provider dispatches through, if any. None means the
  // runtime's default applies. Only called on providers that support actor call retries.
  virtual kj::Maybe<UserDefinedRetryPolicy> getUserDefinedRetryPolicy() {
    return kj::none;
  }

  // Get a capnp client that can be used to dispatch one call.
  virtual ClientForOneCall getClientForOneCall(
      jsg::Lock& js, kj::Maybe<ActorCallRetryState::Attempt> actorCallAttempt) = 0;

  // Tracing tag value for jsrpc.target_kind on the client-side per-call span
  // (see JsRpcTargetBase::getTargetKind for the server-side equivalent).
  virtual kj::LiteralStringConst getRpcTargetKind() = 0;
};

class JsRpcProperty;
class JsRpcCallRetryState;
class JsRpcCallAttemptObserver;

class JsRpcReplayMemoryTracker final: public kj::Refcounted {
 public:
  JsRpcReplayMemoryTracker(kj::Own<void> trackedMemory, kj::Maybe<kj::Own<void>> reservation)
      : trackedMemory(kj::mv(trackedMemory)),
        reservation(kj::mv(reservation)) {}

  void release() {
    trackedMemory = kj::Own<void>();
    reservation = kj::none;
  }

 private:
  // From RequestObserver::trackActorCallReplayMemory().
  kj::Own<void> trackedMemory;
  // From LimitEnforcer::tryReserveActorCallReplayMemory(), if it granted one.
  kj::Maybe<kj::Own<void>> reservation;
};

// Represents the promise returned by calling an RPC method. We don't use a regular Promise object,
// but rather our own custom thenable, so that we can support pipelining on it.
class JsRpcPromise: public JsRpcClientProvider {
 public:
  using PendingPipeline =
      kj::OneOf<IoOwn<rpc::JsRpcTarget::CallResults::Pipeline>, IoOwn<JsRpcCallRetryState>>;

  // A weak reference to this JsRpcPromise. Unlike the usual WeakRef pattern, though, this ref is
  // allocated before the promise itself is actually created, and filled in later. This is needed
  // to solve cyclic initialization challenges in `callImpl()`.
  struct WeakRef: public kj::AtomicRefcounted {
    // Note: The contents of `WeakRef` can only be accessed under isolate lock, but `WeakRef`'s
    // refcount is not protected by any lock, hence why it is AtomicRefcounted. This also implies
    // that it can be destroyed without a lock.

    kj::Maybe<JsRpcPromise&> ref;

    // This is set true if the JsRpcPromise's dispose() method was explicitly called, in which
    // case the final result should be considered pre-disposed.
    bool disposed = false;
  };

  JsRpcPromise(jsg::JsRef<jsg::JsPromise> inner,
      kj::Own<WeakRef> weakRef,
      PendingPipeline pipeline,
      kj::Maybe<TraceContextParent> originatingCall,
      kj::Maybe<ActorCallTargetRetryable> actorTargetRetryability,
      kj::Maybe<IoOwn<JsRpcReplayMemoryTracker>> replayMemoryTracker,
      kj::Maybe<IoOwn<JsRpcCallAttemptObserver>> attemptObserver,
      kj::Maybe<IoOwn<kj::Canceler>> callCanceler);
  ~JsRpcPromise() noexcept(false);

  void resolve(jsg::Lock& js, jsg::JsValue result);
  void reject(kj::Exception exception);
  void setOriginatingCall(kj::Maybe<TraceContextParent> value);
  void dispose(jsg::Lock& js);

  ClientForOneCall getClientForOneCall(
      jsg::Lock& js, kj::Maybe<ActorCallRetryState::Attempt> actorCallAttempt) override;
  kj::Maybe<ActorCallTargetRetryable> getActorTargetRetryability() override;

  kj::LiteralStringConst getRpcTargetKind() override {
    return "promise"_kjc;
  }

  // Expect that the call is itself going to return a function... and call that.
  jsg::Ref<JsRpcPromise> call(const v8::FunctionCallbackInfo<v8::Value>& args);

  // Implement standard Promise interface, especially `then()` so that this works as a custom
  // thenable.
  //
  // Note that we intentionally return jsg::JsValue rather than jsg::JsPromise because we actually
  // do not want the JSG glue to recognize we're returning a promise triggering behavior that pins
  // the JsRpcPromise in memory until it resolves. It's actually fine if the JsRpcPromise is GC'ed
  // before the inner promise resolves, because it's just a thin wrapper that delegates to the
  // inner promise. The inner promise will keep running until it completes, and will invoke all
  // the continuations then.
  jsg::JsValue then(jsg::Lock& js,
      v8::Local<v8::Function> handler,
      jsg::Optional<v8::Local<v8::Function>> errorHandler);
  jsg::JsValue catch_(jsg::Lock& js, v8::Local<v8::Function> errorHandler);
  jsg::JsValue finally(jsg::Lock& js, v8::Local<v8::Function> onFinally);

  // Get a nested property, using pipelining.
  kj::Maybe<jsg::Ref<JsRpcProperty>> getProperty(jsg::Lock& js, kj::String name);

  JSG_RESOURCE_TYPE(JsRpcPromise) {
    JSG_DISPOSE(dispose);
    JSG_CALLABLE(call);
    JSG_WILDCARD_PROPERTY(getProperty);
    JSG_METHOD(then);
    JSG_METHOD_NAMED(catch, catch_);
    JSG_METHOD(finally);
  }

  void visitForMemoryInfo(jsg::MemoryTracker& tracker) const {
    tracker.trackField("inner", inner);
  }

 private:
  jsg::JsRef<jsg::JsPromise> inner;
  kj::Own<WeakRef> weakRef;

  // The jsRpcCall of the call that produced this promise, used to parent follow-up calls
  // pipelined on the promise under it (mirrors JsRpcStub::originatingCall). Only set when traced.
  kj::Maybe<IoOwn<TraceContextParent>> originatingCall;
  kj::Maybe<ActorCallTargetRetryable> actorTargetRetryability;
  kj::Maybe<IoOwn<JsRpcReplayMemoryTracker>> replayMemoryTracker;
  kj::Maybe<IoOwn<JsRpcCallAttemptObserver>> attemptObserver;

  struct Pending {
    PendingPipeline pipeline;

    // Cancels the call when the promise is disposed. Present only with the
    // `rpc_dispose_cancels_call` compatibility flag. The call holds its own reference, so
    // collecting this promise doesn't cancel the call.
    kj::Maybe<IoOwn<kj::Canceler>> callCanceler;
  };
  struct Resolved {
    jsg::Value result;

    // Dummy IoPtr to self, used only to verify that we're running in the correct context.
    // (Dereferencing from the wrong context would throw an exception.)
    // Note: Can't use IoContext::WeakRef here because it's not thread-safe (it's only intended to
    //   be held from KJ I/O objects, but this is a JSG object).
    IoPtr<JsRpcPromise> ctxCheck;
  };
  // A rejected call must drop its pipeline: holding it would keep the call's answer, and so the
  // callee's session, open. Pipelining on a rejected promise fails with `exception` instead.
  struct Rejected {
    // Converted before the application's handlers receive the JS error, so pipelined operations
    // report the error the call rejected with even if a handler later mutates that object.
    kj::Exception exception;
    IoPtr<JsRpcPromise> ctxCheck;  // Like `Resolved::ctxCheck`.
  };
  struct Disposed {};

  kj::OneOf<Pending, Resolved, Rejected, Disposed> state;

  void visitForGc(jsg::GcVisitor& visitor) {
    visitor.visit(inner);
    KJ_SWITCH_ONEOF(state) {
      KJ_CASE_ONEOF(pending, Pending) {}
      KJ_CASE_ONEOF(resolved, Resolved) {
        visitor.visit(resolved.result);
      }
      KJ_CASE_ONEOF(rejected, Rejected) {}
      KJ_CASE_ONEOF(disposed, Disposed) {}
    }
  }
};

// Represents a property -- possibly, a method -- of a remote RPC object.
class JsRpcProperty: public JsRpcClientProvider {
 public:
  // Maximum depth of pipelined property chains. Prevents stack overflow when a chain of
  // JsRpcProperty objects is destructed recursively. 64 is beyond any legitimate RPC pipelining
  // depth.
  static constexpr uint MAX_PROPERTY_DEPTH = 64;

  JsRpcProperty(jsg::Ref<JsRpcClientProvider> parent, kj::String name, uint depth = 0)
      : parent(kj::mv(parent)),
        name(kj::mv(name)),
        depth(depth) {}

  void appendPath(kj::Vector<kj::StringPtr>& path) override;
  kj::Maybe<ActorCallTargetRetryable> getActorTargetRetryability() override {
    return parent->getActorTargetRetryability();
  }
  void onActorCallRetry() override {
    parent->onActorCallRetry();
  }
  kj::Maybe<UserDefinedRetryPolicy> getUserDefinedRetryPolicy() override {
    return parent->getUserDefinedRetryPolicy();
  }
  ClientForOneCall getClientForOneCall(
      jsg::Lock& js, kj::Maybe<ActorCallRetryState::Attempt> actorCallAttempt) override;

  // Forward to parent: a property chain dispatches to the root's target, and
  // the property path itself is captured separately by jsrpc.method.
  kj::LiteralStringConst getRpcTargetKind() override {
    return parent->getRpcTargetKind();
  }

  // Call the property as a method.
  jsg::Ref<JsRpcPromise> call(const v8::FunctionCallbackInfo<v8::Value>& args);

  // Treat the property as a promise to obtain the value.
  //
  // Note that we intentionally return jsg::JsValue rather than jsg::JsPromise because we actually
  // do not want the JSG glue to recognize we're returning a promise triggering behavior that pins
  // the JsRpcProperty in memory until it resolves. It's actually fine if the JsRpcProperty is GC'ed
  // before the promise resolves, since the property is just an API stub. The underlying Cap'n Proto
  // RPCs it starts will keep running; Cap'n Proto refcounts all the necessary resources internally.
  jsg::JsValue then(jsg::Lock& js,
      v8::Local<v8::Function> handler,
      jsg::Optional<v8::Local<v8::Function>> errorHandler);
  jsg::JsValue catch_(jsg::Lock& js, v8::Local<v8::Function> errorHandler);
  jsg::JsValue finally(jsg::Lock& js, v8::Local<v8::Function> onFinally);

  // Get a nested property, using pipelining.
  kj::Maybe<jsg::Ref<JsRpcProperty>> getProperty(jsg::Lock& js, kj::String name);

  JSG_RESOURCE_TYPE(JsRpcProperty) {
    // You can call the property as a function. We'll assume it is a method in this case.
    JSG_CALLABLE(call);

    // You can access further nested properties. We'll assume the property is an object in this
    // case.
    JSG_WILDCARD_PROPERTY(getProperty);

    // You can treat the property as a promise. This returns the value of the property.
    JSG_METHOD(then);
    JSG_METHOD_NAMED(catch, catch_);
    JSG_METHOD(finally);
  }

  void visitForMemoryInfo(jsg::MemoryTracker& tracker) const {
    tracker.trackField("parent", parent);
    tracker.trackField("name", name);
  }

 private:
  // The parent object from which this property was obtained.
  jsg::Ref<JsRpcClientProvider> parent;

  // Name of this property within its immediate parent.
  kj::String name;

  // Number of JsRpcProperty links above this one in the chain. Used to enforce
  // MAX_PROPERTY_DEPTH and prevent native stack overflow on destruction.
  uint depth;

  void visitForGc(jsg::GcVisitor& visitor) {
    visitor.visit(parent);
  }
};

// A JsRpcStub object forwards JS method calls to the remote Worker/Durable Object over RPC.
// Since methods are not known until runtime, JsRpcStub doesn't define any JS methods.
// Instead, we use JSG_WILDCARD_PROPERTY to intercept property accesses of names that are not known
// at compile time.
//
// JsRpcStub only supports method calls. You cannot, for instance, access a property of a
// Durable Object over RPC.
//
// The `JsRpcStub` type is used to represent capabilities passed across some previous JS RPC
// call. It is NOT the type of a Durable Object stub nor a service binding. Those are instances of
// `Fetcher`, which has a `getRpcMethod()` call of its own that mostly delegates to
// `JsRpcStub::sendJsRpc()`.
class JsRpcStub: public JsRpcClientProvider {
 public:
  // Only deserialize() needs ExternalMemoryAdjustment for allocations made while extracting a new
  // capability from an RPC response; dup() and constructor() do not create those allocations.

  // These overloads accept an already-owned originatingCall so dup() can retain the parent in the
  // current IoContext.
  JsRpcStub(IoOwn<rpc::JsRpcTarget::Client> capnpClient,
      kj::Maybe<IoOwn<TraceContextParent>> originatingCall)
      : capnpClient(kj::mv(capnpClient)),
        originatingCall(kj::mv(originatingCall)) {}
  JsRpcStub(IoOwn<rpc::JsRpcTarget::Client> capnpClient,
      IoOwn<IoChannelFactory::RpcChannel> rpcChannel,
      kj::Maybe<IoOwn<TraceContextParent>> originatingCall)
      : capnpClient(kj::mv(capnpClient)),
        rpcChannel(kj::mv(rpcChannel)),
        originatingCall(kj::mv(originatingCall)) {}
  JsRpcStub(IoOwn<IoChannelFactory::RpcChannel> rpcChannel,
      kj::Maybe<IoOwn<TraceContextParent>> originatingCall)
      : rpcChannel(kj::mv(rpcChannel)),
        originatingCall(kj::mv(originatingCall)) {}
  JsRpcStub(IoOwn<rpc::JsRpcTarget::Client> capnpClient,
      RpcStubDisposalGroup& disposalGroup,
      jsg::ExternalMemoryAdjustment externalMemoryAdjustment,
      kj::Maybe<TraceContextParent> originatingCall);
  JsRpcStub(IoOwn<rpc::JsRpcTarget::Client> capnpClient,
      IoOwn<IoChannelFactory::RpcChannel> rpcChannel,
      RpcStubDisposalGroup& disposalGroup,
      jsg::ExternalMemoryAdjustment externalMemoryAdjustment,
      kj::Maybe<TraceContextParent> originatingCall);
  explicit JsRpcStub(uint channelNumber): channelNumber(channelNumber) {}
  ~JsRpcStub() noexcept(false);

  rpc::JsRpcTarget::Client getClient();

  // If the stub is backed by a persistable RpcChannel, return it.
  kj::Maybe<kj::Rc<IoChannelFactory::RpcChannel>> getRpcChannel(IoContext& ioctx);

  ClientForOneCall getClientForOneCall(
      jsg::Lock& js, kj::Maybe<ActorCallRetryState::Attempt> actorCallAttempt) override;

  kj::LiteralStringConst getRpcTargetKind() override {
    return "stub"_kjc;
  }

  jsg::Ref<JsRpcStub> dup(jsg::Lock& js);
  void dispose();

  // Given a JsRpcTarget, make an RPC stub from it.
  //
  // Usually, applications won't use this constructor directly. Rather, they will define types
  // that extend `JsRpcTarget` and then they will simply return those. The serializer will
  // automatically handle `JsRpcTarget` by wrapping it in `JsRpcStub`. However, it can be useful
  // for testing to be able to construct a loopback stub.
  static jsg::Ref<JsRpcStub> constructor(jsg::Lock& js, jsg::JsObject object);

  // Returns true if the RPC system would implicitly convert the given object into an RpcStub when
  // passed as an RPC parameter or return value. In other words, checks if the object is a
  // Function or an RpcTarget.
  //
  // Note that `constructor()` also accepts plain objects, even though shouldImplicitlyStubify()
  // returns false for them. Plain objects can be *explicitly* stubified by explicitly calling
  // `new RpcStub(obj)` in application code, but they are not *implicitly* stubified.
  static bool shouldImplicitlyStubify(jsg::Lock& js, jsg::JsObject object);

  // Call the stub itself as a function.
  jsg::Ref<JsRpcPromise> call(const v8::FunctionCallbackInfo<v8::Value>& args);

  kj::Maybe<jsg::Ref<JsRpcProperty>> getRpcMethod(jsg::Lock& js, kj::String name);

  JSG_RESOURCE_TYPE(JsRpcStub) {
    JSG_METHOD(dup);
    JSG_DISPOSE(dispose);
    JSG_CALLABLE(call);
    JSG_WILDCARD_PROPERTY(getRpcMethod);
  }

  void serialize(jsg::Lock& js, jsg::Serializer& serializer);
  static jsg::Ref<JsRpcStub> deserialize(
      jsg::Lock& js, rpc::SerializationTag tag, jsg::Deserializer& deserializer);

  JSG_SERIALIZABLE(rpc::SerializationTag::JS_RPC_STUB);

 private:
  // Nulled out upon dispose().
  kj::Maybe<IoOwn<rpc::JsRpcTarget::Client>> capnpClient;
  kj::Maybe<IoOwn<IoChannelFactory::RpcChannel>> rpcChannel;

  // If set, this stub was part of `env` (e.g. to a Dynamic Worker) so cannot contain `IoOwn`s.
  // The channel number will have to be exchanged for an RpcChannel via the IoChannelFactory on
  // every invocation.
  kj::Maybe<uint> channelNumber;

  kj::Maybe<RpcStubDisposalGroup&> disposalGroup;
  kj::ListLink<JsRpcStub> disposalGroupLink;
  kj::Maybe<jsg::ExternalMemoryAdjustment> externalMemoryAdjustment;

  // The jsRpcCall of the call that returned this stub (set on stubs received via
  // deserialization), used to parent follow-up calls on the stub under it. Only set when the
  // originating call was traced; kj::none otherwise, so untraced stubs retain no span state. When
  // set, it holds a refcount on the originating SpanObserver through the request's IoContext.
  //
  // Note: the originating jsRpcCall span is normally already closed by the time we open
  // a child here (the originating SpanBuilder is destroyed when the awaitIo callback that
  // produced this stub returns). That's OK: SpanParent holds a refcount on the underlying
  // refcounted SpanObserver, so the parent identity remains valid for newChild() even after
  // the parent has been reported closed. Observers must tolerate children opening after
  // their parent's onClose().
  kj::Maybe<IoOwn<TraceContextParent>> originatingCall;

  friend class RpcStubDisposalGroup;
};

class RpcStubDisposalGroup {
 public:
  ~RpcStubDisposalGroup() noexcept(false);

  // Release all the stubs in the group without disposing them. They will have to be disposed
  // individually by calling their disposers directly.
  void disownAll();

  // Call dispose() on every stub in the group.
  void disposeAll();

  bool empty() {
    return list.empty();
  }

  // When creating a disposal group representing an RPC response, we may also attach the
  // `callPipeline` from the response, to control when the server-side `dispose()` method is
  // invoked. This isn't part of any stub, it's just discarded upon disposal.
  void setCallPipeline(IoOwn<rpc::JsRpcTarget::Client> value) {
    callPipeline = kj::mv(value);
  }

 private:
  kj::List<JsRpcStub, &JsRpcStub::disposalGroupLink> list;
  kj::Maybe<IoOwn<rpc::JsRpcTarget::Client>> callPipeline;
  friend class JsRpcStub;
};

// Returns a retry-claim rejection as a disconnect that keeps its detail, and any other exception
// unchanged. Calls pipelined on a rejected call can fail before the sender processes its retry
// decision, and a disconnect keeps them from surfacing the rejection as an application error.
kj::Exception disconnectRetryClaimRejection(kj::Exception e);

// `jsRpcSession` returns a capability that provides the client a way to call remote methods
// over RPC. We drain the IncomingRequest after the capability is used to run the relevant JS.
class JsRpcSessionCustomEvent final: public WorkerInterface::CustomEvent, public kj::Refcounted {
 public:
  JsRpcSessionCustomEvent(uint16_t typeId, kj::Maybe<kj::String> wrapperModule = kj::none)
      : typeId(typeId),
        wrapperModule(kj::mv(wrapperModule)) {
    if (!util::Autogate::isEnabled(util::AutogateKey::JSRPC_SESSION_DIRECT_CAPABILITY)) {
      // Without the autogate, the capability is a promise capability that exists before the event
      // is dispatched. When it is made decides how many turns of the event loop it takes to pass
      // its calls on, so it is made here rather than in `getCap()`.
      auto paf = kj::newPromiseAndFulfiller<rpc::JsRpcTarget::Client>();
      capFulfiller = kj::mv(paf.fulfiller);
      untakenCap = rpc::JsRpcTarget::Client(kj::mv(paf.promise));
    }
  }

  ~JsRpcSessionCustomEvent() noexcept(false) {
    KJ_IF_SOME(fulfiller, capFulfiller) {
      fulfiller->reject(
          KJ_EXCEPTION(DISCONNECTED, "JsRpcSessionCustomEvent was destroyed before completion"));
    }
  }

  kj::Promise<Result> run(kj::Own<IoContext::IncomingRequest> incomingRequest,
      kj::Maybe<kj::StringPtr> entrypointName,
      kj::Maybe<Worker::VersionInfo> versionInfo,
      Frankenvalue props,
      kj::TaskSet& waitUntilTasks,
      bool isDynamicDispatch) override;

  kj::Promise<Result> sendRpc(capnp::HttpOverCapnpFactory& httpOverCapnpFactory,
      capnp::ByteStreamFactory& byteStreamFactory,
      FrankenvalueHandler& frankenvalueHandler,
      rpc::EventDispatcher::Client dispatcher) override;

  // Same as `EventDispatcher::Server::JsRpcSessionContext` -- but that typedef is `protected`.
  using JsRpcSessionContext = capnp::CallContext<rpc::EventDispatcher::JsRpcSessionParams,
      rpc::EventDispatcher::JsRpcSessionResults>;

  // Common implemnetation of EventDispatcher::jsRpcSession().
  static kj::Promise<void> receiveRpc(JsRpcSessionContext context,
      kj::Own<WorkerInterface> worker,
      kj::Maybe<kj::String> wrapperModule = kj::none) {
    auto& ref = *worker;
    return receiveRpc(context, ref, kj::mv(worker), kj::mv(wrapperModule));
  }

  // Sometimes callers need to pass an `Own<void>` owning some parent object of `worker`.
  static kj::Promise<void> receiveRpc(JsRpcSessionContext context,
      WorkerInterface& worker,
      kj::Own<void> ownWorker,
      kj::Maybe<kj::String> wrapperModule = kj::none);

  uint16_t getType() override {
    return typeId;
  }

  tracing::EventInfo getEventInfo() const override {
    return tracing::JsRpcEventInfo(nullptr);
  }

  // Returns the session's top-level capability. Can only be called once.
  //
  // Keep a reference to the event and call this after passing the event to `customEvent()`.
  //
  // If the session was set up before `customEvent()` returned, this returns the capability
  // itself, so a call made on it right away is sent before anything the caller sends afterwards.
  // That is the case when the event is sent to an RPC peer, and when it is delivered to a Worker
  // in the same process with nothing in between that defers it. So the first call of nearly every
  // session is made a few turns of the event loop earlier than through a promise capability.
  //
  // Otherwise this returns a promise capability. That one holds calls until the session is set
  // up, and then takes a few turns of the event loop to pass them on. Without the
  // JSRPC_SESSION_DIRECT_CAPABILITY autogate it always does, and the promise capability is the
  // one that the constructor made.
  rpc::JsRpcTarget::Client getCap() {
    KJ_ASSERT(!capTaken, "can only call getCap() once");
    capTaken = true;
    KJ_IF_SOME(cap, untakenCap) {
      auto result = kj::mv(cap);
      untakenCap = kj::none;
      return result;
    }
    auto paf = kj::newPromiseAndFulfiller<rpc::JsRpcTarget::Client>();
    capFulfiller = kj::mv(paf.fulfiller);
    return kj::mv(paf.promise);
  }

  kj::Promise<Result> notSupported() override {
    JSG_FAIL_REQUIRE(TypeError, "The receiver is not an RPC object");
  }

  void failed(const kj::Exception& e) override {
    KJ_IF_SOME(fulfiller, capFulfiller) {
      fulfiller->reject(disconnectRetryClaimRejection(e.clone()));
    } else if (!capTaken && untakenCap == kj::none) {
      untakenCap = rpc::JsRpcTarget::Client(disconnectRetryClaimRejection(e.clone()));
    }
  }

  // Whether the capability that `getCap()` returns is known, because the session has been set up
  // or the event has failed.
  bool isCapKnown() {
    KJ_IF_SOME(fulfiller, capFulfiller) {
      return !fulfiller->isWaiting();
    }
    return capTaken || untakenCap != kj::none;
  }

  // Event ID for jsRpcSession.
  //
  // Similar to WebSocket hibernation, we define this event ID in the internal codebase, but since
  // we don't create JsRpcSessionCustomEvent from our internal code, we can't pass the event
  // type in -- so we hardcode it here.
  static constexpr uint16_t WORKER_RPC_EVENT_TYPE = 9;

 private:
  // Provides the session's capability to `getCap()`, once the session is set up. Has no effect
  // on an event that has failed.
  void setCap(rpc::JsRpcTarget::Client cap) {
    KJ_IF_SOME(fulfiller, capFulfiller) {
      fulfiller->fulfill(kj::mv(cap));
    } else if (!capTaken && untakenCap == kj::none) {
      untakenCap = kj::mv(cap);
    }
  }

  // We need to set the client/server capability on the event itself to get around CustomEvent's
  // limited return type. `untakenCap` is what `getCap()` will return, until it is called: the
  // session's capability once it is known, a broken one if the event failed, or, without the
  // autogate, the promise capability that the constructor made. `capFulfiller` settles a promise
  // capability, whether the constructor made it or `getCap()` did because the session's
  // capability was not known yet.
  kj::Maybe<rpc::JsRpcTarget::Client> untakenCap;
  kj::Maybe<kj::Own<kj::PromiseFulfiller<rpc::JsRpcTarget::Client>>> capFulfiller;
  bool capTaken = false;

  uint16_t typeId;

  kj::Maybe<kj::String> wrapperModule;
};

// Returns a promise for when the calls made so far on `heldClient` have been passed on to the
// capability that it resolves to. `heldClient` has to be a promise capability of this process.
//
// A promise capability passes the calls it has queued on before it reports that it has resolved,
// so that a call made in response to the resolution cannot overtake them (see QueuedClient in
// capnp/capability.c++). This is the one place that relies on that.
kj::Promise<void> whenQueuedCallsPassedOn(rpc::JsRpcTarget::Client& heldClient);

// A JS RPC session that is held back until its caller's output gate opens and the caller's
// earlier fetches and JS RPC calls have been sent. See OutputGate::waitInOrder().
//
// The session is held, and not only its call, because the order in which a caller's events are
// given to their WorkerInterface is the order in which they reach the callee. If the session's
// event went ahead while an earlier fetch waited for its turn, the session would be on its way
// before the fetch's request, and its call could then arrive first however the call was held.
struct HeldJsRpcSession {
  // Resolves when the session's event is given to the worker.
  kj::Promise<void> ready;
  // Resolves once the event has been given to the worker, to whether that set the session up
  // there and then.
  kj::Promise<bool> handedOver;
  // The session's turn among the caller's outputs.
  kj::Own<void> turn;
};

// Makes `worker` hold back the session that `event` is about to start on it until `wait.ready`
// resolves. Call this before giving the event to `worker`.
HeldJsRpcSession holdJsRpcSession(kj::Own<WorkerInterface>& worker,
    JsRpcSessionCustomEvent& event,
    OutputGate::OrderedWait wait);

// Returns a promise that keeps the held session's turn until the call queued on `client`, which
// is what `getCap()` returned for the session, has been passed on. Keep the promise alive for as
// long as the call is in flight.
//
// A session that the worker does not set up as it takes the event is one that it sets up later,
// such as once the callee's Worker has loaded. The turn ends there, with the call still queued,
// so that such a callee does not hold up the caller's other outputs. That is the order the caller
// would get without an output gate.
kj::Promise<void> endTurnOncePassedOn(HeldJsRpcSession session, rpc::JsRpcTarget::Client& client);

#define EW_WORKER_RPC_ISOLATE_TYPES                                                                \
  api::JsRpcPromise, api::JsRpcProperty, api::JsRpcStub, api::JsRpcTarget

};  // namespace workerd::api
