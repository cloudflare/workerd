// Copyright (c) 2017-2022 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include "basics.h"

#include "abort-bootstrap.h"
#include "abort-signal-handle.h"
#include "global-scope.h"
#include "js-abort-signal.h"
#include "js-event-target.h"

#include <workerd/io/features.h>
#include <workerd/io/io-context.h>

#include <kj/async.h>
#include <kj/vector.h>

namespace workerd::api {

namespace {
constexpr kj::StringPtr kAbortEvent = "abort"_kj;
// "Special" events are the global addEventListener(...) events that the runtime itself
// will emit for various things (e.g. the "fetch" event). When using module syntax, these
// are not emitted as events and instead should be registered as functions on the exported
// handler. To help make that clearer, if user code calls addEventListener() using one of
// these special types (only when using module syntax), a warning will be logged to the
// console.
// It's important to keep this list in sync with any other top level events that are emitted
// when in worker syntax but called as exports in module syntax.
constexpr bool isSpecialEventType(kj::StringPtr type) {
  // TODO(someday): How should we cover custom events here? Since it's just for a warning I'm
  //   leaving them out for now.
  return type == "fetch" || type == "scheduled" || type == "tail" || type == "trace" ||
      type == "alarm";
}
}  // namespace

EventTarget::ListenerKey EventTarget::EventHandlerHashCallbacks::keyForRow(
    const jsg::TracedOwn<EventHandler>& row) const {
  return {.identity = row->identity, .capture = row->capture};
}

bool EventTarget::EventHandlerHashCallbacks::matches(
    const jsg::TracedOwn<EventHandler>& a, const ListenerKey& b) const {
  return a->capture == b.capture && a->identity == b.identity;
}

uint EventTarget::EventHandlerHashCallbacks::hashCode(const ListenerKey& key) const {
  return kj::hashCode(key.identity.hashCode(), key.capture);
}

jsg::Ref<Event> Event::constructor(jsg::Lock& js, kj::String type, jsg::Optional<Init> init) {
  static const Init defaultInit;
  return js.alloc<Event>(kj::mv(type), init.orDefault(defaultInit), Trusted::NO);
}

kj::StringPtr Event::getType() {
  return type;
}

kj::Maybe<jsg::Ref<EventTarget>> Event::getCurrentTarget() {
  if (flags.isBeingDispatched) {
    return getTarget();
  }
  return kj::none;
}

jsg::Optional<jsg::Ref<EventTarget>> Event::getTarget() {
  return target.map([&](jsg::Ref<EventTarget>& t) { return t.addRef(); });
}

kj::Array<jsg::Ref<EventTarget>> Event::composedPath() {
  if (flags.isBeingDispatched) {
    // When isBeingDispatched is true, target should always be non-null.
    // If it's not, there's a bug that we need to know about.
    return kj::arr(KJ_ASSERT_NONNULL(target).addRef());
  }
  return kj::Array<jsg::Ref<EventTarget>>();
}

void Event::beginDispatch(jsg::Ref<EventTarget> target) {
  JSG_REQUIRE(
      !flags.isBeingDispatched, DOMInvalidStateError, "The event is already being dispatched.");
  flags.isBeingDispatched = true;
  this->target = kj::mv(target);
}

jsg::Ref<EventTarget> EventTarget::constructor(jsg::Lock& js) {
  return js.alloc<EventTarget>();
}

size_t EventTarget::getHandlerCount(kj::StringPtr type) const {
  KJ_IF_SOME(handlerSet, typeMap.find(type)) {
    return handlerSet.handlers.size();
  } else {
    return 0;
  }
}

kj::Array<kj::StringPtr> EventTarget::getHandlerNames() const {
  return KJ_MAP(entry, typeMap) { return entry.key.asPtr(); };
}

bool EventTarget::hasEventListeners() const {
  for (auto& entry: typeMap) {
    if (getHandlerCount(entry.key) > 0) return true;
  }
  return false;
}

void EventTarget::forEachSnapshotListener(
    jsg::Lock& js, kj::FunctionParam<void(const SnapshotListener& listener)> cb) {
  for (auto& entry: typeMap) {
    // The on<type> attribute trampoline (if activated for this type) occupies a regular
    // listener slot under a synthesized identity. It is owned by the C++ attribute state and
    // cannot be replayed through addEventListener(), so it is not transferred.
    kj::Maybe<v8::Local<v8::Object>> trampolineIdentity;
    KJ_IF_SOME(attribute, eventHandlerAttributes.find(entry.key)) {
      KJ_IF_SOME(identity, attribute.listenerIdentity) {
        trampolineIdentity = identity.getHandle(js);
      }
    }

    for (auto& handler: entry.value.handlers.ordered<kj::InsertionOrderIndex>()) {
      auto identity = handler->identity.getHandle(js);
      KJ_IF_SOME(trampoline, trampolineIdentity) {
        if (identity == trampoline) continue;
      }
      KJ_REQUIRE(handler->abortHandler == kj::none,
          "startup snapshot: top-level addEventListener with a `signal` option is not supported",
          entry.key);
      auto callback = KJ_REQUIRE_NONNULL(handler->callback.tryGetHandle(js.v8Isolate),
          "startup snapshot: a listener backed by a native function cannot be transferred",
          entry.key);
      auto receiver = KJ_ASSERT_NONNULL(handler->callback.tryGetReceiver(js.v8Isolate));
      cb(SnapshotListener{
        .type = entry.key,
        .identity = identity,
        .callback = callback,
        .receiver = receiver,
        .once = handler->once,
        .passive = handler->passive,
        .capture = handler->capture,
      });
    }
  }
}

void EventTarget::restoreSnapshotListener(jsg::Lock& js,
    kj::StringPtr type,
    v8::Local<v8::Object> identity,
    HandlerFunction callback,
    SnapshotListenerOptions options) {
  auto& handlerSet = getOrCreate(type);
  auto sizeBefore = handlerSet.handlers.size();
  handlerSet.handlers.upsert(kj::heap<EventHandler>(EventHandler{
                               .identity = jsg::HashableV8Ref<v8::Object>(js.v8Isolate, identity),
                               .callback = kj::mv(callback),
                               .once = options.once,
                               .passive = options.passive,
                               .capture = options.capture,
                             }),
      [&](auto&&...) {});
  if (handlerSet.handlers.size() != sizeBefore) {
    notifyListenerCountChanged(js, type, handlerSet.handlers.size());
  }
}

void EventTarget::addEventListener(jsg::Lock& js,
    kj::String type,
    kj::Maybe<jsg::Identified<Handler>> maybeHandler,
    jsg::Optional<AddEventListenerOpts> maybeOptions,
    const jsg::TypeHandler<jsg::Ref<EventTarget>>& eventTargetHandler) {
  if (flags.warnOnSpecialEvents && isSpecialEventType(type)) {
    js.logWarning(kj::str("When using module syntax, the '", type,
        "' event handler should be "
        "declared as an exported function on the root module as opposed to using "
        "the global addEventListener()."));
  }

  KJ_IF_SOME(handler, maybeHandler) {
    js.withinHandleScope([&] {
      // Per the spec, the handler can be either a Function, or an object with a
      // handleEvent member function.
      HandlerFunction handlerFn = ([&]() {
        KJ_SWITCH_ONEOF(handler.unwrapped) {
          KJ_CASE_ONEOF(fn, HandlerFunction) {
            if (FeatureFlags::get(js).getSetEventTargetThis()) {
              fn.setReceiver(js.v8Ref(eventTargetHandler.wrap(js, JSG_THIS)));
            }
            return kj::mv(fn);
          }
          KJ_CASE_ONEOF(obj, HandlerObject) {
            if (FeatureFlags::get(js).getSetEventTargetThis()) {
              obj.handleEvent.setReceiver(obj.self.asValue(js));
            }
            return kj::mv(obj.handleEvent);
          }
        }
        KJ_UNREACHABLE;
      })();

      bool once = false;
      bool passive = false;
      bool capture = false;
      kj::Maybe<jsg::Ref<AbortSignal>> maybeSignal;
      KJ_IF_SOME(value, maybeOptions) {
        KJ_SWITCH_ONEOF(value) {
          KJ_CASE_ONEOF(b, bool) {
            capture = b;
          }
          KJ_CASE_ONEOF(opts, AddEventListenerOptions) {
            capture = opts.capture.orDefault(false);
            once = opts.once.orDefault(false);
            passive = opts.passive.orDefault(false);
            maybeSignal = kj::mv(opts.signal);
          }
        }
      }
      KJ_IF_SOME(signal, maybeSignal) {
        // If the AbortSignal has already been triggered, then we need to stop here.
        // Return without adding the event listener.
        if (signal->getAborted(js)) {
          return;
        }
      }

      auto maybeAbortHandler = maybeSignal.map([&](jsg::Ref<AbortSignal>& signal) {
        // Per the spec's "add an event listener", the {signal} option registers an abort
        // algorithm — not an 'abort' listener — that removes this listener when the signal
        // aborts. The algorithm lives on the signal, so it captures this EventTarget weakly:
        // a strong ref would let a long-lived signal retain every dead target that ever
        // registered a listener with it, and a bare `this` would rely on the registration
        // handle below never outliving this target. If the target is gone by the time the
        // signal aborts, there is nothing left to remove. (The handle is still held by the
        // listener's own entry, so in the common case the algorithm is unregistered as soon
        // as the listener goes away.)
        auto func = JSG_VISITABLE_LAMBDA((self = JSG_THIS_WEAK(js), type = type.clone(),
                                             handler = handler.identity.addRef(js), capture),
            (handler), (jsg::Lock& js) {
              KJ_IF_SOME(target, self.tryGet()) {
              target.removeListener(js, type, {.identity = handler, .capture = capture});
              } else {
              }
            });

        return signal->addAbortAlgorithm(js, kj::mv(func));
      });

      auto eventHandler = kj::heap<EventHandler>(EventHandler{
        .identity = kj::mv(handler.identity),
        .callback = kj::mv(handlerFn),
        .once = once,
        .passive = passive,
        .capture = capture,
        .abortHandler = kj::mv(maybeAbortHandler),
      });

      auto& handlerSet = getOrCreate(type);
      auto sizeBefore = handlerSet.handlers.size();
      handlerSet.handlers.upsert(kj::mv(eventHandler), [&](auto&&...) {});
      if (handlerSet.handlers.size() != sizeBefore) {
        notifyListenerCountChanged(js, type, handlerSet.handlers.size());
      }
    });
  }
}

void EventTarget::removeEventListener(jsg::Lock& js,
    kj::String type,
    kj::Maybe<jsg::HashableV8Ref<v8::Object>> maybeHandler,
    jsg::Optional<EventListenerOpts> maybeOptions) {
  bool capture = false;
  KJ_IF_SOME(value, maybeOptions) {
    KJ_SWITCH_ONEOF(value) {
      KJ_CASE_ONEOF(b, bool) {
        capture = b;
      }
      KJ_CASE_ONEOF(opts, EventListenerOptions) {
        capture = opts.capture.orDefault(false);
      }
    }
  }

  KJ_IF_SOME(handler, maybeHandler) {
    removeListener(js, type, {.identity = handler, .capture = capture});
  }
}

void EventTarget::removeListener(jsg::Lock& js, kj::StringPtr type, ListenerKey key) {
  js.withinHandleScope([&] {
    KJ_IF_SOME(handlerSet, typeMap.find(type)) {
      if (handlerSet.handlers.eraseMatch(key)) {
        notifyListenerCountChanged(js, type, handlerSet.handlers.size());
      }
    }
  });
}

void EventTarget::notifyListenerCountChanged(jsg::Lock& js, kj::StringPtr type, size_t count) {
  for (auto& observed: getObservedListenerTypes()) {
    if (observed == type) {
      listenerCountChanged(js, type, count);
      break;
    }
  }
  for (auto& entry: listenerCountHooks) {
    if (entry.type == type) {
      // The hook may replace itself, reallocating listenerCountHooks, so nothing here touches
      // `entry` once the call has started.
      auto hook = entry.hook.getHandle(js);
      hook.call(js, js.undefined(), js.str(type), js.num(static_cast<double>(count)));
      return;
    }
  }
}

EventTarget::EventHandlerSet& EventTarget::getOrCreate(kj::StringPtr type) {
  return typeMap.upsert(kj::str(type), EventHandlerSet(), [&](auto&&...) {}).value;
}

void EventTarget::addEventHandlerListener(jsg::Lock& js,
    kj::StringPtr type,
    jsg::HashableV8Ref<v8::Object> identity,
    HandlerFunction callback) {
  auto eventHandler = kj::heap<EventHandler>(EventHandler{
    .identity = kj::mv(identity),
    .callback = kj::mv(callback),
  });
  auto& handlerSet = getOrCreate(type);
  auto sizeBefore = handlerSet.handlers.size();
  handlerSet.handlers.upsert(kj::mv(eventHandler), [&](auto&&...) {});
  if (handlerSet.handlers.size() != sizeBefore) {
    notifyListenerCountChanged(js, type, handlerSet.handlers.size());
  }
}

kj::Maybe<jsg::JsValue> EventTarget::getEventHandlerAttribute(jsg::Lock& js, kj::StringPtr type) {
  if (util::Autogate::isEnabled(util::AutogateKey::TS_EVENT_TARGET)) {
    return JsEventTarget::from(js, *this).getEventHandlerAttribute(js, type);
  }
  KJ_IF_SOME(attribute, eventHandlerAttributes.find(type)) {
    KJ_IF_SOME(handler, attribute.handler) {
      return handler.value.getHandle(js);
    }
  }
  return kj::none;
}

EventTarget::EventHandlerAssignment EventTarget::setEventHandlerAttribute(
    jsg::Lock& js, kj::StringPtr type, EventHandlerValue handler) {
  if (util::Autogate::isEnabled(util::AutogateKey::TS_EVENT_TARGET)) {
    return setTypeScriptEventHandlerAttribute(js, type, kj::mv(handler));
  }
  const auto getOrCreateAttribute = [&]() -> EventHandlerAttribute& {
    return eventHandlerAttributes.findOrCreate(
        type, [&] { return decltype(eventHandlerAttributes)::Entry{kj::str(type), {}}; });
  };

  // Per HTML's event handler semantics: callables (unwrapped as HandlerFunction) become the
  // active handler; non-callable objects are retained as the attribute value but are never
  // invoked; anything else deactivates the handler (treated as null).
  KJ_IF_SOME(h, handler) {
    KJ_SWITCH_ONEOF(h) {
      KJ_CASE_ONEOF(fn, HandlerFunction) {
        auto value = jsg::JsValue(
            KJ_ASSERT_NONNULL(fn.tryGetHandle(js.v8Isolate), "handler function has no wrapper"));
        auto& attribute = getOrCreateAttribute();
        attribute.handler = EventHandlerAttribute::Handler{
          .value = jsg::JsRef(js, value),
          .fn = kj::mv(fn),
        };
        activateEventHandlerAttribute(js, type, attribute);
        return EventHandlerAssignment::CALLABLE;
      }
      KJ_CASE_ONEOF(value, jsg::JsValue) {
        if (value.isObject()) {
          auto& attribute = getOrCreateAttribute();
          attribute.handler = EventHandlerAttribute::Handler{
            .value = jsg::JsRef(js, value),
            .fn = kj::none,
          };
          activateEventHandlerAttribute(js, type, attribute);
          return EventHandlerAssignment::OBJECT;
        }
      }
    }
  }

  // Deactivate: clear the value and remove the trampoline listener, so a later reassignment
  // takes a fresh position in the listener list. The map entry is kept: its presence is what
  // marks the type as managed.
  KJ_IF_SOME(attribute, eventHandlerAttributes.find(type)) {
    attribute.handler = kj::none;
    KJ_IF_SOME(identity, attribute.listenerIdentity) {
      removeListener(js, type, {.identity = identity, .capture = false});
    }
    attribute.listenerIdentity = kj::none;
  }
  return EventHandlerAssignment::CLEARED;
}

EventTarget::EventHandlerAssignment EventTarget::setTypeScriptEventHandlerAttribute(
    jsg::Lock& js, kj::StringPtr type, EventHandlerValue handler) {
  jsg::JsValue value = js.undefined();
  KJ_IF_SOME(h, handler) {
    KJ_SWITCH_ONEOF(h) {
      KJ_CASE_ONEOF(fn, HandlerFunction) {
        value = jsg::JsValue(
            KJ_ASSERT_NONNULL(fn.tryGetHandle(js.v8Isolate), "handler function has no wrapper"));
      }
      KJ_CASE_ONEOF(other, jsg::JsValue) {
        value = other;
      }
    }
  }
  JsEventTarget::from(js, *this).setEventHandlerAttribute(js, type, value);
  if (!value.isObject()) {
    return EventHandlerAssignment::CLEARED;
  }
  return value.isFunction() ? EventHandlerAssignment::CALLABLE : EventHandlerAssignment::OBJECT;
}

void EventTarget::activateEventHandlerAttribute(
    jsg::Lock& js, kj::StringPtr type, EventHandlerAttribute& attribute) {
  // HTML "activate an event handler": if the trampoline listener already exists, the handler
  // keeps its current position in the listener list.
  if (attribute.listenerIdentity != kj::none) {
    return;
  }

  auto identity = jsg::HashableV8Ref<v8::Object>(js.v8Isolate, v8::Object::New(js.v8Isolate));
  attribute.listenerIdentity = identity.addRef(js);

  // The trampoline is deliberately not the handler itself: it invokes whatever value the
  // attribute holds at dispatch time, so reassignment need not (and must not) move it.
  auto trampoline = JSG_VISITABLE_LAMBDA((self = JSG_THIS_WEAK(js), type = kj::str(type)), (),
      (jsg::Lock & js, jsg::Ref<Event> event)->jsg::Optional<jsg::Value> {
        KJ_IF_SOME(target, self.tryGet()) {
        KJ_IF_SOME(attribute, target.eventHandlerAttributes.find(type)) {
        KJ_IF_SOME(handler, attribute.handler) {
        KJ_IF_SOME(fn, handler.fn) {
        return fn(js, kj::mv(event));
        } else {
        }  // Empty elses to squash compiler warnings
        } else {
        }
        } else {
        }
        } else {
        }
        return kj::none;
      });

  addEventHandlerListener(js, type, kj::mv(identity), kj::mv(trampoline));
}

// Implements the reporting half of the spec's "inner invoke" step 11 for listener exceptions
// under DispatchExceptionPolicy::REPORT: deliver the exception to the global scope's
// report-an-exception machinery (which fires the cancelable 'error' event, then falls back
// to the console). Outside of a request (e.g. unit-test contexts without a
// ServiceWorkerGlobalScope), fall back to plain console/inspector reporting.
void EventTarget::reportListenerError(jsg::Lock& js, const jsg::JsValue& exception) {
  if (IoContext::hasCurrent()) {
    IoContext::current().getCurrentLock().getGlobalScope().reportError(js, exception);
  } else {
    js.reportError(exception);
  }
}

EventTarget::DispatchResult EventTarget::dispatchEventImpl(
    jsg::Lock& js, jsg::Ref<Event> event, DispatchExceptionPolicy exceptionPolicy) {
  event->beginDispatch(JSG_THIS);
  KJ_DEFER(event->endDispatch());

  event->clearPreventDefault();

  kj::Maybe<jsg::JsRef<jsg::JsValue>> firstException;

  // First, gather all the function handles that we plan to call. This is important to ensure that
  // the callback can add or remove listeners without affecting the current event's processing.

  bool result = js.withinHandleScope([&] {
    struct Callback {
      // The listener's identity, used to check whether it was removed by an earlier handler
      // and to remove it when `once` is set. Old-style on<event> handlers (found via
      // property reflection rather than the listener list) have none.
      kj::Maybe<jsg::HashableV8Ref<v8::Object>> identity;
      HandlerFunction callback;
      bool once = false;
      bool passive = false;
      bool capture = false;
    };

    kj::Vector<Callback> callbacks;

    // Per the spec, an event at its target runs the target's listeners twice over: once in the
    // capturing pass, which invokes only capture listeners, and once in the bubbling pass, which
    // invokes the rest. Each pass keeps registration order. The set is looked up for each pass
    // because reading the on<event> property between them can run JavaScript that adds listeners.
    const auto addListeners = [&](EventHandlerSet& handlerSet, bool capture) {
      for (auto& handler: handlerSet.handlers.ordered<kj::InsertionOrderIndex>()) {
        if (handler->capture != capture) continue;
        callbacks.add(Callback{
          .identity = handler->identity.addRef(js),
          .callback = handler->callback.addRef(js),
          .once = handler->once,
          .passive = handler->passive,
          .capture = capture,
        });
      }
    };

    KJ_IF_SOME(handlerSet, typeMap.find(event->getType())) {
      callbacks.reserve(handlerSet.handlers.size() + 1);
      addListeners(handlerSet, true);
    }

    // Check if there is an `on<event>` property on this object. If so, we treat that as an event
    // handler, in addition to the ones registered with addEventListener(). This is skipped
    // for event types managed as event handler IDL attributes (see
    // setEventHandlerAttribute(), e.g. AbortSignal's onabort), whose handlers occupy a
    // positioned trampoline listener instead and would otherwise fire twice.
    if (!managesEventHandlerAttribute(event->getType())) {
      KJ_IF_SOME(onProp, onEvents.get(js, kj::str("on", event->getType()))) {
        // If the on-event is not a function, we silently ignore it rather than raise an error.
        KJ_IF_SOME(cb, onProp.tryGet<HandlerFunction>()) {
          callbacks.add(Callback{
            .identity = kj::none,
            .callback = kj::mv(cb),
          });
        }
      }
    }

    KJ_IF_SOME(handlerSet, typeMap.find(event->getType())) {
      addListeners(handlerSet, false);
    }

    const auto isRemoved = [&](ListenerKey key) {
      // This is not the most efficient way to do this but it's what works right now.
      // Instead of capturing direct references to the handler structs, we copy those
      // into the Callbacks vector, which means we need to look up the actual handler
      // again to see if it still exists in the list. The entire way the storage of the
      // handlers is done here can be improved to make this more efficient.
      KJ_IF_SOME(handlerSet, typeMap.find(event->getType())) {
        return handlerSet.handlers.find(key) == kj::none;
      }
      return true;
    };

    for (auto& callback: callbacks) {
      if (event->isStopped()) {
        // stopImmediatePropagation() was called; don't call any further listeners
        break;
      }

      KJ_IF_SOME(identity, callback.identity) {
        ListenerKey key{.identity = identity, .capture = callback.capture};
        // If the handler was removed by an earlier-run handler, then we need to
        // make sure we don't run it. Skip over and continue.
        if (isRemoved(key)) {
          continue;
        }

        // Per spec ("inner invoke" step 5), once-listeners are removed before invocation.
        if (callback.once) {
          removeListener(js, event->getType(), key);
        }
      }

      const auto invoke = [&]() {
        // Per spec ("inner invoke" steps 9 and 12), the in passive listener flag is set only
        // for the duration of a passive listener's invocation.
        if (callback.passive) {
          event->setInPassiveListener(true);
        }
        KJ_DEFER(event->setInPassiveListener(false));

        // Per the standard, the event listener is not supposed to return any value, and
        // if it does, that value is ignored. That can be somewhat problematic if the user
        // passes an async function as the event handler. Doing so counts as undefined
        // behavior and can introduce subtle and difficult to diagnose bugs. Here, if the
        // handler does return a value, we're going to emit a warning but otherwise ignore
        // it. The warning will only be emitted at most once per EventTarget instance.
        auto ret = callback.callback(js, event.addRef());
        KJ_IF_SOME(r, ret) {
          auto handle = r.getHandle(js);
          // Returning true is the same as calling preventDefault() on the event.
          if (handle->IsTrue()) {
            event->preventDefault();
          }
          if (flags.warnOnHandlerReturn && !handle->IsBoolean()) {
            flags.warnOnHandlerReturn = false;
            // To help make debugging easier, let's tailor the warning a bit if it was a
            // promise.
            if (handle->IsPromise()) {
              js.logWarning(kj::str(
                  "An event handler returned a promise that will be ignored. Event handlers "
                  "should not have a return value and should not be async functions."));
            } else {
              js.logWarning(kj::str("An event handler returned a value of type \"",
                  handle->TypeOf(js.v8Isolate),
                  "\" that will be ignored. Event handlers should not have a return value."));
            }
          }
        }
      };

      switch (exceptionPolicy) {
        case DispatchExceptionPolicy::PROPAGATE:
          // The first handler to throw ends the dispatch and the exception flows out of
          // dispatchEventImpl(). The runtime's top-level event delivery depends on this:
          // for example, a throwing 'fetch' handler must fail the request (fail-closed)
          // or trigger fallback (fail-open) rather than let other handlers respond.
          invoke();
          break;
        case DispatchExceptionPolicy::REPORT:
          // Spec "inner invoke" step 11: report the exception and continue with the next
          // listener.
          JSG_TRY(js) {
            invoke();
          }
          JSG_CATCH(exception) {
            auto handle = jsg::JsValue(exception.getHandle(js));
            if (firstException == kj::none) {
              firstException = jsg::JsRef(js, handle);
            }
            reportListenerError(js, handle);
          }
          break;
      }
    }

    return !event->isPreventDefault();
  });

  return DispatchResult{.result = result, .firstException = kj::mv(firstException)};
}

EventTarget::DispatchExceptionPolicy EventTarget::effectiveExceptionPolicy(
    jsg::Lock& js, DispatchExceptionPolicy desired) {
  if (desired == DispatchExceptionPolicy::REPORT) {
    // Fall back to PROPAGATE when the compat flag is not set or when there is no active
    // Worker context (e.g. in C++ unit tests that use the JSG test harness directly).
    KJ_IF_SOME(flags, FeatureFlags::tryGet(js)) {
      if (!flags.getSpecCompliantDispatchExceptions()) {
        return DispatchExceptionPolicy::PROPAGATE;
      }
    } else {
      return DispatchExceptionPolicy::PROPAGATE;
    }
  }
  return desired;
}

bool EventTarget::dispatchEvent(jsg::Lock& js, jsg::Ref<Event> event) {
  // The JS-exposed dispatchEvent() is a spec surface: listener exceptions are reported and
  // do not interrupt the dispatch (nor propagate to the dispatchEvent() caller).
  return dispatchEventImpl(
      js, kj::mv(event), effectiveExceptionPolicy(js, DispatchExceptionPolicy::REPORT))
      .result;
}

AbortSignal::AbortSignal(kj::Maybe<kj::Exception> exception,
    jsg::Optional<jsg::JsRef<jsg::JsValue>> maybeReason,
    Flag flag)
    : flag(flag),
      maybeAbortException(kj::mv(exception)),
      reason(kj::mv(maybeReason)) {}

AbortSignal::~AbortSignal() noexcept(false) {
  if (abortAlgorithmSweepNeeded != nullptr) {
    abortAlgorithmSweepNeeded->signalDestroyed = true;
  }
  // Inside GC the entries' traced handles are never reset, so only a destruction outside GC
  // needs the removed entries released first.
  if (abortAlgorithmSweepNeeded != nullptr && abortAlgorithmSweepNeeded->removed &&
      !jsg::isInGcDestructor()) {
    if (auto isolate = v8::Isolate::TryGetCurrent(); isolate != nullptr) {
      releaseRemovedAbortAlgorithms(isolate);
    }
  }
}

AbortSignalHandle& AbortSignal::getOrCreateHandle(jsg::Lock& js) {
  KJ_IF_SOME(h, handle) {
    return *h;
  }
  return *handle.emplace(js.alloc<AbortSignalHandle>());
}

kj::Maybe<kj::Own<jsg::Wrappable>> AbortSignal::snapshotClone() const {
  bool handleHoldsNativeState = false;
  KJ_IF_SOME(h, handle) {
    handleHoldsNativeState = h->holdsNativeState();
  }
  if (aborting || maybeAbortException != kj::none || reason != kj::none || hasEventListeners() ||
      hasLiveAbortAlgorithms() || dependent || !dependentSignals.empty() ||
      !sourceSignals.empty() || handleHoldsNativeState) {
    return kj::none;
  }
  return ownAsWrappable(kj::refcounted<AbortSignal>(kj::none, kj::none, flag));
}

kj::Maybe<jsg::JsValue> AbortSignal::getOnAbort(jsg::Lock& js) {
  return getEventHandlerAttribute(js, kAbortEvent);
}

void AbortSignal::setOnAbort(jsg::Lock& js, EventHandlerValue handler) {
  // The trampoline's activation registers a regular 'abort' listener, which arms the RPC
  // abort subscription through listenerCountChanged().
  setEventHandlerAttribute(js, kAbortEvent, kj::mv(handler));
}

void AbortSignal::listenerCountChanged(jsg::Lock& js, kj::StringPtr type, size_t count) {
  // Only 'abort' is observed. A notification that leaves 'abort' listeners registered arms too —
  // arming is idempotent, and any such notification means an abort could still be observed.
  if (count > 0) {
    subscribeToRpcAbort(js);
  }
}

kj::ArrayPtr<const kj::StringPtr> AbortSignal::getObservedListenerTypes() const {
  static constexpr kj::StringPtr kObserved[] = {kAbortEvent};
  return kObserved;
}

bool AbortSignal::getAborted(jsg::Lock& js) {
  return maybeAbortException != kj::none || hasPendingReason();
}

jsg::JsValue AbortSignal::getReason(jsg::Lock& js) {
  KJ_IF_SOME(r, reason) {
    return r.getHandle(js);
  }

  KJ_IF_SOME(r, deserializePendingReason(js)) {
    return r;
  }

  return js.undefined();
}

kj::Exception AbortSignal::abortException(
    jsg::Lock& js, const jsg::Optional<kj::OneOf<kj::Exception, jsg::JsValue>>& maybeReason) {
  KJ_IF_SOME(reason, maybeReason) {
    KJ_SWITCH_ONEOF(reason) {
      KJ_CASE_ONEOF(reason, jsg::JsValue) {
        return js.exceptionToKj(reason);
      }
      KJ_CASE_ONEOF(reason, kj::Exception) {
        return reason.clone();
      }
    }
  }

  return JSG_KJ_EXCEPTION(DISCONNECTED, DOMAbortError, "The operation was aborted");
}

jsg::Ref<AbortSignal> AbortSignal::abort(jsg::Lock& js, jsg::Optional<jsg::JsValue> maybeReason) {
  auto exception = abortException(js, maybeReason);
  KJ_IF_SOME(reason, maybeReason) {
    return js.alloc<AbortSignal>(kj::mv(exception), reason.addRef(js));
  }
  auto signalException = exception.clone();
  auto reason = js.exceptionToJsValue(kj::mv(exception));
  return js.alloc<AbortSignal>(kj::mv(signalException), kj::mv(reason));
}

void AbortSignal::throwIfAborted(jsg::Lock& js) {
  if (maybeAbortException != kj::none) {
    KJ_IF_SOME(r, reason) {
      js.throwException(r.getHandle(js));
    } else {
      js.throwException(abortException(js, kj::none));
    }
  }

  KJ_IF_SOME(r, deserializePendingReason(js)) {
    js.throwException(r);
  }
}

jsg::Ref<AbortSignal> AbortSignal::timeout(jsg::Lock& js, double delay) {
  auto signal = js.alloc<AbortSignal>();

  auto context = js.v8Context();

  auto& global = jsg::extractInternalPointer<ServiceWorkerGlobalScope, true>(
      js.v8Isolate, context, context->Global(), jsg::kNonResourceWrappableTagRange);

  // It's worth noting that the setTimeout holds a strong pointer to the AbortSignal,
  // keeping it from being garbage collected before the timer fires or until the request
  // completes, whichever comes first.

  global.setTimeoutInternal([signal = signal.addRef()](jsg::Lock& js) mutable {
    signal->triggerAbort(js,
        JSG_KJ_EXCEPTION(
            DISCONNECTED, DOMTimeoutError, "The operation was aborted due to timeout"));
  }, delay, "AbortSignal.timeout"_kj);

  return kj::mv(signal);
}

jsg::Ref<AbortSignal> AbortSignal::any(jsg::Lock& js, kj::Array<jsg::Ref<AbortSignal>> signals) {
  // Implements the spec's "create a dependent abort signal".

  // If nothing was passed in, we can just return a signal that never aborts.
  if (signals.size() == 0) {
    return js.alloc<AbortSignal>(kj::none, kj::none, AbortSignal::Flag::NEVER_ABORTS);
  }

  // Spec step 2: if any of the signals is already aborted, return an already-aborted signal
  // carrying its reason; nothing gets linked. The spec sets the result's abort reason to the
  // source's, so the result adopts the source's settled state rather than deriving a fresh one
  // from the reason object. Deriving would run that object's getters again — from what is
  // otherwise a pure query — and would reclassify the exception, leaving the result aborting
  // differently from both its source and a dependent that had been linked to that source
  // before it aborted.
  for (auto& sig: signals) {
    if (sig->getAborted(js)) {
      auto abortReason = sig->getReason(js);
      KJ_IF_SOME(exception, sig->maybeAbortException) {
        return js.alloc<AbortSignal>(exception.clone(), abortReason.addRef(js));
      }
      // The signal is aborted only by way of a reason that arrived over RPC and has not been
      // applied yet, so there is no settled exception to adopt; derive one from the reason.
      return AbortSignal::abort(js, abortReason);
    }
  }

  auto resultSignal = js.alloc<AbortSignal>();
  resultSignal->dependent = true;

  // Links resultSignal as a dependent of the given (never itself dependent) source.
  // Duplicate links are harmless: a dependent is only aborted once, so extra entries are
  // skipped at trigger time — matching the spec's set semantics observably.
  const auto linkToSource = [&](AbortSignal& source) {
    // Such a source would only keep resultSignal alive.
    if (source.getNeverAborts()) return;

    source.dependentSignals.add(resultSignal.addRef());
    resultSignal->sourceSignals.add(source.getWeakRefToThis<AbortSignal>(js));

    // A dependent must observe aborts that arrive for the source over RPC, just like any
    // other abort observer.
    source.subscribeToRpcAbort(js);
  };

  // Spec step 4, including the flattening rule: a source that is itself dependent
  // contributes its own sources rather than itself, so dependency chains never form. (A
  // dead flattened source can never abort and so contributes nothing.)
  for (auto& sig: signals) {
    if (!sig->dependent) {
      linkToSource(*sig);
    } else {
      for (auto& weakSource: sig->sourceSignals) {
        KJ_IF_SOME(source, weakSource.tryGet()) {
          linkToSource(source);
        }
      }
    }
  }

  return resultSignal;
}

void AbortSignal::visitForMemoryInfo(jsg::MemoryTracker& tracker) const {
  EventTarget::visitForMemoryInfo(tracker);
  tracker.trackField("reason", reason);
  tracker.trackField("handle", handle);
}

void AbortSignal::visitForGc(jsg::GcVisitor& visitor) {
  visitor.visit(reason);
  visitor.visit(handle);
  for (auto& algorithm: abortAlgorithms) {
    // A removed entry is never run, so tracing it would only keep what it captured alive until
    // it is released. releaseRemovedAbortAlgorithms() makes it safe to drop afterwards.
    if (algorithm.isRemoved()) continue;
    visitor.visit(algorithm.fn);
  }
  for (auto& dep: dependentSignals) {
    visitor.visit(dep);
  }
}

kj::Own<void> AbortSignal::addAbortAction(
    jsg::Lock& js, kj::Function<void(jsg::Lock&, const kj::Exception&)> action) {
  if (getNeverAborts()) {
    return kj::Own<void>();
  }

  auto self = JsAbortSignal(JSG_THIS);
  return getOrCreateHandle(js).addAbortAction(js, self, kj::mv(action));
}

kj::Own<void> AbortSignal::addAbortAlgorithm(jsg::Lock& js, jsg::Function<void()> algorithm) {
  // The RAII registration handle. Dropping it marks its entry removed, and tells the signal a
  // sweep is due. It can be dropped inside GC finalization (from an AbortAlgorithmHandle or an
  // EventTarget's handler set), with the signal condemned in the same GC, so there it must reach
  // neither the signal nor its traced entries. That GC traced the entry, since it was not removed
  // yet when the GC marked, so later GCs can skip it. Dropped outside GC, it releases the entry
  // at once: an entry no GC has traced yet still holds strong handles, and skipping it would keep
  // everything it captured, possibly the signal itself, alive until the next registration or
  // abort.
  class Registration final {
   public:
    Registration(jsg::WeakRef<AbortSignal> signal,
        jsg::IsolateRc<AbortAlgorithmRemoval> removal,
        jsg::IsolateRc<AbortAlgorithmRemoval> sweepNeeded)
        : signal(kj::mv(signal)),
          removal(kj::mv(removal)),
          sweepNeeded(kj::mv(sweepNeeded)) {}
    ~Registration() noexcept(false) {
      removal->removed = true;
      sweepNeeded->removed = true;
      if (jsg::isInGcDestructor() || sweepNeeded->signalDestroyed) return;
      if (auto isolate = v8::Isolate::TryGetCurrent(); isolate != nullptr) {
        KJ_IF_SOME(s, signal.tryAddRef(jsg::Lock::from(isolate))) {
          s->releaseRemovedAbortAlgorithms(isolate);
        }
      }
    }
    KJ_DISALLOW_COPY_AND_MOVE(Registration);

   private:
    jsg::WeakRef<AbortSignal> signal;
    jsg::IsolateRc<AbortAlgorithmRemoval> removal;
    jsg::IsolateRc<AbortAlgorithmRemoval> sweepNeeded;
  };

  if (getNeverAborts()) {
    return kj::Own<void>();
  }

  subscribeToRpcAbort(js);

  if (abortAlgorithmSweepNeeded == nullptr) {
    abortAlgorithmSweepNeeded =
        jsg::IsolateRc<AbortAlgorithmRemoval>(js, kj::rc<AbortAlgorithmRemoval>());
  } else if (abortAlgorithmSweepNeeded->removed) {
    releaseRemovedAbortAlgorithms(js.v8Isolate);
  }

  jsg::IsolateRc<AbortAlgorithmRemoval> removal(js, kj::rc<AbortAlgorithmRemoval>());
  abortAlgorithms.add(AbortAlgorithm{.fn = kj::mv(algorithm), .removal = removal.addRef(js)});
  return kj::heap<Registration>(
      JSG_THIS_WEAK(js), kj::mv(removal), abortAlgorithmSweepNeeded.addRef(js));
}

void AbortSignal::releaseRemovedAbortAlgorithms(v8::Isolate* isolate) {
  // Moving the kept entries' traced functions is safe: this runs from JavaScript, never from GC.
  size_t kept = 0;
  for (auto& entry: abortAlgorithms) {
    if (entry.isRemoved()) {
      jsg::GcVisitor::makeStrong(isolate, entry.fn);
      continue;
    }
    if (&abortAlgorithms[kept] != &entry) {
      abortAlgorithms[kept] = kj::mv(entry);
    }
    ++kept;
  }
  abortAlgorithms.truncate(kept);
  if (abortAlgorithmSweepNeeded != nullptr) {
    abortAlgorithmSweepNeeded->removed = false;
  }
}

bool AbortSignal::hasLiveAbortAlgorithms() const {
  for (auto& entry: abortAlgorithms) {
    if (!entry.isRemoved()) return true;
  }
  return false;
}

jsg::JsValue addAbortAlgorithmForBootstrap(
    jsg::Lock& js, jsg::JsValue signal, jsg::JsValue algorithm) {
  // Both types are registered in EW_BASICS_ISOLATE_TYPES, so the handlers are always
  // present. Asserting keeps the caller (a raw bootstrap callback) free of a failure mode
  // it could not act on.
  auto& signalHandler = KJ_ASSERT_NONNULL(js.tryGetTypeHandler<jsg::Ref<AbortSignal>>(),
      "AbortSignal is missing from the isolate type list");
  auto& handleHandler = KJ_ASSERT_NONNULL(js.tryGetTypeHandler<jsg::Ref<AbortAlgorithmHandle>>(),
      "AbortAlgorithmHandle is missing from the isolate type list");

  auto target = JSG_REQUIRE_NONNULL(
      signalHandler.tryUnwrap(js, signal), TypeError, "addAbortAlgorithm() expects an AbortSignal");
  auto fn = JSG_REQUIRE_NONNULL(
      algorithm.tryCast<jsg::JsFunction>(), TypeError, "addAbortAlgorithm() expects a function");

  auto registration = target->addAbortAlgorithm(js,
      JSG_VISITABLE_LAMBDA((fn = fn.addRef(js)), (fn), (jsg::Lock& js) {
        v8::LocalVector<v8::Value> args(js.v8Isolate);
        fn.getHandle(js).call(js, js.undefined(), args);
      }));
  return jsg::JsValue(handleHandler.wrap(js, js.alloc<AbortAlgorithmHandle>(kj::mv(registration))));
}

jsg::JsValue getAbortedForBootstrap(jsg::Lock& js, jsg::JsValue signal) {
  // Registered in EW_BASICS_ISOLATE_TYPES, as above.
  auto& signalHandler = KJ_ASSERT_NONNULL(js.tryGetTypeHandler<jsg::Ref<AbortSignal>>(),
      "AbortSignal is missing from the isolate type list");
  KJ_IF_SOME(target, signalHandler.tryUnwrap(js, signal)) {
    return js.boolean(target->getAborted(js));
  }
  return js.undefined();
}

void signalAbortForBootstrap(jsg::Lock& js, jsg::JsValue signal, jsg::JsValue reason) {
  // AbortSignal is registered in EW_BASICS_ISOLATE_TYPES, so the handler is always present.
  auto& signalHandler = KJ_ASSERT_NONNULL(js.tryGetTypeHandler<jsg::Ref<AbortSignal>>(),
      "AbortSignal is missing from the isolate type list");
  auto target = JSG_REQUIRE_NONNULL(
      signalHandler.tryUnwrap(js, signal), TypeError, "signalAbort() expects an AbortSignal");
  // triggerAbort() asserts that the signal can abort.
  JSG_REQUIRE(
      !target->getNeverAborts(), TypeError, "signalAbort() expects a signal that can abort");
  target->triggerAbort(js, reason);
}

AbortSignal::Cancellation AbortSignal::newCanceler(jsg::Lock& js) {
  if (getNeverAborts()) {
    return {
      .canceler = kj::heap<ReleasingCanceler>(),
      .registration = kj::Own<void>(),
    };
  }

  if (getAborted(js)) {
    // Already aborted: hand back a pre-canceled canceler; there is no future abort to hook.
    auto exception = [&]() -> kj::Exception {
      KJ_IF_SOME(e, maybeAbortException) {
        return e.clone();
      }
      KJ_IF_SOME(r, deserializePendingReason(js)) {
        return js.exceptionToKj(r);
      }
      KJ_UNREACHABLE;
    }();
    return {
      .canceler = kj::heap<ReleasingCanceler>(kj::mv(exception)),
      .registration = kj::Own<void>(),
    };
  }

  auto canceler = kj::heap<ReleasingCanceler>();
  auto self = JsAbortSignal(JSG_THIS);
  auto registration = getOrCreateHandle(js).registerPendingCancellation(js, self, *canceler);
  return {
    .canceler = kj::mv(canceler),
    .registration = kj::mv(registration),
  };
}

void AbortSignal::setAbortState(
    jsg::Lock& js, jsg::JsRef<jsg::JsValue> newReason, kj::Exception exception) {
  reason = kj::mv(newReason);
  maybeAbortException = kj::mv(exception);
}

void AbortSignal::severSources(jsg::Lock& js) {
  auto sources = kj::mv(sourceSignals);
  for (auto& weakSource: sources) {
    KJ_IF_SOME(source, weakSource.tryGet()) {
      auto& deps = source.dependentSignals;
      for (size_t i = 0; i < deps.size(); i++) {
        if (deps[i].get() == this) {
          for (size_t j = i; j + 1 < deps.size(); j++) {
            deps[j] = kj::mv(deps[j + 1]);
          }
          deps.removeLast();
          break;
        }
      }
    }
  }
}

void AbortSignal::triggerAbort(
    jsg::Lock& js, jsg::Optional<kj::OneOf<kj::Exception, jsg::JsValue>> maybeReason) {
  KJ_ASSERT(flag != Flag::NEVER_ABORTS);
  if (maybeAbortException != kj::none || aborting) {
    return;
  }

  // Spec "signal abort" steps 1-2: settle the abort state.
  //
  // Deriving the native form of a JS reason reads properties off it, so a getter or a Proxy
  // trap can run arbitrary JS here — including JS that calls abort() again. The latch is
  // armed before the derivation, not after, so that such a call finds an abort already under
  // way and returns, leaving this one to decide the outcome. If the derivation throws,
  // nothing has been recorded, so the latch is released and the signal stays abortable.
  aborting = true;
  KJ_ON_SCOPE_FAILURE(aborting = false);

  auto exception = abortException(js, maybeReason);
  auto reasonRef = [&]() -> jsg::JsRef<jsg::JsValue> {
    KJ_IF_SOME(r, maybeReason) {
      KJ_SWITCH_ONEOF(r) {
        KJ_CASE_ONEOF(value, jsg::JsValue) {
          return value.addRef(js);
        }
        KJ_CASE_ONEOF(ex, kj::Exception) {
          return js.exceptionToJsValue(kj::mv(ex));
        }
      }
    }
    return js.exceptionToJsValue(exception.clone());
  }();
  setAbortState(js, kj::mv(reasonRef), kj::mv(exception));

  // Spec steps 3-4: record the same state on every not-yet-aborted dependent NOW — before any
  // abort steps or events run anywhere; their own abort steps run only after ours complete
  // (step 6). Handing each dependent the state settled above keeps this loop free of JS, so
  // nothing can abort a dependent or re-enter severSources() while it is walked, and every
  // dependent reports the reason and rejects with the exception this signal did. A signal
  // linked more than once (e.g. any([s, s])) fails the not-yet-aborted check on the second
  // encounter and so is collected, and aborted, only once. Collect with fresh strong
  // addRef()s rather than by moving the stored refs: the stored refs are GC-traced, and a ref
  // moved out of its visited home would leave the dependent's wrapper collectable by any GC
  // that runs during the abort steps below. Clearing the member also severs the links: an
  // aborted signal has no further use for its dependents, and any() never links to an aborted
  // source, so nothing new can arrive.
  kj::Vector<jsg::Ref<AbortSignal>> dependentsToAbort;
  auto reasonHandle = KJ_ASSERT_NONNULL(reason).getHandle(js);
  auto& settled = KJ_ASSERT_NONNULL(maybeAbortException);
  for (auto& dep: dependentSignals) {
    if (dep->maybeAbortException == kj::none) {
      dep->setAbortState(js, reasonHandle.addRef(js), settled.clone());
      dependentsToAbort.add(dep.addRef());
    }
  }
  dependentSignals.clear();

  // Spec step 5: run our own abort steps.
  if (dependentsToAbort.empty()) {
    runAbortSteps(js);
    return;
  }

  // An exception from one signal's steps (see runAbortSteps()) must not keep the others, which
  // already count as aborted, from running theirs. The first is thrown once all have run, and the
  // rest are reported.
  kj::Maybe<jsg::Value> firstException;
  const auto runStepsOf = [&](AbortSignal& signal) {
    js.tryCatch([&] { signal.runAbortSteps(js); }, [&](jsg::Value exception) {
      if (firstException == kj::none) {
        firstException = kj::mv(exception);
      } else {
        reportListenerError(js, jsg::JsValue(exception.getHandle(js)));
      }
    });
  };
  runStepsOf(*this);

  // Spec step 6: run each collected dependent's abort steps, unlinking each from any other
  // sources it still has (those can no longer abort it, nor need they keep it alive).
  for (auto& dep: dependentsToAbort) {
    dep->severSources(js);
    runStepsOf(*dep);
  }

  KJ_IF_SOME(exception, firstException) {
    js.throwException(kj::mv(exception));
  }
}

void AbortSignal::runAbortSteps(jsg::Lock& js) {
  auto& exception = KJ_ASSERT_NONNULL(maybeAbortException);

  // 1. Abort algorithms (spec "run the abort steps", steps 1-2): run each algorithm in
  //    registration order, then empty the list. The functions are copied out with fresh
  //    strong addRef()s (same pattern as dispatchEventImpl): the stored ones are GC-traced,
  //    and an algorithm may itself run JS — and therefore GC — while later entries await
  //    their turn. Emptying the list first also makes the loop safe against re-entrant
  //    mutation (e.g. an algorithm's effects dropping another algorithm's registration).
  if (!abortAlgorithms.empty()) {
    kj::Vector<jsg::Function<void()>> algorithms;
    algorithms.reserve(abortAlgorithms.size());
    releaseRemovedAbortAlgorithms(js.v8Isolate);
    for (auto& algorithm: abortAlgorithms) {
      algorithms.add(algorithm.fn.addRef(js));
    }
    abortAlgorithms.clear();
    for (auto& algorithm: algorithms) {
      algorithm(js);
    }
  }

  // 2. The native registrations (canceler-wrapped promises and abort actions), each in the
  //    IoContext that made it, then the RPC clones, which get the serialized reason.
  KJ_IF_SOME(h, handle) {
    h->runNativeSteps(
        js, exception, reason.map([&](auto& r) -> jsg::JsValue { return r.getHandle(js); }));
  }

  // 3. Dispatch to local listeners

  // This is questionable only because it goes against the spec but it does help prevent
  // memory leaks. Once the abort signal has been triggered, there's really nothing else
  // the AbortSignal can be used for and no other events make sense. The user code could
  // add more, and could even emit their own events on the signal by using it as an
  // EventTarget directly but that would be rather silly, so stepping outside the lines
  // of the spec here should be just fine.
  //
  // The listeners are removed even if a listener's exception propagates (without
  // spec_compliant_dispatch_exceptions). Under TS_EVENT_TARGET, removing them calls into
  // JavaScript, which must not run while that exception is pending, so tryCatch() holds it until
  // they are gone. tryCatch() rethrows a termination at once: KJ_ON_SCOPE_FAILURE then removes
  // the C++ EventTarget's listeners, but not the TypeScript EventTarget's, since no JavaScript can
  // run (see js-event-target.h).
  auto target = JsEventTarget::from(js, *this);
  KJ_ON_SCOPE_FAILURE(target.removeAllListeners(js));

  // Under spec_compliant_dispatch_exceptions, as the spec requires, "signal abort" doesn't throw:
  // listener exceptions are reported, and the remaining listeners (and, for a source signal, the
  // dependents' abort steps) still run. Without it, effectiveExceptionPolicy() gives PROPAGATE:
  // the first listener exception ends the dispatch and propagates out of triggerAbort().
  auto policy =
      JsEventTarget::effectiveExceptionPolicy(js, JsEventTarget::DispatchExceptionPolicy::REPORT);
  js.tryCatch([&] { target.dispatch(js, JsEvent::createTrusted(js, kAbortEvent), policy); },
      [&](jsg::Value exception) {
    target.removeAllListeners(js);
    js.throwException(kj::mv(exception));
  });
  target.removeAllListeners(js);
}

void AbortSignal::serialize(jsg::Lock& js, jsg::Serializer& serializer) {
  JSG_REQUIRE(FeatureFlags::get(js).getAbortSignalRpc(), DOMDataCloneError,
      "AbortSignal serialization is not enabled.");

  auto& handler = JSG_REQUIRE_NONNULL(serializer.getExternalHandler(), DOMDataCloneError,
      "AbortSignal can only be serialized for RPC.");

  auto externalHandler = dynamic_cast<RpcSerializerExternalHandler*>(&handler);
  JSG_REQUIRE(
      externalHandler != nullptr, DOMDataCloneError, "AbortSignal can only be serialized for RPC.");
  externalHandler->markReplayIneligible();

  // Read the state once, so the payload's flag and whether it carries an external always agree.
  bool aborted = getAborted(js);
  serializer.writeRawUint32(static_cast<uint>(aborted));
  serializer.writeRawUint32(static_cast<uint>(flag));
  // getReason() falls back to a pending (RPC-received but not yet triggered) reason, so a
  // deserialized signal re-serialized before its receiving request processed the abort still
  // carries the reason along; it returns undefined when there is none.
  serializer.write(js, getReason(js));

  if (aborted || getNeverAborts()) {
    // This AbortSignal cannot be triggered in the future. No stream is needed.
    return;
  }

  auto self = JsAbortSignal(JSG_THIS);
  getOrCreateHandle(js).addRpcClone(js, self, *externalHandler);
}

JsAbortSignal AbortSignal::deserialize(
    jsg::Lock& js, rpc::SerializationTag tag, jsg::Deserializer& deserializer) {
  return JsAbortSignal::deserialize(js, tag, deserializer);
}

jsg::Ref<AbortSignal> AbortSignal::deserializeNative(
    jsg::Lock& js, rpc::SerializationTag tag, jsg::Deserializer& deserializer) {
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
    // The signal is already aborted and cannot be triggered again. We don't need to set up RPC.
    // It has the default flag, not the sender's.
    // Its exception is derived from the reason, which can run JavaScript, so that waits until the
    // value has been read; until then it is the exception of a signal aborted without a reason.
    auto signal = js.alloc<AbortSignal>(abortException(js, kj::none), reason.addRef(js));
    deserializer.afterRead(
        [signal = signal.addRef(), reason = reason.addRef(js)](jsg::Lock& js) mutable {
      signal->maybeAbortException = abortException(js, reason.getHandle(js));
    });
    return signal;
  }

