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

}  // namespace jsg
}  // namespace workerd
