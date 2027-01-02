'use strict';

// The operations on an AbortSignal and an AbortController that other
// bootstrap modules use, and the state of the TypeScript AbortSignal, which
// abort-signal.ts builds on. A leaf module: events/event-target.ts requires
// it as it loads, and abort-signal.ts requires that module.
//
// Under the TS_ABORT_SIGNAL autogate, which takes effect only with
// TS_EVENT_TARGET, AbortSignal and AbortController are the TypeScript classes
// (abort-signal.ts), and the operations work on their objects directly.
// Otherwise they are the C++ classes (api/basics.h), and the operations reach
// them through nativeOps('abort') and runtime-primordials.ts. Their callers
// are the same either way.
//
// A TypeScript signal is an ordinary object with these V8-private
// properties, which C++ reads and writes under the same names
// (api/js-abort-signal.c++), so that the runtime can read a signal, and the
// deserializer make one, without running JavaScript:
//
// - workerd:abortSignal: the signal's flag, the value of AbortSignal::Flag,
//   whose presence makes the object a signal.
// - workerd:abortSignalReason: the abort reason, present once the signal has
//   aborted. It can be undefined: the runtime can abort a signal with an
//   undefined reason.
// - workerd:abortSignalHandle: the wrapper of the signal's AbortSignalHandle
//   (api/abort-signal-handle.h), its native side, once it has one: its native
//   consumers and RPC clones, the subscription of a signal received over RPC,
//   and the exception native consumers see once the signal has aborted with a
//   reason, which the abort records (nativeOps('abort').settle()). An abort
//   without a reason records none, since its exception is always the same.
// - workerd:abortSignalState: an AbortState, the state only the bootstrap
//   uses, made when first needed.
//
// A signal's EventTarget state is made when first needed too, by
// events/event-target.ts, which tells abortListenerCountChanged() of the
// number of its 'abort' listeners.

import type { InternalArrayHelpers } from '../internal-array';
import type { RuntimeClassHelpers } from '../runtime-class';
import type { RuntimePrimordials } from '../runtime-primordials';
import type { EventFlagsExports } from '../events/flags';

const {
  ObjectFreeze,
  ObjectGetPrototypeOf,
  ObjectSetPrototypeOf,
  TypeError: TypeErrorCtor,
  WeakRef: WeakRefCtor,
  WeakRefPrototypeDeref,
} = primordials;

const { getPrivateSymbol } = nativeOps('util');
const { isProxy } = nativeOps('types');
const abortOps = nativeOps('abort');
const { hasPendingReason, pendingReason, observe } = abortOps;

const { kIllegalInvocation } = require('runtime-class') as RuntimeClassHelpers;
const { internalArray, removeFirst } =
  require('internal-array') as InternalArrayHelpers;
const { getEventFlags } = require('events/flags') as EventFlagsExports;

const kUsesTypeScript =
  autogates['ts-abort-signal'] === true &&
  autogates['ts-event-target'] === true;

const kFlag = getPrivateSymbol('workerd:abortSignal');
const kReason = getPrivateSymbol('workerd:abortSignalReason');
const kHandle = getPrivateSymbol('workerd:abortSignalHandle');
const kState = getPrivateSymbol('workerd:abortSignalState');

// AbortSignal::Flag.
const NONE = 0;
const NEVER_ABORTS = 1;

// An abort algorithm and its registration, which is the handle
// addAbortAlgorithm() returns, whose remove() unregisters it. The signal's
// list holds the registration weakly, through `ref`: one whose handle has
// been collected no longer runs, and the signal keeps nothing its algorithm
// holds alive, as with the C++ AbortAlgorithmHandle, whose collection
// unregisters its algorithm. The registration holds the list, not the
// signal, so that it keeps no signal alive. The abort steps empty the list,
// after which remove() does nothing.
class AlgorithmRegistration {
  declare list: RegistrationList;
  declare ref: WeakRef<AlgorithmRegistration>;
  declare algorithm: () => void;

  constructor(list: RegistrationList, algorithm: () => void) {
    this.list = list;
    this.ref = new WeakRefCtor(this);
    this.algorithm = algorithm;
  }

  remove(): void {
    removeFirst(this.list, this.ref);
  }
}

type RegistrationList = WeakRef<AlgorithmRegistration>[];

// The length of a signal's list of algorithms at which adding one first
// drops the registrations that have been collected.
const kMinSweepLength = 16;

