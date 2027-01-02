// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include "event-target-bootstrap.h"

#include "basics.h"
#include "events.h"
#include "js-event-target.h"
#include "performance.h"
#include "web-socket.h"

#include <cmath>

namespace workerd::api {

namespace {

// EventTarget and Event are registered in EW_BASICS_ISOLATE_TYPES, so their handlers are always
// present. Asserting keeps the callers (raw bootstrap callbacks) free of a failure mode they
// could not act on.
const jsg::TypeHandler<jsg::Ref<EventTarget>>& eventTargetHandler(jsg::Lock& js) {
  return KJ_ASSERT_NONNULL(js.tryGetTypeHandler<jsg::Ref<EventTarget>>(),
      "EventTarget is missing from the isolate type list");
}

const jsg::TypeHandler<jsg::Ref<Event>>& eventHandler(jsg::Lock& js) {
  return KJ_ASSERT_NONNULL(
      js.tryGetTypeHandler<jsg::Ref<Event>>(), "Event is missing from the isolate type list");
}

jsg::Ref<EventTarget> requireEventTarget(
    jsg::Lock& js, jsg::JsValue target, kj::StringPtr functionName) {
  return JSG_REQUIRE_NONNULL(eventTargetHandler(js).tryUnwrap(js, target), TypeError, functionName,
      "() expects an EventTarget");
}

kj::String requireType(jsg::Lock& js, jsg::JsValue type, kj::StringPtr functionName) {
  auto str = JSG_REQUIRE_NONNULL(
      type.tryCast<jsg::JsString>(), TypeError, functionName, "() expects a string event type");
  return str.toString(js);
}

// The Function::Wrapper of a handler built from a JS function: converts as the HandlerFunction
// that JSG unwraps from a JS function does (an undefined result is no result).
jsg::Optional<jsg::Value> callJsEventHandler(jsg::Lock& js,
    v8::Local<v8::Value> receiver,
    v8::Local<v8::Function> fn,
    jsg::Ref<Event> event) {
  return js.withinHandleScope([&]() -> jsg::Optional<jsg::Value> {
    v8::Local<v8::Value> argv[] = {eventHandler(js).wrap(js, kj::mv(event))};
    auto result = jsg::check(fn->Call(js.v8Context(), receiver, kj::size(argv), argv));
    if (result->IsUndefined()) {
      return kj::none;
    }
    return jsg::Value(js.v8Isolate, result);
  });
}

}  // namespace

void EventTargetBootstrap::setListenerCountHook(
    jsg::Lock& js, jsg::JsValue target, jsg::JsValue type, jsg::JsValue hook) {
  static constexpr auto kName = "setListenerCountHook"_kjc;
  auto self = requireEventTarget(js, target, kName);
  auto typeStr = requireType(js, type, kName);
  auto fn = JSG_REQUIRE_NONNULL(
      hook.tryCast<jsg::JsFunction>(), TypeError, kName, "() expects a function");

  for (auto& entry: self->listenerCountHooks) {
    if (entry.type == typeStr) {
      entry.hook = fn.addRef(js);
      return;
    }
  }
  self->listenerCountHooks.add(EventTarget::ListenerCountHook{
    .type = kj::mv(typeStr),
    .hook = fn.addRef(js),
  });
}

jsg::JsValue EventTargetBootstrap::getEventHandlerAttribute(
    jsg::Lock& js, jsg::JsValue target, jsg::JsValue type) {
  static constexpr auto kName = "getEventHandlerAttribute"_kjc;
  auto self = requireEventTarget(js, target, kName);
  auto typeStr = requireType(js, type, kName);
  KJ_IF_SOME(value, self->getEventHandlerAttribute(js, typeStr)) {
    return value;
  }
  return js.null();
}

void EventTargetBootstrap::setEventHandlerAttribute(
    jsg::Lock& js, jsg::JsValue target, jsg::JsValue type, jsg::JsValue value) {
  static constexpr auto kName = "setEventHandlerAttribute"_kjc;
  auto self = requireEventTarget(js, target, kName);
  auto typeStr = requireType(js, type, kName);

  // Mirrors JSG's unwrapping of a setter's OneOf<HandlerFunction, JsValue> argument: a function
  // becomes the handler, invoked with the global object as its receiver; any other value is
  // passed through for setEventHandlerAttribute() to classify.
  using Handler = kj::OneOf<EventTarget::HandlerFunction, jsg::JsValue>;
  KJ_IF_SOME(fn, value.tryCast<jsg::JsFunction>()) {
    auto handler = EventTarget::HandlerFunction(&callJsEventHandler,
        jsg::Value(js.v8Isolate, js.v8Context()->Global()),
        jsg::V8Ref<v8::Function>(js.v8Isolate, v8::Local<v8::Function>(fn)));
    self->setEventHandlerAttribute(js, typeStr, Handler(kj::mv(handler)));
  } else {
    self->setEventHandlerAttribute(js, typeStr, Handler(value));
  }
}

jsg::JsValue EventTargetBootstrap::dispatchEvent(jsg::Lock& js,
    jsg::JsValue target,
    jsg::JsValue event,
    ReportListenerExceptions reportListenerExceptions) {
  auto self = requireEventTarget(js, target, "dispatchEvent"_kjc);
  auto ev = JSG_REQUIRE_NONNULL(
      eventHandler(js).tryUnwrap(js, event), TypeError, "dispatchEvent() expects an Event");

  auto policy = reportListenerExceptions == ReportListenerExceptions::YES
      ? JsEventTarget::DispatchExceptionPolicy::REPORT
      : JsEventTarget::DispatchExceptionPolicy::PROPAGATE;
  auto result = JsEventTarget::from(js, *self).dispatch(js, kj::mv(ev), policy);
  KJ_IF_SOME(exception, result.firstException) {
    auto record = js.objNoProto();
    record.set(js, "exception"_kj, exception.getHandle(js));
    return record;
  }
  return js.undefined();
}

// The createTrusted*Event() functions create C++ events directly rather than through JsEvent,
// whose factories make the events C++ fires. Only the seam's C++ arm uses createTrustedEvent(); its
// TypeScript arm makes a TypeScript Event. Both arms make the value events here, which the
// TypeScript EventTarget adopts as it does the runtime's other C++ events.

jsg::JsValue EventTargetBootstrap::createTrustedEvent(jsg::Lock& js, jsg::JsValue type) {
  auto typeStr = requireType(js, type, "createTrustedEvent"_kjc);
  return jsg::JsValue(
      // NOLINTNEXTLINE(workerd-legacy-event-dispatch): see above.
      eventHandler(js).wrap(js, js.alloc<Event>(kj::mv(typeStr), Event::Init{}, Trusted::YES)));
}

jsg::JsValue EventTargetBootstrap::createTrustedMessageEvent(jsg::Lock& js,
    jsg::JsValue type,
    jsg::JsValue data,
    jsg::JsValue source,
    jsg::JsValue lastEventId,
    jsg::JsValue origin) {
  static constexpr auto kName = "createTrustedMessageEvent"_kjc;
  auto typeStr = requireType(js, type, kName);
  kj::Maybe<messageevent::MessagePort> maybeSource;
  if (!source.isNullOrUndefined()) {
    maybeSource = JSG_REQUIRE_NONNULL(messageevent::MessagePort::tryFrom(js, source), TypeError,
        kName, "() expects a MessagePort source");
  }
  kj::String lastEventIdStr;
  if (!lastEventId.isUndefined()) {
    lastEventIdStr = JSG_REQUIRE_NONNULL(
        lastEventId.tryCast<jsg::JsString>(), TypeError, kName, "() expects a string lastEventId")
                         .toString(js);
  }
  kj::Maybe<kj::String> maybeOrigin;
  if (!origin.isNullOrUndefined()) {
    maybeOrigin = JSG_REQUIRE_NONNULL(
        origin.tryCast<jsg::JsString>(), TypeError, kName, "() expects a string origin")
                      .toString(js);
  }

  // MessageEvent is registered in EW_EVENTS_ISOLATE_TYPES alongside EventTarget.
  auto& handler = KJ_ASSERT_NONNULL(js.tryGetTypeHandler<jsg::Ref<MessageEvent>>(),
      "MessageEvent is missing from the isolate type list");
  return jsg::JsValue(handler.wrap(js,
      // NOLINTNEXTLINE(workerd-legacy-event-dispatch): see createTrustedEvent().
      js.alloc<MessageEvent>(js, kj::mv(typeStr), data, kj::mv(lastEventIdStr), kj::mv(maybeSource),
          MessageEvent::SerializedOrigin{kj::mv(maybeOrigin)})));
}

jsg::JsValue EventTargetBootstrap::createTrustedOpenEvent(jsg::Lock& js) {
  // OpenEvent is registered in EW_EVENTS_ISOLATE_TYPES alongside EventTarget.
  auto& handler = KJ_ASSERT_NONNULL(js.tryGetTypeHandler<jsg::Ref<OpenEvent>>(),
      "OpenEvent is missing from the isolate type list");
  // NOLINTNEXTLINE(workerd-legacy-event-dispatch): see createTrustedEvent().
  return jsg::JsValue(handler.wrap(js, js.alloc<OpenEvent>()));
}

jsg::JsValue EventTargetBootstrap::createTrustedErrorEvent(jsg::Lock& js, jsg::JsValue error) {
  // ErrorEvent is registered in EW_EVENTS_ISOLATE_TYPES alongside EventTarget.
  auto& handler = KJ_ASSERT_NONNULL(js.tryGetTypeHandler<jsg::Ref<ErrorEvent>>(),
      "ErrorEvent is missing from the isolate type list");
  // NOLINTNEXTLINE(workerd-legacy-event-dispatch): see createTrustedEvent().
  return jsg::JsValue(handler.wrap(js, js.alloc<ErrorEvent>(js, error)));
}

void EventTargetBootstrap::reportListenerError(jsg::Lock& js, jsg::JsValue exception) {
  EventTarget::reportListenerError(js, exception);
}

namespace {

// The C++ object of `value` if `value` is itself a wrapper of T or a subclass of T. Unlike
// TypeHandler::tryUnwrap(), this does not accept an object that merely inherits from a wrapper:
// the TypeScript classes keep their state on the object they are given, which must be the
// object C++ finds when it looks for the wrapper.
template <typename T>
kj::Maybe<T&> tryUnwrapExactly(jsg::Lock& js, jsg::JsValue value) {
  KJ_IF_SOME(object, value.tryCast<jsg::JsObject>()) {
    auto handle = v8::Local<v8::Object>(object);
    // The global scope is never T's own wrapper. Its tag, the context global's, is outside T's
    // range, so unwrapFromShimInRangeOrAbort() would abort for it, and whether HasInstance()
    // accepts the global proxy depends on which templates JSG builds the global from.
    if (handle->StrictEquals(js.v8Context()->Global())) {
      return kj::none;
    }
    if (js.getTemplateFor<T>()->HasInstance(handle)) {
      return jsg::downcastWrappable<T>(*jsg::Wrappable::unwrapFromShimInRangeOrAbort(
          js.v8Isolate, handle, js.getWrappableTagRangeFor<T>()));
    }
  }
  return kj::none;
}

template <typename T>
void addConstructor(jsg::Lock& js, jsg::JsObject record, kj::StringPtr name) {
  auto constructor = jsg::check(js.getTemplateFor<T>()->GetFunction(js.v8Context()));
  record.set(js, name, jsg::JsValue(constructor));
}

}  // namespace

jsg::JsValue EventTargetBootstrap::describeNativeTarget(jsg::Lock& js, jsg::JsValue value) {
  KJ_IF_SOME(target, tryUnwrapExactly<EventTarget>(js, value)) {
    return js.arr(target.getObservedListenerTypes(),
        [](jsg::Lock& js, const kj::StringPtr& type) -> jsg::JsValue { return js.str(type); });
  }
  return js.undefined();
}

void EventTargetBootstrap::nativeListenerCountChanged(
    jsg::Lock& js, jsg::JsValue target, jsg::JsValue type, jsg::JsValue count) {
  static constexpr auto kName = "nativeListenerCountChanged"_kjc;
  // Number.MAX_SAFE_INTEGER, which no count reaches, and which a size_t holds.
  static constexpr double kMaxCount = 9007199254740991.0;
  auto& self = JSG_REQUIRE_NONNULL(
      tryUnwrapExactly<EventTarget>(js, target), TypeError, kName, "() expects a C++ EventTarget");
  auto typeStr = requireType(js, type, kName);
  bool observed = false;
  for (auto& observedType: self.getObservedListenerTypes()) {
    if (observedType == typeStr) {
      observed = true;
      break;
    }
  }
  JSG_REQUIRE(observed, TypeError, kName, "() expects an event type that the target observes");
  auto number = JSG_REQUIRE_NONNULL(
      count.tryCast<jsg::JsNumber>(), TypeError, kName, "() expects a number count");
  auto value = KJ_ASSERT_NONNULL(number.value(js));
  // NaN fails every comparison.
  bool isCount = value >= 0 && value <= kMaxCount && std::floor(value) == value;
  JSG_REQUIRE(isCount, TypeError, kName, "() expects an integer count of zero or more");
  self.listenerCountChanged(js, typeStr, static_cast<size_t>(value));
}

jsg::JsValue EventTargetBootstrap::describeNativeEvent(jsg::Lock& js, jsg::JsValue value) {
  KJ_IF_SOME(event, tryUnwrapExactly<Event>(js, value)) {
    uint32_t flags = 0;
    auto add = [&flags](bool set, NativeEventFlag flag) {
      if (set) flags |= static_cast<uint32_t>(flag);
    };
    add(event.getIsTrusted(), NativeEventFlag::TRUSTED);
    add(event.getBubbles(), NativeEventFlag::BUBBLES);
    add(event.getCancelable(), NativeEventFlag::CANCELABLE);
    add(event.getComposed(), NativeEventFlag::COMPOSED);
    add(event.isStopped(), NativeEventFlag::STOPPED);
    add(event.isPreventDefault(), NativeEventFlag::CANCELED);
    add(event.getCancelBubble(), NativeEventFlag::PROPAGATION_STOPPED);
    return js.arr(jsg::JsValue(js.str(event.getType())), jsg::JsValue(js.num(flags)));
  }
  return js.undefined();
}

jsg::JsValue EventTargetBootstrap::getNativeConstructors(jsg::Lock& js) {
  auto record = js.objNoProto();
  addConstructor<EventTarget>(js, record, "EventTarget"_kj);
  // Only the class, which events/install.ts re-parents; no signal is made or read here.
  // NOLINTNEXTLINE(workerd-legacy-abort-signal)
  addConstructor<AbortSignal>(js, record, "AbortSignal"_kj);
  addConstructor<WebSocket>(js, record, "WebSocket"_kj);
  addConstructor<Performance>(js, record, "Performance"_kj);
  addConstructor<Event>(js, record, "Event"_kj);
  addConstructor<ExtendableEvent>(js, record, "ExtendableEvent"_kj);
  return record;
}

}  // namespace workerd::api
