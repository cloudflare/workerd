// Copyright (c) 2017-2022 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#pragma once
// INTERNAL IMPLEMENTATION FILE
//
// This file defines basic helpers involved in wrapping C++ objects for JavaScript consumption,
// including garbage-collecting those objects.

#include <workerd/jsg/wrappable-tag.h>
#include <workerd/util/strong-bool.h>

#include <cppgc/persistent.h>
#include <v8-context.h>
#include <v8-object.h>
#include <v8-version.h>

#include <kj/common.h>
#include <kj/debug.h>
#include <kj/function.h>
#include <kj/list.h>
#include <kj/refcount.h>
#include <kj/vector.h>

#include <typeinfo>

// Niche value optimization for v8::TracedReference<T>. This teaches kj::Maybe to use
// TracedReference's built-in empty state (IsEmpty()) as the "none" representation, eliminating
// the extra bool + alignment padding that kj::Maybe normally adds. This saves 8 bytes per
// Maybe<TracedReference<T>> instance while preserving full type safety.
namespace kj {
template <typename T>
struct MaybeTraits<v8::TracedReference<T>> {
  static void initNone(v8::TracedReference<T>* ptr) noexcept {
    ctor(*ptr);
  }
  static bool isNone(const v8::TracedReference<T>& ref) noexcept {
    return ref.IsEmpty();
  }
  static constexpr bool noneIsMoveSafe = false;
};
}  // namespace kj

namespace cppgc {
class Visitor;
}

namespace v8 {
class ValueSerializer;
}

namespace workerd::jsg {

// Records a C++ callback address that V8 can find in the heap, so that a startup snapshot can
// serialize it; a no-op unless the isolate is preparing one (IsolateBase in setup.h).
void isolateRegisterExternalReference(v8::Isolate* isolate, intptr_t addr);

WD_STRONG_BOOL(IsContextGlobal);

// The ContextPointerSlot enum defines the embedder slots we use in v8::Context for
// storing pointers to various important objects.
enum class ContextPointerSlot : int {
  // Pointer slot 0 is special and should never be used by us.
  RESERVED = 0,
  MODULE_REGISTRY = 1,
  EXTENDED_CONTEXT_WRAPPER = 2,
  VIRTUAL_FILE_SYSTEM = 3,
  BOOTSTRAP_STATE = 4,
  // Keep the MAX_POINTER_SLOT as the last entry and always set to
  // to the highest value of the other entries. We use this to
  // ensure that the highest used index is always initialized in
  // every context we create without having to update the specific
  // callsites whenever we add a new slot. We can just make the
  // change here.
  MAX_POINTER_SLOT = BOOTSTRAP_STATE,
};

// Local<Data> embedder data slots, read and written by getContextDataSlot() and
// setContextDataSlot() below — a distinct API from the slots above.
// Indices start past MAX_POINTER_SLOT so the two slot kinds never
// collide in the underlying embedder-data array.
// Unlike ContextPointerSlot, these slots hold V8 objects rather than external
// pointers.
enum class ContextDataSlot : int {
  // One slot per decorated console method, holding that method's original v8 function directly.
  // MUST stay consecutive and ordered to match the kConsoleMethods table in worker.c++.
  CONSOLE_ORIGINAL_DEBUG = static_cast<int>(ContextPointerSlot::MAX_POINTER_SLOT) + 1,
  CONSOLE_ORIGINAL_ERROR = CONSOLE_ORIGINAL_DEBUG + 1,
  CONSOLE_ORIGINAL_INFO = CONSOLE_ORIGINAL_DEBUG + 2,
  CONSOLE_ORIGINAL_LOG = CONSOLE_ORIGINAL_DEBUG + 3,
  CONSOLE_ORIGINAL_WARN = CONSOLE_ORIGINAL_DEBUG + 4,

  // The highest ContextDataSlot; update it when adding a slot.
  MAX_DATA_SLOT = CONSOLE_ORIGINAL_WARN,
};

// V8 does not grow a context's embedder-data array, so the V8 build must size it
// (v8_embedder_data_array_size) to hold every slot.
static_assert(static_cast<int>(ContextDataSlot::MAX_DATA_SLOT) < V8_EMBEDDER_DATA_ARRAY_SIZE);

// Returns the slot holding the saved original of the i'th decorated console method, counting
// in kConsoleMethods order from CONSOLE_ORIGINAL_DEBUG.
constexpr ContextDataSlot consoleOriginalSlot(size_t i) {
  return static_cast<ContextDataSlot>(
      static_cast<int>(ContextDataSlot::CONSOLE_ORIGINAL_DEBUG) + static_cast<int>(i));
}

inline void setContextDataSlot(
    v8::Local<v8::Context> context, ContextDataSlot slot, v8::Local<v8::Data> value) {
  context->SetEmbedderDataV3(static_cast<int>(slot), value);
}

inline v8::Local<v8::Data> getContextDataSlot(
    v8::Local<v8::Context> context, ContextDataSlot slot) {
  return context->GetEmbedderDataV2(static_cast<int>(slot));
}

inline void setAlignedPointerInEmbedderData(
    v8::Local<v8::Context> context, ContextPointerSlot slot, void* ptr) {
  // The type tag is a small integer that should be different for every pointer
  // type to avoid type confusion attacks.  We just use the slot index for now,
  // since we have a different pointer type for each slot.
  KJ_DASSERT(slot != ContextPointerSlot::RESERVED, "Attempt to use reserved embedder data slot.");
  context->SetAlignedPointerInEmbedderDataV2(
      static_cast<int>(slot), ptr, static_cast<v8::EmbedderDataTypeTag>(slot));
}

template <typename T>
kj::Maybe<T&> getAlignedPointerFromEmbedderData(
    v8::Local<v8::Context> context, ContextPointerSlot slot) {
  KJ_DASSERT(slot != ContextPointerSlot::RESERVED, "Attempt to use reserved embedder data slot.");
  void* ptr = context->GetAlignedPointerFromEmbedderData(
      static_cast<int>(slot), static_cast<v8::EmbedderDataTypeTag>(slot));
  if (ptr == nullptr) return kj::none;
  return *reinterpret_cast<T*>(ptr);
}

class MemoryTracker;

using kj::uint;

class GcVisitor;
class HeapTracer;
class Lock;
class Object;
class Wrappable;  // Forward declaration for WeakRefAnchor.

// Shared alive/dead flag for weak references to Wrappable objects. Allocated lazily in
// Wrappable when a weak reference is first requested via getOrCreateWeakRefAnchor().
// Automatically invalidated in Wrappable's destructor, so derived types never need to
// manage invalidation.
//
// The anchor itself does NOT store the target pointer — each jsg::WeakRef<T> stores its
// own typed T* alongside a reference to this anchor. This avoids downcasting from the
// privately-inherited Wrappable base class.
class WeakRefAnchor final: public kj::Refcounted {
 public:
  bool isAlive() const {
    return alive;
  }