// What the bootstrap keeps of a signal that C++ does not read: its abort
// algorithms, in registration order, and the length of their list at which
// adding one next drops those that have been collected; whether it is a
// dependent signal (AbortSignal.any()), and its sources, held weakly, until
// it aborts; a source's dependents, until it aborts; and whether its abort
// has started, which a reentrant abort finds.
class AbortState {
  declare algorithms: RegistrationList | undefined;
  declare sweepLength: number;
  declare sources: WeakRef<object>[] | undefined;
  declare dependents: object[] | undefined;
  declare dependent: boolean;
  declare aborting: boolean;

  constructor() {
    this.algorithms = undefined;
    this.sweepLength = kMinSweepLength;
    this.sources = undefined;
    this.dependents = undefined;
    this.dependent = false;
    this.aborting = false;
  }
}

// Makes a record class's instances null-prototype records, never reachable
// by user code. AlgorithmRegistration keeps its method.
function nullPrototypeRecord(recordClass: { prototype: object }): void {
  const prototype = recordClass.prototype as { constructor?: unknown };
  ObjectSetPrototypeOf(prototype, null);
  delete prototype.constructor;
  ObjectFreeze(prototype);
}
nullPrototypeRecord(AlgorithmRegistration);
nullPrototypeRecord(AbortState);

// The registration of an algorithm on a signal that never aborts.
const kInertRegistration = ObjectFreeze({
  __proto__: null,
  remove(): void {},
}) as unknown as AbortAlgorithmHandle;

type Signal = Record<symbol, unknown>;

// Whether `value` is a TypeScript signal. A Proxy of one is not.
function isSignal(value: unknown): value is object {
  return (
    typeof value === 'object' &&
    value !== null &&
    (value as Signal)[kFlag] !== undefined
  );
}

// The signal that `value` is or inherits from, as JSG finds the C++ object of
// an argument (v8::Object::FindInstanceInPrototypeChain()): the first signal
// on its prototype chain, which the walk leaves at a Proxy, so that it runs
// no user code. Undefined if there is none.
function findSignal(value: unknown): object | undefined {
  let current = value;
  while (
    (typeof current === 'object' && current !== null) ||
    typeof current === 'function'
  ) {
    if ((current as Signal)[kFlag] !== undefined) return current;
    if (isProxy(current)) return undefined;
    current = ObjectGetPrototypeOf(current);
  }
  return undefined;
}

function getFlag(signal: object): number {
  return (signal as Signal)[kFlag] as number;
}

function hasHandle(signal: object): boolean {
  return (signal as Signal)[kHandle] !== undefined;
}

function tryGetHandle(signal: object): object | undefined {
  return (signal as Signal)[kHandle] as object | undefined;
}

// Whether the signal has aborted itself, not counting a reason that has
// arrived over RPC.
function isSettled(signal: object): boolean {
  return kReason in signal;
}

// Whether the signal has aborted, or an abort reason has arrived for it over
// RPC, which counts before the signal applies it.
function isAborted(signal: object): boolean {
  if (isSettled(signal)) return true;
  const handle = tryGetHandle(signal);
  return handle !== undefined && hasPendingReason(handle);
}

// The abort reason, a reason that has arrived over RPC, or undefined.
function reasonOf(signal: object): unknown {
  if (isSettled(signal)) return (signal as Signal)[kReason];
  const handle = tryGetHandle(signal);
  return handle === undefined ? undefined : pendingReason(handle);
}

function tryGetAbortState(signal: object): AbortState | undefined {
  return (signal as Signal)[kState] as AbortState | undefined;
}

function getAbortState(signal: object): AbortState {
  let state = (signal as Signal)[kState] as AbortState | undefined;
  if (state === undefined) {
    state = new AbortState();
    (signal as Signal)[kState] = state;
  }
  return state;
}

// The signal's abort has become observable: arms the RPC subscription of a
// signal received over RPC.
function observeIfReceived(signal: object): void {
  if (hasHandle(signal)) observe(signal);
}

// events/event-target.ts calls this when the number of the signal's 'abort'
// listeners changes.
function abortListenerCountChanged(signal: object, count: number): void {
  if (count > 0) observeIfReceived(signal);
}

