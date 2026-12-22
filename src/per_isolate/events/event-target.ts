'use strict';

// EventTarget, the global under the TS_EVENT_TARGET autogate in place of the
// C++ class (api/basics.h). install.ts installs it.
//
// It behaves as the C++ class does under every compatibility flag, down to
// JSG's argument conversions and messages, and its dispatch is the C++
// dispatchEventImpl(): the capture listeners, then a callable `on<type>`
// property, read with a full [[Get]] unless on<type> is a managed attribute
// (below), then the other listeners, all gathered before any runs; a listener
// removed by an earlier one is skipped, unless an equal one was added again;
// returning true from a listener cancels the event; the canceled flag is
// cleared as dispatch starts, and dispatch's result ignores cancelable. Where
// user code can see that it differs from the C++ class, the parity suite's
// ledger (src/tests/events/event-target/AGENTS.md) says so. It also forgets a
// type once its last listener is removed, where C++ keeps the type's empty
// entry for as long as the target lives.
//
// Besides the objects it constructs, it serves the runtime's own targets,
// whose state it keeps the same way. install.ts puts this class's prototype
// on their prototype chains, and the C++ EventTarget registers no members.
//
// - The global scope, a C++ object. `this` undefined, null or the global
//   stands for it, as JSG takes the receiver of an operation of the global's,
//   and its state lives in this module, which a startup snapshot carries
//   with the listeners.
// - The runtime's other C++ targets (WebSocket, a C++ AbortSignal,
//   Performance), adopted the first time anything touches one:
//   nativeOps('events').describeNativeTarget() recognizes it, and its state
//   goes on the wrapper.
// - A TypeScript AbortSignal (abort/abort-signal.ts), which C++ can make
//   without running JavaScript, so it gets its state the first time anything
//   touches it, too.
//
// The runtime reaches them through eventTargetInternals, which cpp_exports.ts
// gives C++, and so do the bootstrap's own subclasses, through
// event-target-internals.ts. Those need two things the public surface lacks.
// A managed on<type> attribute, HTML's "event handler", holds a listener of
// its own in the list while it holds an object, which calls the attribute's
// value if that is callable; dispatch then no longer reads on<type> as a
// plain property. And a target can hear of a type's listener count changing:
// an adopted C++ target for the types it observes, and any target through a
// hook.
//
// The constructor is a function, not a class, as JSG's is (see event.ts).
// A target's state is a TargetState under a V8-private property.

import type { AbortInternalsExports } from '../abort/abort-internals';
import type { InternalArrayHelpers } from '../internal-array';
import type { RuntimeClassHelpers } from '../runtime-class';
import type { SerializationHelpers } from '../serialization';
import type { EventExports, EventState } from './event';
import type { EventFlagsExports } from './flags';

const {
  ArrayPrototypeIncludes,
  FunctionPrototypeCall,
  ObjectDefineProperties,
  ObjectDefineProperty,
  ObjectFreeze,
  ObjectSetPrototypeOf,
  ReflectOwnKeys,
  SafeMap,
  TypeError: TypeErrorCtor,
  WeakRef: WeakRefCtor,
  WeakRefPrototypeDeref,
} = primordials;

const { getPrivateSymbol } = nativeOps('util');
const { isPromise } = nativeOps('types');
const {
  describeNativeTarget,
  nativeListenerCountChanged,
  rejectionListenerCountChanged,
  reportListenerError,
} = nativeOps('events');
const { logWarning } = nativeOps('warnings');

const {
  kIllegalInvocation,
  makePrototypeReadOnlyIfFlagged,
  markAsRuntimeClass,
  removeToStringTagUnlessFlagged,
  setNameAndLength,
} = require('runtime-class') as RuntimeClassHelpers;
const { markUncloneable } = require('serialization') as SerializationHelpers;
const { internalArray } = require('internal-array') as InternalArrayHelpers;
const { getEventFlags } = require('events/flags') as EventFlagsExports;
const { addAbortAlgorithm, getAborted, signalInternals } =
  require('abort/abort-internals') as AbortInternalsExports;
const { isSignal, abortListenerCountChanged } = signalInternals;
const {
  tryGetEventState,
  beginDispatch,
  endDispatch,
  clearPreventDefault,
  preventDefault,
  isPreventDefault,
  isStopped,
  setInPassiveListener,
} = (require('events/event') as EventExports).eventInternals;

const kTargetState = getPrivateSymbol('workerd:eventTargetState');

