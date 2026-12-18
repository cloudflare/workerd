'use strict';
// Per-isolate bootstrap entry point.
// This script runs synchronously at context creation time,
// before any user code.

// This bootstrap script is called when a new context for an isolate is created.
// It is used to install any necessary global objects or functions that should
// be available at the global scope implemented in JavaScript/TypeScript. This
// runs before any user code is executed.
//
// There are several pseudo-globals available in this script:
// - `globalThis`: the global object of the context being initialized.
// - `nativeOps`: returns the native ops of a name (see per_isolate-env.d.ts).
//   `nativeOps('bootstrap').getCompatFlags()` among them throws until
//   main-post.ts runs (see the warning below).
// - `autogates`: an object containing autogates enabled for the context.
// - `require`: a function to load other per-isolate bootstrap scripts.
// - `module`: the commonjs-style module object for this script, used for exporting values
// - `exports`: the commonjs-style exports object for this script, used for exporting values
// - `primordials`: an object containing references to built-in methods and constructors,
//   used to prevent prototype pollution
//
// The `main` script itself does not make use of the `module` or `exports`. Anything
// set on them will be ignored. They are useful only in the other scripts that are
// loaded via `require`.
//
// Circular dependencies between bootstrap scripts are not allowed. If a circular
// dependency is detected, an error will be thrown and the context will fail to
// initialize, appearing as a startup failure. If you need to share code between
// bootstrap scripts, you can create a separate module and require it from both
// scripts.

// ***WARNING***: Nothing that runs in main.ts top-level scope should be gated
// on compat flag. The top-level scope is executed while building the zygote
// snapshot. Depending on autogates here is fine, anything that requires compat
// flag gating must be handled in main-post.ts. The same holds for the top level
// of every module main.ts loads. nativeOps('bootstrap').getCompatFlags() throws
// until main-post.ts runs, so code here may call it only in a function that
// runs later. Checking whether a global exists that only a flag installs
// depends on the flag just as much.

import type { TimersExports } from './timers';

const {
  ObjectDefineProperties,
  ObjectGetPrototypeOf,
  TypeError: TypeErrorCtor,
} = primordials;

const globalPrototype = ObjectGetPrototypeOf(globalThis) as object;

// The C++ classes of the global scope (GlobalNestedTypes), and the scripts
// that capture or extend them, such as the TypeScript Web Streams, load in
// main-post.ts: how JSG builds a class depends on the compatibility flags.

require('serialization');

// performance.now() and performance.timeOrigin, on Performance.prototype.
// main-post.ts names the getter as the flags say.
require('performance/now').install(
  nativeOps('performance').getPerformancePrototype()
);

// structuredClone() and reportError(), installed where JSG_METHOD installed
// the C++ methods they replaced, on ServiceWorkerGlobalScope.prototype, with
// the same attributes (all three true). reportError() wraps the op of
// nativeOps('util'), which user code must not reach, and rejects a missing
// argument with the C++ method's message, as the op does not.
{
  const { structuredClone } = require('structured-clone');
  const { reportError: nativeReportError } = nativeOps('util');
  const kReportErrorNoValue =
    "Failed to execute 'reportError' on 'ServiceWorkerGlobalScope': " +
    "parameter 1 is not of type 'Value'.";
  // A method, so the function has no `prototype` and is not a constructor,
  // like the JSG method it replaced. Its one named parameter gives it a
  // length of 1, as WebIDL requires.
  const { reportError } = {
    reportError(error: unknown): void {
      if (arguments.length === 0) {
        throw new TypeErrorCtor(kReportErrorNoValue);
      }
      nativeReportError(error);
    },
  };
  ObjectDefineProperties(globalPrototype, {
    __proto__: null,
    structuredClone: {
      __proto__: null,
      configurable: true,
      enumerable: true,
      writable: true,
      value: structuredClone,
    },
    reportError: {
      __proto__: null,
      configurable: true,
      enumerable: true,
      writable: true,
      value: reportError,
    },
  });
}

// setTimeout(), clearTimeout(), setInterval(), clearInterval() and
// queueMicrotask() replace the C++ methods, which global-scope.h then leaves
// out. Installed where JSG_METHOD installs those, in its order and with the
// same attributes whatever the flags: on the global scope's prototype, with
// all three true. main-post.ts gives them the lengths the flags call for, and
// installs setImmediate() and clearImmediate(), which only nodejs_compat_v2
// provides.
if (autogates['ts-timers']) {
  const {
    setTimeout,
    clearTimeout,
    setInterval,
    clearInterval,
    queueMicrotask,
  }: TimersExports = require('timers');
  ObjectDefineProperties(globalPrototype, {
    __proto__: null,
    setTimeout: {
      __proto__: null,
      configurable: true,
      enumerable: true,
      writable: true,
      value: setTimeout,
    },
    clearTimeout: {
      __proto__: null,
      configurable: true,
      enumerable: true,
      writable: true,
      value: clearTimeout,
    },
    setInterval: {
      __proto__: null,
      configurable: true,
      enumerable: true,
      writable: true,
      value: setInterval,
    },
    clearInterval: {
      __proto__: null,
      configurable: true,
      enumerable: true,
      writable: true,
      value: clearInterval,
    },
    queueMicrotask: {
      __proto__: null,
      configurable: true,
      enumerable: true,
      writable: true,
      value: queueMicrotask,
    },
  });
}

ObjectDefineProperties(globalThis, {
  __proto__: null,
  self: {
    __proto__: null,
    configurable: true,
    enumerable: true,
    writable: true,
    value: globalThis,
  },
  // The origin is unknown, so `origin` is "null", the serialization of an
  // opaque origin
  // (https://html.spec.whatwg.org/multipage/browsers.html#concept-origin-opaque).
  // It is read-only, but configurable, so user code can still redefine it.
  origin: {
    __proto__: null,
    configurable: true,
    enumerable: true,
    writable: false,
    value: 'null',
  },
});

// `crypto`, `scheduler`, `performance`, `caches` and `Cloudflare` are lazy
// data properties of the global, writable, configurable and enumerable, as
// JSG_LAZY_INSTANCE_PROPERTY defined them. native-globals.ts creates each
// value when its global is first read, except under the ts-scheduler and
// ts-cloudflare-global autogates, where the TypeScript scheduler
// (scheduler.ts) and Cloudflare (cloudflare-global.ts) replace the C++ ones.
// CacheStorage does not support startup snapshots, so `caches` must stay
// lazy. The others stay lazy so that a Worker that never reads them does not
// pay for them, at startup or in its snapshot.
const { defineLazyDataProperty } = nativeOps('bootstrap');
const schedulerModule = autogates['ts-scheduler']
  ? 'scheduler'
  : 'native-globals';
const cloudflareModule = autogates['ts-cloudflare-global']
  ? 'cloudflare-global'
  : 'native-globals';
defineLazyDataProperty(globalThis, 'crypto', 'native-globals', true);
defineLazyDataProperty(globalThis, 'scheduler', schedulerModule, true);
defineLazyDataProperty(globalThis, 'performance', 'native-globals', true);
defineLazyDataProperty(globalThis, 'caches', 'native-globals', true);
defineLazyDataProperty(globalThis, 'Cloudflare', cloudflareModule, true);
