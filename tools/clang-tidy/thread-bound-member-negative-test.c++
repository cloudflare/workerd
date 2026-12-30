// Copyright (c) 2017-2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Negative fixtures for jsg-thread-bound-member: none may produce a diagnostic.

#include "thread-bound-member-mocks.h"

namespace workerd::api {

struct Shared: public kj::Refcounted {};
struct AtomicShared: public kj::AtomicRefcounted {};
struct State {
  kj::Rc<Shared> rc;
  kj::Promise<void> promise;
};
struct PlainImpl {
  int value;
};
struct Incomplete;

// N1: behind an IoOwn, which destroys it on the IoContext's thread.
class HoldsIoOwn: public jsg::Object {
  IoOwn<State> state;
  kj::Maybe<IoOwn<kj::Rc<Shared>>> maybeShared;
};

// N2: atomic reference counts, including to an object that shares other objects itself.
struct AtomicHoldsRc: public kj::AtomicRefcounted {
  kj::Rc<Shared> rc;
};
class HoldsAtomic: public jsg::Object {
  kj::Arc<AtomicShared> arc;
  kj::Own<AtomicShared> ownAtomic;
  kj::Arc<AtomicHoldsRc> arcOfRcHolder;
};

// N3: jsg handles to other resources.
class HoldsHandles: public jsg::Object {
  jsg::Ref<HoldsAtomic> ref;
};

// N3b: a count changed only under the isolate lock, of objects safe to destroy under it.
class HoldsIsolateRc: public jsg::Object {
  jsg::IsolateRc<Shared> lockShared;
  kj::Maybe<jsg::IsolateRc<PlainImpl>> maybeLockShared;
};

// N4: raw pointers and references are not inspected.
class HoldsPointers: public jsg::Object {
  Shared* raw;
  kj::Promise<void>* promisePointer;
};

// N5: a class that is not a resource.
class NotAResource {
  kj::Rc<Shared> rc;
  kj::Promise<void> promise;
};

// N6: plain data, including through an exclusive kj::Own.
class HoldsPlainData: public jsg::Object {
  int count;
  kj::Maybe<int> maybeCount;
  kj::Own<PlainImpl> impl;
};

// N7: suppressed, with a reason.
class Suppressed: public jsg::Object {
  kj::Rc<Shared> lockOnly;  // NOLINT(jsg-thread-bound-member): touched only under the lock.
};

// N8: a template that is never instantiated.
template <typename T>
class NeverInstantiated: public jsg::Object {
  kj::Rc<T> rc;
  T value;
};

// N9: a pointee that is incomplete here, examined where it is defined.
class HoldsIncomplete: public jsg::Object {
  kj::Own<Incomplete> impl;
};

// N10: a fulfiller made to be used and dropped from any thread.
class HoldsCrossThreadFulfiller: public jsg::Object {
  kj::Own<kj::CrossThreadPromiseFulfiller<void>> crossThreadFulfiller;
};

// N11-N14: safe V8-heap opaque values and JS promise continuations.
struct SafeRpcResult {};
void testSafeOpaqueAndPromises(jsg::Lock& js,
    IoContext& ioCtx,
    jsg::Promise<void>& jsPromise,
    jsg::Promise<int>::Resolver& resolver,
    kj::Promise<capnp::Response<SafeRpcResult>> kjRpcPromise,
    IoOwn<kj::AsyncIoStream> ownedStream,
    kj::Arc<AtomicShared> atomicShared,
    kj::Weak<kj::Own<kj::PromiseFulfiller<void>>> weakFulfiller) {
  // N11: jsg::wrapOpaque with IoOwn and plain values.
  jsg::wrapOpaque(0, static_cast<IoOwn<kj::AsyncIoStream>&&>(ownedStream));
  jsg::wrapOpaque(0, 42);

  // N12: jsg::Promise::then capturing IoOwn, kj::Arc, and non-owning kj::Weak, and returning IoOwn.
  (void)jsPromise.then(
      js, [ownedStream, atomicShared, weakFulfiller](jsg::Lock&) { return ownedStream; });

  // N13: three-argument IoContext::awaitIo consuming capnp::Response and returning plain data.
  (void)ioCtx.awaitIo(js, static_cast<kj::Promise<capnp::Response<SafeRpcResult>>&&>(kjRpcPromise),
      [](jsg::Lock&, capnp::Response<SafeRpcResult>&&) { return 42; });

  // N14: Resolver::resolve and resolvedPromise with plain data.
  resolver.resolve(js, 42);
  (void)js.resolvedPromise(42);

  // N15: 3-arg IoContext::awaitJs with a non-visitable lambda is stored in IoOwn on IoContext.
  kj::Own<kj::AsyncIoStream> rawStream;
  (void)ioCtx.awaitJs(js, jsPromise,
      [rawStream = static_cast<kj::Own<kj::AsyncIoStream>&&>(rawStream)](jsg::Lock&) {});
}

}  // namespace workerd::api
