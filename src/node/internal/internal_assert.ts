// Copyright (c) 2017-2022 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0
//
// Adapted from Deno and Node.js:
// Copyright 2018-2022 the Deno authors. All rights reserved. MIT license.
//
// Adapted from Node.js. Copyright Joyent, Inc. and other Node contributors.
//
// Permission is hereby granted, free of charge, to any person obtaining a
// copy of this software and associated documentation files (the
// "Software"), to deal in the Software without restriction, including
// without limitation the rights to use, copy, modify, merge, publish,
// distribute, sublicense, and/or sell copies of the Software, and to permit
// persons to whom the Software is furnished to do so, subject to the
// following conditions:
//
// The above copyright notice and this permission notice shall be included
// in all copies or substantial portions of the Software.
//
// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS
// OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
// MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN
// NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM,
// DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR
// OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE
// USE OR OTHER DEALINGS IN THE SOFTWARE.
/* eslint-disable */

import {
  AssertionError,
  type AssertionErrorConstructorOptions,
} from 'node-internal:internal_assertionerror';

import { diffstr, diff, buildMessage } from 'node-internal:internal_diffs';

import {
  isDeepEqual,
  isDeepStrictEqual,
  isPartialArrayBufferView,
  propertyIsEnumerable,
} from 'node-internal:internal_comparisons';

import {
  ERR_AMBIGUOUS_ARGUMENT,
  ERR_CONSTRUCT_CALL_REQUIRED,
  ERR_INVALID_ARG_TYPE,
  ERR_INVALID_ARG_VALUE,
  ERR_INVALID_RETURN_VALUE,
  ERR_MISSING_ARGS,
} from 'node-internal:internal_errors';

import { inspect } from 'node-internal:internal_inspect';

import internalUtil from 'node-internal:util';

import {
  isAnyArrayBuffer,
  isArrayBufferView,
  isDate,
  isMap,
  isNativeError,
  isPromise,
  isRegExp,
  isSet,
  isWeakMap,
  isWeakSet,
} from 'node-internal:internal_types';

import { validateOneOf } from 'node-internal:validators';

// With the flag, the module-level equal, notEqual, deepEqual and notDeepEqual
// are the loose assertions, as in Node. Without it they are strict.
const kLooseEquality =
  !!Cloudflare.compatibilityFlags['node_assert_loose_equality'];

const kOptions = Symbol('options');

export interface AssertOptions {
  diff?: AssertionErrorConstructorOptions['diff'];
  strict?: boolean | undefined;
  skipPrototype?: boolean | undefined;
}

// Assertion functions are also methods of Assert instances. When called on
// an instance they honour its options; otherwise (plain or destructured
// calls) they fall back to the defaults.
function getOptions(self: unknown): AssertOptions | undefined {
  return (self as { [kOptions]?: AssertOptions } | undefined)?.[kOptions];
}

function shouldSkipPrototype(self: unknown): boolean {
  return Boolean(getOptions(self)?.skipPrototype);
}

// The diff mode recorded on the AssertionError. As in Node.js, only fail(),
// ifError() and the equality assertions pass it on; the others always use
// the default.
function getDiff(self: unknown): AssertOptions['diff'] {
  return getOptions(self)?.diff;
}

interface ExtendedAssertionErrorConstructorOptions extends AssertionErrorConstructorOptions {
  generatedMessage?: boolean;
}

function createAssertionError(
  options: ExtendedAssertionErrorConstructorOptions
): AssertionError {
  const error = new AssertionError(options);
  if (options.generatedMessage) {
    (error as any).generatedMessage = true;
  }
  return error;
}

// Note: Intentionally not exported, use assert.ok() instead.
function assert(actual: unknown, message?: string | Error): asserts actual {
  if (arguments.length === 0) {
    throw new AssertionError({
      message: 'No value argument passed to `assert.ok()`',
    });
  }
  if (!actual) {
    throw new AssertionError({
      message,
      actual,
      expected: true,
      operator: '==',
    } as AssertionErrorConstructorOptions);
  }
}

type AssertFn = (actual: unknown, message?: string | Error) => asserts actual;
export const ok: AssertFn = assert;

