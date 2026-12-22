// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#pragma once

// The runtime's way to fire events at its own event targets (the global scope, AbortSignal,
// WebSocket, ...) and to ask which listeners they have. Runtime code goes through JsEventTarget
// and JsEvent rather than calling EventTarget's dispatch and listener methods directly, so that
// EventTarget and Event can move to the per-isolate bootstrap (src/per_isolate/events/) without
// touching each call site again. The API is limited to what the runtime needs.
//
// Each method has two arms, which the TS_EVENT_TARGET autogate chooses between. Without it, the
// method forwards to the C++ EventTarget or creates a C++ event. Under it, the method calls the
// TypeScript EventTarget through the table src/per_isolate/events/cpp_exports.ts gives C++, which
// adopts the runtime's C++ targets and events. A C++ target that has no wrapper, or whose wrapper
// the TypeScript EventTarget has not adopted, has no listeners, so a question about its listeners
// is answered without calling JavaScript. A dispatch still calls it for a target with a wrapper,
// whose on<type> property the dispatch reads, but not for one without. The global scope's
// listeners live in the bootstrap, so a method on the global scope always calls it. While execution
// is terminating or an exception is propagating, a question or removeAllListeners() calls no
// JavaScript, and a method that would throws jsg::JsExceptionThrown.

#include <workerd/api/basics.h>
#include <workerd/api/events.h>

namespace workerd::api {

class Blob;
class JsEventTarget;

// An event the runtime fires: a C++ event, or under TS_EVENT_TARGET a TypeScript one.
class JsEvent final {
 public:
  template <typename T>
    requires(kj::canConvert<T&, Event&>())
  JsEvent(jsg::Ref<T> event): event(jsg::Ref<Event>(kj::mv(event))) {}

  JsEvent(JsEvent&&) = default;
  JsEvent& operator=(JsEvent&&) = default;
  KJ_DISALLOW_COPY(JsEvent);

  // A trusted event of the given type that neither bubbles nor is cancelable. `type` must outlive
  // the event, as Event's StringPtr constructor requires; pass a string literal. Under
  // TS_EVENT_TARGET, a TypeScript Event.
  static JsEvent createTrusted(jsg::Lock& js, kj::StringPtr type);

  // A trusted 'message' event, as a WebSocket fires one: no lastEventId, no source, and a null
  // origin. Under TS_EVENT_TARGET, a TypeScript MessageEvent.
  static JsEvent createMessageEvent(jsg::Lock& js, kj::OneOf<jsg::JsValue, jsg::Ref<Blob>> data);

  // A trusted 'close' event. Under TS_EVENT_TARGET, a TypeScript CloseEvent.
  static JsEvent createCloseEvent(jsg::Lock& js, uint code, kj::String reason, bool wasClean);

  // A trusted 'error' event, which is not cancelable. Under TS_EVENT_TARGET, a TypeScript
  // ErrorEvent.
  static JsEvent createErrorEvent(jsg::Lock& js, ErrorEvent::ErrorEventInit init);

  // A trusted 'unhandledrejection' or 'rejectionhandled' event, depending on `type`. Under
  // TS_EVENT_TARGET, a TypeScript PromiseRejectionEvent.
  static JsEvent createPromiseRejectionEvent(jsg::Lock& js,
      v8::PromiseRejectEvent type,
      jsg::V8Ref<v8::Promise> promise,
      jsg::Value reason);

  // Sets the event's canceled flag, even inside a passive listener, for an operation of the
  // runtime's whose effect does not come from a listener canceling the event
  // (FetchEvent.respondWith()).
  void forcePreventDefault(jsg::Lock& js);

  void stopImmediatePropagation(jsg::Lock& js);

 private:
  explicit JsEvent(jsg::JsRef<jsg::JsObject> event): event(kj::mv(event)) {}

  // A TypeScript event, which an events/cpp_exports factory returned.
  static JsEvent fromTypeScript(jsg::Lock& js, jsg::JsValue event);

  kj::OneOf<jsg::Ref<Event>, jsg::JsRef<jsg::JsObject>> event;

  // The event as the TypeScript EventTarget takes it: a C++ event's wrapper, made if it has none.
  jsg::JsObject toJs(jsg::Lock& js);

