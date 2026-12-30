// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// The checks the alarm handler runs on the AlarmInvocationInfo it is given,
// on the first run and on the retry. Each takes the info and the run's
// record (main.js), and throws if the info is not as AGENTS.md specifies.

import { deepStrictEqual, ok, rejects, strictEqual, throws } from 'node:assert';

// The keys of the info, in order.
const kNames = ['scheduledTime', 'retryCount', 'isRetry'];

function values(info, run) {
  strictEqual(info.scheduledTime, run.scheduledTime);
  strictEqual(info.retryCount, run.retryCount);
  strictEqual(info.isRetry, run.retryCount > 0);
  if (run.first !== undefined) ok(info !== run.first);
}

function ownKeys(info) {
  deepStrictEqual(Reflect.ownKeys(info), kNames);
  deepStrictEqual(Object.keys(info), kNames);
}

// Each attribute is a read-only, enumerable, configurable data property of an
// extensible object, so a handler can add properties to its info.
function descriptors(info) {
  for (const name of kNames) {
    const descriptor = Object.getOwnPropertyDescriptor(info, name);
    ok('value' in descriptor, `${name} is a data property`);
    strictEqual(descriptor.writable, false, name);
    strictEqual(descriptor.enumerable, true, name);
    strictEqual(descriptor.configurable, true, name);
  }
  strictEqual(Object.isExtensible(info), true);
  info.added = 1;
  strictEqual(info.added, 1);
  delete info.added;
}

// Modules are strict code, so assigning a read-only property throws.
function readOnly(info, run) {
  for (const name of kNames) {
    throws(() => {
      info[name] = 0;
    }, TypeError);
  }
  values(info, run);
}

function json(info, run) {
  strictEqual(
    JSON.stringify(info),
    JSON.stringify({
      scheduledTime: run.scheduledTime,
      retryCount: run.retryCount,
      isRetry: run.retryCount > 0,
    })
  );
}

// No global names the class, and user code can't construct one through an
// instance's constructor.
function notAGlobal(info) {
  strictEqual('AlarmInvocationInfo' in globalThis, false);
  throws(() => new info.constructor(), {
    name: 'TypeError',
    message: 'Illegal constructor',
  });
}

// The info is an instance of a class named AlarmInvocationInfo. The class
// name is a contract: the Python SDK converts an object whose constructor is
// named Object into a dict (python_from_rpc() in
// src/pyodide/internal/workers-api/src/workers/_workers.py).
function constructorName(info) {
  strictEqual(info.constructor.name, 'AlarmInvocationInfo');
  strictEqual(Object.getPrototypeOf(info) === Object.prototype, false);
}

// The cell runs the implementation it means to: the C++ class's constructor
// is native code.
function implementation(info, run) {
  strictEqual(
    Function.prototype.toString
      .call(info.constructor)
      .includes('[native code]'),
    !run.usingTsImpl
  );
}

// The prototype has the tag and the marker JSG puts on a C++ class's
// prototype. JSG sets the tag only under set_tostring_tag, which `run.tagged`
// says.
function toStringTag(info, run) {
  strictEqual(
    Object.prototype.toString.call(info),
    run.tagged ? '[object AlarmInvocationInfo]' : '[object Object]'
  );
  strictEqual(Symbol.for('cloudflare:internal-class') in info, true);
}

// The info can't be cloned, stored or sent over RPC. Both implementations
// must refuse alike: a Worker that came to rely on cloning under the
// autogate would break when the autogate is turned off.
function clone(info) {
  throws(() => structuredClone(info), { name: 'DataCloneError' });
}

// storage.put() throws rather than rejecting with the C++ info, so each call
// is wrapped in an async function, which turns either into a rejection.
async function storage(info, run) {
  await rejects(async () => run.storage.put('info', info), {
    name: 'DataCloneError',
  });
}

async function rpc(info, run) {
  await rejects(async () => run.sink.accept(info), { name: 'DataCloneError' });
}

// The one difference in cloning: the serializer reads the TypeScript info's
// uncloneable mark only while its prototype is neither Object.prototype nor
// null, so a handler that sets its prototype to Object.prototype can clone
// it. The C++ info can't be cloned whatever its prototype. The prototype is
// restored, so that the checks after this one see the info unchanged.
function cloneWithObjectPrototype(info, run) {
  const prototype = Object.getPrototypeOf(info);
  Object.setPrototypeOf(info, Object.prototype);
  try {
    if (run.usingTsImpl) {
      deepStrictEqual(structuredClone(info), { ...info });
    } else {
      throws(() => structuredClone(info), { name: 'DataCloneError' });
    }
  } finally {
    Object.setPrototypeOf(info, prototype);
  }
}

export const checks = [
  implementation,
  values,
  ownKeys,
  descriptors,
  readOnly,
  json,
  notAGlobal,
  constructorName,
  toStringTag,
  clone,
  storage,
  rpc,
  cloneWithObjectPrototype,
];