export function throws(
  fn: () => void,
  error?: RegExp | Function | Error,
  message?: string
) {
  // Check arg types
  if (typeof fn !== 'function') {
    throw new ERR_INVALID_ARG_TYPE('fn', 'function', fn);
  }
  if (
    typeof error === 'object' &&
    error !== null &&
    Object.getPrototypeOf(error) === Object.prototype &&
    Object.keys(error).length === 0
  ) {
    // error is an empty object
    throw new ERR_INVALID_ARG_VALUE(
      'error',
      error,
      'may not be an empty object'
    );
  }
  if (typeof message === 'string') {
    if (
      !(error instanceof RegExp) &&
      typeof error !== 'function' &&
      !(error instanceof Error) &&
      typeof error !== 'object'
    ) {
      throw new ERR_INVALID_ARG_TYPE(
        'error',
        ['Function', 'Error', 'RegExp', 'Object'],
        error
      );
    }
  } else {
    if (
      typeof error !== 'undefined' &&
      typeof error !== 'string' &&
      !(error instanceof RegExp) &&
      typeof error !== 'function' &&
      !(error instanceof Error) &&
      typeof error !== 'object'
    ) {
      throw new ERR_INVALID_ARG_TYPE(
        'error',
        ['Function', 'Error', 'RegExp', 'Object'],
        error
      );
    }
  }

  // Checks test function
  try {
    fn();
  } catch (e) {
    if (
      validateThrownError(e, error, message, {
        operator: throws,
      })
    ) {
      return;
    }
  }
  if (message) {
    let msg = `Missing expected exception: ${message}`;
    if (typeof error === 'function' && error?.name) {
      msg = `Missing expected exception (${error.name}): ${message}`;
    }
    throw new AssertionError({
      message: msg,
      operator: 'throws',
      actual: undefined,
      expected: error,
    });
  } else if (typeof error === 'string') {
    // Use case of throws(fn, message)
    throw new AssertionError({
      message: `Missing expected exception: ${error}`,
      operator: 'throws',
      actual: undefined,
      expected: undefined,
    });
  } else if (typeof error === 'function' && error?.prototype !== undefined) {
    throw new AssertionError({
      message: `Missing expected exception (${error.name}).`,
      operator: 'throws',
      actual: undefined,
      expected: error,
    });
  } else {
    throw new AssertionError({
      message: 'Missing expected exception.',
      operator: 'throws',
      actual: undefined,
      expected: error,
    });
  }
}

export function doesNotThrow(fn: () => void, message?: string): void;
export function doesNotThrow(
  fn: () => void,
  error?: Function,
  message?: string | Error
): void;
export function doesNotThrow(
  fn: () => void,
  error?: RegExp,
  message?: string
): void;
export function doesNotThrow(
  fn: () => void,
  expected?: Function | RegExp | string,
  message?: string | Error
) {
  // Check arg type
  if (typeof fn !== 'function') {
    throw new ERR_INVALID_ARG_TYPE('fn', 'function', fn);
  } else if (
    !(expected instanceof RegExp) &&
    typeof expected !== 'function' &&
    typeof expected !== 'string' &&
    typeof expected !== 'undefined'
  ) {
    throw new ERR_INVALID_ARG_TYPE('expected', ['Function', 'RegExp'], fn);
  }

  // Checks test function
  try {
    fn();
  } catch (e) {
    gotUnwantedException(e, expected, message, doesNotThrow);
  }
}

export function equal(
  actual: unknown,
  expected: unknown,
  message?: string | Error
) {
  if (kLooseEquality) {
    // Forward arguments so the loose check sees the real argument count.
    return Reflect.apply(looseEqual, undefined, arguments);
  }
  return strictEqual(actual, expected, message);
}

export function notEqual(
  actual: unknown,
  expected: unknown,
  message?: string | Error
) {
  if (kLooseEquality) {
    return Reflect.apply(looseNotEqual, undefined, arguments);
  }
  return notStrictEqual(actual, expected, message);
}

export function strictEqual(
  this: unknown,
  actual: unknown,
  expected: unknown,
  message?: string | Error
) {
  if (arguments.length < 2) {
    throw new ERR_MISSING_ARGS('actual', 'expected');
  }

  if (Object.is(actual, expected)) {
    return;
  }

  if (message) {
    message = `${message}`;
  } else {
    const actualString = inspect(actual);
    const expectedString = inspect(expected);

    if (actualString === expectedString) {
      const withOffset = actualString
        .split('\n')
        .map((l) => `    ${l}`)
        .join('\n');
      message = `Values have the same structure but are not reference-equal:\n\n${withOffset}\n`;
    } else {
      try {
        const stringDiff =
          typeof actual === 'string' && typeof expected === 'string';
        const diffResult = stringDiff
          ? diffstr(actual as string, expected as string)
          : diff(actualString.split('\n'), expectedString.split('\n'));
        const diffMsg = buildMessage(diffResult, { stringDiff }).join('\n');
        message = `Values are not strictly equal:\n${diffMsg}`;
      } catch {
        message = '\n$[Cannot display] + \n\n';
      }
    }
  }

  throw new AssertionError({
    message,
    actual,
    expected,
    operator: 'strictEqual',
    diff: getDiff(this),
  });
}

