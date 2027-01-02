// Copyright (c) 2017-2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#pragma once

// The policy objects of a single-tenant runtime: optional memory limits, and the clock JavaScript
// sees. The worker factory gives them to every worker it compiles; `workerd repl` gives them to
// the isolate it evaluates input in. The production runtime supplies its own.

#include <workerd/io/actor-cache.h>
#include <workerd/io/io-channels.h>
#include <workerd/io/io-context.h>
#include <workerd/io/limit-enforcer.h>
#include <workerd/io/tracked-wasm-instance.h>

#include <kj/async.h>
#include <kj/debug.h>
#include <kj/refcount.h>
#include <kj/time.h>
#include <kj/timer.h>

#include <atomic>

namespace workerd::server {

// During lazy compilation another thread can interrupt startup through the limit enforcer.
// The returned scopes unregister the isolate. Once stopped, a termination stays pending until the
// scope from locked() ends, so that no JS can run to completion under that lock.
class StartupGuard: public kj::AtomicRefcounted {
 public:
  virtual ~StartupGuard() noexcept(false) = default;
  virtual kj::Own<void> enter(
      jsg::Lock& js, kj::OneOf<kj::Exception, kj::Duration>& limitErrorOrTime) const = 0;

  // Checked on every isolate lock, including after publication. Must never block.
  virtual bool holds() const = 0;

  // Whether shutdown has already requested that this compilation stop.
  virtual bool isStopped() const = 0;

  // A lock also covers JS outside enterStartupJs(), e.g. Proxy traps during export inspection.
  // The observer drops the returned scope before releasing the V8 lock.
  virtual kj::Own<void> locked(v8::Isolate* isolate) const = 0;
};

class SingleTenantIsolateLimitEnforcer final: public IsolateLimitEnforcer {
 public:
  explicit SingleTenantIsolateLimitEnforcer(kj::Maybe<size_t> heapLimit,
      kj::Own<kj::CrossThreadPromiseFulfiller<void>> terminationFulfiller,
      kj::Maybe<kj::Arc<StartupGuard>> guard = kj::none)
      : heapLimit(heapLimit),
        terminationFulfiller(kj::mv(terminationFulfiller)),
        guard(kj::mv(guard)) {}

  v8::Isolate::CreateParams getCreateParams() override {
    v8::Isolate::CreateParams params;
    KJ_IF_SOME(limit, heapLimit) {
      params.constraints.set_max_old_generation_size_in_bytes(limit);
      params.constraints.set_max_young_generation_size_in_bytes(
          kj::min(limit / 8, size_t{8} << 20));
    }
    return params;
  }
  void customizeIsolate(v8::Isolate* isolate) override {
    v8Isolate = isolate;
    if (heapLimit != kj::none) {
      isolate->AddNearHeapLimitCallback(&nearHeapLimit, this);
      // Last-resort GC runs between the callback and the allocation retry. Keep the
      // increase while the live heap is above V8's default restoration threshold (50%).
      // TODO(cleanup): V8 16.1 deprecates this. Move to RemoveNearHeapLimitCallback() with an
      //   explicit heap limit before V8 removes it.
      START_ALLOW_USE_DEPRECATED()
      isolate->AutomaticallyRestoreInitialHeapLimit();
      END_ALLOW_USE_DEPRECATED()
      installBackingStoreRetry(isolate);
      isolate->AddGCEpilogueCallback(&gcEpilogue, this, v8::kGCTypeMarkSweepCompact);
    }
  }
  // GuardedIsolateObserver needs the V8 isolate once construction completes.
  v8::Isolate* getCustomized() const {
    return v8Isolate;
  }
  ActorCacheSharedLruOptions getActorCacheLruOptions() override {
    return {.softLimit = 16 * (1ull << 20),
      .hardLimit = 128 * (1ull << 20),
      .staleTimeout = 30 * kj::SECONDS,
      .dirtyListByteLimit = 8 * (1ull << 20),
      .maxKeysPerRpc = 128,
      // In-memory-only actors: the cache never flushes to its (empty) backing storage.
      .neverFlush = true};
  }
  kj::Own<void> enterStartupJs(
      jsg::Lock& js, kj::OneOf<kj::Exception, kj::Duration>& limitErrorOrTime) const override {
    return enterStartup(js, limitErrorOrTime);
  }
  kj::Own<void> enterStartupPython(
      jsg::Lock& js, kj::OneOf<kj::Exception, kj::Duration>& limitErrorOrTime) const override {
    return enterStartup(js, limitErrorOrTime);
  }
  kj::Own<void> enterDynamicImportJs(
      jsg::Lock&, kj::OneOf<kj::Exception, kj::Duration>& limitErrorOrTime) const override {
    return kj::heap<MemoryLimitScope>(*this, limitErrorOrTime);
  }
  kj::Own<void> enterLoggingJs(jsg::Lock&, kj::OneOf<kj::Exception, kj::Duration>&) const override {
    return {};
  }
  kj::Own<void> enterInspectorJs(
      jsg::Lock&, kj::OneOf<kj::Exception, kj::Duration>&) const override {
    return {};
  }
  void completedRequest(kj::StringPtr id) const override {}
  bool exitJs(jsg::Lock& lock) const override {
    KJ_IF_SOME(limit, heapLimit) {
      auto* isolate = lock.v8Isolate;
      if (!hasExcessivelyExceededHeapLimit() &&
          isolate->GetHeapSize() + isolate->GetExternalMemory() > limit && usedBytes() > limit) {
        isolate->LowMemoryNotification();
        if (auto used = usedBytes(); used > limit) {
          condemn(used, limit);
        }
      }
    }
    return exceededHeapLimit.load(std::memory_order_acquire);
  }
  void reportMetrics(IsolateObserver& isolateMetrics) const override {}
  kj::Maybe<size_t> checkPbkdfIterations(jsg::Lock& lock, size_t iterations) const override {
    return kj::none;
  }
  bool hasExcessivelyExceededHeapLimit() const override {
    return exceededHeapLimit.load(std::memory_order_acquire);
  }
  const TrackedWasmInstanceList& getTrackedWasmInstances() const override {
    return trackedWasmInstances;
  }

