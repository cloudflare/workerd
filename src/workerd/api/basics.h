// Copyright (c) 2017-2022 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#pragma once
// This file defines Event- and EventTarget-related APIs.
//
// TODO(cleanup): Rename to events.h?

#include <workerd/io/compatibility-date.capnp.h>
#include <workerd/io/worker-interface.capnp.h>
#include <workerd/jsg/jsg.h>
#include <workerd/util/autogate.h>
#include <workerd/util/canceler.h>
#include <workerd/util/strong-bool.h>

#include <kj/function.h>
#include <kj/map.h>

namespace workerd::api {

class EventTarget;
class AbortSignal;
class AbortController;

WD_STRONG_BOOL(Trusted);

// Whether Event and EventTarget register their JavaScript members with `Registry`. Under the
// TS_EVENT_TARGET autogate, the TypeScript Event and EventTarget give the runtime's events and
// targets those members instead (src/per_isolate/events/install.ts), so the C++ classes register
// none with V8. Their RTTI, which the TypeScript types are generated from, has the members either
// way.
template <typename Registry>
bool registersCppEventMembers() {
  return jsg::RttiRegistry<Registry> ||
      !util::Autogate::isEnabled(util::AutogateKey::TS_EVENT_TARGET);
}

// An implementation of the Web Platform Standard Event API
class Event: public jsg::Object {
 public:
  struct Init final {
    jsg::Optional<bool> bubbles;
    jsg::Optional<bool> cancelable;
    jsg::Optional<bool> composed;
    JSG_STRUCT(bubbles, cancelable, composed);
  };

  // Only events constructed by the runtime itself may pass Trusted::YES.
  inline explicit Event(kj::String ownType, Init init = {}, Trusted trusted = Trusted::NO)
      : ownType(kj::mv(ownType)),
        type(this->ownType) {
    flags.trusted = trusted == Trusted::YES;
    flags.bubbles = init.bubbles.orDefault(false);
    flags.cancelable = init.cancelable.orDefault(false);
    flags.composed = init.composed.orDefault(false);
  }

  inline explicit Event(kj::StringPtr type, Init init = {}, Trusted trusted = Trusted::NO)
      : type(type) {
    flags.trusted = trusted == Trusted::YES;
    flags.bubbles = init.bubbles.orDefault(false);
    flags.cancelable = init.cancelable.orDefault(false);
    flags.composed = init.composed.orDefault(false);
  }

  inline bool isPreventDefault() const {
    return flags.preventedDefault;
  }
  inline void clearPreventDefault() {
    flags.preventedDefault = false;
  }

  void beginDispatch(jsg::Ref<EventTarget> target);
  inline void endDispatch() {
    flags.isBeingDispatched = false;
  }

  inline bool isStopped() const {
    return flags.stopped;
  }

  static jsg::Ref<Event> constructor(jsg::Lock& js, kj::String type, jsg::Optional<Init> init);
  kj::StringPtr getType();

  inline void stopImmediatePropagation() {
    flags.stopped = true;
  }
  // Per the spec's "set the canceled flag", this has no effect while a passive listener is
  // being invoked.
  inline void preventDefault() {
    if (!flags.inPassiveListener) {
      flags.preventedDefault = true;
    }
  }

  // The spec's "in passive listener flag", set by dispatch while it invokes a listener that
  // was registered with {passive: true}.
  inline void setInPassiveListener(bool inPassiveListener) {
    flags.inPassiveListener = inPassiveListener;
  }

  // The only phases we actually use are NONE and AT_TARGET but we provide
  // all of them to meet spec compliance.
  enum Phase {
    NONE,
    CAPTURING_PHASE,
    AT_TARGET,
    BUBBLING_PHASE,
  };

  inline int getEventPhase() const {
    return flags.isBeingDispatched ? AT_TARGET : NONE;
  }

  // Much of the following is not used in our implementation of Event
  // simply because we do not support the notion of bubbled events
  // (events propagated up through a hierarchy of objects). They are
  // provided to fill-out Event spec compliance.

  inline bool getCancelBubble() const {
    return flags.propagationStopped;
  }
  inline void setCancelBubble(bool stopped) {
    flags.propagationStopped = stopped;
  }
  inline void stopPropagation() {
    flags.propagationStopped = true;
  }
  inline bool getComposed() const {
    return flags.composed;
  }
  inline bool getBubbles() const {
    return flags.bubbles;
  }
  inline bool getCancelable() const {
    return flags.cancelable;
  }
  inline bool getDefaultPrevented() const {
    return getCancelable() && flags.preventedDefault;
  }
  inline bool getReturnValue() const {
    return !getDefaultPrevented();
  }
  // Per the spec, setting returnValue to false sets the canceled flag and setting it to true
  // does nothing. Unlike preventDefault(), this honors the spec's cancelable check, so it has
  // no effect on the non-cancelable events the runtime itself dispatches, such as FetchEvent.
  inline void setReturnValue(bool value) {
    if (!value && flags.cancelable) {
      preventDefault();
    }
  }

  // We provide the timeStamp property for spec compliance but we force
  // the value to 0.0 always because we really don't want users to rely
  // on this property for timing details.
  inline double getTimestamp() const {
    return 0.0;
  }

  // Per the spec, an event is trusted iff it was constructed and dispatched by the runtime
  // itself. The Event constructor defaults to untrusted; runtime construction sites (and
  // runtime-only subclass constructors) opt in by passing Trusted::YES explicitly.
  inline bool getIsTrusted() const {
    return flags.trusted;
  }

  // The currentTarget is the EventTarget on which the Event is being
  // dispatched. This will be set every time dispatchEvent() is called
  // successfully and will be null after dispatchEvent returns.
  kj::Maybe<jsg::Ref<EventTarget>> getCurrentTarget();

  // Because we don't support hierarchical EventTargets, this function
  // will always return the same value as getCurrentTarget().
  jsg::Optional<jsg::Ref<EventTarget>> getTarget();

