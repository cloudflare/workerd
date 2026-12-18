'use strict';

// The seam between EventTarget subclasses implemented in the bootstrap and the
// EventTarget they extend. A subclass uses nothing of EventTarget's beyond its
// public JavaScript surface except through this module: not
// nativeOps('events'), and not the EventTarget primordial.
//
// EventTarget is still implemented in C++ (api/basics.h), and the functions
// here reach the parts of it that C++ subclasses use but JavaScript cannot see,
// through api/event-target-bootstrap.h. When EventTarget moves to the
// bootstrap, this module is reimplemented on top of it and the subclasses do
// not change. The contract below is what that implementation must provide.
//
// THE CONTRACT
//
// EventTarget
//   The class to extend.
//
// setListenerCountHook(target, type, hook)
//   Calls hook(type, count) whenever the number of listeners registered on
//   `target` for `type` changes. Every registration counts: addEventListener()
//   and removeEventListener(), a once-listener's removal as it is dispatched,
//   a removal by the listener's AbortSignal, and the activation and
//   deactivation of the on<type> event handler attribute, whose trampoline
//   occupies a listener slot of its own. Wholesale teardown does not notify.
//   One hook per target and type; registering another replaces it. The hook is
//   called synchronously from inside those operations, possibly mid-dispatch,
//   so it must neither run user code nor throw.
//
// getEventHandlerAttribute(target, type)
// setEventHandlerAttribute(target, type, value)
//   HTML's on<type> event handler IDL attribute. Assigning any object
//   activates a trampoline listener at the end of the listener list, which
//   keeps its position across reassignment; assigning anything else
//   deactivates it, so the next assignment takes a fresh position. Only a
//   callable value is ever invoked, with the target as its receiver (the
//   global object without set_event_target_this); returning true cancels the
//   event. The getter returns the exact value assigned, or null. Once set,
//   on<type> is no longer read as a plain property during dispatch, which
//   would fire the handler twice.
//
// effectiveExceptionPolicy(desired)
//   What a dispatch that wants `desired` must use: 'report' falls back to
//   'propagate' unless spec_compliant_dispatch_exceptions is enabled.
//
// dispatchEvent(target, event, policy)
//   Dispatches `event` at `target` with the policy given, not the effective
//   one. Under 'report' every listener runs, each listener exception is
//   reported as the spec's "inner invoke" requires, and the result is
//   undefined if none threw, else a null-prototype record whose `exception`
//   is the first. Under 'propagate' the first listener exception ends the
//   dispatch and is thrown. Unlike the public dispatchEvent(), the event may
//   be a trusted one.
//
// createTrustedEvent(type)
//   An Event as the runtime fires one: isTrusted, neither bubbling nor
//   cancelable.
//
// createTrustedMessageEvent(type, data, source, lastEventId?, origin?)
//   A MessageEvent as the runtime fires one: isTrusted, `data` as is (not
//   cloned), no ports, `source` (a MessagePort or null), `lastEventId` (the
//   empty string when omitted) and `origin` (a serialized origin; null when
//   omitted).
//
// createTrustedOpenEvent()
//   The 'open' event an EventSource fires, as the runtime fires one: an
//   OpenEvent, isTrusted, neither bubbling nor cancelable.
//
// createTrustedErrorEvent(error)
//   An 'error' ErrorEvent carrying `error` as the runtime fires one:
//   isTrusted, neither bubbling nor cancelable, an empty message and
//   filename, and line and column 0.

import type { RuntimePrimordials } from '../runtime-primordials';

const { FunctionPrototypeCall, SafeWeakMap } = primordials;

const { EventTarget }: RuntimePrimordials = require('runtime-primordials');

const {
  setListenerCountHook,
  getEventHandlerAttribute: utilsGetEventHandlerAttribute,
  setEventHandlerAttribute: utilsSetEventHandlerAttribute,
  dispatchEvent: utilsDispatchEvent,
  createTrustedEvent,
  createTrustedMessageEvent,
  createTrustedOpenEvent,
  createTrustedErrorEvent,
} = nativeOps('events');

type ExceptionPolicy = 'report' | 'propagate';

const compatFlags = nativeOps('bootstrap').getCompatFlags();

const kSpecCompliantDispatchExceptions =
  compatFlags['spec_compliant_dispatch_exceptions'] === true;

function effectiveExceptionPolicy(desired: ExceptionPolicy): ExceptionPolicy {
  return desired === 'report' && !kSpecCompliantDispatchExceptions
    ? 'propagate'
    : desired;
}

const kSetEventTargetThis = compatFlags['set_event_target_this'] === true;

// Under set_event_target_this, the C++ attribute holds a trampoline in place of
// each callable value, which calls it with the target as `this`. Maps each
// trampoline back to its value for the getter.
const trampolineValues = new SafeWeakMap() as WeakMap<object, unknown>;

function getEventHandlerAttribute(target: EventTarget, type: string): unknown {
  const value = utilsGetEventHandlerAttribute(target, type);
  return trampolineValues.get(value as object) ?? value;
}

function setEventHandlerAttribute(
  target: EventTarget,
  type: string,
  value: unknown
): void {
  if (kSetEventTargetThis && typeof value === 'function') {
    const fn = value;
    const trampoline = function (event: Event): unknown {
      return FunctionPrototypeCall(fn, target, event);
    };
    trampolineValues.set(trampoline, fn);
    utilsSetEventHandlerAttribute(target, type, trampoline);
    return;
  }
  utilsSetEventHandlerAttribute(target, type, value);
}

function dispatchEvent(
  target: EventTarget,
  event: Event,
  policy: ExceptionPolicy
): { readonly exception: unknown } | undefined {
  return utilsDispatchEvent(target, event, policy === 'report');
}

export type { ExceptionPolicy };

export type EventTargetInternals = {
  EventTarget: typeof globalThis.EventTarget;
  setListenerCountHook: typeof setListenerCountHook;
  getEventHandlerAttribute: typeof getEventHandlerAttribute;
  setEventHandlerAttribute: typeof setEventHandlerAttribute;
  effectiveExceptionPolicy: typeof effectiveExceptionPolicy;
  dispatchEvent: typeof dispatchEvent;
  createTrustedEvent: typeof createTrustedEvent;
  createTrustedMessageEvent: typeof createTrustedMessageEvent;
  createTrustedOpenEvent: typeof createTrustedOpenEvent;
  createTrustedErrorEvent: typeof createTrustedErrorEvent;
};

module.exports = {
  EventTarget,
  setListenerCountHook,
  getEventHandlerAttribute,
  setEventHandlerAttribute,
  effectiveExceptionPolicy,
  dispatchEvent,
  createTrustedEvent,
  createTrustedMessageEvent,
  createTrustedOpenEvent,
  createTrustedErrorEvent,
};