// The global proxy: the global scope as a target, and the receiver JSG calls
// a function it was given with, but under set_event_target_this.
const kGlobal = globalThis;

const kAddTypeMissing =
  "Failed to execute 'addEventListener' on 'EventTarget': parameter 1 is " +
  "not of type 'string'.";
const kAddHandlerMismatch =
  "Failed to execute 'addEventListener' on 'EventTarget': parameter 2 is " +
  "not of type 'function or HandlerObject'.";
const kHandleEventMismatch =
  "Incorrect type for the 'handleEvent' field on 'HandlerObject': the " +
  "provided value is not of type 'function'.";
const kSignalMismatch =
  "Incorrect type for the 'signal' field on 'AddEventListenerOptions': the " +
  "provided value is not of type 'AbortSignal'.";
const kRemoveTypeMissing =
  "Failed to execute 'removeEventListener' on 'EventTarget': parameter 1 " +
  "is not of type 'string'.";
const kRemoveHandlerMismatch =
  "Failed to execute 'removeEventListener' on 'EventTarget': parameter 2 " +
  "is not of type 'Object'.";
const kDispatchEventMismatch =
  "Failed to execute 'dispatchEvent' on 'EventTarget': parameter 1 is not " +
  "of type 'Event'.";
const kConstructWithoutNew =
  "Failed to construct 'EventTarget': Please use the 'new' operator, this " +
  'object constructor cannot be called as a function.';
const kReturnedPromise =
  'An event handler returned a promise that will be ignored. Event ' +
  'handlers should not have a return value and should not be async ' +
  'functions.';

function returnedValue(type: string): string {
  return (
    `An event handler returned a value of type "${type}" that will be ` +
    'ignored. Event handlers should not have a return value.'
  );
}

// The event types a module-syntax Worker receives as exported handlers. Once
// the runtime calls enableWarningOnSpecialEvents(), a listener for one on
// the global is warned of.
const kSpecialEventTypes: readonly string[] = ObjectFreeze([
  'fetch',
  'scheduled',
  'tail',
  'trace',
  'alarm',
]);

function specialEventWarning(type: string): string {
  return (
    `When using module syntax, the '${type}' event handler should be ` +
    'declared as an exported function on the root module as opposed to ' +
    'using the global addEventListener().'
  );
}

// A managed on<type> attribute. `value` is the object last assigned, or
// undefined once cleared, and `receiver` what a callable value is called
// with. While the attribute holds an object, `listener` is its listener,
// which keeps its place in the list across reassignment.
class AttributeRecord {
  declare value: object | undefined;
  declare receiver: unknown;
  declare listener: ListenerRecord | undefined;

  constructor() {
    this.value = undefined;
    this.receiver = undefined;
    this.listener = undefined;
  }
}

// A registered listener, and an entry of a dispatch's list of callbacks.
// `identity` is the object addEventListener() was given, and with `capture`
// the listener's key; `callback` and `receiver` are what its registration
// made of it, which a dispatch calls. A managed attribute's listener calls the
// attribute's value instead, and its identity is its own record, which no user
// code can name and each activation makes anew. A dispatch's callback for the on<type>
// property has no identity. While the listener is registered, `registered`
// is true and `prev` and `next` link it into its type's list.
class ListenerRecord {
  declare identity: object | undefined;
  declare callback: unknown;
  declare receiver: unknown;
  declare capture: boolean;
  declare passive: boolean;
  declare once: boolean;
  declare attribute: AttributeRecord | undefined;
  // The registration of the `signal` option's abort algorithm.
  declare abortHandle: AbortAlgorithmHandle | undefined;
  declare registered: boolean;
  declare prev: ListenerRecord | undefined;
  declare next: ListenerRecord | undefined;

  constructor(
    identity: object | undefined,
    callback: unknown,
    receiver: unknown,
    capture: boolean,
    passive: boolean,
    once: boolean
  ) {
    this.identity = identity;
    this.callback = callback;
    this.receiver = receiver;
    this.capture = capture;
    this.passive = passive;
    this.once = once;
    this.attribute = undefined;
    this.abortHandle = undefined;
    this.registered = false;
    this.prev = undefined;
    this.next = undefined;
  }
}

// The length past which a type's list indexes its listeners. Up to it,
// finding a listener walks the list, which costs less than making the index
// and keeping it up to date.
const kMaxUnindexedListeners = 16;

