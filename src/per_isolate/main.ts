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

require('serialization');

// performance.now() and performance.timeOrigin, on Performance.prototype.
// main-post.ts names the getter as the flags say.
require('performance/now').install(
  nativeOps('performance').getPerformancePrototype()
);

if (autogates['ts-web-streams']) {
  require('webstreams/installer').installWebStreams();
}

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

// The TypeScript scheduler replaces the C++ one, which global-scope.h then
// leaves out. Defined as JSG_LAZY_INSTANCE_PROPERTY defines it: an own lazy
// data property of the global with all three attributes true, an ordinary
// data property once read. The module loads on that first read.
if (autogates['ts-scheduler']) {
  nativeOps('bootstrap').defineLazyDataProperty(
    globalThis,
    'scheduler',
    'scheduler',
    true
  );
}

// The `Cloudflare` global is the object cloudflare-global.ts makes, which
// replaces the C++ one that global-scope.h then leaves out. It is a lazy data
// property of the global, as JSG_LAZY_INSTANCE_PROPERTY defines the C++ one:
// the module loads when it is first read, after main-post.ts has run and
// possibly after user code, so it may read the compatibility flags as it
// loads but nothing user code can replace.
if (autogates['ts-cloudflare-global']) {
  nativeOps('bootstrap').defineLazyDataProperty(
    globalThis,
    'Cloudflare',
    'cloudflare-global',
    true
  );
}
