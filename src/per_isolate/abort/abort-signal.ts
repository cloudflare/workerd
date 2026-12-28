'use strict';

// AbortSignal and AbortController, the globals under the TS_ABORT_SIGNAL
// autogate in place of the C++ classes (api/basics.h). The gate takes effect
// only with TS_EVENT_TARGET, whose EventTarget AbortSignal extends.
// events/install.ts installs them.
//
// They behave as the C++ classes do under every compatibility flag, down to
// JSG's argument conversions and messages, and a signal aborts as
// AbortSignal::triggerAbort() aborts one. Where user code can see that they
// differ from the C++ classes, the abort suite's ledger
// (src/tests/abort/AGENTS.md) says so.
//
// A signal is an ordinary object whose state is under V8-private properties
// (abort-internals.ts), which the runtime reads directly
// (api/js-abort-signal.h). Its native side, its native consumers, RPC clones
// and the exception they see of an abort with a reason, is its
// AbortSignalHandle, which this module reaches through nativeOps('abort'). The runtime makes and aborts signals
// through cpp_exports.ts, and V8's deserializer makes them without running
// JavaScript, from the prototype that table gives.
//
// Unlike the bootstrap's other EventTarget subclasses, it uses
// events/event-target.ts directly rather than through
// events/event-target-internals.ts: it exists only with the TypeScript
// EventTarget, and needs what that seam lacks, removing every listener and a
// receiver of its own for the onabort handler.
//
// The constructors are functions, not classes, as JSG's are (see
// events/event.ts).

import type { AbortInternalsExports } from './abort-internals';
import type { InternalArrayHelpers } from '../internal-array';
import type { RuntimeClassHelpers } from '../runtime-class';
import type { SerializationHelpers } from '../serialization';
import type { EventExports } from '../events/event';
import type { EventFlagsExports } from '../events/flags';
import type { EventTargetExports } from '../events/event-target';

const {
  ArrayIsArray,
  ErrorCaptureStackTrace,
  ObjectCreate,
  ObjectDefineProperties,
  ObjectDefineProperty,
  ObjectFreeze,
  ObjectSetPrototypeOf,
  TypeError: TypeErrorCtor,
  WeakRef: WeakRefCtor,
  WeakRefPrototypeDeref,
} = primordials;

const { getPrivateSymbol } = nativeOps('util');
const { isProxy } = nativeOps('types');
const {
  newDefaultReason,
  settle,
  adoptSettled,
  runNativeSteps,
  scheduleTimeout,
  getNativeRegistrationCount,
  dropRpcTriggers,
} = nativeOps('abort');
const { reportListenerError } = nativeOps('events');

const {
  kIllegalInvocation,
  makePrototypeReadOnlyIfFlagged,
  markAsRuntimeClass,
  removeToStringTagUnlessFlagged,
  setNameAndLength,
} = require('runtime-class') as RuntimeClassHelpers;
const { markUncloneable } = require('serialization') as SerializationHelpers;
const { internalArray, removeFirst } =
  require('internal-array') as InternalArrayHelpers;
const { getEventFlags } = require('events/flags') as EventFlagsExports;
const { EventTarget, eventTargetInternals } =
  require('events/event-target') as EventTargetExports;
const { eventInternals, subclassInternals } =
  require('events/event') as EventExports;
const { signalInternals } =
  require('abort/abort-internals') as AbortInternalsExports;
const {
  kFlag,
  kReason,
  NONE,
  NEVER_ABORTS,
  getFlag,
  isSignal,
  findSignal,
  hasHandle,
  isSettled,
  isAborted,
  reasonOf,
  tryGetAbortState,
  getAbortState,
  observeIfReceived,
  runAbortAlgorithms,
} = signalInternals;
const {
  defineDataProperty,
  prototypeAccessor,
  defineConstructorProperty,
  nameAccessor,
} = subclassInternals;

type Signal = Record<symbol, unknown>;
type AbortState = ReturnType<typeof getAbortState>;

const kControllerSignal = getPrivateSymbol('workerd:abortControllerSignal');

// The receiver of a callable onabort, whatever the flags, as JSG calls a
// function a C++ setter was given.
const kGlobal = globalThis;

const kTimeoutMissing =
  "Failed to execute 'timeout' on 'AbortSignal': parameter 1 is not of " +
  "type 'number'.";
