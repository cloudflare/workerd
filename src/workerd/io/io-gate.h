// Copyright (c) 2017-2022 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#pragma once
// An I/O gate allows someone to "lock" a type of I/O so that other concurrent tasks trying to
// perform that type of I/O are blocked until the lock is released.
//
// I/O gates are used in actors to implement consistency guarantees, allowing in-memory state and
// storage to be synchronized.
//
// Each Actor has two main gates:
// - Input gate: While locked, blocks all incoming I/O events of any type from being delivered to
//   the actor, other than the specific event or events that hold the lock. This includes
//   blocking responses to subrequests, timer events, input streams, etc. Used when storage
//   operations are outstanding, so that awaiting a storage operation does not risk allowing
//   concurrent events that render the state inconsistent.
// - Output gate: While locked, blocks all outgoing messages from an actor that would allow the
//   rest of the world to observe the actor's state. Held while writes that have been confirmed
//   to the application are still being flushed to disk. If the flush fails, these messages will
//   never be sent, so that the rest of the world cannot observe a prematurely-confirmed write.

#include <workerd/io/trace.h>

#include <kj/async.h>
#include <kj/list.h>
#include <kj/map.h>
#include <kj/memory.h>
#include <kj/one-of.h>
#include <kj/sticky-flag.h>

namespace workerd {

using kj::uint;

// An InputGate blocks incoming events from being delivered to an actor while the lock is held.
class InputGate {

 public:
  // Hooks that can be used to customize InputGate behavior.
  //
  // Technically, everything implemented here could be accomplished by a class that wraps
  // InputGate, but the part of the code that wants to implement these hooks (Worker::Actor)
  // is far away from the part of the code that calls into the InputGate (ActorCache), and so
  // it was more convenient to give Worker::Actor a way to inject behavior into InputGate which
  // would kick in when ActorCache tried to use it.
  class Hooks {

   public:
    // Optionally track metrics. In practice these are implemented by MetricsCollector::Actor, but
    // we don't want to depend on that class from here.
    virtual void inputGateLocked() {}
    virtual void inputGateReleased() {}
    virtual void inputGateWaiterAdded() {}
    virtual void inputGateWaiterRemoved() {}

    static const Hooks DEFAULT;
  };

  // Hooks has no member variables, so const_cast is acceptable.
  InputGate(Hooks& hooks = const_cast<Hooks&>(Hooks::DEFAULT));
  ~InputGate() noexcept;

  class CriticalSection;

  // A lock that blocks all new events from being delivered while it exists.
  class Lock {
   public:
    KJ_DISALLOW_COPY(Lock);
    Lock(Lock&& other) noexcept
        : gate(other.gate),
          cs(kj::mv(other.cs)),
          lockSpan(kj::mv(other.lockSpan)) {
      other.gate = nullptr;
    }
    ~Lock() noexcept(false) {
      if (gate != nullptr) {
        lockSpan.setTag("waiters"_kjc, static_cast<int64_t>(gate->waiters.size()));
        lockSpan.setTag("lock_count"_kjc, static_cast<int64_t>(gate->lockCount));
        gate->releaseLock();
      }
    }

    // Increments the lock's refcount, returning a duplicate `Lock`. All `Lock`s must be dropped
    // before the gate is unlocked.
    Lock addRef(SpanParent parentSpan) {
      return Lock(*gate, kj::mv(parentSpan));
    }

    // Start a new critical section from this lock. After `wait()` has been called on the returned
    // critical section for the first time, no further Locks will be handed out by
    // InputGate::wait() until the CriticalSection has been dropped.
    //
    // CriticalSections can be nested. If this Lock is itself part of a CriticalSection, the new
    // CriticalSection will be nested within it and the outer CriticalSection's wait() won't
    // produce a Lock again until the inner CriticalSection is dropped.
    kj::Own<CriticalSection> startCriticalSection();

    // If this lock was taken in a CriticalSection, return it.
    kj::Maybe<CriticalSection&> getCriticalSection();

    bool isFor(const InputGate& gate) const;

    inline bool operator==(const Lock& other) const {
      return gate == other.gate;
    }

   private:
    // Becomes null on move.
    InputGate* gate;

    kj::Maybe<kj::Own<CriticalSection>> cs;

    SpanBuilder lockSpan;

    Lock(InputGate& gate, SpanParent parentSpan);
    friend class InputGate;
  };

  // Wait until there are no `Lock`s, then create a new one and return it.
  //
  // If parentSpan is provided, child spans will be created to track:
  // - Time spent waiting for the lock (if waiting is required)
  // - Time spent holding the lock
  kj::Promise<Lock> wait(SpanParent parentSpan);

  // Rejects if and when calls to `wait()` become broken due to a failed critical section. The
  // actor should be shut down in this case. This promise never resolves, only rejects.
  kj::Promise<void> onBroken();

  bool isBroken() const {
    return brokenException != kj::none;
  }

  bool isLocked() const {
    return lockCount > 0;
  }

 private:
  Hooks& hooks;

