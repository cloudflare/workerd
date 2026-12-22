// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Shared by more than one behavior module: how a test sends an arbitrary
// path, how it describes what came back, and the messages the server uses.

import { AssertionError } from 'node:assert';
import { RpcStub } from 'cloudflare:workers';

// The property `name` of a stub, a service binding, a Durable Object stub or
// an RpcProperty, as the server sees it: an RpcProperty naming it, even when
// the client object has a member of that name (fetch, dup, constructor,
// toString, then, ...). The wildcard property only answers names that are
// found nowhere on the object or its prototype chain, so this hides the chain
// for the lookup. It answers only string names that are not array indices,
// so for a symbol or a name like '0' it gives undefined.
export function raw(object, name) {
  const prototype = Object.getPrototypeOf(object);
  Object.setPrototypeOf(object, null);
  try {
    return object[name];
  } finally {
    Object.setPrototypeOf(object, prototype);
  }
}

// The RpcProperty for `path`, below `stub`.
export function rawPath(stub, path) {
  let current = stub;
  for (const name of path) current = raw(current, name);
  return current;
}

// Short descriptions of what a call or property read gave, so a table can
// list the expected outcome as a string and a failure shows both sides.
export function describeValue(value) {
  if (value instanceof RpcStub) return 'stub';
  if (value === undefined) return 'undefined';
  if (typeof value === 'function') return 'function';
  if (Array.isArray(value)) return `[${value.map(describeValue).join(', ')}]`;
  if (value instanceof Map) return `Map(${value.size})`;
  if (value instanceof Response) return `Response ${value.status}`;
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
  if (!(error instanceof Error)) return `throws non-Error ${String(error)}`;
  return `${error.name}: ${error.message}`;
}

export async function outcomeOf(thunk) {
  try {
    const value = await thunk();
    const description = describeValue(value);
    if (value instanceof RpcStub) value[Symbol.dispose]();
    return description;
  } catch (error) {
    return describeError(error);
  }
}

// The expected outcomes.
export const value = describeValue;
export const stub = 'stub';
export function notImplemented(name) {
  return `TypeError: The RPC receiver does not implement the method "${name}".`;
}
export function reserved(name) {
  return `TypeError: '${name}' is a reserved method and cannot be called over RPC.`;
}
export function notAFunction(path) {
  return `TypeError: "${path}" is not a function.`;
}

// Runs each row of `rows` against `target` and collects every mismatch, so a
// failure lists all of them. A row is [path, op, expected], or [path, op,
// expected, args]: `op` is 'get', which awaits the property, or 'call', which
// calls it with `args` (none by default). `target` is a function returning a
// fresh stub, called once per row; the row disposes it, if it is disposable
// (a service binding is not), so a target must not hand out a stub it keeps:
// give out `stub.dup()` instead.
export async function checkTable(label, target, rows) {
  const failures = [];
  for (const [path, op, expected, args = []] of rows) {
    const root = target();
    let actual;
    try {
      const property = rawPath(root, path);
      actual = await outcomeOf(() =>
        op === 'get' ? property : property(...args)
      );
    } finally {
      root[Symbol.dispose]?.();
    }
    if (actual !== expected) {
      failures.push(
        `${label}: ${op} ${JSON.stringify(path)}\n` +
          `    expected: ${expected}\n` +
          `    actual:   ${actual}`
      );
    }
  }
  if (failures.length > 0) {
    throw new AssertionError({ message: '\n' + failures.join('\n') });
  }
}

// Rows for each name, all with the same outcome.
export function rowsFor(names, op, expected, args) {
  return names.map((name) => [[name], op, expected(name), args]);
}
