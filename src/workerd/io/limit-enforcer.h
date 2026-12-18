// Copyright (c) 2017-2022 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#pragma once

#include <workerd/io/outcome.capnp.h>

#include <v8-isolate.h>

#include <kj/async.h>   // For Promise
#include <kj/memory.h>  // for Own
#include <kj/one-of.h>  // for OneOf
#include <kj/time.h>    // for Duration

namespace workerd {
class IsolateObserver;
class RequestObserver;
class TrackedWasmInstanceList;

struct ActorCacheSharedLruOptions;
class IoContext;

namespace jsg {
class Lock;
}  // namespace jsg

static constexpr size_t DEFAULT_MAX_PBKDF2_ITERATIONS = 100'000;
static constexpr uint64_t DEFAULT_MAX_SCRYPT_COST = 1u << 20;

// Interface for an object that enforces resource limits on an Isolate level.
//
// See also LimitEnforcer, which enforces on a per-request level.
class IsolateLimitEnforcer: public kj::Refcounted {
 public:
  // Get CreateParams to pass when constructing a new isolate.
  virtual v8::Isolate::CreateParams getCreateParams() = 0;

  // Further customize the isolate immediately after startup.
  virtual void customizeIsolate(v8::Isolate* isolate) = 0;

  virtual ActorCacheSharedLruOptions getActorCacheLruOptions() = 0;

  // Like LimitEnforcer::enterJs(), but used to enforce limits on script startup.
  //
  // When the returned scope object is dropped, if a limit was exceeded, then `error` will be
  // filled in to indicate what happened, otherwise it is left null.
  virtual kj::Own<void> enterStartupJs(
      jsg::Lock& lock, kj::OneOf<kj::Exception, kj::Duration>& limitErrorOrTime) const = 0;

  // used to enforce limits on Python script startup.
  virtual kj::Own<void> enterStartupPython(
      jsg::Lock& lock, kj::OneOf<kj::Exception, kj::Duration>& limitErrorOrTime) const = 0;

  // Like enterStartupJs(), but used when compiling a dynamically-imported module.
  virtual kj::Own<void> enterDynamicImportJs(
      jsg::Lock& lock, kj::OneOf<kj::Exception, kj::Duration>& limitErrorOrTime) const = 0;

  // Like enterStartupJs(), but used to enforce tight limits in cases where we just intend
  // to log an error to the inspector or the like.
  virtual kj::Own<void> enterLoggingJs(
      jsg::Lock& lock, kj::OneOf<kj::Exception, kj::Duration>& limitErrorOrTime) const = 0;

  // Like enterStartupJs(), but used when receiving commands via the inspector protocol.
  virtual kj::Own<void> enterInspectorJs(
      jsg::Lock& lock, kj::OneOf<kj::Exception, kj::Duration>& limitErrorOrTime) const = 0;

  // Notifies the enforcer that a request has been completed. The enforcer is more lenient about
  // limits if several requests have been completed, vs. if limits are broken right off the bat.
  virtual void completedRequest(kj::StringPtr id) const = 0;

  // Called whenever exiting JavaScript execution (i.e. releasing the isolate lock). The enforcer
  // may perform some resource usage checks at this time.
  //
  // Returns true if the isolate has exceeded limits and become condemned.
  virtual bool exitJs(jsg::Lock& lock) const = 0;

  // Report resource usage metrics to the given isolate metrics object.
  virtual void reportMetrics(IsolateObserver& isolateMetrics) const = 0;

  // Called when performing a crypto key derivation function (like pbkdf2) to determine if
  // if the requested number of iterations is acceptable. If kj::none is returned, the
  // number of iterations requested is acceptable. If a number is returned, the requested
  // iterations is unacceptable and the return value specifies the maximum.
  virtual kj::Maybe<size_t> checkPbkdfIterations(jsg::Lock& js, size_t iterations) const {
    // By default, historically we've limited this to 100,000 iterations max. We'll set
    // that as the default for now. To set a default of no-limit, this would be changed
    // to return kj::none. Note, this current default limit is *WAY* below the recommended
    // minimum iterations for pbkdf2.
    // TODO(maybe): We might consider emitting a warning if the number of iterations is
    // too low to be safe.
    if (iterations > DEFAULT_MAX_PBKDF2_ITERATIONS) return DEFAULT_MAX_PBKDF2_ITERATIONS;
    return kj::none;
  }

