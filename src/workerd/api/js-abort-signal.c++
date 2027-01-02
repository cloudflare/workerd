// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include "js-abort-signal.h"

#include "global-scope.h"
#include "worker-rpc.h"

#include <workerd/api/abort-bootstrap.h>
#include <workerd/api/abort-signal-handle.h>
#include <workerd/api/per-isolate-bootstrap.h>
#include <workerd/api/per-isolate-native-ops.h>
#include <workerd/io/features.h>
#include <workerd/jsg/ser.h>
#include <workerd/jsg/setup.h>
#include <workerd/util/autogate.h>

namespace workerd::api {

namespace {

// AbortSignal is registered in EW_BASICS_ISOLATE_TYPES, so its handler always exists.
const jsg::TypeHandler<jsg::Ref<AbortSignal>>& signalHandler(jsg::Lock& js) {
  return KJ_ASSERT_NONNULL(js.tryGetTypeHandler<jsg::Ref<AbortSignal>>(),
      "AbortSignal is missing from the isolate type list");
}

// So is AbortSignalHandle, through EW_ABORT_SIGNAL_HANDLE_ISOLATE_TYPES.
const jsg::TypeHandler<jsg::Ref<AbortSignalHandle>>& handleHandler(jsg::Lock& js) {
  return KJ_ASSERT_NONNULL(js.tryGetTypeHandler<jsg::Ref<AbortSignalHandle>>(),
      "AbortSignalHandle is missing from the isolate type list");
}

// The V8-private keys under which the TypeScript AbortSignal keeps a signal's state
// (src/per_isolate/abort/abort-internals.ts): the flag, whose presence is the brand; the reason,
// present once the signal has aborted; and the handle's wrapper.
constexpr kj::StringPtr FLAG_KEY = "workerd:abortSignal"_kj;
constexpr kj::StringPtr REASON_KEY = "workerd:abortSignalReason"_kj;
constexpr kj::StringPtr HANDLE_KEY = "workerd:abortSignalHandle"_kj;

// The abort/cpp_exports function `name`, which C++ calls with an undefined receiver. The assert
// turns a call inside a no-JS scope, such as V8's deserializer, into a named failure rather than a
// V8 fatal. While execution is terminating or an exception is propagating, a V8 call that takes
// the context would clear it, so this throws instead, leaving it pending.
jsg::JsFunction getCppExport(jsg::Lock& js, kj::StringPtr name) {
  KJ_ASSERT(!js.isJavascriptExecutionDisallowed(),
      "attempted to call into the TypeScript AbortSignal during a no-JS scope", name);
  if (js.v8Isolate->IsExecutionTerminating() || js.v8Isolate->HasPendingException()) {
    throw jsg::JsExceptionThrown();
  }
  return KJ_REQUIRE_NONNULL(tryGetBootstrapFunction(js, "abort/cpp_exports"_kj, name),
      "missing abort/cpp_exports function", name);
}

template <jsg::IsJsValue... Args>
jsg::JsValue callCppExport(jsg::Lock& js, kj::StringPtr name, Args... args) {
  return getCppExport(js, name).call(js, js.undefined(), args...);
}

// The flag of a TypeScript signal, or kj::none for any other value.
kj::Maybe<JsAbortSignal::Flag> tryGetFlag(jsg::Lock& js, jsg::JsValue value) {
  if (v8::Local<v8::Value>(value)->IsProxy()) {
    return kj::none;
  }
  KJ_IF_SOME(object, value.tryCast<jsg::JsObject>()) {
    KJ_IF_SOME(number, object.getPrivate(js, FLAG_KEY).tryCast<jsg::JsNumber>()) {
      auto flag = KJ_ASSERT_NONNULL(number.value(js));
      KJ_ASSERT(flag == 0 || flag == 1 || flag == 2, "bad TypeScript AbortSignal flag", flag);
      return static_cast<JsAbortSignal::Flag>(flag);
    }
  }
  return kj::none;
}

// The TypeScript signal that `value` is or inherits from, as JSG finds the C++ object of an
// argument (v8::Object::FindInstanceInPrototypeChain()): the first signal on its prototype chain,
// which the walk leaves at a Proxy, so that it runs no JavaScript.
kj::Maybe<jsg::JsObject> findTypeScriptSignal(jsg::Lock& js, jsg::JsValue value) {
  v8::Local<v8::Value> current = value;
  while (current->IsObject()) {
    auto object = current.As<v8::Object>();
    if (tryGetFlag(js, jsg::JsValue(object)) != kj::none) {
      return jsg::JsObject(object);
    }
    if (object->IsProxy()) {
      return kj::none;
    }
    current = object->GetPrototype();
  }
  return kj::none;
}

// The reason of a TypeScript signal that has aborted. kj::none if it has not, even if a reason has
// arrived over RPC.
kj::Maybe<jsg::JsValue> tryGetSettledReason(jsg::Lock& js, jsg::JsObject object) {
  // The reason can be undefined: a writable stream aborts its controller's signal with the reason
  // it is given. The property's presence says whether the signal has aborted.
  if (!object.hasPrivate(js, REASON_KEY)) {
    return kj::none;
  }
  return object.getPrivate(js, REASON_KEY);
}

// The message of the default reason, which an abort without a reason gets.
constexpr kj::StringPtr DEFAULT_ABORT_MESSAGE = "The operation was aborted"_kj;

// The exception of the default reason.
kj::Exception defaultAbortException() {
  return JSG_KJ_EXCEPTION(DISCONNECTED, DOMAbortError, DEFAULT_ABORT_MESSAGE);
}

// The handle of the TypeScript signal `object`, if it has one.
kj::Maybe<AbortSignalHandle&> tryGetHandleOf(jsg::Lock& js, jsg::JsObject object) {
  auto value = object.getPrivate(js, HANDLE_KEY);
  if (value.isUndefined()) {
    return kj::none;
  }
  // The signal keeps the wrapper, and the wrapper the handle.
  return *KJ_ASSERT_NONNULL(handleHandler(js).tryUnwrap(js, value));
}

AbortSignalHandle& getOrCreateHandleOf(jsg::Lock& js, jsg::JsObject object) {
  KJ_IF_SOME(h, tryGetHandleOf(js, object)) {
    return h;
  }
  auto handle = js.alloc<AbortSignalHandle>();
  auto& result = *handle;
  object.setPrivate(js, HANDLE_KEY, jsg::JsValue(handleHandler(js).wrap(js, kj::mv(handle))));
  return result;
}

// The exception native consumers see of a TypeScript signal that has aborted, whose handle is
// `handle`. An abort with a reason records the exception on the handle (settle(), adoptSettled(),
// deserialize() and triggerAbort() with an exception). One without a reason records none, and
// makes no handle for it: its exception is always defaultAbortException().
kj::Exception settledException(kj::Maybe<AbortSignalHandle&> handle) {
  KJ_IF_SOME(h, handle) {
    KJ_IF_SOME(e, h.getException()) {
      return e.clone();
    }
  }
  return defaultAbortException();
}

// The message of the DataCloneError that structuredClone() throws for a signal.
kj::StringPtr uncloneableMessage(jsg::Lock& js) {
  return FeatureFlags::get(js).getAbortSignalRpc()
      ? "AbortSignal can only be serialized for RPC."_kj
      : "AbortSignal serialization is not enabled."_kj;
}

// Defines `name` on `object` as an enumerable, configurable accessor whose getter is the
// abort/cpp_exports function `getterName`. Neither reading a data property of the frozen table
// nor defining an accessor on an ordinary object runs JavaScript.
void defineInstanceAccessor(jsg::Lock& js,
    jsg::JsObject exports,
    jsg::JsObject object,
    kj::StringPtr name,
    kj::StringPtr getterName) {
  auto getter = KJ_REQUIRE_NONNULL(exports.get(js, getterName).tryCast<jsg::JsFunction>(),
      "abort/cpp_exports has no getter", getterName);
  v8::Local<v8::Object>(object)->SetAccessorProperty(v8::Local<v8::String>(js.strIntern(name)),
      v8::Local<v8::Function>(getter), v8::Local<v8::Function>(), v8::None);
}

// A TypeScript signal with `flag`, made without running JavaScript, as createSignal() in
// abort/abort-signal.ts makes one: an ordinary object that inherits from the TypeScript
// AbortSignal.prototype, with the private properties that make it a signal and, without
// workers_api_getters_setters_on_prototype, its own `reason` and `aborted` accessors. The
// bootstrap makes the rest of its state on first use.
jsg::JsObject createWithoutJavaScript(jsg::Lock& js, JsAbortSignal::Flag flag) {
  auto exports = KJ_ASSERT_NONNULL(KJ_REQUIRE_NONNULL(
      tryGetBootstrapExport(js, "abort/cpp_exports"_kj), "abort/cpp_exports was not loaded")
                                       .tryCast<jsg::JsObject>());
  // A data property of a frozen object, so reading it runs no JavaScript.
  auto prototype =
      KJ_REQUIRE_NONNULL(exports.get(js, "signalPrototype"_kj).tryCast<jsg::JsObject>(),
          "abort/cpp_exports has no signalPrototype");
  auto object = jsg::JsObject(
      v8::Object::New(js.v8Isolate, v8::Local<v8::Object>(prototype), nullptr, nullptr, 0));
  object.setPrivate(js, FLAG_KEY, js.num(static_cast<int>(flag)));
  object.setPrivate(js, jsg::JS_SERIALIZE_MODE_KEY, js.str(uncloneableMessage(js)));
  if (!FeatureFlags::get(js).getJsgPropertyOnPrototypeTemplate()) {
    // In the order createSignal() defines them.
    defineInstanceAccessor(js, exports, object, "reason"_kj, "reasonGetter"_kj);
    defineInstanceAccessor(js, exports, object, "aborted"_kj, "abortedGetter"_kj);
  }
  return object;
}

}  // namespace

bool JsAbortSignal::usesTypeScript() {
  return util::Autogate::isEnabled(util::AutogateKey::TS_ABORT_SIGNAL) &&
      util::Autogate::isEnabled(util::AutogateKey::TS_EVENT_TARGET);
}

size_t JsAbortSignal::createdNativeSize() {
  return usesTypeScript() ? 0 : sizeof(AbortSignal);
}

JsAbortSignal JsAbortSignal::create(jsg::Lock& js, Flag flag) {
  if (usesTypeScript()) {
    auto value = callCppExport(js, "createSignal"_kj, js.num(static_cast<int>(flag)));
    return JsAbortSignal(KJ_ASSERT_NONNULL(value.tryCast<jsg::JsObject>()).addRef(js));
  }
  return JsAbortSignal(js.alloc<AbortSignal>(kj::none, kj::none, flag));
}

kj::Maybe<JsAbortSignal> JsAbortSignal::tryUnwrap(jsg::Lock& js, jsg::JsValue value) {
  if (usesTypeScript()) {
    return findTypeScriptSignal(js, value).map(
        [&](jsg::JsObject object) { return JsAbortSignal(object.addRef(js)); });
  }
  KJ_IF_SOME(signal, signalHandler(js).tryUnwrap(js, value)) {
    return JsAbortSignal(kj::mv(signal));
  }
  return kj::none;
}

kj::Maybe<JsAbortSignal> JsAbortSignal::tryUnwrapTypeScript(jsg::Lock& js, jsg::JsValue value) {
  if (!usesTypeScript() || tryGetFlag(js, value) == kj::none) {
    return kj::none;
  }
  return JsAbortSignal(KJ_ASSERT_NONNULL(value.tryCast<jsg::JsObject>()).addRef(js));
}

JsAbortSignal JsAbortSignal::deserialize(
    jsg::Lock& js, rpc::SerializationTag tag, jsg::Deserializer& deserializer) {
  if (!usesTypeScript()) {
    return JsAbortSignal(AbortSignal::deserializeNative(js, tag, deserializer));
  }

  // As AbortSignal::deserializeNative() does, from the same bytes.
  auto& handler = KJ_REQUIRE_NONNULL(
      deserializer.getExternalHandler(), "got AbortSignal on non-RPC serialized object?");
  auto externalHandler = dynamic_cast<RpcDeserializerExternalHandler*>(&handler);
  KJ_REQUIRE(externalHandler != nullptr, "got AbortSignal on non-RPC serialized object?");

  auto isCanceled = static_cast<bool>(deserializer.readRawUint32());
  auto rawFlag = deserializer.readRawUint32();
  KJ_REQUIRE(rawFlag <= static_cast<uint32_t>(Flag::IGNORE_FOR_SUBREQUESTS),
      "bad AbortSignal flag in serialized data", rawFlag);
  auto flag = static_cast<Flag>(rawFlag);
  auto reason = deserializer.readValue(js);

  if (isCanceled) {
    // The signal is already aborted and cannot be triggered again, and it has the default flag,
    // not the sender's. Its exception is derived from the reason, which can run JavaScript, so
    // that waits until the value has been read; until then it is the exception of a signal
    // aborted without a reason, which needs no handle.
    auto object = createWithoutJavaScript(js, Flag::NONE);
    auto signal = JsAbortSignal(object.addRef(js));
    object.setPrivate(js, REASON_KEY, reason);
    deserializer.afterRead(
        [signal = signal.addRef(js), reason = reason.addRef(js)](jsg::Lock& js) mutable {
      signal.getOrCreateHandle(js).setException(js.exceptionToKj(reason.getHandle(js)));
    });
    return signal;
  }

  auto object = createWithoutJavaScript(js, flag);
  auto signal = JsAbortSignal(object.addRef(js));
  if (flag != Flag::NEVER_ABORTS) {
    auto handle = AbortSignalHandle::receive(js, *externalHandler);
    object.setPrivate(js, HANDLE_KEY, jsg::JsValue(handleHandler(js).wrap(js, kj::mv(handle))));
  }
  return signal;
}

JsAbortSignal JsAbortSignal::addRef(jsg::Lock& js) {
  KJ_SWITCH_ONEOF(signal) {
    KJ_CASE_ONEOF(s, jsg::Ref<AbortSignal>) {
      return JsAbortSignal(s.addRef());
    }
    KJ_CASE_ONEOF(object, jsg::JsRef<jsg::JsObject>) {
      return JsAbortSignal(object.addRef(js));
    }
  }
  KJ_UNREACHABLE;
}

jsg::JsValue JsAbortSignal::getHandle(jsg::Lock& js) {
  KJ_SWITCH_ONEOF(signal) {
    KJ_CASE_ONEOF(s, jsg::Ref<AbortSignal>) {
      return jsg::JsValue(signalHandler(js).wrap(js, s.addRef()));
    }
    KJ_CASE_ONEOF(object, jsg::JsRef<jsg::JsObject>) {
      return object.getHandle(js);
    }
  }
  KJ_UNREACHABLE;
}

jsg::JsObject JsAbortSignal::getObject(jsg::Lock& js) {
  return signal.get<jsg::JsRef<jsg::JsObject>>().getHandle(js);
}

bool JsAbortSignal::getAborted(jsg::Lock& js) {
  KJ_SWITCH_ONEOF(signal) {
    KJ_CASE_ONEOF(s, jsg::Ref<AbortSignal>) {
      return s->getAborted(js);
    }
    KJ_CASE_ONEOF(object, jsg::JsRef<jsg::JsObject>) {
      if (tryGetSettledReason(js, object.getHandle(js)) != kj::none) {
        return true;
      }
      KJ_IF_SOME(h, tryGetHandle(js)) {
        return h.hasPendingReason();
      }
      return false;
    }
  }
  KJ_UNREACHABLE;
}

jsg::JsValue JsAbortSignal::getReason(jsg::Lock& js) {
  KJ_SWITCH_ONEOF(signal) {
    KJ_CASE_ONEOF(s, jsg::Ref<AbortSignal>) {
      return s->getReason(js);
    }
    KJ_CASE_ONEOF(object, jsg::JsRef<jsg::JsObject>) {
      KJ_IF_SOME(reason, tryGetSettledReason(js, object.getHandle(js))) {
        return reason;
      }
      KJ_IF_SOME(h, tryGetHandle(js)) {
        KJ_IF_SOME(reason, h.deserializePendingReason(js)) {
          return reason;
        }
      }
      return js.undefined();
    }
  }
  KJ_UNREACHABLE;
}

void JsAbortSignal::throwIfAborted(jsg::Lock& js) {
  KJ_SWITCH_ONEOF(signal) {
    KJ_CASE_ONEOF(s, jsg::Ref<AbortSignal>) {
      s->throwIfAborted(js);
      return;
    }
    KJ_CASE_ONEOF(object, jsg::JsRef<jsg::JsObject>) {
      if (getAborted(js)) {
        js.throwException(getReason(js));
      }
      return;
    }
  }
  KJ_UNREACHABLE;
}

bool JsAbortSignal::getNeverAborts(jsg::Lock& js) {
  KJ_SWITCH_ONEOF(signal) {
    KJ_CASE_ONEOF(s, jsg::Ref<AbortSignal>) {
      return s->getNeverAborts();
    }
    KJ_CASE_ONEOF(object, jsg::JsRef<jsg::JsObject>) {
      return KJ_ASSERT_NONNULL(tryGetFlag(js, object.getHandle(js))) == Flag::NEVER_ABORTS;
    }
  }
  KJ_UNREACHABLE;
}

bool JsAbortSignal::isIgnoredForSubrequests(jsg::Lock& js) {
  KJ_SWITCH_ONEOF(signal) {
    KJ_CASE_ONEOF(s, jsg::Ref<AbortSignal>) {
      return s->isIgnoredForSubrequests(js);
    }
    KJ_CASE_ONEOF(object, jsg::JsRef<jsg::JsObject>) {
      // As AbortSignal::isIgnoredForSubrequests() says.
      return !FeatureFlags::get(js).getRequestSignalPassthrough() &&
          KJ_ASSERT_NONNULL(tryGetFlag(js, object.getHandle(js))) == Flag::IGNORE_FOR_SUBREQUESTS;
    }
  }
  KJ_UNREACHABLE;
}

void JsAbortSignal::triggerAbort(
    jsg::Lock& js, jsg::Optional<kj::OneOf<kj::Exception, jsg::JsValue>> reason) {
  KJ_SWITCH_ONEOF(signal) {
    KJ_CASE_ONEOF(s, jsg::Ref<AbortSignal>) {
      s->triggerAbort(js, kj::mv(reason));
      return;
    }
    KJ_CASE_ONEOF(ref, jsg::JsRef<jsg::JsObject>) {
      auto object = ref.getHandle(js);
      KJ_ASSERT(KJ_ASSERT_NONNULL(tryGetFlag(js, object)) != Flag::NEVER_ABORTS);
      KJ_IF_SOME(r, reason) {
        KJ_SWITCH_ONEOF(r) {
          KJ_CASE_ONEOF(value, jsg::JsValue) {
            // A reason given, even undefined, is the reason.
            callCppExport(js, "triggerAbort"_kj, jsg::JsValue(object), value);
            return;
          }
          KJ_CASE_ONEOF(exception, kj::Exception) {
            if (tryGetSettledReason(js, object) != kj::none) {
              return;
            }
            // Taken before anything is recorded, since it throws while an exception or a
            // termination is pending.
            auto triggerAbortExport = getCppExport(js, "triggerAbort"_kj);
            // The handle holds the exception before the abort steps start, so that the bootstrap
            // keeps it (nativeOps('abort').settle()) and native consumers see this exception
            // rather than one derived from the reason. If the abort does not take place after
            // all, the exception goes.
            auto& handle = getOrCreateHandle(js);
            auto value = js.exceptionToJsValue(exception.clone()).getHandle(js);
            handle.setException(kj::mv(exception));
            KJ_DEFER({
              // While an exception or a termination propagates, V8 must not be called: a call that
              // takes the context would clear it. Then the exception stays. No user code runs
              // before the abort takes place, so such an exception comes from a listener and the
              // abort has taken place, unless a termination or a stack overflow cut the steps
              // short.
              if (!js.v8Isolate->IsExecutionTerminating() && !js.v8Isolate->HasPendingException() &&
                  tryGetSettledReason(js, object) == kj::none) {
                handle.clearException();
              }
            });
            triggerAbortExport.call(js, js.undefined(), jsg::JsValue(object), value);
            return;
          }
        }
      }
      // No reason: the signal aborts with the default one.
      callCppExport(js, "triggerAbort"_kj, jsg::JsValue(object));
      return;
    }
  }
  KJ_UNREACHABLE;
}

JsAbortSignal::Cancellation JsAbortSignal::newCanceler(jsg::Lock& js) {
  KJ_SWITCH_ONEOF(signal) {
    KJ_CASE_ONEOF(s, jsg::Ref<AbortSignal>) {
      return s->newCanceler(js);
    }
    KJ_CASE_ONEOF(object, jsg::JsRef<jsg::JsObject>) {
      // As AbortSignal::newCanceler() does.
      if (getNeverAborts(js)) {
        return {
          .canceler = kj::heap<ReleasingCanceler>(),
          .registration = kj::Own<void>(),
        };
      }

      if (getAborted(js)) {
        // A signal aborted only by a reason that arrived over RPC has no exception yet, and
        // derives one from that reason.
        auto exception = [&]() -> kj::Exception {
          auto object = getObject(js);
          if (tryGetSettledReason(js, object) != kj::none) {
            return settledException(tryGetHandleOf(js, object));
          }
          return js.exceptionToKj(getReason(js));
        }();
        return {
          .canceler = kj::heap<ReleasingCanceler>(kj::mv(exception)),
          .registration = kj::Own<void>(),
        };
      }

      auto canceler = kj::heap<ReleasingCanceler>();
      auto registration = getOrCreateHandle(js).registerPendingCancellation(js, *this, *canceler);
      return {
        .canceler = kj::mv(canceler),
        .registration = kj::mv(registration),
      };
    }
  }
  KJ_UNREACHABLE;
}

kj::Own<void> JsAbortSignal::addAbortAction(
    jsg::Lock& js, kj::Function<void(jsg::Lock&, const kj::Exception&)> action) {
  KJ_SWITCH_ONEOF(signal) {
    KJ_CASE_ONEOF(s, jsg::Ref<AbortSignal>) {
      return s->addAbortAction(js, kj::mv(action));
    }
    KJ_CASE_ONEOF(object, jsg::JsRef<jsg::JsObject>) {
      if (getNeverAborts(js)) {
        return kj::Own<void>();
      }
      return getOrCreateHandle(js).addAbortAction(js, *this, kj::mv(action));
    }
  }
  KJ_UNREACHABLE;
}

void JsAbortSignal::serialize(jsg::Lock& js, jsg::Serializer& serializer) {
  KJ_SWITCH_ONEOF(signal) {
    KJ_CASE_ONEOF(s, jsg::Ref<AbortSignal>) {
      s->serialize(js, serializer);
      return;
    }
    KJ_CASE_ONEOF(object, jsg::JsRef<jsg::JsObject>) {
      // As AbortSignal::serialize() does, writing the same bytes.
      JSG_REQUIRE(FeatureFlags::get(js).getAbortSignalRpc(), DOMDataCloneError,
          "AbortSignal serialization is not enabled.");

      auto& handler = JSG_REQUIRE_NONNULL(serializer.getExternalHandler(), DOMDataCloneError,
          "AbortSignal can only be serialized for RPC.");
      auto externalHandler = dynamic_cast<RpcSerializerExternalHandler*>(&handler);
      JSG_REQUIRE(externalHandler != nullptr, DOMDataCloneError,
          "AbortSignal can only be serialized for RPC.");
      externalHandler->markReplayIneligible();

      // Read the state once, so the payload's flag and whether it carries an external always agree.
      auto flag = KJ_ASSERT_NONNULL(tryGetFlag(js, object.getHandle(js)));
      bool aborted = getAborted(js);
      serializer.writeRawUint32(static_cast<uint>(aborted));
      serializer.writeRawUint32(static_cast<uint>(flag));
      serializer.write(js, getReason(js));

      if (aborted || flag == Flag::NEVER_ABORTS) {
        // This signal cannot be triggered in the future. No stream is needed.
        return;
      }

      getOrCreateHandle(js).addRpcClone(js, *this, *externalHandler);
      return;
    }
  }
  KJ_UNREACHABLE;
}

AbortSignalHandle& JsAbortSignal::getOrCreateHandle(jsg::Lock& js) {
  return getOrCreateHandleOf(js, getObject(js));
}

kj::Maybe<AbortSignalHandle&> JsAbortSignal::tryGetHandle(jsg::Lock& js) {
  return tryGetHandleOf(js, getObject(js));
}

kj::Maybe<JsAbortSignal> JsAbortSignal::WeakRef::tryAddRef(jsg::Lock& js) {
  KJ_SWITCH_ONEOF(ref) {
    KJ_CASE_ONEOF(r, jsg::WeakRef<AbortSignal>) {
      KJ_IF_SOME(signal, r.tryAddRef(js)) {
        return JsAbortSignal(kj::mv(signal));
      }
      return kj::none;
    }
    KJ_CASE_ONEOF(r, jsg::WeakJsRef<jsg::JsObject>) {
      KJ_IF_SOME(object, r.tryAddRef(js)) {
        return JsAbortSignal(kj::mv(object));
      }
      return kj::none;
    }
  }
  KJ_UNREACHABLE;
}

JsAbortSignal::WeakRef JsAbortSignal::getWeakRef(jsg::Lock& js) {
  KJ_SWITCH_ONEOF(signal) {
    KJ_CASE_ONEOF(s, jsg::Ref<AbortSignal>) {
      return WeakRef(s.getWeakRef(js));
    }
    KJ_CASE_ONEOF(object, jsg::JsRef<jsg::JsObject>) {
      return WeakRef(jsg::WeakJsRef<jsg::JsObject>(js, object.getHandle(js)));
    }
  }
  KJ_UNREACHABLE;
}

void JsAbortSignal::visitForGc(jsg::GcVisitor& visitor) {
  KJ_SWITCH_ONEOF(signal) {
    KJ_CASE_ONEOF(s, jsg::Ref<AbortSignal>) {
      visitor.visit(s);
    }
    KJ_CASE_ONEOF(object, jsg::JsRef<jsg::JsObject>) {
      visitor.visit(object);
    }
  }
}

void JsAbortSignal::trackField(jsg::MemoryTracker& tracker, kj::StringPtr edgeName) const {
  KJ_SWITCH_ONEOF(signal) {
    KJ_CASE_ONEOF(s, jsg::Ref<AbortSignal>) {
      tracker.trackField(edgeName, s);
    }
    KJ_CASE_ONEOF(object, jsg::JsRef<jsg::JsObject>) {
      tracker.trackField(edgeName, object);
    }
  }
}

// ---------------------------------------------------------------------------------------------
// nativeOps('abort'): the operations of the TypeScript AbortSignal's (src/per_isolate/abort/).
// Each throws a TypeError for an argument it does not accept. Most take a TypeScript signal first,
// so they do nothing without TS_ABORT_SIGNAL; hasPendingReason() and pendingReason() take the
// handle that a signal keeps under workerd:abortSignalHandle.

namespace {

// The TypeScript signal `value`, the first argument of most ops: a signal, not an object that
// inherits from one.
jsg::JsObject requireSignal(jsg::Lock& js, v8::Local<v8::Value> value, kj::StringPtr op) {
  auto signal = jsg::JsValue(value);
  JSG_REQUIRE(JsAbortSignal::usesTypeScript() && tryGetFlag(js, signal) != kj::none, TypeError, op,
      "() expects an AbortSignal");
  return KJ_ASSERT_NONNULL(signal.tryCast<jsg::JsObject>());
}

// requireSignal(), as a reference, for an op that keeps the signal or passes it to its handle.
JsAbortSignal requireSignalRef(jsg::Lock& js, v8::Local<v8::Value> value, kj::StringPtr op) {
  return JSG_REQUIRE_NONNULL(JsAbortSignal::tryUnwrapTypeScript(js, jsg::JsValue(value)), TypeError,
      op, "() expects an AbortSignal");
}

// AbortSignalHandle's wrapper tag. The class is final, so the range of the tags of it and its
// subclasses has this one only.
uint16_t getHandleTag(jsg::Lock& js) {
  auto range = js.getWrappableTagRangeFor<AbortSignalHandle>();
  KJ_ASSERT(range.first == range.last, "AbortSignalHandle has subclasses");
  return static_cast<uint16_t>(range.first);
}

// The handle whose wrapper is args[0], which the bootstrap reads from a signal's
// workerd:abortSignalHandle, for an op whose function data is getHandleTag(). Unwrapping by the tag
// costs no type lookup, which matters to `aborted`, whose every read calls hasPendingReason(). The
// arguments keep the wrapper, and so the handle, alive through the call.
AbortSignalHandle& requireHandle(
    const v8::FunctionCallbackInfo<v8::Value>& args, kj::StringPtr op) {
  auto tag = jsg::callbackData(args).As<v8::Value>().As<v8::Uint32>()->Value();
  kj::Maybe<AbortSignalHandle&> handle;
  if (args[0]->IsObject()) {
    KJ_IF_SOME(wrappable,
        jsg::Wrappable::tryUnwrapFromShimWithTag(
            args.GetIsolate(), args[0].As<v8::Object>(), static_cast<uint16_t>(tag))) {
      handle = jsg::downcastWrappable<AbortSignalHandle>(wrappable);
    }
  }
  return JSG_REQUIRE_NONNULL(handle, TypeError, op, "() expects the handle of an AbortSignal");
}

// newDefaultReason(): the reason of an abort without one, as the C++ AbortSignal makes it from
// defaultAbortException() (jsg::Lock::exceptionToJsValue()): an AbortError with `retryable`, which
// the exception's DISCONNECTED type gives it. Its stack is empty, so that V8 captures none: the
// caller captures it with Error.captureStackTrace(), which leaves out the bootstrap's frames and
// replaces the empty stack in place.
void newDefaultReasonOp(const v8::FunctionCallbackInfo<v8::Value>& args) {
  jsg::liftKj(args, [&]() -> v8::Local<v8::Value> {
    auto& js = jsg::Lock::from(args.GetIsolate());
    auto reason =
        js.domException(kj::str("AbortError"), kj::str(DEFAULT_ABORT_MESSAGE), kj::String());
    reason.set(js, "retryable"_kj, js.boolean(true));
    return v8::Local<v8::Value>(reason);
  });
}

// settle(signal, reason): the first step of the signal's abort with `reason`, even undefined,
// which records the exception native consumers see, derived from the reason. That can run the
// reason's getters, and they can abort the signal: the exception of an abort that has taken place
// meanwhile is kept. A native abort records its exception before it starts (triggerAbort()), and
// that one is kept too. An abort without a reason does not call it (settledException()).
void settleOp(const v8::FunctionCallbackInfo<v8::Value>& args) {
  jsg::liftKj(args, [&]() {
    auto& js = jsg::Lock::from(args.GetIsolate());
    auto signal = requireSignal(js, args[0], "settle"_kj);
    auto reason = jsg::JsValue(args[1]);
    // The signal holds the handle's wrapper, and JavaScript cannot reach it, so the handle lives
    // through the getters.
    auto& handle = getOrCreateHandleOf(js, signal);
    if (handle.getException() != kj::none) {
      return;
    }
    auto exception = js.exceptionToKj(reason);
    if (tryGetSettledReason(js, signal) == kj::none) {
      handle.setException(kj::mv(exception));
    }
  });
}

// adoptSettled(source, signal): gives `signal` the exception of `source`, which has aborted, as
// the signal takes its reason (AbortSignal.any()). `signal` has not aborted, so has no exception
// of its own.
void adoptSettledOp(const v8::FunctionCallbackInfo<v8::Value>& args) {
  jsg::liftKj(args, [&]() {
    auto& js = jsg::Lock::from(args.GetIsolate());
    auto source = requireSignal(js, args[0], "adoptSettled"_kj);
    auto signal = requireSignal(js, args[1], "adoptSettled"_kj);
    JSG_REQUIRE(tryGetSettledReason(js, source) != kj::none, TypeError,
        "adoptSettled() expects a source that has aborted");
    KJ_IF_SOME(handle, tryGetHandleOf(js, source)) {
      KJ_IF_SOME(exception, handle.getException()) {
        getOrCreateHandleOf(js, signal).setException(exception.clone());
      }
    }
  });
}

// runNativeSteps(signal): the native part of the abort steps of a signal that has aborted
// (AbortSignalHandle::runNativeSteps()). Only a signal with a handle has any.
void runNativeStepsOp(const v8::FunctionCallbackInfo<v8::Value>& args) {
  jsg::liftKj(args, [&]() {
    auto& js = jsg::Lock::from(args.GetIsolate());
    auto signal = requireSignal(js, args[0], "runNativeSteps"_kj);
    auto reason = JSG_REQUIRE_NONNULL(tryGetSettledReason(js, signal), TypeError,
        "runNativeSteps() expects a signal that has aborted");
    KJ_IF_SOME(handle, tryGetHandleOf(js, signal)) {
      // A copy, since the steps run code that could replace the handle's.
      auto exception = settledException(handle);
      handle.runNativeSteps(js, exception, reason);
    }
  });
}

// hasPendingReason(handle): whether an abort reason has arrived over RPC for the signal whose
// handle is `handle` (AbortSignalHandle::hasPendingReason()). Takes the handle rather than the
// signal, as `aborted` reads it each time.
void hasPendingReasonOp(const v8::FunctionCallbackInfo<v8::Value>& args) {
  jsg::liftKj(args, [&]() -> v8::Local<v8::Value> {
    auto& js = jsg::Lock::from(args.GetIsolate());
    auto& handle = requireHandle(args, "hasPendingReason"_kj);
    return v8::Local<v8::Value>(jsg::JsValue(js.boolean(handle.hasPendingReason())));
  });
}

// pendingReason(handle): the abort reason that has arrived over RPC, or undefined
// (AbortSignalHandle::deserializePendingReason()).
void pendingReasonOp(const v8::FunctionCallbackInfo<v8::Value>& args) {
  jsg::liftKj(args, [&]() -> v8::Local<v8::Value> {
    auto& js = jsg::Lock::from(args.GetIsolate());
    auto& handle = requireHandle(args, "pendingReason"_kj);
    KJ_IF_SOME(reason, handle.deserializePendingReason(js)) {
      return v8::Local<v8::Value>(reason);
    }
    return v8::Local<v8::Value>(js.undefined());
  });
}

// observe(signal): arms the RPC subscription of a signal received over RPC, now that its abort
// can be observed (AbortSignalHandle::subscribeToRpcAbort()).
void observeOp(const v8::FunctionCallbackInfo<v8::Value>& args) {
  jsg::liftKj(args, [&]() {
    auto& js = jsg::Lock::from(args.GetIsolate());
    auto signal = requireSignalRef(js, args[0], "observe"_kj);
    KJ_IF_SOME(handle, signal.tryGetHandle(js)) {
      handle.subscribeToRpcAbort(js, signal);
    }
  });
}

// scheduleTimeout(signal, delay): aborts the signal with a TimeoutError once `delay`
// milliseconds have passed, as AbortSignal.timeout() does. The timer holds the signal until then,
// or until the request ends. Requires an active request, as setTimeout() does.
void scheduleTimeoutOp(const v8::FunctionCallbackInfo<v8::Value>& args) {
  jsg::liftKj(args, [&]() {
    auto& js = jsg::Lock::from(args.GetIsolate());
    auto signal = requireSignalRef(js, args[0], "scheduleTimeout"_kj);
    JSG_REQUIRE(!signal.getNeverAborts(js), TypeError,
        "scheduleTimeout() expects an AbortSignal that can abort");
    JSG_REQUIRE(args[1]->IsNumber(), TypeError, "scheduleTimeout() expects a number");
    double delay = args[1].As<v8::Number>()->Value();

    auto context = js.v8Context();
    auto& global = jsg::extractInternalPointer<ServiceWorkerGlobalScope, true>(
        js.v8Isolate, context, context->Global(), jsg::kNonResourceWrappableTagRange);
    global.setTimeoutInternal([signal = kj::mv(signal)](jsg::Lock& js) mutable {
      signal.triggerAbort(js,
          JSG_KJ_EXCEPTION(
              DISCONNECTED, DOMTimeoutError, "The operation was aborted due to timeout"));
    }, delay, "AbortSignal.timeout"_kj);
  });
}

// getNativeRegistrationCount(signal): AbortSignalHandle::getNativeRegistrationCount(), or 0.
void getNativeRegistrationCountOp(const v8::FunctionCallbackInfo<v8::Value>& args) {
  jsg::liftKj(args, [&]() -> v8::Local<v8::Value> {
    auto& js = jsg::Lock::from(args.GetIsolate());
    auto signal = requireSignal(js, args[0], "getNativeRegistrationCount"_kj);
    KJ_IF_SOME(handle, tryGetHandleOf(js, signal)) {
      return v8::Local<v8::Value>(jsg::JsValue(js.num(handle.getNativeRegistrationCount())));
    }
    return v8::Local<v8::Value>(jsg::JsValue(js.num(0)));
  });
}

// dropRpcTriggers(signal): AbortSignalHandle::dropRpcTriggers().
void dropRpcTriggersOp(const v8::FunctionCallbackInfo<v8::Value>& args) {
  jsg::liftKj(args, [&]() {
    auto& js = jsg::Lock::from(args.GetIsolate());
    auto signal = requireSignal(js, args[0], "dropRpcTriggers"_kj);
    KJ_IF_SOME(handle, tryGetHandleOf(js, signal)) {
      handle.dropRpcTriggers();
    }
  });
}

}  // namespace

void initializeTypeScriptAbortOps(jsg::Lock& js, jsg::JsObject ops) {
  setNativeOp(js, ops, "newDefaultReason"_kj, newDefaultReasonOp);
  setNativeOp(js, ops, "settle"_kj, settleOp);
  setNativeOp(js, ops, "adoptSettled"_kj, adoptSettledOp);
  setNativeOp(js, ops, "runNativeSteps"_kj, runNativeStepsOp);
  auto handleTag = js.num(getHandleTag(js));
  setNativeOp(js, ops, "hasPendingReason"_kj, hasPendingReasonOp, handleTag);
  setNativeOp(js, ops, "pendingReason"_kj, pendingReasonOp, handleTag);
  setNativeOp(js, ops, "observe"_kj, observeOp);
  setNativeOp(js, ops, "scheduleTimeout"_kj, scheduleTimeoutOp);
  setNativeOp(js, ops, "getNativeRegistrationCount"_kj, getNativeRegistrationCountOp);
  setNativeOp(js, ops, "dropRpcTriggers"_kj, dropRpcTriggersOp);
}

}  // namespace workerd::api