  // How many instances of `Lock` currently exist? When this reaches zero, we'll release some
  // waiters.
  uint lockCount = 0;

  // CriticalSection inherits InputGate for implementation convenience (since much implementation
  // is shared).
  bool isCriticalSection = false;

  struct Waiter {
    Waiter(kj::PromiseFulfiller<Lock>& fulfiller,
        InputGate& gate,
        bool isChildWaiter,
        SpanParent parentSpan);
    ~Waiter() noexcept(false);

    kj::PromiseFulfiller<Lock>& fulfiller;
    InputGate* gate;
    bool isChildWaiter;
    kj::ListLink<Waiter> link;

    // Span tracking how long we wait for the lock. Ends when Waiter is destroyed.
    SpanBuilder waitSpan;
    // Parent span to pass to Lock when it's created.
    SpanParent lockSpanParent;
  };

  kj::List<Waiter, &Waiter::link> waiters;

  // Waiters representing CriticalSections that are ready to start. These take priority over other
  // waiters.
  kj::List<Waiter, &Waiter::link> waitingChildren;

  kj::StickyFlag brokenFlag;
  kj::Maybe<kj::Exception> brokenException;

  void releaseLock();

  // Called when a critical section fails. All future waiters will throw this exception.
  void setBroken(const kj::Exception& e);
};

// A CriticalSection is a procedure that must not be interrupted by anything "external".
// While a CriticalSection is running, all events that were not initiated by the
// CriticalSection itself will be blocked from being delivered.
//
// The difference between a Lock and a CriticalSection is that a critical section may succeed
// or fail. A failed critical section permanently breaks the input gate. Locks, on the other
// hand, are simply released when dropped.
//
// A CriticalSection itself holds a Lock, which blocks the "parent scope" from continuing
// execution until the critical section is done. Meanwhile, the code running inside the critical
// section obtains nested Locks. These nested locks control concurrency of the operations
// initiated within the critical section in the same way that input locks normally do at the
// top-level scope. E.g., if a critical section initiates a storage read and a fetch() at the
// same time, the fetch() is prevented from returning until after the storage read has returned.
class InputGate::CriticalSection: private InputGate, public kj::Refcounted {
 public:
  CriticalSection(InputGate& parent);
  ~CriticalSection() noexcept(false);

  kj::Rc<CriticalSection> clone() {
    return addRefToThis();
  }

  // Wait for a nested lock in order to continue this CriticalSection.
  //
  // The first call to wait() begins the CriticalSection. After that wait completes, until the
  // CriticalSection is done and dropped, no other locks will be allowed on this InputGate, except
  // locks requested by calling wait() on this CriticalSection -- or one of its children.
  kj::Promise<Lock> wait(SpanParent parentSpan);

  // Call when the critical section has completed successfully. If this is not called before the
  // CriticalSection is dropped, then failed() is called implicitly.
  //
  // Returns the input lock that was held on the parent critical section. This can be used to
  // continue execution in the parent before any other input arrives.
  Lock succeeded();

  // Call to indicate the CriticalSection has failed with the given exception. This immediately
  // breaks the InputGate.
  void failed(const kj::Exception& e);

  uint32_t getDepth() const {
    return depth;
  }

  // Returns this section until it succeeds, then the nearest enclosing section that has not
  // succeeded, or none if events are delivered at the actor's root gate again.
  kj::Maybe<CriticalSection&> getActive() KJ_LIFETIMEBOUND;

 private:
  enum State {
    // wait() hasn't been called.
    NOT_STARTED,

    // wait() has been called once, and that wait hasn't finished yet.
    INITIAL_WAIT,

    // First lock has been obtained; succeeded() has not been called.
    RUNNING,

    // succeeded() has been called; remaining waiters belong to the parent gate.
    REPARENTED
  };

  State state = NOT_STARTED;

  uint32_t depth = 0;

  // Points to the parent scope, which may be another CriticalSection in the case of nesting.
  kj::OneOf<InputGate*, kj::Own<CriticalSection>, kj::None> parent;

  // A lock in the parent scope. `parentLock` becomes non-null after the first lock is obtained,
  // and becomes null again when succeeded() is called.
  kj::Maybe<Lock> parentLock;

  friend class InputGate;

  // Return a reference for the parent scope, skipping any reparented CriticalSections
  InputGate& parentAsInputGate();
};

// An OutputGate blocks outgoing messages from an Actor until writes which they might depend on
// are confirmed.
class OutputGate final: public kj::PtrTarget, private kj::TaskSet::ErrorHandler {
 public:
  // Hooks that can be used to customize OutputGate behavior.
  //
  // Technically, everything implemented here could be accomplished by a class that wraps
  // OutputGate, but the part of the code that wants to implement these hooks (Worker::Actor)
  // is far away from the part of the code that calls into the OutputGate (ActorCache), and so
  // it was more convenient to give Worker::Actor a way to inject behavior into OutputGate which
  // would kick in when ActorCache tried to use it.
  class Hooks {
   public:
    // Optionally make a promise which should be exclusiveJoin()ed with the lock promise to
    // implement a timeout. The returned promise should be something that throws an exception
    // after some timeout has expired.
    virtual kj::Promise<void> makeTimeoutPromise() {
      return kj::NEVER_DONE;
    }

