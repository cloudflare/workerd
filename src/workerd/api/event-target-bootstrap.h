// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#pragma once

#include <workerd/jsg/jsg.h>
#include <workerd/util/strong-bool.h>

namespace workerd::api {

WD_STRONG_BOOL(ReportListenerExceptions);

// The C++ half of the seam through which EventTarget subclasses implemented in the per-isolate
// bootstrap (src/per_isolate/) reach the C++ EventTarget they extend: the parts of EventTarget
// that C++ subclasses use but that are not exposed to JavaScript. The bootstrap exposes these as
// nativeOps('events'), which bootstrap code reaches only through
// src/per_isolate/events/event-target-internals.ts; that module documents the contract. Under the
// TS_EVENT_TARGET autogate, the module's TypeScript arm uses only the functions that make value
// events (createTrustedMessageEvent() and the like).
//
// Every function that takes a `target` or a `type` throws a TypeError if `target` is not an
// EventTarget or `type` is not a string.
class EventTargetBootstrap {
 public:
  // Registers `hook` to be called as hook(type, count), with an undefined receiver, whenever the
  // number of listeners registered on `target` for `type` changes. What counts is described at
  // EventTarget::listenerCountChanged(). Replaces any hook previously registered on `target` for
  // the same type. The hook runs synchronously inside addEventListener(), removeEventListener()
  // and dispatch, so it must neither run user code nor throw.
  static void setListenerCountHook(
      jsg::Lock& js, jsg::JsValue target, jsg::JsValue type, jsg::JsValue hook);

  // The on<type> event handler IDL attribute; see EventTarget::setEventHandlerAttribute(). The
  // getter returns null when the attribute holds no handler. A callable handler is invoked with
  // the global object as its receiver, as JSG invokes one assigned through a C++ setter.
  static jsg::JsValue getEventHandlerAttribute(
      jsg::Lock& js, jsg::JsValue target, jsg::JsValue type);
  static void setEventHandlerAttribute(
      jsg::Lock& js, jsg::JsValue target, jsg::JsValue type, jsg::JsValue value);

  // Dispatches `event` (an Event) at `target`. The exception policy is applied as given, not
  // through JsEventTarget::effectiveExceptionPolicy(). When reporting, returns undefined if no
  // listener threw, else a null-prototype record whose `exception` member is the first listener
  // exception. Otherwise the first listener exception ends the dispatch and propagates, and the
  // result is undefined.
  static jsg::JsValue dispatchEvent(jsg::Lock& js,
      jsg::JsValue target,
      jsg::JsValue event,
      ReportListenerExceptions reportListenerExceptions);

  // Creates a trusted Event of the given type, as the runtime fires one: it neither bubbles nor
  // is cancelable. Throws a TypeError if `type` is not a string.
  static jsg::JsValue createTrustedEvent(jsg::Lock& js, jsg::JsValue type);

  // Creates a trusted MessageEvent of the given type, as the runtime fires one: `data` as is, no
  // ports, `source` (a MessagePort, or null or undefined for none), `lastEventId` (a string, or
  // undefined for the empty string) and `origin` (a serialized origin, or null or undefined for a
  // null origin). Throws a TypeError if `type` is not a string or another argument is none of
  // the above.
  static jsg::JsValue createTrustedMessageEvent(jsg::Lock& js,
      jsg::JsValue type,
      jsg::JsValue data,
      jsg::JsValue source,
      jsg::JsValue lastEventId,
      jsg::JsValue origin);

  // Creates the trusted 'open' event an EventSource fires: an OpenEvent, which neither bubbles
  // nor is cancelable.
  static jsg::JsValue createTrustedOpenEvent(jsg::Lock& js);

  // Creates a trusted 'error' ErrorEvent carrying `error`, as the runtime fires one: an empty
  // message and filename, line and column 0, neither bubbling nor cancelable.
  static jsg::JsValue createTrustedErrorEvent(jsg::Lock& js, jsg::JsValue error);

  // Reports `exception`, which a listener threw, as a C++ dispatch under the REPORT policy does
  // (EventTarget::reportListenerError()), for the TypeScript EventTarget's dispatch. Takes no
  // target, and does not throw.
  static void reportListenerError(jsg::Lock& js, jsg::JsValue exception);

  // The rest serves the TypeScript EventTarget and Event (TS_EVENT_TARGET), which adopt the C++
  // targets and events: they hold an adopted object's listeners and mutable state themselves,
  // created the first time they touch it. None of these runs JavaScript.

  // If `value` is itself the wrapper of a C++ EventTarget, rather than an object that inherits from
  // one, an array of the types that EventTarget::getObservedListenerTypes() lists. Otherwise
  // undefined.
  static jsg::JsValue describeNativeTarget(jsg::Lock& js, jsg::JsValue value);

  // Tells the C++ target `target` that it now has `count` listeners of `type`, one of its observed
  // types: calls EventTarget::listenerCountChanged(). Throws a TypeError if `target` is not the
  // wrapper of a C++ EventTarget, `type` is not a string that the target's
  // getObservedListenerTypes() lists, or `count` is not an integer from 0 to
  // Number.MAX_SAFE_INTEGER.
  static void nativeListenerCountChanged(
      jsg::Lock& js, jsg::JsValue target, jsg::JsValue type, jsg::JsValue count);

  // The bits of the flags that describeNativeEvent() gives. events/event.ts reads them by these
  // values.
  enum class NativeEventFlag : uint32_t {
    TRUSTED = 1 << 0,
    BUBBLES = 1 << 1,
    CANCELABLE = 1 << 2,
    COMPOSED = 1 << 3,
    // By stopImmediatePropagation().
    STOPPED = 1 << 4,
    // By preventDefault(), whether or not the event is cancelable.
    CANCELED = 1 << 5,
    // By stopPropagation() or cancelBubble.
    PROPAGATION_STOPPED = 1 << 6,
  };

  // If `value` is itself the wrapper of a C++ Event, a two-element array of its type and a number
  // whose NativeEventFlag bits give the rest of its state. Otherwise undefined.
  //
  // This and describeNativeTarget() return arrays, not records of named properties, because the
  // bootstrap calls them for every C++ event and target it adopts. A record made here gets new
  // maps each time, so the bootstrap's reads of its properties miss V8's inline caches, which
  // made adopting an event take several times as long as making one.
  static jsg::JsValue describeNativeEvent(jsg::Lock& js, jsg::JsValue value);

  // A null-prototype record, by class name, of the constructors of EventTarget and Event and of
  // the C++ classes that extend either directly and whose objects the runtime still makes under
  // TS_EVENT_TARGET, so that the bootstrap can put the TypeScript classes in their place in the
  // prototype chains. Some of them are not globals under every flag. The value events whose
  // classes are TypeScript under TS_EVENT_TARGET (src/per_isolate/events/) are left out.
  static jsg::JsValue getNativeConstructors(jsg::Lock& js);
};

}  // namespace workerd::api
