'use strict';

// Event and CustomEvent, the globals under the TS_EVENT_TARGET autogate in
// place of the C++ classes (api/basics.h, api/events.h). install.ts installs
// them.
//
// They behave as the C++ classes do under every compatibility flag, down to
// JSG's argument conversions, messages and property layout, where that is
// not what the DOM standard says too: timeStamp is always 0, there is no
// initEvent(), stopImmediatePropagation() leaves cancelBubble false and is
// never undone, and target is undefined until the event is dispatched. The
// parity suite, src/tests/events/event/, pins each of these, and its
// AGENTS.md lists what differs.
//
// The constructors are functions, not classes, as JSG's are: they throw
// JSG's error when called without `new`, and their `prototype` is writable
// unless immutable_api_prototypes.
// The prototypes are built with the layout of the flags' defaults, and
// main-post.ts calls applyCompatFlags() for the layout the flags call for
// (install.ts).
//
// An event's state is an EventState under a V8-private property rather than
// private fields, so that C++ can read it, and so that a C++ event, which the
// runtime still makes for FetchEvent and the other classes it has not moved
// here, can be given one. Such an event is adopted the first time anything
// reads its state: nativeOps('events').describeNativeEvent() gives its type
// and flags, and from then on its state lives here, and the C++ event's own
// fields are never read again. install.ts puts Event.prototype on the C++
// events' prototype chains, and the C++ Event registers no members, so an
// adopted event has the members a TypeScript one has.

import type { RuntimeClassHelpers } from '../runtime-class';
import type { SerializationHelpers } from '../serialization';
import type { EventFlags, EventFlagsExports } from './flags';

const {
  DOMException: DOMExceptionCtor,
  ObjectCreate,
  ObjectDefineProperties,
  ObjectDefineProperty,
  ObjectFreeze,
  ObjectGetOwnPropertyDescriptor,
  ObjectSetPrototypeOf,
  ReflectOwnKeys,
  TypeError: TypeErrorCtor,
} = primordials;

const { getPrivateSymbol } = nativeOps('util');
const { describeNativeEvent } = nativeOps('events');

const {
  kIllegalInvocation,
  makePrototypeReadOnlyIfFlagged,
  markAsRuntimeClass,
  removeToStringTagUnlessFlagged,
  setNameAndLength,
} = require('runtime-class') as RuntimeClassHelpers;
const { markUncloneable } = require('serialization') as SerializationHelpers;
const { getEventFlags } = require('events/flags') as EventFlagsExports;

const kEventState = getPrivateSymbol('workerd:eventState');

// EventState.flags. kStopped is the C++ Event's `stopped`, which
// stopImmediatePropagation() sets; kPropagationStopped is its
// `propagationStopped`, which stopPropagation() and cancelBubble set.
const kTrusted = 1 << 0;
const kStopped = 1 << 1;
const kPreventedDefault = 1 << 2;
const kDispatching = 1 << 3;
const kPropagationStopped = 1 << 4;
const kComposed = 1 << 5;
const kBubbles = 1 << 6;
const kCancelable = 1 << 7;
const kInPassiveListener = 1 << 8;
const kCustomEvent = 1 << 9;

// The bits of describeNativeEvent()'s flags, EventTargetBootstrap's
// NativeEventFlag.
const kNativeTrusted = 1 << 0;
const kNativeBubbles = 1 << 1;
const kNativeCancelable = 1 << 2;
const kNativeComposed = 1 << 3;
const kNativeStopped = 1 << 4;
const kNativeCanceled = 1 << 5;
const kNativePropagationStopped = 1 << 6;

// The eventPhase values. An event is only ever at its target.
const NONE = 0;
const CAPTURING_PHASE = 1;
const AT_TARGET = 2;
const BUBBLING_PHASE = 3;

// JSG's messages for a constructor called without `new`, without its first
// argument, the type, and with a second argument, the dictionary of type
// `dictionary`, that is neither an object nor undefined or null.
function callWithoutNew(name: string): string {
  return (
    `Failed to construct '${name}': Please use the 'new' operator, this ` +
    'object constructor cannot be called as a function.'
  );
}

