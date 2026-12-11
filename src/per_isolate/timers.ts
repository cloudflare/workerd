'use strict';

// The timer globals, as main.ts and main-post.ts install them under the
// TS_TIMERS autogate: setTimeout(), clearTimeout(), setInterval(),
// clearInterval() and queueMicrotask() (HTML's WindowOrWorkerGlobalScope), and
// Node.js's setImmediate() and clearImmediate(). The receiver and the
// arguments are checked and converted here, as JSG does for the C++ methods
// (api/global-scope.h), with its messages; nativeOps('timers') then schedules
// the timer through those methods, so that it behaves as theirs do.
//
// main.ts loads this module, so it reads no compatibility flags as it loads;
// main-post.ts calls applyCompatFlags() for what JSG does under the flags.

import type { RuntimeClassHelpers } from './runtime-class';

const {
  ErrorCaptureStackTrace,
  ObjectDefineProperty,
  ObjectGetOwnPropertyDescriptor,
  TypeError: TypeErrorCtor,
} = primordials;

const {
  kIllegalInvocation,
  setNameAndLength,
}: RuntimeClassHelpers = require('runtime-class');

const timers = nativeOps('timers');

const kGlobal = globalThis;

type Callback = (...args: unknown[]) => unknown;
type GlobalFunction = (this: unknown, ...args: never[]) => unknown;

// JSG names the parameter's type after the C++ one.
function notOfType(name: string, type: string): string {
  return (
    `Failed to execute '${name}' on 'ServiceWorkerGlobalScope': ` +
    `parameter 1 is not of type '${type}'.`
  );
}

const kSetTimeoutNotFunction = notOfType('setTimeout', 'function');
const kSetIntervalNotFunction = notOfType('setInterval', 'function');
const kQueueMicrotaskNotFunction = notOfType('queueMicrotask', 'function');
const kSetImmediateNotFunction = notOfType('setImmediate', 'function');
const kClearTimeoutMissingArgument = notOfType('clearTimeout', 'Number');
const kClearIntervalMissingArgument = notOfType('clearInterval', 'Number');
const kNotImmediate = notOfType('clearImmediate', 'Immediate');
const kSymbolArgument = 'Cannot convert a Symbol value to a number';
const kBigIntArgument = 'Cannot convert a BigInt value to a number';

// The errors' stacks start at the code that called `fn`, the global
// function throwing them, as those of a native function's errors do.
function typeError(message: string, fn: GlobalFunction): TypeError {
  const error = new TypeErrorCtor(message);
  ErrorCaptureStackTrace(error, fn);
  return error;
}

// What a native op threw, such as the error for scheduling a timer outside of
// a request, with its stack started at the code that called `fn`, as it is
// when the C++ method throws it. The C++ DOMException's own `stack` is
// enumerable, which capturing a stack anew does not keep.
//
// This rewrites the error's `stack`, so it relies on the op throwing a new
// error each time, as jsg::liftKj() makes one of every KJ exception, and on no
// one else holding it: the ops run no code that could throw a shared or user
// value. An op that rethrew a cached error would change its stack for
// everyone holding it.
function thrownBy(error: unknown, fn: GlobalFunction): unknown {
  if (typeof error === 'object' && error !== null) {
    const enumerable =
      ObjectGetOwnPropertyDescriptor(error, 'stack')?.enumerable === true;
    ErrorCaptureStackTrace(error, fn);
    if (enumerable) {
      ObjectDefineProperty(error, 'stack', {
        __proto__: null,
        enumerable: true,
      });
    }
  }
  return error;
}

// JSG's first check: the receiver is the global or absent.
function checkReceiver(self: unknown, fn: GlobalFunction): void {
  if (self !== undefined && self !== null && self !== kGlobal) {
    throw typeError(kIllegalInvocation, fn);
  }
}

// ToNumber(), as JSG converts a number argument. It throws for a Symbol or a
// BigInt itself, with a stack that begins here, so those are rejected first.
function toNumber(value: unknown, fn: GlobalFunction): number {
  if (typeof value === 'number') return value;
  if (typeof value === 'symbol') throw typeError(kSymbolArgument, fn);
  if (typeof value === 'bigint') throw typeError(kBigIntArgument, fn);
  return +(value as number);
}

// The delay of setTimeout() and setInterval(), which JSG takes as an optional
// number: 0 when it is undefined. setTimeoutImpl() clamps the rest.
function toDelay(msDelay: unknown, fn: GlobalFunction): number {
  return msDelay === undefined ? 0 : toNumber(msDelay, fn);
}

// clearTimeout() and clearInterval() of a given argument, which JSG takes as
// a number or null or undefined. ServiceWorkerGlobalScope::clearTimeout()
// ignores an id that is not a positive safe integer, as browsers do.
function clearTimer(timeoutId: unknown, fn: GlobalFunction): void {
  if (timeoutId === undefined || timeoutId === null) return;
  const id = toNumber(timeoutId, fn);
  try {
    timers.clearTimer(id);
  } catch (error) {
    throw thrownBy(error, fn);
  }
}