  virtual kj::Maybe<uint64_t> checkScryptCost(
      jsg::Lock& js, uint32_t N, uint32_t r, uint32_t p) const {
    // Saturate to avoid overflow in the product.
    if (N > DEFAULT_MAX_SCRYPT_COST || r > DEFAULT_MAX_SCRYPT_COST || p > DEFAULT_MAX_SCRYPT_COST)
      return DEFAULT_MAX_SCRYPT_COST;
    uint64_t cost = static_cast<uint64_t>(N) * r * p;
    if (cost > DEFAULT_MAX_SCRYPT_COST) return DEFAULT_MAX_SCRYPT_COST;
    return kj::none;
  }

  // Called when a Blob is being created to determine the maximum allowed size of the Blob.
  virtual size_t getBlobSizeLimit() const {
    return 128 * 1024 * 1024;  // 128 MB
  }

  // How long a Durable Object storage operation may hold the output gate before the gate breaks
  // and the object is reset. This only protects against total hangs. Lowering it much in
  // production is risky, since a low timeout can fire spuriously under heavy CPU load and fail
  // requests that would otherwise succeed; tests lower it to exercise the timeout quickly.
  virtual kj::Duration getOutputGateTimeout() const {
    return 30 * kj::SECONDS;
  }

  // How long a Durable Object's `blockConcurrencyWhile()` callback may run before the input gate
  // breaks and the object is reset. Matches `getOutputGateTimeout()`'s default of 30s; tests lower
  // it to exercise the timeout quickly.
  virtual kj::Duration getInputGateTimeout() const {
    return 30 * kj::SECONDS;
  }

  // IoContext::awaitJs() calls this when the promise it waits for is never settled, which can be
  // in a GC finalizer or without the isolate lock, so it must neither enter V8 nor need the lock.
  virtual bool hasExcessivelyExceededHeapLimit() const = 0;

  // Returns the TrackedWasmInstanceList for this isolate. Subclasses own the list and provide
  // it here. The returned object provides lock-guarded mutation methods and a read-only accessor
  // for signal-handler use.
  virtual const TrackedWasmInstanceList& getTrackedWasmInstances() const = 0;

  // Inserts a custom mark event named `name` into this isolate's perf event data stream. At
  // present, this is only implemented internally. Call this function from various APIs to be able
  // to correlate perf event data with usage of those APIs.
  //
  // TODO(cleanup): This isn't strictly related to limit enforcement, so it's a bit odd here. It's
  //  observability-related. However, our internal perf event observability is fairly tightly
  //  coupled with our CPU time limiting system, so adding this function here is a path of least
  //  resistance.
  virtual void markPerfEvent(kj::LiteralStringConst name) const {};
};

// Abstract interface that enforces resource limits on a IoContext.
class LimitEnforcer {
 public:
  // Called just after taking the isolate lock, before executing JavaScript code, to enforce
  // limits on that code execution, particularly the CPU limit. The returned `Own<void>` should
  // be dropped when JavaScript is done, before unlocking the isolate.
  virtual kj::Own<void> enterJs(jsg::Lock& lock, IoContext& context) = 0;

  // Called on each new event delivered that should cause an actor's resource limits to be
  // "topped up". This method does nothing if the IoContext is not an actor. Note that this must
  // not be called while in a JS scope, i.e. when `enterJs()` has been called and the returned
  // object not yet dropped.
  virtual void topUpActor() = 0;
  // TODO(cleanup): This is called in WebSocket and JsRpcTargetBase when receiving an event, but
  // should we do something more generic like use a membrane to detect any incoming RPC call?

