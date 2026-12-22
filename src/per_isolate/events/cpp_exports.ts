'use strict';

// The functions the runtime calls under the TS_EVENT_TARGET autogate, to
// fire events at its targets, ask about their listeners and set their
// on<type> attributes: a frozen table, which C++ finds with
// tryGetBootstrapExport(), and whose functions it calls with an undefined
// receiver.
//
// A `target` is undefined for the global scope, and otherwise the wrapper of
// one of the runtime's C++ targets, which event-target.ts adopts. C++ passes
// only what it vouches for, but a function still checks its arguments, so
// that a bug fails loudly.

import type { CommonHelpers } from '../webstreams/common';
import type { EventExports } from './event';
import type { EventTargetExports, FirstException } from './event-target';
import type { CloseEventExports } from './close-event';
import type { ErrorEventExports } from './error-event';
import type { PromiseRejectionEventExports } from './promise-rejection-event';
import type { MessageEventExports } from './message-event';

const {
  ObjectFreeze,
  ObjectSetPrototypeOf,
  TypeError: TypeErrorCtor,
} = primordials;

const { kNullProtoObject } = require('webstreams/common') as CommonHelpers;
const { eventTargetInternals } =
  require('events/event-target') as EventTargetExports;
const { eventInternals } = require('events/event') as EventExports;
const { createTrustedCloseEvent } =
  require('events/close-event') as CloseEventExports;
const { createTrustedErrorEvent } =
  require('events/error-event') as ErrorEventExports;
const { createTrustedPromiseRejectionEvent } =
  require('events/promise-rejection-event') as PromiseRejectionEventExports;
const { createTrustedMessageEvent } =
  require('events/message-event') as MessageEventExports;
const { isPromise } = nativeOps('types');

// JSG calls a function that a C++ setter was given with the global object as
// its receiver, so an on<type> attribute that C++ registers does too.
const kGlobal = globalThis;

function requireString(value: unknown, name: string): string {
  if (typeof value !== 'string') {
    throw new TypeErrorCtor(`${name}() expects a string event type`);
  }
  return value;
}

// What dispatch() returns when a listener threw under `report`: the result,
// and the first exception, which has been reported.
class DispatchOutcome {
  declare result: boolean;
  declare exception: unknown;

  constructor(result: boolean, exception: unknown) {
    this.result = result;
    this.exception = exception;
  }
}
ObjectSetPrototypeOf(DispatchOutcome.prototype, null);
delete (DispatchOutcome.prototype as { constructor?: unknown }).constructor;
ObjectFreeze(DispatchOutcome.prototype);

function requireEventState(
  event: unknown,
  name: string
): NonNullable<ReturnType<typeof eventInternals.tryGetEventState>> {
  const state = eventInternals.tryGetEventState(event);
  if (state === undefined) {
    throw new TypeErrorCtor(`${name}() expects an Event`);
  }
  return state;
}

module.exports = ObjectFreeze({
  __proto__: kNullProtoObject,

  // Dispatches `event` at `target`. With `report`, every listener runs and
  // each exception is reported: the result is dispatch's result if none
  // threw, else a DispatchOutcome. Without it, the first exception ends the
  // dispatch and propagates.
  dispatch(target: unknown, event: unknown, report: unknown): unknown {
    if (report !== true) {
      return eventTargetInternals.dispatch(target, event, false, undefined);
    }
    const first: FirstException = { threw: false, exception: undefined };
    const result = eventTargetInternals.dispatch(target, event, true, first);
    return first.threw ? new DispatchOutcome(result, first.exception) : result;
  },

  // The number of listeners of the given types, together.
  listenerCount(target: unknown, ...types: unknown[]): number {
    let count = 0;
    for (let i = 0; i < types.length; i++) {
      const type = requireString(types[i], 'listenerCount');
      count += eventTargetInternals.listenerCount(target, type);
    }
    return count;
  },

  // The types that have listeners.
  listenerTypes(target: unknown): string[] {
    return eventTargetInternals.listenerTypes(target);
  },

  // For teardown: tells no one.
  removeAllListeners(target: unknown): void {
    eventTargetInternals.removeAllListeners(target);
  },

  getEventHandlerAttribute(target: unknown, type: unknown): unknown {
    return eventTargetInternals.getEventHandlerAttribute(
      target,
      requireString(type, 'getEventHandlerAttribute')
    );
  },

  setEventHandlerAttribute(
    target: unknown,
    type: unknown,
    value: unknown
  ): void {
    eventTargetInternals.setEventHandlerAttribute(
      target,
      requireString(type, 'setEventHandlerAttribute'),
      value,
      kGlobal
    );
  },

  enableWarningOnSpecialEvents(): void {
    eventTargetInternals.enableWarningOnSpecialEvents();
  },

  // A trusted Event, which neither bubbles nor is cancelable.
  createTrustedEvent(type: unknown): object {
    return eventInternals.createTrustedEvent(
      requireString(type, 'createTrustedEvent')
    );
  },

  // A trusted 'message' MessageEvent, as a WebSocket fires one: no source,
  // no lastEventId, and a null origin.
  createMessageEvent(data: unknown): object {
    return createTrustedMessageEvent('message', data, null, '', null);
  },

  // A trusted 'close' CloseEvent, as a WebSocket fires one.
  createCloseEvent(code: unknown, reason: unknown, wasClean: unknown): object {
    if (
      typeof code !== 'number' ||
      typeof reason !== 'string' ||
      typeof wasClean !== 'boolean'
    ) {
      throw new TypeErrorCtor(
        'createCloseEvent() expects a number, a string and a boolean'
      );
    }
    return createTrustedCloseEvent(code, reason, wasClean);
  },

  // A trusted 'error' ErrorEvent, as reportError() and a WebSocket fire one.
  createErrorEvent(
    message: unknown,
    filename: unknown,
    lineno: unknown,
    colno: unknown,
    error: unknown
  ): object {
    if (
      typeof message !== 'string' ||
      typeof filename !== 'string' ||
      typeof lineno !== 'number' ||
      typeof colno !== 'number'
    ) {
      throw new TypeErrorCtor(
        'createErrorEvent() expects two strings and two numbers'
      );
    }
    return createTrustedErrorEvent(message, filename, lineno, colno, error);
  },

  // A trusted 'unhandledrejection' or 'rejectionhandled'
  // PromiseRejectionEvent, as the global scope fires one.
  createPromiseRejectionEvent(
    type: unknown,
    promise: unknown,
    reason: unknown
  ): object {
    if (
      (type !== 'unhandledrejection' && type !== 'rejectionhandled') ||
      !isPromise(promise)
    ) {
      throw new TypeErrorCtor(
        'createPromiseRejectionEvent() expects a rejection event type and ' +
          'a promise'
      );
    }
    return createTrustedPromiseRejectionEvent(type, promise, reason);
  },

  forcePreventDefault(event: unknown): void {
    eventInternals.forcePreventDefault(
      requireEventState(event, 'forcePreventDefault')
    );
  },

  stopImmediatePropagation(event: unknown): void {
    eventInternals.stopImmediatePropagation(
      requireEventState(event, 'stopImmediatePropagation')
    );
  },
});
