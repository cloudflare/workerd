'use strict';

// MessageEvent, the global under the TS_EVENT_TARGET autogate in place of the
// C++ class (api/events.h), and the factory of the 'message' events the
// runtime fires: a WebSocket's, an EventSource's and a MessagePort's.
// install.ts installs it. The value events suite,
// src/tests/events/value-events/, pins its shape.
//
// It behaves as the C++ class does under every flag, down to JSG's argument
// conversions and messages: `origin` is converted as a USVString, `source`
// as a MessagePort or null, and `ports` as a C++ kj::Array of MessagePorts.
// `lastEventId` is converted with ToString and keeps a lone surrogate, where
// the C++ class's kj::String member replaces it (the suite's ledger). Its
// attributes are own properties of each event whatever the flags, as
// JSG_READONLY_INSTANCE_PROPERTY makes them, in the reverse of the order JSG
// registers them, and before Event's: read-only data properties, but for
// `ports`, which is a new array on every read, as the C++ getter makes one,
// and so an accessor without a setter.
//
// installEvents() loads this module, so the prototype is built with the
// layout of the flags' defaults, and applyCompatFlags() is called after the
// snapshot.

import type { RuntimeClassHelpers } from '../runtime-class';
import type { JsgConversions } from '../jsg-convert';
import type { IsObjectHelpers } from '../is-object';
import type { InternalArrayHelpers } from '../internal-array';
import type { EventExports, EventInitDict } from './event';
import type { EventFlagsExports } from './flags';

const {
  ArrayIsArray,
  ObjectCreate,
  ObjectDefineProperty,
  ObjectGetOwnPropertyDescriptor,
  ObjectSetPrototypeOf,
  TypeError: TypeErrorCtor,
} = primordials;

const { getPrivateSymbol } = nativeOps('util');
const { isProxy } = nativeOps('types');

const {
  makePrototypeReadOnlyIfFlagged,
  markAsRuntimeClass,
  removeToStringTagUnlessFlagged,
  setNameAndLength,
} = require('runtime-class') as RuntimeClassHelpers;
const { convertUSVString } = require('jsg-convert') as JsgConversions;
const { isObject } = require('is-object') as IsObjectHelpers;
const { internalArray, toUserArray } =
  require('internal-array') as InternalArrayHelpers;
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

const kCallWithoutNew = callWithoutNew('MessageEvent');
const kTypeMissing = typeMissing('MessageEvent');
const kInitMismatch = initMismatch('MessageEvent', 'Initializer');

// JSG's messages for a `source` or `ports` member of the wrong type, and for
// an element of `ports` that is not a MessagePort.
const kSourceMismatch =
  "Incorrect type for the 'source' field on 'Initializer': the provided " +
  "value is not of type 'MessagePort'.";
const kPortsMismatch =
  "Incorrect type for the 'ports' field on 'Initializer': the provided " +
  "value is not of type 'Array'.";

function portMismatch(index: number): string {
  return (
    `Incorrect type for array element ${index}: the provided value is not ` +
    "of type 'MessagePort'."
  );
}

// The brand C++ recognizes ports by (messageevent::MessagePort::BRAND),
// which messagechannel/messagechannel.ts gives each port.
const kMessagePortBrand = getPrivateSymbol('workerd:MessagePort');

// An event's ports, when it has any.
const kPorts = getPrivateSymbol('workerd:messageEventPorts');

interface MessageEventInitDict extends EventInitDict {
  data?: unknown;
  origin?: unknown;
  lastEventId?: unknown;
  source?: unknown;
  ports?: unknown;
}

function isMessagePort(value: unknown): value is object {
  return (
    isObject(value) &&
    (value as Record<symbol, unknown>)[kMessagePortBrand] === true
  );
}

// `source` as JSG converts a kj::Maybe of a MessagePort: undefined and null
// are null, and so, without dont_substitute_null_on_type_error, is anything
// else that is not a MessagePort.
function convertSource(value: unknown): object | null {
  if (value == null) return null;
  if (isMessagePort(value)) return value;
  if (getEventFlags().dontSubstituteNullOnTypeError) {
    throw new TypeErrorCtor(kSourceMismatch);
  }
  return null;
}

// `ports` as JSG converts a kj::Array of MessagePorts: an array, not a proxy
// of one, whose elements are read by index up to the length it has at the
// start, and each checked as it is read. The result is a new internal array.
function convertPorts(value: unknown): object[] {
  if (isProxy(value) || !ArrayIsArray(value)) {
    throw new TypeErrorCtor(kPortsMismatch);
  }
  const list = value as unknown[];
  const length = list.length;
  const ports = internalArray<object>();
  for (let i = 0; i < length; i++) {
    const port = list[i];
    if (!isMessagePort(port)) throw new TypeErrorCtor(portMismatch(i));
    ports[i] = port;
  }
  return ports;
}

