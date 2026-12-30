// Copyright (c) 2017-2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Stand-ins for the kj, workerd and jsg types that jsg-thread-bound-member classifies, shared by
// its positive and negative fixtures.

#pragma once

namespace kj {

class Refcounted {};
class AtomicRefcounted {};
class AsyncObject {};

template <typename T>
class Rc {
  T* ptr;
};
template <typename T>
class WeakRc {
  T* ptr;
};
template <typename T>
class Arc {
  T* ptr;
};
template <typename T, typename StaticDisposer = decltype(nullptr)>
class Own {
  T* ptr;
};
template <typename T>
class Maybe {};
template <typename T>
class Array {
  T* ptr;
};
template <typename... T>
class OneOf {};
template <typename Key, typename Value>
class HashMap {};
template <typename T>
class Weak {
  T* ptr;
};
template <typename T>
class Promise {};
template <typename T>
class PromiseFulfiller {};
template <typename T>
class CrossThreadPromiseFulfiller: public PromiseFulfiller<T> {};

class Canceler: private AsyncObject {};
class AsyncInputStream: private AsyncObject {};
class AsyncOutputStream: private AsyncObject {};
class AsyncIoStream: public AsyncInputStream, public AsyncOutputStream {};

}  // namespace kj

namespace capnp {

struct Capability {
  class Client {};
};
class ClientHook: public kj::Refcounted {};
class PipelineHook: public kj::Refcounted {};
class RequestHook {};
class ResponseHook {};
template <typename Results>
class Response {};
template <typename Params, typename Results>
class Request {};
struct AnyPointer {
  class Pipeline {};
};

}  // namespace capnp

namespace workerd {

template <typename T>
class IoOwn {
  T* ptr;
};

// Holds its elements in raw storage, as the real one does.
template <typename T, unsigned long N>
class RingBuffer {
  kj::Array<unsigned char> storage;
};

namespace jsg {

class Wrappable: public kj::Refcounted {};
class Object: public Wrappable {};
template <typename T>
class Ref {};
template <typename T>
class IsolateRc {
  kj::Rc<T> rc;
};
template <typename T>
class TracedOwn {
  T* ptr;
};
class Value {};
template <typename T>
class MemoizedIdentity {
  kj::OneOf<T, Value> value;
};

template <typename T>
void wrapOpaque(int context, T&& value) {}

template <typename Lambda, typename Visitor>
class VisitableLambda {
 public:
  Lambda lambda;
  Visitor visitor;
  VisitableLambda(Lambda l, Visitor v)
      : lambda(static_cast<Lambda&&>(l)),
        visitor(static_cast<Visitor&&>(v)) {}
  template <typename... Args>
  auto operator()(Args&&... args) {
    return lambda(static_cast<Args&&>(args)...);
  }
};

template <typename T>
class Promise;

struct Lock {
  template <typename T>
  Promise<T> resolvedPromise(T value) {
    wrapOpaque(0, static_cast<T&&>(value));
    return {};
  }

  template <typename T>
  void opaque(T&& inner) {
    wrapOpaque(0, static_cast<T&&>(inner));
  }

  template <typename Func>
  auto evalNow(Func&& func) -> Promise<decltype(func())> {
    return resolvedPromise(func());
  }
};

template <typename Func>
void promiseContinuation(Lock& js, Func&& func) {
  auto wrapper = [func = static_cast<Func&&>(func)](
                     Lock& innerJs) mutable { return func(innerJs); };
  wrapOpaque(0, static_cast<decltype(wrapper)&&>(wrapper));
}

template <typename T>
class Promise {
 public:
  class Resolver {
   public:
    void resolve(Lock& js, T value) {}
    void resolve(Lock& js, Promise<T> promise) {}
  };

  template <typename Func>
  auto then(Lock& js, Func&& func) -> Promise<decltype(func(js))> {
    promiseContinuation(js, static_cast<Func&&>(func));
    return {};
  }

  template <typename Func, typename ErrFunc>
  auto then(Lock& js, Func&& func, ErrFunc&& errFunc) -> Promise<decltype(func(js))> {
    promiseContinuation(js, static_cast<Func&&>(func));
    promiseContinuation(js, static_cast<ErrFunc&&>(errFunc));
    return {};
  }

  template <typename Func>
  auto catch_(Lock& js, Func&& func) -> Promise<T> {
    promiseContinuation(js, static_cast<Func&&>(func));
    return {};
  }
};

}  // namespace jsg

namespace api {
template <typename T>
struct DeferredProxy {};
}  // namespace api

class IoContext {
 public:
  template <typename T>
  jsg::Promise<T> awaitIo(jsg::Lock& js, kj::Promise<T> promise) {
    return {};
  }

  template <typename T, typename Func>
  auto awaitIo(jsg::Lock& js, kj::Promise<T> promise, Func&& func)
      -> jsg::Promise<decltype(func(js, static_cast<T&&>(*static_cast<T*>(nullptr))))> {
    return {};
  }

  template <typename T>
  jsg::Promise<T> awaitIoLegacy(jsg::Lock& js, kj::Promise<T> promise) {
    return {};
  }

  template <typename T>
  jsg::Promise<T> awaitDeferredProxy(jsg::Lock& js, kj::Promise<api::DeferredProxy<T>>&& promise) {
    return {};
  }

  template <typename T, typename Func>
  kj::Promise<void> awaitJs(jsg::Lock& js, jsg::Promise<T> promise, Func&& func) {
    return {};
  }
};

}  // namespace workerd