 private:
  bool alive = true;

  void invalidate() {
    alive = false;
  }

  friend class Wrappable;
};

// Base class for C++ objects which can be "wrapped" for JavaScript consumption. A JavaScript
// "wrapper" object is created, and then the JS wrapper and C++ Wrappable are "attached" to each
// other via attachWrapper().
//
// A Wrappable instance does not necessarily have a wrapper attached. E.g. for JSG_RESOURCE
// types, wrappers are allocated lazily when the object first gets passed into JavaScript.
//
// Wrappable is refcounted via kj::Refcounted. When a JavaScript wrapper exists, it counts as
// a reference, keeping the object alive. When the JS object is garbage-collected, this
// reference is dropped, freeing the C++ object (unless other references exist).
//
// Wrappable also maintains a *second* reference count on the wrapper itself. While the second
// refcount is non-zero, the wrapper (the JavaScript object) will not be allowed to be
// garbage-collected, even if there are no references to it from other JS objects. This is
// important if the C++ object may be re-exported to JavaScript in the future and needs to have
// the same identity at that point (including maintaining any monkey-patches that the script
// may have applied to it previously).
//
// For resource types, this wrapper refcount counts the number of Ref<T>s that point to the
// Wrappable and are not visible to GC tracing.
class Wrappable: public kj::Refcounted {
 public:
  ~Wrappable() noexcept(false) {
    // Invalidate all outstanding jsg::WeakRef<T>s before any derived state is accessed again.
    // This is safe in single-threaded JSG context because no other code can call tryGet() during
    // the destructor call chain.
    KJ_IF_SOME(a, weakRefAnchor) {
      a->invalidate();
    }
    if (link.isLinked()) {
      unlinkFromTracer();
    }
  }

  // Number of internal fields in a wrapper object. The one field is never written, so it holds
  // undefined. It is there because V8's ValueSerializer hands objects with internal fields to the
  // serializer delegate, and the C++ and Rust serializers tell API objects from plain ones by
  // InternalFieldCount().
  //
  // Nothing is stored in an internal field. The pointer back to the C++ Wrappable lives only in
  // V8's CppHeap pointer table, reached via the CppgcShim (see attachWrapper / unwrapFromShim), so
  // dispatch and GC lifetime are tied to the same pointer. A wrapper is recognized by that
  // pointer's tag (see tryUnwrapWorkerdApiObject()). An aligned pointer in an internal field would
  // also cost a CppHeap allocation and a CppHeap pointer table entry per wrapper.
  static constexpr int INTERNAL_FIELD_COUNT = 1;

  // kFirstObjectWrappableTag is the first embedder-assignable wrappable tag. It is valid in both
  // sandbox configurations (workerd uses a single tag consistently for all of its objects).
  static constexpr v8::CppHeapPointerTag WRAPPABLE_TAG =
      v8::CppHeapPointerTag::kFirstObjectWrappableTag;

  // The C++ JSG Wrappable that `object` wraps, or nullptr if `object` is not a JSG-shaped API
  // wrapper or wraps a Rust resource. For call sites that don't know the object's type; see
  // unwrapFromShim() for the ones that do. Aborts if `object` is an API wrapper with
  // INTERNAL_FIELD_COUNT internal fields but no CppHeap handle (in-sandbox corruption or a JSG
  // bug; every production path that builds such a wrapper attaches it before JS can reach it).
  static Wrappable* tryUnwrapWorkerdApiObject(v8::Isolate* isolate, v8::Local<v8::Object> object);

  // The Wrappable of the Rust JSG resource that `object` wraps, or nullptr if `object` is not a
  // JSG-shaped API wrapper or wraps a C++ JSG object. Like tryUnwrapWorkerdApiObject(), for call
  // sites that don't know the object's type.
  static Wrappable* tryUnwrapRustApiObject(v8::Isolate* isolate, v8::Local<v8::Object> object);

  // Does a live JS wrapper currently exist for this Wrappable?
  //
  // False both before the first attachWrapper() and after detachWrapper(), and also during the
  // window in which a major GC has collected the wrapper but the deferred ~CppgcShim has not run
  // yet -- see isCondemned().
  bool hasWrapper() const {
    return weakShim.Get() != nullptr;
  }

  // True when a completed major GC collected this Wrappable's wrapper and cleared `weakShim`,
  // but the ~CppgcShim that will release this Wrappable has not run yet. The Wrappable is still
  // alive and its weak-ref anchor still reports alive, yet it is doomed: the shim holds the last
  // reference to it, and the shim's destructor is only deferred, not cancelled.
  //
  // A Wrappable is a member of HeapTracer::wrappers exactly between attachWrapper() and
  // detachWrapper(), so being in that list while having no wrapper isolates precisely the case
  // where cppgc nulled `weakShim` behind our back. That membership test is load-bearing, because
  // a null `weakShim` has two producers: cppgc on major GC (this case), and detachWrapper() itself
  // -- including the minor-GC path, where V8 drops a droppable wrapper while the Wrappable lives
  // on.
  bool isCondemned() const {
    return linkedInWrappers && !hasWrapper();
  }

