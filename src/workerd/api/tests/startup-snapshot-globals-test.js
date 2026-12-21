// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Top-level code that touches the globals that depend on V8's flags, which V8 leaves out of a
// startup snapshot unless told to keep them (--snapshot-flag-dependent-globals, set in
// jsg/setup.c++): Error.stackTraceLimit, WebAssembly, SharedArrayBuffer, the Iterator helpers
// behind shipped flags and Temporal. Also the globals the runtime
// defines in ways a snapshot must carry: process and Buffer, and the lazy MessageChannel and
// MessagePort. One service per case: MODE selects the case's top-level behaviour, and each case
// reports what its Worker sees at request time. The runner asserts the reports of the group of
// cases its config runs (startup-snapshot-globals-<group>-test.wd-test). Under the startup-snapshot
// autogate every service here goes through the zygote; without it they are plain Workers and the
// same assertions hold with snapshotUsed false.

import { deepStrictEqual, ok, strictEqual } from 'node:assert';
import { env } from 'cloudflare:workers';
// Whether a Worker was started from a startup snapshot is asked at request time: at module scope
// the answer would be the zygote's and be baked into the snapshot.
import unsafe from 'workerd:unsafe';

const MODE = env.MODE;

const WASM_EMPTY_MODULE = new Uint8Array([0, 97, 115, 109, 1, 0, 0, 0]);
// Exports f(), which returns 42.
const WASM_ANSWER_MODULE_BASE64 =
  'AGFzbQEAAAABBQFgAAF/AwIBAAcFAQFmAAAKBgEEAEEqCw==';
let inlineInstance;
const topLevel = {};

switch (MODE) {
  case 'runner':
  case 'control':
    topLevel.stackIsString = typeof new Error('probe').stack === 'string';
    break;
  case 'stl-set':
    Error.stackTraceLimit = 50;
    break;
  case 'stl-save-raise-restore': {
    // Effect's import-time probe: raise the limit, look at a stack, put the limit back.
    const saved = Error.stackTraceLimit;
    Error.stackTraceLimit = 2;
    topLevel.probeStackIsString = typeof new Error('probe').stack === 'string';
    Error.stackTraceLimit = saved;
    break;
  }
  case 'stl-delete':
    delete Error.stackTraceLimit;
    break;
  case 'stl-nonconfigurable':
    Object.defineProperty(Error, 'stackTraceLimit', {
      value: 5,
      configurable: false,
    });
    break;
  case 'error-frozen':
    Object.freeze(Error);
    break;
  case 'iter-assign':
    Iterator.concat = () => 1;
    break;
  case 'iter-define':
    Object.defineProperty(Iterator.prototype, 'join', {
      value() {
        return 'polyfill';
      },
      writable: true,
      configurable: true,
    });
    break;
  case 'wasm-probe':
    topLevel.wasmType = typeof WebAssembly;
    break;
  case 'wasm-assign':
    globalThis.WebAssembly = {};
    break;
  case 'iter-polyfill':
    // A polyfill that finds the real one.
    if (typeof Iterator.prototype.join !== 'function') {
      Iterator.prototype.join = () => 'polyfill';
    }
    break;
  case 'wasm-use':
    topLevel.valid = WebAssembly.validate(WASM_EMPTY_MODULE);
    break;
  // A snapshot cannot carry a WebAssembly object, so a zygote is refused one.
  // A Worker that carries its module as base64, as a bundler's output may. Compiling it needs
  // allow_eval_during_startup.
  case 'wasm-inline':
    inlineInstance = new WebAssembly.Instance(
      new WebAssembly.Module(
        Uint8Array.from(atob(WASM_ANSWER_MODULE_BASE64), (c) => c.charCodeAt(0))
      )
    );
    break;
  // UnsafeEval compiles through V8's API, which does not ask the embedder, so it refuses in a
  // zygote itself.
  case 'wasm-unsafe-eval':
    inlineInstance = new WebAssembly.Instance(
      env.UNSAFE_EVAL.newWasmModule(
        Uint8Array.from(atob(WASM_ANSWER_MODULE_BASE64), (c) => c.charCodeAt(0))
      )
    );
    break;
  case 'wasm-unsafe-eval-kept':
    globalThis.keptModule = env.UNSAFE_EVAL.newWasmModule(
      Uint8Array.from(atob(WASM_ANSWER_MODULE_BASE64), (c) => c.charCodeAt(0))
    );
    break;
  case 'wasm-memory':
    globalThis.memory = new WebAssembly.Memory({ initial: 1 });
    break;
  case 'wasm-memory-caught':
    try {
      globalThis.memory = new WebAssembly.Memory({ initial: 1 });
    } catch (e) {
      topLevel.error = e.message;
    }
    break;
  case 'sab-probe':
    topLevel.sabType = typeof SharedArrayBuffer;
    break;
  case 'wasm-delete':
    // Hardening code that removes globals.
    delete globalThis.WebAssembly;
    delete Iterator.concat;
    break;
  case 'temporal-probe':
  case 'temporal-on-probe':
    topLevel.temporalType = typeof Temporal;
    break;
  case 'temporal-polyfill':
    globalThis.Temporal = { polyfill: true };
    break;
  case 'temporal-on-control':
    break;
  case 'quota-exceeded-error-polyfill':
    globalThis.QuotaExceededError = { polyfill: true };
    break;
  case 'date-frozen':
    Object.freeze(Date.prototype);
    break;
  // The process and Buffer globals of nodejs_compat_v2 are lazy data properties of the global,
  // which the per-isolate bootstrap defines (main-post.ts). What the top level assigns or reads
  // replaces one with a data property, which the snapshot carries as part of the global.
  case 'process-assign':
    globalThis.process = { custom: 'process' };
    break;
  case 'buffer-assign':
    globalThis.Buffer = { custom: 'Buffer' };
    break;
  case 'process-env':
    process.env.FROM_TOP_LEVEL = 'yes';
    break;
  case 'process-stdout':
    topLevel.stdoutWritable = typeof process.stdout.write;
    break;
  case 'empty-typed-array':
    // A typed array over an ArrayBuffer of its own has an off-heap backing store, of zero bytes
    // here, which the snapshot carries like any other.
    globalThis.emptyBytes = new Uint8Array(new ArrayBuffer(0));
    globalThis.someBytes = new Uint8Array(new ArrayBuffer(4)).fill(7);
    break;
  // The MessageChannel and MessagePort globals are lazy data properties, which load their module
  // when first read (src/per_isolate/main.ts). Left unread, they are still lazy in the snapshot.
  case 'message-channel':
    break;
  case 'message-channel-read':
    topLevel.messageChannelType = typeof MessageChannel;
    break;
  default:
    throw new Error(`unknown MODE ${MODE}`);
}