    // Optionally track metrics. In practice these are implemented by MetricsCollector::Actor, but
    // we don't want to depend on that class from here.

    virtual void outputGateLocked() {}
    virtual void outputGateReleased() {}
    virtual void outputGateWaiterAdded() {}
    virtual void outputGateWaiterRemoved() {}

    static const Hooks DEFAULT;
  };

  // Hooks has no member variables, so const_cast is acceptable.
  OutputGate(Hooks& hooks = const_cast<Hooks&>(Hooks::DEFAULT));
  ~OutputGate() noexcept(false);

  kj::Weak<OutputGate> addWeak() {
    return addWeakToThis();
  }

  // Block all future `wait()` calls until `promise` completes. Returns a wrapper around `promise`.
  // If `promise` rejects, the exception will propagate to all future `wait()`s. If the returned
  // promise is canceled before completion, all future `wait()`s will also throw.
  template <typename T>
  kj::Promise<T> lockWhile(kj::Promise<T> promise, SpanParent parentSpan);

  // Wait until all preceding locks are released. The wait will not be affected by any future
  // call to `lockWhile()`.
  kj::Promise<void> wait(SpanParent parentSpan);

  // Rejects if and when calls to `wait()` become broken due to a failed lockWhile(). The actor
  // should be shut down in this case. This promise never resolves, only rejects.
  //
  kj::Promise<void> onBroken();

  bool isBroken();

 private:
  // Locks are numbered in acquisition order rather than chained into a single promise: chaining
  // adds one nesting level per lock taken behind a held lock, so recursive teardown can overflow
  // the stack. A wait() settles once every lock numbered up to its lockCount has been released.
  struct Waiter {
    Waiter(kj::PromiseFulfiller<void>& fulfiller, OutputGate& gate);
    ~Waiter() noexcept(false);

    kj::PromiseFulfiller<void>& fulfiller;
    OutputGate& gate;
    uint64_t lockCount;
    kj::ListLink<Waiter> link;
  };

  Hooks& hooks;

  uint64_t locksTaken = 0;
  uint64_t locksReleasedInOrder = 0;
  kj::HashMap<uint64_t, kj::Maybe<kj::Exception>> locksReleasedOutOfOrder;
  // Failure of the earliest failing lock in acquisition order, set once all preceding locks have
  // been released. Every wait() at or after that lock rejects with it.
  kj::Maybe<kj::Exception> pastLocksException;
  // Ordered by non-decreasing lockCount.
  kj::List<Waiter, &Waiter::link> waiters;
  kj::TaskSet lockWatchers;

  kj::StickyFlag brokenFlag;
  kj::Maybe<kj::Exception> brokenException;

  void setBroken(const kj::Exception& e);

  kj::Own<kj::PromiseFulfiller<void>> lock();
  void releaseLock(uint64_t lockNumber, kj::Maybe<kj::Exception> exception);
  void taskFailed(kj::Exception&& exception) override;
  static kj::Exception makeUnfulfilledException();
};

// =======================================================================================
// inline implementation details

template <typename T>
kj::Promise<T> OutputGate::lockWhile(kj::Promise<T> promise, SpanParent parentSpan) {
  auto fulfiller = lock();
  SpanBuilder lockSpan = parentSpan.newChild("output_gate_lock_hold"_kjc);

  if constexpr (std::is_void_v<T>) {
    promise = promise.exclusiveJoin(hooks.makeTimeoutPromise());
  } else {
    promise = promise.exclusiveJoin(hooks.makeTimeoutPromise().then([]() -> T { KJ_UNREACHABLE; }));
  }

  hooks.outputGateLocked();
  // Worker::Actor destroys the gate and its hooks before the storage layer. This promise can
  // outlive the gate, either canceled during storage teardown or settling later through a forked
  // promise such as ActorCache's last flush, so guard all gate and hook accesses with weakThis.
  auto weakThis = addWeakToThis();
  auto rejectIfCanceled = kj::defer([&weakThis, &fulfiller]() {
    KJ_IF_SOME(gate, weakThis.tryGet()) {
      gate.hooks.outputGateReleased();
      if (fulfiller->isWaiting()) {
        auto e = makeUnfulfilledException();
        gate.setBroken(e);
        fulfiller->reject(kj::mv(e));
      }
    }
  });

  try {
    if constexpr (std::is_void_v<T>) {
      co_await promise;
      fulfiller->fulfill();
    } else {
      auto v = co_await promise;
      fulfiller->fulfill();
      co_return v;
    }
  } catch (kj::Exception& e) {
    KJ_IF_SOME(gate, weakThis.tryGet()) {
      gate.setBroken(e);
    }
    lockSpan.setTag("error"_kjc, true);
    fulfiller->reject(e.clone());
    kj::throwException(e.clone());
  }
}

}  // namespace workerd