// The DOM's "add an abort algorithm", on a TypeScript signal.
function addTypeScriptAbortAlgorithm(
  signal: object,
  algorithm: () => void
): AbortAlgorithmHandle {
  if (getFlag(signal) === NEVER_ABORTS) return kInertRegistration;
  observeIfReceived(signal);
  const state = getAbortState(signal);
  let list = state.algorithms;
  if (list === undefined) {
    list = internalArray<WeakRef<AlgorithmRegistration>>();
    state.algorithms = list;
  } else if (list.length >= state.sweepLength) {
    // Amortized: the list at least doubles between sweeps.
    dropCollectedRegistrations(list);
    state.sweepLength = list.length * 2;
    if (state.sweepLength < kMinSweepLength) {
      state.sweepLength = kMinSweepLength;
    }
  }
  const registration = new AlgorithmRegistration(list, algorithm);
  list[list.length] = registration.ref;
  return registration as unknown as AbortAlgorithmHandle;
}

function dropCollectedRegistrations(list: RegistrationList): void {
  let kept = 0;
  for (let i = 0; i < list.length; i++) {
    const ref = list[i] as WeakRef<AlgorithmRegistration>;
    if (WeakRefPrototypeDeref(ref) !== undefined) list[kept++] = ref;
  }
  list.length = kept;
}

// Runs the signal's abort algorithms in registration order, emptying its
// list first, so that an algorithm that removes another's registration
// changes nothing.
function runAbortAlgorithms(state: AbortState | undefined): void {
  const list = state?.algorithms;
  if (list === undefined || list.length === 0) return;
  const refs = internalArray<WeakRef<AlgorithmRegistration>>();
  for (let i = 0; i < list.length; i++) {
    refs[i] = list[i] as WeakRef<AlgorithmRegistration>;
  }
  list.length = 0;
  for (let i = 0; i < refs.length; i++) {
    const registration = WeakRefPrototypeDeref(
      refs[i] as WeakRef<AlgorithmRegistration>
    ) as AlgorithmRegistration | undefined;
    if (registration !== undefined) registration.algorithm();
  }
}

// Reads `name` off a value that is no TypeScript object of its class, as
// runtime-primordials.ts's capture of the C++ getter does: an Illegal
// invocation when the getter is on the prototype, and a plain read when JSG
// makes the attribute an own property of each instance.
function readAttribute(value: unknown, name: string): unknown {
  if (getEventFlags().gettersOnPrototype) {
    throw new TypeErrorCtor(kIllegalInvocation);
  }
  return (value as Record<string, unknown>)[name];
}

// The operations that abort-signal.ts gives. This module loads it when
// they are first used, since abort-signal.ts requires events/event-target.ts,
// which requires this module.
interface ControllerInternals {
  create(): object;
  tryGetSignal(controller: unknown): object | undefined;
  abort(controller: object, reason: unknown): void;
  signalAbort(signal: object, reason: unknown): void;
}

let controllerInternals: ControllerInternals | undefined;

function getControllerInternals(): ControllerInternals {
  if (controllerInternals === undefined) {
    controllerInternals = (
      require('abort/abort-signal') as {
        controllerInternals: ControllerInternals;
      }
    ).controllerInternals;
  }
  return controllerInternals;
}

export type AbortInternals = {
  // The DOM's "add an abort algorithm": `algorithm` runs when `signal`
  // aborts, before its 'abort' event, and never for a synthetic one. The
  // handle's remove() unregisters it, and so does its collection, so the
  // caller keeps it while the algorithm should run. `signal` must be an
  // AbortSignal that has not aborted, or an object that inherits from one.
  addAbortAlgorithm(
    signal: AbortSignal,
    algorithm: () => void
  ): AbortAlgorithmHandle;
  // Whether `value` has aborted, or undefined if it is no AbortSignal: a
  // brand check that reads the signal's state, never its `aborted` property.
  // An object that inherits from a signal stands for it, as it does as an
  // argument of a C++ method.
  getAborted(value: unknown): boolean | undefined;
  // The DOM's "signal abort" with `reason` as given, undefined included,
  // where AbortControllerAbort() replaces undefined with an AbortError. Does
  // nothing if the signal has aborted. Throws a TypeError if `signal` is no
  // AbortSignal, or is one that never aborts.
  signalAbort(signal: AbortSignal, reason: unknown): void;
  // What the getters of AbortSignal's `aborted` and `reason` and
  // AbortController's `signal` give, and AbortController's abort() does, as
  // runtime-primordials.ts's captures of the same names do on the C++ classes:
  // a getter brand-checks its receiver if it is on the prototype, and is a
  // plain read where JSG makes the attribute an own property of each object.
  AbortSignalAbortedGet(signal: AbortSignal): boolean;
  AbortSignalReasonGet(signal: AbortSignal): unknown;
  // `new AbortController()`.
  newAbortController(): AbortController;
  AbortControllerAbort(controller: AbortController, reason?: unknown): void;
  AbortControllerSignalGet(controller: AbortController): AbortSignal;
};

