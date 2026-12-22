// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Shared by more than one behavior module: how a test describes what it got,
// how it compares a table of outcomes, listing every mismatch at once, and
// how each test is kept from leaking work into the next.

import { AssertionError } from 'node:assert';
import { RpcPromise, RpcProperty, RpcStub } from 'cloudflare:workers';
import { takeSeen } from 'fixtures';

// Every unhandled rejection in the isolate, callees' included, described.
// The listener is installed when the module loads, because a rejection is
// only reported if a listener exists when it happens. It prevents the
// default, so the runtime doesn't log them; isolated() fails a test that
// leaves one behind.
const unhandledRejections = [];
addEventListener('unhandledrejection', (event) => {
  event.preventDefault();
  unhandledRejections.push(describeError(event.reason));
});
export function takeUnhandledRejections() {
  return unhandledRejections.splice(0);
}

// Waits until the runtime has reported every rejection that has already
// happened as unhandled or not. It reports them once the microtask queue
// drains, which a round trip to the callee waits for.
export async function flushUnhandledRejections(env) {
  await env.ENTRY.number();
}

// Promises a test started without awaiting them, such as a call only
// pipelined on, marked handled. isolated() waits for them after the test, so
// their calls and reads finish, and record what they ran in `seen`, before
// the next test starts. Returns `promise`, to pipeline on.
const strays = [];
export function awaitAtEnd(promise) {
  strays.push(promise.catch(() => {}));
  return promise;
}

// Wraps a test so that it starts from a clean `seen`, and so that the calls
// it started without awaiting finish before the next test, which fails it if
// it left an unhandled rejection.
export function isolated(test) {
  if (typeof test?.test !== 'function') {
    throw new TypeError('isolated() takes a test');
  }
  return {
    async test(controller, env, ctx) {
      takeSeen();
      takeUnhandledRejections();
      try {
        await test.test(controller, env, ctx);
      } finally {
        await Promise.all(strays.splice(0));
      }
      await flushUnhandledRejections(env);
      checkRows('isolated', [
        [
          'unhandled rejections the test left',
          takeUnhandledRejections().join('; '),
          '',
        ],
      ]);
    },
  };
}

// A short description of a value, naming the RPC client types, so a table
// can list the expected outcome as a string. It reads no property that a
// stub would send over RPC.
export function describeValue(value) {
  if (value instanceof RpcStub) return 'RpcStub';
  if (value instanceof RpcPromise) return 'RpcPromise';
  if (value instanceof RpcProperty) return 'RpcProperty';
  if (value === undefined) return 'undefined';
  if (typeof value === 'function') return 'function';
  if (typeof value === 'symbol') return String(value);
  if (Array.isArray(value)) return `[${value.map(describeValue).join(', ')}]`;
  if (value instanceof Map) return `Map(${value.size})`;
  if (value instanceof Promise) return 'Promise';
  if (value !== null && typeof value === 'object') {
    const prototype = Object.getPrototypeOf(value);
    const entries = Object.entries(value).map(
      ([key, v]) => `${key}: ${describeValue(v)}`
    );
    const prefix = prototype === Object.prototype ? '' : 'non-plain ';
    return `${prefix}{${entries.join(', ')}}`;
  }
  return JSON.stringify(value);
}

export function describeError(error) {
  if (!(error instanceof Error)) {
    return `throws non-Error ${describeValue(error)}`;
  }
  // An internal error's message names a random reference; keep its shape.
  const message = error.message.replace(/reference = \w+/, 'reference = *');
  return `${error.name}: ${message}`;
}

// The outcome of awaiting what `thunk` returns: an RpcProperty or RpcPromise
// returned from it is awaited, which for an RpcProperty sends a property
// read. It calls then() itself rather than leave it to `await`, which calls
// it a microtask later: without unhandled_rejection_after_microtask_checkpoint
// an RpcPromise that rejects as it is made would be reported as an unhandled
// rejection first (`unhandledRejections` pins that).
export async function outcomeOf(thunk) {
  try {
    const value = thunk();
    if (value instanceof RpcPromise || value instanceof RpcProperty) {
      return describeValue(await value.then((result) => result));
    }
    return describeValue(await value);
  } catch (error) {
    return describeError(error);
  }
}

// The outcome of calling `thunk`, without awaiting what it returns. A
// returned promise of any kind is marked handled, so that a test can
// describe a call that rejects without an unhandled rejection, and awaited
// after the test (awaitAtEnd()).
export function syncOutcomeOf(thunk) {
  try {
    const value = thunk();
    if (value instanceof RpcPromise || value instanceof Promise) {
      awaitAtEnd(value);
    }
    return describeValue(value);
  } catch (error) {
    return `throws ${describeError(error)}`;
  }
}

// The error that `thunk`'s result rejects with, or that it throws.
export async function caught(thunk) {
  try {
    await thunk();
  } catch (error) {
    return error;
  }
  throw new AssertionError({ message: 'expected a rejection' });
}

// Compares rows of [label, actual, expected] and lists every mismatch in one
// failure. `actual` and `expected` are compared with ===.
export function checkRows(title, rows) {
  const failures = [];
  for (const [label, actual, expected] of rows) {
    if (actual !== expected) {
      failures.push(
        `${title}: ${label}\n` +
          `    expected: ${expected}\n` +
          `    actual:   ${actual}`
      );
    }
  }
  if (failures.length > 0) {
    throw new AssertionError({ message: '\n' + failures.join('\n') });
  }
}

// Runs each [label, thunk, expected] row through outcomeOf() and compares.
export async function checkOutcomes(title, rows) {
  const results = [];
  for (const [label, thunk, expected] of rows) {
    results.push([label, await outcomeOf(thunk), expected]);
  }
  checkRows(title, results);
}

// Runs each [label, thunk, expected] row through syncOutcomeOf() and compares.
export function checkSyncOutcomes(title, rows) {
  checkRows(
    title,
    rows.map(([label, thunk, expected]) => [
      label,
      syncOutcomeOf(thunk),
      expected,
    ])
  );
}

// How many microtasks run before `thenable` settles, counted from the call.
// V8 runs microtasks in a fixed order, so the count is deterministic, and it
// pins how many jobs awaiting each kind of thenable takes.
export async function ticksToSettle(thenable) {
  let ticks = 0;
  let done = false;
  const spin = () => {
    if (done) return;
    ticks++;
    queueMicrotask(spin);
  };
  queueMicrotask(spin);
  try {
    await thenable;
  } catch {
    // Only the timing matters.
  }
  done = true;
  return ticks;
}

// The messages the client produces.
export const kStubDisposed = 'Error: RPC stub used after being disposed.';
export const kPromiseDisposed = 'Error: RPC promise used after being disposed.';
export const kCanceled =
  'AbortError: The RPC call was canceled because its promise was disposed.';
export const kTooDeep =
  'TypeError: RPC pipelined property path is too deep (max 64).';
export function notImplemented(name) {
  return `TypeError: The RPC receiver does not implement the method "${name}".`;
}
export function notAFunction(path) {
  return `TypeError: "${path}" is not a function.`;
}
