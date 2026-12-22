// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Shared by more than one behavior module.

import { ok, strictEqual } from 'node:assert';
import {
  DurableObject,
  WorkerEntrypoint,
  WorkflowEntrypoint,
} from 'cloudflare:workers';

// Each class, the name JSG's errors give it (its C++ name), which is also its
// prototype's Symbol.toStringTag, the type its `ctx` must have, and the class
// of the `ctx` the suite gives it (ctxFor()), as util.inspect() and the
// serializer name it.
export const kClasses = [
  {
    ctor: WorkerEntrypoint,
    name: 'WorkerEntrypoint',
    cppName: 'WorkerEntrypoint',
    ctxType: 'Object',
    ctxClass: 'ExecutionContext',
  },
  {
    ctor: DurableObject,
    name: 'DurableObject',
    cppName: 'DurableObjectBase',
    ctxType: 'DurableObjectState',
    ctxClass: 'DurableObjectState',
  },
  {
    ctor: WorkflowEntrypoint,
    name: 'WorkflowEntrypoint',
    cppName: 'WorkflowEntrypoint',
    ctxType: 'ExecutionContext',
    ctxClass: 'ExecutionContext',
  },
];

export function find(name) {
  return kClasses.find((entry) => entry.name === name);
}

// A `ctx` that each class accepts: the request's ExecutionContext for the
// stateless ones, and for DurableObject the DurableObjectState that the
// suite's Durable Object passes in (see dispatch.js).
export function ctxFor(entry, ctx, state) {
  return entry.name === 'DurableObject' ? state : ctx;
}

// A property descriptor's attributes as a short string: its kind ('data'
// or 'accessor'), then w, e and c for writable, enumerable and
// configurable.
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

// What `fn` throws, or undefined.
export function caught(fn) {
  try {
    fn();
  } catch (error) {
    return error;
  }
  return undefined;
}

// Asserts `fn` throws a TypeError of this realm with exactly `message`,
// and returns it.
export function throwsTypeError(fn, message) {
  const error = caught(fn);
  ok(error instanceof TypeError, `expected a TypeError, got ${error}`);
  strictEqual(Object.getPrototypeOf(error), TypeError.prototype);
  strictEqual(error.message, message);
  return error;
}

// The frames of an error's stack: its lines after the first.
export function framesOf(error) {
  return error.stack.split('\n').slice(1);
}

// Whether a stack frame is one of the per-isolate bootstrap's.
export function isBootstrapFrame(frame) {
  return frame.includes('workerd:per-isolate/');
}

// JSG's error for a constructor called without `new`.
export function notConstructedMessage(entry) {
  return (
    `Failed to construct '${entry.cppName}': Please use the 'new' operator, ` +
    'this object constructor cannot be called as a function.'
  );
}

// JSG's error for argument `index` (1-based) of the wrong type.
export function wrongTypeMessage(entry, index, type) {
  return (
    `Failed to construct '${entry.cppName}': constructor parameter ${index} ` +
    `is not of type '${type}'.`
  );
}

// The DataCloneError message for an object of the class named `name`, from
// structuredClone(), Durable Object storage and JS RPC alike.
export function cloneErrorMessage(name) {
  return (
    `Could not serialize object of type "${name}". This type does not ` +
    'support serialization.'
  );
}

// Asserts structuredClone(value) throws a DataCloneError naming the class
// `name`.
export function throwsCloneError(value, name) {
  const error = caught(() => structuredClone(value));
  ok(error instanceof DOMException, String(error));
  strictEqual(error.name, 'DataCloneError');
  strictEqual(error.message, cloneErrorMessage(name));
}
