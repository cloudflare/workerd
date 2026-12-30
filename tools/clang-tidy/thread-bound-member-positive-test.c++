// Copyright (c) 2017-2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Positive fixtures for jsg-thread-bound-member: each case must produce exactly one diagnostic;
// thread-bound-member-test.sh asserts the exact total.

#include "thread-bound-member-mocks.h"

namespace workerd::api {

struct Errnos: public kj::Refcounted {};
struct Shared: public kj::Refcounted {};

// P1: a reference count shared with I/O code, as in a socket's stream errnos.
class Socket: public jsg::Object {
  kj::Maybe<kj::Rc<Errnos>> streamErrnos;
};

// P2: a kj::Own of a non-atomic refcounted type.
class HoldsOwnOfShared: public jsg::Object {
  kj::Own<Shared> shared;
};

// P3: a promise.
class HoldsPromise: public jsg::Object {
  kj::Promise<void> task;
};

// P4: an async object held by value.
class HoldsCanceler: public jsg::Object {
  kj::Canceler canceler;
};

// P5: a stream held through kj::Own.
class HoldsStream: public jsg::Object {
  kj::Own<kj::AsyncIoStream> stream;
};

// P6: inside a struct held by value, reported at each resource field that holds the struct, with a
// note at the member.
struct ByValueState {
  kj::Rc<Shared> nestedRc;
};
class HoldsStruct: public jsg::Object {
  ByValueState state;
};
class AlsoHoldsStruct: public jsg::Object {
  ByValueState sameState;
};

// P7: inside a struct held through an exclusive kj::Own, reported at the resource's field.
struct OwnedImpl {
  kj::Promise<int> pending;
};
class HoldsOwnedImpl: public jsg::Object {
  kj::Own<OwnedImpl> impl;
};

// P8: an alternative of a kj::OneOf.
class HoldsOneOf: public jsg::Object {
  kj::OneOf<int, kj::Rc<Shared>> either;
};

// P9: a map's values.
class HoldsMap: public jsg::Object {
  kj::HashMap<int, kj::Own<Shared>> byId;
};

// P10: in a base that is not itself a resource.
struct Mixin {
  kj::Rc<Errnos> mixinRc;
};
class WithMixin: public jsg::Object, public Mixin {};

// P11: in an instantiation of a resource template.
template <typename T>
class Templated: public jsg::Object {
  kj::Rc<T> templatedRc;
};
template class Templated<Shared>;

// P12: a library type held through an exclusive kj::Own.
class HoldsBoxedTask: public jsg::Object {
  kj::Own<kj::Maybe<kj::Promise<void>>> boxedTask;
};

// P13: in an indirect base that is not itself a resource.
struct DeepMixinBase {
  kj::Rc<Errnos> deepRc;
};
struct DeepMixin: public DeepMixinBase {};
class WithDeepMixin: public jsg::Object, public DeepMixin {};

// P14: an async object in the pointee of a kj::Arc, whose last reference may be dropped on any
// thread. Its kj::Rc isn't reported: its own shared ownership is outside this check.
struct AtomicState: public kj::AtomicRefcounted {
  kj::Canceler atomicCanceler;
  kj::Rc<Shared> atomicStateRc;
};
class HoldsArcOfAsync: public jsg::Object {
  kj::Arc<AtomicState> arcOfAsync;
};

// P15: the same through a kj::Own of an atomically counted type.
class HoldsOwnOfAtomicAsync: public jsg::Object {
  kj::Own<AtomicState> ownOfAtomicAsync;
};

// P16: in the pointee of a jsg::IsolateRc, which is destroyed under the lock as a resource is.
struct LockState {
  kj::Rc<Shared> lockStateRc;
};
class HoldsIsolateRcOfShared: public jsg::Object {
  jsg::IsolateRc<LockState> lockState;
};

// P17: a kj::Rc of another resource, which only a jsg::Ref releases under the lock.
class Other: public jsg::Object {};
class HoldsRcOfResource: public jsg::Object {
  kj::Rc<Other> rcOfResource;
};

// P18: a kj::Own of another resource.
class HoldsOwnOfResource: public jsg::Object {
  kj::Own<Other> ownOfResource;
};

// P19: a fulfiller of a promise on the IoContext's event loop.
class HoldsFulfiller: public jsg::Object {
  kj::Own<kj::PromiseFulfiller<void>> fulfiller;
};

// P20: a kj::Arc of an object that is itself a KJ async object.
struct AtomicStream: public kj::AtomicRefcounted, public kj::AsyncIoStream {};
class HoldsArcOfStream: public jsg::Object {
  kj::Arc<AtomicStream> arcOfStream;
};

// P21: a jsg::IsolateRc of one.
struct LockStream: public kj::AsyncIoStream {};
class HoldsIsolateRcOfStream: public jsg::Object {
  jsg::IsolateRc<LockStream> isolateRcOfStream;
};

// P22: a kj::WeakRc, whose cell counts without atomics too.
class HoldsWeakRc: public jsg::Object {
  kj::WeakRc<Shared> weakRc;
};

// P23: an element type of a workerd::RingBuffer, which keeps its elements in raw storage.
class HoldsRingBuffer: public jsg::Object {
  RingBuffer<kj::Rc<Shared>, 8> ringOfRc;
};

// P24: inside the object of a jsg::TracedOwn, which owns it exclusively.
struct TracedState {
  kj::Promise<void> tracedTask;
};
class HoldsTracedOwn: public jsg::Object {
  jsg::TracedOwn<TracedState> tracedState;
};

// P25: the value of a jsg::MemoizedIdentity, held by value until it is wrapped.
class HoldsMemoizedIdentity: public jsg::Object {
  jsg::MemoizedIdentity<kj::Promise<void>> memoizedTask;
};

// P26: Cap'n Proto Response and AnyPointer::Pipeline on a JSG resource.
struct RpcResult {};
class HoldsCapnpResponse: public jsg::Object {
  capnp::Response<RpcResult> rpcResponse;
};
class HoldsCapnpPipeline: public jsg::Object {
  capnp::AnyPointer::Pipeline rpcPipeline;
};

// P27-P39: V8-heap opaque values and JS promise continuations.
struct CapturedPipes {
  kj::Maybe<kj::Own<kj::AsyncInputStream>> stdoutInput;
};

void testOpaqueAndPromiseHazards(jsg::Lock& js,
    IoContext& ioCtx,
    jsg::Promise<void>& jsPromise,
    jsg::Promise<capnp::Response<RpcResult>>::Resolver& resolver,
    kj::Promise<capnp::Response<RpcResult>> kjRpcPromise,
    kj::Own<kj::AsyncIoStream> stream,
    kj::Rc<Shared> sharedRc,
    CapturedPipes pipes,
    capnp::Response<RpcResult> response) {
  // P27: direct jsg::wrapOpaque with a KJ stream.
  jsg::wrapOpaque(0, static_cast<kj::Own<kj::AsyncIoStream>&&>(stream));

  // P28: jsg::Promise::then capturing a non-atomic kj::Rc.
  (void)jsPromise.then(js, [sharedRc](jsg::Lock&) { return 0; });

  // P29: jsg::Promise::then capturing a struct holding a KJ stream.
  (void)jsPromise.then(js, [pipes](jsg::Lock&) { return 0; });

  // P30: jsg::Promise::then returning a Cap'n Proto client into jsg::Promise<Client>.
  (void)jsPromise.then(js, [](jsg::Lock&) -> capnp::Capability::Client { return {}; });

  // P31: two-argument IoContext::awaitIo returning jsg::Promise<capnp::Response<T>>.
  (void)ioCtx.awaitIo(js, static_cast<kj::Promise<capnp::Response<RpcResult>>&&>(kjRpcPromise));

  // P32: jsg::Promise::Resolver::resolve with a capnp::Response.
  resolver.resolve(js, static_cast<capnp::Response<RpcResult>&&>(response));

  // P33: jsg::Lock::resolvedPromise with a non-atomic kj::Rc.
  (void)js.resolvedPromise(sharedRc);

  // P34: jsg::VisitableLambda (JSG_VISITABLE_LAMBDA) capturing a non-atomic kj::Rc.
  auto visitable = jsg::VisitableLambda([sharedRc](jsg::Lock&) { return 0; }, [](int&) {});
  (void)jsPromise.then(js, static_cast<decltype(visitable)&&>(visitable));

  // P35: jsg::Lock::opaque with a KJ stream (reported once at caller, not in jsg header).
  js.opaque(static_cast<kj::Own<kj::AsyncIoStream>&&>(stream));

  // P36: jsg::Lock::evalNow returning a non-atomic kj::Rc (reported once at caller).
  (void)js.evalNow([&]() { return sharedRc; });

  // P37: IoContext::awaitIoLegacy returning jsg::Promise<capnp::Response<T>>.
  (void)ioCtx.awaitIoLegacy(
      js, static_cast<kj::Promise<capnp::Response<RpcResult>>&&>(kjRpcPromise));

  // P38: IoContext::awaitDeferredProxy returning jsg::Promise<capnp::Response<T>>.
  kj::Promise<api::DeferredProxy<capnp::Response<RpcResult>>> deferredProxyPromise;
  (void)ioCtx.awaitDeferredProxy(js,
      static_cast<kj::Promise<api::DeferredProxy<capnp::Response<RpcResult>>>&&>(
          deferredProxyPromise));

  // P39: 3-arg IoContext::awaitJs with a visitable continuation capturing a non-atomic kj::Rc.
  auto awaitJsVisitable = jsg::VisitableLambda([sharedRc](jsg::Lock&) {}, [](int&) {});
  (void)ioCtx.awaitJs(js, jsPromise, static_cast<decltype(awaitJsVisitable)&&>(awaitJsVisitable));
}

}  // namespace workerd::api