  // For our implementation, since we do not support hierarchical EventTargets,
  // the composedPath is always either an empty array if the Event is currently
  // not being dispatched, or an array containing only the currentTarget if
  // it is being dispatched.
  kj::Array<jsg::Ref<EventTarget>> composedPath();

  JSG_RESOURCE_TYPE(Event, CompatibilityFlags::Reader flags) {
    // Under TS_EVENT_TARGET, the runtime's events inherit these members from the TypeScript Event
    // instead (src/per_isolate/events/install.ts).
    if (!registersCppEventMembers<Registry>()) {
      return;
    }

    // Previously, we were setting all properties as instance properties,
    // which broke the ability to subclass the Event object. With the
    // compatibility flag set, we instead attach the properties to the
    // prototype.
    if (flags.getJsgPropertyOnPrototypeTemplate()) {
      JSG_READONLY_PROTOTYPE_PROPERTY(type, getType);
      JSG_READONLY_PROTOTYPE_PROPERTY(eventPhase, getEventPhase);
      JSG_READONLY_PROTOTYPE_PROPERTY(composed, getComposed);
      JSG_READONLY_PROTOTYPE_PROPERTY(bubbles, getBubbles);
      JSG_READONLY_PROTOTYPE_PROPERTY(cancelable, getCancelable);
      JSG_READONLY_PROTOTYPE_PROPERTY(defaultPrevented, getDefaultPrevented);
      if (flags.getPedanticWpt()) {
        JSG_PROTOTYPE_PROPERTY(returnValue, getReturnValue, setReturnValue);
      } else {
        JSG_READONLY_PROTOTYPE_PROPERTY(returnValue, getReturnValue);
      }
      if (flags.getPedanticWpt()) {
        JSG_READONLY_PROTOTYPE_PROPERTY(currentTarget, getCurrentTarget);
      } else {
        // The original implementation had getTarget simply deferring to
        // getCurrentTarget, the new impl moves the original impl into
        // getTarget here so having currentTarget point to getTarget
        // preserves the original behavior.
        JSG_READONLY_PROTOTYPE_PROPERTY(currentTarget, getTarget);
      }
      JSG_READONLY_PROTOTYPE_PROPERTY(target, getTarget);
      JSG_READONLY_PROTOTYPE_PROPERTY(srcElement, getTarget);
      JSG_READONLY_PROTOTYPE_PROPERTY(timeStamp, getTimestamp);
      if (flags.getPedanticWpt()) {
        JSG_READONLY_INSTANCE_PROPERTY(isTrusted, getIsTrusted);
      } else {
        JSG_READONLY_PROTOTYPE_PROPERTY(isTrusted, getIsTrusted);
      }

      JSG_PROTOTYPE_PROPERTY(cancelBubble, getCancelBubble, setCancelBubble);
    } else {
      JSG_READONLY_INSTANCE_PROPERTY(type, getType);
      JSG_READONLY_INSTANCE_PROPERTY(eventPhase, getEventPhase);
      JSG_READONLY_INSTANCE_PROPERTY(composed, getComposed);
      JSG_READONLY_INSTANCE_PROPERTY(bubbles, getBubbles);
      JSG_READONLY_INSTANCE_PROPERTY(cancelable, getCancelable);
      JSG_READONLY_INSTANCE_PROPERTY(defaultPrevented, getDefaultPrevented);
      if (flags.getPedanticWpt()) {
        JSG_INSTANCE_PROPERTY(returnValue, getReturnValue, setReturnValue);
      } else {
        JSG_READONLY_INSTANCE_PROPERTY(returnValue, getReturnValue);
      }
      if (flags.getPedanticWpt()) {
        JSG_READONLY_INSTANCE_PROPERTY(currentTarget, getCurrentTarget);
      } else {
        JSG_READONLY_INSTANCE_PROPERTY(currentTarget, getTarget);
      }
      JSG_READONLY_INSTANCE_PROPERTY(target, getTarget);
      JSG_READONLY_INSTANCE_PROPERTY(srcElement, getCurrentTarget);
      JSG_READONLY_INSTANCE_PROPERTY(timeStamp, getTimestamp);
      JSG_READONLY_INSTANCE_PROPERTY(isTrusted, getIsTrusted);

      JSG_INSTANCE_PROPERTY(cancelBubble, getCancelBubble, setCancelBubble);
    }

    JSG_METHOD(stopImmediatePropagation);
    JSG_METHOD(preventDefault);
    JSG_METHOD(stopPropagation);
    JSG_METHOD(composedPath);

    JSG_STATIC_CONSTANT(NONE);
    JSG_STATIC_CONSTANT(CAPTURING_PHASE);
    JSG_STATIC_CONSTANT(AT_TARGET);
    JSG_STATIC_CONSTANT(BUBBLING_PHASE);
  }

  void visitForMemoryInfo(jsg::MemoryTracker& tracker) const {
    tracker.trackField("type", ownType);
    tracker.trackField("target", target);
  }

 protected:
  // Sets the canceled flag even inside a passive listener, for runtime-defined operations
  // whose effect does not come from the listener canceling the event.
  inline void forcePreventDefault() {
    flags.preventedDefault = true;
  }

  friend class JsEvent;

 private:
  // listing ownType first so type can be initialized with it in constructor
  kj::String ownType;
  kj::StringPtr type;
  kj::Maybe<jsg::Ref<EventTarget>> target;

  struct Flags {
    uint8_t trusted : 1 = 0;
    uint8_t stopped : 1 = 0;
    uint8_t preventedDefault : 1 = 0;
    uint8_t isBeingDispatched : 1 = 0;
    uint8_t propagationStopped : 1 = 0;
    uint8_t composed : 1 = 0;
    uint8_t bubbles : 1 = 0;
    uint8_t cancelable : 1 = 0;
    uint8_t inPassiveListener : 1 = 0;
  };
  Flags flags{};

  void visitForGc(jsg::GcVisitor& visitor) {
    visitor.visit(target);
  }
};

// An implementation of the Web Platform Standard EventTarget API
class EventTarget: public jsg::Object {
 public:
  size_t getHandlerCount(kj::StringPtr type) const;