function typeMissing(name: string): string {
  return (
    `Failed to construct '${name}': constructor parameter 1 is not of type ` +
    "'string'."
  );
}

function initMismatch(name: string, dictionary: string): string {
  return (
    `Failed to construct '${name}': constructor parameter 2 is not of type ` +
    `'${dictionary}'.`
  );
}

const kConstructEventTypeMissing = typeMissing('Event');
const kConstructEventInitMismatch = initMismatch('Event', 'Init');
const kConstructCustomEventTypeMissing = typeMissing('CustomEvent');
const kConstructCustomEventInitMismatch = initMismatch(
  'CustomEvent',
  'CustomEventInit'
);

// An event's state. `target` is undefined until the event is first
// dispatched, and then the target it was last dispatched at. `detail` is a
// CustomEvent's (kCustomEvent), undefined when its init had none.
class EventState {
  declare type: string;
  declare flags: number;
  declare target: object | undefined;
  declare detail: unknown;

  constructor(type: string, flags: number) {
    this.type = type;
    this.flags = flags;
    this.target = undefined;
    this.detail = undefined;
  }
}
// A null-prototype record, never reachable by user code.
ObjectSetPrototypeOf(EventState.prototype, null);
delete (EventState.prototype as { constructor?: unknown }).constructor;
ObjectFreeze(EventState.prototype);

function isObject(value: unknown): value is object {
  return (
    (typeof value === 'object' && value !== null) || typeof value === 'function'
  );
}

// The state of `value` if it is an event, adopting a C++ event, else
// undefined.
function tryGetEventState(value: unknown): EventState | undefined {
  if (!isObject(value)) return undefined;
  const state = (value as Record<symbol, EventState | undefined>)[kEventState];
  return state ?? tryAdoptNativeEvent(value);
}

// The state of a member's receiver, which must be an event.
function eventState(self: unknown): EventState {
  const state = tryGetEventState(self);
  if (state === undefined) throw new TypeErrorCtor(kIllegalInvocation);
  return state;
}

// The C++ Event::preventDefault(): no cancelable check, which the
// defaultPrevented and returnValue getters and dispatch's result each make or
// don't, and no effect inside a passive listener.
function preventDefault(state: EventState): void {
  if ((state.flags & kInPassiveListener) === 0) {
    state.flags |= kPreventedDefault;
  }
}

// WebIDL conversion of an EventInit dictionary, as JSG converts the C++
// Event::Init: each member read once, in this order, and converted with
// ToBoolean.
interface EventInitDict {
  bubbles?: unknown;
  cancelable?: unknown;
  composed?: unknown;
}

function convertEventInit(dict: EventInitDict): number {
  let flags = dict.bubbles ? kBubbles : 0;
  if (dict.cancelable) flags |= kCancelable;
  if (dict.composed) flags |= kComposed;
  return flags;
}

// The attributes' getters and setters. Plain functions, as JSG's are: each
// has a `prototype`. Their names and lengths are JSG's, which depend on the
// flags (see applyCompatFlags()).

function getType(this: unknown): string {
  return eventState(this).type;
}

function getEventPhase(this: unknown): number {
  return (eventState(this).flags & kDispatching) === 0 ? NONE : AT_TARGET;
}

function getComposed(this: unknown): boolean {
  return (eventState(this).flags & kComposed) !== 0;
}

function getBubbles(this: unknown): boolean {
  return (eventState(this).flags & kBubbles) !== 0;
}

function getCancelable(this: unknown): boolean {
  return (eventState(this).flags & kCancelable) !== 0;
}

function isDefaultPrevented(state: EventState): boolean {
  const both = kCancelable | kPreventedDefault;
  return (state.flags & both) === both;
}

function getDefaultPrevented(this: unknown): boolean {
  return isDefaultPrevented(eventState(this));
}

function getReturnValue(this: unknown): boolean {
  return !isDefaultPrevented(eventState(this));
}

// Under pedantic_wpt only. Unlike preventDefault(), it checks cancelable.
function setReturnValue(this: unknown, value: unknown): void {
  const state = eventState(this);
  if (!value && (state.flags & kCancelable) !== 0) preventDefault(state);
}