function report() {
  const desc = Object.getOwnPropertyDescriptor(Error, 'stackTraceLimit');
  return {
    mode: MODE,
    snapshotUsed: unsafe.startedFromStartupSnapshot(),
    topLevel,
    stackTraceLimit:
      desc === undefined
        ? null
        : {
            value: desc.value,
            writable: desc.writable,
            enumerable: desc.enumerable,
            configurable: desc.configurable,
          },
    errorFrozen: Object.isFrozen(Error),
    dateFrozen: Object.isFrozen(Date.prototype),
    temporal:
      globalThis.Temporal?.polyfill === true
        ? 'polyfill'
        : typeof globalThis.Temporal,
    toTemporalInstant: typeof Date.prototype.toTemporalInstant,
    quotaExceededError:
      globalThis.QuotaExceededError?.polyfill === true
        ? 'polyfill'
        : typeof globalThis.QuotaExceededError,
    processCustom: globalThis.process?.custom ?? null,
    bufferCustom: globalThis.Buffer?.custom ?? null,
    processEnv: globalThis.process?.env?.FROM_TOP_LEVEL ?? null,
    typedArrays:
      globalThis.emptyBytes === undefined
        ? null
        : {
            emptyLength: globalThis.emptyBytes.length,
            emptyBufferLength: globalThis.emptyBytes.buffer.byteLength,
            some: [...globalThis.someBytes],
          },
    types: {
      WebAssembly: typeof WebAssembly,
      SharedArrayBuffer: typeof SharedArrayBuffer,
      concat: typeof Iterator.concat,
      join: typeof Iterator.prototype.join,
    },
    concat: MODE === 'iter-assign' ? Iterator.concat() : undefined,
    join: [1, 2].values().join(),
    wasmValidates:
      typeof globalThis.WebAssembly?.validate === 'function'
        ? WebAssembly.validate(WASM_EMPTY_MODULE)
        : null,
    // A request may not compile a module, but it may create a memory.
    wasmPages:
      typeof globalThis.WebAssembly?.Memory === 'function'
        ? new WebAssembly.Memory({ initial: 2 }).buffer.byteLength / 65536
        : null,
    inlineAnswer:
      inlineInstance === undefined ? null : inlineInstance.exports.f(),
    keptModule: globalThis.keptModule !== undefined,
    memoryPages:
      globalThis.memory === undefined
        ? null
        : globalThis.memory.buffer.byteLength / 65536,
  };
}

