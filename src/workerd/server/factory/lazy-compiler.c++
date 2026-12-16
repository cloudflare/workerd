// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include "worker-factory-impl.h"

#include <kj/thread.h>

#include <atomic>
#if !_WIN32
#include <pthread.h>
#endif

using namespace kj_rs;

namespace workerd::server {
namespace {

// Give startup JS a chance to unwind through its normal limit handler before interrupting
// arbitrary JS under a lock (including bootstrap and Proxy traps during export inspection).
constexpr auto STOP_GRACE = 200 * kj::MILLISECONDS;

class CompileStop final: public StartupGuard {
 public:
  kj::Own<void> enter(
      jsg::Lock& js, kj::OneOf<kj::Exception, kj::Duration>& limitErrorOrTime) const override;
  bool holds() const override {
    return !ended.load(std::memory_order_acquire);
  }
  bool isStopped() const override {
    return stoppedFlag.load(std::memory_order_acquire);
  }
  kj::Own<void> locked(v8::Isolate* isolate) const override;
  void stop() const;
  void terminate() const;
  void end() const;
  void waitForTest(bool afterStartup) const;

 private:
  // Both the snapshot zygote and the serving isolate use this guard. An isolate remains
  // alive under its lock until the compiler removes it from these lists under the mutex.
  struct State {
    bool stopped = false;
    bool startupExited = false;
    kj::Vector<v8::Isolate*> running;
    kj::Vector<v8::Isolate*> locked;
  };
  kj::MutexGuarded<State> state;
  // Written under `state` in stop() and end(); read lock-free on the hot path and between phases.
  mutable std::atomic<bool> stoppedFlag{false};
  mutable std::atomic<bool> ended{false};
};

void removeIsolate(kj::Vector<v8::Isolate*>& isolates, v8::Isolate* isolate) {
  for (auto i: kj::indices(isolates)) {
    if (isolates[i] == isolate) {
      isolates[i] = isolates.back();
      isolates.removeLast();
      return;
    }
  }
}

kj::Own<void> CompileStop::enter(
    jsg::Lock& js, kj::OneOf<kj::Exception, kj::Duration>& limitErrorOrTime) const {
  auto isolate = js.v8Isolate;
  {
    auto lock = state.lockExclusive();
    if (ended.load(std::memory_order_relaxed)) return {};
    if (lock->stopped) {
      // The caller reads the limit error when startup unwinds without a JS exception.
      limitErrorOrTime = compileStopped();
      throw jsg::JsExceptionThrown();
    }
    lock->running.add(isolate);
  }
  return kj::heap(kj::defer([self = addRefToThis(), isolate, &limitErrorOrTime]() {
    auto lock = self->state.lockExclusive();
    removeIsolate(lock->running, isolate);
    lock->startupExited = true;
    if (lock->stopped) {
      limitErrorOrTime = compileStopped();
      // V8 can finish the call before it observes the termination request.
      isolate->CancelTerminateExecution();
    }
  }));
}

kj::Own<void> CompileStop::locked(v8::Isolate* isolate) const {
  auto lock = state.lockExclusive();
  if (!holds()) return {};
  lock->locked.add(isolate);
  if (lock->stopped) isolate->TerminateExecution();
  return kj::heap(kj::defer([self = addRefToThis(), isolate]() {
    auto lock = self->state.lockExclusive();
    removeIsolate(lock->locked, isolate);
    // No further termination can reach this lock. V8 must never be unlocked with one pending.
    if (lock->stopped) isolate->CancelTerminateExecution();
  }));
}

void CompileStop::waitForTest(bool afterStartup) const {
  auto ready = [&](const State& s) {
    if (ended.load(std::memory_order_acquire) || s.stopped) return true;
    return afterStartup ? (s.startupExited && !s.locked.empty()) : !s.running.empty();
  };
  bool reached = state.when(ready, ready, 10 * kj::SECONDS);
  KJ_REQUIRE(reached, "timed out waiting for lazy compiler to enter JS");
}

void CompileStop::stop() const {
  auto lock = state.lockExclusive();
  if (ended.load(std::memory_order_relaxed)) return;
  lock->stopped = true;
  stoppedFlag.store(true, std::memory_order_release);
  for (auto isolate: lock->running) isolate->TerminateExecution();
}

void CompileStop::terminate() const {
  auto lock = state.lockExclusive();
  if (ended.load(std::memory_order_relaxed)) return;
  lock->stopped = true;
  stoppedFlag.store(true, std::memory_order_release);
  for (auto isolate: lock->locked) {
    isolate->TerminateExecution();
  }
}

void CompileStop::end() const {
  auto lock = state.lockExclusive();
  ended.store(true, std::memory_order_release);
}

using Program = kj::Own<WorkerProgram>;
struct Job {
  WorkerSpec spec;
  uint32_t configService;
  kj::Array<uint64_t> ctxExports;
  kj::Own<kj::CrossThreadPromiseFulfiller<void>> terminationFulfiller;
  kj::Own<kj::CrossThreadPromiseFulfiller<Program>> fulfiller;
};

}  // namespace

kj::Exception compileStopped() {
  return KJ_EXCEPTION(DISCONNECTED, "jsg.Error: the server stopped while the Worker started");
}

// One FIFO per factory. Only the owning loop starts or joins the thread. The compiler
// retires as soon as it runs out of jobs, under the same mutex that enqueues them.
class LazyCompiler final {
 public:
  explicit LazyCompiler(const WorkerFactory& factory)
      : factory(factory),
        logger(kj::getExceptionCallback().getThreadInitializer()) {}
  KJ_DISALLOW_COPY_AND_MOVE(LazyCompiler);
  ~LazyCompiler() noexcept(false);
  kj::Promise<Program> compile(const WorkerSpec& spec,
      uint32_t configService,
      ::rust::Slice<const uint64_t> ctxExports,
      kj::Own<kj::CrossThreadPromiseFulfiller<void>> terminationFulfiller);
  // Signals stop, rejects queued jobs, and interrupts in-flight JS without blocking the caller.
  void requestStop();
  void waitForTest(bool afterStartup);