const kAnyNotArray =
  "Failed to execute 'any' on 'AbortSignal': parameter 1 is not of type " +
  "'Array'.";
const kControllerWithoutNew =
  "Failed to construct 'AbortController': Please use the 'new' operator, " +
  'this object constructor cannot be called as a function.';

function anyElementMismatch(index: number): string {
  return (
    `Incorrect type for array element ${index}: the provided value is not ` +
    "of type 'AbortSignal'."
  );
}

// The flags this module follows besides events/flags.ts's, read when a
// signal is first made, which is never before main-post.ts runs.
class AbortFlags {
  // experimental: the test-only methods of AbortSignal.prototype.
  declare experimental: boolean;
  // The message of the DataCloneError that serializing a signal throws other
  // than for RPC, which enable_abortsignal_rpc changes.
  declare uncloneableMessage: string;

  constructor(flags: { readonly [key: string]: boolean }) {
    this.experimental = flags['experimental'] === true;
    this.uncloneableMessage =
      flags['enable_abortsignal_rpc'] === true
        ? 'AbortSignal can only be serialized for RPC.'
        : 'AbortSignal serialization is not enabled.';
    ObjectFreeze(this);
  }
}

let abortFlags: Readonly<AbortFlags> | undefined;

function getAbortFlags(): Readonly<AbortFlags> {
  if (abortFlags === undefined) {
    abortFlags = new AbortFlags(nativeOps('bootstrap').getCompatFlags());
  }
  return abortFlags;
}

// ---------------------------------------------------------------------------
// AbortSignal

// A function rather than a class, so that it has the shape JSG gives the C++
// constructor, and the same error called as constructed. The error's stack
// starts at the caller, as that of a native function's error does.
function AbortSignal(): void {
  const error = new TypeErrorCtor('Illegal constructor');
  ErrorCaptureStackTrace(error, AbortSignal);
  throw error;
}

// The prototype the function is created with. Captured because user code can
// assign AbortSignal.prototype, but the runtime's signals are still
// AbortSignals.
const kSignalPrototype = AbortSignal.prototype as object;

function accessor(get: (this: unknown) => unknown): PropertyDescriptor {
  return ObjectFreeze({
    __proto__: null,
    get,
    enumerable: true,
    configurable: true,
  } as PropertyDescriptor);
}

function getAborted(this: unknown): boolean {
  if (!isSignal(this)) throw new TypeErrorCtor(kIllegalInvocation);
  return isAborted(this);
}

function getReason(this: unknown): unknown {
  if (!isSignal(this)) throw new TypeErrorCtor(kIllegalInvocation);
  return reasonOf(this);
}

function getOnAbort(this: unknown): unknown {
  if (!isSignal(this)) throw new TypeErrorCtor(kIllegalInvocation);
  return eventTargetInternals.getEventHandlerAttribute(this, 'abort');
}

function setOnAbort(this: unknown, value: unknown): void {
  if (!isSignal(this)) throw new TypeErrorCtor(kIllegalInvocation);
  eventTargetInternals.setEventHandlerAttribute(this, 'abort', value, kGlobal);
}

// The getters of a signal's own `aborted` and `reason` (createSignal()). A
// read through an object that inherits from the signal reaches the signal, as
// one of the native data properties JSG defines there does.
function getInstanceAborted(this: unknown): boolean {
  const signal = findSignal(this);
  if (signal === undefined) throw new TypeErrorCtor(kIllegalInvocation);
  return isAborted(signal);
}

function getInstanceReason(this: unknown): unknown {
  const signal = findSignal(this);
  if (signal === undefined) throw new TypeErrorCtor(kIllegalInvocation);
  return reasonOf(signal);
}

const kReasonInstanceAccessor = accessor(getInstanceReason);
const kAbortedInstanceAccessor = accessor(getInstanceAborted);

// A signal with `flag`, AbortSignal::Flag's value, that has not aborted.
// Without workers_api_getters_setters_on_prototype, JSG makes `aborted` and
// `reason` own properties of each signal, in the reverse of the order it
// registers them; they are accessors here, as their values change.
function createSignal(flag: number): object {
  const signal = ObjectCreate(kSignalPrototype) as Signal;
  signal[kFlag] = flag;
  markUncloneable(signal, getAbortFlags().uncloneableMessage);
  if (!getEventFlags().gettersOnPrototype)
    defineSignalInstanceAttributes(signal);
  return signal;
}