  friend class JsEventTarget;
};

// One of the runtime's event targets.
class JsEventTarget final {
 public:
  using DispatchExceptionPolicy = EventTarget::DispatchExceptionPolicy;
  using DispatchResult = EventTarget::DispatchResult;

  // The policy to dispatch with when the caller wants `desired`. REPORT becomes PROPAGATE unless
  // the spec_compliant_dispatch_exceptions compat flag is set.
  static DispatchExceptionPolicy effectiveExceptionPolicy(
      jsg::Lock& js, DispatchExceptionPolicy desired);

  // `target` may be the global scope.
  static JsEventTarget from(jsg::Lock& js, EventTarget& target);

  JsEventTarget(JsEventTarget&&) = default;
  JsEventTarget& operator=(JsEventTarget&&) = default;
  KJ_DISALLOW_COPY(JsEventTarget);

  // Dispatches the event at this target. Under PROPAGATE, the first listener exception ends the
  // dispatch and is thrown. Under REPORT, each listener exception is reported, the dispatch
  // continues, and the first exception is returned in the result. The policy is applied as given:
  // pass effectiveExceptionPolicy()'s result to get the compat flag's fallback.
  DispatchResult dispatch(jsg::Lock& js,
      JsEvent event,
      DispatchExceptionPolicy policy = DispatchExceptionPolicy::PROPAGATE);

  // The number of listeners registered for `type`, including an active event handler attribute,
  // but not an on<type> property.
  size_t getListenerCount(jsg::Lock& js, kj::StringPtr type);

  // The sum of getListenerCount() over `types`.
  size_t getListenerCount(jsg::Lock& js, kj::ArrayPtr<const kj::StringPtr> types);

  // Every event type that has had a listener on this target since removeAllListeners(), including
  // types whose listeners removeEventListener() has removed since. Under TS_EVENT_TARGET, only the
  // types that have listeners now.
  kj::Array<kj::String> getListenerTypes(jsg::Lock& js);

  // Removes every listener, for teardown. Nothing is notified. Event handler attributes keep
  // their values, and an assignment puts the attribute's listener at the end of the list again.
  void removeAllListeners(jsg::Lock& js);

  // On the global scope, makes addEventListener() warn for the event types that a module-syntax
  // Worker receives as exported handlers instead.
  void enableWarningOnSpecialEvents(jsg::Lock& js);

  // The on<type> event handler attribute, under TS_EVENT_TARGET only: EventTarget's own accessors
  // (EventTarget::getEventHandlerAttribute()) forward here. The getter returns none for null. A
  // callable value is called with the global scope as its receiver, as a C++ HandlerFunction is.
  kj::Maybe<jsg::JsValue> getEventHandlerAttribute(jsg::Lock& js, kj::StringPtr type);
  void setEventHandlerAttribute(jsg::Lock& js, kj::StringPtr type, jsg::JsValue value);

 private:
  // A target of the TypeScript EventTarget's: the global scope, or a C++ target's wrapper, which
  // is none if the target has never been passed to JavaScript.
  struct TypeScriptTarget {
    bool isGlobalScope;
    kj::Maybe<jsg::JsObject> wrapper;
  };

  explicit JsEventTarget(jsg::Ref<EventTarget> target): target(kj::mv(target)) {}
  explicit JsEventTarget(TypeScriptTarget target): target(kj::mv(target)) {}

  kj::OneOf<jsg::Ref<EventTarget>, TypeScriptTarget> target;

  // The value that stands for the target in the TypeScript EventTarget: undefined for the global
  // scope, else the wrapper. None if the target has no wrapper.
  kj::Maybe<jsg::JsValue> tryGetTypeScriptTarget(jsg::Lock& js, const TypeScriptTarget& target);

  // The same, but also none if the TypeScript EventTarget has not adopted the wrapper yet, or if
  // execution is terminating or an exception is propagating. Either way, no listener of the
  // target's can run.
  kj::Maybe<jsg::JsValue> tryGetAdoptedTypeScriptTarget(
      jsg::Lock& js, const TypeScriptTarget& target);
};

}  // namespace workerd::api
