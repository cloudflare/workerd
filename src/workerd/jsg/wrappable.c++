// Copyright (c) 2017-2022 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include "wrappable.h"

#include "jsg.h"
#include "setup.h"

#include <workerd/util/autogate.h>
#include <workerd/util/thread-scopes.h>

#include <cppgc/allocation.h>
#include <cppgc/garbage-collected.h>
#include <cppgc/heap-consistency.h>
#include <v8-cppgc.h>

#include <kj/async.h>
#include <kj/debug.h>

#include <cstdlib>

namespace workerd::jsg {

namespace {

static thread_local bool inCppgcShimDestructor = false;

};

bool HeapTracer::isInCppgcDestructor() {
  return inCppgcShimDestructor;
}

void HeapTracer::clearWrappers() {
  // When clearing wrappers (at isolate shutdown), we may be destroying objects that were recently
  // determined to be unreachable, but the CppgcShim destructors haven't been run yet. We need to
  // treat this case as if we are running CppgcShim destructors, that is, assume any
  // TracedReferences we destroy have already been collected so cannot be touched.
  // TODO(cleanup): Rename `inCppgcShimDestructor` to `possiblyCollectingUnreachableObject`?
  KJ_ASSERT(!inCppgcShimDestructor);
  inCppgcShimDestructor = true;
  KJ_DEFER(inCppgcShimDestructor = false);

  // Each Wrappable is unbound, i.e. its isolate pointer cleared, so that any code that later
  // tries to use it (e.g., maybeDeferDestruction() or GcVisitor) will see that the isolate is gone
  // and skip V8 operations. Without this, objects that outlive their isolate (like WebSockets
  // stored in a HibernationManager), and the objects they or other C++ code hold Ref<T>s to,
  // would have a dangling isolate pointer and crash when trying to check v8::Locker::IsLocked()
  // or create V8 handles.
  while (!wrappers.empty()) {
    // Don't freelist the shim because we're shutting down anyway.
    auto& wrappable = wrappers.front();
    // Detaching moves the Wrappable to `unwrapped`, and binds the children it visits.
    auto ownWrappable = wrappable.detachWrapper(false);
    if (ownWrappable.get() == nullptr) {
      // cppgc has cleared the weak shim but has not run its deferred destructor yet. The shim
      // will release the Wrappable later, after isolate teardown has unlinked it here.
      KJ_DASSERT(wrappable.isCondemned());
    }
    // Unbound before `ownWrappable` may destroy it, as it is once the isolate is gone.
    unbind(wrappable);
  }
  while (!unwrapped.empty()) {
    unbind(unwrapped.front());
  }
  clearFreelistedShims();
}

void HeapTracer::addWrapper(kj::Badge<Wrappable>, Wrappable& wrappable) {
  if (wrappable.link.isLinked()) {
    KJ_DASSERT(!wrappable.linkedInWrappers);
    unwrapped.remove(wrappable);
  }
  wrappers.add(wrappable);
  wrappable.linkedInWrappers = true;
}

void HeapTracer::removeWrapper(kj::Badge<Wrappable>, Wrappable& wrappable) {
  moveToUnwrapped(wrappable);
}

void HeapTracer::addUnwrapped(kj::Badge<Wrappable>, Wrappable& wrappable) {
  unwrapped.add(wrappable);
}

void HeapTracer::moveToUnwrapped(Wrappable& wrappable) {
  KJ_DASSERT(wrappable.linkedInWrappers);
  wrappers.remove(wrappable);
  wrappable.linkedInWrappers = false;
  unwrapped.add(wrappable);
}

void HeapTracer::unbind(Wrappable& wrappable) {
  if (wrappable.link.isLinked()) {
    (wrappable.linkedInWrappers ? wrappers : unwrapped).remove(wrappable);
    wrappable.linkedInWrappers = false;
    // Its charge goes with this isolate, so a later isolate does not release it.
    wrappable.accountedBytes = 0;
  }
  wrappable.isolate = nullptr;
}

void Wrappable::unlinkFromTracer() {
  // Linked implies bound, and a bound Wrappable is destroyed under the lock of a live isolate.
  // Ref<T> defers its destruction to that lock (maybeDeferDestruction()); a raw kj::Own to a
  // Wrappable does not, so it must not be dropped without the lock. Unlinking without the lock
  // would race the list, and throwing would leave this freed Wrappable linked, so abort.
  if (!v8::Locker::IsLocked(isolate)) {
    KJ_LOG(FATAL, "bound Wrappable destroyed without its isolate's lock");
    abort();
  }
  auto& tracer = HeapTracer::getTracer(isolate);
  tracer.releaseWrappable(*this);
  (linkedInWrappers ? tracer.wrappers : tracer.unwrapped).remove(*this);
}

void HeapTracer::chargeWrappable(Wrappable& wrappable) {
  if (wrappable.accountedBytes != 0) return;
  size_t size = wrappable.jsgGetMemorySelfSize();
  wrappable.accountedBytes = static_cast<uint16_t>(kj::min(size, size_t{UINT16_MAX}));
  unreportedWrappableBytes += wrappable.accountedBytes;
}

void HeapTracer::releaseWrappable(Wrappable& wrappable) {
  unreportedWrappableBytes -= wrappable.accountedBytes;
  wrappable.accountedBytes = 0;
}

void HeapTracer::flushExternalMemory() {
  if (isolate == nullptr ||
      !util::Autogate::isEnabled(util::AutogateKey::WRAPPABLE_EXTERNAL_MEMORY)) {
    return;
  }
  if (unreportedWrappableBytes < kExternalMemoryFlushBytes &&
      unreportedWrappableBytes > -kExternalMemoryFlushBytes) {
    return;
  }
  // Taken before the call: V8 may run a GC inside it, and what that GC charges or releases must
  // stay pending for the next flush.
  int64_t delta = unreportedWrappableBytes;
  unreportedWrappableBytes = 0;
  reportedWrappableBytes += delta;
  isolate->AdjustAmountOfExternalAllocatedMemoryImpl(delta);
}

void HeapTracer::destroyLiveWrappableInstances() {
  v8::HandleScope scope(isolate);
  while (!wrappers.empty()) {
    auto& wrappable = wrappers.front();
    // Retire the shim rather than freelist it; see the declaration.
    auto own = wrappable.detachWrapper(false);
    if (own.get() == nullptr) {
      KJ_DASSERT(wrappable.isCondemned());
      moveToUnwrapped(wrappable);
    }
    // Otherwise `own` drops here, destroying the Wrappable if the wrapper was its last owner.
  }
}

using JSGWrappable = workerd::jsg::Wrappable;

// V8's GC integrates with cppgc, aka "oilpan", a garbage collector for C++ objects. We want to
// integrate with the GC in order to receive GC visitation callbacks, so that the GC is able to
// trace through our C++ objects to find what is reachable through them. The only way for us to
// support this is by integrating with cppgc.
//
// However, workerd was written using KJ idioms long before cppgc existed. Rewriting all our code
// to use cppgc allocation instead would be a highly invasive change. Maybe we'll do it someday,
// but today is not the day. So, our API objects continue to be allocated on the regular (non-GC)
// C++ heap.
//
// CppgcShim provides a compromise. For each API object that has been wrapped for use from JS,
// we create a CppgcShim object on the cppgc heap. This basically just contains a pointer to the
// regular old C++ object. This lets us get our GC visitation without fully integrating with
// cppgc.
//
// There is an additional trick here: As of this writing, cppgc objects cannot be collected
// during V8's minor GC passes ("scavenge" passes). Only full GCs ("trace" passes) can collect
// them. But we do want our API objects to be collectable during minor GC. We integrate with V8's
// EmbedderRootsHandler to get notification when these objects can be collected. But when they
// are, what happens to the CppgcShim object we allocated? We can't force it to be collected
// early. We could just discard it and let it be collected during the next major GC, but that
// would mean accumulating a lot of garbage shims. Instead, we freelist the objects: when a
// wrapper is collected during minor GC, the CppgcShim is placed in a freelist and can be
// reused for a future allocation, if that allocation occurs before the next major GC. When a
// major GC occurs, the freelist is cleared, since any unreachable CppgcShim objects are likely
// condemned after that point and will be deleted shortly thereafter.
class Wrappable::CppgcShim final: public v8::Object::Wrappable {
 public:
  CppgcShim(JSGWrappable& wrappable, v8::CppHeapPointerTag tag)
      : tag(tag),
        state(Active{kj::addRef(wrappable)}) {
    KJ_DASSERT(!wrappable.hasWrapper());
    wrappable.weakShim = this;
  }

