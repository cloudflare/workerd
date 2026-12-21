// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

import { nodeJsCompatV2 } from 'which-impl';

// The globals every Worker has.
export const kNames = [
  'setTimeout',
  'clearTimeout',
  'setInterval',
  'clearInterval',
  'queueMicrotask',
];

// The globals only nodejs_compat_v2 adds.
export const kImmediateNames = ['setImmediate', 'clearImmediate'];

export const kInstalledNames = nodeJsCompatV2
  ? [...kNames, ...kImmediateNames]
  : kNames;

export const kIllegalInvocation =
  'Illegal invocation: function called with incorrect `this` reference. ' +
  'See https://developers.cloudflare.com/workers/observability/errors/' +
  '#illegal-invocation-errors for details.';

// The message of the TypeError JSG throws for a missing or unconvertible
// first argument.
export function notOfType(name, type) {
  return (
    `Failed to execute '${name}' on 'ServiceWorkerGlobalScope': ` +
    `parameter 1 is not of type '${type}'.`
  );
}

// 'none' for a missing property, else its kind and attributes, such as
// 'datawec' for a writable, enumerable, configurable data property.
export function attributesOf(object, key) {
  const descriptor = Object.getOwnPropertyDescriptor(object, key);
  if (descriptor === undefined) return 'none';
  return [
    'value' in descriptor ? 'data' : 'accessor',
    descriptor.writable ? 'w' : '',
    descriptor.enumerable ? 'e' : '',
    descriptor.configurable ? 'c' : '',
  ].join('');
}

export function catching(fn) {
  try {
    fn();
  } catch (error) {
    return error;
  }
  throw new Error('did not throw');
}

export function noop() {}

// A callback that records its receiver and arguments on each call, and a
// promise of the first call's.
export function recorder() {
  const calls = [];
  const { promise, resolve } = Promise.withResolvers();
  function callback(...args) {
    calls.push({ self: this, args });
    resolve({ self: this, args });
  }
  return { calls, called: promise, callback };
}

// Resolves once a timer of `delay` milliseconds, set now, fires: after every
// timer set before it with a delay no greater.
export function afterTimer(delay = 0) {
  return new Promise((resolve) => setTimeout(resolve, delay));
}

// Valid arguments for each global, and how to undo what a call with them did.
export const kValidCall = {
  setTimeout: { args: [noop, 1000], undo: (id) => clearTimeout(id) },
  clearTimeout: { args: [0], undo: noop },
  setInterval: { args: [noop, 1000], undo: (id) => clearInterval(id) },
  clearInterval: { args: [0], undo: noop },
  queueMicrotask: { args: [noop], undo: noop },
  setImmediate: {
    args: [noop],
    undo: (immediate) => clearImmediate(immediate),
  },
  clearImmediate: { args: [null], undo: noop },
};
