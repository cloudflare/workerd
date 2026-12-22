'use strict';

// The seam between EventTarget subclasses implemented in the bootstrap and the
// EventTarget they extend. A subclass uses nothing of EventTarget's beyond its
// public JavaScript surface except through this module: not
// nativeOps('events'), and not the EventTarget primordial.
//
// Under the TS_EVENT_TARGET autogate, EventTarget is the TypeScript class
// (event-target.ts), and the functions here use its internals. Otherwise it
// is the C++ class (api/basics.h), and they reach the parts of it that C++
// subclasses use but JavaScript cannot see through
// api/event-target-bootstrap.h. The subclasses are the same either way: the
// contract below is what both provide.
//
// THE CONTRACT
//
// EventTarget
//   The class to extend.
//
// EventTargetPrototype
//   EventTarget.prototype as it was before user code ran, for a subclass in a
//   module that loads on first use (see EventTargetHeritage in
//   messagechannel/messagechannel.ts).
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

import type { EventTargetExports, FirstException } from './event-target';
import type { EventExports } from './event';
import type { RuntimePrimordials } from '../runtime-primordials';
import type { OpenEventExports } from './open-event';
import type { ErrorEventExports } from './error-event';
import type { MessageEventExports } from './message-event';

const {
  FunctionPrototypeCall,
  ObjectFreeze,
  ObjectSetPrototypeOf,
  SafeWeakMap,
} = primordials;

const {
  EventTarget: CppEventTarget,
  EventTargetPrototype: cppEventTargetPrototype,
}: RuntimePrimordials = require('runtime-primordials');

const nativeEvents = nativeOps('events');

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

type DispatchOutcome = { readonly exception: unknown } | undefined;

type ListenerCountHook = (type: string, count: number) => void;

interface Seam {
  EventTarget: typeof globalThis.EventTarget;
  EventTargetPrototype: object;
  setListenerCountHook(
    target: EventTarget,
    type: string,
    hook: ListenerCountHook
  ): void;
  getEventHandlerAttribute(target: EventTarget, type: string): unknown;
  setEventHandlerAttribute(
    target: EventTarget,
    type: string,
    value: unknown
  ): void;
  effectiveExceptionPolicy: typeof effectiveExceptionPolicy;
  dispatchEvent(
    target: EventTarget,
    event: Event,
    policy: ExceptionPolicy
  ): DispatchOutcome;
  createTrustedEvent(type: string): Event;
  createTrustedMessageEvent(
    type: string,
    data: unknown,
    source: object | null,
    lastEventId?: string,
    origin?: string | null
  ): MessageEvent;
  createTrustedOpenEvent(): Event;
  createTrustedErrorEvent(error: unknown): ErrorEvent;
}

// What dispatchEvent() returns when a listener threw under 'report'.
class ListenerException {
  declare exception: unknown;

  constructor(exception: unknown) {
    this.exception = exception;
  }
}
ObjectSetPrototypeOf(ListenerException.prototype, null);
delete (ListenerException.prototype as { constructor?: unknown }).constructor;
ObjectFreeze(ListenerException.prototype);

// The seam over the TypeScript EventTarget.
function typeScriptSeam(): Seam {
  const { EventTarget, eventTargetPrototype, eventTargetInternals } =
    require('events/event-target') as EventTargetExports;
  const { eventInternals } = require('events/event') as EventExports;
  const { createTrustedOpenEvent } =
    require('events/open-event') as OpenEventExports;
  const { createTrustedErrorEvent } =
    require('events/error-event') as ErrorEventExports;
  const { createTrustedMessageEvent } =
    require('events/message-event') as MessageEventExports;
  return {
    EventTarget: EventTarget as unknown as typeof globalThis.EventTarget,
    EventTargetPrototype: eventTargetPrototype,
    setListenerCountHook(target, type, hook): void {
      eventTargetInternals.setListenerCountHook(target, type, hook);
    },
    getEventHandlerAttribute(target, type): unknown {
      return eventTargetInternals.getEventHandlerAttribute(target, type);
    },
    setEventHandlerAttribute(target, type, value): void {
      eventTargetInternals.setEventHandlerAttribute(
        target,
        type,
        value,
        kSetEventTargetThis ? target : globalThis
      );
    },
    effectiveExceptionPolicy,
    dispatchEvent(target, event, policy): DispatchOutcome {
      if (policy !== 'report') {
        eventTargetInternals.dispatch(target, event, false, undefined);
        return undefined;
      }
      const first: FirstException = { threw: false, exception: undefined };
      eventTargetInternals.dispatch(target, event, true, first);
      return first.threw ? new ListenerException(first.exception) : undefined;
    },
    createTrustedEvent(type): Event {
      return eventInternals.createTrustedEvent(type) as Event;
    },
    createTrustedMessageEvent(
      type,
      data,
      source,
      lastEventId = '',
      origin = null
    ): MessageEvent {
      return createTrustedMessageEvent(
        type,
        data,
        source ?? null,
        lastEventId,
        origin
      ) as MessageEvent;
    },
    createTrustedOpenEvent(): Event {
      return createTrustedOpenEvent() as Event;
    },
    createTrustedErrorEvent(error): ErrorEvent {
      return createTrustedErrorEvent('', '', 0, 0, error) as ErrorEvent;
    },
  };
}

// The seam over the C++ EventTarget.
function nativeSeam(): Seam {
  const {
    setListenerCountHook,
    getEventHandlerAttribute: nativeGetEventHandlerAttribute,
    setEventHandlerAttribute: nativeSetEventHandlerAttribute,
    dispatchEvent: nativeDispatchEvent,
    createTrustedEvent,
    createTrustedMessageEvent,
    createTrustedOpenEvent,
    createTrustedErrorEvent,
  } = nativeEvents;

  // Under set_event_target_this, the C++ attribute holds a trampoline in place
  // of each callable value, which calls it with the target as `this`. Maps
  // each trampoline back to its value for the getter.
  const trampolineValues = new SafeWeakMap() as WeakMap<object, unknown>;

  return {
    EventTarget: CppEventTarget,
    EventTargetPrototype: cppEventTargetPrototype,
    setListenerCountHook,
    getEventHandlerAttribute(target, type): unknown {
      const value = nativeGetEventHandlerAttribute(target, type);
      return trampolineValues.get(value as object) ?? value;
    },
    setEventHandlerAttribute(target, type, value): void {
      if (kSetEventTargetThis && typeof value === 'function') {
        const fn = value;
        const trampoline = function (event: Event): unknown {
          return FunctionPrototypeCall(fn, target, event);
        };
        trampolineValues.set(trampoline, fn);
        nativeSetEventHandlerAttribute(target, type, trampoline);
        return;
      }
      nativeSetEventHandlerAttribute(target, type, value);
    },
    effectiveExceptionPolicy,
    dispatchEvent(target, event, policy): DispatchOutcome {
      return nativeDispatchEvent(target, event, policy === 'report');
    },
    createTrustedEvent,
    createTrustedMessageEvent,
    createTrustedOpenEvent,
    createTrustedErrorEvent,
  };
}

export type { ExceptionPolicy };

export type EventTargetInternals = Seam;

module.exports = autogates['ts-event-target'] ? typeScriptSeam() : nativeSeam();
