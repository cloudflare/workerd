// Tests for TokioEventPort / setupTokioAsyncIo: a kj::EventLoop driven by a per-thread tokio
// current_thread runtime. Following kj-rs conventions, C++ KJ_TESTs drive; Rust helpers (see
// tests/lib.rs, bridged by workerd-cxx) provide async behaviors.

#include "kj-rs-tokio-test/lib.rs.h"
#include "kj-rs-tokio/tokio-event-port.h"

#include <kj/async.h>
#include <kj/debug.h>
#include <kj/test.h>
#include <kj/thread.h>
#include <kj/vector.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <thread>
#include <type_traits>

namespace kj_rs_tokio_test {
namespace {

using kj_rs_tokio::setupTokioAsyncIo;

static_assert(!std::is_move_constructible_v<kj_rs_tokio::TokioAsyncIoContext>);

void delayMillis(uint64_t millis) {
  std::this_thread::sleep_for(std::chrono::milliseconds(millis));
}

// =======================================================================================
// Basics: the KJ event loop works as usual on top of the tokio-backed port.

KJ_TEST("Tokio setup rejects an already-current KJ event loop before installing runtime TLS") {
  {
    kj::EventLoop loop;
    kj::WaitScope waitScope(loop);
    KJ_EXPECT_THROW_MESSAGE("cannot create a TokioEventPort while another KJ event loop is current",
        setupTokioAsyncIo());
  }

  auto io = setupTokioAsyncIo();
  KJ_EXPECT(kj::Promise<int>(42).wait(io.getWaitScope()) == 42);
}

KJ_TEST("Tokio event-port operations reject a foreign physical thread") {
  auto io = setupTokioAsyncIo();
  auto &port = io.getPort();

  kj::Thread thread([&port]() {
    auto other = setupTokioAsyncIo();
    KJ_EXPECT_THROW_MESSAGE("TokioEventPort used from a thread other than its owner", port.poll());
    KJ_EXPECT(kj::Promise<int>(7).wait(other.getWaitScope()) == 7);
  });

  KJ_EXPECT(kj::Promise<int>(11).wait(io.getWaitScope()) == 11);
}

KJ_TEST("promises resolve on a TokioEventPort loop") {
  auto io = setupTokioAsyncIo();
  auto &ws = io.getWaitScope();

  KJ_EXPECT(kj::evalLater([]() { return 123; }).wait(ws) == 123);
  KJ_EXPECT(kj::Promise<int>(42).wait(ws) == 42);
}

KJ_TEST("evalLater ordering is preserved") {
  auto io = setupTokioAsyncIo();
  auto &ws = io.getWaitScope();

  kj::Vector<int> order;
  // eagerlyEvaluate arms each promise immediately (KJ promises are otherwise lazy: continuations
  // only get scheduled once awaited), so all three events sit in the queue in creation order.
  auto p1 = kj::evalLater([&]() { order.add(1); }).eagerlyEvaluate(nullptr);
  auto p2 = kj::evalLater([&]() { order.add(2); }).eagerlyEvaluate(nullptr);
  auto p3 = kj::evalLater([&]() { order.add(3); }).eagerlyEvaluate(nullptr);

  // Waiting on the last promise runs all three events in FIFO order.
  p3.wait(ws);
  p1.wait(ws);
  p2.wait(ws);

  KJ_ASSERT(order.size() == 3);
  KJ_EXPECT(order[0] == 1);
  KJ_EXPECT(order[1] == 2);
  KJ_EXPECT(order[2] == 3);
}

KJ_TEST("promise chains resolve") {
  auto io = setupTokioAsyncIo();
  auto &ws = io.getWaitScope();

  auto promise =
      kj::evalLater([]() { return 1; }).then([](int v) {
    return kj::Promise<int>(v + 1);
  }).then([](int v) { return v * 10; });
  KJ_EXPECT(promise.wait(ws) == 20);
}

KJ_TEST("evalLast fires when the loop would sleep") {
  // kj::evalLast events live on the would-sleep queue, which is only serviced through the
  // EventLoop::poll() path (EventLoop::wait() switches to poll() when would-sleep waiters
  // exist). This test hangs or misorders if the port's poll() is broken.
  auto io = setupTokioAsyncIo();
  auto &ws = io.getWaitScope();

  kj::Vector<int> order;
  auto last = kj::evalLast([&]() { order.add(2); });
  auto later = kj::evalLater([&]() { order.add(1); });

  later.wait(ws);
  // evalLast must not have run yet: the loop never ran out of work while waiting on `later`.
  KJ_ASSERT(order.size() == 1);
  KJ_EXPECT(order[0] == 1);

  last.wait(ws);
  KJ_ASSERT(order.size() == 2);
  KJ_EXPECT(order[1] == 2);
}

// =======================================================================================
// Timers: kj::TimerImpl fed by the port; advanceTo() after every wait(), empty-queue poll(), and
// busy poll() that runs tokio.

KJ_TEST("timer.afterDelay fires with real elapsed time") {
  auto io = setupTokioAsyncIo();
  auto &ws = io.getWaitScope();
  auto &timer = io.getTimer();

  auto &sysClock = kj::systemPreciseMonotonicClock();
  auto before = sysClock.now();
  auto timerBefore = timer.now();
  // kj::Timer::now() is the loop's cached time, taken when the port last returned from a wait,
  // so it lags the clock by however long has passed since -- microseconds normally, several
  // milliseconds on a loaded sanitizer runner. afterDelay() measures from that cached time, so
  // the wall-clock check below has to allow for the lag; the timer's own clock is exact.
  KJ_ASSERT(before >= timerBefore);
  auto lag = before - timerBefore;

  // If the port forgot timerImpl.advanceTo() after waits, this would never resolve (caught by
  // the test timeout).
  timer.afterDelay(30 * kj::MILLISECONDS).wait(ws);

  KJ_EXPECT(sysClock.now() - before + lag >= 30 * kj::MILLISECONDS);
  // Timer time is synced to the monotonic clock at each wait return.
  KJ_EXPECT(timer.now() - timerBefore >= 30 * kj::MILLISECONDS);
}

KJ_TEST("multiple timers fire in deadline order") {
  auto io = setupTokioAsyncIo();
  auto &ws = io.getWaitScope();
  auto &timer = io.getTimer();

  kj::Vector<int> order;
  auto p3 = timer.afterDelay(30 * kj::MILLISECONDS).then([&]() {
    order.add(3);
  }).eagerlyEvaluate(nullptr);
  auto p1 =
      timer.afterDelay(5 * kj::MILLISECONDS).then([&]() { order.add(1); }).eagerlyEvaluate(nullptr);
  auto p2 = timer.afterDelay(15 * kj::MILLISECONDS).then([&]() {
    order.add(2);
  }).eagerlyEvaluate(nullptr);

  p3.wait(ws);
  KJ_ASSERT(order.size() == 3);
  KJ_EXPECT(order[0] == 1);
  KJ_EXPECT(order[1] == 2);
  KJ_EXPECT(order[2] == 3);
  p1.wait(ws);
  p2.wait(ws);
}

KJ_TEST("timer fires while blocked waiting on a cross-thread event") {
  // The port must bound each sleep by timeoutToNextEvent(): the loop first wakes at the timer
  // deadline (long before the cross-thread fulfill), fires the timer, then goes back to sleep.
  auto io = setupTokioAsyncIo();
  auto &ws = io.getWaitScope();
  auto &timer = io.getTimer();

  auto paf = kj::newPromiseAndCrossThreadFulfiller<void>();
  bool timerFired = false;
  auto timerPromise = timer.afterDelay(10 * kj::MILLISECONDS).then([&]() {
    timerFired = true;
  }).eagerlyEvaluate(nullptr);

  kj::Thread thread([fulfiller = kj::mv(paf.fulfiller)]() mutable {
    delayMillis(100);
    fulfiller->fulfill();
  });

  paf.promise.wait(ws);
  KJ_EXPECT(timerFired);
  timerPromise.wait(ws);
}

// =======================================================================================
// Timer precision: due timers fire without sleeping; pending ones fire on tokio's 1 ms timer
// wheel (see tokio-event-port.h). No high-resolution side channel.

KJ_TEST("wake() from another thread interrupts a loop cycling through short timers promptly") {
  // While the loop keeps re-arming a short timer (so wait() is always a short timed sleep), a
  // cross-thread fulfill must still get through promptly: the timer wakeup and wake() share the
  // same Notify, and the wake latch must survive interleaved timer wakeups.
  auto io = setupTokioAsyncIo();
  auto &ws = io.getWaitScope();
  auto &timer = io.getTimer();
  auto &sysClock = kj::systemPreciseMonotonicClock();

  struct Chain {
    static kj::Promise<void> run(kj::Timer &timer) {
      return timer.afterDelay(1 * kj::MILLISECONDS).then([&timer]() { return run(timer); });
    }
  };
  auto keepBusy = Chain::run(timer).eagerlyEvaluate(nullptr);

  auto paf = kj::newPromiseAndCrossThreadFulfiller<int>();
  auto before = sysClock.now();
  kj::Thread thread([fulfiller = kj::mv(paf.fulfiller)]() mutable {
    delayMillis(5);
    fulfiller->fulfill(7);
  });

  KJ_EXPECT(paf.promise.wait(ws) == 7);
  auto elapsed = sysClock.now() - before;
  KJ_EXPECT(elapsed >= 5 * kj::MILLISECONDS, elapsed / kj::MILLISECONDS);
  KJ_EXPECT(elapsed < 1000 * kj::MILLISECONDS, elapsed / kj::MILLISECONDS);
}

KJ_TEST("absolute timer deadlines remain accurate after time outside the loop") {
  auto io = setupTokioAsyncIo();
  auto &ws = io.getWaitScope();
  auto &timer = io.getTimer();
  auto &sysClock = kj::systemPreciseMonotonicClock();

  // Time spent outside the event loop can leave the timer's cached clock behind the real clock.
  delayMillis(5);
  auto before = sysClock.now();
  timer.atTime(before + 20 * kj::MILLISECONDS).wait(ws);
  auto elapsed = sysClock.now() - before;
  KJ_EXPECT(elapsed >= 20 * kj::MILLISECONDS, elapsed / kj::MILLISECONDS);
  KJ_EXPECT(elapsed < 1000 * kj::MILLISECONDS, elapsed / kj::MILLISECONDS);
}

KJ_TEST("a cancelled timer does not fire and a later one still does") {
  auto io = setupTokioAsyncIo();
  auto &ws = io.getWaitScope();
  auto &timer = io.getTimer();

  bool earlyFired = false;
  auto early = timer.afterDelay(5 * kj::MILLISECONDS).then([&]() {
    earlyFired = true;
  }).eagerlyEvaluate(nullptr);
  auto late = timer.afterDelay(30 * kj::MILLISECONDS);
  early = nullptr;  // cancel: deregisters from TimerImpl before the loop ever sleeps

  auto before = timer.now();
  late.wait(ws);
  KJ_EXPECT(!earlyFired);
  KJ_EXPECT(timer.now() - before >= 30 * kj::MILLISECONDS);
}

// =======================================================================================
// Cross-thread: the wake() -> wait()-returns-true latch is what drains kj::Executor events and
// cross-thread fulfillers.

KJ_TEST("executeAsync from another thread runs on the tokio-ported loop") {
  auto io = setupTokioAsyncIo();
  auto &ws = io.getWaitScope();

  const kj::Executor &executor = kj::getCurrentThreadExecutor();
  auto paf = kj::newPromiseAndFulfiller<int>();
  auto fulfiller = kj::mv(paf.fulfiller);

  kj::Thread thread([&executor, &fulfiller]() {
    // A plain portless loop so this thread can wait on the cross-thread promise.
    kj::EventLoop loop;
    kj::WaitScope threadWs(loop);
    kj::uint result = executor
                          .executeAsync([&fulfiller]() {
      // Runs on the main (tokio-ported) loop.
      fulfiller->fulfill(42);
      return 99u;
    }).wait(threadWs);
    KJ_ASSERT(result == 99);
  });

  // While we are blocked here, the other thread's executeAsync must wake the port (wake() ->
  // wait() returns true -> executor drained).
  KJ_EXPECT(paf.promise.wait(ws) == 42);
}

KJ_TEST("cross-thread fulfiller wakes a blocked wait()") {
  auto io = setupTokioAsyncIo();
  auto &ws = io.getWaitScope();

  auto paf = kj::newPromiseAndCrossThreadFulfiller<int>();
  kj::Thread thread([fulfiller = kj::mv(paf.fulfiller)]() mutable {
    delayMillis(10);  // Give the main thread time to actually block in wait().
    fulfiller->fulfill(123);
  });

  KJ_EXPECT(paf.promise.wait(ws) == 123);
}

// =======================================================================================
// Rust integration: spawned tokio tasks run while C++ is blocked in promise.wait(), and the
// existing kj-rs future<->promise bridge works unchanged under the new port.

KJ_TEST("Rust task spawned on the loop's runtime completes while C++ is "
        "blocked in wait()") {
  auto io = setupTokioAsyncIo();
  auto &ws = io.getWaitScope();

  KJ_EXPECT(has_loop_runtime_handle());

  uint64_t completedBefore = completed_task_count();
  auto promise = spawn_task_on_runtime(20, 42);
  // This top-level wait() parks the thread inside the tokio runtime's block_on, which is what
  // drives the spawned task (and its tokio sleep) to completion.
  KJ_EXPECT(promise.wait(ws) == 42);
  KJ_EXPECT(completed_task_count() == completedBefore + 1);
}

KJ_TEST("tokio timers inside spawned tasks work") {
  auto io = setupTokioAsyncIo();
  auto &ws = io.getWaitScope();

  auto &sysClock = kj::systemPreciseMonotonicClock();
  auto before = sysClock.now();
  tokio_sleep_on_runtime(25).wait(ws);
  KJ_EXPECT(sysClock.now() - before >= 25 * kj::MILLISECONDS);
}

KJ_TEST("promise.poll() pumps the tokio scheduler without blocking") {
  auto io = setupTokioAsyncIo();
  auto &ws = io.getWaitScope();

  auto promise = spawn_task_on_runtime(500, 7);
  // Not done yet; poll() must not sleep the task's 500 ms away. The bound is generous on
  // purpose: it distinguishes "returned without parking" from "slept until the task finished",
  // not scheduler latency.
  auto &sysClock = kj::systemPreciseMonotonicClock();
  auto before = sysClock.now();
  KJ_EXPECT(!promise.poll(ws));
  KJ_EXPECT(sysClock.now() - before < 250 * kj::MILLISECONDS);

  KJ_EXPECT(promise.wait(ws) == 7);
}

KJ_TEST("kj-rs bridged Rust future with same-thread delayed waker works under the new "
        "port") {
  // A bridged Rust future that suspends, then is re-driven by a wake delivered from a task on the
  // loop's own tokio runtime (same thread, via the TokioEventPort). Exercises the future⇄promise
  // bridge's asynchronous same-thread re-drive path under the new port.
  auto io = setupTokioAsyncIo();
  auto &ws = io.getWaitScope();

  threaded_wake_future().wait(ws);

  []() -> kj::Promise<void> { co_await threaded_wake_future(); }().wait(ws);
}

KJ_TEST("a stored waker woken by another KJ event re-polls the bridged future before "
        "later-queued events (tokio port)") {
  // The same guarantee kj-rs's awaitables test pins on a bare kj::EventLoop, under the tokio
  // port: a bridged future's stored waker (what a tokio oneshot/channel holds) woken from another
  // KJ event on the loop thread arms the future's poll event immediately, in KJ event order — the
  // future is re-polled before a KJ event queued after the wake runs. Consumers such as the rust
  // WebSocket pipe hand messages over exactly this way and rely on the receiver being resumed
  // before anything queued later (e.g. a teardown continuation) can observe it.
  auto io = setupTokioAsyncIo();
  auto &ws = io.getWaitScope();

  auto promise = stash_waker_future();
  KJ_EXPECT(!promise.poll(ws));  // Polled (and re-polled on detach); a waker is stashed.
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

KJ_TEST("KJ coroutine can co_await spawned Rust tasks and KJ timers together") {
  auto io = setupTokioAsyncIo();
  auto &ws = io.getWaitScope();
  auto &timer = io.getTimer();

  int result = [&timer]() -> kj::Promise<int> {
    co_await timer.afterDelay(5 * kj::MILLISECONDS);
    uint32_t value = co_await spawn_task_on_runtime(5, 11);
    co_await timer.afterDelay(5 * kj::MILLISECONDS);
    co_return static_cast<int>(value) + 1;
  }().wait(ws);
  KJ_EXPECT(result == 12);
}

// =======================================================================================
// Teardown.

kj::Timer *testTimer = nullptr;
void setTestTimer(kj::Timer *timer) {
  testTimer = timer;
}
kj::WaitScope *testWaitScope = nullptr;
void setTestWaitScope(kj::WaitScope *ws) {
  testWaitScope = ws;
}
kj::Maybe<kj::Own<kj::PromiseFulfiller<int>>> testFulfiller;
}  // namespace

// External linkage: called by the cxx bridge (kj_rs_tokio_test::kjTimerDelay etc.).
kj::Promise<void> kjTimerDelay(uint64_t ms) {
  KJ_REQUIRE(testTimer != nullptr, "setTestTimer() not called");
  return testTimer->afterDelay(ms * kj::MILLISECONDS);
}

kj::Promise<void> kjNeverPromise() {
  return kj::NEVER_DONE;
}

void nestedWait() {
  KJ_REQUIRE(testWaitScope != nullptr, "setTestWaitScope() not called");
  kj::evalLater([]() {}).wait(*testWaitScope);
}

void fulfillTestFulfiller(int32_t value) {
  KJ_ASSERT_NONNULL(testFulfiller, "setTestFulfiller() not called")->fulfill(kj::cp(value));
}

void waitForTimer(kj_rs_tokio::TokioAsyncIoContext &context, uint64_t ms) {
  context.getTimer().afterDelay(ms * kj::MILLISECONDS).wait(context.getWaitScope());
}

namespace {

KJ_TEST("context destruction with a spawned task HOLDING a KJ timer promise is clean") {
  // Unlike the test below, the spawned task itself owns live KJ objects (TimerPromiseAdapter in
  // the port's TimerImpl, armed RustPromiseAwaiter Event on the loop) at teardown. The LocalSet
  // cancellation that drops them must run while the timer and loop still exist.
  {
    auto io = setupTokioAsyncIo();
    auto &ws = io.getWaitScope();
    setTestTimer(&io.getTimer());
    KJ_DEFER(setTestTimer(nullptr));
    spawn_task_holding_kj_timer();
    // Let the task start: it registers the timer and arms its awaiter, then parks.
    kj::evalLater([]() {}).wait(ws);
    ws.poll();
  }
  {
    auto io = setupTokioAsyncIo();
    KJ_EXPECT(kj::evalLater([]() { return 7; }).wait(io.getWaitScope()) == 7);
  }
}

KJ_TEST("context destruction with pending spawned tasks and armed timers is "
        "clean") {
  {
    auto io = setupTokioAsyncIo();
    auto &ws = io.getWaitScope();
    auto &timer = io.getTimer();

    // A detached, never-completing Rust task: must be dropped by the runtime at teardown.
    spawn_pending_task();

    // Armed timer and an in-flight spawned task; their promises are destroyed (canceling the
    // KJ side) before the context itself, per declaration order.
    auto timerPromise = timer.afterDelay(60 * kj::SECONDS);
    auto spawnedPromise = spawn_task_on_runtime(60'000, 1);
    KJ_EXPECT(!spawnedPromise.poll(ws));
    KJ_EXPECT(!timerPromise.poll(ws));
  }

  // The thread is fully cleaned up: a fresh context on the same thread works.
  {
    auto io = setupTokioAsyncIo();
    auto &ws = io.getWaitScope();
    KJ_EXPECT(kj::evalLater([]() { return 5; }).wait(ws) == 5);
    KJ_EXPECT(has_loop_runtime_handle());
  }
  KJ_EXPECT(!has_loop_runtime_handle());
}

KJ_TEST("context destruction with a spawned task awaiting a KJ promise is clean") {
  // The task owns an OwnPromiseNode plus an armed RustPromiseAwaiter event registered with the
  // loop. Cancellation must drop them while the loop still exists (else ~Event unlinks from a
  // freed queue).
  {
    auto io = setupTokioAsyncIo();
    auto &ws = io.getWaitScope();
    spawn_task_awaiting_kj_never_promise();
    kj::evalLater([]() {}).wait(ws);
    ws.poll();
  }
  auto io = setupTokioAsyncIo();
  KJ_EXPECT(kj::evalLater([]() { return 8; }).wait(io.getWaitScope()) == 8);
}

KJ_TEST("a port destroyed after its WaitScope drops a spawned task's SendKjFuture on its loop") {
  {
    auto port = kj::heap<kj_rs_tokio::TokioEventPort>();
    kj::WaitScope ws(port->getLoop());
    spawn_task_awaiting_send_kj_never_promise();
    kj::evalLater([]() {}).wait(ws);
    ws.poll();
    // `ws` is destroyed first, so the port cancels the task with no loop current.
  }
  auto io = setupTokioAsyncIo();
  KJ_EXPECT(kj::evalLater([]() { return 9; }).wait(io.getWaitScope()) == 9);
}

KJ_TEST("canceling a port's tasks while another event loop is current fails") {
  auto port = kj::heap<kj_rs_tokio::TokioEventPort>();
  {
    kj::EventLoop other;
    kj::WaitScope ws(other);
    KJ_EXPECT_THROW_MESSAGE("another event loop is current", port->cancelSpawnedTasks());
  }
  port = nullptr;
  auto io = setupTokioAsyncIo();
  KJ_EXPECT(kj::evalLater([]() { return 10; }).wait(io.getWaitScope()) == 10);
}

KJ_TEST("one TokioEventPort per thread") {
  auto io = setupTokioAsyncIo();
  // A second port on this thread is refused (KJ's one-loop-per-thread model): the C++ side
  // KJ_REQUIREs it and the Rust side asserts it; either surfaces as a kj::Exception.
  KJ_EXPECT_THROW(FAILED, kj::heap<kj_rs_tokio::TokioEventPort>());
  // The failed construction must not have disturbed the live port.
  KJ_EXPECT(kj::evalLater([]() { return 1; }).wait(io.getWaitScope()) == 1);
  KJ_EXPECT(spawn_task_on_runtime(1, 4).wait(io.getWaitScope()) == 4);
}

KJ_TEST("bridged future woken from a plain std::thread while the loop is parked") {
  auto io = setupTokioAsyncIo();
  auto &ws = io.getWaitScope();

  // The wake comes from a thread with neither a KJ loop nor a tokio context, ~20ms after the
  // loop parks in the port's block_on: FutureWakerCell's cross-thread fulfiller -> this loop's
  // Executor -> TokioEventPort::wake() -> unpark. A lost hop hangs this wait().
  std_thread_wake_future().wait(ws);
  // And again, back to back, so the second wake targets a freshly renewed fulfiller.
  std_thread_wake_future().wait(ws);
}

// =======================================================================================
// A tokio task hands KJ work by means other than a bridged waker while the loop is parked in
// wait(): KJ reports it to the port (setRunnable(true) for events, the TimerImpl SleepHooks for
// timers) and the park must end. Each test is bounded by a long timer that turns "hangs forever"
// into a failed assertion.

KJ_TEST("a spawned task fulfilling a kj::PromiseFulfiller while the loop is parked wakes it") {
  auto io = setupTokioAsyncIo();
  auto &ws = io.getWaitScope();
  auto &timer = io.getTimer();
  auto &sysClock = kj::systemPreciseMonotonicClock();

  auto paf = kj::newPromiseAndFulfiller<int>();
  testFulfiller = kj::mv(paf.fulfiller);
  KJ_DEFER(testFulfiller = kj::none);

  // The task fulfills ~20 ms into the park; the 10 s timer is the "we hung" bound. Without KJ
  // reporting the arm (setRunnable(true)) it sits unserviced until that timer.
  task_fulfills_kj_fulfiller(20, 42);
  auto before = sysClock.now();
  int value = paf.promise
                  .exclusiveJoin(timer.afterDelay(10 * kj::SECONDS).then([]() -> int {
    KJ_FAIL_ASSERT("KJ event armed by a tokio task was not serviced while the loop was parked");
  })).wait(ws);
  KJ_EXPECT(value == 42);
  KJ_EXPECT(sysClock.now() - before < 2 * kj::SECONDS);
}

KJ_TEST("a spawned task fulfilling a kj::PromiseFulfiller during a wait-forever park wakes it") {
  // No timer at all: wait() plans to sleep forever. A hang here is a real hang, so this test
  // guards itself with a cross-thread kill switch instead of a KJ timer.
  auto io = setupTokioAsyncIo();
  auto &ws = io.getWaitScope();

  auto paf = kj::newPromiseAndFulfiller<int>();
  testFulfiller = kj::mv(paf.fulfiller);
  KJ_DEFER(testFulfiller = kj::none);

  auto bound = kj::newPromiseAndCrossThreadFulfiller<int>();
  std::atomic<bool> done{false};
  kj::Thread watchdog([&done, fulfiller = kj::mv(bound.fulfiller)]() mutable {
    for (int i = 0; i < 1000 && !done.load(); i++) delayMillis(10);
    if (!done.load()) fulfiller->fulfill(-1);
  });

  task_fulfills_kj_fulfiller(20, 7);
  int value = paf.promise.exclusiveJoin(kj::mv(bound.promise)).wait(ws);
  done.store(true);
  KJ_EXPECT(
      value == 7, "KJ event armed by a tokio task was not serviced during a wait-forever park");
}

KJ_TEST("a KJ timer armed by a spawned task during the park is honored at its own deadline") {
  auto io = setupTokioAsyncIo();
  auto &ws = io.getWaitScope();
  auto &timer = io.getTimer();
  auto &sysClock = kj::systemPreciseMonotonicClock();
  setTestTimer(&timer);
  KJ_DEFER(setTestTimer(nullptr));

  // wait() plans against the 10 s bound; 10 ms (wall clock) into the park the task arms a 20 ms
  // KJ timer and awaits it to completion. The park must end at that timer, not at 10 s.
  //
  // The port is the TimerImpl's SleepHooks while parked, so kj::Timer::now() reads the live
  // clock: the task's afterDelay(20ms) is measured from the moment it is armed (~10 ms in), and
  // the timer is due at ~30 ms of wall time -- KJ's intended semantics for code using the timer
  // while the loop sleeps (see kj::TimerImpl::setSleeping).
  auto before = sysClock.now();
  task_awaits_kj_timer(10, 20)
      .exclusiveJoin(timer.afterDelay(10 * kj::SECONDS).then([]() {
    KJ_FAIL_ASSERT("KJ timer armed by a tokio task during the park was not honored");
  })).wait(ws);
  auto elapsed = sysClock.now() - before;
  KJ_EXPECT(elapsed >= 30 * kj::MILLISECONDS, elapsed / kj::MILLISECONDS);
  KJ_EXPECT(elapsed < 2 * kj::SECONDS, elapsed / kj::MILLISECONDS);
}

KJ_TEST("a KJ timer armed by a spawned task during a wait-forever park is honored") {
  auto io = setupTokioAsyncIo();
  auto &ws = io.getWaitScope();
  setTestTimer(&io.getTimer());
  KJ_DEFER(setTestTimer(nullptr));

  auto bound = kj::newPromiseAndCrossThreadFulfiller<void>();
  std::atomic<bool> done{false};
  kj::Thread watchdog([&done, fulfiller = kj::mv(bound.fulfiller)]() mutable {
    for (int i = 0; i < 1000 && !done.load(); i++) delayMillis(10);
    if (!done.load()) fulfiller->reject(KJ_EXCEPTION(FAILED, "park never ended"));
  });

  task_awaits_kj_timer(10, 20).exclusiveJoin(kj::mv(bound.promise)).wait(ws);
  done.store(true);
}

KJ_TEST("cross-thread bridged wake arriving while the loop is busy (not parked) is delivered") {
  auto io = setupTokioAsyncIo();
  auto &ws = io.getWaitScope();
  auto &timer = io.getTimer();
  auto &sysClock = kj::systemPreciseMonotonicClock();

  // The wake lands ~20 ms in; keep the loop turning events (never parking) for ~60 ms. The wake
  // then travels cell -> cross-thread fulfiller -> Executor -> port.wake(); the loop only sees
  // the latch through busy-poll's port.poll() (enabled here; KJ's default never busy-polls),
  // never through wait().
  ws.setBusyPollInterval(8);
  auto woken = std_thread_wake_future();
  auto busyUntil = sysClock.now() + 60 * kj::MILLISECONDS;
  [&]() -> kj::Promise<void> {
    while (sysClock.now() < busyUntil) {
      co_await kj::evalLater([]() {});
    }
  }().wait(ws);

  woken
      .exclusiveJoin(timer.afterDelay(10 * kj::SECONDS).then([]() {
    KJ_FAIL_ASSERT("cross-thread wake during a busy loop was lost");
  })).wait(ws);
}

KJ_TEST("a bare TokioEventPort (no context) tears down cleanly with tasks holding KJ objects") {
  // The port owns its loop and cancels spawned tasks before destroying anything, so even without
  // a TokioAsyncIoContext a task holding a KJ timer promise and an armed awaiter event is dropped
  // while the loop and timer are alive. ASAN target.
  {
    auto port = kj::heap<kj_rs_tokio::TokioEventPort>();
    kj::WaitScope ws(port->getLoop());
    setTestTimer(&port->getTimer());
    KJ_DEFER(setTestTimer(nullptr));
    spawn_task_holding_kj_timer();
    spawn_task_awaiting_kj_never_promise();
    kj::evalLater([]() {}).wait(ws);
    ws.poll();
    // `ws` is destroyed first (declared after `port`), then the port: tasks, loop, runtime, timer.
  }
  auto io = setupTokioAsyncIo();
  KJ_EXPECT(kj::evalLater([]() { return 9; }).wait(io.getWaitScope()) == 9);
}

KJ_TEST("a task that yields forever keeps poll() bounded and does not starve the KJ loop") {
  auto io = setupTokioAsyncIo();
  auto &ws = io.getWaitScope();

  spawn_yield_loop_task();
  // poll() lets ready tasks run for a bounded number of turns (POLL_YIELD_BUDGET) and returns.
  ws.poll();
  ws.poll();
  // The KJ side still makes progress alongside the spinning task.
  KJ_EXPECT(kj::evalLater([]() { return 21; }).wait(ws) == 21);
  KJ_EXPECT(spawn_task_on_runtime(1, 9).wait(ws) == 9);
  // The spinning task is cancelled at teardown (LocalSet cancellation, above).
}

// A chain of events, one per turn, that keeps the KJ queue from emptying, so that the loop never
// waits, until `done()` holds or 2 s passed since `start`. (A coroutine awaiting evalLater() would
// resume at once, in a single turn.)
template <typename Done>
kj::Promise<void> spinUntil(Done done, kj::TimePoint start) {
  if (done() || kj::systemPreciseMonotonicClock().now() - start >= 2 * kj::SECONDS) {
    return kj::READY_NOW;
  }
  return kj::evalLater(
      [done = kj::mv(done), start]() mutable { return spinUntil(kj::mv(done), start); });
}

KJ_TEST("spawned tasks and tokio timers run while the KJ loop stays busy") {
  auto io = setupTokioAsyncIo();
  auto &ws = io.getWaitScope();
  auto &sysClock = kj::systemPreciseMonotonicClock();

  uint64_t before = completed_task_count();
  // Sleeps 5 ms in tokio, then counts itself completed.
  spawn_detached_completing_task();
  auto start = sysClock.now();
  spinUntil([before]() { return completed_task_count() != before; }, start).wait(ws);
  KJ_EXPECT(completed_task_count() == before + 1);
}

KJ_TEST("a kj::Timer fires while the KJ loop stays busy") {
  auto io = setupTokioAsyncIo();
  auto &ws = io.getWaitScope();
  auto &timer = io.getTimer();
  auto &sysClock = kj::systemPreciseMonotonicClock();

  // Like a request that awaits an in-process Durable Object in a loop until its setTimeout()
  // fires, the chain never lets the queue drain, so only a busy poll can fire the timer.
  bool fired = false;
  auto firedPromise = timer.afterDelay(10 * kj::MILLISECONDS).then([&fired]() {
    fired = true;
  }).eagerlyEvaluate(nullptr);
  auto start = sysClock.now();
  spinUntil([&fired]() { return fired; }, start).wait(ws);
  KJ_EXPECT(fired);
}

KJ_TEST("a poll() on an empty queue runs tokio, fully unless turns were left queued") {
  auto io = setupTokioAsyncIo();
  auto &ws = io.getWaitScope();

  // Nothing queued since the last poll: one poll pumps tokio fully, so a task that takes four
  // yields completes in it.
  ws.poll();
  uint64_t before = completed_task_count();
  spawn_detached_yielding_task(4);
  ws.poll();
  KJ_EXPECT(completed_task_count() == before + 1);

  // A wait() that returns with work queued: the poll that runs that work gives tokio at least
  // one yield, and the poll after it the full pump.
  kj::Maybe<kj::Promise<void>> left;
  kj::evalLater([&left]() { left = kj::evalLater([]() {}).eagerlyEvaluate(nullptr); }).wait(ws);
  KJ_ASSERT(left != kj::none);
  before = completed_task_count();
  uint64_t steps = yielding_task_steps();
  spawn_detached_yielding_task(4);
  ws.poll();
  KJ_EXPECT(yielding_task_steps() > steps);
  ws.poll();
  KJ_EXPECT(completed_task_count() == before + 1);
}

// A busy chain's state: the turns taken, the turn a cross-thread fulfill was sent in, and the turn
// it was delivered in. The other thread touches only `phase`.
struct BusyTurns {
  uint32_t turns = 0;
  kj::Maybe<uint32_t> sentAt;
  kj::Maybe<uint32_t> deliveredAt;
  // 0: spinning; 1: the other thread is to fulfill; 2: it fulfilled.
  std::atomic<int> phase{0};
};

// One event per turn, until the fulfill was delivered, or a million turns passed. In turn 100 it
// has the other thread fulfill, and waits within the turn until it has.
kj::Promise<void> spinUntilDelivered(BusyTurns &state) {
  if (state.deliveredAt != kj::none || state.turns >= 1'000'000) {
    return kj::READY_NOW;
  }
  if (++state.turns == 100) {
    state.phase.store(1);
    while (state.phase.load() != 2) std::this_thread::yield();
    state.sentAt = state.turns;
  }
  return kj::evalLater([&state]() { return spinUntilDelivered(state); });
}

KJ_TEST("a cross-thread fulfill reaches a busy loop within a few turns") {
  auto io = setupTokioAsyncIo();
  auto &ws = io.getWaitScope();

  // Outlives the promises and the thread, which are declared after it: the thread is joined
  // before it goes.
  BusyTurns state;
  auto paf = kj::newPromiseAndCrossThreadFulfiller<void>();
  auto delivered =
      paf.promise.then([&state]() { state.deliveredAt = state.turns; }).eagerlyEvaluate(nullptr);
  kj::Thread thread([fulfiller = kj::mv(paf.fulfiller), &state]() mutable {
    while (state.phase.load() != 1) std::this_thread::yield();
    // Sets the port's wake latch, which only a poll() or wait() that returns true reports.
    fulfiller->fulfill();
    state.phase.store(2);
  });
  // Turns, not time: tokio runs from a busy poll only every BUSY_POLL_INTERVAL, which a turn this
  // short leaves thousands of turns apart, but the latch is to be reported by the very next poll.
  spinUntilDelivered(state).wait(ws);
  delivered.wait(ws);
  auto sentAt = KJ_ASSERT_NONNULL(state.sentAt);
  auto deliveredAt = KJ_ASSERT_NONNULL(state.deliveredAt);
  KJ_EXPECT(deliveredAt - sentAt <= 5, sentAt, deliveredAt);
}

KJ_TEST("a spawned task re-entering promise.wait() gets a kj::Exception, not an abort") {
  auto io = setupTokioAsyncIo();
  auto &ws = io.getWaitScope();
  setTestWaitScope(&ws);
  KJ_DEFER(setTestWaitScope(nullptr));

  // Documented in tokio-event-port.h: the loop is already inside a wait(), so KJ refuses the
  // nested one; that must reach the task as a catchable exception (an Err across the bridge),
  // and the outer loop must stay healthy.
  nested_wait_from_task().wait(ws);
  KJ_EXPECT(kj::evalLater([]() { return 3; }).wait(ws) == 3);
}

KJ_TEST("two tokio-ported loops on two threads executeAsync into each other concurrently") {
  // Both directions at once, N round trips each way, so both ports' wake paths (Executor ->
  // wake() -> block_on unpark) race under load. TSAN target. A lost wake hangs the test.
  //
  // Protocol: each side publishes its Executor, runs N round trips into the peer while its own
  // loop services the peer's round trips, then fulfills the peer's "I'm finished" cross-thread
  // fulfiller and waits (on its own loop, still servicing) for the peer's. Only when both have
  // finished does either loop go away, so no call is ever left without a live target.
  constexpr kj::uint N = 200;
  using ExecSlot = kj::MutexGuarded<kj::Maybe<kj::Own<const kj::Executor>>>;
  using FulfillerSlot =
      kj::MutexGuarded<kj::Maybe<kj::Own<const kj::CrossThreadPromiseFulfiller<void>>>>;
  ExecSlot mainExecSlot;
  ExecSlot otherExecSlot;
  // Each side creates its own PAF (the promise stays on its loop) and hands the fulfiller over.
  FulfillerSlot mainFinishedSlot;   // fulfilled by `other` when it is done
  FulfillerSlot otherFinishedSlot;  // fulfilled by main when it is done

  auto takeFromSlot = [](auto &slot) {
    auto lock = slot.lockExclusive();
    lock.wait([](auto &v) { return v != kj::none; });
    return kj::mv(KJ_ASSERT_NONNULL(*lock));
  };

  auto io = setupTokioAsyncIo();
  auto &ws = io.getWaitScope();
  auto mainFinished = kj::newPromiseAndCrossThreadFulfiller<void>();
  *mainFinishedSlot.lockExclusive() = kj::mv(mainFinished.fulfiller);
  *mainExecSlot.lockExclusive() = kj::getCurrentThreadExecutor().addRef();

  kj::Thread other([&]() noexcept {
    auto io2 = setupTokioAsyncIo();
    auto &ws2 = io2.getWaitScope();
    auto otherFinished = kj::newPromiseAndCrossThreadFulfiller<void>();
    *otherFinishedSlot.lockExclusive() = kj::mv(otherFinished.fulfiller);
    *otherExecSlot.lockExclusive() = kj::getCurrentThreadExecutor().addRef();

    auto mainExec = takeFromSlot(mainExecSlot);
    for (kj::uint i = 0; i < N; i++) {
      KJ_ASSERT(mainExec->executeAsync([i]() { return i; }).wait(ws2) == i);
    }
    takeFromSlot(mainFinishedSlot)->fulfill();
    // Keep servicing main's round trips until it reports finished.
    otherFinished.promise.wait(ws2);
  });

  auto otherExec = takeFromSlot(otherExecSlot);
  for (kj::uint i = 0; i < N; i++) {
    KJ_EXPECT(otherExec->executeAsync([i]() { return i * 2; }).wait(ws) == i * 2);
  }
  takeFromSlot(otherFinishedSlot)->fulfill();
  mainFinished.promise.wait(ws);
}

KJ_TEST("a spawned task that panics surfaces as a kj::Exception, not an abort") {
  auto io = setupTokioAsyncIo();
  auto &ws = io.getWaitScope();

  // tokio isolates a spawned task's panic into a JoinError; the bridged future maps it to an
  // Err, so co_await throws rather than aborting the process.
  kj::Maybe<kj::Exception> maybeException;
  try {
    spawn_panicking_task().wait(ws);
  } catch (...) {
    maybeException = kj::getCaughtExceptionAsKj();
  }
  KJ_EXPECT(maybeException != kj::none, "a panicking spawned task must throw");

  // The loop is still healthy afterward.
  KJ_EXPECT(kj::evalLater([]() { return 11; }).wait(ws) == 11);
}

KJ_TEST("a detached spawned task (JoinHandle dropped) still runs to completion") {
  auto io = setupTokioAsyncIo();
  auto &ws = io.getWaitScope();

  uint64_t before = completed_task_count();
  spawn_detached_completing_task();  // drops the JoinHandle immediately
  // Drive the loop until the detached task has run (bounded; each afterDelay lets the runtime
  // turn). Dropping the handle must NOT have cancelled it.
  for (int i = 0; i < 200 && completed_task_count() == before; i++) {
    io.getTimer().afterDelay(2 * kj::MILLISECONDS).wait(ws);
  }
  KJ_EXPECT(completed_task_count() == before + 1);
}

// =======================================================================================
// Progress (progress.rs): a count another thread can read, which advances while the loop makes
// progress, busy or asleep, and stands still while one event keeps the thread, and through the
// busy stretches progress.rs names.

// The counts before and after a busy stretch.
struct Counted {
  uint64_t before;
  uint64_t after;
};

// A busy stretch of `turns` short turns back to back, each arming the next breadth-first, so that
// the queue never empties: the counts as it begins and as it ends.
kj::Promise<Counted> busyStretch(uint32_t turns) {
  auto before = progress_count();
  for (uint32_t i = 0; i < turns; i++) {
    co_await kj::evalLater([]() {});
  }
  co_return Counted{before, progress_count()};
}

KJ_TEST("the progress count advances through a busy loop that never sleeps") {
  auto io = setupTokioAsyncIo();
  auto &ws = io.getWaitScope();
  auto &sysClock = kj::systemPreciseMonotonicClock();
  // A beat too slow to count here: only the probe does.
  KJ_ASSERT(start_progress(60'000));
  auto before = progress_count();

  // Short turns back to back for 50 ms, so the queue never empties: the port's busy polls run
  // tokio and fire KJ timers only every so often.
  uint32_t turns = 0;
  auto busyUntil = sysClock.now() + 50 * kj::MILLISECONDS;
  [&]() -> kj::Promise<void> {
    while (sysClock.now() < busyUntil) {
      co_await kj::evalLater([]() {});
      turns++;
    }
  }().wait(ws);

  // The probe fires once per pass through a queue of the loop's one event and itself.
  auto counted = progress_count() - before;
  KJ_EXPECT(counted >= turns / 2, counted, turns);
  KJ_EXPECT(turns > 100, turns);
}

KJ_TEST("the progress probe lets the loop sleep, and a sleeping loop counts its beats") {
  auto io = setupTokioAsyncIo();
  auto &ws = io.getWaitScope();
  auto &timer = io.getTimer();

  KJ_ASSERT(start_progress(60'000));
  auto before = progress_count();
  auto start = timer.now();
  timer.afterDelay(100 * kj::MILLISECONDS).wait(ws);
  // The probe left the queue rather than keep the loop awake: it counted the wakes alone.
  KJ_EXPECT(progress_count() - before < 5, progress_count() - before);
  KJ_EXPECT(timer.now() - start < 1 * kj::SECONDS);

  KJ_ASSERT(start_progress(5));
  before = progress_count();
  timer.afterDelay(200 * kj::MILLISECONDS).wait(ws);
  // 40 beats on time; a loaded machine runs fewer.
  KJ_EXPECT(progress_count() - before >= 5, progress_count() - before);
}

KJ_TEST("the progress probe holds back neither evalLast() nor WaitScope::poll()") {
  auto io = setupTokioAsyncIo();
  auto &ws = io.getWaitScope();
  KJ_ASSERT(start_progress(60'000));

  // poll() returns once the queue is empty, the probe's last firing included.
  ws.poll();
  ws.poll();

  // evalLast() events run once no other event is left, which the probe, armed again here, must not
  // stay: queued from the start, this one runs once the busy stretch ends, without a sleep.
  KJ_ASSERT(start_progress(60'000));
  bool last = false;
  auto lastRan = kj::evalLast([&]() { last = true; }).eagerlyEvaluate(nullptr);
  [&]() -> kj::Promise<void> {
    for (int i = 0; i < 10; i++) {
      co_await kj::evalLater([]() {});
      KJ_EXPECT(!last);
    }
  }().wait(ws);
  KJ_EXPECT(lastRan.poll(ws));
  KJ_EXPECT(last);
}

KJ_TEST("wakes from another thread do not keep WaitScope::poll() from returning") {
  auto io = setupTokioAsyncIo();
  auto &ws = io.getWaitScope();
  KJ_ASSERT(start_progress(60'000));
  // As a thread that keeps submitting cross-thread events and cancelling them does: KJ cancels a
  // queued event without consuming its wake.
  auto &port = io.getPort();
  std::atomic<bool> stop{false};
  kj::Thread waker([&]() {
    while (!stop.load()) {
      port.wake();
    }
  });
  KJ_DEFER(stop.store(true));
  // The probe leaves the queue of a loop with nothing to do; a wake alone does not arm it, and
  // each poll returns once it leaves the loop with no event.
  ws.poll();
  auto before = progress_count();
  for (int i = 0; i < 1000; i++) {
    ws.poll();
  }
  KJ_EXPECT(progress_count() == before, before, progress_count());
}

// The three busy stretches the probe does not count (progress.rs): it is out of the queue as they
// begin, and nothing arms it before the queue next empties. These pin down that gap, which a hook
// in KJ's EventLoop::turn() would close.

KJ_TEST("the progress count stands still through a busy stretch that a cross-thread event starts") {
  auto io = setupTokioAsyncIo();
  auto &ws = io.getWaitScope();
  KJ_ASSERT(start_progress(60'000));
  // The probe leaves the queue of a loop with nothing to do.
  ws.poll();

  const kj::Executor &executor = kj::getCurrentThreadExecutor();
  Counted counted{};
  std::atomic<bool> done{false};
  kj::Thread sender([&]() {
    counted = executor.executeSync([]() { return busyStretch(1000); });
    done.store(true);
  });
  // The loop polls rather than sleeps, as one with a yieldUntilWouldSleep() waiter does: KJ takes
  // the event in once a poll() of the port that another thread woke returns.
  while (!done.load()) {
    ws.poll();
  }
  KJ_EXPECT(counted.after == counted.before, counted.before, counted.after);
}

KJ_TEST("the progress count stands still through a busy stretch that an evalLast() event starts") {
  auto io = setupTokioAsyncIo();
  auto &ws = io.getWaitScope();
  // The probe is in the queue, and leaves it for the evalLast() event.
  KJ_ASSERT(start_progress(60'000));
  auto counted = kj::evalLast([]() { return busyStretch(1000); }).eagerlyEvaluate(nullptr).wait(ws);
  KJ_EXPECT(counted.after == counted.before, counted.before, counted.after);
}

KJ_TEST("the progress count stands still through a busy stretch that a would-sleep waiter starts") {
  auto io = setupTokioAsyncIo();
  auto &ws = io.getWaitScope();
  // The probe leaves the queue of a loop with nothing to do, which then polls the port rather
  // than sleep in it, and turns the waiter.
  KJ_ASSERT(start_progress(60'000));
  auto counted = kj::yieldUntilWouldSleep()
                     .then([]() { return busyStretch(1000); })
                     .eagerlyEvaluate(nullptr)
                     .wait(ws);
  KJ_EXPECT(counted.after == counted.before, counted.before, counted.after);
}

KJ_TEST("an event that keeps the thread stops the progress count") {
  auto io = setupTokioAsyncIo();
  auto &ws = io.getWaitScope();
  KJ_ASSERT(start_progress(1));

  std::atomic<uint64_t> first{0};
  std::atomic<uint64_t> second{0};
  kj::evalLater([&]() {
    kj::Thread sampler([&]() {
      delayMillis(50);
      first.store(progress_count());
      delayMillis(100);
      second.store(progress_count());
    });
    // The thread stays in this event until the sampler is done.
  }).wait(ws);
  KJ_EXPECT(first.load() == second.load(), first.load(), second.load());
}

// =======================================================================================
// kj_rs_tokio::Runtime: the same loop, owned by Rust (runtime.rs; its unit tests are in
// runtime-test.rs). This test needs C++ on that loop. Its body is Rust (test_helpers.rs); a failed
// assertion there is a panic, which reaches the KJ_TEST as a kj::Exception.

KJ_TEST("promise.wait() on a Runtime's context sleeps after a block_on") {
  runtime_context_waits_after_block_on();
}

}  // namespace
}  // namespace kj_rs_tokio_test
