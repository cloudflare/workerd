'use strict';

// CloseEvent, the global under the TS_EVENT_TARGET autogate in place of the
// C++ class (api/events.h), and the factory of the 'close' event a WebSocket
// fires. install.ts installs it. The value events suite,
// src/tests/events/value-events/, pins its shape.
//
// It behaves as the C++ class does under every flag, down to JSG's argument
// conversions and messages: `code` is converted as a C++ int, `reason` as a
// USVString. Its attributes are own data properties of each event whatever
// the flags, as JSG_READONLY_INSTANCE_PROPERTY makes them, in the reverse of
// the order JSG registers them, and before Event's.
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
  ObjectSetPrototypeOf,
  TypeError: TypeErrorCtor,
} = primordials;

const {
  makePrototypeReadOnlyIfFlagged,
  markAsRuntimeClass,
  removeToStringTagUnlessFlagged,
  setNameAndLength,
} = require('runtime-class') as RuntimeClassHelpers;
const { convertInt, convertUSVString } =
  require('jsg-convert') as JsgConversions;
const { isObject } = require('is-object') as IsObjectHelpers;
const { getEventFlags } = require('events/flags') as EventFlagsExports;
const { Event, eventInternals, subclassInternals } =
  require('events/event') as EventExports;
const {
  callWithoutNew,
  typeMissing,
  initMismatch,
  convertEventInit,
  defineDataProperty,
  initializeEvent,
} = subclassInternals;

const kCallWithoutNew = callWithoutNew('CloseEvent');
const kTypeMissing = typeMissing('CloseEvent');
const kInitMismatch = initMismatch('CloseEvent', 'Initializer');

interface CloseEventInitDict extends EventInitDict {
  code?: unknown;
  reason?: unknown;
  wasClean?: unknown;
}

function defineAttributes(
  event: object,
  code: number,
  reason: string,
  wasClean: boolean
): void {
  defineDataProperty(event, 'wasClean', wasClean);
  defineDataProperty(event, 'reason', reason);
  defineDataProperty(event, 'code', code);
}

// `new CloseEvent(type, eventInitDict)`, converting its arguments as JSG
// converts the C++ constructor's: the type and Event's members as Event's
// constructor does, then `code`, `reason` and `wasClean`, each read once and
// converted as it is read. A member that is undefined takes its default.
const CloseEvent = function CloseEvent(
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
  let code = 0;
  let reason = '';
  let wasClean = false;
  if (eventInitDict != null) {
    if (!isObject(eventInitDict)) {
      throw new TypeErrorCtor(kInitMismatch);
    }
    const dict = eventInitDict as CloseEventInitDict;
    flags = convertEventInit(dict);
    const codeValue = dict.code;
    if (codeValue !== undefined) code = convertInt(codeValue);
    const reasonValue = dict.reason;
    if (reasonValue !== undefined) reason = convertUSVString(reasonValue);
    wasClean = !!dict.wasClean;
  }
  defineAttributes(this, code, reason, wasClean);
  initializeEvent(this, typeString, flags);
} as unknown as {
  new (type: string, init?: object): object;
  prototype: object;
};

// The prototype the function is created with, which has its `constructor`.
// It is captured here because user code can assign `CloseEvent.prototype`,
// but the runtime's events are still CloseEvents.
const kPrototype = CloseEvent.prototype;

// CloseEvent's constructor inherits from Event's, as Web IDL requires, where
// JSG's does not.
setNameAndLength(CloseEvent, 'CloseEvent', 0);
ObjectSetPrototypeOf(CloseEvent, Event);
ObjectSetPrototypeOf(kPrototype, Event.prototype);
markAsRuntimeClass(kPrototype, 'CloseEvent');

// The 'close' event the runtime fires: trusted, and neither bubbling nor
// cancelable.
function createTrustedCloseEvent(
  code: number,
  reason: string,
  wasClean: boolean
): object {
  const event = ObjectCreate(kPrototype) as object;
  defineAttributes(event, code, reason, wasClean);
  eventInternals.initializeTrustedEvent(event, 'close');
  return event;
}

// Gives the constructor Web IDL's length under
// spec_compliant_property_attributes, takes Symbol.toStringTag off without
// set_tostring_tag, and makes `prototype` read-only under
// immutable_api_prototypes. Reads the flags, so main-post.ts calls it,
// through install.ts.
function applyCompatFlags(): void {
  if (getEventFlags().specCompliantPropertyAttributes) {
    setNameAndLength(CloseEvent, 'CloseEvent', 1);
  }
  removeToStringTagUnlessFlagged(kPrototype);
  makePrototypeReadOnlyIfFlagged(CloseEvent);
}

export type CloseEventExports = {
  CloseEvent: typeof CloseEvent;
  createTrustedCloseEvent: typeof createTrustedCloseEvent;
  applyCompatFlags: typeof applyCompatFlags;
};

module.exports = {
  CloseEvent,
  createTrustedCloseEvent,
  applyCompatFlags,
};