export function notStrictEqual(
  this: unknown,
  actual: unknown,
  expected: unknown,
  message?: string | Error
) {
  if (arguments.length < 2) {
    throw new ERR_MISSING_ARGS('actual', 'expected');
  }

  if (!Object.is(actual, expected)) {
    return;
  }

  if (message) {
    message = `${message}`;
  } else {
    message = 'Expected actual to be strictly unequal to expected';
  }

  throw new AssertionError({
    message,
    actual,
    expected,
    operator: 'notStrictEqual',
    diff: getDiff(this),
  });
}

export function deepEqual(
  actual: unknown,
  expected: unknown,
  message?: string | Error
) {
  if (kLooseEquality) {
    return Reflect.apply(looseDeepEqual, undefined, arguments);
  }
  return deepStrictEqual(actual, expected, message);
}

export function notDeepEqual(
  actual: unknown,
  expected: unknown,
  message?: string | Error
) {
  if (kLooseEquality) {
    return Reflect.apply(looseNotDeepEqual, undefined, arguments);
  }
  return notDeepStrictEqual(actual, expected, message);
}

export function deepStrictEqual(
  this: unknown,
  actual: unknown,
  expected: unknown,
  message?: string | Error
) {
  if (arguments.length < 2) {
    throw new ERR_MISSING_ARGS('actual', 'expected');
  }

  if (isDeepStrictEqual(actual, expected, shouldSkipPrototype(this))) {
    return;
  }

  if (message) {
    message = `${message}`;
  }

  throw new AssertionError({
    message,
    actual,
    expected,
    operator: 'deepStrictEqual',
    diff: getDiff(this),
  });
}

export function notDeepStrictEqual(
  this: unknown,
  actual: unknown,
  expected: unknown,
  message?: string | Error
) {
  if (arguments.length < 2) {
    throw new ERR_MISSING_ARGS('actual', 'expected');
  }

  if (isDeepStrictEqual(actual, expected, shouldSkipPrototype(this))) {
    if (message) {
      message = `${message}`;
    } else {
      message = 'Expected actual to not be deeply strictly equal to expected';
    }

    throw new AssertionError({
      message,
      actual,
      expected,
      operator: 'notDeepStrictEqual',
      diff: getDiff(this),
    });
  }
}

// Loose (==) comparisons used by Assert instances created with
// `strict: false`, and by the module-level equal, notEqual, deepEqual and
// notDeepEqual under the node_assert_loose_equality flag.
function looseEqual(
  this: unknown,
  actual: unknown,
  expected: unknown,
  message?: string | Error
): void {
  requireActualAndExpected(arguments.length);
  if (
    actual != expected &&
    (!Number.isNaN(actual) || !Number.isNaN(expected))
  ) {
    throwLooseAssertionError(actual, expected, message, '==', getDiff(this));
  }
}

function looseNotEqual(
  this: unknown,
  actual: unknown,
  expected: unknown,
  message?: string | Error
): void {
  requireActualAndExpected(arguments.length);
  if (actual == expected || (Number.isNaN(actual) && Number.isNaN(expected))) {
    throwLooseAssertionError(actual, expected, message, '!=', getDiff(this));
  }
}

function looseDeepEqual(
  this: unknown,
  actual: unknown,
  expected: unknown,
  message?: string | Error
): void {
  requireActualAndExpected(arguments.length);
  if (!isDeepEqual(actual, expected)) {
    throwLooseAssertionError(
      actual,
      expected,
      message,
      'deepEqual',
      getDiff(this)
    );
  }
}

function looseNotDeepEqual(
  this: unknown,
  actual: unknown,
  expected: unknown,
  message?: string | Error
): void {
  requireActualAndExpected(arguments.length);
  if (isDeepEqual(actual, expected)) {
    throwLooseAssertionError(
      actual,
      expected,
      message,
      'notDeepEqual',
      getDiff(this)
    );
  }
}

function requireActualAndExpected(argumentCount: number): void {
  if (argumentCount < 2) {
    throw new ERR_MISSING_ARGS('actual', 'expected');
  }
}