  kj::Array<kj::StringPtr> getHandlerNames() const;

  // Whether any listener is registered, for any type.
  bool hasEventListeners() const;

  // What to do when a listener throws during dispatch.
  //
  // PROPAGATE is the historical workerd behavior: the first throwing listener ends the
  // dispatch and the exception flows out of dispatchEventImpl(). The runtime's own top-level
  // event delivery (fetch/scheduled/etc.) relies on this for its failure semantics, so it
  // remains the default for internal callers.
  //
  // REPORT is the behavior the spec requires of the JS-observable surfaces ("inner invoke"
  // step 11: report the exception and continue with the next listener): the exception is
  // delivered to the global scope's report-an-exception machinery (the global 'error'
  // event, then console logging) and the dispatch continues. Used by the JS-exposed
  // dispatchEvent(), by AbortSignal aborts (which the spec forbids from throwing), by the
  // global scope's own reportError(), and by the UA-fired dispatches of WebSocket,
  // EventSource, and MessagePort — the latter additionally apply a fail-fast reaction via
  // DispatchResult::firstException.
  enum class DispatchExceptionPolicy { PROPAGATE, REPORT };

  // The result of a dispatchEventImpl() call.
  struct DispatchResult {
    // Per the spec's dispatch algorithm: false iff the event is cancelable and a listener
    // called preventDefault().
    bool result;

    // Under DispatchExceptionPolicy::REPORT, the first listener exception, if any listener
    // threw. It has already been reported; it is surfaced here for native callers that
    // additionally apply a fail-fast reaction on top of the spec's report-and-continue
    // dispatch (e.g. erroring out a WebSocket whose listener threw).
    kj::Maybe<jsg::JsRef<jsg::JsValue>> firstException;
  };

  // Returns REPORT if the caller requested REPORT and the spec_compliant_dispatch_exceptions
  // compat flag is enabled; falls back to PROPAGATE otherwise. PROPAGATE requests are
  // returned as-is.
  static DispatchExceptionPolicy effectiveExceptionPolicy(
      jsg::Lock& js, DispatchExceptionPolicy desired);

  // Reports `exception`, which a listener threw, as a dispatch under REPORT does: through the
  // global scope's reportError() inside a request, which fires the global 'error' event, and to
  // the console outside one. Does not throw.
  static void reportListenerError(jsg::Lock& js, const jsg::JsValue& exception);

  DispatchResult dispatchEventImpl(jsg::Lock& js,
      jsg::Ref<Event> event,
      DispatchExceptionPolicy exceptionPolicy = DispatchExceptionPolicy::PROPAGATE);

  inline void removeAllHandlers() {
    typeMap.clear();
    // Any activated event handler attribute trampolines were just dropped along with the
    // listener list; clear their identities so a later assignment activates afresh.
    for (auto& entry: eventHandlerAttributes) {
      entry.value.listenerIdentity = kj::none;
    }
  }

  inline void enableWarningOnSpecialEvents() {
    flags.warnOnSpecialEvents = true;
  }

  // ---------------------------------------------------------------------------
  // JS API

  struct EventListenerOptions {
    jsg::Optional<bool> capture;

    JSG_STRUCT(capture);
  };

  struct AddEventListenerOptions {
    jsg::Optional<bool> capture;
    jsg::Optional<bool> passive;
    jsg::Optional<bool> once;
    jsg::Optional<jsg::Ref<AbortSignal>> signal;

    JSG_STRUCT(capture, passive, once, signal);
  };

  using AddEventListenerOpts = kj::OneOf<AddEventListenerOptions, bool>;
  using EventListenerOpts = kj::OneOf<EventListenerOptions, bool>;

  using HandlerFunction = jsg::Function<jsg::Optional<jsg::Value>(jsg::Ref<Event>)>;

  struct HandlerObject {
    HandlerFunction handleEvent;
    jsg::SelfRef self;
    JSG_STRUCT(handleEvent, self);

    // TODO(cleanup): Get rid of this override and parse the type directly in param-extractor.rs
    JSG_STRUCT_TS_OVERRIDE({
      handleEvent: (event: Event) => any | undefined;
    });
  };
  using Handler = kj::OneOf<HandlerFunction, HandlerObject>;

  void addEventListener(jsg::Lock& js,
      kj::String type,
      kj::Maybe<jsg::Identified<Handler>> maybeHandler,
      jsg::Optional<AddEventListenerOpts> maybeOptions,
      const jsg::TypeHandler<jsg::Ref<EventTarget>>& eventTargetHandler);
  void removeEventListener(jsg::Lock& js,
      kj::String type,
      kj::Maybe<jsg::HashableV8Ref<v8::Object>> maybeHandler,
      jsg::Optional<EventListenerOpts> options);
  bool dispatchEvent(jsg::Lock& js, jsg::Ref<Event> event);

  JSG_RESOURCE_TYPE(EventTarget) {
    // Under TS_EVENT_TARGET, the runtime's targets inherit these methods from the TypeScript
    // EventTarget instead (src/per_isolate/events/install.ts).
    if (registersCppEventMembers<Registry>()) {
      JSG_METHOD(addEventListener);
      JSG_METHOD(removeEventListener);
      JSG_METHOD(dispatchEvent);
    }

    JSG_TS_DEFINE(
      type EventListener<EventType extends Event = Event> = (event: EventType) => void;
      interface EventListenerObject<EventType extends Event = Event> {
        handleEvent(event: EventType): void;
      }
      type EventListenerOrEventListenerObject<EventType extends Event = Event> = EventListener<EventType> | EventListenerObject<EventType>;
    );
    JSG_TS_OVERRIDE(<EventMap extends Record<string, Event> = Record<string, Event>> {
      addEventListener<Type extends keyof EventMap>(type: Type, handler: EventListenerOrEventListenerObject<EventMap[Type]>, options?: EventTargetAddEventListenerOptions | boolean): void;
      removeEventListener<Type extends keyof EventMap>(type: Type, handler: EventListenerOrEventListenerObject<EventMap[Type]>, options?: EventTargetEventListenerOptions | boolean): void;
      dispatchEvent(event: EventMap[keyof EventMap]): boolean;
    });
  }
  JSG_REFLECTION(onEvents);