// The C++ getTarget(), behind target, srcElement and currentTarget (but under
// pedantic_wpt). JSG gives each attribute a getter of its own.
function targetOf(self: unknown): object | undefined {
  return eventState(self).target;
}

function getTarget(this: unknown): object | undefined {
  return targetOf(this);
}

function getSrcElement(this: unknown): object | undefined {
  return targetOf(this);
}

function getCurrentTarget(this: unknown): object | undefined {
  return targetOf(this);
}

// The C++ getCurrentTarget(), behind currentTarget under pedantic_wpt, and
// srcElement with instance properties.
function currentTargetOf(self: unknown): object | null {
  const state = eventState(self);
  return (state.flags & kDispatching) === 0 ? null : (state.target as object);
}

function getPedanticCurrentTarget(this: unknown): object | null {
  return currentTargetOf(this);
}

function getInstanceSrcElement(this: unknown): object | null {
  return currentTargetOf(this);
}

function getTimeStamp(this: unknown): number {
  eventState(this);
  return 0;
}

function getIsTrusted(this: unknown): boolean {
  return (eventState(this).flags & kTrusted) !== 0;
}

function getCancelBubble(this: unknown): boolean {
  return (eventState(this).flags & kPropagationStopped) !== 0;
}

function setCancelBubble(this: unknown, value: unknown): void {
  const state = eventState(this);
  if (value) {
    state.flags |= kPropagationStopped;
  } else {
    state.flags &= ~kPropagationStopped;
  }
}

function getDetail(this: unknown): unknown {
  const state = eventState(this);
  if ((state.flags & kCustomEvent) === 0) {
    throw new TypeErrorCtor(kIllegalInvocation);
  }
  return state.detail;
}

// The operations. Concise methods, as JSG's methods are neither constructors
// nor have a `prototype`.
const kEventMethods = {
  stopImmediatePropagation(this: unknown): void {
    eventState(this).flags |= kStopped;
  },
  preventDefault(this: unknown): void {
    preventDefault(eventState(this));
  },
  stopPropagation(this: unknown): void {
    eventState(this).flags |= kPropagationStopped;
  },
  composedPath(this: unknown): object[] {
    const state = eventState(this);
    return (state.flags & kDispatching) === 0 ? [] : [state.target as object];
  },
};

// The descriptor of an own data property of an event with instance
// properties, reused: ObjectDefineProperty() reads it before returning.
const kDataProperty = {
  __proto__: null,
  value: undefined as unknown,
  writable: false,
  enumerable: true,
  configurable: true,
};

function defineDataProperty(event: object, key: string, value: unknown): void {
  kDataProperty.value = value;
  ObjectDefineProperty(event, key, kDataProperty as PropertyDescriptor);
  kDataProperty.value = undefined;
}

function accessor(
  get: (this: unknown) => unknown,
  set?: (this: unknown, value: unknown) => void
): PropertyDescriptor {
  return ObjectFreeze({
    __proto__: null,
    get,
    set,
    enumerable: true,
    configurable: true,
  } as PropertyDescriptor);
}

const kCancelBubbleAccessor = accessor(getCancelBubble, setCancelBubble);
const kSrcElementInstanceAccessor = accessor(getInstanceSrcElement);
const kTargetAccessor = accessor(getTarget);
const kCurrentTargetAccessor = accessor(getCurrentTarget);
const kPedanticCurrentTargetAccessor = accessor(getPedanticCurrentTarget);
const kReturnValueAccessor = accessor(getReturnValue);
const kPedanticReturnValueAccessor = accessor(getReturnValue, setReturnValue);
const kDefaultPreventedAccessor = accessor(getDefaultPrevented);
const kEventPhaseAccessor = accessor(getEventPhase);

