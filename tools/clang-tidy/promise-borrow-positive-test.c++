// Copyright (c) 2017-2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Positive fixtures for workerd-promise-borrow: each line marked CHECK-MATCH
// must produce one diagnostic, and no other line may. See clang-tidy-test.sh.

#include <coroutine>
#include <cstddef>

namespace kj {

template <typename T>
constexpr T&& mv(T& value) noexcept {
  return static_cast<T&&>(value);
}

class Refcounted {};
class PtrTarget {};

template <typename T>
class Ptr {
 public:
  Ptr() = default;
  T* operator->() const;
  T& operator*() const;
};

template <typename T>
class Own {
 public:
  T* operator->() const;
  T& operator*() const;
  T* get() const;
};

template <typename T, typename... Args>
Own<T> heap(Args&&...);

template <typename T>
class Rc {
 public:
  T* operator->() const;
  T& operator*() const;
  Rc addRef() const;
};

template <typename T>
class Array {
 public:
  T* begin();
  size_t size() const;
};

template <typename T>
Array<T> heapArray(size_t n);

template <typename T>
class Maybe {
 public:
  Maybe() = default;
  Maybe(T&&) {}  // NOLINT(google-explicit-constructor)
};

namespace _ {
template <typename T>
class NullableValue {
 public:
  explicit operator bool() const;
  T& operator*();
};

template <typename T>
NullableValue<T&> readMaybe(Maybe<T&> m);
template <typename T>
NullableValue<T> readMaybe(Maybe<T>& m);
template <typename T>
NullableValue<T> readMaybe(Maybe<T>&& m);
}  // namespace _

class WaitScope {};

template <typename T>
class Promise {
 public:
  struct promise_type {
    Promise get_return_object();
    std::suspend_never initial_suspend() noexcept;
    std::suspend_never final_suspend() noexcept;
    void return_void();
    void unhandled_exception();
  };

  bool await_ready() const noexcept;
  void await_suspend(std::coroutine_handle<>) noexcept;
  void await_resume();

  T wait(WaitScope&);

  template <typename F>
  Promise then(F&&) {
    return *this;
  }

  template <typename... Attachments>
  Promise attach(Attachments&&...) {
    return *this;
  }
};

class Canceler {
 public:
  template <typename T>
  Promise<T> wrap(Promise<T> p) {
    return p;
  }
};

template <typename F>
auto evalNow(F&& f) -> decltype(f()) {
  return f();
}

}  // namespace kj

#define TEST_ASSERT_NONNULL(expr)                                                                  \
  (*({                                                                                             \
    auto _kj_result = ::kj::_::readMaybe(expr);                                                    \
    ::kj::mv(_kj_result);                                                                          \
  }))

