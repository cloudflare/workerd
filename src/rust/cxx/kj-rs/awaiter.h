#pragma once

#include "kj-rs/executor-guarded.h"
#include "kj-rs/linked-group.h"
#include "kj-rs/waker.h"

#include <kj/debug.h>

namespace kj_rs {

// =======================================================================================
// Opaque Rust types
//
// The following types are defined in lib.rs, and thus in lib.rs.h. lib.rs.h depends on our C++
// headers, including awaiter.h (the file you're currently reading), so we forward-declare some types
// here for use in the C++ headers.

// Wrapper around an `&std::task::Waker`, passed to `RustPromiseAwaiter::poll()`. This indirection
// is required because cxx-rs does not permit us to expose opaque Rust types to C++ defined outside
// of our own crate, like `std::task::Waker`.
struct WakerRef;

// Wrapper around an `Option<std::task::Waker>`. RustPromiseAwaiter calls `set()` with the WakerRef
// passed to `poll()` if RustPromiseAwaiter is unable to find an optimized path for awaiting its
// Promise. Later on, when its Promise becomes ready, RustPromiseAwaiter will use OptionWaker to
// call wake the wrapped Waker.
//
// Otherwise, if RustPromiseAwaiter finds an optimized path for awaiting its Promise, it calls
// `set_none()` on the OptionWaker to ensure it's empty.
struct OptionWaker;

// =======================================================================================
// RustPromiseAwaiter

// RustPromiseAwaiter allows Rust `async` blocks to `.await` KJ promises. Rust code creates one in
// the block's storage at the point where the `.await` expression is evaluated, similar to how
// `kj::_::PromiseAwaiter` is created in the KJ coroutine frame when C++ `co_await`s a promise.
//
// To elaborate, RustPromiseAwaiter is part of the IntoFuture trait implementation for the
// OwnPromiseNode class, and `.await` expressions implicitly call `.into_future()`. So,
// RustPromiseAwaiter can be thought of a "Promise-to-Future" adapter. This also means that
// RustPromiseAwaiter can be constructed outside of `.await` expressions, and potentially _not_
// driven to complete readiness. Our implementation must be able to handle this case.
//
// Rust knows how big RustPromiseAwaiter is because we generate a Rust type of equal size and
// alignment using bindgen. See inside awaiter.c++ for a static_assert to remind us to re-run
// bindgen.
//
// RustPromiseAwaiter has two base classes: KJ Event, and a LinkedObject template instantiation. We
// use the Event to discover when our wrapped Promise is ready. Our Event fire() implementation
// records the fact that we are done, then wakes our Waker or arms the FuturePollEvent, if we
// have one. We access the FuturePollEvent via our LinkedObject base class mixin. It gives us the
// ability to store a weak reference to the FuturePollEvent, if we were last polled by one.
//
// Cancellation: Dropping the RustPromiseAwaiter destroys its OwnPromiseNode, cancelling the
// wrapped KJ promise. If the RustPromiseAwaiter was never constructed, Rust's OwnPromiseNode::drop()
// cancels the promise directly.
class RustPromiseAwaiter final: public kj::_::Event,
                                public LinkedObject<FuturePollEvent, RustPromiseAwaiter> {
 public:
  // The Rust code which constructs RustPromiseAwaiter passes us a pointer to a OptionWaker, which can
  // be thought of as a Rust-native component RustPromiseAwaiter. Its job is to hold a clone of
  // of any non-KJ Waker that we are polled with, and forward calls to `wake()`. Ideally, we could
  // store the clone of the Waker ourselves (it's just two pointers) on the C++ side, so the
  // lifetime safety is more obvious. But, storing a reference works for now.
  RustPromiseAwaiter(
      OptionWaker& optionWaker, OwnPromiseNode node, kj::SourceLocation location = {});
  ~RustPromiseAwaiter() noexcept(false);
  KJ_DISALLOW_COPY_AND_MOVE(RustPromiseAwaiter);

  // -------------------------------------------------------
  // kj::_::Event API

  void fire() override;
  void traceEvent(kj::_::TraceBuilder& builder) override;

  // Helper for FuturePollEvent to report what promise it's waiting on.
  void tracePromise(kj::_::TraceBuilder& builder, bool stopAtNextEvent);

  // -------------------------------------------------------
  // API exposed to Rust code
  //
  // Additionally, see GuardedRustPromiseAwaiter below, which mediates access to this API.

  // Poll this Promise for readiness.
  //
  // If the Waker is a KjWaker, you may pass the KjWaker pointer as a second parameter. This may
  // allow the implementation of `poll()` to optimize the wake by arming a KJ Event directly when
  // the wrapped Promise becomes ready.
  //
  // If the Waker is not a KjWaker, the `maybeKjWaker` pointer argument must be nullptr.
  bool poll(const WakerRef& waker, const KjWaker* maybeKjWaker);

  // Release ownership of the OwnPromiseNode. Asserts if called before the Promise is ready; that
  // is, `poll()` must have returned true prior to calling `take_own_promise_node()`.
  OwnPromiseNode take_own_promise_node();

 private:
  // The Rust code which instantiates RustPromiseAwaiter does so with a OptionWaker object right
  // next to the RustPromiseAwaiter, such that it is dropped after RustPromiseAwaiter. Thus, our
  // reference to our OptionWaker is stable. We use the OptionWaker to (optionally) store a clone of
  // the Waker with which we were last polled.
  //
  // When we wake our enclosing Future, either with the FuturePollEvent or with OptionWaker, we
  // nullify this Maybe. Therefore, this Maybe being kj::none means our OwnPromiseNode is ready, and
  // it is safe to call `node->get()` on it.
  kj::Maybe<OptionWaker&> maybeOptionWaker;

  kj::UnwindDetector unwindDetector;
  OwnPromiseNode node;
};

// We force Rust to call our `poll()` overloads using this ExecutorGuarded wrapper around the actual
// RustPromiseAwaiter class. This allows us to assume all calls that reach RustPromiseAwaiter itself
// are on the correct thread.
struct GuardedRustPromiseAwaiter: ExecutorGuarded<RustPromiseAwaiter> {
  // We need to inherit constructors or else placement-new will try to aggregate-initialize us.
  using ExecutorGuarded<RustPromiseAwaiter>::ExecutorGuarded;

