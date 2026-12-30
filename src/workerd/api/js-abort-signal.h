// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#pragma once

// The runtime's way to make, read and abort AbortSignals and to tie native work to them. Runtime
// code goes through JsAbortSignal rather than jsg::Ref<AbortSignal>, so that it works with either
// implementation of AbortSignal. A JSG parameter or dictionary member typed JsAbortSignal converts
// as one typed jsg::Ref<AbortSignal> does, and the generated types describe it as AbortSignal.
//
// Each method has two arms, which the TS_ABORT_SIGNAL autogate chooses between (with
// TS_EVENT_TARGET, which it needs). Without it, the method forwards to the C++ AbortSignal
// (basics.h). Under it, the signal is the TypeScript AbortSignal (src/per_isolate/abort/): the
// method reads the signal's state from the V8-private keys the bootstrap keeps it under, or calls
// the table src/per_isolate/abort/cpp_exports.ts gives C++, and the native state is on the
// signal's AbortSignalHandle (abort-signal-handle.h).

#include <workerd/api/basics.h>

namespace workerd::api {

class AbortSignalHandle;

class JsAbortSignal final {
 public:
  using Flag = AbortSignal::Flag;
  using Cancellation = AbortSignal::Cancellation;

  // Whether signals are the TypeScript AbortSignal: TS_ABORT_SIGNAL and TS_EVENT_TARGET are both
  // enabled.
  static bool usesTypeScript();

  // A new signal that has not aborted. A NEVER_ABORTS signal never aborts. IGNORE_FOR_SUBREQUESTS
  // marks the signal of an incoming request (see isIgnoredForSubrequests()).
  static JsAbortSignal create(jsg::Lock& js, Flag flag = Flag::NONE);

  // The size of the native object that create() allocates, for a caller that accounts for it along
  // with its own allocation. Zero under TS_ABORT_SIGNAL, where the signal is a JavaScript object.
  static size_t createdNativeSize();

  // The signal that `value` is or inherits from, as JSG unwraps an argument of type AbortSignal, or
  // kj::none if there is none.
  static kj::Maybe<JsAbortSignal> tryUnwrap(jsg::Lock& js, jsg::JsValue value);

  // A TypeScript signal, under TS_ABORT_SIGNAL only: kj::none for anything else, a C++ signal or an
  // object that inherits from a signal included. RPC serialization recognizes such a signal by its
  // brand.
  static kj::Maybe<JsAbortSignal> tryUnwrapTypeScript(jsg::Lock& js, jsg::JsValue value);

  // Reads a signal that serialize() wrote. Under TS_ABORT_SIGNAL, it makes a TypeScript signal
  // without running JavaScript, as V8's deserializer requires.
  static JsAbortSignal deserialize(
      jsg::Lock& js, rpc::SerializationTag tag, jsg::Deserializer& deserializer);

  // Calls wrap() on the signal, if there is one.
  template <typename T>
  static kj::Promise<T> maybeCancelWrap(
      jsg::Lock& js, kj::Maybe<JsAbortSignal>& signal, kj::Promise<T> promise) {
    KJ_IF_SOME(s, signal) {
      return s.wrap(js, kj::mv(promise));
    }
    return kj::mv(promise);
  }

  JsAbortSignal(JsAbortSignal&&) = default;
  JsAbortSignal& operator=(JsAbortSignal&&) = default;
  KJ_DISALLOW_COPY(JsAbortSignal);

  // Another reference to the same signal.
  JSG_NO_JS JsAbortSignal addRef(jsg::Lock& js);

  // The signal's JavaScript object.
  jsg::JsValue getHandle(jsg::Lock& js);

  // The `aborted` and `reason` properties, and throwIfAborted(). A reason that has arrived over
  // RPC counts even before the receiving request applies it.
  JSG_NO_JS bool getAborted(jsg::Lock& js);
  jsg::JsValue getReason(jsg::Lock& js);
  void throwIfAborted(jsg::Lock& js);

  bool getNeverAborts(jsg::Lock& js);

  // True for the signal of an incoming request, unless the request_signal_passthrough compat flag
  // is set. Such a signal is not passed on to subrequests made from that request.
  bool isIgnoredForSubrequests(jsg::Lock& js);

  // Aborts the signal with `reason`, or with the default reason if there is none. An exception
  // becomes a JavaScript error for the reason, and native consumers see the exception itself.
  // Does nothing if the signal has already aborted.
  void triggerAbort(jsg::Lock& js, jsg::Optional<kj::OneOf<kj::Exception, jsg::JsValue>> reason);