  // Invalidate all outstanding jsg::WeakRef<T>s pointing at this Wrappable. Called lazily from
  // WeakRef::tryAddRef() when a condemned Wrappable is detected; ~Wrappable() performs the same
  // invalidation for ordinary destruction. Deliberately NOT called from detachWrapper(): that
  // also runs when V8 drops an unmodified droppable wrapper via ResetRoot() and at isolate
  // shutdown, while the Wrappable remains alive and usable — a WeakRef tracks Wrappable
  // lifetime, not wrapper lifetime.
  void invalidateWeakRefs() {
    KJ_IF_SOME(a, weakRefAnchor) {
      a->invalidate();
    }
  }

  // Act on a condemned Wrappable (see isCondemned()): invalidate outstanding weak refs and bump
  // the isolate's condemned counter (see HeapTracer::getCondemnedWrapperCount()). Called from
  // WeakRef::tryAddRef(), which must refuse to promote such a Wrappable.
  inline void condemn();

  void addStrongRef();
  void removeStrongRef();

 protected:
  // addStrongRef() for a Wrappable that was just made. It has no wrapper and has never been
  // traced, so everything it references is strong already and there is nothing to visit.
  void addFirstStrongRef() {
    strongRefcount = 1;
  }

 public:
  uint getStrongRefcount() const {
    return strongRefcount;
  }

  // Called by jsg::Ref<T> to ensure that its Wrappable is destroyed under the isolate lock.
  // `ownSelf` keeps the raw `self` pointer valid -- they are passed separately because Wrappable is
  // a private base class of the object.
  void maybeDeferDestruction(bool strong, kj::Own<void> ownSelf, Wrappable* self);

  v8::Local<v8::Object> getHandle(v8::Isolate* isolate);

  // This Wrappable's JS wrapper, or null if none currently exists. Reaches the handle through
  // `weakShim`, so a wrapper the GC has already collected reads as absent rather than as a
  // zapped handle.
  kj::Maybe<v8::Local<v8::Object>> tryGetHandle(v8::Isolate* isolate);

  // The isolate this Wrappable is bound to (see `isolate`), or null if it is unbound.
  v8::Isolate* getIsolate() const {
    return isolate;
  }

  // Visits a Ref<T> pointing at this Wrappable. `refParent` and `refStrong` are the members of
  // `Ref<T>`, and this method is invoked on the object the ref points at. (This avoids the need
  // to templatize the implementation of this method.)
  void visitRef(GcVisitor& visitor, kj::Maybe<Wrappable&>& refParent, bool& refStrong);

  // Attach to a JavaScript object. This increments the Wrappable's refcount until `object`
  // is garbage-collected (or unlink() is called).
  //
  // The object MUST have exactly INTERNAL_FIELD_COUNT internal field slots, which stay empty; the
  // C++ object pointer is stored in V8's CppHeap pointer table rather than an internal field.
  //
  // If `needsGcTracing` is true, then the virtual method jsgVisitForGc() will be called to
  // perform GC tracing. If false, the method is never called (may be more efficient, if the
  // method does nothing anyway).
  //
  // `tag` is the per-type CppHeapPointerTag identifying the wrapped object's type. It is stored
  // in V8's CppHeap pointer table (via Object::Wrap) and range-checked at unwrap time to reject
  // type-confused handles. Resource types pass their own tag (TypeWrapper::wrappableTag<T>());
  // non-resource wrappables (functions, opaque wrappers) pass kNonResourceWrappableTag.
  //
  // If `isContextGlobal` is IsContextGlobal::YES, `object` must be a context's JSGlobalProxy
  // (context->Global()) and `tag` must be kContextGlobalWrappableTag; the cppgc wrappable is then
  // set via v8::Object::WrapGlobal() on both the proxy and its hidden prototype (the
  // JSGlobalObject).
  void attachWrapper(v8::Isolate* isolate,
      v8::Local<v8::Object> object,
      bool needsGcTracing,
      v8::CppHeapPointerTag tag,
      IsContextGlobal isContextGlobal = IsContextGlobal::NO);

  // If `object` is a live context global (the JSGlobalProxy or its hidden JSGlobalObject) that
  // was attached via attachWrapper(..., IsContextGlobal::YES), returns the attached Wrappable.
  // Returns kj::none for any other object.
  static kj::Maybe<Wrappable&> tryUnwrapGlobalReceiver(
      v8::Isolate* isolate, v8::Local<v8::Object> object);

  // Attach an empty, null-prototype object as the wrapper.
  v8::Local<v8::Object> attachOpaqueWrapper(v8::Local<v8::Context> context, bool needsGcTracing);

  // If `handle` was originally returned by attachOpaqueWrapper(), return the Wrappable it wraps.
  // Otherwise, return nullptr.
  static kj::Maybe<Wrappable&> tryUnwrapOpaque(v8::Isolate* isolate, v8::Local<v8::Value> handle);

  // If this is a `jsg::Object`, return it, otherwise null. `Object` inherits `Wrappable`
  // privately, which makes it impossible to `dynamic_cast` from a `Wrappable` to an `Object` (or
  // to any of its subclasses); this hands the caller a pointer it can cast from. Named with the
  // `jsg` prefix because it pollutes the namespace of JSG_RESOURCE types.
  virtual Object* jsgTryGetObject() {
    return nullptr;
  }

  // Perform GC visitation. This is named with the `jsg` prefix because it pollutes the
  // namespace of JSG_RESOURCE types.
  virtual void jsgVisitForGc(GcVisitor& visitor);

  virtual kj::StringPtr jsgGetMemoryName() const {
    KJ_UNIMPLEMENTED("jsgGetTypeName is not implemented. "
                     "It must be overridden by subclasses");
  }

  virtual size_t jsgGetMemorySelfSize() const {
    KJ_UNIMPLEMENTED("jsgGetMemorySelfSize is not implemented. "
                     "It must be overridden by subclasses");
  }

  virtual void jsgGetMemoryInfo(jsg::MemoryTracker& tracker) const;

  virtual bool jsgGetMemoryInfoIsRootNode() const {
    return strongRefcount > 0;
  }

  virtual v8::Local<v8::Object> jsgGetMemoryInfoWrapperObject(v8::Isolate* isolate) {
    KJ_IF_SOME(handle, tryGetHandle(isolate)) {
      return handle;
    }
    return v8::Local<v8::Object>();
  }