#define TEST_IF_SOME(name, expr)                                                                   \
  if (auto _kj_##name = ::kj::_::readMaybe(expr))                                                  \
    if (auto& name = *_kj_##name; false) {                                                         \
    } else

namespace workerd {

template <typename T>
class IoOwn {
 public:
  T* operator->() const;
  T& operator*() const;
};

class IoContext {
 public:
  static IoContext& current();
  template <typename T>
  kj::Promise<T> waitForDeferredProxy(kj::Promise<T> p) {
    return p;
  }
  void addTask(kj::Promise<void> p);
};

template <typename Active, typename... Rest>
class StateMachine {
 public:
  template <typename S>
  kj::Maybe<S&> tryGetUnsafe();
  template <typename S>
  S& getUnsafe();
  template <typename F>
  auto whenActive(F&& fn) -> decltype(fn(*static_cast<Active*>(nullptr)));
};

}  // namespace workerd

namespace fixtures {

class Sink: public kj::PtrTarget {
 public:
  kj::Promise<void> end();
};

class Source: public kj::Refcounted, public kj::PtrTarget {
 public:
  kj::Promise<void> pumpTo(kj::Ptr<Sink> sink, bool end);
  kj::Promise<size_t> tryRead(void* buffer, size_t minBytes, size_t maxBytes);
  kj::Ptr<Source> getPtr();
};

kj::Promise<void> freePump(kj::Ptr<Source> input, kj::Ptr<Sink> output);

struct Readable {
  workerd::IoOwn<kj::Rc<Source>> source;
  Source* operator->() const {
    return &**source;
  }
  kj::Rc<Source> addRef() const {
    return source->addRef();
  }
};

struct Writable {
  kj::Own<Sink> sink;
  kj::Canceler canceler;
};

struct Controller {
  workerd::StateMachine<Readable> state;
  workerd::StateMachine<workerd::IoOwn<Writable>> writeState;
};

// Case P1: exact PipeLocked::tryPumpTo UAF pattern (StateMachine unwrap + non-colocated canceler).
struct PipeLocked {
  kj::Ptr<Controller> inner;
  workerd::IoOwn<kj::Canceler> pumpCanceler;

  kj::Maybe<kj::Promise<void>> tryPumpTo(kj::Ptr<Sink> sink, bool end) {
    auto& readable = TEST_ASSERT_NONNULL(inner->state.tryGetUnsafe<Readable>());
    return (*pumpCanceler)
        .wrap(workerd::IoContext::current().waitForDeferredProxy(
            readable->pumpTo(kj::mv(sink), end)));  // CHECK-MATCH: StateMachine member 'state'
  }

  // Case P2: took addRef() from StateMachine borrow into local Rc, but forgot .attach()!
  kj::Maybe<kj::Promise<void>> tryPumpToForgotAttach(kj::Ptr<Sink> sink, bool end) {
    auto& readable = TEST_ASSERT_NONNULL(inner->state.tryGetUnsafe<Readable>());
    auto pumpSource = readable.addRef();
    return (*pumpCanceler)
        .wrap(workerd::IoContext::current().waitForDeferredProxy(
            pumpSource->pumpTo(kj::mv(sink), end)));  // CHECK-MATCH: local owner 'pumpSource'
  }

  // Case P3: temporary Rc destroyed at end of full-expression.
  kj::Maybe<kj::Promise<void>> tryPumpToTempRc(kj::Ptr<Sink> sink, bool end) {
    auto& readable = TEST_ASSERT_NONNULL(inner->state.tryGetUnsafe<Readable>());
    return readable.addRef()->pumpTo(kj::mv(sink), end);  // CHECK-MATCH: temporary owner
  }
};

// Case P4, P5, P6: KJ_IF_SOME on StateMachine, free-function Ptr arg, and whenActive without
// co-located canceler (the exact Pipe::pipeLoop writable->sink->end() bug).
struct StateMachineHolder {
  Controller controller;

  kj::Promise<void> pumpIfReadable(kj::Ptr<Sink> sink) {
    TEST_IF_SOME(r, controller.state.tryGetUnsafe<Readable>()) {
      return r->pumpTo(sink, true);  // CHECK-MATCH: StateMachine member 'state'
    }
    return {};
  }

  kj::Promise<void> pumpVariantArg(kj::Ptr<Sink> sink) {
    auto& r = controller.state.getUnsafe<Readable>();
    return freePump(r->getPtr(), sink);  // CHECK-MATCH: StateMachine member 'state'
  }

  kj::Promise<void> whenActiveForgotCanceler() {
    return controller.writeState.whenActive([&](workerd::IoOwn<Writable>& writable) {
      return writable->sink->end();  // CHECK-MATCH: StateMachine member 'writeState'
    });
  }

  kj::Promise<void> evalNowReturnsUnattachedStateBorrow(kj::Ptr<Sink> sink) {
    return kj::evalNow([&]() -> kj::Promise<void> {
      auto& r = controller.state.getUnsafe<Readable>();
      return r->pumpTo(sink, true);  // CHECK-MATCH: StateMachine member 'state'
    });
  }
};

// Case P7, P8, P9, P10: Stack buffers, unattached heap buffer, and temporary heap<T>() / Rc<T>().
struct NonRefcountedWorker {
  kj::Promise<void> run();
};

kj::Rc<Source> getSourceTemporary();

kj::Promise<size_t> readIntoStackBuffer(Source& source) {
  char buf[64]{};
  return source.tryRead(buf, 1, sizeof(buf));  // CHECK-MATCH: local stack buffer 'buf'
}

kj::Promise<size_t> readIntoStackByteAddr(Source& source) {
  char extra = 0;
  return source.tryRead(&extra, 1, 1);  // CHECK-MATCH: local stack buffer 'extra'
}

kj::Promise<void> temporaryHeapOwner() {
  return kj::heap<NonRefcountedWorker>()->run();  // CHECK-MATCH: temporary owner
}

kj::Promise<void> temporaryHeapOwnerStoredBeforeAwait() {
  auto p = kj::heap<NonRefcountedWorker>()->run();  // CHECK-MATCH: temporary owner
  co_await p;
}

kj::Promise<void> temporaryReturnedRc(kj::Ptr<Sink> sink) {
  return getSourceTemporary()->pumpTo(sink, true);  // CHECK-MATCH: temporary owner
}

kj::Promise<size_t> unattachedHeapArray(Source& source) {
  auto tempBuffer = kj::heapArray<char>(64);
  return source.tryRead(
      tempBuffer.begin(), 1, tempBuffer.size());  // CHECK-MATCH: local owner 'tempBuffer'
}

}  // namespace fixtures