function defineSignalInstanceAttributes(signal: object): void {
  ObjectDefineProperty(signal, 'reason', kReasonInstanceAccessor);
  ObjectDefineProperty(signal, 'aborted', kAbortedInstanceAccessor);
}

// The first step of an abort that `caller` starts, which returns the reason
// the signal aborts with: `reason` if `hasReason`, after settle() records the
// exception native consumers see, and otherwise a new AbortError, which needs
// no record. Its stack, the only one captured for it, starts at the caller of
// `caller`, as that of an error a native method makes does.
function settleFor(
  signal: object,
  reason: unknown,
  hasReason: boolean,
  caller: unknown
): unknown {
  if (hasReason) {
    settle(signal, reason);
    return reason;
  }
  const value = newDefaultReason();
  ErrorCaptureStackTrace(value, caller);
  return value;
}

// The DOM's "signal abort", as AbortSignal::triggerAbort() implements it,
// for an abort that `caller` starts. `hasReason` says whether `reason` was
// given: without one the reason is a new AbortError, and an undefined reason
// given is the reason.
function signalAbort(
  signal: object,
  reason: unknown,
  hasReason: boolean,
  caller: unknown
): void {
  if (isSettled(signal)) return;
  const state = getAbortState(signal);
  if (state.aborting) return;

  // Spec steps 1-2: settle the abort state. settle() derives the exception
  // native consumers see from a reason given, which can run the reason's
  // getters, and they can abort the signal again. The latch is armed first,
  // so that such an abort finds this one under way and returns. If settle()
  // throws, nothing has been recorded, and the signal stays abortable.
  state.aborting = true;
  let value: unknown;
  try {
    value = settleFor(signal, reason, hasReason, caller);
  } catch (exception) {
    state.aborting = false;
    throw exception;
  }
  // The getters can also abort a source of this signal, which then aborts it
  // with the source's reason. That abort stands.
  if (isSettled(signal)) return;
  (signal as Signal)[kReason] = value;

  // Spec steps 3-4: record the same state on every dependent that has not
  // aborted, before any abort steps run, and sever the links. This loop runs
  // no JavaScript. A dependent linked twice (any([s, s])) is collected once.
  const dependents = state.dependents;
  state.dependents = undefined;
  let toAbort: object[] | undefined;
  if (dependents !== undefined) {
    toAbort = internalArray<object>();
    for (let i = 0; i < dependents.length; i++) {
      const dependent = dependents[i] as object;
      if (isSettled(dependent)) continue;
      (dependent as Signal)[kReason] = value;
      adoptSettled(signal, dependent);
      toAbort[toAbort.length] = dependent;
    }
  }

  // Spec step 5.
  if (toAbort === undefined) {
    runAbortSteps(signal, state);
    return;
  }

  // An exception from one signal's steps (see runAbortSteps()) must not keep
  // the others, which already count as aborted, from running theirs. The first
  // is thrown once all have run, and the rest are reported.
  let threw = false;
  let firstException: unknown;
  try {
    runAbortSteps(signal, state);
  } catch (exception) {
    threw = true;
    firstException = exception;
  }

  // Spec step 6: each dependent's abort steps, once it is unlinked from its
  // other sources, which can no longer abort it.
  for (let i = 0; i < toAbort.length; i++) {
    const dependent = toAbort[i] as object;
    severSources(dependent);
    try {
      runAbortSteps(dependent, tryGetAbortState(dependent));
    } catch (exception) {
      if (threw) {
        reportListenerError(exception);
      } else {
        threw = true;
        firstException = exception;
      }
    }
  }
  if (threw) throw firstException;
}

// The abort steps: the abort algorithms, the native consumers and RPC clones,
// and then the 'abort' event, after which the signal's listeners go, as they
// do from the C++ AbortSignal, for no other event makes sense once it has
// aborted. An abort algorithm's exception ends the steps. A listener's is
// reported under spec_compliant_dispatch_exceptions, and otherwise ends the
// dispatch and propagates.
function runAbortSteps(signal: object, state: AbortState | undefined): void {
  runAbortAlgorithms(state);
  // Only a signal with a handle has native consumers or RPC clones.
  if (hasHandle(signal)) runNativeSteps(signal);
  try {
    eventTargetInternals.dispatch(
      signal,
      eventInternals.createTrustedEvent('abort'),
      getEventFlags().specCompliantDispatchExceptions,
      undefined
    );
  } finally {
    eventTargetInternals.removeAllListeners(signal);
  }
}