  // Startup-snapshot load: the shim exists before the wrapper it will back. See Restoring.
  CppgcShim(kj::Own<JSGWrappable> clone, v8::CppHeapPointerTag tag)
      : tag(tag),
        state(Restoring{kj::mv(clone)}) {
    KJ_DASSERT(!state.get<Restoring>().wrappable->hasWrapper());
  }

  ~CppgcShim() {
    // (Unlike most KJ destructors, we don't mark this noexcept(false) because it's called from
    // V8 which doesn't support exceptions.)

    KJ_DASSERT(!inCppgcShimDestructor);
    inCppgcShimDestructor = true;
    KJ_DEFER(inCppgcShimDestructor = false);

    KJ_SWITCH_ONEOF(state) {
      KJ_CASE_ONEOF(active, Active) {
        // A collected wrapper implies nothing was pinning it, i.e. strongRefcount == 0. This is
        // what makes it safe for cppgc to clear `weakShim` without a GC visitation; see the
        // comment on Wrappable::strongRefcount.
        KJ_DASSERT(active.wrappable->strongWrapper.IsEmpty());
        // cppgc cleared the Wrappable's `weakShim` when it found this shim dead, in the same
        // GC that is now finalizing it. Anything else there is a pointer cppgc will not clear
        // for us, and detachFromShim() would follow it to its heap page. Stop here instead and
        // report the state, with this finalizer on the stack.
        if (auto* stale = active.wrappable->weakShim.Get(); stale != nullptr) {
          reportStaleWeakShim(*active.wrappable, *this, stale);
        }
        // Can't go through detachWrapper(): cppgc already cleared the Wrappable's `weakShim`, so
        // it can no longer find us. Hand it the shim directly.
        active.wrappable->detachFromShim(*this, false);
      }
      KJ_CASE_ONEOF(freelisted, Freelisted) {
        KJ_DASSERT(&KJ_ASSERT_NONNULL(*freelisted.prev) == this);
        *freelisted.prev = freelisted.next;
        KJ_IF_SOME(next, freelisted.next) {
          KJ_DASSERT(next.state.get<Freelisted>().prev == &freelisted.next);
          next.state.get<Freelisted>().prev = freelisted.prev;
        }
      }
      KJ_CASE_ONEOF(d, Dead) {}
      KJ_CASE_ONEOF(restoring, Restoring) {
        // Only reachable when a snapshot restore was abandoned before linkRestoredWrapper(): the
        // instance was never attached to anything, so dropping it is all there is to do.
      }
    }
  }

  void Trace(cppgc::Visitor* visitor) const override {
    KJ_SWITCH_ONEOF(state) {
      KJ_CASE_ONEOF(active, Active) {
        // Trace the handle this shim owns, which is what cppgc expects of a GC-managed object.
        visitor->Trace(KJ_ASSERT_NONNULL(wrapper));
        active.wrappable->traceFromV8(*visitor);
      }
      KJ_CASE_ONEOF(freelisted, Freelisted) {
        // We're tracing a shim for an object that was collected in minor GC. This could happen
        // due to conservative GC or due to incremental marking. Unfortunately the shim won't be
        // collected on this pass but hopefully it can be on the next pass.
      }
      KJ_CASE_ONEOF(d, Dead) {}
      KJ_CASE_ONEOF(restoring, Restoring) {
        // Not linked yet, and the instance holds no V8 handles (allocateShimForSnapshotRestore()
        // contract): nothing to trace.
      }
    }
  }

  const char* GetHumanReadableName() const override {
    return "CppgcShim";
  }

  struct Active {
    kj::Own<JSGWrappable> wrappable;
  };

  // The JavaScript wrapper using this shim was collected in a minor GC. cppgc objects can only
  // be collected in full GC, so we freelist the shim object in the meantime.
  struct Freelisted {
    kj::Maybe<JSGWrappable::CppgcShim&> next;
    kj::Maybe<JSGWrappable::CppgcShim&>* prev;
    // kj::List doesn't quite work here because the list link is inside a OneOf. Also we want a
    // LIFO list anyway so we don't need a tail pointer, which makes things easier. So we do it
    // manually.
  };
  struct Dead {};

  // Allocated ahead of a startup-snapshot context deserialization (see
  // HeapTracer::allocateShimForSnapshotRestore()), owning the instance that the API-wrapper
  // deserializer will link to its restored wrapper. Until linkRestoredWrapper() moves the shim to
  // Active, a cppgc::Persistent held by the restore state is its only root, and the instance has
  // no wrapper, no isolate and no handles.
  struct Restoring {
    kj::Own<JSGWrappable> wrappable;
  };

  kj::StringPtr jsgGetMemoryName() const {
    return "CppgcShim"_kjc;
  }
  size_t jsgGetMemorySelfSize() const {
    return sizeof(CppgcShim);
  }
  void jsgGetMemoryInfo(MemoryTracker& tracker) const {
    KJ_IF_SOME(active, state.tryGet<Active>()) {
      tracker.trackField("wrappable", active.wrappable);
    }
    KJ_IF_SOME(restoring, state.tryGet<Restoring>()) {
      tracker.trackField("wrappable", restoring.wrappable);
    }
  }
  bool jsgGetMemoryInfoIsRootNode() const {
    return false;
  }