function throwLooseAssertionError(
  actual: unknown,
  expected: unknown,
  message: string | Error | undefined,
  operator: string,
  diff: AssertOptions['diff']
): never {
  if (message instanceof Error) {
    throw message;
  }
  throw createAssertionError({ message, actual, expected, operator, diff });
}

// Read through the intrinsic getter, since a view can have an own
// Symbol.toStringTag. It returns undefined for a DataView.
const TypedArrayPrototypeGetSymbolToStringTag = Object.getOwnPropertyDescriptor(
  Object.getPrototypeOf(Uint8Array.prototype),
  Symbol.toStringTag
)!.get!;

// The enumerable string keys of a view, without building a string for every
// index.
function viewNonIndexKeys(view: ArrayBufferView): string[] {
  return internalUtil
    .getOwnNonIndexProperties(view, internalUtil.ONLY_ENUMERABLE)
    .filter((key) => typeof key === 'string');
}

const kPartialBrandChecks: ((value: unknown) => boolean)[] = [
  Array.isArray,
  isArrayBufferView,
  isAnyArrayBuffer,
  isSet,
  isMap,
  isDate,
  isRegExp,
  isPromise,
  isWeakMap,
  isWeakSet,
];

// Returns the keys of `expected` that isPartialDeepStrictEqual() still has to
// compare, or undefined when `actual` can't match it. Node.js's partial mode
// compares type tags and brands, not prototypes, so values built from
// different prototypes can match. The brands are checked too, since an
// inherited Symbol.toStringTag gives an object that only inherits from, say, a
// Set the same tag as a real Set.
function partialExpectedKeys(
  actual: object,
  expected: object
): string[] | undefined {
  if (
    kPartialBrandChecks.some((isBrand) => isBrand(actual) !== isBrand(expected))
  ) {
    return undefined;
  }

  if (isArrayBufferView(expected)) {
    // The intrinsic tag lets a Buffer match a Uint8Array with the same bytes.
    if (
      TypedArrayPrototypeGetSymbolToStringTag.call(actual) !==
        TypedArrayPrototypeGetSymbolToStringTag.call(expected) ||
      !isPartialArrayBufferView(actual as ArrayBufferView, expected)
    ) {
      return undefined;
    }
    // The bytes are compared, so only the other keys are left.
    return viewNonIndexKeys(expected);
  }

  if (
    Object.prototype.toString.call(actual) !==
      Object.prototype.toString.call(expected) ||
    (isAnyArrayBuffer(expected) &&
      !isPartialArrayBufferView(
        new Uint8Array(actual as ArrayBuffer),
        new Uint8Array(expected)
      ))
  ) {
    return undefined;
  }
  return Object.keys(expected);
}