// Removes a dependent signal from the dependents of each of its sources that
// is still alive.
function severSources(dependent: object): void {
  const state = tryGetAbortState(dependent);
  const sources = state?.sources;
  if (state === undefined || sources === undefined) return;
  state.sources = undefined;
  for (let i = 0; i < sources.length; i++) {
    const source = WeakRefPrototypeDeref(sources[i]) as object | undefined;
    if (source === undefined) continue;
    const dependents = tryGetAbortState(source)?.dependents;
    if (dependents !== undefined) removeFirst(dependents, dependent);
  }
}

// Links `result` as a dependent of `source`, which is not itself dependent.
// A duplicate link does no harm: a dependent aborts once.
function linkToSource(
  result: object,
  resultState: AbortState,
  source: object
): void {
  // Such a source would only keep `result` alive.
  if (getFlag(source) === NEVER_ABORTS) return;
  const state = getAbortState(source);
  let dependents = state.dependents;
  if (dependents === undefined) {
    dependents = internalArray<object>();
    state.dependents = dependents;
  }
  dependents[dependents.length] = result;
  let sources = resultState.sources;
  if (sources === undefined) {
    sources = internalArray<WeakRef<object>>();
    resultState.sources = sources;
  }
  sources[sources.length] = new WeakRefCtor(source);
  // A dependent observes an abort that arrives for its source over RPC.
  observeIfReceived(source);
}

// AbortSignal.any()'s kj::Array<jsg::Ref<AbortSignal>>: an array, a Proxy of
// one not included, whose length is read once and whose elements are read
// and checked in order. An element that inherits from a signal stands for
// it.
function convertSignalArray(value: unknown): object[] {
  if (!ArrayIsArray(value) || isProxy(value)) {
    throw new TypeErrorCtor(kAnyNotArray);
  }
  const array = value as unknown[];
  const length = array.length;
  const signals = internalArray<object>();
  for (let i = 0; i < length; i++) {
    const signal = findSignal(array[i]);
    if (signal === undefined) throw new TypeErrorCtor(anyElementMismatch(i));
    signals[i] = signal;
  }
  return signals;
}

// The spec's "create a dependent abort signal", as AbortSignal::any()
// implements it.
function createDependentSignal(signals: object[]): object {
  if (signals.length === 0) return createSignal(NEVER_ABORTS);

  // Spec step 2: a signal that has aborted gives the result its reason, and
  // the exception native consumers see, rather than one derived again from
  // the reason. A signal aborted only by a reason that has arrived over RPC
  // has no exception yet, and the result derives one.
  for (let i = 0; i < signals.length; i++) {
    const source = signals[i] as object;
    if (!isAborted(source)) continue;
    const result = createSignal(NONE);
    if (isSettled(source)) {
      (result as Signal)[kReason] = (source as Signal)[kReason];
      adoptSettled(source, result);
    } else {
      const reason = reasonOf(source);
      settle(result, reason);
      (result as Signal)[kReason] = reason;
    }
    return result;
  }

  // Spec step 4: a source that is itself dependent contributes its own
  // sources, so that chains never form.
  const result = createSignal(NONE);
  const resultState = getAbortState(result);
  resultState.dependent = true;
  for (let i = 0; i < signals.length; i++) {
    const signal = signals[i] as object;
    const state = tryGetAbortState(signal);
    if (state === undefined || !state.dependent) {
      linkToSource(result, resultState, signal);
      continue;
    }
    const sources = state.sources;
    if (sources === undefined) continue;
    for (let j = 0; j < sources.length; j++) {
      const source = WeakRefPrototypeDeref(sources[j]) as object | undefined;
      if (source !== undefined) linkToSource(result, resultState, source);
    }
  }
  return result;
}

