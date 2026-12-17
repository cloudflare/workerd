#pragma once
// TokioEventPort: a kj::EventPort backed by a per-thread tokio current_thread runtime.
// Ownership inversion, not replacement: C++ keeps creating and awaiting kj::Promises exactly
// as today; what changes is *who sleeps*. When the KJ loop would block in the OS, wait()
// parks the thread inside `tokio::Runtime::block_on`, driving the whole tokio scheduler, so
// every Rust task on the loop's runtime makes progress while C++ is "blocked".
//
// A loop that never runs out of events never sleeps, so tokio also gets a turn while KJ is busy:
// on TokioAsyncIoContext's WaitScope, a promise.wait() polls the port after every turn, and on
// those polls, at most every BUSY_POLL_INTERVAL (tokio-event-port.c++), the port runs tokio and
// fires the KJ timers that came due. Otherwise every task on the runtime -- tokio sockets
// and timers, and the Rust futures they wake -- and every kj::Timer would wait out the whole of a
// busy stretch, which a server taking over many objects at once keeps up for seconds, and a
// request awaiting an in-process Durable Object in a loop keeps up for good. A waitScope.poll()
// or promise.poll() polls the port only once KJ's queue is empty, so it runs tokio only then.
//
// Notes on the kj::EventPort contract (see kj/async.h):
//  - wait()/poll() return true iff wake() latched. This is load-bearing: kj::Executor's
//    executeAsync and kj::newPromiseAndCrossThreadFulfiller only get drained on `true`. A busy
//    poll() that skips tokio still consumes and reports the latch.
//  - The kj::TimerImpl is advanced after every wait(), every poll() that finds KJ's queue
//    empty, and every busy poll() that runs tokio, but not by the busy polls in between, which
//    only check the wake latch: within a short burst of turns a due timer fires after the work
//    queued ahead of it, as on a loop that does not busy poll. Once advanced, a due timer fires
//    without the thread sleeping. A pending one fires on tokio's timer wheel, which rounds the
//    deadline up to the end of a 1 ms tick and sleeps whole ticks, so up to 2 ms late. (KJ's own
//    port is less than 1 ms late on Linux, where epoll_wait() takes milliseconds, and close to
//    exact on macOS, where kevent() takes nanoseconds.)
//  - One TokioEventPort (and hence one runtime, one kj::EventLoop) per thread, matching KJ's
//    one-loop-per-thread model. The port owns its EventLoop: the loop is constructed on the port
//    and destroyed before any of the port's other members, so the port can always ask the loop
//    whether it needs service (below) and can always cancel spawned tasks while the loop and
//    timer are alive.
//  - Tokio tasks on this runtime may use KJ freely -- fulfill a PromiseFulfiller, arm a timer,
//    add to a TaskSet, create or await bridged promises, wake bridged futures. Every one of those
//    either arms a KJ event or moves the next KJ timer deadline, and KJ reports both to the port
//    while it sleeps: kj::EventLoop reports setRunnable(false) before calling wait() and so
//    setRunnable(true) on the first arm during it, and the port is the kj::TimerImpl's SleepHooks
//    for the duration of the park (updateNextTimerEvent() on a changed earliest deadline;
//    kj::Timer::now() reads the live clock). Either report ends the park. The one thing a task
//    must never do is re-enter `promise.wait()` / `waitScope.poll()` on this thread: the loop is
//    already inside a wait(), and KJ refuses the nested one with a kj::Exception.
//
// Object relationships (one loop thread):
//
//   TokioAsyncIoContext                       -- kj::setupAsyncIo() analogue
//       ├── Own<TokioEventPort>               -- the kj::EventPort; one per thread
//       │       ├── kj::TimerImpl             -- fed from wait()/poll(); declared BEFORE the
//       │       │                                 Rust half so it outlives cancelled tasks
//       │       ├── rust::Box<TokioPort>      -- Sync but not Send; wake() is cross-thread
//       │       │       ├── tokio::Runtime (current_thread, I/O + time drivers)
//       │       │       └── Arc<SharedState>  -- Notify + `woken` latch + `in_wait` flag; the
//       │       │                                ONE thing every wake source touches
//       │       └── Own<kj::EventLoop>        -- constructed on the port; declared LAST so it
//       │                                        is destroyed first
//       │   (the port is also the TimerImpl's SleepHooks while parked)
//       └── Own<kj::WaitScope>
//
//   Thread-locals (loop thread only), all installed by construction / cleared by destruction:
//       LOOP_RUNTIME_HANDLE                   -- for kj_rs_tokio::current_handle()
//       LOOP_LOCAL_SET: Rc<LocalSet>          -- what kj_rs_tokio::spawn() enqueues onto and
//                                                wait()/poll() drive. Not a TokioPort member
//                                                because LocalSet is !Send; dropped by
//                                                TokioEventPort's destructor
//       activePort                            -- enforces one port per thread
//
//   Progress (`kj_rs_tokio::Progress`, progress.rs), once started:
//       TokioEventPort::ProgressProbe         -- a KJ event that counts once per pass through a
//                                                busy run queue, re-armed by wait() and by a
//                                                poll() that finds the queue empty
//       a beat task on LOOP_LOCAL_SET         -- counts while the loop sleeps
//
//   Wake sources -> SharedState.notify: wake() from any thread (kj::Executor,
//   CrossThreadPromiseFulfiller); on the loop thread setRunnable(true) and the SleepHooks timer
//   callback; and the planned timer deadline via tokio's timer wheel.
//
// Teardown order is structural, not a convention: ~TokioEventPort cancels the LocalSet's spawned
// tasks FIRST (they may own KJ promises whose destructors need the loop and timer), then destroys
// the loop (asserting its queue is empty), the runtime, and finally the timer.

