#include "kj-rs-demo/lib.rs.h"
#include "kj-rs-demo/test-promises.h"
#include "kj-rs/awaiter.h"
#include "kj-rs/future.h"
#include "kj-rs/waker.h"

#include <sys/types.h>

#include <kj/test.h>

#include <atomic>
#include <thread>

namespace kj_rs_demo {
namespace {

KJ_TEST("re-polling cancels an unready waker promise without consuming its result") {
  kj::EventLoop loop;
  kj::WaitScope waitScope(loop);

  struct UnreadyPromise final: kj::_::PromiseNode {
    UnreadyPromise(bool& consumed, bool& canceled): consumed(consumed), canceled(canceled) {}
    void onReady(kj::_::Event*) noexcept override {}
    void get(kj::_::ExceptionOrValue&) noexcept override {
      consumed = true;
    }
    void destroy() override {
      canceled = true;
      freePromise(this);
    }
    void tracePromise(kj::_::TraceBuilder&, bool) override {}
    bool& consumed;
    bool& canceled;
  };

  struct PollEvent final: kj_rs::FuturePollEvent {
    void awaitWake(kj::Promise<void> promise) {
      exitPollScope(kj::mv(promise));
    }
    void poll() {
      PollScope scope(*this);
      scope.drop();
    }
    void onReady(kj::_::Event*) noexcept override {}
    void get(kj::_::ExceptionOrValue&) noexcept override {}
    void destroy() override {}
    void fire() override {}
    void traceEvent(kj::_::TraceBuilder&) override {}
  };

  bool consumed = false;
  bool canceled = false;
  PollEvent event;
  event.awaitWake(kj::_::PromiseNode::to<kj::Promise<void>>(
      kj::_::allocPromise<UnreadyPromise>(consumed, canceled)));
  event.poll();
  KJ_EXPECT(canceled);
  KJ_EXPECT(!consumed);
}

KJ_TEST("a joined KJ promise can re-poll Rust before cross-thread wake dispatch") {
  kj::EventLoop loop;
  kj::WaitScope waitScope(loop);

  // Readiness probes must not directly re-poll Rust and replace the waker being tested.
  auto promise = new_joined_waker_future_void().eagerlyEvaluate(nullptr);
  KJ_EXPECT(!promise.poll(waitScope));
  KJ_DEFER(clear_retained_waker());

  fulfill_stored_promise();
  // Dispatch RustPromiseAwaiter, which directly arms the shared FuturePollEvent.
  loop.run(1);

  start_retained_wake();
  KJ_DEFER(join_retained_wake());
  // run() dispatches queued events without polling the cross-thread executor.
  loop.run(1);
  KJ_EXPECT(!promise.poll(waitScope));

  // The KJ-driven re-poll installed a replacement waker, which must still work.
  complete_joined_waker_future();
  KJ_ASSERT(promise.poll(waitScope));
  promise.wait(waitScope);
}

KJ_TEST("polling pending future") {
  kj::EventLoop loop;
  kj::WaitScope waitScope(loop);

  kj::Promise<void> promise = new_pending_future_void();
  KJ_EXPECT(!promise.poll(waitScope));
}

KJ_TEST("C++ KJ coroutine can co_await rust ready void future") {
  kj::EventLoop loop;
  kj::WaitScope waitScope(loop);

  []() -> kj::Promise<void> { co_await new_ready_future_void(); }().wait(waitScope);
}

KJ_TEST("C++ KJ coroutines can co_await Rust Futures") {
  kj::EventLoop loop;
  kj::WaitScope waitScope(loop);

  []() -> kj::Promise<void> {
    co_await new_ready_future_void();
    co_await new_waking_future_void(CloningAction::None, WakingAction::WakeByRefSameThread);
  }().wait(waitScope);
}

KJ_TEST("c++ can receive synchronous wakes during poll()") {
  kj::EventLoop loop;
  kj::WaitScope waitScope(loop);

  struct Actions {
    CloningAction cloningAction;
    WakingAction wakingAction;
  };

  for (auto testCase: std::initializer_list<Actions>{
         {CloningAction::None, WakingAction::WakeByRefSameThread},
         {CloningAction::None, WakingAction::WakeByRefBackgroundThread},
         {CloningAction::CloneSameThread, WakingAction::WakeByRefSameThread},
         {CloningAction::CloneSameThread, WakingAction::WakeByRefBackgroundThread},
         {CloningAction::CloneBackgroundThread, WakingAction::WakeByRefSameThread},
         {CloningAction::CloneBackgroundThread, WakingAction::WakeByRefBackgroundThread},
         {CloningAction::CloneSameThread, WakingAction::WakeSameThread},
         {CloningAction::CloneSameThread, WakingAction::WakeBackgroundThread},
         {CloningAction::CloneBackgroundThread, WakingAction::WakeSameThread},
         {CloningAction::CloneBackgroundThread, WakingAction::WakeBackgroundThread},
         {CloningAction::WakeByRefThenCloneSameThread, WakingAction::WakeSameThread},
       }) {
    auto waking = new_waking_future_void(testCase.cloningAction, testCase.wakingAction);
    KJ_EXPECT(waking.poll(waitScope));
    waking.wait(waitScope);
  }
}

KJ_TEST("RustPromiseAwaiter: Rust can .await KJ promises under a co_await") {
  kj::EventLoop loop;
  kj::WaitScope waitScope(loop);

  []() -> kj::Promise<void> { co_await new_layered_ready_future_void(); }().wait(waitScope);
}

KJ_TEST("RustPromiseAwaiter: Rust can poll() multiple promises under a single "
        "co_await") {
  kj::EventLoop loop;
  kj::WaitScope waitScope(loop);

  []() -> kj::Promise<void> { co_await new_naive_select_future_void(); }().wait(waitScope);
}

// TODO(someday): Similar to "Rust can poll() multiple promises ...", but poll() until all are ready.

KJ_TEST("RustPromiseAwaiter: PromiseFuture survives coroutine death and re-links") {
  // A PromiseFuture (containing a RustPromiseAwaiter) is polled under coroutine A, linking the
  // RustPromiseAwaiter to A's FuturePollEvent. Coroutine A completes and is destroyed, severing
  // the link. The promise is fulfilled, then coroutine B polls the same PromiseFuture. The
  // RustPromiseAwaiter re-links to B's FuturePollEvent before fire() runs (because coroutine B's
  // initial poll is synchronous), so fire() arms B's FuturePollEvent normally.
  kj::EventLoop loop;
  kj::WaitScope waitScope(loop);

  // Phase 1: coroutine A polls the fulfillable promise once, stashes the PromiseFuture.
  []() -> kj::Promise<void> { co_await poll_and_stash_promise_future(); }().wait(waitScope);
  // Coroutine A and its FuturePollEvent are now destroyed.

  // Fulfill the promise. The RustPromiseAwaiter's fire() event is armed but hasn't run yet.
  fulfill_stored_promise();

  // Phase 2: coroutine B retrieves the stashed PromiseFuture and awaits it. B's initial poll
  // re-links the RustPromiseAwaiter to B's FuturePollEvent before the event loop turns.
  []() -> kj::Promise<void> { co_await unstash_and_await_promise_future(); }().wait(waitScope);
}

KJ_TEST("RustPromiseAwaiter: PromiseFuture survives coroutine death, fire() with no waker") {
  // Same scenario as above, but the event loop turns between fulfill and coroutine B, so fire()
  // runs while the RustPromiseAwaiter has no linked FuturePollEvent and an empty OptionWaker.
  // fire()'s wake_if_some() handles this gracefully; the KJ_DEFER sets maybeOptionWaker to
  // kj::none, so coroutine B's poll() sees the promise is ready.
  kj::EventLoop loop;
  kj::WaitScope waitScope(loop);

  []() -> kj::Promise<void> { co_await poll_and_stash_promise_future(); }().wait(waitScope);

  fulfill_stored_promise();

  // Force the event loop to turn, processing fire() before coroutine B polls.
  kj::evalLater([]() {}).wait(waitScope);

  []() -> kj::Promise<void> { co_await unstash_and_await_promise_future(); }().wait(waitScope);
}

KJ_TEST("RustPromiseAwaiter: Rust can poll() KJ promises with non-KJ Wakers") {
  kj::EventLoop loop;
  kj::WaitScope waitScope(loop);

  []() -> kj::Promise<void> { co_await new_wrapped_waker_future_void(); }().wait(waitScope);
}

KJ_TEST("co_awaiting a fallible future from C++ can throw") {
  kj::EventLoop loop;
  kj::WaitScope waitScope(loop);

  []() -> kj::Promise<void> {
    kj::Maybe<kj::Exception> maybeException;
    try {
      co_await new_errored_future_void();
    } catch (...) {
      maybeException = kj::getCaughtExceptionAsKj();
    }
    auto& exception = KJ_ASSERT_NONNULL(maybeException, "should have thrown");
    KJ_EXPECT(exception.getDescription() == "test error");
  }().wait(waitScope);
}

KJ_TEST("co_awaiting a KjError future from C++ can throw with proper exception type") {
  kj::EventLoop loop;
  kj::WaitScope waitScope(loop);

  []() -> kj::Promise<void> {
    kj::Maybe<kj::Exception> maybeException;
    try {
      co_await new_kj_errored_future_void();
    } catch (...) {
      maybeException = kj::getCaughtExceptionAsKj();
    }
    auto& exception = KJ_ASSERT_NONNULL(maybeException, "should have thrown");
    KJ_EXPECT(exception.getDescription() == "test error");
    KJ_EXPECT(exception.getType() == kj::Exception::Type::OVERLOADED);
  }().wait(waitScope);
}

KJ_TEST(".awaiting a Promise<T> from Rust can produce an Err Result") {
  kj::EventLoop loop;
  kj::WaitScope waitScope(loop);

  []() -> kj::Promise<void> { co_await new_error_handling_future_void_infallible(); }().wait(
           waitScope);
}

KJ_TEST("Rust can await Promise<int32_t>") {
  kj::EventLoop loop;
  kj::WaitScope waitScope(loop);

  []() -> kj::Promise<void> { co_await new_promise_i32_awaiting_future_void(); }().wait(waitScope);
}

KJ_TEST("C++ can await BoxFuture<i32>") {
  kj::EventLoop loop;
  kj::WaitScope waitScope(loop);

  []() -> kj::Promise<void> { KJ_EXPECT(co_await new_ready_future_i32(123) == 123); }().wait(
           waitScope);
}

KJ_TEST("C++ can receive asynchronous wakes after poll()") {
  kj::EventLoop loop;
  kj::WaitScope waitScope(loop);

  auto promise = new_threaded_delay_future_void();
  // It's not ready yet.
  KJ_EXPECT(!promise.poll(waitScope));
  // But later it is.
  promise.wait(waitScope);
}

KJ_TEST("retained Rust waker is harmless after future cancellation") {
  kj::EventLoop loop;
  kj::WaitScope waitScope(loop);

  auto promise = new_retained_waker_future_void();
  KJ_EXPECT(!promise.poll(waitScope));
  KJ_DEFER(clear_retained_waker());

  // Destroy the FuturePollEvent while Rust still retains its waker.
  { auto dropped = kj::mv(promise); }

  // Preserve the retained waker while waking a clone, ensuring the underlying
  // cross-thread notification remains queued until the event loop polls.
  wake_retained_waker_from_background_thread();
  waitScope.poll();
}

KJ_TEST("Work before poll") {
  kj::EventLoop loop;
  kj::WaitScope waitScope(loop);

  uint64_t val = 0;
  // It should be possible for rust function to do work before returning the future
  // even if we don't poll or cancel it.
  auto promise = work_before_poll(val);
  KJ_EXPECT(val == 42);
}

// =======================================================================================
// Panic tests

// The exception that `promise` rejects with.
template <typename T>
kj::Exception expectRejected(kj::Promise<T> promise, kj::WaitScope& waitScope) {
  kj::Maybe<kj::Exception> maybeException;
  try {
    promise.wait(waitScope);
  } catch (...) {
    maybeException = kj::getCaughtExceptionAsKj();
  }
  return kj::mv(KJ_ASSERT_NONNULL(maybeException, "should have rejected"));
}

KJ_TEST("a fallible Rust future that panics while polled rejects its promise") {
  kj::EventLoop loop;
  kj::WaitScope waitScope(loop);

  auto exception = expectRejected(new_panicking_future_void(), waitScope);
  KJ_EXPECT(exception.getType() == kj::Exception::Type::FAILED);
  KJ_EXPECT(exception.getDescription() == "panic in Rust future: fallible future panicked",
      exception.getDescription());
}

KJ_TEST("a Rust future whose output is not a Result rejects its promise when it panics") {
  kj::EventLoop loop;
  kj::WaitScope waitScope(loop);

  auto exception = expectRejected(new_panicking_future_i32(), waitScope);
  KJ_EXPECT(exception.getType() == kj::Exception::Type::FAILED);
  KJ_EXPECT(
      exception.getDescription() == "panic in Rust future: infallible future panicked with 42",
      exception.getDescription());
}

KJ_TEST("a Rust future that panics when polled again from the event loop rejects its promise") {
  kj::EventLoop loop;
  kj::WaitScope waitScope(loop);

  auto promise = new_awaiting_then_panicking_future_void();
  // The first poll leaves the future waiting for the KJ promise it awaits.
  KJ_EXPECT(!promise.poll(waitScope));
  fulfill_stored_promise();
  auto exception = expectRejected(kj::mv(promise), waitScope);
  KJ_EXPECT(exception.getType() == kj::Exception::Type::FAILED);
  KJ_EXPECT(exception.getDescription() == "panic in Rust future: future panicked after awaiting",
      exception.getDescription());
}

KJ_TEST("a Rust future that panics when cancelled logs the panic") {
  kj::EventLoop loop;
  kj::WaitScope waitScope(loop);

  {
    auto promise = new_panicking_on_drop_future_void();
    KJ_EXPECT(!promise.poll(waitScope));
    KJ_EXPECT_LOG(ERROR, "panic in Rust future destructor: future panicked while dropped");
    { auto dropped = kj::mv(promise); }
  }

  // The event loop still runs futures.
  KJ_EXPECT(new_ready_future_i32(7).wait(waitScope) == 7);
}

// TODO(someday): More test cases.
//   - Standalone ArcWaker tests. Ensure Rust calls ArcWaker destructor when we expect.
//   - Throwing an exception from PromiseNode functions, including destructor.

// =======================================================================================
// Cancellation tests
//
// In both KJ and Rust, dropping a promise/future synchronously cancels the underlying work. These
// tests verify that cancellation propagates correctly across the Rust/C++ async FFI boundary using
// a "cancellation-detecting promise" that increments a counter when destroyed.

KJ_TEST("Cancellation: drop never-polled Rust future") {
  // Dropping a kj::Promise wrapping a Rust future that was never polled should not crash. Since the
  // future was never polled, the Rust async function body was never entered, so no sub-promises
  // exist to cancel.
  kj::EventLoop loop;
  kj::WaitScope waitScope(loop);

  { auto promise = new_future_awaiting_cancellable_promise(); }
}

KJ_TEST("Cancellation: C++ dropping promise cancels Rust future's awaited KJ promise") {
  // When C++ drops a kj::Promise wrapping a Rust future that is currently .awaiting a KJ promise,
  // the cancellation should propagate through the Rust future to the inner KJ promise.
  kj::EventLoop loop;
  kj::WaitScope waitScope(loop);

  reset_cancellation_counter();

  {
    auto promise = new_future_awaiting_cancellable_promise();
    // Poll once to enter the Rust async function and suspend at the .await.
    KJ_EXPECT(!promise.poll(waitScope));
    KJ_EXPECT(get_cancellation_counter() == 0);
  }

  KJ_EXPECT(get_cancellation_counter() == 1);
}

KJ_TEST("Cancellation: propagates to current .await point in multi-step Rust future") {
  // A Rust future that has completed one .await and is suspended at a second should only cancel the
  // second sub-promise. The first has already completed and been consumed.
  kj::EventLoop loop;
  kj::WaitScope waitScope(loop);

  reset_cancellation_counter();

  {
    auto promise = new_two_step_cancellable_future();
    // Poll until the first step (coroutine promise) completes and the future suspends at the
    // second step (cancellation-detecting promise).
    KJ_EXPECT(!promise.poll(waitScope));
    KJ_EXPECT(get_cancellation_counter() == 0);
  }

  KJ_EXPECT(get_cancellation_counter() == 1);
}

KJ_TEST("Cancellation: Rust select cancels losing branch's KJ promise") {
  // When a Rust select() resolves one branch, the other branch is dropped, which should cancel its
  // KJ promise. This tests Rust-internal cancellation propagating to KJ promises.
  kj::EventLoop loop;
  kj::WaitScope waitScope(loop);

  reset_cancellation_counter();

  []() -> kj::Promise<void> { co_await new_select_with_cancellation(); }().wait(waitScope);

  // The coroutine promise won the select, so the cancellation-detecting promise was dropped.
  KJ_EXPECT(get_cancellation_counter() == 1);
}

KJ_TEST("Cancellation: Rust dropping never-polled KJ promise future") {
  // When Rust creates a PromiseFuture (by calling a C++ async fn) but drops it without ever
  // polling, the OwnPromiseNode is dropped directly by Rust, cancelling the KJ promise.
  kj::EventLoop loop;
  kj::WaitScope waitScope(loop);

  reset_cancellation_counter();

  []() -> kj::Promise<void> { co_await new_drop_cancellable_promise_without_polling(); }().wait(
           waitScope);

  KJ_EXPECT(get_cancellation_counter() == 1);
}

KJ_TEST("a stored waker woken by another KJ event re-polls the bridged future before "
        "later-queued events") {
  // A bridged future's stored waker (what a tokio oneshot or channel holds) woken from another KJ
  // event on the loop thread arms the future's poll event immediately, in KJ event order: the
  // future is re-polled before a KJ event queued after the wake runs -- the same order a
  // kj::PromiseFulfiller gives a waiting coroutine. Before ArcWaker's same-thread arm, the wake
  // went through a cross-thread fulfiller that KJ dispatched only once the loop ran out of
  // runnable events, i.e. after B here. Consumers hand values between bridged futures through
  // stored wakers and rely on the receiver resuming before anything queued later (a teardown
  // continuation, say) can observe the handoff.
  kj::EventLoop loop;
  kj::WaitScope ws(loop);

  auto promise = stash_waker_future();
  KJ_EXPECT(!promise.poll(ws));  // Polled; a waker is stashed.
  auto pollsBeforeWake = stashed_future_poll_count();
  KJ_EXPECT(pollsBeforeWake >= 1);

  uint64_t pollsSeenByB = 0;
  auto a = kj::evalLater([]() { wake_stashed_waker(); }).eagerlyEvaluate(nullptr);
  auto b =
      kj::evalLater([&]() { pollsSeenByB = stashed_future_poll_count(); }).eagerlyEvaluate(nullptr);
  b.wait(ws);

  // A's wake re-polled the future (completing it) before B ran.
  KJ_EXPECT(pollsSeenByB == pollsBeforeWake + 1, pollsSeenByB, pollsBeforeWake);
  promise.wait(ws);
}

KJ_TEST("a retained Rust waker can wake repeatedly after event-loop destruction") {
  {
    kj::EventLoop loop;
    kj::WaitScope ws(loop);
    auto promise = new_retained_waker_future_void();
    KJ_ASSERT(!promise.poll(ws));
  }
  KJ_DEFER(clear_retained_waker());

  wake_retained_waker_from_background_thread();
  wake_retained_waker_from_background_thread();
}

KJ_TEST("a fulfilled retained waker survives destruction of its executor") {
  kj::Arc<const kj_rs::ArcWaker> waker = nullptr;
  {
    kj::EventLoop loop;
    kj::WaitScope ws(loop);
    auto pair = kj_rs::ArcWaker::create(kj::getCurrentThreadExecutor());
    waker = kj::mv(pair.waker);
    waker->wake_by_ref();
    pair.promise.wait(ws);
  }

  waker->wake_by_ref();
}

// =======================================================================================
// Reusable ArcWaker tests

struct ClonedWaker {
  const kj_rs::KjWaker* ptr = nullptr;