  // Detaches the wrapper from V8 and returns the reference that V8 had previously held.
  // (Typically, the caller will ignore the return value, thus dropping the reference.)
  kj::Own<Wrappable> detachWrapper(bool shouldFreelistShim);

  // Given a JS wrapper object, unwrap it back to its Wrappable, requiring that the object's tag
  // (stored in V8's CppHeap pointer table by attachWrapper) lies within `tagRange`. Returns
  // nullptr if the object was never wrapped or its tag is outside the range (i.e. a handle of
  // another type). Dispatch goes through the CppgcShim's owning reference, so the pointer
  // returned is always the lifetime-correct one. `object` must be an API wrapper
  // (`IsApiWrapper()`): Object::Unwrap reads its CppHeap pointer slot without checking.
  static Wrappable* unwrapFromShim(
      v8::Isolate* isolate, v8::Local<v8::Object> object, v8::CppHeapPointerTagRange tagRange);

  // Like unwrapFromShim(), but accepts any JSG wrappable tag. For call sites that have already
  // established the object's type by another means (a prototype-chain check, or a dynamic-type
  // lookup) and only need the pointer.
  // Returns nullptr if the object was never wrapped.
  static Wrappable* unwrapFromShimAnyType(v8::Isolate* isolate, v8::Local<v8::Object> object);

  // Unwrap an object already known to be one of our wrappers (the caller has done a prototype-chain
  // check for `tagRange`'s type), requiring its stored tag to fall within `tagRange`, and abort if
  // it does not.
  //
  // The prototype-chain check the caller performed accepts exactly the objects whose own map was
  // built from this type's template -- i.e. genuine, JSG-wrapped instances of the type or a
  // subclass, all of whose tags fall in `tagRange`. The only way to reach here with an out-of-range
  // tag is therefore a wrapper whose CppHeap handle or shim tag is inconsistent, which is an
  // internal invariant violation. We abort so it is surfaced rather than silently ignored;
  // returning a pointer would give the caller the wrong type, and returning "not found" would
  // hide the problem.
  //
  // The range check is done in C++ (after unwrapping with the full JSG tag range) rather than by
  // passing `tagRange` to Object::Unwrap, because a checked V8 build turns a narrow-range miss into
  // its own fatal DCHECK before returning, producing a different crash than the abort here.
  static Wrappable* unwrapFromShimInRangeOrAbort(
      v8::Isolate* isolate, v8::Local<v8::Object> object, v8::CppHeapPointerTagRange tagRange);

  // Override in subclasses with state that must survive a V8 startup snapshot. Must return a deep,
  // isolate-independent copy: no V8 handles, no IoContext/IO refs, and no jsg::Ref<T> members
  // except to a fresh object the copy owns, which has never been wrapped and so belongs to no
  // isolate (a WrappedBinding's copy of its Fetcher, for example). A
  // kj::none result marks the type as not transferable; a snapshot whose context reaches such a
  // wrapper is rejected (see IsolateBase::createSnapshotBlob()). Stateless types do not override
  // this: they set Object::jsgSnapshotStateless instead, and the snapshot records only their tag.
  //
  // Called twice per transferred object: once in the zygote, on the live original (under the
  // isolate lock, with its wrapper still attached), to produce the copy stored in the
  // SnapshotArtifact; then once per worker started from that snapshot, on the stored copy, to
  // produce the object attached to the restored wrapper.
  //
  // Must not throw. In the zygote an exception only fails the snapshot, and the Worker starts
  // without one. In a worker started from the snapshot the second call runs inside
  // jsg::Isolate::newContext(), outside the Worker constructor's error handling, so an exception
  // fails the Worker's startup instead.
  virtual kj::Maybe<kj::Own<Wrappable>> snapshotClone() const {
    return kj::none;
  }

  // Writes this object's resource to `ser`, its tag first, if its type is serializable: for a
  // Wrappable whose type C++ JSG's TypeWrapper doesn't know, the resource of a Rust JSG resource
  // (src/rust/jsg/ser.rs). Returns Just(true) once written, Just(false) if the type is not
  // serializable, or Nothing if writing threw, with the exception pending. C++ resources serialize
  // through the TypeWrapper instead, and don't override this.
  //
  // Called by Serializer::writeApiObject() under the isolate lock, with a context entered, from
  // V8's serializer, which a nested value written to `ser` re-enters.
  virtual v8::Maybe<bool> serializeForeign(v8::Isolate* isolate, v8::ValueSerializer& ser) {
    return v8::Just(false);
  }

  // The other JSG objects this one holds a jsg::Ref to whose identity JavaScript can observe, such
  // as Crypto's `subtle`. Called in the zygote on the live original, with every wrapper still
  // attached. A restored instance is built afresh (by its type's constructor or snapshotClone()),
  // so on its own it would refer to new objects rather than to the ones behind the restored
  // wrappers; a Worker started from the snapshot passes snapshotRelink() those instead. Must not
  // throw or allocate on the V8 or cppgc heap.
  virtual kj::Array<const Wrappable*> snapshotReferences() const {
    return nullptr;
  }

  // In a Worker started from a snapshot, once every restored wrapper is linked: one entry per
  // entry snapshotReferences() returned in the zygote, the restored instance behind that object's
  // wrapper, or nullptr when the snapshot carried no wrapper for it (keep what this instance has).
  // Runs under the isolate lock with the new context entered. Must not throw.
  virtual void snapshotRelink(kj::ArrayPtr<Wrappable* const> restored) {}

  // In a Worker started from a snapshot, once the embedder has populated the restored context's
  // embedder-data slots (IsolateBase::notifySnapshotContextReady()): lets a restored instance
  // bind state that lives on the context and so was not available to snapshotClone(), which runs
  // before the context exists. Called with the context entered, on every object with a live
  // wrapper. Must not throw, attach or detach wrappers, or allocate on the V8 or cppgc heap.
  virtual void snapshotContextReady(Lock& js) {}

  // Unwrap any object whose stored tag is exactly `tag`. Returns kj::none for every other object:
  // one that was never wrapped, or a wrapper of another type. Unlike unwrapFromShimInRangeOrAbort(),
  // this needs no prior knowledge of the object, so a mismatch is an answer, not an invariant
  // violation. Creates no handles, so fast API callbacks can use it.
  static kj::Maybe<Wrappable&> tryUnwrapFromShimWithTag(
      v8::Isolate* isolate, v8::Local<v8::Object> object, uint16_t tag);