#include <rust/cxx.h>

#include <kj/async.h>
#include <kj/exception.h>
#include <kj/time.h>
#include <kj/timer.h>

#include <cstddef>

namespace kj_rs_tokio {

// Rust types (port.rs, runtime.rs), defined by the generated bridge header. That header includes
// this one, so they are only declared here.
struct TokioPort;
struct BlockOnTask;

class TokioEventPort final: public kj::EventPort, private kj::TimerImpl::SleepHooks {
 public:
  explicit TokioEventPort(size_t maxBlockingThreads = 0);
  ~TokioEventPort() noexcept(false);
  KJ_DISALLOW_COPY_AND_MOVE(TokioEventPort);

  // kj::EventPort implementation. setRunnable(true) during wait() -- an event armed by a tokio
  // task running inside the park -- ends the park; kj::EventLoop guarantees setRunnable(false)
  // right before wait(), so that edge is always delivered.
  bool wait() override;
  bool poll() override;
  void wake() const override;
  void setRunnable(bool runnable) override;

  // The kj::EventLoop this port drives. Owned by the port (see the file comment).
  kj::EventLoop &getLoop() {
    assertOwnerThread();
    return *loop;
  }

  // Timer fed by this port. now() is frozen while KJ events run and advances only when the loop
  // waits, polls with KJ's queue empty, or busy polls and runs tokio (every BUSY_POLL_INTERVAL),
  // as stock KJ timers advance on every wait and poll (the port calls timerImpl.advanceTo() after
  // each of those; timers would silently never fire otherwise). The busy polls in between leave
  // it, so a due timer fires after the work a short burst of turns queued ahead of it.
  kj::Timer &getTimer() {
    assertOwnerThread();
    return timerImpl;
  }

  // The Rust half (runtime + wake state). Rust code on this thread can also reach the runtime
  // via kj_rs_tokio::current_handle() / kj_rs_tokio::spawn().
  const TokioPort &getRustPort() const {
    assertOwnerThread();
    return *rustPort;
  }

  // Cancel every task spawned onto this thread's LocalSet (kj_rs_tokio::spawn()), running their
  // destructors now. The destructor does this itself, first; TokioAsyncIoContext also does it
  // while its WaitScope is still alive. This terminal operation is a no-op when repeated.
  void cancelSpawnedTasks();

  // Starts the progress probe behind `kj_rs_tokio::Progress` (progress.rs, which says why it is
  // a KJ event), and arms it. Later calls only arm it.
  void startProgressProbe();

 private:
  class ProgressProbe;

  // Arms the progress probe, if it was started.
  void armProgressProbe();

  // kj::TimerImpl::SleepHooks, installed by wait() for the duration of the park (KJ clears them
  // in advanceTo()). KJ calls updateNextTimerEvent() whenever the earliest deadline changes; a
  // deadline sooner than the one this wait() was planned against ends the park. While installed,
  // kj::Timer::now() reads the live clock through getTimeWhileSleeping().
  void updateNextTimerEvent(kj::Maybe<kj::TimePoint> time) override;
  kj::TimePoint getTimeWhileSleeping() override {
    assertOwnerThread();
    return clock.now();
  }

  void assertOwnerThread() const;

  const kj::ThreadId ownerThread;
  const kj::MonotonicClock &clock;
  // Reads cost a busy poll nothing to speak of; it ticks every few milliseconds.
  const kj::MonotonicClock &coarseClock;
  // Declaration order is destruction order in reverse, and it matters: the progress probe, an
  // event in the loop's queue, is destroyed before `loop`, `loop` before `rustPort` (the
  // runtime), and that before `timerImpl`. The destructor body cancels spawned tasks before any
  // of them go.
  kj::TimerImpl timerImpl;
  ::rust::Box<TokioPort> rustPort;
  kj::Own<kj::EventLoop> loop;
  kj::Maybe<kj::Own<ProgressProbe>> progressProbe;