// Whether clearImmediate() takes a value that is not an Immediate as null,
// as JSG does for its kj::Maybe argument unless
// dont_substitute_null_on_type_error is set. applyCompatFlags() sets it.
let substituteNullOnTypeError = false;

// Methods, which unlike function declarations are not constructors. Each
// makes JSG's checks of its arguments in JSG's order, and a missing argument
// is undefined unless JSG tells the two apart.
const functions = {
  setTimeout(
    this: unknown,
    callback: unknown,
    msDelay?: unknown,
    ...args: unknown[]
  ): number {
    checkReceiver(this, functions.setTimeout);
    if (typeof callback !== 'function') {
      throw typeError(kSetTimeoutNotFunction, functions.setTimeout);
    }
    const delay = toDelay(msDelay, functions.setTimeout);
    try {
      return timers.setTimeout(callback as Callback, delay, args);
    } catch (error) {
      throw thrownBy(error, functions.setTimeout);
    }
  },

  clearTimeout(this: unknown, timeoutId?: unknown): void {
    checkReceiver(this, functions.clearTimeout);
    if (arguments.length === 0) {
      throw typeError(kClearTimeoutMissingArgument, functions.clearTimeout);
    }
    clearTimer(timeoutId, functions.clearTimeout);
  },

  setInterval(
    this: unknown,
    callback: unknown,
    msDelay?: unknown,
    ...args: unknown[]
  ): number {
    checkReceiver(this, functions.setInterval);
    if (typeof callback !== 'function') {
      throw typeError(kSetIntervalNotFunction, functions.setInterval);
    }
    const delay = toDelay(msDelay, functions.setInterval);
    try {
      return timers.setInterval(callback as Callback, delay, args);
    } catch (error) {
      throw thrownBy(error, functions.setInterval);
    }
  },

  clearInterval(this: unknown, timeoutId?: unknown): void {
    checkReceiver(this, functions.clearInterval);
    if (arguments.length === 0) {
      throw typeError(kClearIntervalMissingArgument, functions.clearInterval);
    }
    clearTimer(timeoutId, functions.clearInterval);
  },

  queueMicrotask(this: unknown, task: unknown): void {
    checkReceiver(this, functions.queueMicrotask);
    if (typeof task !== 'function') {
      throw typeError(kQueueMicrotaskNotFunction, functions.queueMicrotask);
    }
    try {
      timers.queueMicrotask(task as Callback);
    } catch (error) {
      throw thrownBy(error, functions.queueMicrotask);
    }
  },

  setImmediate(
    this: unknown,
    callback: unknown,
    ...args: unknown[]
  ): NativeImmediate {
    checkReceiver(this, functions.setImmediate);
    if (typeof callback !== 'function') {
      throw typeError(kSetImmediateNotFunction, functions.setImmediate);
    }
    try {
      return timers.setImmediate(callback as Callback, args);
    } catch (error) {
      throw thrownBy(error, functions.setImmediate);
    }
  },

  clearImmediate(this: unknown, immediate?: unknown): void {
    checkReceiver(this, functions.clearImmediate);
    if (arguments.length === 0) {
      throw typeError(kNotImmediate, functions.clearImmediate);
    }
    if (immediate === undefined || immediate === null) return;
    let cleared: boolean;
    try {
      cleared = timers.clearImmediate(immediate);
    } catch (error) {
      // An Immediate of another request.
      throw thrownBy(error, functions.clearImmediate);
    }
    if (!cleared && !substituteNullOnTypeError) {
      throw typeError(kNotImmediate, functions.clearImmediate);
    }
  },
};

const kNames = [
  'setTimeout',
  'clearTimeout',
  'setInterval',
  'clearInterval',
  'queueMicrotask',
  'setImmediate',
  'clearImmediate',
] as const;

// JSG counts the required argument, the first, only under
// spec_compliant_property_attributes.
function setLengths(length: number): void {
  for (let i = 0; i < kNames.length; i++) {
    const name = kNames[i] as (typeof kNames)[number];
    setNameAndLength(functions[name], name, length);
  }
}

setLengths(0);

// Makes the functions behave as JSG makes the methods behave under the
// flags. It reads them, so it may run only in the post-snapshot phase
// (main-post.ts).
function applyCompatFlags(): void {
  const flags = nativeOps('bootstrap').getCompatFlags();
  if (flags['spec_compliant_property_attributes'] === true) setLengths(1);
  substituteNullOnTypeError =
    flags['dont_substitute_null_on_type_error'] !== true;
}

export type TimersExports = typeof functions & {
  applyCompatFlags: () => void;
};

module.exports = {
  setTimeout: functions.setTimeout,
  clearTimeout: functions.clearTimeout,
  setInterval: functions.setInterval,
  clearInterval: functions.clearInterval,
  queueMicrotask: functions.queueMicrotask,
  setImmediate: functions.setImmediate,
  clearImmediate: functions.clearImmediate,
  applyCompatFlags,
};