  static jsg::Ref<EventTarget> constructor(jsg::Lock& js);

  // A listener as recorded for a startup snapshot: its identity, and the callback and receiver
  // its registration derived from it.
  struct SnapshotListener {
    kj::StringPtr type;
    v8::Local<v8::Object> identity;
    v8::Local<v8::Function> callback;
    v8::Local<v8::Value> receiver;
    bool once;
    bool passive;
    bool capture;
  };

  // Enumerates JS-registered listeners for the startup snapshot's PREPARE pass, in per-type
  // insertion order. Internally-registered listeners (the on<type> attribute trampolines) are
  // skipped: their identity is a synthesized object owned by the C++ attribute state. Throws for a
  // listener registered with a `signal`, whose abort algorithm lives on the signal.
  void forEachSnapshotListener(
      jsg::Lock& js, kj::FunctionParam<void(const SnapshotListener& listener)> cb);

  // Re-registers a listener forEachSnapshotListener() recorded, on the fresh global scope of a
  // Worker started from the snapshot. Unlike addEventListener(), it runs no JavaScript and reads
  // nothing from `identity`: `callback` already carries the receiver the original registration
  // gave it.
  struct SnapshotListenerOptions {
    bool once = false;
    bool passive = false;
    bool capture = false;
  };
  void restoreSnapshotListener(jsg::Lock& js,
      kj::StringPtr type,
      v8::Local<v8::Object> identity,
      HandlerFunction callback,
      SnapshotListenerOptions options);

  void visitForMemoryInfo(jsg::MemoryTracker& tracker) const;

 protected:
  // Invoked whenever the number of registered listeners for `type`, one of the types
  // getObservedListenerTypes() lists, changes: on addEventListener() and removeEventListener() —
  // including once-listener removal during dispatch and {signal}-triggered removals — and on
  // managed event handler attribute activation and deactivation, whose trampoline occupies a
  // regular listener slot. removeAllHandlers() does not notify: it is only used for wholesale
  // teardown. Hooks registered through EventTargetBootstrap::setListenerCountHook() are called on
  // the same occasions, for any type. Must not run JavaScript.
  virtual void listenerCountChanged(jsg::Lock& js, kj::StringPtr type, size_t count) {}

  // The event types whose listener counts listenerCountChanged() wants. Under TS_EVENT_TARGET the
  // TypeScript EventTarget holds this target's listeners and reports only these types' counts,
  // through nativeOps('events').nativeListenerCountChanged(), so that a listener of any other type
  // costs no call into C++.
  virtual kj::ArrayPtr<const kj::StringPtr> getObservedListenerTypes() const {
    return nullptr;
  }

  // The result of a setEventHandlerAttribute() assignment: cleared, or activated with a
  // non-callable object, or activated with a callable handler.
  enum class EventHandlerAssignment { CLEARED, OBJECT, CALLABLE };

  // Implement HTML's event handler IDL attribute semantics for an on<type> attribute (e.g.
  // AbortSignal's onabort): assigning any object activates a trampoline listener that
  // occupies a normal position in the listener list (kept across reassignment; a fresh
  // position after deactivation), and assigning anything else deactivates it. Only callable
  // values are ever invoked: the trampoline invokes whatever callable the attribute holds at
  // dispatch time. Dispatch does not additionally consult the legacy on<type> property
  // reflection for a managed type. The getter returns the exact value assigned.
  using EventHandlerValue = jsg::Optional<kj::OneOf<HandlerFunction, jsg::JsValue>>;
  kj::Maybe<jsg::JsValue> getEventHandlerAttribute(jsg::Lock& js, kj::StringPtr type);
  EventHandlerAssignment setEventHandlerAttribute(
      jsg::Lock& js, kj::StringPtr type, EventHandlerValue handler);

  // setEventHandlerAttribute() under TS_EVENT_TARGET, where the TypeScript EventTarget holds the
  // attribute (JsEventTarget::setEventHandlerAttribute()).
  EventHandlerAssignment setTypeScriptEventHandlerAttribute(
      jsg::Lock& js, kj::StringPtr type, EventHandlerValue handler);

  // Registers an internal listener occupying a normal position in the listener list. The
  // identity may later be passed to removeEventListener() to deactivate it.
  void addEventHandlerListener(jsg::Lock& js,
      kj::StringPtr type,
      jsg::HashableV8Ref<v8::Object> identity,
      HandlerFunction callback);

 private:
  friend class EventTargetBootstrap;

  // Calls listenerCountChanged(), then the bootstrap hook registered for `type`, if any.
  void notifyListenerCountChanged(jsg::Lock& js, kj::StringPtr type, size_t count);

  struct ListenerCountHook {
    kj::String type;
    jsg::JsRef<jsg::JsFunction> hook;
  };
  // Hooks registered through EventTargetBootstrap::setListenerCountHook(), at most one per type.
  // Only EventTargets implemented in the per-isolate bootstrap have any, and then one or two.
  kj::Vector<ListenerCountHook> listenerCountHooks;

  struct EventHandler {
    // The listener's identity (the function or object passed to addEventListener, or a
    // synthesized object for internally-registered listeners), used for removeEventListener
    // matching.
    jsg::HashableV8Ref<v8::Object> identity;
    HandlerFunction callback;

    // When once is true, the handler will be removed after it is invoked one time.
    bool once = false;

    // When passive is true, preventDefault() has no effect while the handler is invoked.
    // Per the spec, passive is not part of the listener's identity: re-adding a listener
    // with a different passive value is a no-op that keeps the original registration.
    bool passive = false;

    // Per the spec, capture is part of the listener's identity: the same callback registered
    // with capture true and false is two listeners, and removeEventListener() only removes the
    // one whose capture matches. With no event path, both fire at the target, capture
    // listeners first.
    bool capture = false;