// Without workers_api_getters_setters_on_prototype, JSG defines each
// attribute as an own property of every event, in the reverse of the order it
// registers them. JSG's are native data properties, read through the C++
// getter each time. An attribute whose value never changes is an own data
// property here too, and one whose value changes is an own accessor.
function defineInstanceAttributes(
  event: object,
  state: EventState,
  flags: Readonly<EventFlags>
): void {
  const pedantic = flags.pedanticWpt;
  ObjectDefineProperty(event, 'cancelBubble', kCancelBubbleAccessor);
  defineDataProperty(event, 'isTrusted', (state.flags & kTrusted) !== 0);
  defineDataProperty(event, 'timeStamp', 0);
  ObjectDefineProperty(event, 'srcElement', kSrcElementInstanceAccessor);
  ObjectDefineProperty(event, 'target', kTargetAccessor);
  ObjectDefineProperty(
    event,
    'currentTarget',
    pedantic ? kPedanticCurrentTargetAccessor : kCurrentTargetAccessor
  );
  ObjectDefineProperty(
    event,
    'returnValue',
    pedantic ? kPedanticReturnValueAccessor : kReturnValueAccessor
  );
  ObjectDefineProperty(event, 'defaultPrevented', kDefaultPreventedAccessor);
  defineDataProperty(event, 'cancelable', (state.flags & kCancelable) !== 0);
  defineDataProperty(event, 'bubbles', (state.flags & kBubbles) !== 0);
  defineDataProperty(event, 'composed', (state.flags & kComposed) !== 0);
  ObjectDefineProperty(event, 'eventPhase', kEventPhaseAccessor);
  defineDataProperty(event, 'type', state.type);
}

// Gives `event` its state and the own properties the flags call for, and
// returns the state.
function attachState(event: object, type: string, flags: number): EventState {
  const state = new EventState(type, flags);
  (event as Record<symbol, unknown>)[kEventState] = state;
  const eventFlags = getEventFlags();
  if (!eventFlags.gettersOnPrototype) {
    defineInstanceAttributes(event, state, eventFlags);
  } else if (eventFlags.pedanticWpt) {
    // JSG_READONLY_INSTANCE_PROPERTY: an own data property.
    defineDataProperty(event, 'isTrusted', (flags & kTrusted) !== 0);
  }
  return state;
}

// The constructors' part: the state, and the mark of an event that cannot be
// serialized. A C++ event is not serializable either, being a wrapper.
function initializeEvent(
  event: object,
  type: string,
  flags: number
): EventState {
  const state = attachState(event, type, flags);
  markUncloneable(event);
  return state;
}

// Gives a C++ event its state, if `value` is one, with the own properties the
// flags call for, as a TypeScript event has. Until then, under
// workers_api_getters_setters_on_instance, it lacks those properties: the
// runtime adopts an event it fires before any listener sees it. User code
// cannot construct one: the C++ classes left (ExtendableEvent and the
// classes that extend it) have no constructor it can call.
function tryAdoptNativeEvent(value: object): EventState | undefined {
  const description = describeNativeEvent(value);
  if (description === undefined) return undefined;
  const native = description[1];
  let flags = 0;
  if ((native & kNativeTrusted) !== 0) flags |= kTrusted;
  if ((native & kNativeBubbles) !== 0) flags |= kBubbles;
  if ((native & kNativeCancelable) !== 0) flags |= kCancelable;
  if ((native & kNativeComposed) !== 0) flags |= kComposed;
  if ((native & kNativeStopped) !== 0) flags |= kStopped;
  if ((native & kNativeCanceled) !== 0) flags |= kPreventedDefault;
  if ((native & kNativePropagationStopped) !== 0) flags |= kPropagationStopped;
  return attachState(value, description[0], flags);
}

interface EventConstructor {
  new (type: string, eventInitDict?: EventInitDict): object;
  readonly prototype: object;
}

// `new Event(type, eventInitDict)`, converting its arguments as JSG converts
// the C++ constructor's: a missing type is an error, but an undefined one
// becomes "undefined"; an undefined or null dictionary is an empty one, and
// any other object, a function included, is read as one.
const Event = function Event(
  this: object,
  type: unknown,
  eventInitDict: unknown
): void {
  if (new.target === undefined) {
    throw new TypeErrorCtor(callWithoutNew('Event'));
  }
  if (arguments.length < 1) {
    throw new TypeErrorCtor(kConstructEventTypeMissing);
  }
  const typeString = `${type as string}`;
  let flags = 0;
  if (eventInitDict != null) {
    if (!isObject(eventInitDict)) {
      throw new TypeErrorCtor(kConstructEventInitMismatch);
    }
    flags = convertEventInit(eventInitDict);
  }
  initializeEvent(this, typeString, flags);
} as unknown as EventConstructor;