  // Called by HeapTracer when V8 tells us that it found a reference to this object.
  void traceFromV8(cppgc::Visitor& cppgcVisitor);

 private:
  class CppgcShim;

  // The shim of a wrapper whose stored tag is exactly `tag`, or null for any other object. The
  // caller must know `object` is an API wrapper; see tryUnwrapFromShimWithTag().
  static CppgcShim* tryGetShimWithTag(
      v8::Isolate* isolate, v8::Local<v8::Object> object, uint16_t tag);

  // The shim owning this Wrappable's wrapper handle, or null when no live wrapper exists.
  // Downcasts `weakShim`; see its comment for why that is stored as the cppgc base type.
  kj::Maybe<CppgcShim&> getShim() const;

  // The body of detachWrapper(), taking the shim explicitly. ~CppgcShim must use this: on the
  // major-GC path cppgc has already cleared `weakShim`, so getShim() would find nothing.
  kj::Own<Wrappable> detachFromShim(CppgcShim& shim, bool shouldFreelistShim);

  // The cppgc shim owning this Wrappable's JS wrapper, or null when no live wrapper exists.
  //
  // The wrapper handle itself lives in the shim, not here. The wrapper is created lazily when the
  // Wrappable is first exported to JavaScript; until then this is null.
  //
  // If the wrapper is "unmodified" from its original creation state, then V8 may choose to
  // collect it even when the Wrappable could still technically be reached from C++. The idea here
  // is that if the Wrappable is returned to JavaScript again later, the wrapper can be
  // reconstructed at that time. However, if the wrapper is modified by the application (e.g.
  // monkey-patched with a new property), then collecting and recreating it won't work. The logic
  // to decide if a wrapper has been "modified" is internal to V8 and baked into its use of
  // EmbedderRootsHandler.
  //
  // The reference is weak so that the GC, not us, decides when it goes away. When a major GC
  // collects the wrapper, cppgc nulls this in MarkerBase::ProcessWeakness() -- during the same
  // atomic pause that zaps the wrapper's traced node, and long before the deferred ~CppgcShim
  // runs. Every reader therefore observes "no wrapper" as soon as the GC knows it, instead of
  // reaching a zapped handle through a bare pointer.
  //
  // Declared as the cppgc base type because CppgcShim is defined in wrappable.c++ while
  // cppgc::WeakPersistent needs a complete type. Only CppgcShim instances are ever stored here;
  // getShim() does the downcast.
  cppgc::WeakPersistent<v8::Object::Wrappable> weakShim;

  // Whenever there are non-GC-traced references to this Wrappable (i.e. from other C++ objects,
  // i.e. strongRefcount > 0) and a wrapper exists, `strongWrapper` contains a copy of the wrapper
  // handle, to force the wrapper to stay alive. Otherwise, `strongWrapper` is empty.
  v8::Global<v8::Object> strongWrapper;

  // The isolate this Wrappable is bound to: set when a wrapper is first attached, or when a
  // parent bound to an isolate first visits a Ref<T> to it, and cleared by isolate teardown. A
  // bound Wrappable must be destroyed under the isolate lock (see maybeDeferDestruction()).
  v8::Isolate* isolate = nullptr;

  // How many strong Ref<T>s point at this Wrappable, forcing its wrapper to stay alive even if
  // GC tracing doesn't find it?
  //
  // Whenever the value of the boolean expression (strongRefcount > 0 && !hasWrapper()) changes, a
  // GC visitation is needed to update all outgoing refs. The four places that can change it --
  // attachWrapper(), detachWrapper(), addStrongRef() and removeStrongRef() -- each run one.
  // addFirstStrongRef() changes it too, but only for a Wrappable that was just made, whose refs
  // are all strong already.
  //
  // cppgc clearing `weakShim` behind our back does not count, and needs no visitation: clearing
  // requires the wrapper to have been collected, which requires `strongWrapper` to be empty (see
  // the assert in ~CppgcShim), which means strongRefcount is 0 -- so the expression is false both
  // before and after. In other words, a wrapper can only be condemned while strongRefcount == 0.
  uint strongRefcount = 0;

  // The bytes HeapTracer::chargeWrappable() charged to this isolate's external memory, or 0 if
  // none. Stored because ~Wrappable() runs after the subclass destructors, when
  // jsgGetMemorySelfSize() no longer reports the subclass's size. 16 bits, so that it fits in the
  // padding after `strongRefcount`; shallow sizes are far smaller.
  uint16_t accountedBytes = 0;

  // Whether `link` is in `HeapTracer::wrappers` rather than `HeapTracer::unwrapped`.
  bool linkedInWrappers = false;

  // While bound to an isolate, the Wrappable is a member of one of its HeapTracer's lists:
  // `wrappers` from attachWrapper() to detachWrapper(), and `unwrapped` otherwise, so that
  // isolate teardown can unbind every Wrappable that outlives it.
  kj::ListLink<Wrappable> link;

  // Removes this Wrappable from its HeapTracer's list. Called by the destructor.
  void unlinkFromTracer();

  // Lazy-allocated shared state for jsg::WeakRef<T>. Zero overhead for Wrappables that never
  // have weak references taken. Created on first call to getOrCreateWeakRefAnchor().
  kj::Maybe<kj::Rc<WeakRefAnchor>> weakRefAnchor;

  // Returns (or creates) the shared WeakRefAnchor for this Wrappable. Used by
  // Ref<T>::getWeakRef().
  kj::Rc<WeakRefAnchor> getOrCreateWeakRefAnchor() {
    KJ_IF_SOME(a, weakRefAnchor) {
      return a.addRef();
    }
    auto a = kj::rc<WeakRefAnchor>();
    weakRefAnchor = a.addRef();
    return a;
  }