  // Called before starting a new subrequest. Throws a JSG exception if the limit has been
  // reached.
  //
  // `isInHouse` is true for types of subrequests which we need to be "in house" (i.e. to another
  // Cloudflare service, like Workers KV) and thus should not be subject to the same limits as
  // external subrequests.
  virtual void newSubrequest(bool isInHouse) = 0;

  enum class KvOpType { GET, GET_WITH, PUT, LIST, DELETE, GET_BULK };
  // Called before starting a KV operation. Throws a JSG exception if the operation should be
  // blocked due to exceeding limits, such as the free tier daily operation limit.
  virtual void newKvRequest(KvOpType op) = 0;

  // Called before starting an attempt to write to the Analytics Engine. Throws
  // a JSG exception if the operation should be blocked due to exceeding limits.
  virtual void newAnalyticsEngineRequest() = 0;

  // Applies a time limit to draining a request (i.e. waiting for `waitUntil()`s after the
  // response has been sent). Returns a promise that will resolve (without error) when the time
  // limit has expired. This should be joined with the drain task.
  //
  // This should not be called for actors, which are evicted when the supervisor decides to
  // evict them, not on a timeout basis.
  virtual kj::Promise<void> limitDrain() = 0;

  // Like limitDrain() but applies a time limit to scheduled event processing.
  virtual kj::Promise<void> limitScheduled() = 0;

  // Like limitDrain() and limitScheduled() but applies a time limit to alarm event processing.
  virtual kj::Duration getAlarmLimit() = 0;

  // Wall-clock budget for a Durable Object's onHibernate handler. The budget is enforced by a
  // timer, which only fires when the isolate yields, so it doesn't bound a handler that spins the
  // CPU; see limitOnHibernateCpu().
  virtual kj::Duration getOnHibernateLimit() {
    return 10 * kj::SECONDS;
  }

  // Called after the onHibernate handler's request is delivered, before the handler runs. Embedders
  // that enforce CPU time can cap the handler's CPU time here; otherwise it gets the CPU
  // allowance of any other actor event. workerd's local server doesn't enforce CPU time.
  virtual void limitOnHibernateCpu() {}

  // Gets a byte size limit to apply to operations that will buffer a possibly large amount of
  // data in C++ memory, such as reading an entire HTTP response into an `ArrayBuffer`.
  virtual size_t getBufferingLimit() = 0;

  // Reserves memory for the state a replayable actor call retains so it can be retried. Returns
  // none if the reservation would exceed the budget, in which case the call is sent without
  // retries. The returned handle releases the reservation when destroyed.
  virtual kj::Maybe<kj::Own<void>> tryReserveActorCallReplayMemory(size_t bytes) {
    return kj::none;
  }

  // If a limit has been exceeded which prevents further JavaScript execution, such as the CPU or
  // memory limit, returns a request status code indicating which one. Returns null if no limits
  // are exceeded.
  virtual kj::Maybe<EventOutcome> getLimitsExceeded() = 0;

  // Returns a promise that will reject if and when a limit is exceeded that prevents further
  // JavaScript execution, such as the CPU or memory limit.
  virtual kj::Promise<void> onLimitsExceeded() = 0;
  // Sets a callback to call when the cpu limit is nearly exceeded. The callback must be signal safe
  // and cannot take the isolate lock.
  virtual void setCpuLimitNearlyExceededCallback(kj::Function<void()>) = 0;

  // Throws an exception if a limit has already been exceeded which prevents further JavaScript
  // execution, such as the CPU or memory limit.
  virtual void requireLimitsNotExceeded() = 0;

  // Report resource usage metrics to the given request metrics object.
  virtual void reportMetrics(RequestObserver& requestMetrics) = 0;

  // Only used downstream for internal metrics.
  virtual kj::Duration consumeTimeElapsedForPeriodicLogging() = 0;

  // Only used for internal metrics.
  virtual size_t getSqliteMemoryUsage() const = 0;
};

}  // namespace workerd