interface CustomEventInitDict extends EventInitDict {
  detail?: unknown;
}

// `new CustomEvent(type, eventInitDict)`, converting as Event does and then
// reading `detail`, last.
const CustomEvent = function CustomEvent(
  this: object,
  type: unknown,
  eventInitDict: unknown
): void {
  if (new.target === undefined) {
    throw new TypeErrorCtor(callWithoutNew('CustomEvent'));
  }
  if (arguments.length < 1) {
    throw new TypeErrorCtor(kConstructCustomEventTypeMissing);
  }
  const typeString = `${type as string}`;
  let flags = kCustomEvent;
  let detail: unknown;
  if (eventInitDict != null) {
    if (!isObject(eventInitDict)) {
      throw new TypeErrorCtor(kConstructCustomEventInitMismatch);
    }
    flags |= convertEventInit(eventInitDict);
    detail = (eventInitDict as CustomEventInitDict).detail;
  }
  initializeEvent(this, typeString, flags).detail = detail;
} as unknown as EventConstructor;

// CustomEvent's constructor inherits from Event's, as Web IDL requires, where
// JSG's does not: so CustomEvent has Event's constants.
ObjectSetPrototypeOf(CustomEvent, Event);
ObjectSetPrototypeOf(CustomEvent.prototype, Event.prototype);

function method(fn: unknown): PropertyDescriptor {
  return {
    __proto__: null,
    value: fn,
    writable: true,
    enumerable: true,
    configurable: true,
  } as PropertyDescriptor;
}

function constant(value: number): PropertyDescriptor {
  return {
    __proto__: null,
    value,
    writable: false,
    enumerable: true,
    configurable: true,
  } as PropertyDescriptor;
}

// An accessor of the prototype, whose functions have JSG's names and lengths
// without spec_compliant_property_attributes: an empty name, and no length.
function prototypeAccessor(
  get: (this: unknown) => unknown,
  set?: (this: unknown, value: unknown) => void
): PropertyDescriptor {
  setNameAndLength(get, '', 0);
  if (set !== undefined) setNameAndLength(set, '', 0);
  return {
    __proto__: null,
    get,
    set,
    enumerable: true,
    configurable: true,
  } as PropertyDescriptor;
}

// Event's attributes, as JSG_RESOURCE_TYPE(Event) registers them on the
// prototype under workers_api_getters_setters_on_prototype, in its order.
// pedantic_wpt makes isTrusted an instance property, adds returnValue's
// setter and changes currentTarget's getter (applyCompatFlags()).
const kAttributes = {
  __proto__: null,
  type: prototypeAccessor(getType),
  eventPhase: prototypeAccessor(getEventPhase),
  composed: prototypeAccessor(getComposed),
  bubbles: prototypeAccessor(getBubbles),
  cancelable: prototypeAccessor(getCancelable),
  defaultPrevented: prototypeAccessor(getDefaultPrevented),
  returnValue: prototypeAccessor(getReturnValue),
  currentTarget: prototypeAccessor(getCurrentTarget),
  target: prototypeAccessor(getTarget),
  srcElement: prototypeAccessor(getSrcElement),
  timeStamp: prototypeAccessor(getTimeStamp),
  isTrusted: prototypeAccessor(getIsTrusted),
  cancelBubble: prototypeAccessor(getCancelBubble, setCancelBubble),
} as unknown as PropertyDescriptorMap;

// JSG_STATIC_CONSTANT defines each constant on the constructor and the
// prototype.
const kConstants = {
  __proto__: null,
  NONE: constant(NONE),
  CAPTURING_PHASE: constant(CAPTURING_PHASE),
  AT_TARGET: constant(AT_TARGET),
  BUBBLING_PHASE: constant(BUBBLING_PHASE),
} as unknown as PropertyDescriptorMap;