 private:
  struct Queue {
    kj::Vector<kj::Own<Job>> jobs;
    bool running = false;
    bool stopping = false;
    kj::Maybe<kj::Arc<CompileStop>> compiling;
  };
  const WorkerFactory& factory;
  kj::MutexGuarded<Queue> queue;
  kj::Function<void(kj::Function<void()>)> logger;
#if _WIN32
  kj::Maybe<kj::Own<kj::Thread>> thread;
#else
  kj::Maybe<pthread_t> thread;
#endif

  void spawn();
  void join();
  void run();
  void runJobs();
  void failQueue(kj::Exception&& exception);
};

void LazyCompiler::requestStop() {
  auto lock = queue.lockExclusive();
  lock->stopping = true;
  for (auto& job: lock->jobs) {
    if (job.get() != nullptr) job->fulfiller->reject(compileStopped());
  }
  lock->jobs = {};
  KJ_IF_SOME(guard, lock->compiling) {
    guard->stop();
    guard->terminate();
  }
}

void LazyCompiler::waitForTest(bool afterStartup) {
  auto guard = queue.when([](const Queue& q) { return q.compiling != kj::none || q.stopping; },
      [](Queue& q) -> kj::Maybe<kj::Arc<CompileStop>> {
    return q.compiling.map([](const kj::Arc<CompileStop>& g) { return g.addRef(); });
  }, 10 * kj::SECONDS);
  KJ_IF_SOME(active, guard) {
    active->waitForTest(afterStartup);
  } else {
    KJ_FAIL_REQUIRE("lazy compiler did not start compiling before timeout");
  }
}

LazyCompiler::~LazyCompiler() noexcept(false) {
  {
    auto lock = queue.lockExclusive();
    lock->stopping = true;
    for (auto& job: lock->jobs) {
      if (job.get() != nullptr) job->fulfiller->reject(compileStopped());
    }
    lock->jobs = {};
    KJ_IF_SOME(guard, lock->compiling) {
      guard->stop();
    }
    // A trap can run more than once, e.g. while inspecting another export.
    while (lock->compiling != kj::none) {
      lock.wait([](const Queue& q) { return q.compiling == kj::none; }, STOP_GRACE);
      KJ_IF_SOME(guard, lock->compiling) {
        guard->terminate();
      }
    }
  }
  join();
}

kj::Promise<Program> LazyCompiler::compile(const WorkerSpec& spec,
    uint32_t configService,
    ::rust::Slice<const uint64_t> ctxExports,
    kj::Own<kj::CrossThreadPromiseFulfiller<void>> terminationFulfiller) {
  auto paf = kj::newPromiseAndCrossThreadFulfiller<Program>();
  auto job = kj::heap<Job>(Job{spec, configService, ctxExports.as<KjCopy>(),
    kj::mv(terminationFulfiller), kj::mv(paf.fulfiller)});
  bool idle;
  {
    auto lock = queue.lockExclusive();
    if (lock->stopping) {
      job->fulfiller->reject(compileStopped());
      return kj::mv(paf.promise);
    }
    lock->jobs.add(kj::mv(job));
    idle = !lock->running;
    lock->running = true;
  }
  if (idle) {
    KJ_IF_SOME(exception, kj::runCatchingExceptions([&]() {
      join();
      spawn();
    })) {
      failQueue(kj::mv(exception));
    }
  }
  return kj::mv(paf.promise);
}

void LazyCompiler::failQueue(kj::Exception&& exception) {
  // Use OVERLOADED for thread-spawn / compiler-thread infrastructure failures so callers can
  // distinguish transient resource exhaustion from deterministic Worker startup errors.
  auto infraError = KJ_EXCEPTION(OVERLOADED, kj::str(exception.getDescription()));
  auto lock = queue.lockExclusive();
  for (auto& job: lock->jobs) {
    if (job.get() != nullptr) job->fulfiller->reject(infraError.clone());
  }
  lock->jobs = {};
  lock->running = false;
}

void LazyCompiler::run() {
  logger([this]() {
    KJ_IF_SOME(exception, kj::runCatchingExceptions([this]() { runJobs(); })) {
      failQueue(kj::mv(exception));
    }
  });
}

void LazyCompiler::runJobs() {
  for (size_t next = 0;; ++next) {
    kj::Own<Job> job;
    auto guard = kj::arc<CompileStop>();
    {
      auto lock = queue.lockExclusive();
      if (lock->stopping || next == lock->jobs.size()) {
        lock->jobs = {};
        lock->running = false;
        return;
      }
      job = kj::mv(lock->jobs[next]);
      lock->compiling = guard.addRef();
    }
    bool completed = false;
    KJ_DEFER({
      if (!completed) {
        auto lock = queue.lockExclusive();
        guard->end();
        lock->compiling = kj::none;
      }
    });
    Program program;
    auto error = kj::runCatchingExceptions([&]() {
      program = compileLazyProgram(factory, job->spec, job->configService, job->ctxExports,
          guard.addRef(), kj::mv(job->terminationFulfiller));
    });
    // Stop and publication are mutually exclusive. Once published, the guard can never
    // terminate JS on the serving thread.
    auto lock = queue.lockExclusive();
    guard->end();
    lock->compiling = kj::none;
    completed = true;
    if (lock->stopping) {
      job->fulfiller->reject(compileStopped());
    } else KJ_IF_SOME(exception, error) {
      job->fulfiller->reject(kj::mv(exception));
    } else {
      job->fulfiller->fulfill(kj::mv(program));
    }
  }
}

void LazyCompiler::spawn() {
#if _WIN32
  thread = kj::heap<kj::Thread>([this]() { run(); });
#else
  constexpr size_t COMPILER_STACK_SIZE = 8 << 20;
  pthread_attr_t attributes;
  int error = pthread_attr_init(&attributes);
  if (error != 0) KJ_FAIL_SYSCALL("pthread_attr_init", error);
  KJ_DEFER(pthread_attr_destroy(&attributes));
  error = pthread_attr_setstacksize(&attributes, COMPILER_STACK_SIZE);
  if (error != 0) KJ_FAIL_SYSCALL("pthread_attr_setstacksize", error);
  auto body = [](void* compiler) -> void* {
    static_cast<LazyCompiler*>(compiler)->run();
    return nullptr;
  };
  pthread_t started;
  error = pthread_create(&started, &attributes, body, this);
  if (error != 0) KJ_FAIL_SYSCALL("pthread_create", error);
  thread = started;
#endif
}

void LazyCompiler::join() {
#if _WIN32
  thread = kj::none;
#else
  KJ_IF_SOME(running, thread) {
    int error = pthread_join(running, nullptr);
    KJ_ASSERT(error == 0, "pthread_join failed", error);
    thread = kj::none;
  }
#endif
}

void factory_enable_compiler_test(const WorkerFactory& factory, size_t workerId) {
  factory.getImpl().compilerTestId = workerId;
}

void factory_stop_compiler(const WorkerFactory& factory) {
  auto& impl = factory.getImpl();
  impl.compilerStopped = true;
  if (impl.compiler.get() != nullptr) impl.compiler->requestStop();
}

void joinLazyCompiler(const WorkerFactory& factory) {
  auto& impl = factory.getImpl();
  impl.compilerStopped = true;
  impl.compiler = nullptr;
}

void waitForLazyCompilerForTest(const WorkerFactory& factory, bool afterStartup) {
  auto& impl = factory.getImpl();
  KJ_ASSERT(impl.compiler.get() != nullptr);
  impl.compiler->waitForTest(afterStartup);
}

kj::Promise<kj::Own<CompiledWorker>> factory_compile_lazy_worker(const WorkerFactory& factory,
    const WorkerSpec& spec,
    uint32_t configService,
    ::rust::Slice<const uint64_t> ctxExports) {
  auto& impl = factory.getImpl();
  if (impl.compilerStopped) kj::throwFatalException(compileStopped());
  if (impl.compiler.get() == nullptr) impl.compiler = kj::heap<LazyCompiler>(factory);
  // Create the memory-limit termination promise on the serving loop so `WorkerProgram` crosses
  // from the compiler thread with no event-loop state attached.
  kj::Maybe<kj::Rc<kj::ForkedPromise<void>>> termination;
  kj::Own<kj::CrossThreadPromiseFulfiller<void>> terminationFulfiller;
  if (spec.memory_limit_mb > 0) {
    auto pair = kj::newPromiseAndCrossThreadFulfiller<void>();
    termination = kj::rc<kj::ForkedPromise<void>>(pair.promise.fork());
    terminationFulfiller = kj::mv(pair.fulfiller);
  }
  auto pending =
      impl.compiler->compile(spec, configService, ctxExports, kj::mv(terminationFulfiller));
  KJ_IF_SOME(id, impl.compilerTestId) {
    KJ_LOG(WARNING, kj::str("lazy job ", id, " ", spec.name));
  }
  auto program = co_await pending;
  if (impl.compilerStopped) kj::throwFatalException(compileStopped());
  program->termination = kj::mv(termination);
  // The timer channel and waitUntil task set belong to the loop awaiting this promise.
  co_return kj::heap<CompiledWorker>(
      kj::refcounted<CompiledWorker::Impl>(factory, kj::mv(*program)));
}

}  // namespace workerd::server
