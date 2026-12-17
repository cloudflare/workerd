#pragma once

#include <workerd/io/io-thread-context.h>

#include <kj/async.h>
#include <kj/common.h>
#include <kj/function.h>
#include <kj/list.h>
#include <kj/mutex.h>
#include <kj/refcount.h>
#include <kj/vector.h>

#include <atomic>
#include <typeinfo>

namespace workerd {
namespace jsg {
class Lock;
}

class IoContext;
class OwnedObject;
class OwnedObjectList;

// Tracks whether objects owned by an IoContext can still be accessed outside it, through
// ReverseIoOwn or IoOwn::tryGetWithoutCurrentContext().
class ReverseIoOwnValidity final: public kj::AtomicRefcounted {
 public:
  bool isValid() const {
    return ownedObjects != kj::none;
  }

  // Returns the owning list or throws a JS Error if the IoContext has ended.
  OwnedObjectList& checkValid() const;

  // Unlinks and destroys `object` if the owning IoContext has not yet begun teardown. The
  // pointer may be dangling after teardown, so don't dereference it before checking validity.
  void unlinkIfValid(OwnedObject* object) const;

 private:
  // Called by OwnedObjectList's constructor once `list` is initialized.
  void bind(OwnedObjectList& list) const {
    ownedObjects = list;
  }

  // Idempotent; called by ~IoContext() (before tearing down tasks) and by ~OwnedObjectList() so
  // `ownedObjects` can never outlive the list it references.
  void invalidate() const {
    ownedObjects = kj::none;
  }

  // ReverseIoOwn instances may outlive their IoContext, but only on its thread.
  mutable kj::Maybe<OwnedObjectList&> ownedObjects;

  friend class IoContext;
  friend class OwnedObjectList;
};

template <typename T>
class IoOwn;
template <typename T>
class IoPtr;
template <typename T>
class ReverseIoOwn;

template <typename T>
struct RemoveIoOwn_ {
  using Type = T;
  static constexpr bool is = false;
};
template <typename T>
struct RemoveIoOwn_<IoOwn<T>> {
  using Type = T;
  static constexpr bool is = true;
};

template <typename T>
constexpr bool isIoOwn() {
  return RemoveIoOwn_<T>::is;
}
template <typename T>
using RemoveIoOwn = RemoveIoOwn_<T>::Type;

class OwnedObject {
 protected:
  // The list can delete a node without knowing the type of its payload.
  virtual ~OwnedObject() noexcept(false) = default;

 private:
  kj::ListLink<OwnedObject> link;

  friend class OwnedObjectList;
};

template <typename T>
class SpecificOwnedObject final: public OwnedObject {
 private:
  // Keeping the typed owner in the node preserves the original pointer and disposer, including
  // when T is a base subobject, without storing a second pointer in each handle.
  explicit SpecificOwnedObject(kj::Own<T> owner): owner(kj::mv(owner)) {}

  kj::Own<T> owner;

  friend class OwnedObjectList;
  friend class IoOwn<T>;
  friend class ReverseIoOwn<T>;
};

class OwnedObjectList {
 public:
  // Binds `validity` to `*this` for the lifetime of this list; ~OwnedObjectList() always
  // invalidates it before destroying owned objects.
  explicit OwnedObjectList(kj::Arc<ReverseIoOwnValidity> validity);
  KJ_DISALLOW_COPY_AND_MOVE(OwnedObjectList);
  ~OwnedObjectList() noexcept(false);

  // Allocates a node owning `object` and links it at the front of the list so teardown runs
  // newest-first.
  template <typename T>
  SpecificOwnedObject<T>* link(kj::Own<T> object) {
    auto* node = new SpecificOwnedObject<T>(kj::mv(object));
    list.addFront(*node);
    return node;
  }
  // Removes `object` from the list before deleting it, so the owned object's destructor runs
  // completely detached from the list and may reentrantly link or unlink other nodes.
  void unlink(OwnedObject& object);

 private:
  kj::Arc<ReverseIoOwnValidity> validity;
  kj::List<OwnedObject, &OwnedObject::link> list;
};

// Object which receives possibly-cross-thread deletions of owned objects.
class DeleteQueue: public kj::AtomicRefcounted {
 public:
  // Must be constructed on the thread of the IoContext that owns it.
  DeleteQueue(kj::Arc<ThreadContext::CrossThreadWakeup> threadWakeup, IoContext* ownerContext)
      : crossThreadDeleteQueue(State{kj::Vector<OwnedObject*>()}),
        reverseIoOwnValidity(kj::arc<ReverseIoOwnValidity>()),
        ownerExecutor(kj::getCurrentThreadExecutor().addRef()),
        threadWakeup(kj::mv(threadWakeup)),
        ownerContext(ownerContext) {}

