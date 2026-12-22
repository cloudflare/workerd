'use strict';

// PromiseRejectionEvent, the global under the TS_EVENT_TARGET autogate in
// place of the C++ class (api/events.h), and the factory of the
// 'unhandledrejection' and 'rejectionhandled' events the runtime fires.
// install.ts installs it. No one but the runtime makes one: the constructor
// always throws. The value events suite, src/tests/events/value-events/,
// pins its shape.
//
// Its attributes are own data properties of each event whatever the flags,
// as JSG_READONLY_INSTANCE_PROPERTY makes them, in the reverse of the order
// JSG registers them, and before Event's.
//
// installEvents() loads this module, so the prototype is built with the
// layout of the flags' defaults, and applyCompatFlags() is called after the
// snapshot.

import type { RuntimeClassHelpers } from '../runtime-class';
import type { EventExports } from './event';

const {
  ErrorCaptureStackTrace,
  ObjectCreate,
  ObjectSetPrototypeOf,
  TypeError: TypeErrorCtor,
} = primordials;

const {
  makePrototypeReadOnlyIfFlagged,
  markAsRuntimeClass,
  removeToStringTagUnlessFlagged,
} = require('runtime-class') as RuntimeClassHelpers;
const { Event, eventInternals, subclassInternals } =
  require('events/event') as EventExports;
const { defineDataProperty } = subclassInternals;

// A function rather than a class, so that it has the shape JSG gives the C++
// constructor: a name and a length of 0, a `prototype` that is writable
// unless immutable_api_prototypes makes it read-only, and the same error
// called as constructed. The error's stack starts at the caller, as that of
// a native function's error does.
function PromiseRejectionEvent(): void {
  const error = new TypeErrorCtor('Illegal constructor');
  ErrorCaptureStackTrace(error, PromiseRejectionEvent);
  throw error;
}

// The prototype the function is created with, which has its `constructor`.
// It is captured here because user code can assign
// `PromiseRejectionEvent.prototype`, but the runtime's events are still
// PromiseRejectionEvents.
const kPrototype = PromiseRejectionEvent.prototype as object;

// PromiseRejectionEvent's constructor inherits from Event's, as Web IDL
// requires, where JSG's does not.
ObjectSetPrototypeOf(PromiseRejectionEvent, Event);
ObjectSetPrototypeOf(kPrototype, Event.prototype);
markAsRuntimeClass(kPrototype, 'PromiseRejectionEvent');

// The event the runtime fires, of `type`, 'unhandledrejection' or
// 'rejectionhandled': trusted, and neither bubbling nor cancelable.
function createTrustedPromiseRejectionEvent(
  type: string,
  promise: Promise<unknown>,
  reason: unknown
): object {
  const event = ObjectCreate(kPrototype) as object;
  defineDataProperty(event, 'reason', reason);
  defineDataProperty(event, 'promise', promise);
  eventInternals.initializeTrustedEvent(event, type);
  return event;
}

// Takes Symbol.toStringTag off without set_tostring_tag, and makes
// `prototype` read-only under immutable_api_prototypes. Reads the flags, so
// main-post.ts calls it, through install.ts.
function applyCompatFlags(): void {
  removeToStringTagUnlessFlagged(kPrototype);
  makePrototypeReadOnlyIfFlagged(PromiseRejectionEvent);
}

export type PromiseRejectionEventExports = {
  PromiseRejectionEvent: typeof PromiseRejectionEvent;
  createTrustedPromiseRejectionEvent: typeof createTrustedPromiseRejectionEvent;
  applyCompatFlags: typeof applyCompatFlags;
};

module.exports = {
  PromiseRejectionEvent,
  createTrustedPromiseRejectionEvent,
  applyCompatFlags,
};