  friend class Object;
  friend class GcVisitor;
  friend class HeapTracer;
  friend class MemoryTracker;
  template <typename>
  friend class Ref;
};

// Builds the instance a restored wrapper of a stateless type is attached to when a worker starts
// from a V8 startup snapshot: the type's `Lock&` constructor when it has one, otherwise its default
// constructor. Runs under the isolate lock before the context exists; see
// Object::jsgSnapshotStateless and TypeWrapper::snapshotRecreateFnFor().
using SnapshotRecreateFn = kj::Own<Wrappable> (*)(Lock&);

// For historical reasons, this is actually implemented in setup.c++.
class HeapTracer: public v8::EmbedderRootsHandler {
 public:
  explicit HeapTracer(v8::Isolate* isolate);

  ~HeapTracer() noexcept {
    // Destructor has to be noexcept because it inherits from a V8 type that has a noexcept
    // destructor.
    KJ_IREQUIRE(isolate == nullptr, "you must call HeapTracer.destroy()");
  }

  // Call under isolate lock when shutting down isolate.
  void destroy();

  static HeapTracer& getTracer(v8::Isolate* isolate);

  // Returns true if the current thread is currently executing the destructor of a CppgcShim
  // object, which implies that we are collecting unreachable objects.
  static bool isInCppgcDestructor();

  // Move `wrappable`, which is bound to this tracer's isolate, between `wrappers` and
  // `unwrapped`. addWrapper() also takes a Wrappable that is in neither list yet.
  void addWrapper(kj::Badge<Wrappable>, Wrappable& wrappable);
  void removeWrapper(kj::Badge<Wrappable>, Wrappable& wrappable);
  // Adds a Wrappable that a GC visit has just bound to this tracer's isolate to `unwrapped`.
  void addUnwrapped(kj::Badge<Wrappable>, Wrappable& wrappable);

  // Detaches every wrapper, and unbinds every Wrappable from the isolate, so that one that
  // outlives the isolate does not use it. Call under the isolate lock when shutting it down.
  void clearWrappers();

  // Calls `fn` for every Wrappable in `wrappers`, i.e. every one that currently has a V8 wrapper
  // in this isolate, with its CppgcShim and the shim's CppHeapPointerTag. Startup-snapshot
  // preparation only: the one caller is WrappablesSerializeMetadata::recordLiveWrappables().
  //
  // The caller holds the isolate lock. The references are valid only for the duration of the
  // call: `fn` must not attach or detach wrappers (the list is being iterated) and must not
  // allocate on the V8 or cppgc heap, since a GC drops collected wrappers from the list. What
  // `fn` may keep past the call is the shim's address, the key under which V8 later reports the
  // wrapper to the API-wrapper serializer, provided `fn` also roots the shim (a
  // cppgc::Persistent): destroyLiveWrappableInstances() retires shims instead of freelisting
  // them, so a retired shim is never handed out again, but one that no wrapper reaches any more
  // is swept by the next major GC, and a shim allocated afterwards can take its address.
  void forEachLiveWrapper(
      kj::FunctionParam<void(Wrappable&, v8::Object::Wrappable& shim, v8::CppHeapPointerTag tag)>
          fn);

  // Detach the V8 wrapper from every live Wrappable and release the wrapper's ownership share,
  // destroying each Wrappable whose last owner that was. Startup-snapshot preparation only: the
  // zygote never runs again, and the destructors reset every member handle (jsg::Data, V8Ref,
  // jsg::Function, raw v8::Global) that CreateBlob's global-handle check would otherwise reject.
  void destroyLiveWrappableInstances();

  // Whether allocateShim() may take a shim from the freelist: not under gc-stress, and not once it
  // has reused kMaxShimReusesPerMajorGc since the last major GC.
  bool mayReuseShims() const;
  void addToFreelist(Wrappable::CppgcShim& shim);
  Wrappable::CppgcShim* allocateShim(Wrappable& wrappable, v8::CppHeapPointerTag tag);
  void clearFreelistedShims();

  // GC epilogue: detaches the wrappers that ResetRoot() queued during the collection, which
  // destroys each Wrappable whose wrapper was its last owner. Those destructors must not allocate
  // on the V8 heap or the CppHeap; see the definition.
  void detachDroppedWrappers();

  // Startup-snapshot load. Allocates the CppgcShim that will back `instance`'s restored wrapper
  // ahead of Context::New(): the deserializer callback that links wrapper and shim runs under V8's
  // DisallowGarbageCollection and must not allocate. `instance` is a fresh, never-wrapped object
  // built from the SnapshotArtifact (a stateless type's default construction or a stateful type's
  // snapshotClone()). The shim owns it from here on, and the returned Persistent is the only root
  // keeping it alive until linkRestoredWrapper().
  cppgc::Persistent<v8::Object::Wrappable> allocateShimForSnapshotRestore(
      kj::Own<Wrappable> instance, v8::CppHeapPointerTag tag);

  // Links a deserialized wrapper object to a shim from allocateShimForSnapshotRestore(): writes the
  // CppHeap pointer, creates the traced handle and completes the Wrappable's attach bookkeeping.
  // Allocates nothing on either GC heap, so it is callable from a DeserializeAPIWrapperCallback.
  // Does not throw; callers validate the slot first.
  void linkRestoredWrapper(v8::Object::Wrappable& shim, v8::Local<v8::Object> wrapper);

  static void substituteCppgcShimForTest(
      v8::Isolate* isolate, v8::Local<v8::Object> target, v8::Local<v8::Object> source);

  // External memory accounting for Wrappables.
  //
  // V8 sees a Wrappable only as its small CppgcShim, so garbage made of API objects gives it no
  // reason to run a major GC. Each Wrappable is charged its shallow size (jsgGetMemorySelfSize())
  // when first bound to this isolate and released when destroyed, both under the isolate lock, so
  // the total is a plain integer. The total is always kept, so getChargedWrappableBytes() can be
  // observed before anything depends on it; only with the WRAPPABLE_EXTERNAL_MEMORY autogate is it
  // reported to V8.
  //
  // Neither charging nor releasing calls into V8: both can happen during a GC, and reporting
  // external memory can run a full GC synchronously, which must not happen in the middle of
  // attaching a wrapper. IsolateBase::applyDeferredActions() calls flushExternalMemory() each time
  // the isolate lock is taken, and it reports the total once it has moved by
  // kExternalMemoryFlushBytes.
  void chargeWrappable(Wrappable& wrappable);
  void releaseWrappable(Wrappable& wrappable);
  void flushExternalMemory();