    // If the event handler is registered with an AbortSignal (the {signal} option), this
    // holds the RAII registration for the signal's abort algorithm that removes this
    // listener, so that if this entry goes away before the signal aborts, the algorithm is
    // unregistered. The handle is opaque: the only thing to do with it is drop it.
    kj::Maybe<kj::Own<void>> abortHandler;

    void visitForGc(jsg::GcVisitor& visitor) {
      visitor.visit(identity, callback);

      // Note that we intentionally do NOT visit `abortHandler`. It holds no JS references
      // of its own; the algorithm it registers is owned — and GC-visited — by the
      // AbortSignal it was registered with.
    }

    kj::StringPtr jsgGetMemoryName() const {
      return "EventHandler"_kjc;
    }
    size_t jsgGetMemorySelfSize() const;
    void jsgGetMemoryInfo(jsg::MemoryTracker& tracker) const;
  };

  // What identifies a listener within its type's EventHandlerSet.
  struct ListenerKey {
    const jsg::HashableV8Ref<v8::Object>& identity;
    bool capture;
  };

  struct EventHandlerHashCallbacks {
    ListenerKey keyForRow(const jsg::TracedOwn<EventHandler>& row) const;
    bool matches(const jsg::TracedOwn<EventHandler>& a, const ListenerKey& b) const;
    uint hashCode(const ListenerKey& key) const;
  };

  struct EventHandlerSet {
    kj::Table<jsg::TracedOwn<EventHandler>,
        kj::HashIndex<EventHandlerHashCallbacks>,
        kj::InsertionOrderIndex>
        handlers;

    EventHandlerSet(): handlers(EventHandlerHashCallbacks(), {}) {}

    kj::StringPtr jsgGetMemoryName() const {
      return "EventHandlerSet"_kjc;
    }
    size_t jsgGetMemorySelfSize() const;
    void jsgGetMemoryInfo(jsg::MemoryTracker& tracker) const;
  };

  EventHandlerSet& getOrCreate(kj::StringPtr str) KJ_LIFETIMEBOUND;

  // Removes the listener registered for `type` under `key`, if any.
  void removeListener(jsg::Lock& js, kj::StringPtr type, ListenerKey key);

  jsg::PropertyReflection<kj::OneOf<HandlerFunction, jsg::Value>> onEvents;

  kj::HashMap<kj::String, EventHandlerSet> typeMap;

  // State for one managed on<type> event handler IDL attribute (HTML: an "event handler").
  struct EventHandlerAttribute {
    struct Handler {
      // The exact value assigned, returned by the getter.
      jsg::JsRef<jsg::JsValue> value;
      // The invocable form, present iff the assigned value was callable. A non-callable
      // object is retained as the attribute value but never invoked.
      kj::Maybe<HandlerFunction> fn;
    };
    kj::Maybe<Handler> handler;

    // While activated, the identity of the trampoline listener entry occupying the
    // attribute's position in the listener list.
    kj::Maybe<jsg::HashableV8Ref<v8::Object>> listenerIdentity;
  };

  // Keyed by event type. An entry's presence marks on<type> as managed: dispatch must not
  // additionally consult the legacy on<type> property reflection for that type, which would
  // fire the handler twice.
  kj::HashMap<kj::String, EventHandlerAttribute> eventHandlerAttributes;

  bool managesEventHandlerAttribute(kj::StringPtr type) const {
    return eventHandlerAttributes.find(type) != kj::none;
  }

  // HTML "activate an event handler": registers the trampoline listener if it is not already
  // registered (an already-active handler keeps its position across reassignment).
  void activateEventHandlerAttribute(
      jsg::Lock& js, kj::StringPtr type, EventHandlerAttribute& attribute);

  struct Flags {
    // When using module syntax, the "fetch", "scheduled", "trace", etc.
    // events are handled by exports rather than events. When warnOnSpecialEvents is true,
    // when using module syntax, attempts to register event handlers for these special
    // types of events will result in a warning being emitted.
    uint8_t warnOnSpecialEvents : 1 = 0;
    // Event handlers are not supposed to return values. The first time one does, we'll
    // emit a warning to help users debug things but we'll otherwise ignore it.
    uint8_t warnOnHandlerReturn : 1 = 1;
  };
  Flags flags;

  void visitForGc(jsg::GcVisitor& visitor);
};

class AbortSignalHandle;
class JsAbortSignal;

// A flag an AbortSignal abort algorithm registration sets when dropped: on its own entry, and on
// the signal's sweep-needed flag.
struct AbortAlgorithmRemoval final: public kj::Refcounted {
  bool removed = false;
  // Set on the signal's sweep-needed flag when the signal is destroyed. The signal's own
  // listeners are destroyed after ~AbortSignal(), and a registration dropped then must not reach
  // the signal.
  bool signalDestroyed = false;
};

// An implementation of the Web Platform Standard AbortSignal API
class AbortSignal final: public EventTarget {
 public:
  enum class Flag { NONE, NEVER_ABORTS, IGNORE_FOR_SUBREQUESTS };

  AbortSignal(kj::Maybe<kj::Exception> exception = kj::none,
      jsg::Optional<jsg::JsRef<jsg::JsValue>> maybeReason = kj::none,
      Flag flag = Flag::NONE);
  ~AbortSignal() noexcept(false);

  // The AbortSignal explicitly does not expose a constructor(). It is
  // illegal for user code to create an AbortSignal directly.
  static jsg::Ref<AbortSignal> constructor() = delete;

  JSG_NO_JS bool getAborted(jsg::Lock& js);

  jsg::JsValue getReason(jsg::Lock& js);

  // Will synchronously throw an error if the abort signal has been triggered.
  void throwIfAborted(jsg::Lock& js);

  inline bool getNeverAborts() const {
    return flag == Flag::NEVER_ABORTS;
  }

  // The static abort() function here returns an AbortSignal that
  // has been pre-emptively aborted. It's useful when it might still
  // be desirable to kick off an async process while communicating
  // that it shouldn't continue.
  static jsg::Ref<AbortSignal> abort(jsg::Lock& js, jsg::Optional<jsg::JsValue> reason);