  JSGWrappable& resolve(v8::Local<v8::Object> object) {
    KJ_IF_SOME(active, state.tryGet<Active>()) {
      // An Active shim always holds its wrapper; see the invariant on `wrapper` below.
      if (KJ_ASSERT_NONNULL(wrapper) == object) {
        return *active.wrappable;
      }
    }
    reportWrapperIdentityMismatch();
  }

  // The per-type CppHeapPointerTag this shim was Wrapped with. A shim is only ever reused for the
  // same tag (see HeapTracer::freelistedShimsByTag), so this value is fixed for the shim's whole
  // lifetime and identifies which freelist bucket it belongs to.
  v8::CppHeapPointerTag tag;

  // Handle to the JS wrapper this shim was Wrapped into. Non-empty exactly while `state` is
  // Active; addToFreelist() asserts it was cleared, and Trace() ignores it in the other states.
  //
  // This lives here rather than in the Wrappable so that the handle and the shim cppgc collects
  // are one and the same: once the shim dies, nothing can observe the handle, which is the
  // arrangement cppgc's contract assumes. It is cleared by dropping the kj::Maybe rather than by
  // Reset(), because a full GC may already have freed the underlying traced node --
  // ~TracedReference is trivial and writes nothing, whereas Reset() would touch freed memory. The
  // minor-GC path is the exception and must Reset() explicitly; see HeapTracer::ResetRoot().
  kj::Maybe<v8::TracedReference<v8::Object>> wrapper;

  mutable kj::OneOf<Active, Freelisted, Dead, Restoring> state;
  // This is `mutable` because `Trace()` is const. We configure V8 to perform traces atomically in
  // the main thread so concurrency is not a concern.