  void scheduleDeletion(OwnedObject* object) const;

  // Schedules the given action to run in the IoContext that owns this queue like one of its
  // events: on its thread, under the isolate lock, an actor's input lock and the current
  // IncomingRequest, whose limits it counts toward.
  //
  // An action queued while there is no request (an actor between events), or whose run loses its
  // request while waiting for a lock, waits for the next one. A stateless context gets no next
  // request, so its actions wait until it is destroyed. An actor's onHibernate event drops the
  // actions queued before it (see Worker::Actor::runOnHibernate()).
  //
  // Only the isolate's memory limit bounds the queue, and only through what the actions keep
  // alive on its heap, so coalesce actions holding just a weak reference, and count native copies
  // of JS data as external memory.
  //
  // If the context is destroyed first, the action is dropped; if it already was, a cross-request
  // promise resolution warning is logged to the current context, if any.
  void scheduleAction(jsg::Lock& js, kj::Function<void(jsg::Lock&)>&& action) const;

  // Like scheduleAction(), but for callers where a destroyed target context is an expected,
  // benign outcome: returns true if the action was queued, or false — dropping the action
  // silently — if the owning IoContext has already been destroyed.
  bool tryScheduleAction(kj::Function<void(jsg::Lock&)>&& action) const;

  // True if the IoContext that owns this queue is the calling thread's current IoContext.
  bool isCurrentIoContext() const;

  // True if the IoContext that owns this queue has been destroyed, meaning scheduled actions
  // and deletions are dropped. Useful for reclaiming registrations that target this queue.
  bool isDefunct() const;

  // Resolves once the IoContext that owns this queue has been destroyed, or right away if it
  // already has been. Callable from any thread; the promise belongs to the calling thread.
  kj::Promise<void> whenDefunct() const;

  // The number of actions queued. For tests.
  size_t getQueuedActionCountForTest() const;

  // True if objects owned by this queue's IoContext may be accessed without that IoContext being
  // current: no other IoContext is current, and the owning one has not begun to be destroyed.
  // Must be called on the owning IoContext's thread.
  bool canAccessWithoutCurrentContext() const;

  struct State {
    kj::Vector<OwnedObject*> queue;
    // Actions that some other IoContext has requested be executed in this IoContext. When
    // adding an action to this list while `wakePending` is false, we notify the owning thread's
    // shared CrossThreadWakeup to wake up and run actions. See scheduleAction() for when they run.
    //
    // In particular, these actions are used to implement cross-context promise resolution.
    kj::Vector<kj::Function<void(jsg::Lock&)>> actions;
    bool wakePending = false;
    // Fulfilled when the owning IoContext is destroyed. See whenDefunct().
    kj::Vector<kj::Own<kj::CrossThreadPromiseFulfiller<void>>> defunctFulfillers;
    static constexpr size_t MIN_PRUNE_DEFUNCT_FULFILLERS_AT = 16;
    // Size of defunctFulfillers at which whenDefunct() next drops the fulfillers whose promises
    // have been canceled, so that a long-lived context doesn't accumulate them.
    size_t pruneDefunctFulfillersAt = MIN_PRUNE_DEFUNCT_FULFILLERS_AT;
  };

  // Pointers from IoOwns that were dropped in other threads, and therefore should be deleted
  // whenever the IoContext gets around to it. The maybe is changed to kj::none when the
  // IoContext goes away, at which point all OwnedObjects have already been deleted so
  // cross-thread deletions can just be ignored.
  kj::MutexGuarded<kj::Maybe<State>> crossThreadDeleteQueue;

  // Invalidated by the owning IoContext's destructor before it destroys any owned objects, so
  // unlike `crossThreadDeleteQueue` it is accurate while those objects are being destroyed.
  kj::Arc<ReverseIoOwnValidity> reverseIoOwnValidity;

  // Implements the corresponding methods of IoContext and ActorContext.
  template <typename T>
  IoOwn<T> addObject(kj::Own<T> obj, OwnedObjectList& ownedObjects) const;

  template <typename T>
  ReverseIoOwn<T> addObjectReverse(kj::Own<T> obj, OwnedObjectList& ownedObjects) const;

  // Verifies that `deleteQueue` belongs to the current IoContext and returns its OwnedObjectList.
  static OwnedObjectList& checkFarGet(const DeleteQueue& deleteQueue, const std::type_info& type);