  if (flag == Flag::NEVER_ABORTS) {
    // The signal can't be aborted. We don't need to setup RPC
    return js.alloc<AbortSignal>(/* exception */ kj::none, /* maybeReason */ kj::none, flag);
  }

  auto signal = js.alloc<AbortSignal>(/* exception */ kj::none, /* maybeReason */ kj::none, flag);
  signal->handle = AbortSignalHandle::receive(js, *externalHandler);
  return signal;
}

int AbortSignal::getNativeRegistrationCountForTest() {
  KJ_IF_SOME(h, handle) {
    return h->getNativeRegistrationCount();
  }
  return 0;
}

void AbortSignal::dropRpcTriggersForTest() {
  KJ_IF_SOME(h, handle) {
    h->dropRpcTriggers();
  }
}

bool AbortSignal::hasPendingReason() {
  KJ_IF_SOME(h, handle) {
    return h->hasPendingReason();
  }
  return false;
}

kj::Maybe<jsg::JsValue> AbortSignal::deserializePendingReason(jsg::Lock& js) {
  KJ_IF_SOME(h, handle) {
    return h->deserializePendingReason(js);
  }
  return kj::none;
}

void AbortSignal::subscribeToRpcAbort(jsg::Lock& js) {
  KJ_IF_SOME(h, handle) {
    auto self = JsAbortSignal(JSG_THIS);
    h->subscribeToRpcAbort(js, self);
  }
}