  // Returns an AbortSignal that is triggered after delay milliseconds.
  static jsg::Ref<AbortSignal> timeout(jsg::Lock& js, double delay);

  void triggerAbort(
      jsg::Lock& js, jsg::Optional<kj::OneOf<kj::Exception, jsg::JsValue>> maybeReason);

  // Implements the spec's "create a dependent abort signal": returns a signal that aborts
  // when any of the given signals abort, carrying the first aborter's reason.
  static jsg::Ref<AbortSignal> any(jsg::Lock& js, kj::Array<jsg::Ref<AbortSignal>> signals);

  // The onabort event handler IDL attribute (see EventTarget::setEventHandlerAttribute).
  kj::Maybe<jsg::JsValue> getOnAbort(jsg::Lock& js);
  void setOnAbort(jsg::Lock& js, EventHandlerValue handler);

  // Arms the RPC abort subscription whenever an 'abort' listener is registered — via
  // addEventListener() or the onabort trampoline's activation. Registrations for other
  // event types must not arm it: the subscription's pending awaitIo blocks hibernation in
  // actors. So 'abort' is the only observed type.
  void listenerCountChanged(jsg::Lock& js, kj::StringPtr type, size_t count) override;
  kj::ArrayPtr<const kj::StringPtr> getObservedListenerTypes() const override;

  JSG_RESOURCE_TYPE(AbortSignal, CompatibilityFlags::Reader flags) {
    JSG_INHERIT(EventTarget);
    JSG_STATIC_METHOD(abort);
    JSG_STATIC_METHOD(timeout);
    JSG_STATIC_METHOD(any);
    if (flags.getJsgPropertyOnPrototypeTemplate()) {
      JSG_READONLY_PROTOTYPE_PROPERTY(aborted, getAborted);
      JSG_READONLY_PROTOTYPE_PROPERTY(reason, getReason);
    } else {
      JSG_READONLY_INSTANCE_PROPERTY(aborted, getAborted);
      JSG_READONLY_INSTANCE_PROPERTY(reason, getReason);
    }
    JSG_PROTOTYPE_PROPERTY(onabort, getOnAbort, setOnAbort);
    JSG_METHOD(throwIfAborted);

    if (flags.getWorkerdExperimental()) {
      JSG_METHOD(getNativeRegistrationCountForTest);
      JSG_METHOD(dropRpcTriggersForTest);
      JSG_TS_OVERRIDE({
        getNativeRegistrationCountForTest: never;
        dropRpcTriggersForTest: never;
      });
    }
  }

  // Allows this AbortSignal to also serve as a kj::Canceler: the returned promise is
  // canceled (rejected with a kj::Exception derived from the abort reason) if this signal
  // is aborted. If the signal is ALREADY aborted, the returned promise is immediately
  // rejected the same way, indistinguishable from an abort arriving right after wrapping.
  // The cancellation runs in the calling IoContext; if the abort is triggered from a
  // different request (or outside any request), it is delivered to the calling context the
  // next time it runs. Requires an active IoContext.
  template <typename T>
  kj::Promise<T> wrap(jsg::Lock& js, kj::Promise<T> promise) {
    if (getNeverAborts()) {
      // This signal can never abort, so there is nothing to hook up.
      return kj::mv(promise);
    }

    // The wrapped promise carries the Cancellation — the (sole-owner) canceler and its
    // registration, whose declaration order guarantees the registration unhooks before the
    // canceler dies.
    auto cancellation = newCanceler(js);
    auto wrapped = cancellation.canceler->wrap(kj::mv(promise));
    return wrapped.attach(kj::mv(cancellation));
  }

  template <typename T>
  static kj::Promise<T> maybeCancelWrap(
      jsg::Lock& js, kj::Maybe<jsg::Ref<AbortSignal>>& signal, kj::Promise<T> promise) {
    KJ_IF_SOME(s, signal) {
      return s->wrap(js, kj::mv(promise));
    } else {
      return kj::mv(promise);
    }
  }

  // A canceler hooked up to this signal, plus the RAII registration keeping the hook alive.
  // Returned by newCanceler() for native consumers that need more than promise wrapping
  // (e.g. ReleasingCanceler::Listener callbacks).
  struct Cancellation {
    // Sole owner of the canceler. The signal's registration reaches it only by reference.
    kj::Own<ReleasingCanceler> canceler;

    // Keeps the canceler hooked to the signal; dropping it (from any thread) unhooks.
    //
    // WARNING: The registration's reference to the canceler is valid only while this handle
    // is registered, so the holder MUST destroy this handle before (or together with, but
    // ordered before) the canceler — i.e. declare it after the canceler member — and must
    // keep both on the creating request's thread, as consumer objects owned by the request
    // naturally are.
    kj::Own<void> registration;
  };

  // Creates a new canceler that is canceled — with a kj::Exception derived from the abort
  // reason — when this signal aborts, following the same ownership and cross-request rules
  // as wrap(). If the signal is already aborted (or can never abort), the returned canceler
  // is pre-canceled (or inert) and no registration is made. Requires an active IoContext.
  Cancellation newCanceler(jsg::Lock& js);

  // Registers a native callback to be invoked with the abort exception if/when this signal
  // aborts. The callback runs under the isolate lock in the IoContext that is current at
  // registration time: synchronously when the abort is triggered within that context,
  // otherwise as a cross-context action (see DeleteQueue::scheduleAction()), and dropped
  // entirely (never invoked) once that context has been destroyed. If the signal can never
  // abort, the callback is never invoked and no registration is made.
  //
  // Dropping the returned handle (safe from any thread) unregisters the callback: once the
  // handle is destroyed, the callback is guaranteed to never (again) be invoked, so it may
  // capture references whose validity the holder ties to the handle's lifetime (see
  // Cancellation::registration). Note that dropping the handle destroys the callback — and
  // with it whatever the callback captured — on the dropping thread, so the captures
  // themselves must be safe to destroy from any thread for the any-thread claim to hold.
  //
  // Requires an active IoContext. The caller is expected to have checked getAborted() first.
  kj::Own<void> addAbortAction(
      jsg::Lock& js, kj::Function<void(jsg::Lock&, const kj::Exception&)> action);