 private:
  // Called on the owning thread by ThreadContext's shared CrossThreadWakeup dispatcher when one or
  // more cross-context actions have been queued for this IoContext.
  void dispatchCrossThreadActions() const;

  // Detaches `ownerContext` on the owning thread when the IoContext begins teardown or hibernation.
  void clearOwnerContext() const {
    ownerContext = nullptr;
  }

  // Called on context entry. Finish the batch outside the queue mutex before propagating a
  // destructor failure; destructors may enqueue more work.
  void drainDeletions(OwnedObjectList& ownedObjects) const;

  // Moves the queued actions out of the queue, so they can run without its lock held.
  kj::Array<kj::Function<void(jsg::Lock&)>> takeActions() const;

  // True if any actions are queued.
  bool hasQueuedActions() const;

  // Identifies the owning IoContext's thread.
  kj::Own<const kj::Executor> ownerExecutor;

  // Shared per-thread wakeup channel used only when cross-context actions are actually scheduled.
  kj::Arc<ThreadContext::CrossThreadWakeup> threadWakeup;

  // Raw pointer to the owning IoContext; read and written only on the owning thread.
  mutable IoContext* ownerContext;

  // Fast-path flags avoiding mutex acquisition on every context entry when queues are empty.
  mutable std::atomic<bool> hasPendingDeletions{false};
  mutable std::atomic<bool> hasPendingActions{false};

  friend class IoContext;
  friend class IoContext_IncomingRequest;
  friend class DeleteQueuePtr;
};

// Object which can push actions into a specific DeleteQueue then signal its
// owning IoContext to wake up to process the queue. This is a bit of a hack of
// the DeleteQueue concept that allows us to use the same queue for more than
// just deletions.
class IoCrossContextExecutor {
 public:
  IoCrossContextExecutor(kj::Arc<DeleteQueue> deleteQueue): deleteQueue(kj::mv(deleteQueue)) {}

  // Schedules the specified action to run in the target IoContext. See
  // DeleteQueue::scheduleAction() for when it runs.
  void execute(jsg::Lock& js, kj::Function<void(jsg::Lock&)>&& action);

  // True if the IoContext this executor targets is the calling thread's current IoContext —
  // i.e. the caller could run the work synchronously instead of deferring through
  // tryExecute().
  bool isCurrent() const;

  // Like execute(), but for callers where a destroyed target context is an expected, benign
  // outcome: returns true if the action was queued, or false — dropping the action silently —
  // if the target IoContext has already been destroyed.
  bool tryExecute(kj::Function<void(jsg::Lock&)>&& action) const;

  // True if the target IoContext has been destroyed, i.e. tryExecute() would drop the action.
  bool isTargetDestroyed() const;

  // Resolves once the target IoContext has been destroyed. See DeleteQueue::whenDefunct().
  kj::Promise<void> whenTargetDestroyed() const;

  // The number of actions queued for the target IoContext. For tests.
  size_t getQueuedActionCountForTest() const;

 private:
  friend class IoContext;
  friend class DeleteQueue;

  kj::Arc<DeleteQueue> deleteQueue;
};

template <typename T>
inline IoOwn<T> DeleteQueue::addObject(kj::Own<T> obj, OwnedObjectList& ownedObjects) const {
  return IoOwn<T>(addRefToThis(), ownedObjects.link(kj::mv(obj)));
}

template <typename T>
inline ReverseIoOwn<T> DeleteQueue::addObjectReverse(
    kj::Own<T> obj, OwnedObjectList& ownedObjects) const {
  return ReverseIoOwn<T>(reverseIoOwnValidity.addRef(), ownedObjects.link(kj::mv(obj)));
}

// When the IoContext is destroyed, we need to null out the DeleteQueue. Complicating
// matters a bit, we need to cancel all tasks (destroy the TaskSet) before this happens, so
// we can't just do it in IoContext's destructor. As a hack, we customize our pointer
// to the delete queue to get the tear-down order right.
class DeleteQueuePtr {
 public:
  DeleteQueuePtr(kj::Arc<DeleteQueue> queue): queue(kj::mv(queue)) {}
  KJ_DISALLOW_COPY_AND_MOVE(DeleteQueuePtr);
  ~DeleteQueuePtr() noexcept(false);
  kj::Arc<DeleteQueue> queue;
};

// Owned pointer held by a V8 heap object, pointing to a KJ event loop object. Cannot be
// dereferenced unless the isolate is executing on the appropriate event loop thread.
template <typename T>
class IoOwn {