// Helper function to check if actual contains all properties from expected with deep strict equality
function isPartialDeepStrictEqual(
  actual: unknown,
  expected: unknown,
  memo?: Map<unknown, Set<unknown>>
): boolean {
  // Handle primitive cases first
  if (expected === null || typeof expected !== 'object') {
    return Object.is(actual, expected);
  }

  if (actual === null || typeof actual !== 'object') {
    return false;
  }

  // Initialize memo for cycle detection on first call
  memo ??= new Map();

  // Cycle detection: check if we're already comparing this pair
  if (memo.has(actual)) {
    const actualSet = memo.get(actual)!;
    if (actualSet.has(expected)) {
      // We're already comparing this pair, assume they match to avoid infinite recursion
      return true;
    }
    actualSet.add(expected);
  } else {
    memo.set(actual, new Set([expected]));
  }

  try {
    // Brand checks rather than instanceof: an object that only inherits from
    // a Date, Set or Map has none of their internal slots, so their methods
    // throw on it. Such objects are compared as plain objects below.
    if (isDate(expected)) {
      return isDate(actual) && Object.is(actual.getTime(), expected.getTime());
    }

    if (isRegExp(expected)) {
      return (
        isRegExp(actual) &&
        actual.source === expected.source &&
        actual.flags === expected.flags &&
        actual.lastIndex === expected.lastIndex
      );
    }

    if (isNativeError(expected) || expected instanceof Error) {
      return (
        (isNativeError(actual) || actual instanceof Error) &&
        actual.name === expected.name &&
        actual.message === expected.message
      );
    }

    // Handle arrays
    if (Array.isArray(expected)) {
      if (!Array.isArray(actual)) {
        return false;
      }

      // For arrays, check if all expected elements are present in actual
      // This allows for sparse checking - actual can have more elements
      for (let i = 0; i < expected.length; i++) {
        if (i in expected) {
          if (
            !(i in actual) ||
            !isPartialDeepStrictEqual(actual[i], expected[i], memo)
          ) {
            return false;
          }
        }
      }
      return true;
    }

    if (isSet(expected)) {
      if (!isSet(actual)) {
        return false;
      }

      // Check if all expected values are in actual set
      for (const expectedValue of expected) {
        let found = false;
        for (const actualValue of actual) {
          if (isDeepStrictEqual(expectedValue, actualValue)) {
            found = true;
            break;
          }
        }
        if (!found) {
          return false;
        }
      }
      return true;
    }

    if (isMap(expected)) {
      if (!isMap(actual)) {
        return false;
      }

      // Check if all expected key-value pairs are in actual map
      for (const [expectedKey, expectedValue] of expected) {
        let found = false;
        for (const [actualKey, actualValue] of actual) {
          if (isDeepStrictEqual(expectedKey, actualKey)) {
            if (!isPartialDeepStrictEqual(actualValue, expectedValue, memo)) {
              return false;
            }
            found = true;
            break;
          }
        }
        if (!found) {
          return false;
        }
      }
      return true;
    }

    // The contents of these can't be inspected, so they're only equal to
    // themselves.
    if (isWeakMap(actual) || isWeakSet(actual) || isPromise(actual)) {
      return actual === expected;
    }

    const expectedKeys = partialExpectedKeys(actual, expected);
    if (expectedKeys === undefined) {
      return false;
    }

    for (const key of expectedKeys) {
      if (!(key in actual)) {
        return false;
      }

      if (
        !isPartialDeepStrictEqual(
          (actual as any)[key],
          (expected as any)[key],
          memo
        )
      ) {
        return false;
      }
    }

    // Handle symbol properties
    const expectedSymbols = Object.getOwnPropertySymbols(expected);
    for (const symbol of expectedSymbols) {
      if (propertyIsEnumerable(expected, symbol)) {
        if (
          !(symbol in actual) ||
          !isPartialDeepStrictEqual(
            (actual as any)[symbol],
            (expected as any)[symbol],
            memo
          )
        ) {
          return false;
        }
      }
    }

    return true;
  } finally {
    // Clean up memo to prevent memory leaks
    if (memo.has(actual)) {
      const actualSet = memo.get(actual)!;
      actualSet.delete(expected);
      if (actualSet.size === 0) {
        memo.delete(actual);
      }
    }
  }
}

export function partialDeepStrictEqual(
  this: unknown,
  actual: unknown,
  expected: unknown,
  message?: string | Error
): void {
  if (arguments.length < 2) {
    throw new ERR_MISSING_ARGS('actual', 'expected');
  }

  if (isPartialDeepStrictEqual(actual, expected)) {
    return;
  }

  if (message) {
    message = `${message}`;
  } else {
    message =
      'Expected actual to be partially deeply strictly equal to expected';
  }

  throw new AssertionError({
    message,
    actual,
    expected,
    operator: 'partialDeepStrictEqual',
    diff: getDiff(this),
  });
}

export function fail(this: unknown, message?: string | Error): never {
  if (typeof message === 'string' || message == null) {
    throw createAssertionError({
      message: message ?? 'Failed',
      operator: 'fail',
      generatedMessage: message == null,
      diff: getDiff(this),
    });
  } else {
    throw message;
  }
}

export function match(
  actual: string,
  regexp: RegExp,
  message?: string | Error
) {
  if (arguments.length < 2) {
    throw new ERR_MISSING_ARGS('actual', 'regexp');
  }
  if (!(regexp instanceof RegExp)) {
    throw new ERR_INVALID_ARG_TYPE('regexp', 'RegExp', regexp);
  }

  if (!regexp.test(actual)) {
    if (!message) {
      message = `actual: "${actual}" expected to match: "${regexp}"`;
    } else {
      message = `${message}`;
    }
    throw new AssertionError({
      message,
      actual,
      expected: regexp,
      operator: 'match',
    });
  }
}

