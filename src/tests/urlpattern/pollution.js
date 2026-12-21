// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// What user changes to builtins reach: RegExp.prototype.exec, and setters
// on Object.prototype and Array.prototype named like the results'
// members.

import { strictEqual, deepStrictEqual, ok } from 'node:assert';
import { urlPatternStandard } from 'which-impl';

function withSetters(proto, names, f) {
  const log = [];
  for (const name of names) {
    Object.defineProperty(proto, name, {
      set() {
        log.push(name);
      },
      configurable: true,
    });
  }
  try {
    return [f(), log];
  } finally {
    for (const name of names) Reflect.deleteProperty(proto, name);
  }
}

export const regExpExecIsNotCalled = {
  test() {
    const exec = RegExp.prototype.exec;
    let calls = 0;
    RegExp.prototype.exec = function (...args) {
      calls++;
      return exec.apply(this, args);
    };
    const counts = [];
    try {
      const pattern = new URLPattern({ pathname: '/:a', hostname: 'x' });
      ok(pattern.exec({ pathname: '/y', hostname: 'x' }) !== null);
      counts.push(calls);
      ok(pattern.test({ pathname: '/y', hostname: 'x' }));
      counts.push(calls);
      ok(pattern.test('https://x/y'));
      counts.push(calls);
    } finally {
      RegExp.prototype.exec = exec;
    }
    // Matching uses the builtin exec, whatever the parser.
    deepStrictEqual(counts, [0, 0, 0]);
  },
};

// Compiling a protocol pattern that needs a RegExp, the standard parser asks
// it whether it matches each special scheme, through the current
// RegExp.prototype.exec. What that returns decides how the pathname
// compiles, and what it throws escapes the constructor. The default `*` and
// an exact protocol need no RegExp.
export const constructionCallsPatchedExecForProtocol = {
  test() {
    const exec = RegExp.prototype.exec;
    let calls = 0;
    let pattern;
    RegExp.prototype.exec = function () {
      calls++;
      return null;
    };
    try {
      new URLPattern({ pathname: '/:x' });
      new URLPattern({ protocol: 'https', pathname: '/:x' });
      strictEqual(calls, 0);
      pattern = new URLPattern({ protocol: 'http{s}?', pathname: '/:x' });
    } finally {
      RegExp.prototype.exec = exec;
    }
    const input = { protocol: 'https', pathname: '/a/b' };
    if (urlPatternStandard) {
      // No match for any of the six special schemes, so the pathname
      // compiled as an opaque path's, where `:x` matches a '/'.
      strictEqual(calls, 6);
      strictEqual(pattern.test(input), true);
    } else {
      strictEqual(calls, 0);
      strictEqual(pattern.test(input), false);
    }
    strictEqual(
      new URLPattern({ protocol: 'http{s}?', pathname: '/:x' }).test(input),
      false
    );

    const error = new Error('from exec');
    RegExp.prototype.exec = function () {
      throw error;
    };
    let thrown;
    try {
      new URLPattern({ protocol: 'http{s}?', pathname: '/:x' });
    } catch (e) {
      thrown = e;
    } finally {
      RegExp.prototype.exec = exec;
    }
    strictEqual(thrown, urlPatternStandard ? error : undefined);
  },
};

export const groupsIgnoreObjectPrototypeSetters = {
  test() {
    // One named group, four (more than the implementation writes as a
    // literal), and a wildcard's numbered group, which every component of
    // that pattern has. A counter, not a log array: a '0' setter on
    // Object.prototype would take the log's pushes.
    for (const [pattern, input, names] of [
      [{ pathname: '/:a' }, { pathname: '/x' }, ['a']],
      [
        { pathname: '/:a/:b/:c/:d' },
        { pathname: '/1/2/3/4' },
        ['a', 'b', 'c', 'd'],
      ],
      [{ pathname: '*' }, { pathname: '/x' }, ['0']],
    ]) {
      let calls = 0;
      for (const name of names) {
        Object.defineProperty(Object.prototype, name, {
          set() {
            calls++;
          },
          configurable: true,
        });
      }
      let groups;
      try {
        groups = new URLPattern(pattern).exec(input).pathname.groups;
      } finally {
        for (const name of names) {
          Reflect.deleteProperty(Object.prototype, name);
        }
      }
      // Groups are defined, not assigned.
      for (const name of names) {
        ok(Object.hasOwn(groups, name), name);
      }
      strictEqual(calls, 0);
    }
  },
};

export const resultsIgnoreObjectPrototypeSetters = {
  test() {
    const [result, log] = withSetters(
      Object.prototype,
      ['pathname', 'inputs', 'input', 'groups'],
      () => new URLPattern({ pathname: '/:a' }).exec({ pathname: '/x' })
    );
    // Results, their components and the init's copy are object literals,
    // which define their members.
    deepStrictEqual(log, []);
    ok(Object.hasOwn(result, 'pathname'));
    ok(Object.hasOwn(result.pathname, 'groups'));
    ok(Object.hasOwn(result.inputs[0], 'pathname'));
  },
};

export const inputsIgnoreArrayPrototypeSetters = {
  test() {
    const [result, log] = withSetters(Array.prototype, ['0', '1'], () =>
      new URLPattern({}).exec('/x', 'https://a/')
    );
    deepStrictEqual(log, []);
    deepStrictEqual(result.inputs, ['/x', 'https://a/']);
  },
};
