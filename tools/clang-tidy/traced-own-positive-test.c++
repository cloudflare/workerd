// Copyright (c) 2017-2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Positive fixtures for jsg-traced-own: each case must produce exactly one diagnostic;
// traced-own-test.sh asserts the exact total.

namespace kj {

template <typename T>
T&& mv(T& value) {
  return static_cast<T&&>(value);
}

template <typename T>
class Own {
 public:
  T& operator*() const {
    return *ptr;
  }
  T* operator->() const {
    return ptr;
  }
  T* get() const {
    return ptr;
  }

 private:
  T* ptr;
};

template <typename T>
class Rc {
 public:
  T& operator*() const {
    return *ptr;
  }
  T* operator->() const {
    return ptr;
  }

 private:
  T* ptr;
};

template <typename T>
class Maybe {};

template <typename... T>
class OneOf {
  alignas(T...) char storage[16];
};

template <typename T>
class Array {};

template <typename T>
class Vector {
 public:
  T* begin();
  T* end();
  Array<T> releaseAsArray();
};

template <typename T>
class ArrayBuilder {
 public:
  Array<T> finish();
};

}  // namespace kj

namespace std {

template <typename T>
void swap(T& a, T& b) {}

template <typename T, typename U = T>
T exchange(T& obj, U&& newValue) {
  return static_cast<T&&>(obj);
}

}  // namespace std

namespace workerd {

template <typename T, int N>
class RingBuffer {};

namespace jsg {

class Value {};

class GcVisitor {
 public:
  template <typename... Args>
  void visit(Args&... args) {}
  template <typename T>
  void visitAll(T& collection) {}
};

template <typename T>
class TracedOwn {
 public:
  TracedOwn(kj::Own<T> inner);
  T* operator->();
  void visitForGc(GcVisitor& visitor);
};

}  // namespace jsg
}  // namespace workerd

namespace jsg = workerd::jsg;

struct Request {
  jsg::Value resolver;

  void visitForGc(jsg::GcVisitor& visitor) {
    visitor.visit(resolver);
  }
};

// P1: visiting the object behind an Own.
struct VisitsDeref {
  kj::Own<Request> request;

  void visitForGc(jsg::GcVisitor& visitor) {
    visitor.visit(*request);
  }
};

// P2: visiting a field reached through an Own.
struct VisitsArrowField {
  kj::Own<Request> request;

  void visitForGc(jsg::GcVisitor& visitor) {
    visitor.visit(request->resolver);
  }
};

// P3: visiting the elements of a container of Owns.
struct VisitsOwnElements {
  kj::Vector<kj::Own<Request>> requests;

  void visitForGc(jsg::GcVisitor& visitor) {
    for (auto& request: requests) {
      visitor.visit(request->resolver);
    }
  }
};

// P4: forwarding visitForGc through an Own.
struct ForwardsThroughOwn {
  kj::Own<Request> request;

  void visitForGc(jsg::GcVisitor& visitor) {
    request->visitForGc(visitor);
  }
};

// P5: moving a whole kj::Vector of TracedOwns out of a field.
struct MovesVector {
  kj::Vector<jsg::TracedOwn<Request>> requests;

  kj::Vector<jsg::TracedOwn<Request>> takeAll() {
    return kj::mv(requests);
  }
};

// P6: moving a whole RingBuffer of TracedOwns out of a nested field.
struct MovesRingBuffer {
  struct Ready {
    workerd::RingBuffer<jsg::TracedOwn<Request>, 8> requests;
  } ready;

  void drop() {
    auto all = kj::mv(ready.requests);
  }
};

// P7: visiting through an Own in a helper that visitForGc calls.
struct VisitsInHelper {
  kj::Own<Request> request;

  void visitPending(jsg::GcVisitor& visitor) {
    visitor.visit(request->resolver);  // P7
  }
};

// P8: moving a whole RingBuffer whose struct elements hold a TracedOwn inside a kj::OneOf.
struct MovesStructElements {
  struct Event {
    kj::OneOf<int, kj::Maybe<jsg::TracedOwn<Request>>> request;
  };
  workerd::RingBuffer<Event, 8> events;

  void drop() {
    auto all = kj::mv(events);
  }
};

// P9: moving a struct that holds a RingBuffer of TracedOwns, returned by reference.
struct MovesEnclosingStruct {
  struct Ready {
    workerd::RingBuffer<jsg::TracedOwn<Request>, 8> requests;
  };
  Ready ready;

  Ready& requireActive() {
    return ready;
  }

  void close() {
    auto old = kj::mv(requireActive());
  }
};

// P10: moving a container of TracedOwns through a reference variable.
struct MovesThroughReference {
  kj::Vector<jsg::TracedOwn<Request>> requests;

  void drop() {
    auto& pending = requests;
    auto all = kj::mv(pending);
  }
};

// P11: swapping a container of TracedOwns.
struct SwapsContainer {
  kj::Vector<jsg::TracedOwn<Request>> requests;

  void exchange(kj::Vector<jsg::TracedOwn<Request>>& other) {
    std::swap(requests, other);
  }
};

// P12: moving a container whose elements each hold a container of TracedOwns, as a map of
// handler sets does.
struct MovesNestedContainers {
  struct HandlerSet {
    kj::Vector<jsg::TracedOwn<Request>> handlers;
  };
  kj::Vector<HandlerSet> sets;

  void drop() {
    auto all = kj::mv(sets);
  }
};

// P13: visiting the object behind an Own reached through get().
struct VisitsThroughGet {
  kj::Own<Request> request;

  void visitForGc(jsg::GcVisitor& visitor) {
    visitor.visit(*request.get());
  }
};

// P14: visiting a field reached through get().
struct VisitsFieldThroughGet {
  kj::Own<Request> request;

  void visitForGc(jsg::GcVisitor& visitor) {
    visitor.visit(request.get()->resolver);
  }
};

// P15: visiting through a reference bound to the object behind an Own.
struct VisitsThroughAlias {
  kj::Own<Request> request;

  void visitForGc(jsg::GcVisitor& visitor) {
    auto& target = *request;
    visitor.visit(target.resolver);
  }
};

// P16: forwarding visitForGc through a pointer taken from an Own.
struct ForwardsThroughPointerAlias {
  kj::Own<Request> request;

  void visitForGc(jsg::GcVisitor& visitor) {
    Request* target = request.get();
    target->visitForGc(visitor);
  }
};

// P17: moving a container of TracedOwns out with std::exchange.
struct ExchangesVector {
  kj::Vector<jsg::TracedOwn<Request>> requests;

  void drop() {
    auto all = std::exchange(requests, {});
  }
};

// P18: moving a container's storage out with releaseAsArray().
struct ReleasesVector {
  kj::Vector<jsg::TracedOwn<Request>> requests;

  void drop() {
    auto all = requests.releaseAsArray();
  }
};

// P19: moving an ArrayBuilder's storage out with finish().
struct FinishesBuilder {
  kj::ArrayBuilder<jsg::TracedOwn<Request>> requests;

  void drop() {
    auto all = requests.finish();
  }
};