export function doesNotMatch(
  string: string,
  regexp: RegExp,
  message?: string | Error
) {
  if (arguments.length < 2) {
    throw new ERR_MISSING_ARGS('string', 'regexp');
  }
  if (!(regexp instanceof RegExp)) {
    throw new ERR_INVALID_ARG_TYPE('regexp', 'RegExp', regexp);
  }
  if (typeof string !== 'string') {
    if (message instanceof Error) {
      throw message;
    }
    throw new AssertionError({
      message:
        message ||
        `The "string" argument must be of type string. Received type ${typeof string} (${inspect(
          string
        )})`,
      actual: string,
      expected: regexp,
      operator: 'doesNotMatch',
    });
  }

  if (regexp.test(string)) {
    if (!message) {
      message = `actual: "${string}" expected to not match: "${regexp}"`;
    } else {
      message = `${message}`;
    }
    throw new AssertionError({
      message,
      actual: string,
      expected: regexp,
      operator: 'doesNotMatch',
    });
  }
}

export function strict(
  actual: unknown,
  message?: string | Error
): asserts actual {
  if (arguments.length === 0) {
    throw new AssertionError({
      message: 'No value argument passed to `assert.ok()`',
    });
  }
  assert(actual, message);
}

export function rejects(
  asyncFn: Promise<any> | (() => Promise<any>),
  error?: RegExp | Function | Error
): Promise<void>;

export function rejects(
  asyncFn: Promise<any> | (() => Promise<any>),
  message?: string
): Promise<void>;

export function rejects(
  asyncFn: Promise<any> | (() => Promise<any>),
  error?: RegExp | Function | Error | string,
  message?: string
) {
  let promise: Promise<void>;
  if (typeof asyncFn === 'function') {
    try {
      promise = asyncFn();
    } catch (err) {
      return Promise.reject(err);
    }

    if (!isValidThenable(promise)) {
      return Promise.reject(
        new ERR_INVALID_RETURN_VALUE(
          'instance of Promise',
          'promiseFn',
          promise
        )
      );
    }
  } else if (!isValidThenable(asyncFn)) {
    return Promise.reject(
      new ERR_INVALID_ARG_TYPE('promiseFn', ['function', 'Promise'], asyncFn)
    );
  } else {
    promise = asyncFn;
  }

  function onFulfilled() {
    let message = 'Missing expected rejection';
    if (typeof error === 'string') {
      message += `: ${error}`;
    } else if (typeof error === 'function' && error.prototype !== undefined) {
      message += ` (${error.name}).`;
    } else {
      message += '.';
    }
    return Promise.reject(
      createAssertionError({
        message,
        operator: 'rejects',
        generatedMessage: true,
      })
    );
  }

  function rejects_onRejected(e: Error) {
    if (
      validateThrownError(e, error, message, {
        operator: rejects,
        validationFunctionName: 'validate',
      })
    ) {
      return;
    }
  }

  return promise.then(onFulfilled, rejects_onRejected);
}

export function doesNotReject(
  asyncFn: Promise<any> | (() => Promise<any>),
  error?: RegExp | Function
): Promise<void>;

export function doesNotReject(
  asyncFn: Promise<any> | (() => Promise<any>),
  message?: string
): Promise<void>;

export function doesNotReject(
  asyncFn: Promise<any> | (() => Promise<any>),
  error?: RegExp | Function | string,
  message?: string
) {
  let promise: Promise<any>;
  if (typeof asyncFn === 'function') {
    try {
      const value = asyncFn();
      if (!isValidThenable(value)) {
        return Promise.reject(
          new ERR_INVALID_RETURN_VALUE(
            'instance of Promise',
            'promiseFn',
            value
          )
        );
      }
      promise = value;
    } catch (e) {
      return Promise.reject(e);
    }
  } else if (!isValidThenable(asyncFn)) {
    return Promise.reject(
      new ERR_INVALID_ARG_TYPE('promiseFn', ['function', 'Promise'], asyncFn)
    );
  } else {
    promise = asyncFn;
  }

  return promise.then(
    () => {},
    (e) => gotUnwantedException(e, error, message, doesNotReject)
  );
}

function gotUnwantedException(
  e: any,
  expected: RegExp | Function | string | null | undefined,
  message: string | Error | null | undefined,
  operator: Function
): never {
  if (typeof expected === 'string') {
    // The use case of doesNotThrow(fn, message);
    throw new AssertionError({
      message: `Got unwanted exception: ${expected}\nActual message: "${e.message}"`,
      operator: operator.name,
    });
  } else if (
    typeof expected === 'function' &&
    expected.prototype !== undefined
  ) {
    // The use case of doesNotThrow(fn, Error, message);
    if (e instanceof expected) {
      let msg = `Got unwanted exception: ${e.constructor?.name}`;
      if (message) {
        msg += ` ${String(message)}`;
      }
      throw new AssertionError({
        message: msg,
        operator: operator.name,
      });
    } else if (expected.prototype instanceof Error) {
      throw e;
    } else {
      const result = expected(e);
      if (result === true) {
        let msg = `Got unwanted rejection.\nActual message: "${e.message}"`;
        if (message) {
          msg += ` ${String(message)}`;
        }
        throw new AssertionError({
          message: msg,
          operator: operator.name,
        });
      }
    }
    throw e;
  } else {
    if (message) {
      throw new AssertionError({
        message: `Got unwanted exception: ${message}\nActual message: "${
          e ? e.message : String(e)
        }"`,
        operator: operator.name,
      });
    }
    throw new AssertionError({
      message: `Got unwanted exception.\nActual message: "${
        e ? e.message : String(e)
      }"`,
      operator: operator.name,
    });
  }
}