  ClonedWaker() = default;
  explicit ClonedWaker(const kj_rs::KjWaker* ptr): ptr(ptr) {}
  ClonedWaker(ClonedWaker&& other) noexcept: ptr(other.ptr) {
    other.ptr = nullptr;
  }
  ClonedWaker& operator=(ClonedWaker&& other) noexcept {
    if (this != &other) {
      reset();
      ptr = other.ptr;
      other.ptr = nullptr;
    }
    return *this;
  }
  KJ_DISALLOW_COPY(ClonedWaker);

  ~ClonedWaker() {
    reset();
  }

  void reset() {
    if (ptr != nullptr) {
      ptr->drop();
      ptr = nullptr;
    }
  }

  void wake() {
    KJ_ASSERT(ptr != nullptr);
    auto* p = ptr;
    ptr = nullptr;
    p->wake();
  }

  void wakeByRef() const {
    KJ_ASSERT(ptr != nullptr);
    ptr->wake_by_ref();
  }
};

template <typename PollFn>
struct CallbackFuture {
  using Output = kj::_::Void;
  using ExceptionOrValue = kj::_::ExceptionOr<kj::_::Void>;

  PollFn pollFn;

  void poll(const kj_rs::KjWaker& waker, ExceptionOrValue& output) {
    KJ_DEFER(waker.drop());
    if (pollFn(waker)) {
      output.value = kj::_::Void{};
    }
  }
};

template <typename PollFn>
kj::Promise<void> makeTestFuturePromise(PollFn&& pollFn) {
  using F = CallbackFuture<kj::Decay<PollFn>>;
  return kj::_::PromiseNode::to<kj::Promise<void>>(
      kj::_::allocPromise<kj_rs::FutureAwaiter<F>>(F{kj::fwd<PollFn>(pollFn)}))
      .eagerlyEvaluate(nullptr);
}

KJ_TEST("FuturePollEvent reuses cached ArcWaker across same-thread polls") {
  kj::EventLoop loop;
  kj::WaitScope waitScope(loop);

  kj::Vector<ClonedWaker> wakers;
  kj::uint pollCount = 0;

  auto promise = makeTestFuturePromise([&](const kj_rs::KjWaker& waker) -> bool {
    ++pollCount;
    if (pollCount <= 4) {
      if (pollCount == 3) {
        // Cloning from a background thread while cached must also reuse the same ArcWaker.
        const kj_rs::KjWaker* bgClone = nullptr;
        std::thread([&]() { bgClone = waker.clone(); }).join();
        wakers.add(ClonedWaker(bgClone));
      } else {
        wakers.add(ClonedWaker(waker.clone()));
      }
      return false;
    }
    return true;
  });

  // Poll 1: creates and caches the initial ArcWaker.
  KJ_EXPECT(!promise.poll(waitScope));
  KJ_ASSERT(pollCount == 1);
  KJ_ASSERT(wakers.size() == 1);
  KJ_ASSERT(wakers[0].ptr != nullptr);

  // Polls 2..4: same-thread wakes reuse the exact same ArcWaker instance.
  wakers[0].wakeByRef();
  KJ_EXPECT(!promise.poll(waitScope));
  KJ_ASSERT(pollCount == 2);
  KJ_EXPECT(wakers[1].ptr == wakers[0].ptr);

  // Wake via another KJ event on the loop thread.
  kj::evalLater([&]() { wakers[1].wakeByRef(); }).wait(waitScope);
  KJ_EXPECT(!promise.poll(waitScope));
  KJ_ASSERT(pollCount == 3);
  KJ_EXPECT(wakers[2].ptr == wakers[0].ptr);

  // Consume one clone with wake() on the same thread.
  const auto* savedPtr = wakers[0].ptr;
  wakers[2].wake();
  KJ_EXPECT(!promise.poll(waitScope));
  KJ_ASSERT(pollCount == 4);
  KJ_EXPECT(wakers[3].ptr == savedPtr);

  // Final same-thread wake completes the future.
  wakers[3].wake();
  KJ_EXPECT(promise.poll(waitScope));
  promise.wait(waitScope);
  KJ_EXPECT(pollCount == 5);
}

KJ_TEST("FuturePollEvent replaces cached ArcWaker after cross-thread wake") {
  kj::EventLoop loop;
  kj::WaitScope waitScope(loop);

  ClonedWaker waker1;
  ClonedWaker waker2;
  ClonedWaker waker3;
  kj::uint pollCount = 0;

  auto promise = makeTestFuturePromise([&](const kj_rs::KjWaker& waker) -> bool {
    ++pollCount;
    if (pollCount == 1) {
      waker1 = ClonedWaker(waker.clone());
      return false;
    } else if (pollCount == 2) {
      waker2 = ClonedWaker(waker.clone());
      return false;
    } else if (pollCount == 3) {
      waker3 = ClonedWaker(waker.clone());
      return false;
    }
    return true;
  });

  // Poll 1: creates and caches waker1.
  KJ_EXPECT(!promise.poll(waitScope));
  KJ_ASSERT(pollCount == 1);
  KJ_ASSERT(waker1.ptr != nullptr);

  // Cross-thread wake consumes waker1's fulfiller. Keep waker1 alive so its address cannot be
  // recycled by the allocator when poll 2 creates a replacement.
  std::thread([&]() { waker1.wakeByRef(); }).join();
  KJ_EXPECT(!promise.poll(waitScope));
  KJ_ASSERT(pollCount == 2);
  KJ_ASSERT(waker2.ptr != nullptr);
  KJ_EXPECT(waker2.ptr != waker1.ptr);

  // Same-thread wake on waker2 must reuse waker2 on poll 3.
  waker2.wakeByRef();
  KJ_EXPECT(!promise.poll(waitScope));
  KJ_ASSERT(pollCount == 3);
  KJ_EXPECT(waker3.ptr == waker2.ptr);

  // A second cross-thread wake on the reused waker must still complete the future.
  std::thread t([w = kj::mv(waker3)]() mutable { w.wake(); });
  promise.wait(waitScope);
  t.join();
  KJ_EXPECT(pollCount == 4);
}

KJ_TEST("FuturePollEvent synchronous wake preserves cached ArcWaker for cross-thread wakes") {
  kj::EventLoop loop;
  kj::WaitScope waitScope(loop);

  ClonedWaker waker1;
  ClonedWaker waker3;
  kj::uint pollCount = 0;
  bool cloneAfterSyncWakeWasNull = false;

  auto promise = makeTestFuturePromise([&](const kj_rs::KjWaker& waker) -> bool {
    ++pollCount;
    if (pollCount == 1) {
      waker1 = ClonedWaker(waker.clone());
      return false;
    } else if (pollCount == 2) {
      // Synchronously wake PollScope while waker1 is already cached.
      waker.wake_by_ref();
      // Synchronous wake short-circuit must still return nullptr on subsequent clone().
      cloneAfterSyncWakeWasNull = (waker.clone() == nullptr);
      return false;
    } else if (pollCount == 3) {
      // Poll 3 ran immediately from the synchronous wake; waker1 must still be cached.
      waker3 = ClonedWaker(waker.clone());
      return false;
    }
    return true;
  });

  // Poll 1: creates and caches waker1.
  KJ_EXPECT(!promise.poll(waitScope));
  KJ_ASSERT(pollCount == 1);
  KJ_ASSERT(waker1.ptr != nullptr);

  // Same-thread wake triggers poll 2, which synchronously wakes PollScope and triggers poll 3
  // within the same poll(waitScope) turn.
  waker1.wakeByRef();
  KJ_EXPECT(!promise.poll(waitScope));
  KJ_EXPECT(cloneAfterSyncWakeWasNull);
  KJ_ASSERT(pollCount == 3);
  KJ_EXPECT(waker3.ptr == waker1.ptr);

  // The cached ArcWaker's cross-thread fulfiller must still be intact and able to wake poll 4.
  std::thread t([w = kj::mv(waker3)]() mutable { w.wake(); });
  promise.wait(waitScope);
  t.join();
  KJ_EXPECT(pollCount == 4);
}

KJ_TEST("dropping FutureAwaiter with retained cached waker is safe for same-thread and "
        "cross-thread wakes") {
  kj::EventLoop loop;
  kj::WaitScope waitScope(loop);

  ClonedWaker waker1;
  ClonedWaker waker2;
  kj::uint pollCount = 0;

  {
    auto promise = makeTestFuturePromise([&](const kj_rs::KjWaker& waker) -> bool {
      ++pollCount;
      if (pollCount == 1) {
        waker1 = ClonedWaker(waker.clone());
      } else {
        waker2 = ClonedWaker(waker.clone());
      }
      return false;
    });

    KJ_EXPECT(!promise.poll(waitScope));
    KJ_ASSERT(pollCount == 1);

    // Re-poll once via same-thread wake so the waker is actively being reused.
    waker1.wakeByRef();
    KJ_EXPECT(!promise.poll(waitScope));
    KJ_ASSERT(pollCount == 2);
    KJ_EXPECT(waker2.ptr == waker1.ptr);

    // Drop `promise` (destroying FutureAwaiter / FuturePollEvent) while both clones are retained.
  }

  // Waking the retained clones after FutureAwaiter destruction must not UAF on either thread.
  waker1.wakeByRef();
  waker1.wake();
  std::thread([w = kj::mv(waker2)]() mutable { w.wake(); }).join();
  waitScope.poll();
}

KJ_TEST("concurrent cross-thread wake during poll with cached ArcWaker does not lose wakes") {
  kj::EventLoop loop;
  kj::WaitScope waitScope(loop);

  for (int i = 0; i < 50; ++i) {
    ClonedWaker cachedClone;
    std::atomic<bool> ready{false};
    std::atomic<bool> allowBgWake{false};
    kj::uint pollCount = 0;

    auto promise = makeTestFuturePromise([&](const kj_rs::KjWaker& waker) -> bool {
      ++pollCount;
      if (pollCount == 1) {
        cachedClone = ClonedWaker(waker.clone());
        return false;
      }
      if (ready.load(std::memory_order_acquire)) {
        return true;
      }
      if (pollCount == 2) {
        // Trigger a concurrent cross-thread wake on the cached ArcWaker while PollScope::clone()
        // runs on the owning thread.
        allowBgWake.store(true, std::memory_order_release);
        ClonedWaker temp(waker.clone());
        KJ_EXPECT(temp.ptr == cachedClone.ptr);
      }
      return false;
    });

    KJ_EXPECT(!promise.poll(waitScope));
    KJ_ASSERT(pollCount == 1);

    ClonedWaker bgWaker(cachedClone.ptr->clone());
    std::thread bgThread([&, w = kj::mv(bgWaker)]() mutable {
      while (!allowBgWake.load(std::memory_order_acquire)) {
        std::this_thread::yield();
      }
      ready.store(true, std::memory_order_release);
      w.wake();
    });

    // Trigger poll 2 on the same thread; bgThread wakes the cached ArcWaker concurrently.
    cachedClone.wakeByRef();
    promise.wait(waitScope);
    bgThread.join();
    KJ_EXPECT(pollCount >= 2);
  }
}

}  // namespace
}  // namespace kj_rs_demo
