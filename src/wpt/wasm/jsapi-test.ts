// Copyright (c) 2017-2022 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

import { type TestRunnerConfig } from 'harness/harness';

const typeReflection = {
  comment:
    'V8 does not ship the WebAssembly type reflection proposal (WebAssembly.Function, type() and the minimum descriptor field)',
  expectedFailures: true,
} as const;

const esmIntegration = {
  comment:
    'The harness evaluates test files as scripts, so import() and import.source() of the .wasm resources fail with "Referring module not found in the registry"',
  expectedFailures: true,
} as const;

export default {
  'assertions.js': {
    comment: 'Helper script loaded by other tests',
    omittedTests: true,
  },
  'bad-imports.js': {
    comment: 'Helper script loaded by other tests',
    omittedTests: true,
  },
  'constructor/compile.any.js': {
    comment:
      'WebAssembly.compile() and instantiate() of bytes finish on a V8 foreground task, which workerd only runs when other work wakes the isolate, so these promises never settle (https://github.com/cloudflare/workerd/issues/7930)',
    disabledTests: [
      'Branding',
      'Empty buffer',
      'Invalid code',
      'Result type',
      'Stray argument',
      'Changing the buffer',
    ],
  },
  'constructor/instantiate-bad-imports.any.js': {
    comment:
      'WebAssembly.compile() and instantiate() of bytes finish on a V8 foreground task, which workerd only runs when other work wakes the isolate, so these promises never settle (https://github.com/cloudflare/workerd/issues/7930)',
    disabledTests: [/^WebAssembly\.instantiate\(buffer\): /],
  },
  'constructor/instantiate.any.js': {
    comment:
      'WebAssembly.compile() and instantiate() of bytes finish on a V8 foreground task, which workerd only runs when other work wakes the isolate, so these promises never settle (https://github.com/cloudflare/workerd/issues/7930)',
    disabledTests: [
      'Branding',
      /: BufferSource argument$/,
      'Synchronous options handling: Buffer argument',
      'Empty buffer',
      'Invalid code',
      'Changing the buffer',
    ],
  },
  'constructor/multi-value.any.js': {
    comment:
      'WebAssembly.compile() and instantiate() of bytes finish on a V8 foreground task, which workerd only runs when other work wakes the isolate, so these promises never settle (https://github.com/cloudflare/workerd/issues/7930)',
    disabledTests: true,
  },
  'constructor/toStringTag.any.js': {},
  'constructor/validate.any.js': {},
  'custom-descriptors/configure-all.tentative.any.js': {
    comment:
      'V8 does not enable the WebAssembly custom descriptors proposal (--wasm-custom-descriptors) by default',
    disabledTests: true,
  },
  'custom-descriptors/prototype.tentative.any.js': {
    comment:
      'V8 does not enable the WebAssembly custom descriptors proposal (--wasm-custom-descriptors) by default',
    disabledTests: true,
  },
  'error-interfaces-no-symbol-tostringtag.js': {},
  'esm-integration/exports.tentative.any.js': esmIntegration,
  'esm-integration/global-exports-live-bindings.tentative.any.js':
    esmIntegration,
  'esm-integration/global-exports.tentative.any.js': esmIntegration,
  'esm-integration/js-wasm-cycle.tentative.any.js': esmIntegration,
  'esm-integration/mutable-global-sharing.tentative.any.js': esmIntegration,
  'esm-integration/namespace-import.tentative.any.js': esmIntegration,
  'esm-integration/namespace-instance.tentative.any.js': esmIntegration,
  'esm-integration/reserved-import-names.tentative.any.js': esmIntegration,
  'esm-integration/resolve-export.tentative.any.js': esmIntegration,
  'esm-integration/source-phase-string-builtins.tentative.any.js':
    esmIntegration,
  'esm-integration/source-phase-string-constants.tentative.any.js':
    esmIntegration,
  'esm-integration/source-phase.tentative.any.js': esmIntegration,
  'esm-integration/string-builtins.tentative.any.js': esmIntegration,
  'esm-integration/string-constants.tentative.any.js': esmIntegration,
  'esm-integration/v128-tdz.tentative.any.js': esmIntegration,
  'esm-integration/wasm-import-wasm-export.tentative.any.js': esmIntegration,
  'exception/basic.tentative.any.js': {
    comment:
      'WebAssembly.compile() and instantiate() of bytes finish on a V8 foreground task, which workerd only runs when other work wakes the isolate, so these promises never settle (https://github.com/cloudflare/workerd/issues/7930)',
    disabledTests: true,
  },
  'exception/constructor.tentative.any.js': {},
  'exception/getArg.tentative.any.js': {},
  'exception/identity.tentative.any.js': {},
  'exception/is.tentative.any.js': {},
  'exception/toString.tentative.any.js': {},
  'function/call.tentative.any.js': typeReflection,
  'function/constructor.tentative.any.js': typeReflection,
  'function/table.tentative.any.js': typeReflection,
  'function/type.tentative.any.js': typeReflection,
  'functions/helper.js': {
    comment: 'Helper script loaded by other tests',
    omittedTests: true,
  },
  'gc/casts.tentative.any.js': {},
  'gc/exported-object.tentative.any.js': {
    comment:
      'V8 throws TypeError ("WebAssembly objects are opaque") on property/prototype operations and JSON.stringify returns undefined for exported Wasm GC objects',
    expectedFailures: [
      'property assignment (non-strict mode)',
      'Reflect.set with receiver',
      'defineProperty',
      'delete (strict mode)',
      'delete (non-strict mode)',
      'setPrototypeOf',
      'preventExtensions',
      'sealing',
      'freezing',
      'JSON.stringify',
    ],
  },
  'gc/i31.tentative.any.js': {},
  'global/constructor.any.js': {},
  'global/toString.any.js': {},
  'global/type.tentative.any.js': typeReflection,
  'global/value-get-set.any.js': {},
  'global/valueOf.any.js': {},
  'idlharness.any.js': {
    comment:
      'idl_test setup compiles /wasm/incrementer.wasm in a promise continuation, where workerd disallows Wasm code generation; where allowed, the compile would never settle (https://github.com/cloudflare/workerd/issues/7930)',
    expectedFailures: ['idl_test setup'],
  },
  'instance/constructor-bad-imports.any.js': {},
  'instance/constructor-caching.any.js': {},
  'instance/constructor.any.js': {},
  'instance/exports.any.js': {},
  'instance/toString.any.js': {},
  'instanceTestFactory.js': {
    comment: 'Helper script loaded by other tests',
    omittedTests: true,
  },
  'interface.any.js': {},
  'js-string/basic.any.js': {},
  'js-string/constants.any.js': {},
  'js-string/imports.any.js': {},
  'js-string/polyfill.js': {
    comment: 'Helper script loaded by other tests',
    omittedTests: true,
  },
  'jspi/js-promise-integration.any.js': {
    comment:
      'Compiles a module in a promise continuation, where workerd disallows Wasm code generation',
    expectedFailures: ['Suspending with mismatched args and via Proxy'],
  },
  'jspi/notraps.any.js': {},
  'jspi/rejects.any.js': {},
  'jspi/testharness-additions.js': {
    comment: 'Helper script loaded by other tests',
    omittedTests: true,
  },
  'memory/assertions.js': {
    comment: 'Helper script loaded by other tests',
    omittedTests: true,
  },
  'memory/buffer.any.js': {},
  'memory/constructor-shared.tentative.any.js': {},
  'memory/constructor-types.tentative.any.js': typeReflection,
  'memory/constructor.any.js': {},
  'memory/grow.any.js': {},
  'memory/to-fixed-length-buffer-shared.any.js': {},
  'memory/to-fixed-length-buffer.any.js': {},
  'memory/to-resizable-buffer-shared.any.js': {},
  'memory/to-resizable-buffer.any.js': {},
  'memory/toString.any.js': {},
  'memory/type.tentative.any.js': typeReflection,
  'module/constructor.any.js': {},
  'module/customSections.any.js': {},
  'module/exports.any.js': {},
  'module/imports.any.js': {},
  'module/moduleSource.tentative.any.js': {},
  'module/toString.any.js': {},
  'prototypes.any.js': {},
  'table/assertions.js': {
    comment: 'Helper script loaded by other tests',
    omittedTests: true,
  },
  'table/constructor-types.tentative.any.js': typeReflection,
  'table/constructor.any.js': {},
  'table/get-set.any.js': {},
  'table/grow.any.js': {},
  'table/length.any.js': {},
  'table/toString.any.js': {},
  'table/type.tentative.any.js': typeReflection,
  'tag/constructor.tentative.any.js': {},
  'tag/identity.tentative.any.js': {
    comment:
      'WebAssembly.compile() and instantiate() of bytes finish on a V8 foreground task, which workerd only runs when other work wakes the isolate, so these promises never settle (https://github.com/cloudflare/workerd/issues/7930)',
    disabledTests: true,
  },
  'tag/toString.tentative.any.js': {},
  'tag/type.tentative.any.js': typeReflection,
  'wasm-module-builder.js': {
    comment: 'Helper script loaded by other tests',
    omittedTests: true,
  },
} satisfies TestRunnerConfig;