// A type's listeners, in registration order, a managed attribute's listener
// among them, linked from `head` to `tail`. Once a lookup finds more than
// kMaxUnindexedListeners of them, `captureIndex` and `bubbleIndex` map each
// listener's identity to the listener, by `capture`, so that finding one by
// its key no longer walks the list.
class ListenerList {
  declare head: ListenerRecord | undefined;
  declare tail: ListenerRecord | undefined;
  declare count: number;
  declare captureIndex: Map<object, ListenerRecord> | undefined;
  declare bubbleIndex: Map<object, ListenerRecord> | undefined;

  constructor() {
    this.head = undefined;
    this.tail = undefined;
    this.count = 0;
    this.captureIndex = undefined;
    this.bubbleIndex = undefined;
  }
}

type CountHook = (type: string, count: number) => void;

// A target's state: its listeners by type, each list in registration order,
// a managed attribute's listener among them; its managed attributes by type;
// the hooks that hear of a type's listener count changing; for an adopted C++
// target that observes some types' counts, the target and those types; for a
// TypeScript AbortSignal, the signal, which hears of its 'abort' listener
// count; whether it has yet to warn of a listener's return value, which it
// does once; and whether it warns of a listener for a special event type (the
// global scope only).
class TargetState {
  declare listeners: Map<string, ListenerList> | undefined;
  declare attributes: Map<string, AttributeRecord> | undefined;
  declare countHooks: Map<string, CountHook> | undefined;
  declare nativeTarget: object | undefined;
  declare observedTypes: readonly string[] | undefined;
  declare abortSignal: object | undefined;
  declare warnOnHandlerReturn: boolean;
  declare warnOnSpecialEvents: boolean;

  constructor() {
    this.listeners = undefined;
    this.attributes = undefined;
    this.countHooks = undefined;
    this.nativeTarget = undefined;
    this.observedTypes = undefined;
    this.abortSignal = undefined;
    this.warnOnHandlerReturn = true;
    this.warnOnSpecialEvents = false;
  }
}

// Makes a record class's instances null-prototype records, never reachable
// by user code.
function nullPrototypeRecord(recordClass: { prototype: object }): void {
  const prototype = recordClass.prototype as { constructor?: unknown };
  ObjectSetPrototypeOf(prototype, null);
  delete prototype.constructor;
  ObjectFreeze(prototype);
}
nullPrototypeRecord(AttributeRecord);
nullPrototypeRecord(ListenerRecord);
nullPrototypeRecord(ListenerList);
nullPrototypeRecord(TargetState);

function isObject(value: unknown): value is object {
  return (
    (typeof value === 'object' && value !== null) || typeof value === 'function'
  );
}

// The global scope's state, made when first needed.
let globalState: TargetState | undefined;

function getGlobalState(): TargetState {
  if (globalState === undefined) globalState = new TargetState();
  return globalState;
}

// Whether `self` stands for the global scope.
function isGlobalReceiver(self: unknown): boolean {
  return self == null || self === kGlobal;
}

// The target `self` stands for: the global for undefined and null.
function targetOf(self: unknown): object {
  return isGlobalReceiver(self) ? kGlobal : (self as object);
}

// Gives a C++ target its state, if `self` is one.
function tryAdoptNativeTarget(self: object): TargetState | undefined {
  const observedTypes = describeNativeTarget(self);
  if (observedTypes === undefined) return undefined;
  const state = new TargetState();
  if (observedTypes.length > 0) {
    state.nativeTarget = self;
    state.observedTypes = observedTypes;
  }
  (self as Record<symbol, unknown>)[kTargetState] = state;
  return state;
}

// Gives a TypeScript AbortSignal its state, if `self` is one.
function tryAdoptSignal(self: object): TargetState | undefined {
  if (!isSignal(self)) return undefined;
  const state = new TargetState();
  state.abortSignal = self;
  (self as Record<symbol, unknown>)[kTargetState] = state;
  return state;
}

// The state of the target `self` stands for, adopting a C++ target or a
// TypeScript AbortSignal. Throws Illegal invocation if it stands for none.
function targetState(self: unknown): TargetState {
  if (isGlobalReceiver(self)) return getGlobalState();
  if (isObject(self)) {
    const state =
      (self as Record<symbol, TargetState | undefined>)[kTargetState] ??
      tryAdoptSignal(self) ??
      tryAdoptNativeTarget(self);
    if (state !== undefined) return state;
  }
  throw new TypeErrorCtor(kIllegalInvocation);
}