  // Allows this signal to also serve as a kj::Canceler: the returned promise is canceled, with a
  // kj::Exception derived from the abort reason, if the signal aborts, or at once if it has
  // already aborted. The cancellation runs in the calling IoContext; if the abort is triggered
  // from a different request, or outside any request, it is delivered to the calling context the
  // next time it runs. Requires an active IoContext.
  template <typename T>
  kj::Promise<T> wrap(jsg::Lock& js, kj::Promise<T> promise) {
    if (getNeverAborts(js)) {
      // This signal can never abort, so there is nothing to hook up.
      return kj::mv(promise);
    }

    // The wrapped promise carries the Cancellation, whose declaration order guarantees that the
    // registration unhooks before the canceler dies.
    auto cancellation = newCanceler(js);
    auto wrapped = cancellation.canceler->wrap(kj::mv(promise));
    return wrapped.attach(kj::mv(cancellation));
  }

  // A canceler that the signal cancels when it aborts, as AbortSignal::newCanceler() describes.
  Cancellation newCanceler(jsg::Lock& js);

  // Registers a native callback for the abort, as AbortSignal::addAbortAction() describes.
  kj::Own<void> addAbortAction(
      jsg::Lock& js, kj::Function<void(jsg::Lock&, const kj::Exception&)> action);

  // Writes the signal for RPC transfer, as AbortSignal::serialize() does.
  void serialize(jsg::Lock& js, jsg::Serializer& serializer);

  // The signal's handle, under TS_ABORT_SIGNAL only. The first makes one if the signal has none.
  AbortSignalHandle& getOrCreateHandle(jsg::Lock& js);
  kj::Maybe<AbortSignalHandle&> tryGetHandle(jsg::Lock& js);

  // A reference that does not keep the signal alive. It may be dropped without the isolate lock.
  class WeakRef {
   public:
    // The signal, unless it has been collected.
    kj::Maybe<JsAbortSignal> tryAddRef(jsg::Lock& js);

   private:
    explicit WeakRef(jsg::WeakRef<AbortSignal> ref): ref(kj::mv(ref)) {}
    explicit WeakRef(jsg::WeakJsRef<jsg::JsObject> ref): ref(kj::mv(ref)) {}

    kj::OneOf<jsg::WeakRef<AbortSignal>, jsg::WeakJsRef<jsg::JsObject>> ref;

    friend class JsAbortSignal;
  };

  WeakRef getWeakRef(jsg::Lock& js);

  void visitForGc(jsg::GcVisitor& visitor);

  // Reports the signal to `tracker` under `edgeName`.
  void trackField(jsg::MemoryTracker& tracker, kj::StringPtr edgeName) const;

  using JsgRttiDelegate = jsg::Ref<AbortSignal>;

  static v8::Local<v8::Value> jsgWrap(auto& typeWrapper,
      jsg::Lock& js,
      v8::Local<v8::Context> context,
      kj::Maybe<v8::Local<v8::Object>> creator,
      JsAbortSignal value) {
    KJ_SWITCH_ONEOF(value.signal) {
      KJ_CASE_ONEOF(signal, jsg::Ref<AbortSignal>) {
        return typeWrapper.wrap(js, context, creator, kj::mv(signal));
      }
      KJ_CASE_ONEOF(object, jsg::JsRef<jsg::JsObject>) {
        return object.getHandle(js);
      }
    }
    KJ_UNREACHABLE;
  }

  static kj::Maybe<JsAbortSignal> jsgTryUnwrap(auto& typeWrapper,
      jsg::Lock& js,
      v8::Local<v8::Context> context,
      v8::Local<v8::Value> handle,
      kj::Maybe<v8::Local<v8::Object>> parentObject) {
    if (usesTypeScript()) {
      return tryUnwrap(js, jsg::JsValue(handle));
    }
    KJ_IF_SOME(signal,
        typeWrapper.tryUnwrap(
            js, context, handle, static_cast<jsg::Ref<AbortSignal>*>(nullptr), parentObject)) {
      return JsAbortSignal(kj::mv(signal));
    }
    return kj::none;
  }

 private:
  explicit JsAbortSignal(jsg::Ref<AbortSignal> signal): signal(kj::mv(signal)) {}
  explicit JsAbortSignal(jsg::JsRef<jsg::JsObject> signal): signal(kj::mv(signal)) {}

  // A C++ signal, or under TS_ABORT_SIGNAL the object of a TypeScript one.
  kj::OneOf<jsg::Ref<AbortSignal>, jsg::JsRef<jsg::JsObject>> signal;

  // The TypeScript signal's object. Must be one.
  jsg::JsObject getObject(jsg::Lock& js);

  // The C++ AbortSignal passes itself to its AbortSignalHandle.
  friend class AbortSignal;
};

}  // namespace workerd::api
