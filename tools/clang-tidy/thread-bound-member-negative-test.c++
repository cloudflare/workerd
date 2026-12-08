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

}  // namespace workerd::api