// Tells whoever asked that there are now `count` listeners of `type`: the
// C++ target, if it observes the type, or the AbortSignal, of 'abort', or the
// C++ global scope, of the promise rejection events, and then the type's hook.
function listenerCountChanged(
  state: TargetState,
  type: string,
  count: number
): void {
  const nativeTarget = state.nativeTarget;
  if (
    nativeTarget !== undefined &&
    ArrayPrototypeIncludes(state.observedTypes as string[], type)
  ) {
    nativeListenerCountChanged(nativeTarget, type, count);
  }
  const abortSignal = state.abortSignal;
  if (abortSignal !== undefined && type === 'abort') {
    abortListenerCountChanged(abortSignal, count);
  }
  if (
    state === globalState &&
    (type === 'unhandledrejection' || type === 'rejectionhandled')
  ) {
    rejectionListenerCountChanged(
      (state.listeners?.get('unhandledrejection')?.count ?? 0) +
        (state.listeners?.get('rejectionhandled')?.count ?? 0)
    );
  }
  const hook = state.countHooks?.get(type);
  if (hook !== undefined) FunctionPrototypeCall(hook, undefined, type, count);
}

// The listener with this key, if there is one.
function findListener(
  list: ListenerList,
  identity: object,
  capture: boolean
): ListenerRecord | undefined {
  if (list.captureIndex === undefined) {
    if (list.count <= kMaxUnindexedListeners) {
      for (let record = list.head; record !== undefined; record = record.next) {
        if (record.identity === identity && record.capture === capture) {
          return record;
        }
      }
      return undefined;
    }
    indexListeners(list);
  }
  const index = capture ? list.captureIndex : list.bubbleIndex;
  return (index as Map<object, ListenerRecord>).get(identity);
}

function indexListeners(list: ListenerList): void {
  const captureIndex = new SafeMap() as Map<object, ListenerRecord>;
  const bubbleIndex = new SafeMap() as Map<object, ListenerRecord>;
  for (let record = list.head; record !== undefined; record = record.next) {
    const index = record.capture ? captureIndex : bubbleIndex;
    index.set(record.identity as object, record);
  }
  list.captureIndex = captureIndex;
  list.bubbleIndex = bubbleIndex;
}

// Adds a listener at the end of its type's list. No listener has its key.
function appendListener(
  state: TargetState,
  type: string,
  record: ListenerRecord
): void {
  let listeners = state.listeners;
  if (listeners === undefined) {
    listeners = new SafeMap() as Map<string, ListenerList>;
    state.listeners = listeners;
  }
  let list = listeners.get(type);
  if (list === undefined) {
    list = new ListenerList();
    listeners.set(type, list);
  }
  const tail = list.tail;
  record.prev = tail;
  if (tail === undefined) {
    list.head = record;
  } else {
    tail.next = record;
  }
  list.tail = record;
  list.count++;
  record.registered = true;
  const index = record.capture ? list.captureIndex : list.bubbleIndex;
  if (index !== undefined) index.set(record.identity as object, record);
  listenerCountChanged(state, type, list.count);
}

function unlinkListener(list: ListenerList, record: ListenerRecord): void {
  const prev = record.prev;
  const next = record.next;
  if (prev === undefined) {
    list.head = next;
  } else {
    prev.next = next;
  }
  if (next === undefined) {
    list.tail = prev;
  } else {
    next.prev = prev;
  }
  record.registered = false;
  record.prev = undefined;
  record.next = undefined;
  list.count--;
  const index = record.capture ? list.captureIndex : list.bubbleIndex;
  if (index !== undefined) index.delete(record.identity as object);
}

// Removes the listener with this key, if there is one, and forgets the type
// once it has no listeners left.
function removeListener(
  state: TargetState,
  type: string,
  identity: object,
  capture: boolean
): void {
  const listeners = state.listeners;
  if (listeners === undefined) return;
  const list = listeners.get(type);
  if (list === undefined) return;
  const record = findListener(list, identity, capture);
  if (record === undefined) return;
  unlinkListener(list, record);
  if (list.count === 0) listeners.delete(type);
  const handle = record.abortHandle;
  if (handle !== undefined) {
    record.abortHandle = undefined;
    handle.remove();
  }
  listenerCountChanged(state, type, list.count);
}

