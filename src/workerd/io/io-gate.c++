// Copyright (c) 2017-2022 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include <workerd/io/io-gate.h>

#include <kj/debug.h>

namespace workerd {

const InputGate::Hooks InputGate::Hooks::DEFAULT;

InputGate::InputGate(Hooks& hooks): hooks(hooks) {}
InputGate::~InputGate() noexcept {
  // Intentionally `noexcept` because if this throws then there are dangling references.
  KJ_ASSERT(lockCount == 0,
      "destroying InputGate when locks are still present; they would become dangling references");

  // If the lock count is zero, then the waiters must be empty.
  KJ_ASSERT(waiters.empty());
}

InputGate::Waiter::Waiter(kj::PromiseFulfiller<Lock>& fulfiller,
    InputGate& gate,
    bool isChildWaiter,
    SpanParent parentSpan)
    : fulfiller(fulfiller),
      gate(&gate),
      isChildWaiter(isChildWaiter),
      waitSpan(parentSpan.newChild("input_gate_lock_wait"_kjc)),
      lockSpanParent(kj::mv(parentSpan)) {
  gate.hooks.inputGateWaiterAdded();
  if (isChildWaiter) {
    gate.waitingChildren.add(*this);
  } else {
    gate.waiters.add(*this);
  }
}
InputGate::Waiter::~Waiter() noexcept(false) {
  gate->hooks.inputGateWaiterRemoved();
  if (link.isLinked()) {
    if (isChildWaiter) {
      gate->waitingChildren.remove(*this);
    } else {
      gate->waiters.remove(*this);
    }
  }
}

kj::Promise<InputGate::Lock> InputGate::wait(SpanParent parentSpan) {
  auto methodSpan = parentSpan.newChild("input_gate_wait_attempt"_kjc);
  KJ_IF_SOME(e, brokenException) {
    return e.clone();
  } else if (lockCount == 0) {
    return Lock(*this, methodSpan);
  } else {
    return kj::newAdaptedPromise<Lock, Waiter>(*this, false, methodSpan);
  }
}

kj::Promise<void> InputGate::onBroken() {
  KJ_IF_SOME(e, brokenException) {
    return e.clone();
  } else {
    return brokenFlag.whenSignaled();
  }
}

InputGate::Lock::Lock(InputGate& gate, SpanParent parentSpan)
    : gate(&gate),
      cs(gate.isCriticalSection ? kj::Maybe(kj::addRef(static_cast<CriticalSection&>(gate)))
                                : kj::none),
      lockSpan(parentSpan.newChild("input_gate_lock_hold"_kjc)) {
  InputGate* gateToLock = &gate;

  KJ_IF_SOME(c, cs) {
    if (c.get()->state == CriticalSection::REPARENTED) {
      gateToLock = &c.get()->parentAsInputGate();
    }
  }

  if (++gateToLock->lockCount == 1) {
    gateToLock->hooks.inputGateLocked();
  }
}

void InputGate::releaseLock() {
  if (isCriticalSection) {
    auto& self = static_cast<CriticalSection&>(*this);
    if (self.state == CriticalSection::REPARENTED) {
      // This lock was for a critical section that has already completed, therefore the lock
      // should be considered "reparented", and we should forward the release to the parent.

      // Ensure any waiters on us have already been reparented.
      KJ_DASSERT(self.waitingChildren.size() == 0);
      KJ_DASSERT(self.waiters.size() == 0);
      KJ_DASSERT(lockCount == 0);

      self.parentAsInputGate().releaseLock();
      return;
    }
  }

  KJ_ASSERT(lockCount-- > 0);

  // Check if any waiters can be released.
  if (lockCount == 0) {
    hooks.inputGateReleased();
    if (!waitingChildren.empty()) {
      auto& waiter = waitingChildren.front();
      waitingChildren.remove(waiter);
      waiter.fulfiller.fulfill(Lock(*this, kj::mv(waiter.lockSpanParent)));
    } else if (!waiters.empty()) {
      auto& waiter = waiters.front();
      waiters.remove(waiter);
      waiter.fulfiller.fulfill(Lock(*this, kj::mv(waiter.lockSpanParent)));
    }
  }
}

kj::Own<InputGate::CriticalSection> InputGate::Lock::startCriticalSection() {
  return kj::refcounted<CriticalSection>(*gate);
}

kj::Maybe<InputGate::CriticalSection&> InputGate::Lock::getCriticalSection() {
  if (gate->isCriticalSection) {
    return static_cast<CriticalSection&>(*gate);
  } else {
    return kj::none;
  }
}

bool InputGate::Lock::isFor(const InputGate& otherGate) const {
  KJ_ASSERT(!otherGate.isCriticalSection);

  InputGate* ptr = gate;
  while (ptr->isCriticalSection) {
    ptr = &static_cast<CriticalSection&>(*ptr).parentAsInputGate();
  }
  return ptr == &otherGate;
}

InputGate::CriticalSection::CriticalSection(InputGate& parent) {
  isCriticalSection = true;
  if (parent.isCriticalSection) {
    auto& parentCs = static_cast<CriticalSection&>(parent);
    this->parent = kj::addRef(parentCs);
    depth = parentCs.depth + 1;
  } else {
    this->parent = &parent;
    depth = 1;
  }
}
InputGate::CriticalSection::~CriticalSection() noexcept(false) {
  switch (state) {
    case NOT_STARTED:
      // Oh well.
      break;
    case INITIAL_WAIT:
      // The initial wait() had better have been canceled... but we have no way to tell here.
      break;
    case RUNNING:
      failed(KJ_EXCEPTION(FAILED,
          "jsg.Error: A critical section within this Durable Object awaited a Promise that "
          "apparently will never complete. This could happen in particular if a critical section "
          "awaits a task that was initiated outside of the critical section. Since a critical "
          "section blocks all other tasks from completing, this leads to deadlock."));
      break;
    case REPARENTED:
      // Common case.
      break;
  }

  // A poorly behaved user can generate an enormous stack of concurrent critical sections and
  // can cause a stack overflow if we use recursion here. So we're going to walk the linked list of
  // critical sections, destroying them as we go.
  kj::Maybe<kj::Own<CriticalSection>> next;
  CriticalSection* ptr = this;
  for (;;) {
    KJ_SWITCH_ONEOF(ptr->parent) {
      KJ_CASE_ONEOF(c, kj::None) {
        return;
      }
      KJ_CASE_ONEOF(p, InputGate*) {
        return;
      }
      KJ_CASE_ONEOF(c, kj::Own<CriticalSection>) {
        // Manual destruction, break this connection to its parent.
        ptr->parentLock = kj::none;
        auto p = kj::mv(c);
        ptr->parent = kj::None();

        if (p->isShared()) {
          // The parent is maybe still alive. Let's not walk into it and destroy it.
          return;
        }

        // Parent is not shared, keep going with iterative destruction.
        ptr = p.get();
        next = kj::mv(p);
      }
    }
  }
}

kj::Promise<InputGate::Lock> InputGate::CriticalSection::wait(SpanParent parentSpan) {
  auto methodSpan = parentSpan.newChild("input_gate_critical_section_wait_attempt"_kjc);
  for (;;) {
    switch (state) {
      case NOT_STARTED: {
        state = INITIAL_WAIT;

        auto& target = parentAsInputGate();
        KJ_IF_SOME(e, target.brokenException) {
          // Oops, we're broken.
          setBroken(e);
          kj::throwException(e.clone());
        }

        // Add ourselves to this parent's child waiter list.
        if (target.lockCount == 0) {
          state = RUNNING;
          parentLock = Lock(target, methodSpan);
          continue;
        } else {
          try {
            auto lock = co_await kj::newAdaptedPromise<Lock, Waiter>(target, true, methodSpan);
            state = RUNNING;
            parentLock = kj::mv(lock);
            continue;
          } catch (...) {
            auto exception = kj::getCaughtExceptionAsKj();
            state = RUNNING;
            setBroken(exception);
            kj::throwException(kj::mv(exception));
          }
        }
      }
      case INITIAL_WAIT:
        // To avoid the need for a ForkedPromise, we assume wait() is called once initially to
        // get things started. This is the case in practice because any further tasks would be
        // started only after some code runs under the initial lock.
        KJ_FAIL_REQUIRE("CriticalSection::wait() should be called once initially");
      case RUNNING:
        // CriticalSection is active, so defer to InputGate implementation.
        co_return co_await InputGate::wait(methodSpan);
      case REPARENTED:
        // Once the CriticalSection has declared itself done, then any straggler tasks it initiated
        // are adopted by the parent.
        // Note that we can't recurse on wait to CriticalSections without risking a stack overflow.
        // WARNING: Don't use parentAsInputGate() here as that'll bypass the override of wait() if
        //   the parent is a CriticalSection itself.
        CriticalSection* cs = this;
        for (;;) {
          KJ_SWITCH_ONEOF(cs->parent) {
            KJ_CASE_ONEOF(p, InputGate*) {
              co_return co_await p->wait(methodSpan);
            }
            KJ_CASE_ONEOF(c, kj::Own<CriticalSection>) {
              if (c->state != REPARENTED) {
                co_return co_await c->wait(methodSpan);
              }
              cs = c.get();
            }
            KJ_CASE_ONEOF(p, kj::None) {
              // `parent` is set to kj::None only during destruction.
              KJ_UNREACHABLE;
            }
          }
        }
    }
    KJ_UNREACHABLE;
  }
}

InputGate::Lock InputGate::CriticalSection::succeeded() {
  KJ_REQUIRE(state == RUNNING);

  // Once the CriticalSection has declared itself done, then any straggler tasks it initiated are
  // adopted by the parent.
  auto& parentGate = parentAsInputGate();
  for (auto& waiter: waitingChildren) {
    waitingChildren.remove(waiter);
    parentGate.waitingChildren.add(waiter);
    waiter.gate = &parentGate;
  }
  for (auto& waiter: waiters) {
    waiters.remove(waiter);
    parentGate.waiters.add(waiter);
    waiter.gate = &parentGate;
  }
  parentGate.lockCount += lockCount;
  lockCount = 0;

  state = REPARENTED;
  auto result = KJ_ASSERT_NONNULL(kj::mv(parentLock));
  parentLock = kj::none;
  return result;
}

void InputGate::CriticalSection::failed(const kj::Exception& e) {
  CriticalSection* ptr = this;
  for (;;) {
    if (ptr->brokenException != kj::none) {
      // Already failed I guess.
      return;
    }

    ptr->setBroken(e);

    KJ_SWITCH_ONEOF(ptr->parent) {
      KJ_CASE_ONEOF(p, InputGate*) {
        p->setBroken(e);
        return;
      }
      KJ_CASE_ONEOF(p, kj::None) {
        return;
      }
      KJ_CASE_ONEOF(c, kj::Own<CriticalSection>) {
        // Don't recurse and call failed() as these chains can get very large.
        ptr = c.get();
      }
    }
  }
}

void InputGate::setBroken(const kj::Exception& e) {
  for (auto& waiter: waitingChildren) {
    waiter.fulfiller.reject(e.clone());
    waitingChildren.remove(waiter);
  }
  for (auto& waiter: waiters) {
    waiter.fulfiller.reject(e.clone());
    waiters.remove(waiter);
  }
  if (brokenException == kj::none) {
    brokenFlag.reject(e.clone());
  }
  brokenException = e.clone();
}

kj::Maybe<InputGate::CriticalSection&> InputGate::CriticalSection::getActive() {
  if (state != REPARENTED) return *this;
  auto& parentGate = parentAsInputGate();
  if (!parentGate.isCriticalSection) return kj::none;
  return static_cast<CriticalSection&>(parentGate);
}

InputGate& InputGate::CriticalSection::parentAsInputGate() {
  CriticalSection* ptr = this;
  for (;;) {
    KJ_SWITCH_ONEOF(ptr->parent) {
      KJ_CASE_ONEOF(p, InputGate*) {
        return *p;
      }
      KJ_CASE_ONEOF(c, kj::Own<CriticalSection>) {
        if (c.get()->state == REPARENTED) {
          // Keep looping...
          ptr = c;
        } else {
          return *c.get();
        }
      }
      KJ_CASE_ONEOF(p, kj::None) {
        // `parent` is set to kj::None only during destruction.
        KJ_UNREACHABLE;
      }
    }
  }
}

// =======================================================================================

OutputGate::OutputGate(Hooks& hooks): hooks(hooks), lockWatchers(*this) {}

OutputGate::~OutputGate() noexcept(false) {
  // Reject and unlink pending waiters: no further locks can release once the gate is destroyed,
  // and ~Waiter() relies on being unlinked not to access the destroyed gate.
  for (auto& waiter: waiters) {
    waiter.fulfiller.reject(makeUnfulfilledException());
    waiters.remove(waiter);
  }
}

const OutputGate::Hooks OutputGate::Hooks::DEFAULT;

OutputGate::Waiter::Waiter(kj::PromiseFulfiller<void>& fulfiller, OutputGate& gate)
    : fulfiller(fulfiller),
      gate(gate),
      lockCount(gate.locksTaken) {
  gate.waiters.add(*this);
}

OutputGate::Waiter::~Waiter() noexcept(false) {
  if (link.isLinked()) {
    gate.waiters.remove(*this);
  }
}

kj::Own<kj::PromiseFulfiller<void>> OutputGate::lock() {
  auto paf = kj::newPromiseAndFulfiller<void>();
  auto lockNumber = ++locksTaken;
  lockWatchers.add(paf.promise.then([this, lockNumber]() { releaseLock(lockNumber, kj::none); },
      [this, lockNumber](kj::Exception&& e) { releaseLock(lockNumber, kj::mv(e)); }));
  return kj::mv(paf.fulfiller);
}

void OutputGate::releaseLock(uint64_t lockNumber, kj::Maybe<kj::Exception> exception) {
  if (lockNumber != locksReleasedInOrder + 1) {
    locksReleasedOutOfOrder.insert(lockNumber, kj::mv(exception));
    return;
  }

  for (;;) {
    ++locksReleasedInOrder;
    if (pastLocksException == kj::none) {
      pastLocksException = kj::mv(exception);
    }

    for (auto& waiter: waiters) {
      if (waiter.lockCount > locksReleasedInOrder) break;
      KJ_IF_SOME(e, pastLocksException) {
        waiter.fulfiller.reject(e.clone());
      } else {
        waiter.fulfiller.fulfill();
      }
      waiters.remove(waiter);
    }

    KJ_IF_SOME(next, locksReleasedOutOfOrder.findEntry(locksReleasedInOrder + 1)) {
      exception = kj::mv(next.value);
      locksReleasedOutOfOrder.erase(next);
    } else {
      break;
    }
  }
}

void OutputGate::taskFailed(kj::Exception&& exception) {
  // lock() handles both promise outcomes via releaseLock(), which does not throw.
  KJ_LOG(ERROR, "output lock release failed", exception);
}

kj::Promise<void> OutputGate::wait(SpanParent parentSpan) {
  hooks.outputGateWaiterAdded();
  SpanBuilder waitSpan = parentSpan.newChild("output_gate_lock_wait"_kjc);
  kj::Promise<void> promise = nullptr;
  if (locksReleasedInOrder < locksTaken) {
    promise = kj::newAdaptedPromise<void, Waiter>(*this);
  } else {
    KJ_IF_SOME(e, pastLocksException) {
      promise = e.clone();
    } else {
      promise = kj::READY_NOW;
    }
  }
  // The returned promise can outlive this gate and its hooks.
  return promise.attach(kj::defer([weakThis = addWeakToThis()]() {
    KJ_IF_SOME(gate, weakThis.tryGet()) {
      gate.hooks.outputGateWaiterRemoved();
    }
  }),
      kj::mv(waitSpan));
}

kj::Promise<void> OutputGate::onBroken() {
  KJ_IF_SOME(e, brokenException) {
    return e.clone();
  } else {
    return brokenFlag.whenSignaled();
  }
}

bool OutputGate::isBroken() {
  return brokenException != kj::none;
}

namespace {

void END_OUTPUT_LOCK_CANCELATION_STACK_START_WAITER_STACK() {}

}  // namespace

kj::Exception OutputGate::makeUnfulfilledException() {
  return kj::getDestructionReason(
      reinterpret_cast<void*>(&END_OUTPUT_LOCK_CANCELATION_STACK_START_WAITER_STACK),
      kj::Exception::Type::FAILED, __FILE__, __LINE__,
      "output lock was canceled before completion"_kj);
}

void OutputGate::setBroken(const kj::Exception& e) {
  // The caller also rejects the lock with this exception, and releaseLock() propagates it to
  // waiters behind the lock, so setBroken() only updates onBroken() state.
  if (brokenException == kj::none) {
    brokenFlag.reject(e.clone());
  }
  brokenException = e.clone();
}

}  // namespace workerd