  bool poll(const WakerRef& waker, const KjWaker* maybeKjWaker) {
    return get().poll(waker, maybeKjWaker);
  }
  OwnPromiseNode take_own_promise_node() {
    return get().take_own_promise_node();
  }
};

void guarded_rust_promise_awaiter_new_in_place(
    GuardedRustPromiseAwaiter*, OptionWaker*, OwnPromiseNode);
void guarded_rust_promise_awaiter_drop_in_place(GuardedRustPromiseAwaiter*);

// =======================================================================================
// FuturePollEvent

// Base class for `FutureAwaiter<F>`. `FutureAwaiter<F>` implements the type-specific
// `Event::fire()` override which actually polls the Future; this class implements all other base
// class virtual functions.
//
// A FuturePollEvent contains an optional ArcWakerPromiseAwaiter and a list of zero or more
// RustPromiseAwaiters. These "sub-Promise awaiters" all wrap a KJ Promise of some sort, and arrange
// to arm the FuturePollEvent when their Promises become ready.
//
// The PromiseNode base class is a hack to implement async tracing. That is, we only implement the
// `tracePromise()` function, and decide which Promise to trace into if/when the coroutine calls our
// `tracePromise()` implementation. This primarily makes the lifetimes easier to manage: our
// RustPromiseAwaiter LinkedObjects have independent lifetimes from the FuturePollEvent, so we
// mustn't leave references to them, or their members, lying around in the Coroutine class.
class FuturePollEvent: public kj::_::PromiseNode,
                       public kj::_::Event,
                       public LinkedGroup<FuturePollEvent, RustPromiseAwaiter> {
 public:
  FuturePollEvent(kj::SourceLocation location = {}): Event(location) {}

  // -------------------------------------------------------
  // PromiseNode API
  //
  // HACK: We only implement this interface for `tracePromise()`, which is the only function
  // CoroutineBase uses on its `promiseNodeForTrace` reference.

  void tracePromise(kj::_::TraceBuilder& builder, bool stopAtNextEvent) override;

 protected:
  // PollScope is a LazyArcWaker which is associated with a specific FuturePollEvent, allowing
  // optimized Promise `.await`s. Additionally, PollScope's destructor arranges to await any
  // ArcWaker promise which was lazily created.
  //
  // Used by FutureAwaiter<T>, our derived class.
  class PollScope;

  // Protected so test fixtures can inject a notification promise. They enter polling through
  // PollScope, so enterPollScope() does not need the same access.
  void exitPollScope(kj::Maybe<kj::Promise<void>> maybeLazyArcWakerPromise);
  void exitPollScope(LazyArcWaker::ResetWithWakerResult result);

  // If a reusable ArcWaker is cached and its cross-thread fulfiller has not been consumed,
  // returns it so the caller can poll directly with it (zero allocations, zero locks, stable
  // Waker::will_wake() identity). Otherwise drops any consumed waker and returns nullptr.
  const ArcWaker* tryPrepareCachedWaker() noexcept;

 private:
  // Private API for PollScope.
  void enterPollScope() noexcept;

  // Declaration order matters: `arcWakerPromise` must be destroyed BEFORE `cachedWaker` so
  // ArcWakerPromiseNode::destroy() revokes `event` before the FuturePollEvent finishes tearing
  // down.
  kj::Maybe<kj::Arc<const ArcWaker>> cachedWaker;
  kj::Maybe<OwnPromiseNode> arcWakerPromise;
};

class FuturePollEvent::PollScope: public LazyArcWaker {
 public:
  // `futurePollEvent` is the FuturePollEvent responsible for calling `Future::poll()`, and must
  // outlive this PollScope.
  PollScope(FuturePollEvent& futurePollEvent);
  ~PollScope() noexcept(false);
  KJ_DISALLOW_COPY_AND_MOVE(PollScope);