  // Implements the DOM spec's "add an algorithm to signal's abort algorithms": registers a
  // JS-heap callback that runs under the isolate lock, in whichever context triggers the
  // abort, before the 'abort' event is dispatched — exactly once. Unlike addAbortAction(),
  // no IoContext is required or captured, so the algorithm must only touch JS-heap state.
  // Algorithms never run for synthetic dispatchEvent('abort') calls; only a real abort runs
  // them (and then empties the list, per spec).
  //
  // Dropping the returned handle unregisters the algorithm. Dropped from JavaScript, it releases
  // the entry at once; dropped during GC finalization, it only marks the entry removed, and the
  // entry is released at the next addAbortAlgorithm(), at abort, or with the signal. The handle
  // must be dropped under the isolate lock (it is expected to be held by JS-heap objects). The
  // caller is expected to have checked getAborted() first: algorithms are never invoked
  // retroactively.
  kj::Own<void> addAbortAlgorithm(jsg::Lock& js, jsg::Function<void()> algorithm);

  void visitForMemoryInfo(jsg::MemoryTracker& tracker) const;

  void serialize(jsg::Lock& js, jsg::Serializer& serializer);

  // Test-only introspection: the number of native registration cells (live or empty awaiting
  // a sweep) plus RPC registrations currently held by this signal. Lets tests assert that
  // completed registrations are reclaimed rather than accumulating on long-lived signals.
  int getNativeRegistrationCountForTest();

  // Test-only: the number of abort algorithm entries, including removed ones awaiting a sweep.
  size_t getAbortAlgorithmEntryCountForTest() const {
    return abortAlgorithms.size();
  }

  // Test-only: drops this signal's RPC registrations, releasing the capabilities that let it
  // abort its clones. Lets tests observe a clone whose trigger is lost without waiting for the
  // owning IoContext to be torn down.
  void dropRpcTriggersForTest();

  // A signal that has not aborted and that nothing is attached to transfers as a fresh signal
  // with the same flag. One that has aborted holds its reason, a JavaScript value no clone
  // carries; one with listeners, abort algorithms, native or RPC registrations or
  // AbortSignal.any() links would lose them. Both stay unclonable.
  kj::Maybe<kj::Own<jsg::Wrappable>> snapshotClone() const override;

  // The ABORT_SIGNAL tag's reader, which JSG_SERIALIZABLE registers. It reads a signal of either
  // implementation, as JsAbortSignal::deserialize() does.
  static JsAbortSignal deserialize(
      jsg::Lock& js, rpc::SerializationTag tag, jsg::Deserializer& deserializer);

  // Reads a C++ signal, for JsAbortSignal::deserialize() without TS_ABORT_SIGNAL.
  static jsg::Ref<AbortSignal> deserializeNative(
      jsg::Lock& js, rpc::SerializationTag tag, jsg::Deserializer& deserializer);

  JSG_SERIALIZABLE(rpc::SerializationTag::ABORT_SIGNAL);

  // True if this is a signal on the request of an incoming fetch. When the compat flag
  // `requestSignalPassthrough` is set, this flag has no effect. But to ensure backwards
  // compatibility, when this flag is not set, this signal will not be passed through to
  // subrequests derived from the incoming request.
  bool isIgnoredForSubrequests(jsg::Lock& js) const;

 private:
  Flag flag;

  // Set iff this signal has been aborted; the source of truth for getAborted(). Also the
  // exception native cancellations reject with. Plain data, safe on the JS heap: no
  // IoContext is required to create or read a signal's abort state.
  kj::Maybe<kj::Exception> maybeAbortException;

  kj::Maybe<jsg::JsRef<jsg::JsValue>> reason;

  // Set once triggerAbort() has committed to aborting. That happens before
  // maybeAbortException can be assigned, because deriving it from a JS reason reads
  // properties off that reason and so can run JS — including JS that calls abort() again.
  // This latch is what makes such a nested call the no-op the spec requires. It is released
  // only if the derivation throws, which leaves the signal unmodified and still abortable.
  bool aborting = false;

  // The native side of the signal: its native registrations, its RPC clones and, if it was
  // received over RPC, its subscription. Made when first needed (getOrCreateHandle()).
  kj::Maybe<jsg::Ref<AbortSignalHandle>> handle;
  AbortSignalHandle& getOrCreateHandle(jsg::Lock& js);

  // The spec's "abort algorithms": insertion-ordered, run and then emptied by triggerAbort()
  // before the 'abort' event is dispatched. Unlike the native registration cells, these hold
  // JS-heap references and are therefore GC-visited.
  struct AbortAlgorithm {
    jsg::Function<void()> fn;
    // Set by the registration's destructor, which can run inside GC finalization, so it reaches
    // neither the signal nor its traced entries. A removed entry is not traced and never runs,
    // and releaseRemovedAbortAlgorithms() releases it.
    jsg::IsolateRc<AbortAlgorithmRemoval> removal;

    bool isRemoved() const {
      return removal->removed;
    }
  };
  kj::Vector<AbortAlgorithm> abortAlgorithms;
  // Shared with every registration, which sets it when dropped, so that addAbortAlgorithm() only
  // sweeps when some entry was removed. Null until the first registration.
  jsg::IsolateRc<AbortAlgorithmRemoval> abortAlgorithmSweepNeeded = nullptr;
  // Drops the removed entries, keeping the others in order. A removed entry may have gone
  // untraced through a GC that freed its traced handles, so each is first made strong, which
  // drops those handles without touching them. Must not run inside GC.
  void releaseRemovedAbortAlgorithms(v8::Isolate* isolate);
  bool hasLiveAbortAlgorithms() const;

  // Spec: "dependent" — true for signals created by AbortSignal.any().
  bool dependent = false;