const V8_DEFAULT = {
  value: 10,
  writable: true,
  enumerable: true,
  configurable: true,
};
const NATIVE_TYPES = {
  WebAssembly: 'object',
  SharedArrayBuffer: 'function',
  concat: 'function',
  join: 'function',
};

// The classes the globals hold must be the restored context's: the ones node:worker_threads gets
// from cloudflare-internal:messagechannel, extending its EventTarget.
async function reportMessageChannel() {
  const workerThreads = await import('node:worker_threads');
  const { port1, port2 } = new MessageChannel();
  const received = new Promise((resolve) => {
    port2.onmessage = (event) => resolve(event.data);
  });
  port1.postMessage('ping');
  const data = await received;
  port1.close();
  port2.close();
  return {
    sameAsWorkerThreads:
      MessageChannel === workerThreads.MessageChannel &&
      MessagePort === workerThreads.MessagePort,
    extendsEventTarget:
      Object.getPrototypeOf(MessagePort) === EventTarget &&
      port1 instanceof EventTarget,
    received: data,
  };
}

async function fetch() {
  const r = report();
  if (MODE.startsWith('message-channel')) {
    r.messageChannel = await reportMessageChannel();
  }
  return Response.json(r);
}

const MESSAGE_CHANNEL_WORKS = {
  sameAsWorkerThreads: true,
  extendsEventTarget: true,
  received: 'ping',
};