  static constexpr int64_t kExternalMemoryFlushBytes = 64 * 1024;

  // The shallow size of every Wrappable currently bound to this isolate, whether or not it has
  // been reported to V8.
  int64_t getChargedWrappableBytes() const {
    return reportedWrappableBytes + unreportedWrappableBytes;
  }

  // The Wrappable bytes this isolate has reported to V8 as external memory, and so included in
  // v8::Isolate::GetExternalMemory(). An embedder that enforces a memory limit from
  // GetExternalMemory() can subtract these to leave them out of the limit.
  int64_t getReportedWrappableBytes() const {
    return reportedWrappableBytes;
  }

  int64_t getUnreportedWrappableBytesForTest() const {
    return unreportedWrappableBytes;
  }

  // Every wrapper takes an entry in V8's CppHeap pointer table, and only a major GC frees the entry
  // of a wrapper collected since. A fresh shim is a cppgc allocation, which moves V8 towards that
  // major GC; a freelisted one is not. So that a loop of wrappers that die young cannot reuse shims
  // until the table fills and the process aborts, allocateShim() reuses at most this many shims
  // between two major GCs, and allocates fresh ones after that. A million dead entries are 8 MB of
  // a table that holds tens of millions.
  static constexpr uint32_t kMaxShimReusesPerMajorGc = 1u << 20;

  void setMaxShimReusesPerMajorGcForTest(uint32_t max) {
    maxShimReusesPerMajorGc = max;
  }

  uint32_t getShimReusesSinceMajorGcForTest() const {
    return shimReusesSinceMajorGc;
  }

  uint64_t getFreshShimAllocationsForTest() const {
    return freshShimAllocations;
  }

 private:
  // Returns the head slot of the intrusive freelist for `tag`. The slot has a stable address (it
  // lives in the fixed-size freelistedShimsByTag array), so freelisted shims may point back to it.
  kj::Maybe<Wrappable::CppgcShim&>& freelistHeadFor(v8::CppHeapPointerTag tag);

 public:
  // Number of times WeakRef::tryAddRef() has detected a condemned target in this isolate, i.e.
  // the number of times the dangling-wrapper hazard has actually been caught rather
  // than merely guarded against.
  //
  // This exists so that the regression test can assert it reached the hazard. The window is
  // only reachable under a *natural* major GC: a forced GC (v8::Isolate::
  // RequestGarbageCollectionForTesting, and hence --gc-stress) sweeps atomically, so cppgc
  // runs ~CppgcShim inside the GC and no deferred window exists to observe. That makes the
  // test inherently probabilistic, and without this counter a pass would be
  // indistinguishable from never having exercised the code path at all.
  //
  // Not test-only: the increment sits on an already-cold path (a WeakRef promotion that is
  // about to fail), so it costs nothing in production, and the count is useful for
  // diagnosing how often this occurs in the wild.
  uint64_t getCondemnedWrapperCount() const {
    return condemnedWrapperCount;
  }

  // implements EmbedderRootsHandler -------------------------------------------
  void ResetRoot(const v8::TracedReference<v8::Value>& handle) override;
  bool TryResetRoot(const v8::TracedReference<v8::Value>& handle) override;

  kj::StringPtr jsgGetMemoryName() const {
    return "HeapTracer"_kjc;
  }
  size_t jsgGetMemorySelfSize() const {
    return sizeof(*this);
  }
  void jsgGetMemoryInfo(jsg::MemoryTracker& tracker) const;
  bool jsgGetMemoryInfoIsRootNode() const {
    return false;
  }

 private:
  v8::Isolate* isolate;
  kj::Vector<Wrappable*> wrappersToTrace;

  // Charged minus released bytes not yet reported to V8.
  int64_t unreportedWrappableBytes = 0;
  // Bytes reported to V8 so far, net. See getReportedWrappableBytes().
  int64_t reportedWrappableBytes = 0;

  // Wrappables on which detachWrapper() should be called at the end of this GC pass.
  kj::Vector<Wrappable*> detachLater;

  // List of all Wrappables for which a JavaScript wrapper exists.
  kj::List<Wrappable, &Wrappable::link> wrappers;

  // List of all other Wrappables bound to this isolate: those whose wrapper was detached, and
  // those that a GC visit bound without a wrapper.
  kj::List<Wrappable, &Wrappable::link> unwrapped;

  // Removes `wrappable` from whichever list it is in, and clears its `isolate`.
  void unbind(Wrappable& wrappable);
  void moveToUnwrapped(Wrappable& wrappable);

  // Freelists of shim objects for wrappers that were collected during a minor GC. The shim
  // objects can be reused for future allocations before the next major GC.
  //
  // A shim's single CppHeap-pointer-table entry carries its object's per-type tag, written once at
  // Wrap time. When a shim is recycled it is re-Wrapped, which would rewrite that tag -- so a shim
  // must only ever be reused for the same type across its whole lifetime, or a stale wrapper
  // handle for an old occupant could pass the tag check against a new occupant of a different
  // type. We therefore partition the freelist by tag: each bucket only ever holds shims that last
  // served (and will next serve) that tag.
  //
  // A fixed-size array indexed by dense bucket index (wrappableTagBucketIndex(tag)). Each element
  // is the head of an intrusive LIFO list; freelisted shims store a raw pointer back to their head
  // slot, so the array elements must have stable addresses -- hence a plain array rather than a
  // grown-on-demand vector. Sized by kMaxWrappableTags, which is enforced at wrap time by a
  // static_assert in TypeWrapper::wrappableTag<T>().
  kj::Maybe<Wrappable::CppgcShim&> freelistedShimsByTag[kMaxWrappableTags] = {};

  // Shims allocateShim() has reused since the last major GC, how many it may, and total fresh
  // shims allocated. See kMaxShimReusesPerMajorGc.
  uint32_t shimReusesSinceMajorGc = 0;
  uint32_t maxShimReusesPerMajorGc = kMaxShimReusesPerMajorGc;
  uint64_t freshShimAllocations = 0;