  // Spec: "dependent signals" — signals created by AbortSignal.any() for which this signal
  // is a source. Strong and GC-visited: a dependent must stay reachable as long as any of
  // its sources could still abort it (V8 collects the cycle once neither side is otherwise
  // reachable). Emptied when this signal aborts; a dependent that aborts first unlinks
  // itself from its remaining sources via severSources().
  kj::Vector<jsg::Ref<AbortSignal>> dependentSignals;

  // Spec: "source signals" — the signals this dependent signal depends on. Weak: used only
  // for AbortSignal.any()'s flattening rule (a dependent passed to any() contributes its
  // sources, never itself, so dependency chains never form) and for severSources().
  kj::Vector<jsg::WeakRef<AbortSignal>> sourceSignals;

  // Records the settled abort state (spec "signal abort" step 2, also applied to dependents
  // in steps 3-4 before any abort steps run). triggerAbort() settles both values before it
  // marks anything, so this runs no JS.
  void setAbortState(jsg::Lock& js, jsg::JsRef<jsg::JsValue> reason, kj::Exception exception);

  // Spec "run the abort steps": abort algorithms, then workerd's native registrations (cells
  // and RPC clones), then the 'abort' event. Requires setAbortState() to have run.
  void runAbortSteps(jsg::Lock& js);

  // Removes this (aborted) dependent signal from any remaining sources so they no longer
  // keep it alive or attempt to re-abort it.
  void severSources(jsg::Lock& js);

  static kj::Exception abortException(
      jsg::Lock& js, const jsg::Optional<kj::OneOf<kj::Exception, jsg::JsValue>>& reason);

  void visitForGc(jsg::GcVisitor& visitor);

  friend class AbortController;

  // A reason that has arrived over RPC, from the handle (see AbortSignalHandle).
  bool hasPendingReason();
  kj::Maybe<jsg::JsValue> deserializePendingReason(jsg::Lock& js);

  // Arms the RPC subscription of a signal received over RPC, as AbortSignalHandle describes.
  // We invoke this once at least one event handler is attached to the AbortSignal.
  void subscribeToRpcAbort(jsg::Lock& js);
};

// Holds one AbortSignal::addAbortAlgorithm() registration for the per-isolate
// bootstrap; remove() unregisters it. Not registered on the global scope and
// excluded from the generated types. Created by addAbortAlgorithmForBootstrap()
// (abort-bootstrap.h).
class AbortAlgorithmHandle final: public jsg::Object {
 public:
  explicit AbortAlgorithmHandle(kj::Own<void> registration): registration(kj::mv(registration)) {}

  // Idempotent.
  void remove() {
    registration = nullptr;
  }

  JSG_RESOURCE_TYPE(AbortAlgorithmHandle) {
    JSG_METHOD(remove);

    // Internal plumbing type: keep it out of the generated TypeScript types.
    JSG_TS_OVERRIDE(type AbortAlgorithmHandle = never);
  }

 private:
  // Holds only a weak reference to the signal and the removal flags; no GC visitation needed.
  kj::Own<void> registration;
};

// An implementation of the Web Platform Standard AbortController API
class AbortController final: public jsg::Object {
 public:
  explicit AbortController(
      jsg::Lock& js, AbortSignal::Flag abortSignalFlag = AbortSignal::Flag::NONE)
      : signal(js.alloc<AbortSignal>(
            kj::none /* exception */, kj::none /* maybeReason */, abortSignalFlag)) {}

  static jsg::Ref<AbortController> constructor(jsg::Lock& js) {
    return js.alloc<AbortController>(js);
  }

  jsg::Ref<AbortSignal> getSignal() {
    return signal.addRef();
  }

  void abort(jsg::Lock& js, jsg::Optional<jsg::JsValue> reason);

  // The clone gets a fresh signal with the original's flag, then takes the restored signal behind
  // the original's wrapper, if the snapshot carried one (snapshotRelink()), so that
  // `controller.signal` is still the object the top level saw.
  kj::Maybe<kj::Own<jsg::Wrappable>> snapshotClone() const override {
    return ownAsWrappable(kj::refcounted<AbortController>(jsg::Lock::current(), signal->flag));
  }

  kj::Array<const jsg::Wrappable*> snapshotReferences() const override {
    return kj::arr(snapshotReferenceTo(*signal));
  }

  void snapshotRelink(kj::ArrayPtr<jsg::Wrappable* const> restored) override {
    KJ_IF_SOME(restoredSignal, snapshotRelinkedRef<AbortSignal>(restored[0])) {
      signal = kj::mv(restoredSignal);
    }
  }

  JSG_RESOURCE_TYPE(AbortController, CompatibilityFlags::Reader flags) {
    if (flags.getJsgPropertyOnPrototypeTemplate()) {
      JSG_READONLY_PROTOTYPE_PROPERTY(signal, getSignal);
    } else {
      JSG_READONLY_INSTANCE_PROPERTY(signal, getSignal);
    }
    JSG_METHOD(abort);
  }

  void visitForMemoryInfo(jsg::MemoryTracker& tracker) const {
    tracker.trackField("signal", signal);
  }

 private:
  jsg::Ref<AbortSignal> signal;

  void visitForGc(jsg::GcVisitor& visitor) {
    // We have to be careful with GC here. The event listeners added to the AbortSignal
    // could hold a circular reference to the AbortController.
    visitor.visit(signal);
  }
};

#define EW_BASICS_ISOLATE_TYPES                                                                    \
  api::Event, api::Event::Init, api::EventTarget, api::EventTarget::EventListenerOptions,          \
      api::EventTarget::AddEventListenerOptions, api::EventTarget::HandlerObject,                  \
      api::AbortController, api::AbortSignal, api::AbortAlgorithmHandle,                           \
      EW_ABORT_SIGNAL_HANDLE_ISOLATE_TYPES, EW_SCHEDULER_ISOLATE_TYPES
// The list of basics.h types that are added to worker.c++'s JSG_DECLARE_ISOLATE_TYPE. It includes
// AbortSignalHandle, from abort-signal-handle.h, and the C++ Scheduler's types, from scheduler.h,
// both of which global-scope.h includes.

}  // namespace workerd::api