async function test(ctrl, env) {
  // The runner went through the same pipeline as the cases: whether it was started from a
  // snapshot says whether the pipeline is on in this variant.
  const pipelineOn = unsafe.startedFromStartupSnapshot();

  // Cases whose top level the zygote can run: started from the snapshot when the pipeline is on.
  // First those that touch the globals that depend on V8's flags, in two groups, then those that
  // touch the runtime's globals.
  const transferableV8 = {
    control(r) {
      deepStrictEqual(r.stackTraceLimit, V8_DEFAULT);
      strictEqual(r.topLevel.stackIsString, true);
      deepStrictEqual(r.types, NATIVE_TYPES);
      strictEqual(r.join, '1,2');
      strictEqual(r.wasmValidates, true);
      strictEqual(r.wasmPages, 2);
    },
    'stl-set'(r) {
      deepStrictEqual(r.stackTraceLimit, { ...V8_DEFAULT, value: 50 });
    },
    'stl-save-raise-restore'(r) {
      deepStrictEqual(r.stackTraceLimit, V8_DEFAULT);
      strictEqual(r.topLevel.probeStackIsString, true);
    },
    'stl-delete'(r) {
      strictEqual(r.stackTraceLimit, null);
    },
    'wasm-delete'(r) {
      deepStrictEqual(r.types, {
        ...NATIVE_TYPES,
        WebAssembly: 'undefined',
        concat: 'undefined',
      });
    },
    // Without the temporal flag Temporal is absent in the zygote as in a normal context.
    'temporal-probe'(r) {
      strictEqual(r.topLevel.temporalType, 'undefined');
      strictEqual(r.temporal, 'undefined');
      strictEqual(r.toTemporalInstant, 'undefined');
    },
    'temporal-on-control'(r) {
      strictEqual(r.temporal, 'object');
      strictEqual(r.toTemporalInstant, 'function');
    },
    // V8 installs its own QuotaExceededError, which the zygote's context removed before the top
    // level ran; removing it again on restore would remove the polyfill.
    'quota-exceeded-error-polyfill'(r) {
      strictEqual(r.quotaExceededError, 'polyfill');
    },
  };
  const transferableRuntime = {
    'process-assign'(r) {
      strictEqual(r.processCustom, 'process');
    },
    'buffer-assign'(r) {
      strictEqual(r.bufferCustom, 'Buffer');
    },
    // Reading `process` evaluates the process object's module, which the zygote can run; its
    // stdio streams are built on first access.
    'process-env'(r) {
      strictEqual(r.processEnv, 'yes');
    },
    // Building a stdio stream evaluates the fs stream modules, whose module scope reaches
    // UrlUtil, a Rust JSG resource (src/rust/api/url.rs) that transfers as a stateless type.
    'process-stdout'(r) {
      strictEqual(r.topLevel.stdoutWritable, 'function');
    },
    'empty-typed-array'(r) {
      deepStrictEqual(r.typedArrays, {
        emptyLength: 0,
        emptyBufferLength: 0,
        some: [7, 7, 7, 7],
      });
    },
    'message-channel'(r) {
      deepStrictEqual(r.messageChannel, MESSAGE_CHANNEL_WORKS);
    },
    'message-channel-read'(r) {
      strictEqual(r.topLevel.messageChannelType, 'function');
      deepStrictEqual(r.messageChannel, MESSAGE_CHANNEL_WORKS);
    },
  };
  // Top levels that use or redefine those globals.
  const transferableV8Uses = {
    'stl-nonconfigurable'(r) {
      deepStrictEqual(r.stackTraceLimit, {
        ...V8_DEFAULT,
        value: 5,
        configurable: false,
      });
    },
    'error-frozen'(r) {
      strictEqual(r.errorFrozen, true);
      deepStrictEqual(r.stackTraceLimit, {
        ...V8_DEFAULT,
        writable: false,
        configurable: false,
      });
    },
    'iter-assign'(r) {
      strictEqual(r.concat, 1);
    },
    'iter-define'(r) {
      strictEqual(r.join, 'polyfill');
    },
    'iter-polyfill'(r) {
      strictEqual(r.join, '1,2');
      deepStrictEqual(r.types, NATIVE_TYPES);
    },
    'wasm-probe'(r) {
      strictEqual(r.topLevel.wasmType, 'object');
      deepStrictEqual(r.types, NATIVE_TYPES);
    },
    'wasm-assign'(r) {
      strictEqual(r.types.WebAssembly, 'object');
      strictEqual(r.wasmValidates, null);
    },
    'wasm-use'(r) {
      strictEqual(r.topLevel.valid, true);
      strictEqual(r.wasmPages, 2);
    },
    'sab-probe'(r) {
      strictEqual(r.topLevel.sabType, 'function');
      deepStrictEqual(r.types, NATIVE_TYPES);
    },
    'temporal-polyfill'(r) {
      strictEqual(r.temporal, 'polyfill');
    },
    // Reading Temporal builds it: the snapshot carries the built one.
    'temporal-on-probe'(r) {
      strictEqual(r.topLevel.temporalType, 'object');
      strictEqual(r.temporal, 'object');
      strictEqual(r.toTemporalInstant, 'function');
    },
    'date-frozen'(r) {
      strictEqual(r.dateFrozen, true);
    },
  };
  // Cases whose top level fails the zygote: always started as plain Workers, which run the top
  // level themselves.
  const fallback = {
    'wasm-inline'(r) {
      strictEqual(r.inlineAnswer, 42);
    },
    'wasm-unsafe-eval'(r) {
      strictEqual(r.inlineAnswer, 42);
    },
    'wasm-unsafe-eval-kept'(r) {
      strictEqual(r.keptModule, true);
    },
    'wasm-memory'(r) {
      strictEqual(r.memoryPages, 1);
    },
    // Catching the zygote's error does not get the Worker a snapshot.
    'wasm-memory-caught'(r) {
      strictEqual(r.topLevel.error, undefined);
      strictEqual(r.memoryPages, 1);
    },
  };

  const run = async (name, expectedSnapshotUsed, check) => {
    const response = await env[name].fetch('http://case/');
    const r = await response.json();
    strictEqual(r.mode, name);
    strictEqual(r.snapshotUsed, expectedSnapshotUsed, `${name}: snapshotUsed`);
    ok(r.errorFrozen === (name === 'error-frozen'), `${name}: Error frozen`);
    check(r);
  };
  // Each config runs one group, and has a service for each of its cases: GROUP names the group.
  const groups = {
    'transferable-v8': [transferableV8, pipelineOn],
    'transferable-v8-uses': [transferableV8Uses, pipelineOn],
    'transferable-runtime': [transferableRuntime, pipelineOn],
    fallback: [fallback, false],
  };
  ok(Object.hasOwn(groups, env.GROUP), `unknown GROUP ${env.GROUP}`);
  const [cases, expectedSnapshotUsed] = groups[env.GROUP];
  for (const [name, check] of Object.entries(cases)) {
    await run(name, expectedSnapshotUsed, check);
  }
}

// Only the runner has a test handler: workerd test runs test() of every service that exports one.
export default MODE === 'runner' ? { fetch, test } : { fetch };