// Removes every listener, for teardown, telling no one. Managed attributes
// keep their values but lose their listeners, so the next assignment puts
// one at the end of the list.
function removeAllListeners(state: TargetState): void {
  const listeners = state.listeners;
  state.listeners = undefined;
  if (listeners !== undefined) {
    for (const list of listeners.values()) {
      for (let record = list.head; record !== undefined; record = record.next) {
        record.registered = false;
        const handle = record.abortHandle;
        if (handle !== undefined) handle.remove();
      }
    }
  }
  const attributes = state.attributes;
  if (attributes !== undefined) {
    for (const attribute of attributes.values()) attribute.listener = undefined;
  }
}

// The value of the managed attribute on<type>, or null if it holds none.
function getEventHandlerAttribute(state: TargetState, type: string): unknown {
  return state.attributes?.get(type)?.value ?? null;
}

// HTML's event handler IDL attribute on<type>, as the C++
// setEventHandlerAttribute() implements it. An object, callable or not,
// becomes the value, which the attribute's listener calls with `receiver` if
// it is callable; the listener is added unless the attribute has one. Any
// other value clears the attribute and removes its listener. on<type> is
// managed once an object has been assigned.
function setEventHandlerAttribute(
  state: TargetState,
  type: string,
  value: unknown,
  receiver: unknown
): void {
  let attributes = state.attributes;
  if (isObject(value)) {
    if (attributes === undefined) {
      attributes = new SafeMap() as Map<string, AttributeRecord>;
      state.attributes = attributes;
    }
    let attribute = attributes.get(type);
    if (attribute === undefined) {
      attribute = new AttributeRecord();
      attributes.set(type, attribute);
    }
    attribute.value = value;
    attribute.receiver = receiver;
    if (attribute.listener === undefined) {
      const listener = new ListenerRecord(
        undefined,
        undefined,
        undefined,
        false,
        false,
        false
      );
      // Not the attribute, which outlives clearing it: a dispatch under way
      // must not take a later activation's listener for this one.
      listener.identity = listener;
      listener.attribute = attribute;
      attribute.listener = listener;
      appendListener(state, type, listener);
    }
    return;
  }
  const attribute = attributes?.get(type);
  if (attribute === undefined) return;
  attribute.value = undefined;
  attribute.receiver = undefined;
  const listener = attribute.listener;
  if (listener !== undefined) {
    attribute.listener = undefined;
    removeListener(state, type, listener, false);
  }
}

// The `signal` option's abort algorithm, which removes the listener. It
// lives on the signal, so it holds the target's state weakly, as the C++
// algorithm holds the target: a long-lived signal must not keep every target
// it was given alive. A target that is gone has nothing to remove, and its
// listeners' handles go with it, which unregisters their algorithms.
function newAbortAlgorithm(
  state: TargetState,
  type: string,
  identity: object,
  capture: boolean
): () => void {
  const stateRef = new WeakRefCtor(state);
  return () => {
    const live = WeakRefPrototypeDeref(stateRef) as TargetState | undefined;
    if (live !== undefined) removeListener(live, type, identity, capture);
  };
}

interface AddEventListenerOptionsDict {
  capture?: unknown;
  passive?: unknown;
  once?: unknown;
  signal?: unknown;
}

// Calls one callback of a dispatch. Returning true cancels the event, and the
// first return value that is neither a boolean nor undefined is warned of. A
// managed attribute's listener calls the attribute's value if it is callable,
// and is otherwise skipped.
//
// TODO(later): The stack of an error made in a listener shows this module's
// frames, and cpp_exports.ts's, below the listener's, where the C++ dispatch
// adds none (event-target ledger row 3 in src/tests/events/event-target), as
// stacks show the other bootstrap modules' frames. Revisit hiding the
// bootstrap's frames from stacks.
function invokeListener(
  state: TargetState,
  eventState: EventState,
  event: object,
  record: ListenerRecord
): void {
  let callback = record.callback;
  let receiver = record.receiver;
  const attribute = record.attribute;
  if (attribute !== undefined) {
    callback = attribute.value;
    receiver = attribute.receiver;
    if (typeof callback !== 'function') return;
  }
  if (record.passive) setInPassiveListener(eventState, true);
  let result: unknown;
  try {
    result = FunctionPrototypeCall(
      callback as (event: object) => unknown,
      receiver,
      event
    );
    if (result === true) preventDefault(eventState);
  } finally {
    setInPassiveListener(eventState, false);
  }
  if (
    result !== undefined &&
    typeof result !== 'boolean' &&
    state.warnOnHandlerReturn
  ) {
    state.warnOnHandlerReturn = false;
    logWarning(
      isPromise(result) ? kReturnedPromise : returnedValue(typeof result)
    );
  }
}

