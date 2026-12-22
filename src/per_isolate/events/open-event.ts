'use strict';

// OpenEvent, the class of the 'open' event an EventSource fires, under the
// TS_EVENT_TARGET autogate in place of the C++ class (api/events.h). It is
// not a global, and no one but the runtime makes one: the constructor always
// throws. User code reaches the class only through an event's prototype. The
// value events suite, src/tests/events/value-events/, pins its shape.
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
const { Event, eventInternals } = require('events/event') as EventExports;

// A function rather than a class, so that it has the shape JSG gives the C++
// constructor: a name and a length of 0, a `prototype` that is writable
// unless immutable_api_prototypes makes it read-only, and the same error
// called as constructed. The error's stack starts at the caller, as that of
// a native function's error does.
function OpenEvent(): void {
  const error = new TypeErrorCtor('Illegal constructor');
  ErrorCaptureStackTrace(error, OpenEvent);
  throw error;
}

// The prototype the function is created with, which has its `constructor`.
// It is captured here because user code can assign `OpenEvent.prototype`,
// but the runtime's events are still OpenEvents.
const kPrototype = OpenEvent.prototype as object;

// OpenEvent's constructor inherits from Event's, as Web IDL requires, where
// JSG's does not.
ObjectSetPrototypeOf(OpenEvent, Event);
ObjectSetPrototypeOf(kPrototype, Event.prototype);
markAsRuntimeClass(kPrototype, 'OpenEvent');

// The 'open' event the runtime fires: trusted, and neither bubbling nor
// cancelable.
function createTrustedOpenEvent(): object {
  const event = ObjectCreate(kPrototype) as object;
  eventInternals.initializeTrustedEvent(event, 'open');
  return event;
}

// Takes Symbol.toStringTag off without set_tostring_tag, and makes
// `prototype` read-only under immutable_api_prototypes. Reads the flags, so
// main-post.ts calls it, through install.ts.
function applyCompatFlags(): void {
  removeToStringTagUnlessFlagged(kPrototype);
  makePrototypeReadOnlyIfFlagged(OpenEvent);
}

export type OpenEventExports = {
  createTrustedOpenEvent: typeof createTrustedOpenEvent;
  applyCompatFlags: typeof applyCompatFlags;
};

module.exports = {
  createTrustedOpenEvent,
  applyCompatFlags,
};
