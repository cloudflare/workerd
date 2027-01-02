'use strict';

// ErrorEvent, the global under the TS_EVENT_TARGET autogate in place of the
// C++ class (api/events.h), and the factory of the 'error' event the runtime
// fires for reportError(), an uncaught exception, a WebSocket and an
// EventSource. install.ts installs it. The value events suite,
// src/tests/events/value-events/, pins its shape.
//
// It behaves as the C++ class does under every flag, down to JSG's argument
// conversions and messages: `lineno` and `colno` are converted as C++ ints.
// `message` and `filename` are converted with ToString and keep a lone
// surrogate, where the C++ class's kj::String members replace it (the
// suite's ledger). Its attributes are accessors of the prototype whatever the
// flags, as JSG_READONLY_PROTOTYPE_PROPERTY makes them, so an ErrorEvent has
// only Event's own properties. Its state is an ErrorEventState under a
// V8-private property.
//
// installEvents() loads this module, so the prototype is built with the
// layout of the flags' defaults, and applyCompatFlags() is called after the
// snapshot.

import type { RuntimeClassHelpers } from '../runtime-class';
import type { JsgConversions } from '../jsg-convert';
import type { IsObjectHelpers } from '../is-object';
import type { EventExports, EventInitDict } from './event';
import type { EventFlagsExports } from './flags';

const {
  ObjectCreate,
  ObjectDefineProperties,
  ObjectFreeze,
  ObjectSetPrototypeOf,
  ReflectOwnKeys,
  TypeError: TypeErrorCtor,
} = primordials;

const { getPrivateSymbol } = nativeOps('util');

const {
  kIllegalInvocation,
  makePrototypeReadOnlyIfFlagged,
  markAsRuntimeClass,
  removeToStringTagUnlessFlagged,
  setNameAndLength,
} = require('runtime-class') as RuntimeClassHelpers;
const { convertInt } = require('jsg-convert') as JsgConversions;
const { isObject } = require('is-object') as IsObjectHelpers;
const { getEventFlags } = require('events/flags') as EventFlagsExports;
const { Event, eventInternals, subclassInternals } =
  require('events/event') as EventExports;
const {
  callWithoutNew,
  typeMissing,
  initMismatch,
  convertEventInit,
  initializeEvent,
  prototypeAccessor,
  defineConstructorProperty,
  nameAccessor,
} = subclassInternals;

const kCallWithoutNew = callWithoutNew('ErrorEvent');
const kTypeMissing = typeMissing('ErrorEvent');
const kInitMismatch = initMismatch('ErrorEvent', 'ErrorEventInit');

const kErrorEventState = getPrivateSymbol('workerd:errorEventState');

interface ErrorEventInitDict extends EventInitDict {
  message?: unknown;
  filename?: unknown;
  lineno?: unknown;
  colno?: unknown;
  error?: unknown;
}

// An ErrorEvent's own state; Event's is the EventState event.ts attaches.
class ErrorEventState {
  declare message: string;
  declare filename: string;
  declare lineno: number;
  declare colno: number;
  declare error: unknown;

  constructor(
    message: string,
    filename: string,
    lineno: number,
    colno: number,
    error: unknown
  ) {
    this.message = message;
    this.filename = filename;
    this.lineno = lineno;
    this.colno = colno;
    this.error = error;
  }
}
// A null-prototype record, never reachable by user code.
ObjectSetPrototypeOf(ErrorEventState.prototype, null);
delete (ErrorEventState.prototype as { constructor?: unknown }).constructor;
ObjectFreeze(ErrorEventState.prototype);

function attachState(event: object, state: ErrorEventState): void {
  (event as Record<symbol, ErrorEventState>)[kErrorEventState] = state;
}

// The state of a getter's receiver, which must be an ErrorEvent: an Event
// that no ErrorEvent constructor made has none.
function errorEventState(self: unknown): ErrorEventState {
  const state = isObject(self)
    ? (self as Record<symbol, ErrorEventState | undefined>)[kErrorEventState]
    : undefined;
  if (state === undefined) throw new TypeErrorCtor(kIllegalInvocation);
  return state;
}

// The attributes' getters. Plain functions, as JSG's are: each has a
// `prototype`. Their names and lengths are JSG's, which depend on the flags
// (see applyCompatFlags()).

function getFilename(this: unknown): string {
  return errorEventState(this).filename;
}

function getMessage(this: unknown): string {
  return errorEventState(this).message;
}

function getLineno(this: unknown): number {
  return errorEventState(this).lineno;
}

function getColno(this: unknown): number {
  return errorEventState(this).colno;
}

function getError(this: unknown): unknown {
  return errorEventState(this).error;
}