// Appends the listeners whose `capture` is `capture` to `callbacks`, in
// registration order.
function gatherListeners(
  callbacks: ListenerRecord[],
  list: ListenerList,
  capture: boolean
): void {
  for (let record = list.head; record !== undefined; record = record.next) {
    if (record.capture === capture) callbacks[callbacks.length] = record;
  }
}

// Where a dispatch that reports listener exceptions records the first one.
interface FirstException {
  threw: boolean;
  exception: unknown;
}

// The C++ dispatchEventImpl(). With `report`, a listener's exception is
// reported, recorded in `first` if it is the first, and the next listener
// runs; without it, the exception ends the dispatch and propagates.
function dispatch(
  target: object,
  state: TargetState,
  event: object,
  eventState: EventState,
  report: boolean,
  first: FirstException | undefined
): boolean {
  // Made before the try, in which it would cost more than a dispatch with
  // no listeners (see internal-array.ts).
  const callbacks = internalArray<ListenerRecord>();
  beginDispatch(eventState, target);
  try {
    clearPreventDefault(eventState);
    const type = eventState.type;
    const captureList = state.listeners?.get(type);
    if (captureList !== undefined)
      gatherListeners(callbacks, captureList, true);
    // A getter can add listeners, so the list is looked up again after it.
    if (state.attributes?.has(type) !== true) {
      const onProperty = (target as Record<string, unknown>)[`on${type}`];
      if (typeof onProperty === 'function') {
        callbacks[callbacks.length] = new ListenerRecord(
          undefined,
          onProperty,
          kGlobal,
          false,
          false,
          false
        );
      }
    }
    const bubbleList = state.listeners?.get(type);
    if (bubbleList !== undefined) gatherListeners(callbacks, bubbleList, false);

    for (let i = 0; i < callbacks.length; i++) {
      if (isStopped(eventState)) break;
      const record = callbacks[i] as ListenerRecord;
      const identity = record.identity;
      if (identity !== undefined) {
        // Skipped if an earlier callback removed it, which a listener with
        // the same key added since undoes.
        if (!record.registered) {
          const list = state.listeners?.get(type);
          if (list === undefined) continue;
          if (findListener(list, identity, record.capture) === undefined) {
            continue;
          }
        }
        if (record.once) removeListener(state, type, identity, record.capture);
      }
      if (report) {
        try {
          invokeListener(state, eventState, event, record);
        } catch (exception) {
          if (first !== undefined && !first.threw) {
            first.threw = true;
            first.exception = exception;
          }
          reportListenerError(exception);
        }
      } else {
        invokeListener(state, eventState, event, record);
      }
    }
    return !isPreventDefault(eventState);
  } finally {
    endDispatch(eventState);
  }
}

