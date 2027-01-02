// Copyright (c) 2017-2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Negative fixtures for workerd-promise-borrow: no line in this file may
// produce a diagnostic. See clang-tidy-test.sh.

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
class Weak {};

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
template <typename T>
NullableValue<Ptr<T>> readMaybe(Weak<T>& w);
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

template <typename F>
auto evalNow(F&& f) -> decltype(f()) {
  return f();
}

class Canceler {
 public:
  template <typename T>
  Promise<T> wrap(Promise<T> p) {
    return p;
  }
};

class StickyFlag {
 public:
  Promise<void> whenSignaled();
};

template <typename T>
class ForkedPromise {
 public:
  Promise<T> addBranch();
};

}  // namespace kj

namespace capnp {
class Capability {
 public:
  class Client {};
};
}  // namespace capnp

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
};

template <typename Active, typename... Rest>
class StateMachine {
 public:
  template <typename S>
  kj::Maybe<S&> tryGetUnsafe();
  template <typename F>
  auto whenActive(F&& fn) -> decltype(fn(*static_cast<Active*>(nullptr)));
};

}  // namespace workerd

namespace fixtures {

class Sink: public kj::PtrTarget {
 public:
  kj::Promise<void> end();
  kj::Ptr<Sink> getPtr();
};

class Source: public kj::Refcounted, public kj::PtrTarget {
 public:
  kj::Promise<void> pumpTo(kj::Ptr<Sink> sink, bool end);
  kj::Promise<size_t> tryRead(void* buffer, size_t minBytes, size_t maxBytes);
  kj::Rc<Source> addRef();
};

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

// N1: Fixed PipeLocked::tryPumpTo with pumpSource = readable.addRef() + .attach().
struct FixedPipeLocked {
  kj::Ptr<Controller> inner;
  workerd::IoOwn<kj::Canceler> pumpCanceler;

  kj::Maybe<kj::Promise<void>> tryPumpTo(kj::Ptr<Sink> sink, bool end) {
    auto& readable = TEST_ASSERT_NONNULL(inner->state.tryGetUnsafe<Readable>());
    auto pumpSource = readable.addRef();
    auto pump =
        workerd::IoContext::current().waitForDeferredProxy(pumpSource->pumpTo(kj::mv(sink), end));
    return (*pumpCanceler).wrap(pump.attach(kj::mv(pumpSource)));
  }
};

// N2: Co-located canceler inside the unwrapped variant (WritableStreamInternalController pattern).
struct CoLocatedCanceler {
  kj::Promise<void> closeWritable(Controller& c) {
    return c.writeState.whenActive([&](workerd::IoOwn<Writable>& writable) {
      return writable->canceler.wrap(writable->sink->end());
    });
  }
};

// N3: Variant unwrap consumed locally via co_await or .wait(ws).
kj::Promise<void> awaitedInCoroutine(Controller& c, kj::Ptr<Sink> sink) {
  auto& readable = TEST_ASSERT_NONNULL(c.state.tryGetUnsafe<Readable>());
  co_await readable->pumpTo(sink, true);
}

void waitedWithScope(Controller& c, kj::Ptr<Sink> sink, kj::WaitScope& ws) {
  auto& readable = TEST_ASSERT_NONNULL(c.state.tryGetUnsafe<Readable>());
  readable->pumpTo(sink, true).wait(ws);
}

// N4: Local heap buffer + Rc source owned by kj::evalNow chain (ReadableStreamInternalController::read).
kj::Promise<size_t> evalNowOwnedRead(Controller& c) {
  auto& readable = TEST_ASSERT_NONNULL(c.state.tryGetUnsafe<Readable>());
  auto tempBuffer = kj::heapArray<char>(64);
  auto readSource = readable.addRef();
  return kj::evalNow([&]() -> kj::Promise<size_t> {
    return readSource->tryRead(tempBuffer.begin(), 1, tempBuffer.size())
        .then([tempBuffer = kj::mv(tempBuffer)]() mutable {
      (void)tempBuffer;
    }).attach(kj::mv(readSource));
  });
}

// N5: Weak lookup that attaches addRef() to the returned promise.
kj::Promise<void> weakWithAttach(kj::Weak<Source>& weak, kj::Ptr<Sink> sink) {
  TEST_IF_SOME(src, weak) {
    return src->pumpTo(sink, true).attach(src->addRef());
  }
  return {};
}

// N6: Local exclusive owner moved alongside the returned promise.
struct NonRefcountedServer {
  kj::Promise<void> listen();
};

struct RunningServer {
  kj::Own<NonRefcountedServer> server;
  kj::Promise<void> task;
};

RunningServer startServer() {
  auto server = kj::heap<NonRefcountedServer>();
  auto task = server->listen();
  return RunningServer{kj::mv(server), kj::mv(task)};
}

// N7: Direct (non-variant, non-optional) member delegation.
struct StreamDecorator {
  kj::Own<Source> inner;
  kj::Promise<void> pumpTo(kj::Ptr<Sink> sink, bool end) {
    return inner->pumpTo(kj::mv(sink), end);
  }
};

// N8: Self-retaining handles (Cap'n Proto Client, ForkedPromise, StickyFlag) inside Maybe members.
struct MyRpcClient: public capnp::Capability::Client {
  kj::Promise<void> callRpc();
};

struct HandleHolder {
  kj::Maybe<MyRpcClient> maybeClient;
  kj::Maybe<kj::ForkedPromise<void>> maybeForked;
  kj::Maybe<kj::StickyFlag> maybeFlag;

  kj::Promise<void> callClient() {
    TEST_IF_SOME(c, maybeClient) {
      return c.callRpc();
    }
    TEST_IF_SOME(f, maybeForked) {
      return f.addBranch();
    }
    TEST_IF_SOME(flag, maybeFlag) {
      return flag.whenSignaled();
    }
    return {};
  }
};

// N9: Callee whose visible definition self-attaches addRef().
struct SelfRetainingSession: public kj::Refcounted {
  kj::Rc<SelfRetainingSession> addRef();
  kj::Promise<void> innerStep();
  kj::Promise<void> runStep() {
    return innerStep().attach(addRef());
  }
};

struct SessionHolder {
  kj::Maybe<kj::Rc<SelfRetainingSession>> maybeSession;
  kj::Promise<void> step() {
    TEST_IF_SOME(s, maybeSession) {
      return s->runStep();
    }
    return {};
  }
};

// N10: Temporary owner consumed within the same full-expression via co_await or .wait(ws).
struct TempWorker {
  kj::Promise<void> run();
};

kj::Promise<void> awaitTempOwnerSameFullExpr() {
  co_await kj::heap<TempWorker>()->run();
}

void waitTempOwnerSameFullExpr(kj::WaitScope& ws) {
  kj::heap<TempWorker>()->run().wait(ws);
}

}  // namespace fixtures