// The attributes, in the order JSG_RESOURCE_TYPE(ErrorEvent) registers them.
const kAttributes = {
  __proto__: null,
  filename: prototypeAccessor(getFilename),
  message: prototypeAccessor(getMessage),
  lineno: prototypeAccessor(getLineno),
  colno: prototypeAccessor(getColno),
  error: prototypeAccessor(getError),
} as unknown as PropertyDescriptorMap;

// `new ErrorEvent(type, eventInitDict)`, converting its arguments as JSG
// converts the C++ constructor's: the type and Event's members as Event's
// constructor does, then `message`, `filename`, `lineno`, `colno` and
// `error`, each read once and converted as it is read. A member that is
// undefined takes its default; `error` is kept as it is.
const ErrorEvent = function ErrorEvent(
  this: object,
  type: unknown,
  eventInitDict: unknown
): void {
  if (new.target === undefined) {
    throw new TypeErrorCtor(kCallWithoutNew);
  }
  if (arguments.length < 1) {
    throw new TypeErrorCtor(kTypeMissing);
  }
  const typeString = `${type as string}`;
  let flags = 0;
  let message = '';
  let filename = '';
  let lineno = 0;
  let colno = 0;
  let error: unknown;
  if (eventInitDict != null) {
    if (!isObject(eventInitDict)) {
      throw new TypeErrorCtor(kInitMismatch);
    }
    const dict = eventInitDict as ErrorEventInitDict;
    flags = convertEventInit(dict);
    const messageValue = dict.message;
    if (messageValue !== undefined) message = `${messageValue as string}`;
    const filenameValue = dict.filename;
    if (filenameValue !== undefined) filename = `${filenameValue as string}`;
    const linenoValue = dict.lineno;
    if (linenoValue !== undefined) lineno = convertInt(linenoValue);
    const colnoValue = dict.colno;
    if (colnoValue !== undefined) colno = convertInt(colnoValue);
    error = dict.error;
  }
  initializeEvent(this, typeString, flags);
  attachState(
    this,
    new ErrorEventState(message, filename, lineno, colno, error)
  );
} as unknown as {
  new (type: string, init?: object): object;
  prototype: object;
};

// The prototype the function is created with. It is captured here because
// user code can assign `ErrorEvent.prototype`, but the runtime's events are
// still ErrorEvents.
const kPrototype = ErrorEvent.prototype;

// Builds the prototype as JSG_RESOURCE_TYPE(ErrorEvent) builds it: the
// attributes, the constructor, and the marks of a resource type. A function's
// prototype starts with its constructor, which is moved after the attributes.
// ErrorEvent's constructor inherits from Event's, as Web IDL requires, where
// JSG's does not.
setNameAndLength(ErrorEvent, 'ErrorEvent', 0);
ObjectSetPrototypeOf(ErrorEvent, Event);
ObjectSetPrototypeOf(kPrototype, Event.prototype);
delete (kPrototype as { constructor?: unknown }).constructor;
ObjectDefineProperties(kPrototype, kAttributes);
defineConstructorProperty(kPrototype, ErrorEvent);
markAsRuntimeClass(kPrototype, 'ErrorEvent');

// The 'error' event the runtime fires: trusted, and neither bubbling nor
// cancelable.
function createTrustedErrorEvent(
  message: string,
  filename: string,
  lineno: number,
  colno: number,
  error: unknown
): object {
  const event = ObjectCreate(kPrototype) as object;
  eventInternals.initializeTrustedEvent(event, 'error');
  attachState(
    event,
    new ErrorEventState(message, filename, lineno, colno, error)
  );
  return event;
}

// Names the getters as Web IDL does and gives the constructor Web IDL's
// length under spec_compliant_property_attributes, takes Symbol.toStringTag
// off without set_tostring_tag, and makes `prototype` read-only under
// immutable_api_prototypes. Reads the flags, so main-post.ts calls it,
// through install.ts.
function applyCompatFlags(): void {
  if (getEventFlags().specCompliantPropertyAttributes) {
    const names = ReflectOwnKeys(kAttributes);
    for (let i = 0; i < names.length; i++) {
      nameAccessor(kPrototype, names[i] as string);
    }
    setNameAndLength(ErrorEvent, 'ErrorEvent', 1);
  }
  removeToStringTagUnlessFlagged(kPrototype);
  makePrototypeReadOnlyIfFlagged(ErrorEvent);
}

export type ErrorEventExports = {
  ErrorEvent: typeof ErrorEvent;
  createTrustedErrorEvent: typeof createTrustedErrorEvent;
  applyCompatFlags: typeof applyCompatFlags;
};

module.exports = {
  ErrorEvent,
  createTrustedErrorEvent,
  applyCompatFlags,
};