  struct HeapLimitAdjustment {
    size_t newLimit;
    bool terminate;
  };

  static HeapLimitAdjustment adjustHeapLimit(
      size_t currentHeapLimit, size_t initialHeapLimit, size_t used, size_t limit) {
    // V8 retries a failed allocation just once. Double the limit to fit a large object.
    // Leave half the remaining space below the 4 GiB cage for callbacks during termination.
    constexpr size_t cage = size_t{4096} << 20;
    auto next = kj::min(currentHeapLimit * 2, (currentHeapLimit + cage) / 2);
    return {next, used >= limit || currentHeapLimit > initialHeapLimit};
  }

 private:
  struct MemoryLimitScope {
    const SingleTenantIsolateLimitEnforcer& enforcer;
    kj::OneOf<kj::Exception, kj::Duration>& limitErrorOrTime;
    MemoryLimitScope(const SingleTenantIsolateLimitEnforcer& enforcer,
        kj::OneOf<kj::Exception, kj::Duration>& limitErrorOrTime)
        : enforcer(enforcer),
          limitErrorOrTime(limitErrorOrTime) {}
    ~MemoryLimitScope() noexcept {
      if (enforcer.hasExcessivelyExceededHeapLimit()) {
        limitErrorOrTime = IoContext::memoryLimitException();
      }
    }
  };

  struct StartupScope {
    // Destroy `memoryScope` before `guardScope` so shutdown interruption takes precedence over
    // memory-limit termination and clears any pending V8 termination cleanly.
    kj::Own<void> guardScope;
    MemoryLimitScope memoryScope;
    StartupScope(kj::Own<void> guardScope,
        const SingleTenantIsolateLimitEnforcer& enforcer,
        kj::OneOf<kj::Exception, kj::Duration>& limitErrorOrTime)
        : guardScope(kj::mv(guardScope)),
          memoryScope(enforcer, limitErrorOrTime) {}
  };

  kj::Own<void> enterStartup(
      jsg::Lock& js, kj::OneOf<kj::Exception, kj::Duration>& limitErrorOrTime) const {
    kj::Own<void> guardScope;
    KJ_IF_SOME(g, guard) {
      guardScope = g->enter(js, limitErrorOrTime);
    }
    if (guardScope.get() == nullptr) {
      return kj::heap<MemoryLimitScope>(*this, limitErrorOrTime);
    }
    return kj::heap<StartupScope>(kj::mv(guardScope), *this, limitErrorOrTime);
  }

  size_t usedBytes() const {
    v8::HeapStatistics stats;
    v8Isolate->GetHeapStatistics(&stats);
    return stats.used_heap_size() + v8Isolate->GetExternalMemory();
  }

  void condemn(size_t used, size_t limit) const {
    if (!exceededHeapLimit.exchange(true, std::memory_order_acq_rel)) {
      KJ_LOG(WARNING, "Terminating Worker isolate due to memory pressure",
          Worker::Isolate::from(v8Isolate).getId(), used, limit);
      v8Isolate->TerminateExecution();
      if (terminationFulfiller.get() != nullptr) {
        terminationFulfiller->fulfill();
      }
    }
  }

  template <typename Isolate>
  static void installBackingStoreRetry(Isolate* isolate) {
    if constexpr (requires { &Isolate::SetBackingStoreAllocationFailureCallback; }) {
      isolate->SetBackingStoreAllocationFailureCallback([](v8::Isolate* current) {
        current->MemoryPressureNotification(v8::MemoryPressureLevel::kCritical);
      });
    }
  }