function defineConstructorProperty(proto: object, ctor: unknown): void {
  ObjectDefineProperty(proto, 'constructor', {
    __proto__: null,
    value: ctor,
    writable: true,
    enumerable: false,
    configurable: true,
  } as PropertyDescriptor);
}

// Builds the prototypes as JSG_RESOURCE_TYPE(Event) and
// JSG_RESOURCE_TYPE(CustomEvent) build them under the flags' defaults, with
// their members in JSG's order: the members, the constructor, and the marks of
// a resource type. A function's prototype starts with its constructor, which
// is moved after the members.
setNameAndLength(Event, 'Event', 0);
setNameAndLength(CustomEvent, 'CustomEvent', 0);
delete (Event.prototype as { constructor?: unknown }).constructor;
ObjectDefineProperties(Event.prototype, kAttributes);
ObjectDefineProperties(Event.prototype, {
  __proto__: null,
  stopImmediatePropagation: method(kEventMethods.stopImmediatePropagation),
  preventDefault: method(kEventMethods.preventDefault),
  stopPropagation: method(kEventMethods.stopPropagation),
  composedPath: method(kEventMethods.composedPath),
} as unknown as PropertyDescriptorMap);
ObjectDefineProperties(Event.prototype, kConstants);
ObjectDefineProperties(Event, kConstants);
defineConstructorProperty(Event.prototype, Event);
markAsRuntimeClass(Event.prototype, 'Event');

delete (CustomEvent.prototype as { constructor?: unknown }).constructor;
ObjectDefineProperties(CustomEvent.prototype, {
  __proto__: null,
  detail: prototypeAccessor(getDetail),
} as unknown as PropertyDescriptorMap);
defineConstructorProperty(CustomEvent.prototype, CustomEvent);
markAsRuntimeClass(CustomEvent.prototype, 'CustomEvent');

// Names an attribute's accessor functions as Web IDL does, for
// spec_compliant_property_attributes.
function nameAccessor(proto: object, name: string): void {
  const descriptor = ObjectGetOwnPropertyDescriptor(proto, name);
  if (descriptor === undefined) return;
  if (descriptor.get !== undefined) {
    setNameAndLength(descriptor.get, `get ${name}`, 0);
  }
  if (descriptor.set !== undefined) {
    setNameAndLength(descriptor.set, `set ${name}`, 1);
  }
}

// Changes the prototypes, in place, to what JSG builds under the flags, takes
// Symbol.toStringTag off without set_tostring_tag, and makes `prototype`
// read-only under immutable_api_prototypes. Changing a property
// in place keeps its position. Reads the flags, so main-post.ts calls it.
function applyCompatFlags(): void {
  const flags = getEventFlags();
  const proto = Event.prototype as Record<string, unknown>;
  if (!flags.gettersOnPrototype) {
    // Each event has the attributes as own properties instead.
    const names = ReflectOwnKeys(kAttributes);
    for (let i = 0; i < names.length; i++) {
      delete proto[names[i] as string];
    }
  } else if (flags.pedanticWpt) {
    delete proto.isTrusted;
    setNameAndLength(getPedanticCurrentTarget, '', 0);
    setNameAndLength(setReturnValue, '', 0);
    ObjectDefineProperty(proto, 'currentTarget', {
      __proto__: null,
      get: getPedanticCurrentTarget,
    } as PropertyDescriptor);
    ObjectDefineProperty(proto, 'returnValue', {
      __proto__: null,
      set: setReturnValue,
    } as PropertyDescriptor);
  }
  if (flags.specCompliantPropertyAttributes) {
    const names = ReflectOwnKeys(kAttributes);
    for (let i = 0; i < names.length; i++) {
      nameAccessor(proto, names[i] as string);
    }
    nameAccessor(CustomEvent.prototype, 'detail');
    const constantNames = ReflectOwnKeys(kConstants);
    for (let i = 0; i < constantNames.length; i++) {
      const descriptor = {
        __proto__: null,
        configurable: false,
      } as PropertyDescriptor;
      ObjectDefineProperty(proto, constantNames[i] as string, descriptor);
      ObjectDefineProperty(Event, constantNames[i] as string, descriptor);
    }
    setNameAndLength(Event, 'Event', 1);
    setNameAndLength(CustomEvent, 'CustomEvent', 1);
  }
  removeToStringTagUnlessFlagged(Event.prototype);
  removeToStringTagUnlessFlagged(CustomEvent.prototype);
  makePrototypeReadOnlyIfFlagged(Event);
  makePrototypeReadOnlyIfFlagged(CustomEvent);
}