function typeScriptOperations(): AbortInternals {
  return {
    addAbortAlgorithm(signal, algorithm): AbortAlgorithmHandle {
      const target = findSignal(signal);
      if (target === undefined) {
        throw new TypeErrorCtor('addAbortAlgorithm() expects an AbortSignal');
      }
      return addTypeScriptAbortAlgorithm(target, algorithm);
    },
    getAborted(value): boolean | undefined {
      const signal = findSignal(value);
      return signal === undefined ? undefined : isAborted(signal);
    },
    signalAbort(signal, reason): void {
      const target = findSignal(signal);
      if (target === undefined) {
        throw new TypeErrorCtor('signalAbort() expects an AbortSignal');
      }
      if (getFlag(target) === NEVER_ABORTS) {
        throw new TypeErrorCtor(
          'signalAbort() expects a signal that can abort'
        );
      }
      getControllerInternals().signalAbort(target, reason);
    },
    AbortSignalAbortedGet(signal): boolean {
      if (isSignal(signal)) return isAborted(signal);
      return readAttribute(signal, 'aborted') as boolean;
    },
    AbortSignalReasonGet(signal): unknown {
      if (isSignal(signal)) return reasonOf(signal);
      return readAttribute(signal, 'reason');
    },
    newAbortController(): AbortController {
      return getControllerInternals().create() as AbortController;
    },
    AbortControllerAbort(controller, reason): void {
      const internals = getControllerInternals();
      if (internals.tryGetSignal(controller) === undefined) {
        throw new TypeErrorCtor(kIllegalInvocation);
      }
      internals.abort(controller, reason);
    },
    AbortControllerSignalGet(controller): AbortSignal {
      const signal = getControllerInternals().tryGetSignal(controller);
      if (signal !== undefined) return signal as AbortSignal;
      return readAttribute(controller, 'signal') as AbortSignal;
    },
  };
}

function cppOperations(): AbortInternals {
  const { addAbortAlgorithm, getAborted, signalAbort } = abortOps;
  const {
    AbortController: AbortControllerCtor,
    AbortControllerAbort,
    AbortControllerSignalGet,
    AbortSignalAbortedGet,
    AbortSignalReasonGet,
  }: RuntimePrimordials = require('runtime-primordials');
  return {
    addAbortAlgorithm,
    getAborted,
    signalAbort,
    AbortSignalAbortedGet,
    AbortSignalReasonGet,
    newAbortController(): AbortController {
      return new AbortControllerCtor();
    },
    AbortControllerAbort,
    AbortControllerSignalGet,
  };
}

// For abort-signal.ts and events/event-target.ts only; never re-exported to
// users.
const signalInternals = ObjectFreeze({
  __proto__: null,
  kFlag,
  kReason,
  NONE,
  NEVER_ABORTS,
  isSignal,
  findSignal,
  getFlag,
  hasHandle,
  isSettled,
  isAborted,
  reasonOf,
  tryGetAbortState,
  getAbortState,
  observeIfReceived,
  abortListenerCountChanged,
  runAbortAlgorithms,
});

export type SignalInternals = typeof signalInternals;

export type AbortInternalsExports = AbortInternals & {
  kUsesTypeScript: boolean;
  signalInternals: SignalInternals;
};

const operations = kUsesTypeScript ? typeScriptOperations() : cppOperations();

module.exports = {
  addAbortAlgorithm: operations.addAbortAlgorithm,
  getAborted: operations.getAborted,
  signalAbort: operations.signalAbort,
  AbortSignalAbortedGet: operations.AbortSignalAbortedGet,
  AbortSignalReasonGet: operations.AbortSignalReasonGet,
  newAbortController: operations.newAbortController,
  AbortControllerAbort: operations.AbortControllerAbort,
  AbortControllerSignalGet: operations.AbortControllerSignalGet,
  kUsesTypeScript,
  signalInternals,
};