// The operations, converting their arguments as JSG converts the C++
// methods'. Concise methods, as JSG's methods are neither constructors nor
// have a `prototype`.
const kEventTargetMethods = {
  addEventListener(
    this: unknown,
    type: unknown,
    handler: unknown,
    options: unknown
  ): void {
    const state = targetState(this);
    if (arguments.length < 1) throw new TypeErrorCtor(kAddTypeMissing);
    const typeString = `${type as string}`;
    if (arguments.length < 2) throw new TypeErrorCtor(kAddHandlerMismatch);
    const flags = getEventFlags();

    // A kj::Maybe<kj::OneOf<HandlerFunction, HandlerObject>>: a function, or
    // an object whose handleEvent is one, read now, which is then called with
    // the object as its receiver. Undefined and null are no listener, and so
    // is anything else without dont_substitute_null_on_type_error.
    let identity: object | undefined;
    let callback: unknown;
    let receiver: unknown;
    if (typeof handler === 'function') {
      identity = handler;
      callback = handler;
      receiver = flags.setEventTargetThis ? targetOf(this) : kGlobal;
    } else if (typeof handler === 'object' && handler !== null) {
      callback = (handler as { handleEvent?: unknown }).handleEvent;
      if (typeof callback !== 'function') {
        throw new TypeErrorCtor(kHandleEventMismatch);
      }
      identity = handler;
      receiver = handler;
    } else if (handler != null && flags.dontSubstituteNullOnTypeError) {
      throw new TypeErrorCtor(kAddHandlerMismatch);
    }

    // A kj::OneOf<AddEventListenerOptions, bool>: an object, a function
    // included, is the dictionary, whose members are read in this order;
    // anything else is `capture`.
    let capture: boolean;
    let passive = false;
    let once = false;
    let signal: unknown;
    if (isObject(options)) {
      const dict = options as AddEventListenerOptionsDict;
      capture = !!dict.capture;
      passive = !!dict.passive;
      once = !!dict.once;
      signal = dict.signal;
      if (signal !== undefined && getAborted(signal) === undefined) {
        throw new TypeErrorCtor(kSignalMismatch);
      }
    } else {
      capture = !!options;
    }

    // Once the arguments are converted, even for no listener.
    if (
      state.warnOnSpecialEvents &&
      ArrayPrototypeIncludes(kSpecialEventTypes as string[], typeString)
    ) {
      logWarning(specialEventWarning(typeString));
    }

    if (identity === undefined) return;
    // A signal that has already aborted adds nothing.
    if (signal !== undefined && getAborted(signal) === true) return;
    const list = state.listeners?.get(typeString);
    if (
      list !== undefined &&
      findListener(list, identity, capture) !== undefined
    ) {
      return;
    }
    const record = new ListenerRecord(
      identity,
      callback,
      receiver,
      capture,
      passive,
      once
    );
    if (signal !== undefined) {
      record.abortHandle = addAbortAlgorithm(
        signal as AbortSignal,
        newAbortAlgorithm(state, typeString, identity, capture)
      );
    }
    appendListener(state, typeString, record);
  },

  removeEventListener(
    this: unknown,
    type: unknown,
    handler: unknown,
    options: unknown
  ): void {
    const state = targetState(this);
    if (arguments.length < 1) throw new TypeErrorCtor(kRemoveTypeMissing);
    const typeString = `${type as string}`;
    if (arguments.length < 2) throw new TypeErrorCtor(kRemoveHandlerMismatch);

    // A kj::Maybe<v8::Object>: any object, a function included. Undefined
    // and null are none, and so is anything else without
    // dont_substitute_null_on_type_error.
    let identity: object | undefined;
    if (isObject(handler)) {
      identity = handler;
    } else if (
      handler != null &&
      getEventFlags().dontSubstituteNullOnTypeError
    ) {
      throw new TypeErrorCtor(kRemoveHandlerMismatch);
    }

    // A kj::OneOf<EventListenerOptions, bool>.
    const capture = isObject(options)
      ? !!(options as AddEventListenerOptionsDict).capture
      : !!options;

    if (identity !== undefined) {
      removeListener(state, typeString, identity, capture);
    }
  },

  dispatchEvent(this: unknown, event: unknown): boolean {
    const state = targetState(this);
    const eventState = tryGetEventState(event);
    if (eventState === undefined) {
      throw new TypeErrorCtor(kDispatchEventMismatch);
    }
    return dispatch(
      targetOf(this),
      state,
      event as object,
      eventState,
      getEventFlags().specCompliantDispatchExceptions,
      undefined
    );
  },
};

interface EventTargetConstructor {
  new (): object;
  readonly prototype: object;
}

// `new EventTarget()`, which ignores its arguments, as JSG does.
const EventTarget = function EventTarget(this: object): void {
  if (new.target === undefined) throw new TypeErrorCtor(kConstructWithoutNew);
  (this as Record<symbol, unknown>)[kTargetState] = new TargetState();
  markUncloneable(this);
} as unknown as EventTargetConstructor;

function method(fn: unknown): PropertyDescriptor {
  return {
    __proto__: null,
    value: fn,
    writable: true,
    enumerable: true,
    configurable: true,
  } as PropertyDescriptor;
}

// Builds EventTarget.prototype with JSG's members, in its order: the methods,
// then the constructor and the marks of a resource type. The methods' lengths
// are 0, but under spec_compliant_property_attributes (applyCompatFlags()).
function buildEventTargetPrototype(): void {
  const { addEventListener, removeEventListener, dispatchEvent } =
    kEventTargetMethods;
  setNameAndLength(addEventListener, 'addEventListener', 0);
  setNameAndLength(removeEventListener, 'removeEventListener', 0);
  setNameAndLength(dispatchEvent, 'dispatchEvent', 0);
  const proto = EventTarget.prototype;
  const keys = ReflectOwnKeys(proto);
  for (let i = 0; i < keys.length; i++) {
    delete (proto as Record<PropertyKey, unknown>)[keys[i] as PropertyKey];
  }
  ObjectDefineProperties(proto, {
    __proto__: null,
    addEventListener: method(addEventListener),
    removeEventListener: method(removeEventListener),
    dispatchEvent: method(dispatchEvent),
  } as unknown as PropertyDescriptorMap);
  ObjectDefineProperty(proto, 'constructor', {
    __proto__: null,
    value: EventTarget,
    writable: true,
    enumerable: false,
    configurable: true,
  } as PropertyDescriptor);
  markAsRuntimeClass(proto, 'EventTarget');
}

