#include "io-own.h"

#include "io-context.h"

#include <workerd/jsg/util.h>
#include <workerd/util/sentry.h>

namespace workerd {
namespace {

// `next()` selects a node still in the list, or null when done. Unlink detaches the node before
// destroying its payload, so a throwing destructor doesn't prevent us from taking the next node.
void drainOwnedObjects(OwnedObjectList& list, auto next) {
  KJ_ON_SCOPE_FAILURE({
    // Finish the batch while the original exception propagates. A second failing destructor
    // must not interrupt the remaining cleanup or throw during unwind.
    while (auto* object = next()) {
      KJ_DTOR_CALL(list.unlink(*object));
    }
  });
  while (auto* object = next()) {
    list.unlink(*object);
  }
}

}  // namespace

void DeleteQueue::scheduleDeletion(OwnedObject* object) const {
  KJ_IF_SOME(context, IoContext::tryCurrent()) {
    if (context.deleteQueue.queue.get() == this) {
      // Deletion from same thread. No need to enqueue.
      kj::AllowAsyncDestructorsScope scope;
      context.ownedObjects.unlink(*object);
      return;
    }
  }
  auto lock = crossThreadDeleteQueue.lockExclusive();
  KJ_IF_SOME(state, *lock) {
    state.queue.add(object);
    hasPendingDeletions.store(true, std::memory_order_release);
  }
}

void DeleteQueue::drainDeletions(OwnedObjectList& ownedObjects) const {
  if (!hasPendingDeletions.load(std::memory_order_acquire)) {
    return;
  }
  kj::Vector<OwnedObject*> pending;
  {
    auto lock = crossThreadDeleteQueue.lockExclusive();
    auto& queue = KJ_ASSERT_NONNULL(*lock).queue;
    hasPendingDeletions.store(false, std::memory_order_relaxed);
    if (queue.empty()) return;
    pending = kj::mv(queue);
  }
  auto it = pending.begin();
  drainOwnedObjects(ownedObjects, [&]() { return it == pending.end() ? nullptr : *it++; });
}

void DeleteQueue::scheduleAction(jsg::Lock& js, kj::Function<void(jsg::Lock&)>&& action) const {
  if (tryScheduleAction(kj::mv(action))) {
    return;
  }

  // The queue was deleted, likely because the IoContext was destroyed and the
  // DeleteQueuePtr was invalidated. We are going to emit a warning and drop the
  // actions on the floor without scheduling them.
  KJ_IF_SOME(ioContext, IoContext::tryCurrent()) {
    // We are creating an error here just so we can include the JavaScript stack
    // with the warning if it exists. We are not going to throw this error.
    auto err = v8::Exception::Error(
        js.str("A promise was resolved or rejected from a different request context than "
               "the one it was created in. However, the creating request has already been "
               "completed or canceled. Continuations for that request are unlikely to "
               "run safely and have been canceled. If this behavior breaks your worker, "
               "consider setting the `no_handle_cross_request_promise_resolution` "
               "compatibility flag for your worker."_kj))
                   .As<v8::Object>();
    // TODO(soon): Add documentation link to this warning.
    // Changing the name property to "Warning" will make the serialize stack start with
    // "Warning: " rather that "Error: "
    jsg::check(err->Set(js.v8Context(), js.str("name"_kj), js.str("Warning"_kj)));
    auto stack = jsg::check(err->Get(js.v8Context(), js.str("stack"_kj)));

    // Safe to mutate here since we have the exclusive lock on the queue above.
    ioContext.logWarning(kj::str(stack));
  }
}

bool DeleteQueue::tryScheduleAction(kj::Function<void(jsg::Lock&)>&& action) const {
  bool needNotify = false;
  {
    auto lock = crossThreadDeleteQueue.lockExclusive();
    KJ_IF_SOME(state, *lock) {
      state.actions.add(kj::mv(action));
      hasPendingActions.store(true, std::memory_order_release);
      if (!state.wakePending) {
        state.wakePending = true;
        needNotify = true;
      }
    } else {
      // The queue was deleted, likely because the IoContext was destroyed and the DeleteQueuePtr
      // was invalidated. The action is dropped on the floor.
      return false;
    }
  }
  if (needNotify) {
    threadWakeup->schedule([queue = addRefToThis()]() { queue->dispatchCrossThreadActions(); });
  }
  return true;
}

void DeleteQueue::dispatchCrossThreadActions() const {
  {
    auto lock = crossThreadDeleteQueue.lockExclusive();
    KJ_IF_SOME(state, *lock) {
      state.wakePending = false;
    } else {
      return;
    }
  }
  if (ownerContext != nullptr) {
    ownerContext->onCrossThreadActionQueued();
  }
}

bool DeleteQueue::isCurrentIoContext() const {
  return IoContext::hasCurrent() && IoContext::current().deleteQueue.queue.get() == this;
}

bool DeleteQueue::isDefunct() const {
  return *crossThreadDeleteQueue.lockShared() == kj::none;
}

kj::Promise<void> DeleteQueue::whenDefunct() const {
  auto lock = crossThreadDeleteQueue.lockExclusive();
  KJ_IF_SOME(state, *lock) {
    if (state.defunctFulfillers.size() >= state.pruneDefunctFulfillersAt) {
      kj::Vector<kj::Own<kj::CrossThreadPromiseFulfiller<void>>> waiting;
      for (auto& fulfiller: state.defunctFulfillers) {
        if (fulfiller->isWaiting()) {
          waiting.add(kj::mv(fulfiller));
        }
      }
      {
        // Destroying the fulfiller of a canceled promise destroys that promise's node.
        kj::AllowAsyncDestructorsScope scope;
        state.defunctFulfillers = kj::mv(waiting);
      }
      state.pruneDefunctFulfillersAt =
          kj::max(State::MIN_PRUNE_DEFUNCT_FULFILLERS_AT, state.defunctFulfillers.size() * 2);
    }
    auto paf = kj::newPromiseAndCrossThreadFulfiller<void>();
    state.defunctFulfillers.add(kj::mv(paf.fulfiller));
    return kj::mv(paf.promise);
  }
  return kj::READY_NOW;
}

kj::Array<kj::Function<void(jsg::Lock&)>> DeleteQueue::takeActions() const {
  if (!hasPendingActions.load(std::memory_order_acquire)) {
    return nullptr;
  }
  auto lock = crossThreadDeleteQueue.lockExclusive();
  KJ_IF_SOME(state, *lock) {
    hasPendingActions.store(false, std::memory_order_relaxed);
    return state.actions.releaseAsArray();
  }
  return nullptr;
}

bool DeleteQueue::hasQueuedActions() const {
  return hasPendingActions.load(std::memory_order_acquire);
}

size_t DeleteQueue::getQueuedActionCountForTest() const {
  auto lock = crossThreadDeleteQueue.lockShared();
  KJ_IF_SOME(state, *lock) {
    return state.actions.size();
  }
  return 0;
}

bool DeleteQueue::canAccessWithoutCurrentContext() const {
  KJ_REQUIRE(ownerExecutor->isCurrent(), "IoOwn accessed outside its IoContext's thread");
  if (IoContext::hasCurrent() && IoContext::current().deleteQueue.queue.get() != this) {
    return false;
  }
  return reverseIoOwnValidity->isValid();
}

OwnedObjectList& DeleteQueue::checkFarGet(
    const DeleteQueue& deleteQueue, const std::type_info& type) {
  auto& context = IoContext::current();
  context.checkFarGet(deleteQueue, type);
  return context.ownedObjects;
}

OwnedObjectList& ReverseIoOwnValidity::checkValid() const {
  return JSG_REQUIRE_NONNULL(
      ownedObjects, Error, "Couldn't complete operation because the execution context has ended.");
}

void ReverseIoOwnValidity::unlinkIfValid(OwnedObject* object) const {
  KJ_IF_SOME(list, ownedObjects) {
    list.unlink(*object);
  }
}

DeleteQueuePtr::~DeleteQueuePtr() noexcept(false) {
  auto ptr = queue.get();
  if (ptr != nullptr) {
    ptr->ownerContext = nullptr;
    size_t droppedActions = 0;
    kj::Vector<kj::Own<kj::CrossThreadPromiseFulfiller<void>>> defunctFulfillers;
    {
      auto lock = ptr->crossThreadDeleteQueue.lockExclusive();
      KJ_IF_SOME(state, *lock) {
        droppedActions = state.actions.size();
        defunctFulfillers = kj::mv(state.defunctFulfillers);
      }
      ptr->hasPendingDeletions.store(false, std::memory_order_relaxed);
      ptr->hasPendingActions.store(false, std::memory_order_relaxed);
      *lock = kj::none;
    }
    {
      // Destroying a fulfiller may destroy its canceled promise's node.
      kj::AllowAsyncDestructorsScope scope;
      for (auto& fulfiller: defunctFulfillers) {
        fulfiller->fulfill();
      }
      defunctFulfillers.clear();
    }
    if (droppedActions > 0) {
      LOG_PERIODICALLY(WARNING,
          "NOSENTRY IoContext dropped queued cross-context actions when destroyed", droppedActions);
    }
  }
}

OwnedObjectList::OwnedObjectList(kj::Arc<ReverseIoOwnValidity> validity)
    : validity(kj::mv(validity)) {
  this->validity->bind(*this);
}

OwnedObjectList::~OwnedObjectList() noexcept(false) {
  // Always invalidate `validity` before draining nodes so ReverseIoOwn handles can never observe
  // a dangling OwnedObjectList even if ~IoContext() threw before reaching its own invalidation.
  validity->invalidate();

  // Read the current head after each destruction, preserving newest-first teardown without
  // relying on an iterator that a destructor might invalidate.
  KJ_DTOR_CALL(drainOwnedObjects(*this, [&]() { return list.empty() ? nullptr : &list.front(); }));
}

void OwnedObjectList::unlink(OwnedObject& object) {
  list.remove(object);
  delete &object;
}

void IoCrossContextExecutor::execute(jsg::Lock& js, kj::Function<void(jsg::Lock&)>&& func) {
  deleteQueue->scheduleAction(js, kj::mv(func));
}

bool IoCrossContextExecutor::isCurrent() const {
  return deleteQueue->isCurrentIoContext();
}

bool IoCrossContextExecutor::tryExecute(kj::Function<void(jsg::Lock&)>&& func) const {
  return deleteQueue->tryScheduleAction(kj::mv(func));
}

bool IoCrossContextExecutor::isTargetDestroyed() const {
  return deleteQueue->isDefunct();
}

kj::Promise<void> IoCrossContextExecutor::whenTargetDestroyed() const {
  return deleteQueue->whenDefunct();
}

size_t IoCrossContextExecutor::getQueuedActionCountForTest() const {
  return deleteQueue->getQueuedActionCountForTest();
}

}  // namespace workerd