export function ifError(this: unknown, err: any) {
  if (err !== null && err !== undefined) {
    let message = 'ifError got unwanted exception: ';

    if (typeof err === 'object' && typeof err.message === 'string') {
      if (err.message.length === 0 && err.constructor) {
        message += err.constructor.name;
      } else {
        message += err.message;
      }
    } else {
      message += inspect(err);
    }

    const newErr = new AssertionError({
      actual: err,
      expected: null,
      operator: 'ifError',
      message,
      stackStartFn: ifError,
      diff: getDiff(this),
    });

    // Make sure we actually have a stack trace!
    const origStack = err.stack;

    if (typeof origStack === 'string') {
      const tmp2 = origStack.split('\n');
      tmp2.shift();
      let tmp1 = newErr!.stack?.split('\n');

      for (const errFrame of tmp2) {
        const pos = tmp1?.indexOf(errFrame);

        if (pos !== -1) {
          tmp1 = tmp1?.slice(0, pos);

          break;
        }
      }

      newErr.stack = `${tmp1?.join('\n')}\n${tmp2.join('\n')}`;
    }

    throw newErr;
  }
}

interface ValidateThrownErrorOptions {
  operator: Function;
  validationFunctionName?: string;
}

function validateThrownError(
  e: any,
  error: RegExp | Function | Error | string | null | undefined,
  message: string | undefined | null,
  options: ValidateThrownErrorOptions
): boolean {
  if (typeof error === 'string') {
    if (message != null) {
      throw new ERR_INVALID_ARG_TYPE(
        'error',
        ['Object', 'Error', 'Function', 'RegExp'],
        error
      );
    } else if (typeof e === 'object' && e !== null) {
      if (e.message === error) {
        throw new ERR_AMBIGUOUS_ARGUMENT(
          'error/message',
          `The error message "${e.message}" is identical to the message.`
        );
      }
    } else if (e === error) {
      throw new ERR_AMBIGUOUS_ARGUMENT(
        'error/message',
        `The error "${e}" is identical to the message.`
      );
    }
    message = error;
    error = undefined;
  }
  if (
    error instanceof Function &&
    error.prototype !== undefined &&
    (error === Error || error.prototype instanceof Error)
  ) {
    // error is a constructor (Error itself or a subclass of Error)
    if (e instanceof error) {
      return true;
    }
    throw createAssertionError({
      message: `The error is expected to be an instance of "${error.name}". Received "${e?.constructor?.name}"\n\nError message:\n\n${e?.message}`,
      actual: e,
      expected: error,
      operator: options.operator.name,
      generatedMessage: true,
    });
  }
  if (error instanceof Function) {
    const received = error(e);
    if (received === true) {
      return true;
    }
    throw createAssertionError({
      message: `The ${
        options.validationFunctionName
          ? `"${options.validationFunctionName}" validation`
          : 'validation'
      } function is expected to return "true". Received ${inspect(
        received
      )}\n\nCaught error:\n\n${e}`,
      actual: e,
      expected: error,
      operator: options.operator.name,
      generatedMessage: true,
    });
  }
  if (error instanceof RegExp) {
    if (error.test(String(e))) {
      return true;
    }
    throw createAssertionError({
      message: `The input did not match the regular expression ${error.toString()}. Input:\n\n'${String(
        e
      )}'\n`,
      actual: e,
      expected: error,
      operator: options.operator.name,
      generatedMessage: true,
    });
  }
  if (typeof error === 'object' && error !== null) {
    const keys = Object.keys(error);
    if (error instanceof Error) {
      keys.push('name', 'message');
    }
    for (const k of keys) {
      if (e == null) {
        throw createAssertionError({
          message: message || 'object is expected to thrown, but got null',
          actual: e,
          expected: error,
          operator: options.operator.name,
          generatedMessage: message == null,
        });
      }

      if (typeof e === 'string') {
        throw createAssertionError({
          message:
            message || `object is expected to thrown, but got string: ${e}`,
          actual: e,
          expected: error,
          operator: options.operator.name,
          generatedMessage: message == null,
        });
      }
      if (typeof e === 'number') {
        throw createAssertionError({
          message:
            message || `object is expected to thrown, but got number: ${e}`,
          actual: e,
          expected: error,
          operator: options.operator.name,
          generatedMessage: message == null,
        });
      }
      if (!(k in e)) {
        throw createAssertionError({
          message: message || `A key in the expected object is missing: ${k}`,
          actual: e,
          expected: error,
          operator: options.operator.name,
          generatedMessage: message == null,
        });
      }
      const actual = e[k];

      const expected = (error as any)[k];
      if (typeof actual === 'string' && expected instanceof RegExp) {
        match(actual, expected);
      } else {
        deepStrictEqual(actual, expected);
      }
    }
    return true;
  }
  if (typeof error === 'undefined') {
    return true;
  }
  throw createAssertionError({
    message: `Invalid expectation: ${error}`,
    operator: options.operator.name,
    generatedMessage: true,
  });
}