 public:
  IoOwn(IoOwn&& other) noexcept;
  IoOwn(decltype(nullptr)): item(nullptr) {}
  ~IoOwn() noexcept(false);
  KJ_DISALLOW_COPY(IoOwn);

  T* operator->();
  T& operator*() {
    return *operator->();
  }
  // Returns the object if this IoOwn belongs to the current IoContext, or kj::none otherwise (for
  // example, when it was created by a different request). A non-throwing alternative to
  // operator->() for callers that have something else to fall back to.
  kj::Maybe<T&> tryGet();
  // Like tryGet(), but also returns the object when no IoContext is current, for code on the
  // owning IoContext's thread that runs outside it. Returns kj::none if this IoOwn is null, if
  // some other IoContext is current, or once the owning IoContext has begun to be destroyed.
  // Throws if called from any other thread.
  kj::Maybe<T&> tryGetWithoutCurrentContext();
  operator kj::Own<T>() &&;
  IoOwn& operator=(IoOwn&& other);
  IoOwn& operator=(decltype(nullptr));

  // Releases this object from the IoOwn, but instead of deleting it, attaches it to the
  // IoContext (or ActorContext) such that it won't be destroyed until that context is torn
  // down.
  //
  // This may need to be used in cases where an application could directly observe the destruction
  // of this object. If that's the case, then the object cannot be destroyed during GC, as this
  // would let the application observe GC, which might enable side channels. So, the destructor
  // of the owning object must manually call `deferGcToContext()` to pass all such objects away
  // to their respective contexts.
  //
  // Since this is expected to be called during GC, it is safe to call from a thread other than
  // the one that owns the IoContext.
  void deferGcToContext() &&;

 private:
  friend class IoContext;
  friend class DeleteQueue;

  kj::Arc<DeleteQueue> deleteQueue;
  SpecificOwnedObject<T>* item;

  IoOwn(kj::Arc<DeleteQueue> deleteQueue, SpecificOwnedObject<T>* item)
      : deleteQueue(kj::mv(deleteQueue)),
        item(item) {}
};

// Reference held by a V8 heap object, pointing to a KJ event loop object. Cannot be
// dereferenced unless the isolate is executing on the appropriate event loop thread.
template <typename T>
class IoPtr {
 public:
  IoPtr(const IoPtr& other): deleteQueue(other.deleteQueue.addRef()), ptr(other.ptr) {}
  IoPtr(IoPtr&& other) = default;

  T* operator->();
  T& operator*() {
    return *operator->();
  }
  IoPtr& operator=(decltype(nullptr));

 private:
  friend class IoContext;
  friend class DeleteQueue;

  kj::Arc<DeleteQueue> deleteQueue;
  T* ptr;

  IoPtr(kj::Arc<DeleteQueue> deleteQueue, T* ptr): deleteQueue(kj::mv(deleteQueue)), ptr(ptr) {}
};

// Owned pointer held by a KJ I/O object living in the same thread as an IoContext. The underlying
// object is destroyed when the ReverseIoOwn is dropped OR when the IoContext is destroyed,
// whichever comes first. Accessing the ReverseIoOwn after the IoContext is destroyed will throw.
//
// Use this when you have a KJ I/O object that could outlive an IoContext, but wants to hold onto
// some information that itself should not outlive the IoContext. In particular, if a KJ I/O object
// wants to hold JS handles (`jsg::JsRef`), this is normally safe as long as the handles do not
// outlive the isolate they point into. But if the holder could outlive the IoContext, then it
// could also outlive the isolate. In that case, the handles should be wrapped in an object held
// using `ReverseIoOwn`.
template <typename T>
class ReverseIoOwn {
 public:
  ReverseIoOwn(ReverseIoOwn&& other) noexcept;
  ReverseIoOwn(decltype(nullptr)): validity(nullptr), item(nullptr) {}
  ~ReverseIoOwn() noexcept(false);
  KJ_DISALLOW_COPY(ReverseIoOwn);

  T* operator->();
  T& operator*() {
    return *operator->();
  }
  operator kj::Own<T>() &&;
  ReverseIoOwn& operator=(ReverseIoOwn&& other);
  ReverseIoOwn& operator=(decltype(nullptr));

  // Try to get the underlying object if safe to dereference.
  // Returns kj::none if the IoContext has been destroyed or if this is null.
  // This is a safe alternative to operator->() that won't throw or crash.
  kj::Maybe<T&> tryGet() {
    if (item != nullptr && validity->isValid()) {
      return item->owner.get();
    }
    return kj::none;
  }

 private:
  friend class IoContext;
  friend class DeleteQueue;