// The static methods, converting their arguments as JSG converts the C++
// methods'. Concise methods, as JSG's methods are neither constructors nor
// have a `prototype`.
const kSignalStatics = {
  abort(reason?: unknown): object {
    const signal = createSignal(NONE);
    (signal as Signal)[kReason] = settleFor(
      signal,
      reason,
      reason !== undefined,
      kSignalStatics.abort
    );
    return signal;
  },

  // A double: ToNumber, after a check that there is an argument.
  timeout(delay: unknown): object {
    if (arguments.length < 1) throw new TypeErrorCtor(kTimeoutMissing);
    const milliseconds = +(delay as number);
    const signal = createSignal(NONE);
    scheduleTimeout(signal, milliseconds);
    return signal;
  },

  any(signals: unknown): object {
    return createDependentSignal(convertSignalArray(signals));
  },
};

const kSignalMethods = {
  throwIfAborted(this: unknown): void {
    if (!isSignal(this)) throw new TypeErrorCtor(kIllegalInvocation);
    if (isAborted(this)) throw reasonOf(this);
  },

  // Under the experimental flag only.
  getNativeRegistrationCountForTest(this: unknown): number {
    if (!isSignal(this)) throw new TypeErrorCtor(kIllegalInvocation);
    return getNativeRegistrationCount(this as object);
  },

  dropRpcTriggersForTest(this: unknown): void {
    if (!isSignal(this)) throw new TypeErrorCtor(kIllegalInvocation);
    dropRpcTriggers(this as object);
  },
};

// ---------------------------------------------------------------------------
// AbortController

interface AbortControllerConstructor {
  new (): object;
  readonly prototype: object;
}

// `new AbortController()`, which ignores its arguments, as JSG does. Without
// workers_api_getters_setters_on_prototype, `signal` is an own data property
// of each controller.
const AbortController = function AbortController(this: object): void {
  if (new.target === undefined) throw new TypeErrorCtor(kControllerWithoutNew);
  const signal = createSignal(NONE);
  (this as Signal)[kControllerSignal] = signal;
  markUncloneable(this);
  if (!getEventFlags().gettersOnPrototype) {
    defineDataProperty(this, 'signal', signal);
  }
} as unknown as AbortControllerConstructor;

const kControllerPrototype = AbortController.prototype;

// The signal of `value`, if it is a controller.
function tryGetControllerSignal(value: unknown): object | undefined {
  if (typeof value !== 'object' || value === null) return undefined;
  return (value as Signal)[kControllerSignal] as object | undefined;
}

function getSignal(this: unknown): object {
  const signal = tryGetControllerSignal(this);
  if (signal === undefined) throw new TypeErrorCtor(kIllegalInvocation);
  return signal;
}

const kControllerMethods = {
  abort(this: unknown, reason?: unknown): void {
    const signal = tryGetControllerSignal(this);
    if (signal === undefined) throw new TypeErrorCtor(kIllegalInvocation);
    signalAbort(signal, reason, reason !== undefined, kControllerMethods.abort);
  },
};

// ---------------------------------------------------------------------------
// The prototypes

function method(fn: unknown): PropertyDescriptor {
  return {
    __proto__: null,
    value: fn,
    writable: true,
    enumerable: true,
    configurable: true,
  } as PropertyDescriptor;
}

// Builds the constructors and prototypes as JSG_RESOURCE_TYPE(AbortSignal)
// and JSG_RESOURCE_TYPE(AbortController) build them, with their members in
// JSG's order: the members, the constructor, and the marks of a resource
// type. It builds every member any flag calls for, and applyCompatFlags()
// takes away what the flags leave out. AbortSignal's constructor inherits
// from EventTarget's, as Web IDL requires, where JSG's does not.
function buildClasses(): void {
  setNameAndLength(AbortSignal, 'AbortSignal', 0);
  setNameAndLength(kSignalStatics.abort, 'abort', 0);
  setNameAndLength(kSignalStatics.timeout, 'timeout', 0);
  setNameAndLength(kSignalStatics.any, 'any', 0);
  setNameAndLength(kSignalMethods.throwIfAborted, 'throwIfAborted', 0);
  ObjectSetPrototypeOf(AbortSignal, EventTarget);
  ObjectSetPrototypeOf(kSignalPrototype, EventTarget.prototype);
  ObjectDefineProperties(AbortSignal, {
    __proto__: null,
    abort: method(kSignalStatics.abort),
    timeout: method(kSignalStatics.timeout),
    any: method(kSignalStatics.any),
  } as unknown as PropertyDescriptorMap);
  delete (kSignalPrototype as { constructor?: unknown }).constructor;
  ObjectDefineProperties(kSignalPrototype, {
    __proto__: null,
    aborted: prototypeAccessor(getAborted),
    reason: prototypeAccessor(getReason),
    onabort: prototypeAccessor(getOnAbort, setOnAbort),
    throwIfAborted: method(kSignalMethods.throwIfAborted),
    getNativeRegistrationCountForTest: method(
      kSignalMethods.getNativeRegistrationCountForTest
    ),
    dropRpcTriggersForTest: method(kSignalMethods.dropRpcTriggersForTest),
  } as unknown as PropertyDescriptorMap);
  defineConstructorProperty(kSignalPrototype, AbortSignal);
  markAsRuntimeClass(kSignalPrototype, 'AbortSignal');

  setNameAndLength(AbortController, 'AbortController', 0);
  setNameAndLength(kControllerMethods.abort, 'abort', 0);
  delete (kControllerPrototype as { constructor?: unknown }).constructor;
  ObjectDefineProperties(kControllerPrototype, {
    __proto__: null,
    signal: prototypeAccessor(getSignal),
    abort: method(kControllerMethods.abort),
  } as unknown as PropertyDescriptorMap);
  defineConstructorProperty(kControllerPrototype, AbortController);
  markAsRuntimeClass(kControllerPrototype, 'AbortController');
}