  static void gcEpilogue(
      v8::Isolate* isolate, v8::GCType type, v8::GCCallbackFlags flags, void* data) {
    auto* self = static_cast<SingleTenantIsolateLimitEnforcer*>(data);
    KJ_IF_SOME(limit, self->heapLimit) {
      if (self->exceededHeapLimit.load(std::memory_order_acquire)) {
        return;
      }
      // V8 enforces max_old_generation_size_in_bytes on JS heap, not on external memory
      // (ArrayBuffers, Wasm). Allow 50% headroom because V8 triggers full GC after external
      // memory grows by 50% of the heap limit and ArrayBuffers can take two passes to sweep.
      v8::HeapStatistics stats;
      isolate->GetHeapStatistics(&stats);
      auto used = stats.used_heap_size() + isolate->GetExternalMemory();
      if (stats.used_heap_size() > limit || used > limit + limit / 2) {
        self->condemn(used, limit);
      }
    }
  }

  static size_t nearHeapLimit(void* data, size_t currentHeapLimit, size_t initialHeapLimit) {
    auto* self = static_cast<SingleTenantIsolateLimitEnforcer*>(data);
    auto limit = KJ_ASSERT_NONNULL(self->heapLimit);
    auto used = self->usedBytes();
    auto [newLimit, terminate] = adjustHeapLimit(currentHeapLimit, initialHeapLimit, used, limit);
    if (terminate) self->condemn(used, limit);
    return newLimit;
  }

  kj::Maybe<size_t> heapLimit;
  v8::Isolate* v8Isolate = nullptr;
  mutable std::atomic<bool> exceededHeapLimit{false};
  kj::Own<kj::CrossThreadPromiseFulfiller<void>> terminationFulfiller;
  TrackedWasmInstanceList trackedWasmInstances;
  kj::Maybe<kj::Arc<StartupGuard>> guard;
};

class SingleTenantLimitEnforcer final: public LimitEnforcer {
 public:
  SingleTenantLimitEnforcer(
      const Worker::Isolate& isolate, kj::Maybe<kj::Rc<kj::ForkedPromise<void>>> termination)
      : isolate(kj::atomicAddRef(isolate)),
        terminated(kj::mv(termination)) {}

  kj::Own<void> enterJs(jsg::Lock& lock, IoContext& context) override {
    if (isCondemned()) {
      lock.v8Isolate->TerminateExecution();
    }
    return {};
  }
  void topUpActor() override {}
  void newSubrequest(bool isInHouse) override {}
  void newKvRequest(KvOpType op) override {}
  void newAnalyticsEngineRequest() override {}
  kj::Promise<void> limitDrain() override {
    return kj::NEVER_DONE;
  }
  kj::Promise<void> limitScheduled() override {
    return kj::NEVER_DONE;
  }
  kj::Duration getAlarmLimit() override {
    return 15 * kj::MINUTES;
  }
  size_t getBufferingLimit() override {
    return kj::maxValue;
  }
  kj::Maybe<EventOutcome> getLimitsExceeded() override {
    if (isCondemned()) {
      return EventOutcome::EXCEEDED_MEMORY;
    }
    return kj::none;
  }
  kj::Promise<void> onLimitsExceeded() override {
    KJ_IF_SOME(promise, terminated) {
      return promise->addBranch().then(
          []() { kj::throwException(IoContext::memoryLimitException()); });
    }
    return kj::NEVER_DONE;
  }
  void setCpuLimitNearlyExceededCallback(kj::Function<void()> cb) override {}
  void requireLimitsNotExceeded() override {
    if (isCondemned()) {
      kj::throwException(IoContext::memoryLimitException());
    }
  }
  void reportMetrics(RequestObserver& requestMetrics) override {}
  kj::Duration consumeTimeElapsedForPeriodicLogging() override {
    return 0 * kj::SECONDS;
  }
  size_t getSqliteMemoryUsage() const override {
    return 0;
  }

 private:
  bool isCondemned() const {
    return isolate->getLimitEnforcer().hasExcessivelyExceededHeapLimit();
  }

  kj::Own<const Worker::Isolate> isolate;
  kj::Maybe<kj::Rc<kj::ForkedPromise<void>>> terminated;
};

// The clock JavaScript sees: the calendar clock for `now()`, timers measured from a fresh
// monotonic reading so that time spent in JavaScript since the last poll does not shorten them.
class WorkerTimerChannel final: public TimerChannel {
 public:
  WorkerTimerChannel(kj::Timer& timer, const kj::MonotonicClock& monotonicClock)
      : timer(timer),
        monotonicClock(monotonicClock) {}

  void syncTime() override {}
  kj::Date now(kj::Maybe<kj::Date>) override {
    return kj::systemPreciseCalendarClock().now();
  }
  kj::Promise<void> atTime(kj::Date when) override {
    return timer.atTime(monotonicClock.now() + (when - now(kj::none)));
  }
  kj::Promise<void> afterLimitTimeout(kj::Duration t) override {
    return timer.atTime(monotonicClock.now() + t);
  }
  kj::TimePoint nowForLimitTimeout() override {
    return monotonicClock.now();
  }

 private:
  kj::Timer& timer;
  const kj::MonotonicClock& monotonicClock;
};

}  // namespace workerd::server