// The descriptor of `ports`: an accessor, since the C++ getter returns a new
// array on every read, which a data property defined here cannot. It has no
// setter, so the property is read-only. The getter is taken from an object
// literal, which makes a function that is not a constructor; it returns a
// new empty array for a receiver without ports.
const kPortsAttribute = ObjectGetOwnPropertyDescriptor(
  {
    get ports(): object[] {
      const ports = isObject(this)
        ? (this as Record<symbol, object[] | undefined>)[kPorts]
        : undefined;
      return ports === undefined ? [] : toUserArray(ports);
    },
  },
  'ports'
) as PropertyDescriptor;
ObjectSetPrototypeOf(kPortsAttribute, null);

function defineAttributes(
  event: object,
  data: unknown,
  origin: string | null,
  lastEventId: string,
  source: object | null,
  ports: object[] | undefined
): void {
  if (ports !== undefined && ports.length > 0) {
    (event as Record<symbol, object[]>)[kPorts] = ports;
  }
  ObjectDefineProperty(event, 'ports', kPortsAttribute);
  defineDataProperty(event, 'source', source);
  defineDataProperty(event, 'lastEventId', lastEventId);
  defineDataProperty(event, 'origin', origin);
  defineDataProperty(event, 'data', data);
}

// `new MessageEvent(type, eventInitDict)`, converting its arguments as JSG
// converts the C++ constructor's: the type and Event's members as Event's
// constructor does, then `data`, `origin`, `lastEventId`, `source` and
// `ports`, each read once and converted as it is read. A member that is
// undefined takes its default: null for `data`, and the empty string for
// `origin`, where the runtime's events have a null origin.
const MessageEvent = function MessageEvent(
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
  let data: unknown = null;
  let origin = '';
  let lastEventId = '';
  let source: object | null = null;
  let ports: object[] | undefined;
  if (eventInitDict != null) {
    if (!isObject(eventInitDict)) {
      throw new TypeErrorCtor(kInitMismatch);
    }
    const dict = eventInitDict as MessageEventInitDict;
    flags = convertEventInit(dict);
    const dataValue = dict.data;
    if (dataValue !== undefined) data = dataValue;
    const originValue = dict.origin;
    if (originValue !== undefined) origin = convertUSVString(originValue);
    const lastEventIdValue = dict.lastEventId;
    if (lastEventIdValue !== undefined) {
      lastEventId = `${lastEventIdValue as string}`;
    }
    source = convertSource(dict.source);
    const portsValue = dict.ports;
    if (portsValue !== undefined) ports = convertPorts(portsValue);
  }
  defineAttributes(this, data, origin, lastEventId, source, ports);
  initializeEvent(this, typeString, flags);
} as unknown as {
  new (type: string, init?: object): object;
  prototype: object;
};

// The prototype the function is created with, which has its `constructor`.
// It is captured here because user code can assign `MessageEvent.prototype`,
// but the runtime's events are still MessageEvents.
const kPrototype = MessageEvent.prototype;

// MessageEvent's constructor inherits from Event's, as Web IDL requires,
// where JSG's does not.
setNameAndLength(MessageEvent, 'MessageEvent', 0);
ObjectSetPrototypeOf(MessageEvent, Event);
ObjectSetPrototypeOf(kPrototype, Event.prototype);
markAsRuntimeClass(kPrototype, 'MessageEvent');

// A 'message' event as the runtime fires one: trusted, neither bubbling nor
// cancelable, `data` as it is, no ports, `source` (a MessagePort or null),
// `lastEventId`, and `origin` (a serialized origin, or null).
function createTrustedMessageEvent(
  type: string,
  data: unknown,
  source: object | null,
  lastEventId: string,
  origin: string | null
): object {
  const event = ObjectCreate(kPrototype) as object;
  defineAttributes(event, data, origin, lastEventId, source, undefined);
  eventInternals.initializeTrustedEvent(event, type);
  return event;
}

// Gives the constructor Web IDL's length under
// spec_compliant_property_attributes, takes Symbol.toStringTag off without
// set_tostring_tag, and makes `prototype` read-only under
// immutable_api_prototypes. Reads the flags, so main-post.ts calls it,
// through install.ts.
function applyCompatFlags(): void {
  if (getEventFlags().specCompliantPropertyAttributes) {
    setNameAndLength(MessageEvent, 'MessageEvent', 1);
  }
  removeToStringTagUnlessFlagged(kPrototype);
  makePrototypeReadOnlyIfFlagged(MessageEvent);
}

export type MessageEventExports = {
  MessageEvent: typeof MessageEvent;
  createTrustedMessageEvent: typeof createTrustedMessageEvent;
  applyCompatFlags: typeof applyCompatFlags;
};

module.exports = {
  MessageEvent,
  createTrustedMessageEvent,
  applyCompatFlags,
};