buildClasses();

// Changes the classes, in place, to what JSG builds under the flags: the
// attributes are own properties of each object without
// workers_api_getters_setters_on_prototype, the test-only methods are there
// only under experimental, and spec_compliant_property_attributes gives Web
// IDL's names and lengths. Also takes Symbol.toStringTag off without
// set_tostring_tag, and makes `prototype` read-only under
// immutable_api_prototypes. Changing a property in place keeps its position.
// Reads the flags, so main-post.ts calls it, through events/install.ts.
function applyCompatFlags(): void {
  const eventFlags = getEventFlags();
  const signalPrototype = kSignalPrototype as Record<string, unknown>;
  const controllerPrototype = kControllerPrototype as Record<string, unknown>;
  if (!eventFlags.gettersOnPrototype) {
    delete signalPrototype.aborted;
    delete signalPrototype.reason;
    delete controllerPrototype.signal;
  }
  if (!getAbortFlags().experimental) {
    delete signalPrototype.getNativeRegistrationCountForTest;
    delete signalPrototype.dropRpcTriggersForTest;
  }
  if (eventFlags.specCompliantPropertyAttributes) {
    setNameAndLength(kSignalStatics.timeout, 'timeout', 1);
    setNameAndLength(kSignalStatics.any, 'any', 1);
    nameAccessor(signalPrototype, 'aborted');
    nameAccessor(signalPrototype, 'reason');
    nameAccessor(signalPrototype, 'onabort');
    nameAccessor(controllerPrototype, 'signal');
  }
  removeToStringTagUnlessFlagged(kSignalPrototype);
  removeToStringTagUnlessFlagged(kControllerPrototype);
  makePrototypeReadOnlyIfFlagged(AbortSignal);
  makePrototypeReadOnlyIfFlagged(AbortController);
}

// For cpp_exports.ts only.
const cppInternals = ObjectFreeze({
  __proto__: null,
  signalPrototype: kSignalPrototype,
  createSignal,
  signalAbort,
  getInstanceReason,
  getInstanceAborted,
});

// For abort-internals.ts only.
const controllerInternals = ObjectFreeze({
  __proto__: null,
  create(): object {
    return new AbortController();
  },
  tryGetSignal: tryGetControllerSignal,
  abort(controller: object, reason: unknown): void {
    const signal = tryGetControllerSignal(controller) as object;
    signalAbort(
      signal,
      reason,
      reason !== undefined,
      controllerInternals.abort
    );
  },
  signalAbort(signal: object, reason: unknown): void {
    signalAbort(signal, reason, true, controllerInternals.signalAbort);
  },
});

export type AbortSignalExports = {
  AbortSignal: typeof AbortSignal;
  AbortController: AbortControllerConstructor;
  cppInternals: typeof cppInternals;
  controllerInternals: typeof controllerInternals;
  applyCompatFlags: typeof applyCompatFlags;
};

module.exports = {
  AbortSignal,
  AbortController,
  // Never re-exported to users.
  cppInternals,
  controllerInternals,
  applyCompatFlags,
};