// The dispatch steps EventTarget performs on an event (event-target.ts),
// which reach its state directly.
function beginDispatch(state: EventState, target: object): void {
  if ((state.flags & kDispatching) !== 0) {
    throw new DOMExceptionCtor(
      'The event is already being dispatched.',
      'InvalidStateError'
    );
  }
  state.flags |= kDispatching;
  state.target = target;
}

function endDispatch(state: EventState): void {
  state.flags &= ~kDispatching;
}

function clearPreventDefault(state: EventState): void {
  state.flags &= ~kPreventedDefault;
}

function isPreventDefault(state: EventState): boolean {
  return (state.flags & kPreventedDefault) !== 0;
}

function isStopped(state: EventState): boolean {
  return (state.flags & kStopped) !== 0;
}

function setInPassiveListener(state: EventState, value: boolean): void {
  if (value) {
    state.flags |= kInPassiveListener;
  } else {
    state.flags &= ~kInPassiveListener;
  }
}

// What the runtime does to an event (cpp_exports.ts).

// Makes `event`, an object inheriting from Event.prototype, a trusted event
// of `type`, as the runtime fires one: it neither bubbles nor is cancelable.
// For the classes that extend Event (open-event.ts, ...).
function initializeTrustedEvent(event: object, type: string): EventState {
  return initializeEvent(event, type, kTrusted);
}

// Event.prototype as this module made it, captured as the module loads: user
// code can assign `Event.prototype`, but the runtime's events are still
// Events.
const kEventPrototype = Event.prototype as object;

function createTrustedEvent(type: string): object {
  const event = ObjectCreate(kEventPrototype) as object;
  initializeTrustedEvent(event, type);
  return event;
}

// Cancels the event even inside a passive listener, as the C++
// Event::forcePreventDefault() does, for FetchEvent.respondWith().
function forcePreventDefault(state: EventState): void {
  state.flags |= kPreventedDefault;
}

function stopImmediatePropagation(state: EventState): void {
  state.flags |= kStopped;
}

// What the classes that extend Event (close-event.ts, ...) share with
// Event's code. A constructor converts its arguments in JSG's order, the type
// first and then the dictionary's members, defines the class's own
// properties, and only then calls initializeEvent(): JSG defines a C++
// subclass's instance properties before Event's. A class whose attributes
// are accessors of its prototype builds them as Event's are built.
const subclassInternals = ObjectFreeze({
  __proto__: null,
  callWithoutNew,
  typeMissing,
  initMismatch,
  convertEventInit,
  defineDataProperty,
  initializeEvent,
  prototypeAccessor,
  defineConstructorProperty,
  nameAccessor,
});

const eventInternals = ObjectFreeze({
  __proto__: null,
  tryGetEventState,
  beginDispatch,
  endDispatch,
  clearPreventDefault,
  preventDefault,
  isPreventDefault,
  isStopped,
  setInPassiveListener,
  initializeTrustedEvent,
  createTrustedEvent,
  forcePreventDefault,
  stopImmediatePropagation,
});

export type { EventState };

export type EventInternals = typeof eventInternals;

export type EventSubclassInternals = typeof subclassInternals;

export type { EventInitDict };

export type EventExports = {
  Event: EventConstructor;
  CustomEvent: EventConstructor;
  eventInternals: EventInternals;
  subclassInternals: EventSubclassInternals;
  applyCompatFlags: () => void;
};

module.exports = {
  Event,
  CustomEvent,
  // For event-target.ts, cpp_exports.ts and the classes that extend Event;
  // never re-exported to users.
  eventInternals,
  subclassInternals,
  applyCompatFlags,
};