setNameAndLength(EventTarget, 'EventTarget', 0);
buildEventTargetPrototype();

// What JSG does under the flags: the methods' lengths, no Symbol.toStringTag
// without set_tostring_tag, and a read-only `prototype` under
// immutable_api_prototypes. Reads the flags, so main-post.ts calls it.
function applyCompatFlags(): void {
  const { addEventListener, removeEventListener, dispatchEvent } =
    kEventTargetMethods;
  if (getEventFlags().specCompliantPropertyAttributes) {
    setNameAndLength(addEventListener, 'addEventListener', 2);
    setNameAndLength(removeEventListener, 'removeEventListener', 2);
    setNameAndLength(dispatchEvent, 'dispatchEvent', 1);
  }
  removeToStringTagUnlessFlagged(EventTarget.prototype);
  makePrototypeReadOnlyIfFlagged(EventTarget);
}

// The operations of the runtime (cpp_exports.ts) and the bootstrap's
// subclasses (event-target-internals.ts). Each takes its `target` as a
// member takes its receiver: undefined, null and the global stand for the
// global scope, a C++ target is adopted, and anything else that is no target
// is an Illegal invocation.
const eventTargetInternals = ObjectFreeze({
  __proto__: null,

  // Dispatches `event`, which must be an event, at `target`, reporting
  // listener exceptions with `report`. Returns dispatch's result, and records
  // the first listener exception in `first`.
  dispatch(
    target: unknown,
    event: unknown,
    report: boolean,
    first: FirstException | undefined
  ): boolean {
    const state = targetState(target);
    const eventState = tryGetEventState(event);
    if (eventState === undefined) {
      throw new TypeErrorCtor(kDispatchEventMismatch);
    }
    return dispatch(
      targetOf(target),
      state,
      event as object,
      eventState,
      report,
      first
    );
  },

  // The number of `type` listeners, a managed attribute's included.
  listenerCount(target: unknown, type: string): number {
    return targetState(target).listeners?.get(type)?.count ?? 0;
  },

  // The types that have listeners.
  listenerTypes(target: unknown): string[] {
    const listeners = targetState(target).listeners;
    return listeners === undefined ? [] : [...listeners.keys()];
  },

  removeAllListeners(target: unknown): void {
    removeAllListeners(targetState(target));
  },

  getEventHandlerAttribute(target: unknown, type: string): unknown {
    return getEventHandlerAttribute(targetState(target), type);
  },

  // A callable value is called with `receiver`.
  setEventHandlerAttribute(
    target: unknown,
    type: string,
    value: unknown,
    receiver: unknown
  ): void {
    setEventHandlerAttribute(targetState(target), type, value, receiver);
  },

  // Calls hook(type, count), with an undefined receiver, whenever the number
  // of `type` listeners changes, in place of the type's previous hook.
  setListenerCountHook(target: unknown, type: string, hook: CountHook): void {
    const state = targetState(target);
    let hooks = state.countHooks;
    if (hooks === undefined) {
      hooks = new SafeMap() as Map<string, CountHook>;
      state.countHooks = hooks;
    }
    hooks.set(type, hook);
  },

  // Makes addEventListener() on the global warn of a listener for an event
  // type that a module-syntax Worker receives as an exported handler.
  enableWarningOnSpecialEvents(): void {
    getGlobalState().warnOnSpecialEvents = true;
  },
});

export type { FirstException };

export type EventTargetInternals = typeof eventTargetInternals;

export type EventTargetExports = {
  EventTarget: EventTargetConstructor;
  eventTargetPrototype: object;
  eventTargetInternals: EventTargetInternals;
  applyCompatFlags: () => void;
};

module.exports = {
  EventTarget,
  // EventTarget.prototype, which user code can replace before a module that
  // loads on first use extends the class (see EventTargetHeritage in
  // messagechannel/messagechannel.ts).
  eventTargetPrototype: EventTarget.prototype,
  // For cpp_exports.ts and event-target-internals.ts only; never re-exported
  // to users.
  eventTargetInternals,
  applyCompatFlags,
};
