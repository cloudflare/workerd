// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Tests of `import defer` and `import.defer()`. Most follow Node.js's tests of the feature, whose
// names they give. Every module under test pushes its name onto globalThis.evaluated when it
// evaluates.
import defer * as deferredEval from 'deferred-eval';
import defer * as tree from 'tree';
import * as nonDeferred from 'tree-with-defer';
import defer * as shared from 'shared';
import defer * as tla from 'tla';
import defer * as cjs from 'cjs';
import defer * as json from 'stub.json' with { type: 'json' };
import * as jsonEager from 'stub.json' with { type: 'json' };
import defer * as text from 'text.txt';
import defer * as lazyCjs from 'lazy-cjs';
import defer * as ioDeferred from 'io-deferred';
import defer * as throwsDeferred from 'throws-deferred';
import defer * as cycleEntry from 'cycle-entry';
import defer * as cycleChunk from 'cycle-chunk';
import {
  deepStrictEqual,
  notStrictEqual,
  ok,
  rejects,
  strictEqual,
  throws,
} from 'node:assert';

globalThis.evaluated ??= [];

function evaluations(name) {
  return globalThis.evaluated.filter((n) => n === name).length;
}

// test-defer-import-eval
export const staticDefer = {
  test() {
    strictEqual(evaluations('deferred-eval'), 0);
    // Symbol keys don't trigger evaluation.
    strictEqual(deferredEval[Symbol.toStringTag], 'Deferred Module');
    strictEqual(evaluations('deferred-eval'), 0);
    // Reading any other key does, even one that isn't exported.
    throws(
      () => Object.defineProperty(deferredEval.prop, 'newProp', { value: 15 }),
      TypeError
    );
    strictEqual(evaluations('deferred-eval'), 1);
    strictEqual(deferredEval.foo, 42);
    strictEqual(evaluations('deferred-eval'), 1);
  },
};

// test-defer-import-with-module-tree
export const moduleTree = {
  test() {
    // A deferred module's synchronous dependencies are deferred with it.
    strictEqual(evaluations('tree'), 0);
    strictEqual(evaluations('tree-leaf'), 0);
    strictEqual(tree.bar, 64);
    deepStrictEqual(
      globalThis.evaluated.filter((n) => n.startsWith('tree')),
      ['tree-leaf', 'tree']
    );
  },
};

// test-defer-import-with-regular-import
export const regularImport = {
  test() {
    // tree-with-defer was imported eagerly, and imports shared deferred.
    strictEqual(nonDeferred.bar, 64);
    strictEqual(evaluations('shared'), 0);
    strictEqual(shared.foo, 42);
    strictEqual(evaluations('shared'), 1);
    strictEqual(nonDeferred.imported.foo, 42);
    strictEqual(evaluations('shared'), 1);
  },
};

// test-defer-import-eval-with-tla
export const topLevelAwait = {
  test() {
    // A module with top-level await is evaluated before its importer, despite `defer`.
    strictEqual(evaluations('tla'), 1);
    strictEqual(tla.foo, 42);
    strictEqual(evaluations('tla'), 1);
  },
};

// test-cjs-defer-static-import-eval
export const commonJs = {
  test() {
    strictEqual(evaluations('cjs'), 0);
    strictEqual(cjs.default.foo, 42);
    strictEqual(cjs.default.identifier, 'package-type-commonjs');
    strictEqual(evaluations('cjs'), 1);
  },
};

// test-defer-import-json-module
export const jsonModule = {
  test() {
    strictEqual(json.default.rocko, 'artischocko');
    deepStrictEqual(jsonEager.default, json.default);
  },
};

// test-defer-import-text-module
export const textModule = {
  test() {
    strictEqual(text.default, 'abc\ndef\nghi\n');
  },
};

// test-defer-import-builtin-module
export const builtinModule = {
  async test() {
    const { http } = await import('builtin-intermediate');
    notStrictEqual(http.STATUS_CODES, undefined);
    strictEqual(typeof http.createServer, 'function');
  },
};

// test-defer-dynamic-import
export const dynamicDefer = {
  async test() {
    const ns = await import.defer('dynamic');
    strictEqual(evaluations('dynamic'), 0);
    strictEqual(ns.value, 2);
    strictEqual(evaluations('dynamic'), 1);
    notStrictEqual(ns, await import('dynamic'));
    strictEqual(await import.defer('dynamic'), ns);
    strictEqual(evaluations('dynamic'), 1);
  },
};

export const dynamicAsyncDependencies = {
  async test() {
    // import.defer() evaluates the asynchronous dependency up front, but not the module itself.
    const ns = await import.defer('tla-parent');
    strictEqual(evaluations('tla-leaf'), 1);
    strictEqual(evaluations('tla-parent'), 0);
    strictEqual(ns.value, 3);
    strictEqual(evaluations('tla-parent'), 1);
  },
};

export const requireInDeferredModule = {
  test() {
    let drained = false;
    queueMicrotask(() => {
      drained = true;
    });
    // V8 evaluates lazy-cjs here, and its require() runs inside that evaluation, so it must not
    // drain the microtask queue.
    strictEqual(lazyCjs.default.value, 4);
    strictEqual(drained, false);
  },
};

// I/O at a module's top level works only when the module is evaluated within a request.
export const deferredEvaluationInRequest = {
  test() {
    // V8 evaluates io-deferred here, within this request, so its top-level timer is allowed.
    ok(ioDeferred.timer !== undefined);
  },
};

export const eagerEvaluationOutsideRequest = {
  async test() {
    // import() evaluates the same module outside the request, where the timer is refused.
    await rejects(import('io-eager'), /global scope/);
  },
};

export const asyncDependencyOutsideRequest = {
  async test() {
    // So does import.defer() for the asynchronous dependency it evaluates up front.
    await rejects(import.defer('io-tla-parent'), /global scope/);
  },
};

export const deferredEvaluationError = {
  test() {
    throws(() => throwsDeferred.value, /boom/);
    // The module stays errored.
    throws(() => throwsDeferred.value, /boom/);
  },
};

// A deferred module evaluated in a request dynamically imports a module that was linked with it
// and statically imports it back.
export const dynamicImportOfLinkedCycle = {
  async test() {
    strictEqual(cycleEntry.a, 1);
    const chunk = await cycleEntry.chunk;
    strictEqual(chunk.b, 2);
    strictEqual(cycleChunk.b, 2);
  },
};

// While entry evaluates, the importer imports a graph that reaches entry through a module linked
// with it: the chunk itself, or a dependency of a newly linked chunk.
export const dynamicImportOfLinkedCycleDuringEvaluation = {
  async test() {
    await import('linked-cycle-entry');
    const importer = await import('linked-cycle-importer');
    strictEqual(await importer.chunk, await import('linked-cycle-chunk'));
    strictEqual((await importer.fresh).c, 3);
  },
};

// The same graphs reached by require(), which cannot wait for entry to finish evaluating.
export const requireOfGraphReachingEvaluatingModule = {
  async test() {
    for (const name of ['require-linked-cycle', 'require-fresh-cycle']) {
      await rejects(import(`${name}-entry`), {
        name: 'Error',
        message: new RegExp(
          `^Circular dependency when resolving module: .*${name}-esm$`
        ),
      });
    }
  },
};