function isValidThenable(maybeThennable: any): boolean {
  if (!maybeThennable) {
    return false;
  }

  if (maybeThennable instanceof Promise) {
    return true;
  }

  return typeof maybeThennable.then === 'function';
}

export { AssertionError };

// Assertion functions that Assert.prototype, assert.strict and the default
// export all share. Each adds ok and its own equal, notEqual, deepEqual and
// notDeepEqual.
const sharedAssertions = {
  fail,
  deepStrictEqual,
  notDeepStrictEqual,
  strictEqual,
  notStrictEqual,
  partialDeepStrictEqual,
  match,
  doesNotMatch,
  throws,
  rejects,
  doesNotThrow,
  doesNotReject,
  ifError,
};

type SharedAssertions = typeof sharedAssertions;

export interface Assert extends SharedAssertions {
  readonly [kOptions]: AssertOptions;
  AssertionError: typeof AssertionError;
  ok(value: unknown, message?: string | Error): void;
  equal(actual: unknown, expected: unknown, message?: string | Error): void;
  notEqual(actual: unknown, expected: unknown, message?: string | Error): void;
  deepEqual(actual: unknown, expected: unknown, message?: string | Error): void;
  notDeepEqual(
    actual: unknown,
    expected: unknown,
    message?: string | Error
  ): void;
}

interface AssertConstructor {
  new (options?: AssertOptions): Assert;
  prototype: Assert;
}

export const Assert = function Assert(
  this: Assert,
  options?: AssertOptions
): void {
  if (!new.target) {
    throw new ERR_CONSTRUCT_CALL_REQUIRED('Assert');
  }

  const opts: AssertOptions = Object.assign(
    { __proto__: null, strict: true, skipPrototype: false },
    options
  );

  if (opts.diff !== undefined) {
    validateOneOf(opts.diff, 'options.diff', ['simple', 'full']);
  }

  this.AssertionError = AssertionError;
  Object.defineProperty(this, kOptions, {
    value: opts,
    enumerable: false,
    configurable: false,
    writable: false,
  });

  if (opts.strict) {
    this.equal = this.strictEqual;
    this.deepEqual = this.deepStrictEqual;
    this.notEqual = this.notStrictEqual;
    this.notDeepEqual = this.notDeepStrictEqual;
  }
} as unknown as AssertConstructor;

Object.assign(Assert.prototype, {
  ...sharedAssertions,
  // A distinct function, since the default export attaches the module's
  // assertion functions as properties of `assert` itself. Spreading the
  // arguments keeps arguments.length for the no-argument check.
  ok(...args: Parameters<AssertFn>): void {
    assert(...args);
  },
  equal: looseEqual,
  notEqual: looseNotEqual,
  deepEqual: looseDeepEqual,
  notDeepEqual: looseNotDeepEqual,
});

Object.assign(strict, {
  ...sharedAssertions,
  Assert,
  AssertionError,
  ok,
  strict,
  equal: strictEqual,
  notEqual: notStrictEqual,
  deepEqual: deepStrictEqual,
  notDeepEqual: notDeepStrictEqual,
});

export default Object.assign(assert, {
  ...sharedAssertions,
  Assert,
  AssertionError,
  ok,
  strict,
  equal,
  notEqual,
  deepEqual,
  notDeepEqual,
});