  kj::Arc<ReverseIoOwnValidity> validity;
  SpecificOwnedObject<T>* item;

  ReverseIoOwn(kj::Arc<ReverseIoOwnValidity> validity, SpecificOwnedObject<T>* item)
      : validity(kj::mv(validity)),
        item(item) {}
};

template <typename T>
IoOwn<T>::IoOwn(IoOwn&& other) noexcept: deleteQueue(kj::mv(other.deleteQueue)),
                                         item(other.item) {
  other.item = nullptr;
}

template <typename T>
IoOwn<T>::~IoOwn() noexcept(false) {
  if (item != nullptr) {
    deleteQueue->scheduleDeletion(item);
  }
}

template <typename T>
IoOwn<T>& IoOwn<T>::operator=(IoOwn<T>&& other) {
  if (this == &other) {
    return *this;
  }
  // Keep the old payload alive until the move is complete: its destructor may destroy the
  // object containing either handle.
  IoOwn old(kj::mv(*this));
  deleteQueue = kj::mv(other.deleteQueue);
  item = other.item;
  other.item = nullptr;
  return *this;
}

template <typename T>
IoOwn<T>& IoOwn<T>::operator=(decltype(nullptr)) {
  return *this = IoOwn(nullptr);
}

template <typename T>
void IoOwn<T>::deferGcToContext() && {
  // Turns out, if we simply *don't* enqueue the item for deletion, we get the behavior we want.
  // So we can just null out the pointers here...
  item = nullptr;
  deleteQueue = nullptr;
}

template <typename T>
IoPtr<T>& IoPtr<T>::operator=(decltype(nullptr)) {
  deleteQueue = nullptr;
  ptr = nullptr;
  return *this;
}

template <typename T>
inline T* IoOwn<T>::operator->() {
  DeleteQueue::checkFarGet(*deleteQueue, typeid(T));
  return item->owner.get();
}

template <typename T>
inline kj::Maybe<T&> IoOwn<T>::tryGet() {
  if (item != nullptr && deleteQueue->isCurrentIoContext()) {
    return item->owner.get();
  }
  return kj::none;
}

template <typename T>
inline kj::Maybe<T&> IoOwn<T>::tryGetWithoutCurrentContext() {
  if (item != nullptr && deleteQueue->canAccessWithoutCurrentContext()) {
    return item->owner.get();
  }
  return kj::none;
}

template <typename T>
inline IoOwn<T>::operator kj::Own<T>() && {
  auto& ownedObjects = DeleteQueue::checkFarGet(*deleteQueue, typeid(T));
  auto* oldItem = item;
  auto owner = kj::mv(oldItem->owner);
  item = nullptr;
  deleteQueue = nullptr;  // not needed anymore, might as well drop the refcount
  ownedObjects.unlink(*oldItem);
  return owner;
}

template <typename T>
inline T* IoPtr<T>::operator->() {
  DeleteQueue::checkFarGet(*deleteQueue, typeid(T));
  return ptr;
}

template <typename T>
ReverseIoOwn<T>::ReverseIoOwn(ReverseIoOwn&& other) noexcept
    : validity(kj::mv(other.validity)),
      item(other.item) {
  other.item = nullptr;
}

template <typename T>
ReverseIoOwn<T>::~ReverseIoOwn() noexcept(false) {
  if (item != nullptr) {
    validity->unlinkIfValid(item);
  }
}

template <typename T>
ReverseIoOwn<T>& ReverseIoOwn<T>::operator=(ReverseIoOwn<T>&& other) {
  if (this == &other) {
    return *this;
  }
  // As with IoOwn, either handle may live inside an object destroyed by releasing the old one.
  ReverseIoOwn old(kj::mv(*this));
  validity = kj::mv(other.validity);
  item = other.item;
  other.item = nullptr;
  return *this;
}

template <typename T>
ReverseIoOwn<T>& ReverseIoOwn<T>::operator=(decltype(nullptr)) {
  return *this = ReverseIoOwn(nullptr);
}

template <typename T>
inline T* ReverseIoOwn<T>::operator->() {
  validity->checkValid();
  return item->owner.get();
}

template <typename T>
inline ReverseIoOwn<T>::operator kj::Own<T>() && {
  auto& ownedObjects = validity->checkValid();
  auto* oldItem = item;
  auto owner = kj::mv(oldItem->owner);
  item = nullptr;
  validity = nullptr;  // not needed anymore, might as well drop the refcount
  ownedObjects.unlink(*oldItem);
  return owner;
}

}  // namespace workerd
