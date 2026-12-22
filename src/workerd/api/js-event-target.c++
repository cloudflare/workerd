// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include "js-event-target.h"

#include <workerd/api/blob.h>
#include <workerd/api/per-isolate-bootstrap.h>
#include <workerd/util/autogate.h>

namespace workerd::api {

namespace {

bool usesTypeScriptEventTarget() {
  return util::Autogate::isEnabled(util::AutogateKey::TS_EVENT_TARGET);
}

// The V8-private key under which the TypeScript EventTarget keeps an adopted target's state
// (src/per_isolate/events/event-target.ts).
constexpr kj::StringPtr TARGET_STATE_KEY = "workerd:eventTargetState"_kj;

// Whether execution is terminating or an exception is propagating, as when a method is called as
// the stack unwinds. A V8 call that takes the context would then clear the termination or the
// exception, so the TypeScript arm makes none: a question is answered as for a target with no
// listeners, and a call into JavaScript throws, leaving the termination or exception pending.
bool cannotCallJavaScript(jsg::Lock& js) {
  return js.v8Isolate->IsExecutionTerminating() || js.v8Isolate->HasPendingException();
}

// The events/cpp_exports function `name`, which C++ calls with an undefined receiver. The assert
// turns a call inside a no-JS scope, such as V8's deserializer, into a named failure rather than a
// V8 fatal.
jsg::JsFunction getCppExport(jsg::Lock& js, kj::StringPtr name) {
  KJ_ASSERT(!js.isJavascriptExecutionDisallowed(),
      "attempted to call into the TypeScript EventTarget during a no-JS scope", name);
  if (cannotCallJavaScript(js)) {
    throw jsg::JsExceptionThrown();
  }
  return KJ_REQUIRE_NONNULL(tryGetBootstrapFunction(js, "events/cpp_exports"_kj, name),
      "missing events/cpp_exports function", name);
}

template <jsg::IsJsValue... Args>
jsg::JsValue callCppExport(jsg::Lock& js, kj::StringPtr name, Args... args) {
  return getCppExport(js, name).call(js, js.undefined(), args...);
}

const jsg::TypeHandler<jsg::Ref<Event>>& eventHandler(jsg::Lock& js) {
  return KJ_ASSERT_NONNULL(
      js.tryGetTypeHandler<jsg::Ref<Event>>(), "Event is missing from the isolate type list");
}

}  // namespace

JsEvent JsEvent::fromTypeScript(jsg::Lock& js, jsg::JsValue event) {
  return JsEvent(jsg::JsRef(js, KJ_ASSERT_NONNULL(event.tryCast<jsg::JsObject>())));
}

JsEvent JsEvent::createTrusted(jsg::Lock& js, kj::StringPtr type) {
  if (usesTypeScriptEventTarget()) {
    return fromTypeScript(js, callCppExport(js, "createTrustedEvent"_kj, js.str(type)));
  }
  return js.alloc<Event>(type, Event::Init{}, Trusted::YES);
}

JsEvent JsEvent::createMessageEvent(jsg::Lock& js, kj::OneOf<jsg::JsValue, jsg::Ref<Blob>> data) {
  if (usesTypeScriptEventTarget()) {
    jsg::JsValue value = js.undefined();
    KJ_SWITCH_ONEOF(data) {
      KJ_CASE_ONEOF(jsValue, jsg::JsValue) {
        value = jsValue;
      }
      KJ_CASE_ONEOF(blob, jsg::Ref<Blob>) {
        auto& handler = KJ_ASSERT_NONNULL(
            js.tryGetTypeHandler<jsg::Ref<Blob>>(), "Blob is missing from the isolate type list");
        value = jsg::JsValue(handler.wrap(js, kj::mv(blob)));
      }
    }
    return fromTypeScript(js, callCppExport(js, "createMessageEvent"_kj, value));
  }
  KJ_SWITCH_ONEOF(data) {
    KJ_CASE_ONEOF(value, jsg::JsValue) {
      return js.alloc<MessageEvent>(js, value, kj::String(), kj::none, kj::none, Trusted::YES);
    }
    KJ_CASE_ONEOF(blob, jsg::Ref<Blob>) {
      return js.alloc<MessageEvent>(
          js, kj::str("message"), kj::mv(blob), kj::String(), kj::none, kj::none, Trusted::YES);
    }
  }
  KJ_UNREACHABLE;
}

JsEvent JsEvent::createCloseEvent(jsg::Lock& js, uint code, kj::String reason, bool wasClean) {
  if (usesTypeScriptEventTarget()) {
    // The C++ CloseEvent keeps the code as an int.
    return fromTypeScript(js,
        callCppExport(js, "createCloseEvent"_kj, js.num(static_cast<int32_t>(code)), js.str(reason),
            js.boolean(wasClean)));
  }
  return js.alloc<CloseEvent>(code, kj::mv(reason), wasClean);
}

JsEvent JsEvent::createErrorEvent(jsg::Lock& js, ErrorEvent::ErrorEventInit init) {
  if (usesTypeScriptEventTarget()) {
    // A trusted ErrorEvent takes none of the init's bubbles, cancelable or composed, as the C++
    // one doesn't.
    auto str = [&](kj::Maybe<kj::String>& value) -> jsg::JsValue {
      KJ_IF_SOME(s, value) {
        return js.str(s);
      }
      return js.str();
    };
    jsg::JsValue error = js.undefined();
    KJ_IF_SOME(value, init.error) {
      error = value.getHandle(js);
    }
    return fromTypeScript(js,
        callCppExport(js, "createErrorEvent"_kj, str(init.message), str(init.filename),
            js.num(init.lineno.orDefault(0)), js.num(init.colno.orDefault(0)), error));
  }
  return js.alloc<ErrorEvent>(kj::mv(init));
}

JsEvent JsEvent::createPromiseRejectionEvent(jsg::Lock& js,
    v8::PromiseRejectEvent type,
    jsg::V8Ref<v8::Promise> promise,
    jsg::Value reason) {
  if (usesTypeScriptEventTarget()) {
    return fromTypeScript(js,
        callCppExport(js, "createPromiseRejectionEvent"_kj,
            js.str(PromiseRejectionEvent::getTypeName(type)), jsg::JsValue(promise.getHandle(js)),
            jsg::JsValue(reason.getHandle(js))));
  }
  return js.alloc<PromiseRejectionEvent>(type, kj::mv(promise), kj::mv(reason));
}

void JsEvent::forcePreventDefault(jsg::Lock& js) {
  if (usesTypeScriptEventTarget()) {
    auto forcePreventDefault = getCppExport(js, "forcePreventDefault"_kj);
    forcePreventDefault.call(js, js.undefined(), toJs(js));
    return;
  }
  event.get<jsg::Ref<Event>>()->forcePreventDefault();
}

void JsEvent::stopImmediatePropagation(jsg::Lock& js) {
  if (usesTypeScriptEventTarget()) {
    auto stopImmediatePropagation = getCppExport(js, "stopImmediatePropagation"_kj);
    stopImmediatePropagation.call(js, js.undefined(), toJs(js));
    return;
  }
  event.get<jsg::Ref<Event>>()->stopImmediatePropagation();
}

jsg::JsObject JsEvent::toJs(jsg::Lock& js) {
  KJ_SWITCH_ONEOF(event) {
    KJ_CASE_ONEOF(native, jsg::Ref<Event>) {
      KJ_IF_SOME(handle, native.tryGetHandle(js)) {
        return jsg::JsObject(handle);
      }
      // JSG wraps the event as its own class, a subclass of Event's.
      return KJ_ASSERT_NONNULL(
          jsg::JsValue(eventHandler(js).wrap(js, native.addRef())).tryCast<jsg::JsObject>());
    }
    KJ_CASE_ONEOF(object, jsg::JsRef<jsg::JsObject>) {
      return object.getHandle(js);
    }
  }
  KJ_UNREACHABLE;
}

JsEventTarget::DispatchExceptionPolicy JsEventTarget::effectiveExceptionPolicy(
    jsg::Lock& js, DispatchExceptionPolicy desired) {
  return EventTarget::effectiveExceptionPolicy(js, desired);
}

JsEventTarget JsEventTarget::from(jsg::Lock& js, EventTarget& target) {
  auto ref = jsg::_jsgThis(&target);
  if (!usesTypeScriptEventTarget()) {
    return JsEventTarget(kj::mv(ref));
  }
  // The global scope is the only target that is also a context global.
  if (dynamic_cast<jsg::ContextGlobal*>(&target) != nullptr) {
    return JsEventTarget(TypeScriptTarget{.isGlobalScope = true, .wrapper = kj::none});
  }
  return JsEventTarget(TypeScriptTarget{.isGlobalScope = false,
    .wrapper = ref.tryGetHandle(js).map(
        [](v8::Local<v8::Object> handle) { return jsg::JsObject(handle); })});
}

kj::Maybe<jsg::JsValue> JsEventTarget::tryGetTypeScriptTarget(
    jsg::Lock& js, const TypeScriptTarget& target) {
  if (target.isGlobalScope) {
    return js.undefined();
  }
  return target.wrapper.map([](jsg::JsObject wrapper) { return jsg::JsValue(wrapper); });
}

kj::Maybe<jsg::JsValue> JsEventTarget::tryGetAdoptedTypeScriptTarget(
    jsg::Lock& js, const TypeScriptTarget& target) {
  if (cannotCallJavaScript(js)) {
    // No listener can run. Not calling the bootstrap also lets removeAllListeners() run as the
    // stack unwinds.
    return kj::none;
  }
  if (target.isGlobalScope) {
    return js.undefined();
  }
  KJ_IF_SOME(wrapper, target.wrapper) {
    jsg::JsObject object = wrapper;
    if (object.hasPrivate(js, TARGET_STATE_KEY)) {
      return jsg::JsValue(object);
    }
  }
  return kj::none;
}

JsEventTarget::DispatchResult JsEventTarget::dispatch(
    jsg::Lock& js, JsEvent event, DispatchExceptionPolicy policy) {
  KJ_SWITCH_ONEOF(target) {
    KJ_CASE_ONEOF(native, jsg::Ref<EventTarget>) {
      return native->dispatchEventImpl(js, kj::mv(event.event.get<jsg::Ref<Event>>()), policy);
    }
    KJ_CASE_ONEOF(ts, TypeScriptTarget) {
      // A target with no listeners still has to be given the event if it has a wrapper, which may
      // have an on<type> property that the dispatch calls.
      KJ_IF_SOME(value, tryGetTypeScriptTarget(js, ts)) {
        auto report = js.boolean(policy == DispatchExceptionPolicy::REPORT);
        // Looked up before toJs(), which can wrap a C++ event: it throws if JavaScript cannot run.
        auto dispatch = getCppExport(js, "dispatch"_kj);
        auto result = dispatch.call(js, js.undefined(), value, event.toJs(js), report);
        // A boolean if no listener threw, else a record of the result and the first exception.
        KJ_IF_SOME(outcome, result.tryCast<jsg::JsObject>()) {
          return {.result = outcome.get(js, "result"_kj).isTrue(),
            .firstException = jsg::JsRef(js, outcome.get(js, "exception"_kj))};
        }
        return {.result = result.isTrue(), .firstException = kj::none};
      }
      return {.result = true, .firstException = kj::none};
    }
  }
  KJ_UNREACHABLE;
}

size_t JsEventTarget::getListenerCount(jsg::Lock& js, kj::StringPtr type) {
  const kj::StringPtr types[] = {type};
  return getListenerCount(js, types);
}

size_t JsEventTarget::getListenerCount(jsg::Lock& js, kj::ArrayPtr<const kj::StringPtr> types) {
  KJ_SWITCH_ONEOF(target) {
    KJ_CASE_ONEOF(native, jsg::Ref<EventTarget>) {
      size_t count = 0;
      for (auto& type: types) {
        count += native->getHandlerCount(type);
      }
      return count;
    }
    KJ_CASE_ONEOF(ts, TypeScriptTarget) {
      KJ_IF_SOME(value, tryGetAdoptedTypeScriptTarget(js, ts)) {
        v8::LocalVector<v8::Value> args(js.v8Isolate);
        args.reserve(types.size() + 1);
        args.push_back(value);
        for (auto& type: types) {
          args.push_back(js.str(type));
        }
        auto count = getCppExport(js, "listenerCount"_kj).call(js, js.undefined(), args);
        return KJ_ASSERT_NONNULL(KJ_ASSERT_NONNULL(count.tryCast<jsg::JsNumber>()).value(js));
      }
      return 0;
    }
  }
  KJ_UNREACHABLE;
}

kj::Array<kj::String> JsEventTarget::getListenerTypes(jsg::Lock& js) {
  KJ_SWITCH_ONEOF(target) {
    KJ_CASE_ONEOF(native, jsg::Ref<EventTarget>) {
      return KJ_MAP(type, native->getHandlerNames()) { return kj::str(type); };
    }
    KJ_CASE_ONEOF(ts, TypeScriptTarget) {
      KJ_IF_SOME(value, tryGetAdoptedTypeScriptTarget(js, ts)) {
        auto types =
            KJ_ASSERT_NONNULL(callCppExport(js, "listenerTypes"_kj, value).tryCast<jsg::JsArray>());
        auto result = kj::heapArrayBuilder<kj::String>(types.size());
        for (auto i: kj::zeroTo(types.size())) {
          result.add(types.get(js, i).toString(js));
        }
        return result.finish();
      }
      return nullptr;
    }
  }
  KJ_UNREACHABLE;
}

void JsEventTarget::removeAllListeners(jsg::Lock& js) {
  KJ_SWITCH_ONEOF(target) {
    KJ_CASE_ONEOF(native, jsg::Ref<EventTarget>) {
      native->removeAllHandlers();
    }
    KJ_CASE_ONEOF(ts, TypeScriptTarget) {
      KJ_IF_SOME(value, tryGetAdoptedTypeScriptTarget(js, ts)) {
        callCppExport(js, "removeAllListeners"_kj, value);
      }
    }
  }
}

void JsEventTarget::enableWarningOnSpecialEvents(jsg::Lock& js) {
  KJ_SWITCH_ONEOF(target) {
    KJ_CASE_ONEOF(native, jsg::Ref<EventTarget>) {
      native->enableWarningOnSpecialEvents();
    }
    KJ_CASE_ONEOF(ts, TypeScriptTarget) {
      KJ_ASSERT(ts.isGlobalScope, "only the global scope warns of special event types");
      v8::LocalVector<v8::Value> noArgs(js.v8Isolate);
      getCppExport(js, "enableWarningOnSpecialEvents"_kj).call(js, js.undefined(), noArgs);
    }
  }
}

kj::Maybe<jsg::JsValue> JsEventTarget::getEventHandlerAttribute(jsg::Lock& js, kj::StringPtr type) {
  auto& ts = KJ_ASSERT_NONNULL(target.tryGet<TypeScriptTarget>(),
      "the C++ EventTarget keeps its own event handler attributes");
  KJ_IF_SOME(value, tryGetAdoptedTypeScriptTarget(js, ts)) {
    auto attribute = callCppExport(js, "getEventHandlerAttribute"_kj, value, js.str(type));
    if (!attribute.isNull()) {
      return attribute;
    }
  }
  return kj::none;
}

void JsEventTarget::setEventHandlerAttribute(
    jsg::Lock& js, kj::StringPtr type, jsg::JsValue value) {
  auto& ts = KJ_ASSERT_NONNULL(target.tryGet<TypeScriptTarget>(),
      "the C++ EventTarget keeps its own event handler attributes");
  // As a dispatch does, this adopts a target that has no state yet. The target has a wrapper,
  // since its attribute's setter was called on it.
  auto targetValue = KJ_ASSERT_NONNULL(tryGetTypeScriptTarget(js, ts));
  callCppExport(js, "setEventHandlerAttribute"_kj, targetValue, js.str(type), value);
}

}  // namespace workerd::api