  // The Event which is using this PollScope to poll() a Future. Waking this FuturePollEvent's
  // PollScope arms this Event (possibly via a cross-thread promise fulfiller). We also arm the
  // Event directly in the RustPromiseAwaiter class, to more optimally `.await` KJ Promises from
  // within Rust. If the current thread's kj::Executor is not the same as the one which owns the
  // FuturePollEvent, this function returns kj::none.
  kj::Maybe<FuturePollEvent&> tryGetFuturePollEvent() const override;

 private:
  struct FuturePollEventHolder {
    FuturePollEvent& futurePollEvent;
  };
  ExecutorGuarded<FuturePollEventHolder> holder;
};

// =======================================================================================
// FutureAwaiter

template <typename F>
concept Future = requires(F f) {
  typename F::Output;
  {
    f.poll(kj::instance<const KjWaker&>(),
        kj::instance<typename ::kj::_::ExceptionOr<typename F::Output>&>())
  } -> std::same_as<void>;
};

// FutureAwaiter<T> is a Future poll() Event, and is the inner implementation of our co_await
// syntax. It wraps a Future and captures a reference to its enclosing KJ coroutine, arranging
// to continuously call `Future::poll()` on the KJ event loop until the Future produces a
// result, after which it arms the enclosing KJ coroutine's Event.
//
// Cancellation: Destroying the FutureAwaiter drops the Rust Future, which transitively drops
// any sub-Futures and their OwnPromiseNodes, cancelling the corresponding KJ sub-promises.
template <Future F>
class FutureAwaiter final: public FuturePollEvent {
 public:
  FutureAwaiter(F future, kj::SourceLocation location = {})
      : FuturePollEvent(location),
        future(kj::mv(future)) {}
  ~FutureAwaiter() noexcept(false) {}
  KJ_DISALLOW_COPY_AND_MOVE(FutureAwaiter);

  // -------------------------------------------------------
  // Event API

  void traceEvent(kj::_::TraceBuilder& builder) override {
    // Just defer to our enclosing Coroutine. It will immediately call our CoAwaitWaker's
    // `tracePromise()` implementation.
    onReadyEvent.traceEvent(builder);
  }

  void get(kj::_::ExceptionOrValue& output) noexcept override {
    output.as<typename F::Output>() = kj::mv(result);
  }

  void destroy() override {
    freePromise(this);
  }

  void onReady(kj::_::Event* event) noexcept override {
    onReadyEvent.init(event);
    poll();
  }

 private:
  void fire() override {
    poll();
  }

  // Poll the wrapped Future and arm the event if future is ready.
  void poll() {
    if (isDone()) return;

    if (const auto* waker = tryPrepareCachedWaker()) {
      // Reuse the cached ArcWaker from an earlier suspension: zero heap allocations, zero mutex
      // locks, and identical Waker identity so Rust's Waker::will_wake() succeeds without cloning.
      // Rust's Waker::from() adopts one refcount and releases it via drop() before poll() returns.
      waker->clone();
      future.poll(*waker, result);
      if (isDone()) {
        onReadyEvent.arm();
      }
      return;
    }

    {
      PollScope pollScope(*this);

      future.poll(pollScope, result);
      if (isDone()) {
        onReadyEvent.arm();
      }
    }
  }

  bool isDone() const {
    return result.value != kj::none || result.exception != kj::none;
  }

  F::ExceptionOrValue result;
  F future;
  OnReadyEvent onReadyEvent;
};

}  // namespace kj_rs