  // See getCondemnedWrapperCount(). Plain (non-atomic) because it is only ever touched from
  // Wrappable::condemn(), which runs under the isolate lock.
  uint64_t condemnedWrapperCount = 0;

  friend class Wrappable;
};

inline void Wrappable::condemn() {
  // Only reachable from isCondemned() returning true, which implies this Wrappable is still
  // linked into HeapTracer::wrappers, which implies it is bound.
  KJ_DASSERT(isolate != nullptr);
  ++HeapTracer::getTracer(isolate).condemnedWrapperCount;
  invalidateWeakRefs();
}

void substituteCppgcShimForTest(
    v8::Isolate* isolate, v8::Local<v8::Object> target, v8::Local<v8::Object> source);
void detachWrapperForTest(v8::Isolate* isolate, v8::Local<v8::Object> object);
void resetRootForTest(v8::Isolate* isolate, v8::Local<v8::Object> object);
bool sharesCppgcShimForTest(
    v8::Isolate* isolate, v8::Local<v8::Object> first, v8::Local<v8::Object> second);

// Try to use this in any scope where JavaScript wrapped objects are destroyed, to confirm that
// they don't hold disallowed references to KJ I/O objects. IoOwn's destructor will explicitly
// create AllowAsyncDestructorsScope to permit holding such objects via IoOwn. This is meant to
// help catch bugs.
#define DISALLOW_KJ_IO_DESTRUCTORS_SCOPE                                                           \
  kj::DisallowAsyncDestructorsScope disallow(                                                      \
      "JavaScript heap objects must not contain KJ I/O objects without a IoOwn")
// TODO(soon):
// - Track memory usage of native objects.

// Log the types involved in a failed downcast and abort.  Out-of-line and not
// templated, to keep the code that unwrappers inline as small as possible.
[[noreturn]] void reportWrapperTypeMismatch(
    const std::type_info& expected, const std::type_info& actual);
[[noreturn]] void reportWrapperIdentityMismatch();

// Cast an `Object` that came from a wrapper to the type the callsite expects,
// aborting if the object is not of that type.
//
// In-sandbox corruption may allow an attacker to confuse types.  An object's
// RTTI lives outside the V8 sandbox, out of reach of such a substitution, so
// use that to confirm the type instead.
//
// Defined in jsg.h, where `Object` is complete.
template <typename T>
T& downcastObject(Object& object);

// Cast a `Wrappable` reached through a wrapper's CppHeap pointer to the type
// the callsite expects, aborting if the object is not of that type.
template <typename T>
T& downcastWrappable(Wrappable& wrappable) {
  if constexpr (kj::canConvert<T&, Object&>()) {
    // A `dynamic_cast` cannot start from `Wrappable`: the runtime check is
    // specified to succeed only through a public base, so a
    // privately-inherited one fails regardless of what access the callsite
    // has. Every resource type reaches `T` through the public `Object` base,
    // so start from there. This also lands on the correct address for a `T`
    // that inherits `Object` at a non-zero offset, which a `reinterpret_cast`
    // would not.
    Object* object = wrappable.jsgTryGetObject();
    if (object == nullptr) {
      reportWrapperTypeMismatch(typeid(T), typeid(wrappable));
    }
    return downcastObject<T>(*object);
  } else {
    // Wrappables that are not `Object`s -- `WrappableFunction` and
    // `OpaqueWrappable` -- inherit `Wrappable` publicly, so they can be cast
    // directly.
    const auto& actualType = typeid(wrappable);
    if (&actualType == &typeid(T) || actualType == typeid(T)) {
      return static_cast<T&>(wrappable);
    }
    T* result = dynamic_cast<T*>(&wrappable);
    if (result == nullptr) {
      reportWrapperTypeMismatch(typeid(T), actualType);
    }
    return *result;
  }
}

// Given a handle to a resource type, extract the raw C++ object pointer.
//
// `tagRange` is the set of CppHeapPointerTags that the receiver's static type accepts: the
// receiver type's own tag through the tags of all its subclasses. If the wrapper's tag is outside
// this range -- i.e. the handle names an object of an unrelated type -- unwrapping fails,
// signalling a type mismatch. Callers compute the range via
// TypeWrapper::wrappableTagRange<T>() (resource types) or kNonResourceWrappableTag (functions and
// opaque wrappers).
template <typename T, bool isContext>
T& extractInternalPointer(v8::Isolate* isolate,
    const v8::Local<v8::Context>& context,
    const v8::Local<v8::Object>& object,
    v8::CppHeapPointerTagRange tagRange) {
  if constexpr (isContext) {
    // Context globals all carry kContextGlobalWrappableTag rather than a per-type tag, so
    // `tagRange` does not apply to them; downcastWrappable() checks the type instead.
    KJ_IF_SOME(w, Wrappable::tryUnwrapGlobalReceiver(isolate, object)) {
      return downcastWrappable<T>(w);
    }
    // Fall back to the current context's global for the Fast API and instance properties callbacks.
    return downcastWrappable<T>(
        KJ_ASSERT_NONNULL(Wrappable::tryUnwrapGlobalReceiver(isolate, context->Global())));
  } else {
    // A tag outside the range for the type this dispatch site expects is an invariant violation
    // (an object whose CppHeap handle names an unrelated type), so this aborts
    // rather than throwing, which JSG would catch and turn into a recoverable JS exception.
    Wrappable* ptr = Wrappable::unwrapFromShimInRangeOrAbort(isolate, object, tagRange);
    return downcastWrappable<T>(*ptr);
  }
}

// Convenience wrapper around extractInternalPointer for resource types, filling in the accepted
// tag range from TypeWrapper::wrappableTagRange<T>() so dispatch sites don't each repeat it. The
// range is an isolate-wide value that only TypeWrapper can compute, so it can't be a default
// argument on extractInternalPointer itself (which lives here, where TypeWrapper is not visible).
template <typename TypeWrapper, typename T, bool isContext>
T& extractInternalPointerFor(v8::Isolate* isolate,
    const v8::Local<v8::Context>& context,
    const v8::Local<v8::Object>& object) {
  return extractInternalPointer<T, isContext>(
      isolate, context, object, TypeWrapper::template wrappableTagRange<T>());
}

}  // namespace workerd::jsg