 private:
  [[noreturn]] static void reportStaleWeakShim(
      JSGWrappable& wrappable, CppgcShim& shim, void* stale);
};

void Wrappable::CppgcShim::reportStaleWeakShim(
    JSGWrappable& wrappable, CppgcShim& shim, void* stale) {
  // Logged in two lines, plain facts first: if the Wrappable is itself freed memory, its fields
  // read as the allocator's fill pattern and the virtual call in the second line may not return.
  KJ_LOG(FATAL, "Wrappable still has a weak shim while its shim is being finalized", stale, &shim,
      stale == &shim, wrappable.isolate, v8::Isolate::TryGetCurrent(), wrappable.strongRefcount,
      wrappable.link.isLinked(), wrappable.linkedInWrappers, wrappable.isShared());
  KJ_LOG(FATAL, "Wrappable type", wrappable.jsgGetMemoryName());
  abort();
}

kj::Maybe<JSGWrappable::CppgcShim&>& HeapTracer::freelistHeadFor(v8::CppHeapPointerTag tag) {
  auto index = wrappableTagBucketIndex(static_cast<uint16_t>(tag));
  // Guaranteed in range by the static_assert in TypeWrapper::wrappableTag<T>() at every wrap site;
  // this is a defensive backstop for the non-resource catch-all and any future direct callers.
  KJ_ASSERT(index < kMaxWrappableTags);
  return freelistedShimsByTag[index];
}

bool HeapTracer::mayReuseShims() const {
  // Under gc-stress (either turn-boundary or alloc mode), skip freelist reuse so each freed shim
  // keeps a unique address and ASAN poisoning sticks, giving cleaner use-after-free reports.
  return !isGcStressModeForTest() && !isAllocGcStressModeForTest() &&
      shimReusesSinceMajorGc < maxShimReusesPerMajorGc;
}

void HeapTracer::addToFreelist(JSGWrappable::CppgcShim& shim) {
  // Trace() deliberately ignores the handle once a shim is no longer Active, so a freelisted shim
  // holding one would silently drop a live edge. detachFromShim() clears it before we get here.
  KJ_DASSERT(shim.wrapper == kj::none);
  if (!mayReuseShims()) {
    // allocateShim() would not take it before the next major GC, which collects it; listing it
    // would only lengthen the walk in clearFreelistedShims().
    shim.state = JSGWrappable::CppgcShim::Dead{};
    return;
  }
  auto& head = freelistHeadFor(shim.tag);
  auto& freelisted = shim.state.init<JSGWrappable::CppgcShim::Freelisted>();
  freelisted.next = head;
  KJ_IF_SOME(next, freelisted.next) {
    next.state.get<JSGWrappable::CppgcShim::Freelisted>().prev = &freelisted.next;
  }
  freelisted.prev = &head;
  head = shim;
}

JSGWrappable::CppgcShim* HeapTracer::allocateShim(
    JSGWrappable& wrappable, v8::CppHeapPointerTag tag) {
  if (mayReuseShims()) {
    // Only reuse a shim from the bucket for this exact tag, so a recycled shim's table-entry tag
    // never changes and a stale wrapper handle can't be confused across types.
    auto& head = freelistHeadFor(tag);
    KJ_IF_SOME(shim, head) {
      head = shim.state.get<JSGWrappable::CppgcShim::Freelisted>().next;
      KJ_IF_SOME(next, head) {
        next.state.get<JSGWrappable::CppgcShim::Freelisted>().prev = &head;
      }
      KJ_DASSERT(shim.tag == tag);
      ++shimReusesSinceMajorGc;
      shim.state = JSGWrappable::CppgcShim::Active{kj::addRef(wrappable)};
      KJ_DASSERT(!wrappable.hasWrapper());
      wrappable.weakShim = &shim;
      return &shim;
    }
  }
  ++freshShimAllocations;
  auto& cppgcAllocHandle = isolate->GetCppHeap()->GetAllocationHandle();
  auto* shim =
      cppgc::MakeGarbageCollected<JSGWrappable::CppgcShim>(cppgcAllocHandle, wrappable, tag);
  return shim;
}

cppgc::Persistent<v8::Object::Wrappable> HeapTracer::allocateShimForSnapshotRestore(
    kj::Own<JSGWrappable> instance, v8::CppHeapPointerTag tag) {
  KJ_REQUIRE(
      !instance->hasWrapper() && instance->isolate == nullptr && instance->getStrongRefcount() == 0,
      "an instance restored from a snapshot must be a fresh, never-wrapped object that no "
      "jsg::Ref holds");
  KJ_REQUIRE(static_cast<uint16_t>(tag) != kContextGlobalWrappableTag,
      "the context global is rebuilt by newContext(), never restored from the artifact");
  // Always a fresh allocation rather than a freelisted shim: the freelist hands out shims that
  // become Active around a live Wrappable, whereas this one starts in Restoring.
  auto& cppgcAllocHandle = isolate->GetCppHeap()->GetAllocationHandle();
  auto* shim =
      cppgc::MakeGarbageCollected<JSGWrappable::CppgcShim>(cppgcAllocHandle, kj::mv(instance), tag);
  return cppgc::Persistent<v8::Object::Wrappable>(shim);
}

void HeapTracer::linkRestoredWrapper(
    v8::Object::Wrappable& shimBase, v8::Local<v8::Object> object) {
  auto& shim = static_cast<JSGWrappable::CppgcShim&>(shimBase);
  KJ_DASSERT(shim.state.is<JSGWrappable::CppgcShim::Restoring>());

  auto own = kj::mv(shim.state.get<JSGWrappable::CppgcShim::Restoring>().wrappable);
  JSGWrappable& wrappable = *own;
  KJ_DASSERT(!wrappable.hasWrapper());
  KJ_DASSERT(wrappable.isolate == nullptr);
  KJ_DASSERT(wrappable.strongRefcount == 0);
  shim.state = JSGWrappable::CppgcShim::Active{kj::mv(own)};
  wrappable.isolate = isolate;
  wrappable.weakShim = &shim;
  chargeWrappable(wrappable);

  {
    // Same invariant as in attachWrapper.
    cppgc::subtle::NoGarbageCollectionScope noGcScope(isolate->GetCppHeap()->GetHeapHandle());
    shim.wrapper.emplace(isolate, object, v8::TracedReference<v8::Object>::IsDroppable());
    v8::Object::Wrap(isolate, object, &shim, shim.tag);
  }

  // Linked last, so the Wrappable is never briefly linked-but-wrapperless (see isCondemned()). A
  // restored instance is fresh, so it is in neither list yet.
  KJ_DASSERT(!wrappable.link.isLinked());
  wrappers.add(wrappable);
  wrappable.linkedInWrappers = true;
}

void HeapTracer::clearFreelistedShims() {
  // Called before each major GC, which frees the table entries of the wrappers collected since the
  // last one, and at teardown.
  shimReusesSinceMajorGc = 0;
  for (auto& head: freelistedShimsByTag) {
    for (;;) {
      KJ_IF_SOME(shim, head) {
        head = shim.state.get<JSGWrappable::CppgcShim::Freelisted>().next;
        shim.state = JSGWrappable::CppgcShim::Dead{};
      } else {
        break;
      }
    }
  }
}

void HeapTracer::detachDroppedWrappers() {
  if (detachLater.empty()) return;

  // V8 lets a GC epilogue callback allocate, and so start another GC, for which it then calls no
  // prologue or epilogue callbacks. A scavenge started from here would add to `detachLater` under
  // the loop below and its wrappers would never be detached; a major GC would collect freelisted
  // shims without clearFreelistedShims() having run. So the destructors run from here may allocate
  // on neither heap: V8 crashes on an allocation on its heap, and cppgc on one on the CppHeap or
  // on a major GC started some other way, such as by reporting external memory.
  v8::Isolate::DisallowHeapAllocationScope noV8HeapAllocation;
  cppgc::subtle::DisallowGarbageCollectionScope noGc(isolate->GetCppHeap()->GetHeapHandle());

  for (Wrappable* wrappable: detachLater) {
    wrappable->detachWrapper(true);
  }
  detachLater.clear();
}

void HeapTracer::forEachLiveWrapper(
    kj::FunctionParam<void(Wrappable&, v8::Object::Wrappable& shim, v8::CppHeapPointerTag tag)>
        fn) {
  for (auto& wrappable: wrappers) {
    KJ_IF_SOME(shim, wrappable.getShim()) {
      fn(wrappable, shim, shim.tag);
    }
  }
}

void HeapTracer::ResetRoot(const v8::TracedReference<v8::Value>& handle) {
  // V8 calls this to tell us when our wrapper can be dropped. See comment about droppable
  // references in Wrappable::attachWrapper() for details.
  v8::HandleScope scope(isolate);

  // V8 only hands this polymorphic callback one of our wrappers. Resolve it through the exact
  // wrapper identity check all the same, like every other unwrap site.
  auto object = handle.As<v8::Object>().Get(isolate);
  auto& wrappable =
      *JSGWrappable::unwrapFromShimInRangeOrAbort(isolate, object, kJsgWrappableTagRange);
  auto& shim = KJ_ASSERT_NONNULL(wrappable.getShim());

  // V8 gets angry if we do not EXPLICITLY call `Reset()` on the wrapper. If we merely destroy it
  // (which is what `detachWrapper()` will do) it is not satisfied, and will come back and try to
  // visit the reference again, but it will DCHECK-fail on that second attempt because the
  // reference is in an inconsistent state at that point.
  //
  // Unlike the major-GC path, the node is definitely still live here: V8 is telling us it is
  // dropping a droppable root it has decided to reclaim, not reporting one it already zapped.
  KJ_ASSERT_NONNULL(shim.wrapper).Reset();

  // We don't want to call `detachWrapper()` now because it may create new handles (specifically,
  // if the wrappable has strong references, which means that its outgoing references need to be
  // upgraded to strong).
  detachLater.add(&wrappable);
}

void HeapTracer::jsgGetMemoryInfo(jsg::MemoryTracker& tracker) const {
  for (const auto& wrapper: wrappers) {
    tracker.trackField("wrapper", wrapper);
  }
  // TODO(soon): Track the other fields here?
}

void HeapTracer::substituteCppgcShimForTest(
    v8::Isolate* isolate, v8::Local<v8::Object> target, v8::Local<v8::Object> source) {
  auto* shim = v8::Object::Unwrap<v8::Object::Wrappable>(isolate, source, kJsgWrappableTagRange);
  KJ_REQUIRE(shim != nullptr);
  v8::Object::Wrap(isolate, target, shim, static_cast<Wrappable::CppgcShim*>(shim)->tag);
}

void substituteCppgcShimForTest(
    v8::Isolate* isolate, v8::Local<v8::Object> target, v8::Local<v8::Object> source) {
  HeapTracer::substituteCppgcShimForTest(isolate, target, source);
}

void detachWrapperForTest(v8::Isolate* isolate, v8::Local<v8::Object> object) {
  auto& wrappable = *Wrappable::unwrapFromShimAnyType(isolate, object);
  auto drop = wrappable.detachWrapper(true);
}

void resetRootForTest(v8::Isolate* isolate, v8::Local<v8::Object> object) {
  v8::TracedReference<v8::Value> handle(isolate, object);
  HeapTracer::getTracer(isolate).ResetRoot(handle);
}

bool sharesCppgcShimForTest(
    v8::Isolate* isolate, v8::Local<v8::Object> first, v8::Local<v8::Object> second) {
  auto* firstShim =
      v8::Object::Unwrap<v8::Object::Wrappable>(isolate, first, kJsgWrappableTagRange);
  auto* secondShim =
      v8::Object::Unwrap<v8::Object::Wrappable>(isolate, second, kJsgWrappableTagRange);
  return firstShim != nullptr && secondShim != nullptr && firstShim == secondShim;
}

Wrappable* Wrappable::unwrapFromShim(
    v8::Isolate* isolate, v8::Local<v8::Object> object, v8::CppHeapPointerTagRange tagRange) {
  // Unwrap with the full JSG range so Object::Unwrap never faults, then range-check the shim's own
  // tag ourselves: a checked V8 build turns a narrow-range miss in Object::Unwrap into a fatal
  // DCHECK. If the object was never wrapped, or its tag is outside the range (a handle of another
  // type), this returns nullptr.
  auto* shim = static_cast<CppgcShim*>(
      v8::Object::Unwrap<v8::Object::Wrappable>(isolate, object, kJsgWrappableTagRange));
  if (shim == nullptr) {
    return nullptr;
  }
  auto tag = static_cast<uint16_t>(shim->tag);
  if (tag < static_cast<uint16_t>(tagRange.first) || tag > static_cast<uint16_t>(tagRange.last)) {
    return nullptr;
  }

  return &shim->resolve(object);
}

Wrappable* Wrappable::tryUnwrapWorkerdApiObject(
    v8::Isolate* isolate, v8::Local<v8::Object> object) {
  // Object::Unwrap reads the CppHeap pointer slot only an API wrapper has. Unwrapping with the
  // full JSG range is safe as long as every API wrapper carries a JSG tag, as workerd's do: a
  // checked V8 build treats any other tag as fatal.
  if (!object->IsApiWrapper()) return nullptr;
  auto* shim = static_cast<CppgcShim*>(
      v8::Object::Unwrap<v8::Object::Wrappable>(isolate, object, kJsgWrappableTagRange));
  // Other API wrappers (ArrayBuffers, module namespaces, objects made from templates that are not
  // a resource's) have an empty slot. So does a JSG wrapper whose handle was corrupted, which
  // nothing else tells apart from them now that a wrapper has no internal field; it reaches no
  // Wrappable either way.
  if (shim == nullptr || static_cast<uint16_t>(shim->tag) == kRustResourceWrappableTag) {
    return nullptr;
  }
  return &shim->resolve(object);
}

Wrappable* Wrappable::tryUnwrapRustApiObject(v8::Isolate* isolate, v8::Local<v8::Object> object) {
  // Object::Unwrap reads the CppHeap pointer slot only an API wrapper has; see
  // tryUnwrapWorkerdApiObject().
  if (!object->IsApiWrapper()) return nullptr;
  return unwrapFromShim(isolate, object, kRustResourceWrappableTagRange);
}

kj::Maybe<v8::CppHeapPointerTag> Wrappable::tryGetWrapperTag(
    v8::Isolate* isolate, v8::Local<v8::Object> object) {
  // Object::Unwrap reads the CppHeap pointer slot of an API wrapper without checking that the
  // object is one (V8 only DCHECKs it), and other objects keep other fields at that offset.
  if (!object->IsApiWrapper()) return kj::none;
  // Other API wrappers (ArrayBuffers, module namespaces, objects made from templates that are not
  // a resource's) have an empty slot. Not shim->resolve(): that aborts for a detached wrapper.
  auto* shim = static_cast<CppgcShim*>(
      v8::Object::Unwrap<v8::Object::Wrappable>(isolate, object, kJsgWrappableTagRange));
  if (shim == nullptr) return kj::none;
  return shim->tag;
}

Wrappable* Wrappable::unwrapFromShimAnyType(v8::Isolate* isolate, v8::Local<v8::Object> object) {
  return unwrapFromShim(isolate, object, kJsgWrappableTagRange);
}

Wrappable* Wrappable::unwrapFromShimInRangeOrAbort(
    v8::Isolate* isolate, v8::Local<v8::Object> object, v8::CppHeapPointerTagRange tagRange) {
  // See the header for why an out-of-range tag here must abort.
  auto* wrappable = unwrapFromShim(isolate, object, tagRange);
  if (wrappable != nullptr) {
    return wrappable;
  }

  KJ_LOG(FATAL, "wrapper type mismatch: object's tag is outside the expected range");
  abort();
}

Wrappable::CppgcShim* Wrappable::tryGetShimWithTag(
    v8::Isolate* isolate, v8::Local<v8::Object> object, uint16_t tag) {
  // Unwrap with the full JSG range and check the tag ourselves; see unwrapFromShimInRangeOrAbort()
  // for why a narrow range can't be passed to Object::Unwrap.
  auto* shim = static_cast<CppgcShim*>(
      v8::Object::Unwrap<v8::Object::Wrappable>(isolate, object, kJsgWrappableTagRange));
  if (shim == nullptr || static_cast<uint16_t>(shim->tag) != tag) {
    return nullptr;
  }
  return shim;
}

kj::Maybe<Wrappable&> Wrappable::tryUnwrapFromShimWithTag(
    v8::Isolate* isolate, v8::Local<v8::Object> object, uint16_t tag) {
  // Object::Unwrap reads the CppHeap pointer slot of an API wrapper without checking that the
  // object is one (V8 only DCHECKs it), and other objects keep other fields at that offset.
  if (!object->IsApiWrapper()) {
    return kj::none;
  }
  auto* shim = tryGetShimWithTag(isolate, object, tag);
  if (shim == nullptr) {
    return kj::none;
  }
  return shim->resolve(object);
}

kj::Maybe<JSGWrappable::CppgcShim&> JSGWrappable::getShim() const {
  auto* shim = weakShim.Get();
  if (shim == nullptr) return kj::none;
  // Only CppgcShim instances are ever stored in `weakShim`.
  return *static_cast<CppgcShim*>(shim);
}

kj::Maybe<v8::Local<v8::Object>> JSGWrappable::tryGetHandle(v8::Isolate* isolate) {
  KJ_IF_SOME(shim, getShim()) {
    return KJ_ASSERT_NONNULL(shim.wrapper).Get(isolate);
  }
  return kj::none;
}

kj::Own<JSGWrappable> JSGWrappable::detachWrapper(bool shouldFreelistShim) {
  KJ_IF_SOME(shim, getShim()) {
    return detachFromShim(shim, shouldFreelistShim);
  } else {
    return {};
  }
}

kj::Own<JSGWrappable> JSGWrappable::detachFromShim(
    JSGWrappable::CppgcShim& shim, bool shouldFreelistShim) {
  auto result =
      kj::mv(KJ_ASSERT_NONNULL(shim.state.tryGet<JSGWrappable::CppgcShim::Active>()).wrappable);
  // Drop the handle without Reset()ing it: the traced node may already have been freed by a
  // full GC. See the comment on CppgcShim::wrapper.
  shim.wrapper = kj::none;
  if (shouldFreelistShim) {
    KJ_ASSERT(isolate != nullptr);
    HeapTracer::getTracer(isolate).addToFreelist(shim);
  } else {
    shim.state = JSGWrappable::CppgcShim::Dead{};
  }
  // Already null when cppgc cleared it for us on the major-GC path; a no-op then.
  weakShim.Clear();
  strongWrapper.Reset();
  // Note: weak refs are deliberately NOT invalidated here. Detaching the wrapper does not
  // imply the Wrappable is dying: this method also runs when V8 drops an unmodified droppable
  // wrapper via ResetRoot() (the Wrappable stays alive through C++ refs and the wrapper is
  // recreated on demand the next time it is passed to JS) and at isolate shutdown via
  // clearWrappers() (Wrappables like hibernatable WebSockets outlive the isolate). A
  // jsg::WeakRef tracks the Wrappable's lifetime, not the wrapper's; invalidation happens in
  // ~Wrappable(), or eagerly in WeakRef::tryAddRef() when isCondemned() proves the Wrappable
  // is doomed.
  if (isolate != nullptr) {
    HeapTracer::getTracer(isolate).removeWrapper({}, *this);
    if (strongRefcount > 0) {
      // Need to visit child references in order to convert them to strong references, since we
      // no longer have an intervening wrapper.
      GcVisitor visitor(*this, kj::none);
      jsgVisitForGc(visitor);
    }
  } else {
    KJ_DASSERT(!link.isLinked());
    KJ_DASSERT(strongRefcount == 0);
  }
  return result;
}

v8::Local<v8::Object> Wrappable::getHandle(v8::Isolate* isolate) {
  return KJ_REQUIRE_NONNULL(tryGetHandle(isolate));
}

namespace {

// Changing the strong refcount of a bound Wrappable without its isolate's lock races with the GC
// and with other threads. Debug builds always throw, and so do release builds with the
// STRONG_REF_REQUIRES_LOCK autogate on. Otherwise the caller logs the first add and the first
// remove per process, so that the rollout can tell whether production does this.
bool strongRefWithoutLockThrows() {
#ifdef KJ_DEBUG
  return true;
#else
  return util::Autogate::isEnabled(util::AutogateKey::STRONG_REF_REQUIRES_LOCK);
#endif
}

}  // namespace

void Wrappable::addStrongRef() {
  // The `isolate == nullptr` check here ensures that `js.alloc<T>()` can be used with no
  // isolate, simply allocating the object as a normal C++ heap object.
  if (KJ_UNLIKELY(isolate != nullptr && v8::Isolate::TryGetCurrent() == nullptr)) {
    if (strongRefWithoutLockThrows()) {
      KJ_FAIL_REQUIRE("referencing wrapper without isolate lock");
    }
    LOG_ERROR_ONCE("referencing wrapper without isolate lock", kj::getStackTrace());
  }
  if (strongRefcount++ == 0) {
    // This object previously had no strong references, but now it has one.
    KJ_IF_SOME(shim, getShim()) {
      // Copy the traced reference into the strong reference.
      v8::HandleScope scope(isolate);
      strongWrapper.Reset(isolate, KJ_ASSERT_NONNULL(shim.wrapper).Get(isolate));
    } else {
      // Since we have no JS wrapper, we're forced to recursively mark all references reachable
      // through this wrapper as strong.
      GcVisitor visitor(*this, kj::none);
      jsgVisitForGc(visitor);
    }
  }
}
void Wrappable::removeStrongRef() {
  if (KJ_UNLIKELY(isolate != nullptr && v8::Isolate::TryGetCurrent() != isolate)) {
    if (strongRefWithoutLockThrows()) {
      KJ_FAIL_REQUIRE("destroying wrapper without isolate lock");
    }
    LOG_ERROR_ONCE("destroying wrapper without isolate lock", kj::getStackTrace());
  }
  if (--strongRefcount == 0) {
    // This was the last strong reference.
    if (!hasWrapper()) {
      // We have no wrapper. We need to mark all references held by this object as weak.
      if (isolate != nullptr) {
        // But only if the current isolate isn't null. If strong ref count is zero,
        // the wrapper is empty, and isolate is null, then the child handles it has will
        // be released anyway (since we're about to be destroyed), thus this visitation
        // isn't required (and may be buggy, since it may happen outside the isolate lock).
        GcVisitor visitor(*this, kj::none);
        jsgVisitForGc(visitor);
      }
    } else {
      // Just clear the strong ref.
      strongWrapper.Reset();
    }
  }
}

void Wrappable::maybeDeferDestruction(bool strong, kj::Own<void> ownSelf, Wrappable* self) {
  DISALLOW_KJ_IO_DESTRUCTORS_SCOPE;

  auto item = IsolateBase::RefToDelete(strong, kj::mv(ownSelf), self);

  if (isolate == nullptr || v8::Locker::IsLocked(isolate)) {
    // If we never attached a wrapper and were never traced, or the isolate is already locked, then
    // we can just destroy the Wrappable immediately.
    auto drop = kj::mv(item);
  } else {
    // Otherwise, we have a wrapper and we don't have the isolate locked.
    auto& jsgIsolate = *reinterpret_cast<IsolateBase*>(isolate->GetData(SET_DATA_ISOLATE_BASE));
    jsgIsolate.deferDestruction(kj::mv(item));
  }
}

void Wrappable::traceFromV8(cppgc::Visitor& cppgcVisitor) {
  // The wrapper handle is traced by our CppgcShim, which owns it.
  GcVisitor visitor(*this, cppgcVisitor);
  jsgVisitForGc(visitor);
}

void Wrappable::attachWrapper(v8::Isolate* isolate,
    v8::Local<v8::Object> object,
    bool needsGcTracing,
    v8::CppHeapPointerTag tag,
    IsContextGlobal isContextGlobal) {
  auto& tracer = HeapTracer::getTracer(isolate);

  KJ_REQUIRE(!hasWrapper());
  KJ_REQUIRE(strongWrapper.IsEmpty());
  if (isCondemned()) {
    // The GC has collected this Wrappable's wrapper, and a shim that will release it is waiting
    // to be finalized. Giving it a second shim now would leave that finalizer to detach the wrong
    // wrapper, and re-adding it to HeapTracer::wrappers would corrupt the HeapTracer's lists.
    // Abort with the caller on the stack, since whoever holds this Wrappable obtained it after
    // the GC had already decided it was dead.
    KJ_LOG(FATAL, "wrapper attached to a condemned Wrappable", jsgGetMemoryName(), this->isolate,
        isolate, strongRefcount);
    abort();
  }
  // A bound Wrappable is in its isolate's HeapTracer lists, so it can't be wrapped in another.
  KJ_ASSERT(this->isolate == nullptr || this->isolate == isolate);

  // Only an API wrapper object has the CppHeap pointer slot that the shim is stored in below, and
  // v8::Object::Wrap() does not check for one outside a debug build.
  KJ_REQUIRE(object->IsApiWrapper());

  // The C++ object is reached only through the CppgcShim, stored in V8's CppHeap pointer table
  // with a per-type tag. There is deliberately no second pointer to the object in an internal
  // field: a single tagged handle means dispatch and GC lifetime are always driven by the same
  // pointer, and the tag also says what kind of object the wrapper wraps (see
  // tryGetWrapperTag()). The shim carries the same tag so it lands in the matching freelist
  // bucket.
  auto* shim = tracer.allocateShim(*this, tag);

  // Nothing below throws, so `this` is always linked, and therefore released, by the end of this
  // function.
  tracer.chargeWrappable(*this);

  // No garbage collection may run from here to the end of this function. Between creating the
  // TracedReference below and linking `object` to its CppgcShim, the traced node exists but
  // nothing in the cppgc object graph reaches it, so a major GC's ResetDeadNodes() would free the
  // node -- zapping it with kTracedHandleFullGCResetZapValue -- while `object` itself stays
  // alive. Marking cannot save the node either: constructing a TracedReference is an initializing
  // store, which V8 deliberately does not black-allocate.
  //
  // The cppgc allocation above (allocateShim()) must stay outside this scope. cppgc reports
  // allocations to V8 only when GC is allowed, and nothing reports them when the scope closes. If
  // it were inside, a loop creating short-lived API objects would never trigger a major GC. Every
  // wrapper also takes an entry in V8's CppHeap pointer table, and only a major GC frees it, so
  // the table would fill and the process would abort with "ExternalEntityTable::AllocateEntry:
  // allocation failed".
  cppgc::subtle::NoGarbageCollectionScope noGcScope(isolate->GetCppHeap()->GetHeapHandle());

  // The C++ Wrappable object must hold a TracedReference to its own JavaScript wrapper, while
  // such a wrapper exists. This way, if the object is reached through C++ again later, we can
  // return the same object to JavaScript.
  //
  // This reference is special: it is marked as "droppable". This tells V8 that we know how to
  // recreate this wrapper on-demand (from the C++ object). This is an optimization: If the
  // application drops all of its direct references to the wrapper, such that object is only
  // reachable implicitly through C++ objects, then V8 can drop the wrapper entirely and have us
  // recreate it later, when JS needs it again.
  //
  // For example, consider a Request object that contains a Headers object. Say the application
  // accesses the Headers briefly, like `request.headers.get("foo")` -- it doesn't keep around a
  // direct reference to the Headers. But it DOES keep around a reference to the Request, and the
  // C++ API object backing the Request keeps a `jsg::Ref<Headers>`. In this case, we do not really
  // need the JavaScript wrapper for `Headers` to stick around. We know we can create a new one if
  // and when it is needed. So we tell V8 that our internal reference is "droppable", so that it
  // will go ahead and drop it in this scenario. (Specifically, v8 calls
  // `EmbedderRootsHandler::ResetRoot()`, which is implemented by our `HeapTracer`, to tell us that
  // it is dropping the wrapper.)
  //
  // Note that there are things that the application might do which actually make it unsafe for us
  // to drop and recreate the wrapper. For example, the application could add a property to the
  // wrapper object itself, like `request.headers.foo = 123`. Later on, when the app accesses
  // `request.headers.foo` again, it expects the property will still be there. But if we dropped
  // our wrapper and recreated it, the property would be gone. Luckily, V8 already handles this
  // for us! V8 knows not to drop our wrapper if the application has done anything with it such
  // that a recreated wrapper would no longer be equivalent.
  this->isolate = isolate;

  shim->wrapper.emplace(isolate, object, v8::TracedReference<v8::Object>::IsDroppable());
  KJ_DASSERT(bool(isContextGlobal) == (static_cast<uint16_t>(tag) == kContextGlobalWrappableTag));
  if (isContextGlobal) {
    // Sets the CppHeapPointer on both the JSGlobalProxy (`object`) and its hidden prototype
    // (the JSGlobalObject), so unwrapping works whichever of the two V8 hands us as a
    // receiver. CHECK-fails inside V8 if `object` is not a JSGlobalProxy.
    v8::Object::WrapGlobal(isolate, object, shim, tag);
    KJ_DASSERT(
        v8::Object::CheckGlobalWrappable(isolate, object, v8::CppHeapPointerTagRange(tag, tag)));
  } else {
    v8::Object::Wrap(isolate, object, shim, tag);
  }

  // Add to the list of Wrappables to force-clean at isolate shutdown. Done after the shim
  // exists, so this Wrappable is never briefly linked-but-wrapperless, which is the state
  // isCondemned() looks for.
  tracer.addWrapper({}, *this);

  if (strongRefcount > 0) {
    strongWrapper.Reset(isolate, object);

    // This object has untraced references, but didn't have a wrapper. That means that any refs
    // transitively reachable through the reference are strong. Now that a wrapper exists, the
    // refs will be traced when the wrapper is traced, so they should be converted to traced
    // references. Performing a visitation pass will update them.
    GcVisitor visitor(*this, kj::none);
    jsgVisitForGc(visitor);
  }
}

void Wrappable::jsgGetMemoryInfo(jsg::MemoryTracker& tracker) const {
  tracker.trackField("cppgcshim", getShim());
}

v8::Local<v8::Object> Wrappable::attachOpaqueWrapper(
    v8::Local<v8::Context> context, bool needsGcTracing) {
  auto isolate = v8::Isolate::GetCurrent();
  auto object =
      jsg::check(IsolateBase::getOpaqueTemplate(isolate)->InstanceTemplate()->NewInstance(context));
  // Don't change the object's prototype or add properties here. Either would give it a map other
  // than the constructor's initial map, and V8 never drops such a wrapper in a scavenge (see
  // JSObject::IsUnmodifiedApiObject()). Every opaque wrapper would then be a scavenge root until
  // the next full GC, along with everything its C++ value keeps alive. The template's prototype
  // shadows `then` instead; see IsolateBase::IsolateBase().
  attachWrapper(isolate, object, needsGcTracing,
      static_cast<v8::CppHeapPointerTag>(kNonResourceWrappableTag));
  return object;
}

kj::Maybe<Wrappable&> Wrappable::tryUnwrapGlobalReceiver(
    v8::Isolate* isolate, v8::Local<v8::Object> object) {
  // In V8 fast API calls the nominal Local<Object> receiver may actually hold undefined.
  if (object.IsEmpty() || !object.As<v8::Value>()->IsObject()) return kj::none;

  auto* shim = tryGetShimWithTag(isolate, object, kContextGlobalWrappableTag);
  if (shim == nullptr) {
    return kj::none;
  }
  // Not shim->resolve(): the shim's wrapper is the JSGlobalProxy, but `object` may be the hidden
  // JSGlobalObject, which shares the same shim.
  KJ_IF_SOME(active, shim->state.tryGet<CppgcShim::Active>()) {
    return *active.wrappable;
  }
  return kj::none;
}

kj::Maybe<Wrappable&> Wrappable::tryUnwrapOpaque(
    v8::Isolate* isolate, v8::Local<v8::Value> handle) {
  if (handle->IsObject()) {
    v8::Local<v8::Object> instance =
        v8::Local<v8::Object>::Cast(handle)->FindInstanceInPrototypeChain(
            IsolateBase::getOpaqueTemplate(isolate));
    if (!instance.IsEmpty()) {
      // The prototype-chain check above accepts exactly our opaque wrappers, which all carry
      // kNonResourceWrappableTag. A tag outside that range therefore means the object's CppHeap
      // handle disagrees with its prototype chain -- an internal invariant violation, which aborts
      // (matching the resource unwrap sites) rather than returning a mistyped pointer for a
      // downstream dynamic_cast to catch.
      return *unwrapFromShimInRangeOrAbort(isolate, instance, kNonResourceWrappableTagRange);
    }
  }

  return kj::none;
}

void reportWrapperTypeMismatch(const std::type_info& expected, const std::type_info& actual) {
  // Only reachable if the wrapper's CppHeap handle has been made to point at an object of the
  // wrong type, which means memory outside this process's control has already been corrupted.
  // Abort: memory is already corrupted, so it isn't safe to go on.
  KJ_LOG(FATAL, "JS wrapper's C++ object is not of the expected type", typeName(expected),
      typeName(actual));
  abort();
}

void reportWrapperIdentityMismatch() {
  KJ_LOG(FATAL, "JS wrapper's CppHeap shim does not own the dispatch receiver");
  abort();
}

void Wrappable::jsgVisitForGc(GcVisitor& visitor) {
  // Nothing; subclasses that need tracing will override.
}

void Wrappable::visitRef(GcVisitor& visitor, kj::Maybe<Wrappable&>& refParent, bool& refStrong) {
  if (visitor.isMakingStrong()) {
    // The Ref has left the object that visited it, so it has no parent until another visits it.
    refParent = kj::none;
    if (!refStrong) {
      addStrongRef();
      refStrong = true;
    }
    return;
  }
  auto& parent = *visitor.parent;

  KJ_IF_SOME(p, refParent) {
    KJ_ASSERT(&p == &parent);
  } else {
    refParent = parent;
  }

  if (isolate == nullptr && parent.isolate != nullptr) {
    // A Ref<T> to an unbound Wrappable implies it has no wrapper.
    isolate = parent.isolate;
    auto& tracer = HeapTracer::getTracer(isolate);
    tracer.addUnwrapped({}, *this);
    tracer.chargeWrappable(*this);
  }

  // Make ref strength match the parent.
  if (parent.strongRefcount > 0 && !parent.hasWrapper()) {
    // This reference should be strong, because the parent has strong refs and does not have its
    // own wrapper that will be traced.

    if (!refStrong) {
      // Ref transitions from weak to strong.
      //
      // This should never happen during a GC pass, since we should only be visiting traced
      // references then.
      KJ_ASSERT(visitor.cppgcVisitor == kj::none);
      addStrongRef();
      refStrong = true;
    }
  } else {
    if (refStrong) {
      // Ref transitions from strong to weak.
      //
      // Note that a Ref can become weak here as part of a GC pass. Specifically, the Ref might
      // have previously been added to an object that already had a JS wrapper before the Ref was
      // added. In this case, we won't detect that the Ref is traced until the next GC pass reaches
      // it.
      refStrong = false;
      removeStrongRef();
    }
  }

  KJ_IF_SOME(cgv, visitor.cppgcVisitor) {
    // We're visiting for the purpose of a GC trace.
    KJ_IF_SOME(shim, getShim()) {
      // Reaching the handle through the weak persistent is safe inside a trace: cppgc clears
      // weak persistents only in MarkerBase::ProcessWeakness(), at the end of the atomic pause
      // and after every Trace() callback has run. So a live wrapper is always visible here, and
      // a null shim means this Wrappable was condemned by an earlier GC -- handled below, since
      // a condemned Wrappable must be traced through transitively just like an unwrapped one.
      cgv.Trace(KJ_ASSERT_NONNULL(shim.wrapper));
    } else {
      // This object doesn't currently have a wrapper, so traces must transitively trace through
      // it. However, as an optimization, we can skip the trace if we've already been traced in
      // this trace pass.
      GcVisitor subVisitor(*this, visitor.cppgcVisitor);
      jsgVisitForGc(subVisitor);
    }
  }
}

void GcVisitor::visit(Data& value) {
  if (!value.handle.IsEmpty()) {
    // Make ref strength match the parent.
    if (keepsHandlesStrong()) {
      // This is directly reachable by a strong ref, or is being made strong, so mark the handle
      // strong.
      KJ_DASSERT(!isMakingStrong() || v8::Locker::IsLocked(strengtheningIsolate));
      value.dropTracedHandle();
    } else {
      // This is only reachable via traced objects, so the handle should be weak, and we should
      // hold a TracedReference alongside it.
      if (value.tracedHandle == kj::none) {
        // Create the TracedReference.
        v8::HandleScope scope(parent->isolate);
        value.tracedHandle =
            v8::TracedReference<v8::Data>(parent->isolate, value.handle.Get(parent->isolate));

        // Set the handle weak.
        value.handle.SetWeak();
      }
    }

    KJ_IF_SOME(c, cppgcVisitor) {
      KJ_IF_SOME(t, value.tracedHandle) {
        c.Trace(t);
      }
    }
  } else if (keepsHandlesStrong()) {
    // The value died, so a GC that did not trace this handle may have freed its traced handle.
    value.dropTracedHandle();
  }
}

void GcVisitor::visit(v8::Global<v8::Value>& strong, v8::TracedReference<v8::Data>& traced) {
  if (strong.IsEmpty()) {
    return;
  }
  // Mirror visit(Data&): make handle strength match the parent.
  //
  // The `parent.wrapper == kj::none` check mirrors the same condition in
  // visit(Data&): even when strongRefcount > 0, if the JS wrapper already
  // exists we must keep the handle in traced mode so cppgc can follow edges
  // from it.  Only when there is no wrapper yet (object not yet exported to JS)
  // does a positive strongRefcount alone justify keeping the handle strong.
  if (keepsHandlesStrong()) {
    // Parent has strong Rust refs and no JS wrapper, or the handle is being made strong — keep
    // handle strong, discard any traced ref.
    KJ_DASSERT(!isMakingStrong() || v8::Locker::IsLocked(strengtheningIsolate));
    if (!traced.IsEmpty()) {
      strong.ClearWeak<void>();
      traced.Reset();
    }
  } else {
    // Parent is only reachable via GC tracing — downgrade to a TracedReference.
    if (traced.IsEmpty()) {
      v8::HandleScope scope(parent->isolate);
      traced.Reset(parent->isolate, strong.Get(parent->isolate));
      strong.SetWeak();
    }
  }

  KJ_IF_SOME(c, cppgcVisitor) {
    if (!traced.IsEmpty()) {
      c.Trace(traced);
    }
  }
}

}  // namespace workerd::jsg