  // When tokio last ran, on the coarse clock: a wait() or a poll() that ran it returned. A poll()
  // while KJ still has events queued runs tokio, and advances the timer, again only once
  // BUSY_POLL_INTERVAL has passed since. Loop thread only.
  kj::TimePoint lastTokioTurn;

  // Whether KJ has been turning events since a wait() returned or a busy poll, so that a poll()
  // that finds the queue empty most likely follows the turn that emptied it, and KJ waits next.
  // Cleared by that poll(). Loop thread only.
  // TODO(cleanup): Remove `turning` and `poll_once()` once Cap'n Proto skips the empty-queue busy
  // poll in waitImpl() (https://github.com/capnproto/capnproto/pull/3007).
  bool turning = false;

  // The earliest timer deadline wait() computed its sleep from (none = no timer; sleep forever).
  // updateNextTimerEvent() compares against it so only a *sooner* deadline ends the park. Loop
  // thread only; meaningful only inside wait().
  kj::Maybe<kj::TimePoint> plannedNextEvent;

  // Guards the Rust call in cancelSpawnedTasks(): a cancelled task's drop can throw (a panic
  // surfaced as a kj::Exception by the cxx fork); if the caller is already unwinding, swallow
  // rather than std::terminate (same pattern as ~RustPromiseAwaiter in kj-rs/awaiter.c++).
  kj::UnwindDetector unwindDetector;
};

// Mirrors the shape of kj::setupAsyncIo() (see kj/async-io.h) for the tokio-backed loop. Owns
// the event port (and thus the per-thread tokio runtime and the kj::EventLoop) and the
// kj::WaitScope.
//
// Teardown: spawned tasks are cancelled first, while the WaitScope is still alive (the port's
// own destructor would do it too, but by then the WaitScope is gone), then the WaitScope, then
// the port (loop, runtime, timer -- see TokioEventPort). Bridged Rust futures that C++ co_awaits
// are separate: they are cancelled through KJ promise destruction and never outlive the loop.
struct TokioAsyncIoContext {
  explicit TokioAsyncIoContext(size_t maxBlockingThreads = 0)
      : port(kj::heap<TokioEventPort>(maxBlockingThreads)),
        waitScope(kj::heap<kj::WaitScope>(port->getLoop())) {
    // Inside promise.wait(), KJ polls the port after every turn, and the port decides how often
    // that runs tokio. A poll every n turns would let tokio wait n turns, and turns can be long:
    // a Durable Object's start takes tens of milliseconds in a slow build. A poll costs a turn a
    // coarse clock read. waitScope.poll() and promise.poll() take no busy polls: they poll the
    // port only once the queue is empty.
    waitScope->setBusyPollInterval(0);
  }
  ~TokioAsyncIoContext() noexcept(false);
  KJ_DISALLOW_COPY_AND_MOVE(TokioAsyncIoContext);

  kj::Own<TokioEventPort> port;
  kj::Own<kj::WaitScope> waitScope;

  TokioEventPort &getPort() {
    return *port;
  }
  kj::EventLoop &getLoop() {
    return port->getLoop();
  }
  kj::WaitScope &getWaitScope() {
    return *waitScope;
  }
  kj::Timer &getTimer() {
    return port->getTimer();
  }

  // For `kj_rs_tokio::Runtime::block_on` (runtime.rs): blocks in promise.wait() on the WaitScope
  // until the task block_on spawned on the LocalSet has ended (`task` awaits it).
  void blockOn(::rust::Box<BlockOnTask> task);

  // `kj::WaitScope::poll()`: turns events until none is queued, giving tokio a bounded pass
  // between rounds (TokioEventPort::poll()); never sleeps.
  void poll();
};

TokioAsyncIoContext setupTokioAsyncIo(size_t maxBlockingThreads = 0);

// The same on the heap, for the Rust `kj_rs_tokio::Runtime` to own. `maxBlockingThreads == 0`
// selects the default cap (`DEFAULT_MAX_BLOCKING_THREADS` in port.rs).
kj::Own<TokioAsyncIoContext> newTokioAsyncIoContext(size_t maxBlockingThreads = 0);

// `TokioEventPort::startProgressProbe()` on the port that drives this thread, for Rust
// (`kj_rs_tokio::watch_progress`). Fails if there is none.
void startProgressProbe();

}  // namespace kj_rs_tokio