bool AbortSignal::isIgnoredForSubrequests(jsg::Lock& js) const {
  // True if this is a signal on the request of an incoming fetch. When the compat flag
  // `requestSignalPassthrough` is set, this flag has no effect. But to ensure backwards
  // compatibility, when this flag is not set, this signal will not be passed through to
  // subrequests derived from the incoming request.

  return !FeatureFlags::get(js).getRequestSignalPassthrough() &&
      flag == Flag::IGNORE_FOR_SUBREQUESTS;
}

void AbortController::abort(jsg::Lock& js, jsg::Optional<jsg::JsValue> maybeReason) {
  signal->triggerAbort(js, maybeReason);
}

void EventTarget::visitForGc(jsg::GcVisitor& visitor) {
  for (auto& entry: typeMap) {
    visitor.visitAll(entry.value.handlers);
  }
  for (auto& entry: eventHandlerAttributes) {
    KJ_IF_SOME(handler, entry.value.handler) {
      visitor.visit(handler.value);
      KJ_IF_SOME(fn, handler.fn) {
        visitor.visit(fn);
      }
    }
    KJ_IF_SOME(identity, entry.value.listenerIdentity) {
      visitor.visit(identity);
    }
  }
  for (auto& entry: listenerCountHooks) {
    visitor.visit(entry.hook);
  }
}

size_t EventTarget::EventHandler::jsgGetMemorySelfSize() const {
  return sizeof(EventHandler);
}

void EventTarget::EventHandler::jsgGetMemoryInfo(jsg::MemoryTracker& tracker) const {
  tracker.trackField("identity", identity);
  tracker.trackField("callback", callback);
  if (abortHandler != kj::none) {
    tracker.trackFieldWithSize("abortHandler", sizeof(kj::Own<void>));
  }
}

size_t EventTarget::EventHandlerSet::jsgGetMemorySelfSize() const {
  return sizeof(EventHandlerSet);
}

void EventTarget::EventHandlerSet::jsgGetMemoryInfo(jsg::MemoryTracker& tracker) const {
  for (const auto& handler: handlers) {
    tracker.trackField("handler", handler);
  }
}

void EventTarget::visitForMemoryInfo(jsg::MemoryTracker& tracker) const {
  tracker.trackField("typeMap", typeMap);
  tracker.trackFieldWithSize("eventHandlerAttributes",
      eventHandlerAttributes.size() * sizeof(decltype(eventHandlerAttributes)::Entry));
  for (const auto& entry: listenerCountHooks) {
    tracker.trackField("listenerCountHook", entry.hook);
  }
}

}  // namespace workerd::api
