// Copyright (c) 2017-2022 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0
//
// Copyright Joyent, Inc. and other Node contributors.
//
// Permission is hereby granted, free of charge, to any person obtaining a
// copy of this software and associated documentation files (the
// "Software"), to deal in the Software without restriction, including
// without limitation the rights to use, copy, modify, merge, publish,
// distribute, sublicense, and/or sell copies of the Software, and to permit
// persons to whom the Software is furnished to do so, subject to the
// following conditions:
//
// The above copyright notice and this permission notice shall be included
// in all copies or substantial portions of the Software.
//
// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS
// OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
// MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN
// NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM,
// DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT ORs
// OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE
// USE OR OTHER DEALINGS IN THE SOFTWARE.

import {
  deepEqual,
  deepStrictEqual,
  doesNotMatch,
  doesNotReject,
  doesNotThrow,
  equal,
  fail,
  ifError,
  match,
  notDeepEqual,
  notDeepStrictEqual,
  notEqual,
  notStrictEqual,
  ok,
  partialDeepStrictEqual,
  rejects,
  strictEqual,
  throws,
  Assert,
  AssertionError,
} from 'node:assert';

import { mock, MockTracker } from 'node:test';
import util from 'node:util';

import { default as assert } from 'node:assert';
import { default as strictAssert } from 'node:assert/strict';

const _strictEqualMessageStart = 'Expected values to be strictly equal:\n';
const start = 'Expected values to be strictly deep-equal:';
const actExp = '+ actual - expected';
const looseEquality =
  Cloudflare.compatibilityFlags['node_assert_loose_equality'];

// The trimmed message deepEqual() gives for a mismatch: the
// deepStrictEqual() one, or under node_assert_loose_equality the loose one
// built from its `+ actual` and `- expected` lines.
function deepEqualMessage(strictMessage) {
  if (!looseEquality) return strictMessage;
  return [
    'Expected values to be loosely deep-equal:',
    strictMessage[2].slice(2),
    'should loosely deep-equal',
    strictMessage[3].slice(2),
  ];
}

export const test_ok = {
  test(ctrl, env, ctx) {
    // truthy values just work
    [true, 1, [], {}, 'hello'].forEach(ok);
    [true, 1, [], {}, 'hello'].forEach(assert);
    [true, 1, [], {}, 'hello'].forEach((val) => {
      doesNotThrow(() => ok(val));
    });

    // falsy values throw
    [false, 0, '', undefined, NaN, null].forEach((val) => {
      throws(() => ok(val), { name: 'AssertionError' });
    });

    // falsy values throw
    [false, 0, '', undefined, NaN, null].forEach((val) => {
      throws(() => ok(val, 'message'), { message: 'message' });
    });
  },
};

export const test_equal = {
  test(ctrl, env, ctx) {
    const sameObject = { a: 1 };
    [
      { a: 1, b: 1 },
      { a: 1, b: 2, fails: true },
      { a: 1, b: 2, fails: true, message: 'boom' },
      { a: 'a', b: 'a' },
      { a: sameObject, b: sameObject },
    ].forEach(({ a, b, fails, message }) => {
      if (!fails) {
        equal(a, b);
        strictEqual(a, b);
        if (message) {
          throws(() => notEqual(a, b, message), { message });
          throws(() => notStrictEqual(a, b, message), { message });
        } else {
          throws(() => notEqual(a, b), { name: 'AssertionError' });
          throws(() => notStrictEqual(a, b), { name: 'AssertionError' });
        }
      } else {
        notEqual(a, b);
        notStrictEqual(a, b);
        if (message) {
          throws(() => equal(a, b, message), { message });
          throws(() => strictEqual(a, b, message), { message });
        } else {
          throws(() => equal(a, b), { name: 'AssertionError' });
          throws(() => strictEqual(a, b), { name: 'AssertionError' });
        }
      }
    });
  },
};

export const test_fail = {
  test(ctrl, env, ctx) {
    throws(() => fail('boom'), { message: 'boom' });
    throws(() => ifError('boom'));
    throws(() => ifError(false));
    doesNotThrow(() => ifError(null));
    doesNotThrow(() => ifError(undefined));
  },
};

export const test_rejects = {
  async test(ctrl, env, ctx) {
    await rejects(Promise.reject(new Error('boom')), { message: 'boom' });
    await doesNotReject(Promise.resolve(1));
  },
};

export const test_matching = {
  test(ctrl, env, ctx) {
    match('hello', /hello/);
    throws(() => match('hello', /not/), { name: 'AssertionError' });
    doesNotMatch('hello', /not/);
    throws(() => doesNotMatch('hello', /hello/), { name: 'AssertionError' });
  },
};

export const test_deep_equal = {
  test(ctrl, env, ctx) {
    const a = {
      b: [
        {
          c: new Uint8Array([1, 2, 3]),
          d: false,
          e: 'hello',
        },
      ],
    };
    const b = {
      b: [
        {
          c: new Uint8Array([1, 2, 3]),
          d: false,
          e: 'hello',
        },
      ],
    };
    deepEqual(a, b);
    deepStrictEqual(a, b);
    b.b[0].c[0] = 4;
    notDeepEqual(a, b);
    notDeepStrictEqual(a, b);
  },
};

export const test_deep_equal_null_prototype = {
  test(ctrl, env, ctx) {
    const nullProto = (props) => Object.assign(Object.create(null), props);
    const sym = Symbol('s');
    deepStrictEqual(nullProto({ a: 1 }), nullProto({ a: 1 }));
    deepEqual(nullProto({ a: 1 }), nullProto({ a: 1 }));
    deepStrictEqual(nullProto({ [sym]: 1 }), nullProto({ [sym]: 1 }));
    notDeepStrictEqual(nullProto({ a: 1 }), nullProto({ a: 2 }));
    notDeepEqual(nullProto({ a: 1 }), nullProto({ a: 2 }));
    throws(
      () => deepStrictEqual(nullProto({ a: 1 }), nullProto({ a: 2 })),
      AssertionError
    );
    throws(
      () => notDeepStrictEqual(nullProto({ a: 1 }), nullProto({ a: 1 })),
      AssertionError
    );

    partialDeepStrictEqual(
      nullProto({ a: 1, [sym]: 1 }),
      nullProto({ [sym]: 1 })
    );
    throws(
      () =>
        partialDeepStrictEqual(
          nullProto({ [sym]: 1 }),
          nullProto({ [sym]: 2 })
        ),
      AssertionError
    );
  },
};

export const test_deep_equal_errors = {
  test(ctrl, env, ctx) {
    const a = {
      b: [
        {
          c: new Uint8Array([1, 2, 3]),
          d: false,
          e: 'hello',
        },
      ],
    };
    const b = {
      b: [
        {
          c: new Uint8Array([1, 2, 4]),
          d: true,
          e: 'hello',
        },
      ],
    };

    {
      const expectedError = [
        `Expected values to be strictly deep-equal:`,
        `+ actual - expected`,
        `+ { b: [ { c: Uint8Array(3) [ 1, 2, 3 ], d: false, e: 'hello' } ] }`,
        `- { b: [ { c: Uint8Array(3) [ 1, 2, 4 ], d: true, e: 'hello' } ] }`,
      ];
      throws(
        () => deepEqual(a, b),
        (err) => {
          assert(err instanceof AssertionError);
          deepStrictEqual(
            trimMessage(err.message),
            deepEqualMessage(expectedError)
          );
          return true;
        }
      );
      throws(
        () => deepStrictEqual(a, b),
        (err) => {
          assert(err instanceof AssertionError);
          deepEqual(trimMessage(err.message), expectedError);
          return true;
        }
      );
    }

    // Fix one value, message updates
    b.b[0].c[2] = 3;

    {
      const expectedError = [
        `Expected values to be strictly deep-equal:`,
        `+ actual - expected`,
        `+ { b: [ { c: Uint8Array(3) [ 1, 2, 3 ], d: false, e: 'hello' } ] }`,
        `- { b: [ { c: Uint8Array(3) [ 1, 2, 3 ], d: true, e: 'hello' } ] }`,
      ];
      throws(
        () => deepEqual(a, b),
        (err) => {
          assert(err instanceof AssertionError);
          deepStrictEqual(
            trimMessage(err.message),
            deepEqualMessage(expectedError)
          );
          return true;
        }
      );
      throws(
        () => deepStrictEqual(a, b),
        (err) => {
          assert(err instanceof AssertionError);
          deepEqual(trimMessage(err.message), expectedError);
          return true;
        }
      );
    }
  },
};

export const test_check_proxies = {
  test() {
    const arrProxy = new Proxy([1, 2], {});
    deepStrictEqual(arrProxy, [1, 2]);
    const defaultMsgStartFull = `${start}\n${actExp}`;
    const tmp = util.inspect.defaultOptions;
    util.inspect.defaultOptions = { showProxy: true };
    throws(() => deepStrictEqual(arrProxy, [1, 2, 3]), {
      message:
        `${defaultMsgStartFull}\n\n` + '+ Proxy([ 1, 2 ])\n' + '- [ 1, 2, 3 ]',
    });
    util.inspect.defaultOptions = tmp;

    const invalidTrap = new Proxy([1, 2, 3], {
      ownKeys() {
        return [];
      },
    });
    throws(() => deepStrictEqual(invalidTrap, [1, 2, 3]), {
      name: 'TypeError',
      message: "'ownKeys' on proxy: trap result did not include 'length'",
    });
  },
};

export const test_partial_deep_strict_equal = {
  test(ctrl, env, ctx) {
    // Test basic object partial equality
    const actual = { a: 1, b: 2, c: 3 };
    const expected = { a: 1, b: 2 };
    partialDeepStrictEqual(actual, expected);

    // Test nested object partial equality
    const actualNested = {
      x: { y: { z: 1 } },
      a: 'hello',
      extra: 'should be ignored',
    };
    const expectedNested = { x: { y: { z: 1 } } };
    partialDeepStrictEqual(actualNested, expectedNested);

    // Test array partial equality
    const actualArray = [1, 2, 3, 4, 5];
    const expectedArray = [1, 2, 3];
    partialDeepStrictEqual(actualArray, expectedArray);

    // Test Set partial equality
    const actualSet = new Set([1, 2, 3, 4]);
    const expectedSet = new Set([1, 2]);
    partialDeepStrictEqual(actualSet, expectedSet);

    // Test Map partial equality
    const actualMap = new Map([
      ['a', 1],
      ['b', 2],
      ['c', 3],
    ]);
    const expectedMap = new Map([
      ['a', 1],
      ['b', 2],
    ]);
    partialDeepStrictEqual(actualMap, expectedMap);

    // Test Date objects
    const date1 = new Date('2023-01-01');
    const date2 = new Date('2023-01-01');
    partialDeepStrictEqual(date1, date2);

    // Test RegExp objects
    const regex1 = /test/gi;
    const regex2 = /test/gi;
    partialDeepStrictEqual(regex1, regex2);

    // Test Error objects
    const error1 = new Error('Test error');
    const error2 = new Error('Test error');
    partialDeepStrictEqual(error1, error2);

    // Test circular references - simple self-reference
    const circularObj1 = { a: 1, b: 2 };
    circularObj1.self = circularObj1;
    const circularObj2 = { a: 1 };
    circularObj2.self = circularObj2;
    partialDeepStrictEqual(circularObj1, circularObj2);

    // Test circular references - mutual references
    const objA = { name: 'A', value: 1 };
    const objB = { name: 'B', ref: objA };
    objA.ref = objB;
    const objC = { name: 'A' };
    const objD = { name: 'B', ref: objC };
    objC.ref = objD;
    partialDeepStrictEqual(objA, objC);

    // Test mixed circular/non-circular (should still work)
    const mixedCircular = { a: 1, b: { c: 2 } };
    mixedCircular.self = mixedCircular;
    const mixedExpected = { a: 1, b: { c: 2 } };
    partialDeepStrictEqual(mixedCircular, mixedExpected);

    // Test primitive equality
    partialDeepStrictEqual(42, 42);
    partialDeepStrictEqual('hello', 'hello');
    partialDeepStrictEqual(null, null);
    partialDeepStrictEqual(undefined, undefined);

    // Test failure cases
    throws(() => partialDeepStrictEqual({ a: 1 }, { a: 2 }), AssertionError);
    throws(
      () => partialDeepStrictEqual({ a: 1 }, { a: 1, b: 2 }),
      AssertionError
    );
    throws(() => partialDeepStrictEqual([1, 2], [1, 2, 3]), AssertionError);
    throws(
      () => partialDeepStrictEqual(new Set([1, 2]), new Set([1, 2, 3])),
      AssertionError
    );
    throws(
      () =>
        partialDeepStrictEqual(new Date('2023-01-01'), new Date('2023-01-02')),
      AssertionError
    );

    // Test complex nested case
    const complexActual = {
      users: [
        { id: 1, name: 'Alice', age: 30, email: 'alice@example.com' },
        { id: 2, name: 'Bob', age: 25, email: 'bob@example.com' },
      ],
      config: {
        theme: 'dark',
        notifications: true,
        advanced: { debug: false, verbose: true },
      },
      metadata: { version: '1.0.0', timestamp: Date.now() },
    };

    const complexExpected = {
      users: [
        { id: 1, name: 'Alice' },
        { id: 2, name: 'Bob' },
      ],
      config: {
        theme: 'dark',
        advanced: { debug: false },
      },
    };

    partialDeepStrictEqual(complexActual, complexExpected);
  },
};

export const partialDeepStrictEqualInheritedBuiltins = {
  test() {
    // Objects that only inherit from a Set, Map, Date or RegExp have none of
    // their internal slots, and are compared as plain objects.
    const shapes = [
      () => new Set([1]),
      () => new Map([[1, 2]]),
      () => new Date(0),
      () => /a/g,
    ];
    for (const make of shapes) {
      const proto = make();
      partialDeepStrictEqual(
        { __proto__: proto, a: 1, b: 2 },
        { __proto__: proto, a: 1 }
      );
      throws(
        () =>
          partialDeepStrictEqual(
            { __proto__: proto, a: 1 },
            { __proto__: proto, a: 2 }
          ),
        { code: 'ERR_ASSERTION' }
      );
    }

    // Type tags are compared, not prototypes.
    partialDeepStrictEqual(
      { __proto__: new Set([1]), a: 1 },
      { __proto__: new Set([2]), a: 1 }
    );
    partialDeepStrictEqual({ __proto__: [], a: 1 }, { __proto__: [], a: 1 });
    class Point {
      constructor() {
        this.x = 1;
        this.y = 2;
      }
    }
    partialDeepStrictEqual(new Point(), { x: 1 });
    partialDeepStrictEqual({ x: 1 }, { __proto__: null, x: 1 });
    throws(
      () => partialDeepStrictEqual({ a: 1 }, { __proto__: new Set(), a: 1 }),
      { code: 'ERR_ASSERTION' }
    );
    throws(
      () => partialDeepStrictEqual({ __proto__: new Map(), a: 1 }, { a: 1 }),
      { code: 'ERR_ASSERTION' }
    );
    // The same prototype is not enough when the tags or brands differ.
    throws(
      () =>
        partialDeepStrictEqual({ a: 1, [Symbol.toStringTag]: 'X' }, { a: 1 }),
      { code: 'ERR_ASSERTION' }
    );
    throws(
      () =>
        partialDeepStrictEqual(
          (function () {
            return arguments;
          })(1),
          { 0: 1 }
        ),
      { code: 'ERR_ASSERTION' }
    );
    throws(() => partialDeepStrictEqual([1], { __proto__: Array.prototype }), {
      code: 'ERR_ASSERTION',
    });

    // A real Set, Map or ArrayBuffer does not match an object that inherits
    // from one, although their type tags are the same.
    for (const real of [new Set([1]), new Map([[1, 2]]), new ArrayBuffer(1)]) {
      throws(() => partialDeepStrictEqual({ __proto__: real }, real), {
        code: 'ERR_ASSERTION',
      });
      throws(() => partialDeepStrictEqual(real, { __proto__: real }), {
        code: 'ERR_ASSERTION',
      });
    }
  },
};

export const partialDeepStrictEqualTypedArrays = {
  test() {
    // Buffer and Uint8Array have different prototypes but the same type tag.
    partialDeepStrictEqual(new Uint8Array(0), Buffer.alloc(0));
    partialDeepStrictEqual(Buffer.alloc(0), new Uint8Array(0));
    partialDeepStrictEqual(new Uint8Array([1, 2]), Buffer.from([1, 2]));
    partialDeepStrictEqual(Buffer.from([1, 2]), new Uint8Array([1, 2]));

    // The expected bytes must appear in the actual ones in the same order.
    partialDeepStrictEqual(new Uint8Array([1, 2, 3]), new Uint8Array([1, 3]));
    partialDeepStrictEqual(new Uint8Array([1, 2, 3]), new Uint8Array([2]));
    partialDeepStrictEqual(
      new Uint8Array([9, 1, 2, 3]).subarray(1),
      new Uint8Array([9, 2]).subarray(1)
    );
    for (const [actual, expected] of [
      [new Uint8Array([1, 2, 3]), new Uint8Array([3, 1])],
      [new Uint8Array([1, 2]), new Uint8Array([1, 2, 3])],
      [new Uint8Array([1, 2]), new Uint8Array([1, 3])],
      [new Uint8Array([1, 2]), new Uint16Array([1, 2])],
      [new Uint8Array([1, 2]), [1, 2]],
      [{ 0: 1, 1: 2 }, new Uint8Array([1, 2])],
    ]) {
      throws(() => partialDeepStrictEqual(actual, expected), {
        code: 'ERR_ASSERTION',
      });
    }

    // Non-index properties of the expected value are still compared.
    const actual = new Uint8Array([1, 2]);
    actual.extra = { a: 1, b: 2 };
    const expected = new Uint8Array([2]);
    expected.extra = { a: 1 };
    partialDeepStrictEqual(actual, expected);
    expected.extra = { a: 2 };
    throws(() => partialDeepStrictEqual(actual, expected), {
      code: 'ERR_ASSERTION',
    });

    // The intrinsic tag is compared, so an own Symbol.toStringTag neither
    // makes views of different types match nor stops a subclass matching.
    const tagged = new Uint8Array([1, 2]);
    Object.defineProperty(tagged, Symbol.toStringTag, { value: 'Uint16Array' });
    throws(() => partialDeepStrictEqual(tagged, new Uint16Array([0x201])), {
      code: 'ERR_ASSERTION',
    });
    throws(() => partialDeepStrictEqual(new Uint16Array([0x201]), tagged), {
      code: 'ERR_ASSERTION',
    });
    class Custom extends Uint8Array {
      get [Symbol.toStringTag]() {
        return 'Custom';
      }
    }
    partialDeepStrictEqual(new Custom([1]), new Uint8Array([1]));
    partialDeepStrictEqual(new Uint8Array([1]), new Custom([1]));

    // DataViews only match DataViews.
    const view = (...bytes) => new DataView(new Uint8Array(bytes).buffer);
    partialDeepStrictEqual(view(1, 2, 3), view(1, 3));
    throws(() => partialDeepStrictEqual(view(1, 2), view(3)), {
      code: 'ERR_ASSERTION',
    });
    throws(() => partialDeepStrictEqual(view(1), new Uint8Array([1])), {
      code: 'ERR_ASSERTION',
    });
    throws(() => partialDeepStrictEqual(new Uint8Array([1]), view(1)), {
      code: 'ERR_ASSERTION',
    });

    // Multi-byte views are compared by their bytes, not their elements.
    partialDeepStrictEqual(new Uint16Array([1, 2, 3]), new Uint16Array([1, 3]));
    partialDeepStrictEqual(
      new Uint16Array([0x0102, 0x0304]),
      new Uint16Array([0x0401])
    );
    partialDeepStrictEqual(new Float64Array([-0]), new Float64Array([-0]));
    partialDeepStrictEqual(new Float64Array([NaN]), new Float64Array([NaN]));
    partialDeepStrictEqual(new Float32Array([-0, 1]), new Float32Array([0]));
    partialDeepStrictEqual(new Float32Array([1, NaN]), new Float32Array([NaN]));
    partialDeepStrictEqual(
      new BigInt64Array([1n, 2n]),
      new BigInt64Array([2n])
    );
    for (const [actual, expected] of [
      [new Float64Array([-0]), new Float64Array([0])],
      [new BigInt64Array([1n, 2n]), new BigInt64Array([3n])],
      [new Uint32Array([1]), new Uint32Array([1, 2])],
    ]) {
      throws(() => partialDeepStrictEqual(actual, expected), {
        code: 'ERR_ASSERTION',
      });
    }
  },
};

export const partialDeepStrictEqualArrayBuffers = {
  test() {
    const buffer = (...bytes) => new Uint8Array(bytes).buffer;
    partialDeepStrictEqual(buffer(1), buffer(1));
    partialDeepStrictEqual(buffer(1, 2, 3), buffer(1, 3));
    for (const [actual, expected] of [
      [buffer(1), buffer(2)],
      [buffer(1, 2, 3), buffer(3, 1)],
      [buffer(1), buffer(1, 2)],
      [new SharedArrayBuffer(1), new ArrayBuffer(1)],
    ]) {
      throws(() => partialDeepStrictEqual(actual, expected), {
        code: 'ERR_ASSERTION',
      });
    }

    // Their own properties are compared too.
    const actual = buffer(1);
    actual.x = 1;
    const expected = buffer(1);
    expected.x = 2;
    throws(() => partialDeepStrictEqual(actual, expected), {
      code: 'ERR_ASSERTION',
    });
  },
};

export const partialDeepStrictEqualInvalidDates = {
  test() {
    partialDeepStrictEqual(new Date(NaN), new Date(NaN));
    throws(() => partialDeepStrictEqual(new Date(NaN), new Date(0)), {
      code: 'ERR_ASSERTION',
    });
  },
};

function trimMessage(msg) {
  return msg
    .trim()
    .split('\n')
    .map((line) => line.trim())
    .filter(Boolean);
}

export const test_mocks = {
  test() {
    const fn = mock.fn(() => {});
    fn(1, 2, 3);
    strictEqual(fn.mock.callCount(), 1);
    strictEqual(fn.mock.calls[0].arguments.length, 3);
    deepStrictEqual(fn.mock.calls[0].arguments, [1, 2, 3]);

    fn.mock.mockImplementation(() => 42);
    strictEqual(fn(), 42);
    strictEqual(fn.mock.callCount(), 2);

    fn.mock.resetCalls();
    strictEqual(fn.mock.callCount(), 0);
  },
};

export const spiesOnFunction = {
  test() {
    const sum = mock.fn((arg1, arg2) => {
      return arg1 + arg2;
    });

    strictEqual(sum.mock.calls.length, 0);
    strictEqual(sum(3, 4), 7);
    strictEqual(sum.call(1000, 9, 1), 10);
    strictEqual(sum.mock.calls.length, 2);

    let call = sum.mock.calls[0];
    deepStrictEqual(call.arguments, [3, 4]);
    strictEqual(call.error, undefined);
    strictEqual(call.result, 7);
    strictEqual(call.target, undefined);
    strictEqual(call.this, undefined);

    call = sum.mock.calls[1];
    deepStrictEqual(call.arguments, [9, 1]);
    strictEqual(call.error, undefined);
    strictEqual(call.result, 10);
    strictEqual(call.target, undefined);
    strictEqual(call.this, 1000);
  },
};

export const speiesOnBoundFunction = {
  test() {
    const bound = function (arg1, arg2) {
      return this + arg1 + arg2;
    }.bind(50);
    const sum = mock.fn(bound);

    strictEqual(sum.mock.calls.length, 0);
    strictEqual(sum(3, 4), 57);
    strictEqual(sum(9, 1), 60);
    strictEqual(sum.mock.calls.length, 2);

    let call = sum.mock.calls[0];
    deepStrictEqual(call.arguments, [3, 4]);
    strictEqual(call.result, 57);
    strictEqual(call.target, undefined);
    strictEqual(call.this, undefined);

    call = sum.mock.calls[1];
    deepStrictEqual(call.arguments, [9, 1]);
    strictEqual(call.result, 60);
    strictEqual(call.target, undefined);
    strictEqual(call.this, undefined);
  },
};

export const spiesOnConstructor = {
  test() {
    class ParentClazz {
      constructor(c) {
        this.c = c;
      }
    }

    class Clazz extends ParentClazz {
      #privateValue;

      constructor(a, b) {
        super(a + b);
        this.a = a;
        this.#privateValue = b;
      }

      getPrivateValue() {
        return this.#privateValue;
      }
    }

    const ctor = mock.fn(Clazz);
    const instance = new ctor(42, 85);

    ok(instance instanceof Clazz);
    ok(instance instanceof ParentClazz);
    strictEqual(instance.a, 42);
    strictEqual(instance.getPrivateValue(), 85);
    strictEqual(instance.c, 127);
    strictEqual(ctor.mock.calls.length, 1);

    const call = ctor.mock.calls[0];

    deepStrictEqual(call.arguments, [42, 85]);
    strictEqual(call.error, undefined);
    strictEqual(call.result, instance);
    strictEqual(call.target, Clazz);
    strictEqual(call.this, instance);
  },
};

export const noopSpyCreatedByDefault = {
  test() {
    const fn = mock.fn();

    strictEqual(fn.mock.calls.length, 0);
    strictEqual(fn(3, 4), undefined);
    strictEqual(fn.mock.calls.length, 1);

    const call = fn.mock.calls[0];
    deepStrictEqual(call.arguments, [3, 4]);
    strictEqual(call.result, undefined);
    strictEqual(call.target, undefined);
    strictEqual(call.this, undefined);
  },
};

export const internalNoOpFunctionCanBeReused = {
  test() {
    const fn1 = mock.fn();
    fn1.prop = true;
    const fn2 = mock.fn();

    fn1(1);
    fn2(2);
    fn1(3);

    notStrictEqual(fn1.mock, fn2.mock);
    strictEqual(fn1.mock.calls.length, 2);
    strictEqual(fn2.mock.calls.length, 1);
    strictEqual(fn1.prop, true);
    strictEqual(fn2.prop, undefined);
  },
};

export const functionsCanBeMockedMultipleTimesAtOnce = {
  test() {
    function sum(a, b) {
      return a + b;
    }

    function difference(a, b) {
      return a - b;
    }

    function product(a, b) {
      return a * b;
    }

    const fn1 = mock.fn(sum, difference);
    const fn2 = mock.fn(sum, product);

    strictEqual(fn1(5, 3), 2);
    strictEqual(fn2(5, 3), 15);
    strictEqual(fn2(4, 2), 8);
    ok(!('mock' in sum));
    ok(!('mock' in difference));
    ok(!('mock' in product));
    notStrictEqual(fn1.mock, fn2.mock);
    strictEqual(fn1.mock.calls.length, 1);
    strictEqual(fn2.mock.calls.length, 2);
  },
};

export const internalNoopFunctionCanBeReusedAsMethods = {
  test() {
    const obj = {
      _foo: 5,
      _bar: 9,
      foo() {
        return this._foo;
      },
      bar() {
        return this._bar;
      },
    };

    mock.method(obj, 'foo');
    obj.foo.prop = true;
    mock.method(obj, 'bar');
    strictEqual(obj.foo(), 5);
    strictEqual(obj.bar(), 9);
    strictEqual(obj.bar(), 9);
    notStrictEqual(obj.foo.mock, obj.bar.mock);
    strictEqual(obj.foo.mock.calls.length, 1);
    strictEqual(obj.bar.mock.calls.length, 2);
    strictEqual(obj.foo.prop, true);
    strictEqual(obj.bar.prop, undefined);
  },
};

export const methodsCanBeMockedMultipleTimesButNotAtTheSameTime = {
  test() {
    const obj = {
      offset: 3,
      sum(a, b) {
        return this.offset + a + b;
      },
    };

    function difference(a, b) {
      return this.offset + (a - b);
    }

    function product(a, b) {
      return this.offset + a * b;
    }

    const originalSum = obj.sum;
    const fn1 = mock.method(obj, 'sum', difference);

    strictEqual(obj.sum(5, 3), 5);
    strictEqual(obj.sum(5, 1), 7);
    strictEqual(obj.sum, fn1);
    notStrictEqual(fn1.mock, undefined);
    strictEqual(originalSum.mock, undefined);
    strictEqual(difference.mock, undefined);
    strictEqual(product.mock, undefined);
    strictEqual(fn1.mock.calls.length, 2);

    const fn2 = mock.method(obj, 'sum', product);

    strictEqual(obj.sum(5, 3), 18);
    strictEqual(obj.sum, fn2);
    notStrictEqual(fn1, fn2);
    strictEqual(fn2.mock.calls.length, 1);

    obj.sum.mock.restore();
    strictEqual(obj.sum, fn1);
    obj.sum.mock.restore();
    strictEqual(obj.sum, originalSum);
    strictEqual(obj.sum.mock, undefined);
  },
};

export const spiesOnObjectMethod = {
  test() {
    const obj = {
      prop: 5,
      method(a, b) {
        return a + b + this.prop;
      },
    };

    strictEqual(obj.method(1, 3), 9);
    mock.method(obj, 'method');
    strictEqual(obj.method.mock.calls.length, 0);
    strictEqual(obj.method(1, 3), 9);

    const call = obj.method.mock.calls[0];

    deepStrictEqual(call.arguments, [1, 3]);
    strictEqual(call.result, 9);
    strictEqual(call.target, undefined);
    strictEqual(call.this, obj);

    strictEqual(obj.method.mock.restore(), undefined);
    strictEqual(obj.method(1, 3), 9);
    strictEqual(obj.method.mock, undefined);
  },
};

export const spiesOnGetter = {
  test() {
    const obj = {
      prop: 5,
      get method() {
        return this.prop;
      },
    };

    strictEqual(obj.method, 5);

    const getter = mock.method(obj, 'method', { getter: true });

    strictEqual(getter.mock.calls.length, 0);
    strictEqual(obj.method, 5);

    const call = getter.mock.calls[0];

    deepStrictEqual(call.arguments, []);
    strictEqual(call.result, 5);
    strictEqual(call.target, undefined);
    strictEqual(call.this, obj);

    strictEqual(getter.mock.restore(), undefined);
    strictEqual(obj.method, 5);
  },
};

export const spiesOnSetter = {
  test() {
    const obj = {
      prop: 100,
      set method(val) {
        this.prop = val;
      },
    };

    strictEqual(obj.prop, 100);
    obj.method = 88;
    strictEqual(obj.prop, 88);

    const setter = mock.method(obj, 'method', { setter: true });

    strictEqual(setter.mock.calls.length, 0);
    obj.method = 77;
    strictEqual(obj.prop, 77);
    strictEqual(setter.mock.calls.length, 1);

    const call = setter.mock.calls[0];

    deepStrictEqual(call.arguments, [77]);
    strictEqual(call.result, undefined);
    strictEqual(call.target, undefined);
    strictEqual(call.this, obj);

    strictEqual(setter.mock.restore(), undefined);
    strictEqual(obj.prop, 77);
    obj.method = 65;
    strictEqual(obj.prop, 65);
  },
};

export const spyFunctionsCanBeBound = {
  test() {
    const sum = mock.fn(function (arg1, arg2) {
      return this + arg1 + arg2;
    });
    const bound = sum.bind(1000);

    strictEqual(bound(9, 1), 1010);
    strictEqual(sum.mock.calls.length, 1);

    const call = sum.mock.calls[0];
    deepStrictEqual(call.arguments, [9, 1]);
    strictEqual(call.result, 1010);
    strictEqual(call.target, undefined);
    strictEqual(call.this, 1000);

    strictEqual(sum.mock.restore(), undefined);
    strictEqual(sum.bind(0)(2, 11), 13);
  },
};

export const mocksPrototypeMethodsOnAnInstance = {
  async test() {
    class Runner {
      async someTask(msg) {
        return Promise.resolve(msg);
      }

      async method(msg) {
        await this.someTask(msg);
        return msg;
      }
    }
    const msg = 'ok';
    const obj = new Runner();
    strictEqual(await obj.method(msg), msg);

    mock.method(obj, obj.someTask.name);
    strictEqual(obj.someTask.mock.calls.length, 0);

    strictEqual(await obj.method(msg), msg);

    const call = obj.someTask.mock.calls[0];

    deepStrictEqual(call.arguments, [msg]);
    strictEqual(await call.result, msg);
    strictEqual(call.target, undefined);
    strictEqual(call.this, obj);

    const obj2 = new Runner();
    // Ensure that a brand new instance is not mocked
    strictEqual(obj2.someTask.mock, undefined);

    strictEqual(obj.someTask.mock.restore(), undefined);
    strictEqual(await obj.method(msg), msg);
    strictEqual(obj.someTask.mock, undefined);
    strictEqual(Runner.prototype.someTask.mock, undefined);
  },
};

export const spiesOnAsyncStaticClassMethods = {
  async test() {
    class Runner {
      static async someTask(msg) {
        return Promise.resolve(msg);
      }

      static async method(msg) {
        await this.someTask(msg);
        return msg;
      }
    }
    const msg = 'ok';
    strictEqual(await Runner.method(msg), msg);

    mock.method(Runner, Runner.someTask.name);
    strictEqual(Runner.someTask.mock.calls.length, 0);

    strictEqual(await Runner.method(msg), msg);

    const call = Runner.someTask.mock.calls[0];

    deepStrictEqual(call.arguments, [msg]);
    strictEqual(await call.result, msg);
    strictEqual(call.target, undefined);
    strictEqual(call.this, Runner);

    strictEqual(Runner.someTask.mock.restore(), undefined);
    strictEqual(await Runner.method(msg), msg);
    strictEqual(Runner.someTask.mock, undefined);
    strictEqual(Runner.prototype.someTask, undefined);
  },
};

export const givenNullToAMockMethodItThrowsAInvalidArgumentError = {
  test() {
    throws(() => mock.method(null, {}), { code: 'ERR_INVALID_ARG_TYPE' });
  },
};

export const itShouldThrowGivenAnInexistentPropertyOnAObjectInstance = {
  test() {
    throws(() => mock.method({ abc: 0 }, 'non-existent'), {
      code: 'ERR_INVALID_ARG_VALUE',
    });
  },
};

export const spyFunctionsCanBeUsedOnClassesInheritance = {
  test() {
    // Makes sure that having a null-prototype doesn't throw our system off
    class A extends null {
      static someTask(msg) {
        return msg;
      }
      static method(msg) {
        return this.someTask(msg);
      }
    }
    class B extends A {}
    class C extends B {}

    const msg = 'ok';
    strictEqual(C.method(msg), msg);

    mock.method(C, C.someTask.name);
    strictEqual(C.someTask.mock.calls.length, 0);

    strictEqual(C.method(msg), msg);

    const call = C.someTask.mock.calls[0];

    deepStrictEqual(call.arguments, [msg]);
    strictEqual(call.result, msg);
    strictEqual(call.target, undefined);
    strictEqual(call.this, C);

    strictEqual(C.someTask.mock.restore(), undefined);
    strictEqual(C.method(msg), msg);
    strictEqual(C.someTask.mock, undefined);
  },
};

export const spyFunctionsDontAffectThePrototypeChain = {
  test() {
    class A {
      static someTask(msg) {
        return msg;
      }
    }
    class B extends A {}
    class C extends B {}

    const msg = 'ok';

    const ABeforeMockIsUnchanged = Object.getOwnPropertyDescriptor(
      A,
      A.someTask.name
    );
    const BBeforeMockIsUnchanged = Object.getOwnPropertyDescriptor(
      B,
      B.someTask.name
    );
    const CBeforeMockShouldNotHaveDesc = Object.getOwnPropertyDescriptor(
      C,
      C.someTask.name
    );

    mock.method(C, C.someTask.name);
    C.someTask(msg);
    const BAfterMockIsUnchanged = Object.getOwnPropertyDescriptor(
      B,
      B.someTask.name
    );

    const AAfterMockIsUnchanged = Object.getOwnPropertyDescriptor(
      A,
      A.someTask.name
    );
    const CAfterMockHasDescriptor = Object.getOwnPropertyDescriptor(
      C,
      C.someTask.name
    );

    strictEqual(CBeforeMockShouldNotHaveDesc, undefined);
    ok(CAfterMockHasDescriptor);

    deepStrictEqual(ABeforeMockIsUnchanged, AAfterMockIsUnchanged);
    strictEqual(BBeforeMockIsUnchanged, BAfterMockIsUnchanged);
    strictEqual(BBeforeMockIsUnchanged, undefined);

    strictEqual(C.someTask.mock.restore(), undefined);
    const CAfterRestoreKeepsDescriptor = Object.getOwnPropertyDescriptor(
      C,
      C.someTask.name
    );
    ok(CAfterRestoreKeepsDescriptor);
  },
};

export const mockedFunctionsReportThrownErrors = {
  test() {
    const testError = new Error('test error');
    const fn = mock.fn(() => {
      throw testError;
    });

    throws(fn, /test error/);
    strictEqual(fn.mock.calls.length, 1);

    const call = fn.mock.calls[0];

    deepStrictEqual(call.arguments, []);
    strictEqual(call.error, testError);
    strictEqual(call.result, undefined);
    strictEqual(call.target, undefined);
    strictEqual(call.this, undefined);
  },
};

export const mockedConstructorsReportThrownErrors = {
  test() {
    const testError = new Error('test error');
    class Clazz {
      constructor() {
        throw testError;
      }
    }

    const ctor = mock.fn(Clazz);

    throws(() => {
      new ctor();
    }, /test error/);
    strictEqual(ctor.mock.calls.length, 1);

    const call = ctor.mock.calls[0];

    deepStrictEqual(call.arguments, []);
    strictEqual(call.error, testError);
    strictEqual(call.result, undefined);
    strictEqual(call.target, Clazz);
    strictEqual(call.this, undefined);
  },
};

export const mocksAFunction = {
  test() {
    const sum = (arg1, arg2) => arg1 + arg2;
    const difference = (arg1, arg2) => arg1 - arg2;
    const fn = mock.fn(sum, difference);

    strictEqual(fn.mock.calls.length, 0);
    strictEqual(fn(3, 4), -1);
    strictEqual(fn(9, 1), 8);
    strictEqual(fn.mock.calls.length, 2);

    let call = fn.mock.calls[0];
    deepStrictEqual(call.arguments, [3, 4]);
    strictEqual(call.result, -1);
    strictEqual(call.target, undefined);
    strictEqual(call.this, undefined);

    call = fn.mock.calls[1];
    deepStrictEqual(call.arguments, [9, 1]);
    strictEqual(call.result, 8);
    strictEqual(call.target, undefined);
    strictEqual(call.this, undefined);

    strictEqual(fn.mock.restore(), undefined);
    strictEqual(fn(2, 11), 13);
  },
};

export const mocksAConstructor = {
  test() {
    class ParentClazz {
      constructor(c) {
        this.c = c;
      }
    }

    class Clazz extends ParentClazz {
      #privateValue;

      constructor(a, b) {
        super(a + b);
        this.a = a;
        this.#privateValue = b;
      }

      getPrivateValue() {
        return this.#privateValue;
      }
    }

    class MockClazz {
      constructor(z) {
        this.z = z;
      }
    }

    const ctor = mock.fn(Clazz, MockClazz);
    const instance = new ctor(42, 85);

    ok(!(instance instanceof MockClazz));
    ok(instance instanceof Clazz);
    ok(instance instanceof ParentClazz);
    strictEqual(instance.a, undefined);
    strictEqual(instance.c, undefined);
    strictEqual(instance.z, 42);
    strictEqual(ctor.mock.calls.length, 1);

    const call = ctor.mock.calls[0];

    deepStrictEqual(call.arguments, [42, 85]);
    strictEqual(call.result, instance);
    strictEqual(call.target, Clazz);
    strictEqual(call.this, instance);
    throws(() => {
      instance.getPrivateValue();
    }, /TypeError: Cannot read private member #privateValue /);
  },
};

export const mocksAnObjectMethod = {
  test() {
    const obj = {
      prop: 5,
      method(a, b) {
        return a + b + this.prop;
      },
    };

    function mockMethod(a) {
      return a + this.prop;
    }

    strictEqual(obj.method(1, 3), 9);
    mock.method(obj, 'method', mockMethod);
    strictEqual(obj.method.mock.calls.length, 0);
    strictEqual(obj.method(1, 3), 6);

    const call = obj.method.mock.calls[0];

    deepStrictEqual(call.arguments, [1, 3]);
    strictEqual(call.result, 6);
    strictEqual(call.target, undefined);
    strictEqual(call.this, obj);

    strictEqual(obj.method.mock.restore(), undefined);
    strictEqual(obj.method(1, 3), 9);
    strictEqual(obj.method.mock, undefined);
  },
};

export const mocksAGetter = {
  test() {
    const obj = {
      prop: 5,
      get method() {
        return this.prop;
      },
    };

    function mockMethod() {
      return this.prop - 1;
    }

    strictEqual(obj.method, 5);

    const getter = mock.method(obj, 'method', mockMethod, { getter: true });

    strictEqual(getter.mock.calls.length, 0);
    strictEqual(obj.method, 4);

    const call = getter.mock.calls[0];

    deepStrictEqual(call.arguments, []);
    strictEqual(call.result, 4);
    strictEqual(call.target, undefined);
    strictEqual(call.this, obj);

    strictEqual(getter.mock.restore(), undefined);
    strictEqual(obj.method, 5);
  },
};

export const mocksASetter = {
  test() {
    const obj = {
      prop: 100,
      set method(val) {
        this.prop = val;
      },
    };

    function mockMethod(val) {
      this.prop = -val;
    }

    strictEqual(obj.prop, 100);
    obj.method = 88;
    strictEqual(obj.prop, 88);

    const setter = mock.method(obj, 'method', mockMethod, { setter: true });

    strictEqual(setter.mock.calls.length, 0);
    obj.method = 77;
    strictEqual(obj.prop, -77);
    strictEqual(setter.mock.calls.length, 1);

    const call = setter.mock.calls[0];

    deepStrictEqual(call.arguments, [77]);
    strictEqual(call.result, undefined);
    strictEqual(call.target, undefined);
    strictEqual(call.this, obj);

    strictEqual(setter.mock.restore(), undefined);
    strictEqual(obj.prop, -77);
    obj.method = 65;
    strictEqual(obj.prop, 65);
  },
};

export const mocksAGetterWithSyntaxSugar = {
  test() {
    const obj = {
      prop: 5,
      get method() {
        return this.prop;
      },
    };

    function mockMethod() {
      return this.prop - 1;
    }
    const getter = mock.getter(obj, 'method', mockMethod);
    strictEqual(getter.mock.calls.length, 0);
    strictEqual(obj.method, 4);

    const call = getter.mock.calls[0];

    deepStrictEqual(call.arguments, []);
    strictEqual(call.result, 4);
    strictEqual(call.target, undefined);
    strictEqual(call.this, obj);

    strictEqual(getter.mock.restore(), undefined);
    strictEqual(obj.method, 5);
  },
};

export const mocksASetterWithSyntaxSugar = {
  test() {
    const obj = {
      prop: 100,
      set method(val) {
        this.prop = val;
      },
    };

    function mockMethod(val) {
      this.prop = -val;
    }

    strictEqual(obj.prop, 100);
    obj.method = 88;
    strictEqual(obj.prop, 88);

    const setter = mock.setter(obj, 'method', mockMethod);

    strictEqual(setter.mock.calls.length, 0);
    obj.method = 77;
    strictEqual(obj.prop, -77);
    strictEqual(setter.mock.calls.length, 1);

    const call = setter.mock.calls[0];

    deepStrictEqual(call.arguments, [77]);
    strictEqual(call.result, undefined);
    strictEqual(call.target, undefined);
    strictEqual(call.this, obj);

    strictEqual(setter.mock.restore(), undefined);
    strictEqual(obj.prop, -77);
    obj.method = 65;
    strictEqual(obj.prop, 65);
  },
};

export const mockedFunctionsMatchNameAndLength = {
  test() {
    function getNameAndLength(fn) {
      return {
        name: Object.getOwnPropertyDescriptor(fn, 'name'),
        length: Object.getOwnPropertyDescriptor(fn, 'length'),
      };
    }

    function func1() {}
    const func2 = function (a) {};
    const arrow = (a, b, c) => {};
    const obj = { method(a, b) {} };

    deepStrictEqual(getNameAndLength(func1), getNameAndLength(mock.fn(func1)));
    deepStrictEqual(getNameAndLength(func2), getNameAndLength(mock.fn(func2)));
    deepStrictEqual(getNameAndLength(arrow), getNameAndLength(mock.fn(arrow)));
    deepStrictEqual(
      getNameAndLength(obj.method),
      getNameAndLength(mock.method(obj, 'method', func1))
    );
  },
};

export const methodFailsIfMethodCannotBeRedefined = {
  test() {
    const obj = {
      prop: 5,
    };

    Object.defineProperty(obj, 'method', {
      configurable: false,
      value(a, b) {
        return a + b + this.prop;
      },
    });

    function mockMethod(a) {
      return a + this.prop;
    }

    throws(() => {
      mock.method(obj, 'method', mockMethod);
    }, /Cannot redefine property: method/);
    strictEqual(obj.method(1, 3), 9);
    strictEqual(obj.method.mock, undefined);
  },
};

export const methodFailsIfFieldIsAPropertyInsteadOfAMethod = {
  test() {
    const obj = {
      prop: 5,
      method: 100,
    };

    function mockMethod(a) {
      return a + this.prop;
    }

    throws(() => {
      mock.method(obj, 'method', mockMethod);
    }, /The argument 'methodName' must be a method/);
    strictEqual(obj.method, 100);
    strictEqual(obj.method.mock, undefined);
  },
};

export const mocksCanBeRestored = {
  test() {
    let cnt = 0;

    function addOne() {
      cnt++;
      return cnt;
    }

    function addTwo() {
      cnt += 2;
      return cnt;
    }

    const fn = mock.fn(addOne, addTwo, { times: 2 });

    strictEqual(fn(), 2);
    strictEqual(fn(), 4);
    strictEqual(fn(), 5);
    strictEqual(fn(), 6);
  },
};

export const mockImplementationCanBeChangedDynamically = {
  test() {
    let cnt = 0;

    function addOne() {
      cnt++;
      return cnt;
    }

    function addTwo() {
      cnt += 2;
      return cnt;
    }

    function addThree() {
      cnt += 3;
      return cnt;
    }

    function mustNotCall() {
      return function () {
        throw new Error('This function should not be called');
      };
    }

    const fn = mock.fn(addOne);

    strictEqual(fn.mock.callCount(), 0);
    strictEqual(fn(), 1);
    strictEqual(fn(), 2);
    strictEqual(fn(), 3);
    strictEqual(fn.mock.callCount(), 3);

    fn.mock.mockImplementation(addTwo);
    strictEqual(fn(), 5);
    strictEqual(fn(), 7);
    strictEqual(fn.mock.callCount(), 5);

    fn.mock.restore();
    strictEqual(fn(), 8);
    strictEqual(fn(), 9);
    strictEqual(fn.mock.callCount(), 7);

    throws(() => {
      fn.mock.mockImplementationOnce(mustNotCall(), 6);
    }, /The value of "onCall" is out of range\. It must be >= 7/);

    fn.mock.mockImplementationOnce(addThree, 7);
    fn.mock.mockImplementationOnce(addTwo, 8);
    strictEqual(fn(), 12);
    strictEqual(fn(), 14);
    strictEqual(fn(), 15);
    strictEqual(fn.mock.callCount(), 10);
    fn.mock.mockImplementationOnce(addThree);
    strictEqual(fn(), 18);
    strictEqual(fn(), 19);
    strictEqual(fn.mock.callCount(), 12);
  },
};

export const resetMockCalls = {
  test() {
    const sum = (arg1, arg2) => arg1 + arg2;
    const difference = (arg1, arg2) => arg1 - arg2;
    const fn = mock.fn(sum, difference);

    strictEqual(fn(1, 2), -1);
    strictEqual(fn(2, 1), 1);
    strictEqual(fn.mock.calls.length, 2);
    strictEqual(fn.mock.callCount(), 2);

    fn.mock.resetCalls();
    strictEqual(fn.mock.calls.length, 0);
    strictEqual(fn.mock.callCount(), 0);

    strictEqual(fn(3, 2), 1);
  },
};

export const usesTopLevelMock = {
  test() {
    function sum(a, b) {
      return a + b;
    }

    function difference(a, b) {
      return a - b;
    }

    const fn = mock.fn(sum, difference);

    strictEqual(fn.mock.calls.length, 0);
    strictEqual(fn(3, 4), -1);
    strictEqual(fn.mock.calls.length, 1);
    mock.reset();
    strictEqual(fn(3, 4), 7);
    strictEqual(fn.mock.calls.length, 2);
  },
};

export const theGetterAndSetterOptionsCannotBeUsedTogether = {
  test() {
    throws(() => {
      mock.method({}, 'method', { getter: true, setter: true });
    }, /The property 'options\.setter' cannot be used with 'options\.getter'/);
  },
};

export const methodNamesMustBeStringsOrSymbols = {
  test() {
    const symbol = Symbol();
    const obj = {
      method() {},
      [symbol]() {},
    };

    mock.method(obj, 'method');
    mock.method(obj, symbol);

    throws(() => {
      mock.method(obj, {});
    }, /The "methodName" argument must be one of type string or symbol/);
  },
};

export const theTimesOptionMustBeAnIntegerGreaterOrEqualToOne = {
  test() {
    throws(() => {
      mock.fn({ times: null });
    }, /The "options\.times" property must be of type number/);

    throws(() => {
      mock.fn({ times: 0 });
    }, /The value of "options\.times" is out of range/);

    throws(() => {
      mock.fn(() => {}, { times: 3.14159 });
    }, /The value of "options\.times" is out of range/);
  },
};

export const spiesOnAClassPrototypeMethod = {
  test() {
    class Clazz {
      constructor(c) {
        this.c = c;
      }

      getC() {
        return this.c;
      }
    }

    const instance = new Clazz(85);

    strictEqual(instance.getC(), 85);
    mock.method(Clazz.prototype, 'getC');

    strictEqual(instance.getC.mock.calls.length, 0);
    strictEqual(instance.getC(), 85);
    strictEqual(instance.getC.mock.calls.length, 1);
    strictEqual(Clazz.prototype.getC.mock.calls.length, 1);

    const call = instance.getC.mock.calls[0];
    deepStrictEqual(call.arguments, []);
    strictEqual(call.result, 85);
    strictEqual(call.error, undefined);
    strictEqual(call.target, undefined);
    strictEqual(call.this, instance);
  },
};

export const getterFailsIfGetterOptionsSetToFalse = {
  test() {
    throws(() => {
      mock.getter({}, 'method', { getter: false });
    }, /The property 'options\.getter' cannot be false/);
  },
};

export const setterFailsIfSetterOptionsSetToFalse = {
  test() {
    throws(() => {
      mock.setter({}, 'method', { setter: false });
    }, /The property 'options\.setter' cannot be false/);
  },
};

export const getterFailsIfSetterOptionsIsTrue = {
  test() {
    throws(() => {
      mock.getter({}, 'method', { setter: true });
    }, /The property 'options\.setter' cannot be used with 'options\.getter'/);
  },
};

export const setterFailsIfGetterOptionsIsTrue = {
  test() {
    throws(() => {
      mock.setter({}, 'method', { getter: true });
    }, /The property 'options\.setter' cannot be used with 'options\.getter'/);
  },
};

// The mock.property() tests below are ported from Node.js
// test/parallel/test-runner-mocking.js.
export const spiesOnAProperty = {
  test() {
    const obj = { foo: 42 };
    const prop = mock.property(obj, 'foo', 100);

    strictEqual(obj.foo, 100);
    strictEqual(prop.mock.accessCount(), 1);
    strictEqual(prop.mock.accesses[0].type, 'get');
    strictEqual(prop.mock.accesses[0].value, 100);

    obj.foo = 200;
    strictEqual(obj.foo, 200);
    strictEqual(prop.mock.accesses.length, 3);
    strictEqual(prop.mock.accesses[1].type, 'set');
    strictEqual(prop.mock.accesses[1].value, 200);
    strictEqual(prop.mock.accesses[2].type, 'get');
    strictEqual(prop.mock.accesses[2].value, 200);

    obj.foo = 300;
    strictEqual(obj.foo, 300);
    strictEqual(prop.mock.accessCount(), 5);
    strictEqual(prop.mock.accesses[3].type, 'set');
    strictEqual(prop.mock.accesses[3].value, 300);
    strictEqual(prop.mock.accesses[4].type, 'get');
    strictEqual(prop.mock.accesses[4].value, 300);

    prop.mock.resetAccesses();
    strictEqual(prop.mock.accessCount(), 0);

    obj.foo = 500;
    strictEqual(obj.foo, 500);
    strictEqual(prop.mock.accessCount(), 2);
    strictEqual(prop.mock.accesses[0].type, 'set');
    strictEqual(prop.mock.accesses[1].type, 'get');

    prop.mock.resetAccesses();
    strictEqual(prop.mock.accessCount(), 0);

    strictEqual(obj.foo, 500);
    strictEqual(prop.mock.accessCount(), 1);
    strictEqual(prop.mock.accesses[0].type, 'get');

    prop.mock.restore();
    strictEqual(obj.foo, 42);
  },
};

export const spiesOnAPropertyWithoutProvidingAValue = {
  test() {
    const obj = { foo: 123 };
    const prop = mock.property(obj, 'foo');

    strictEqual(obj.foo, 123);
    strictEqual(prop.mock.accessCount(), 1);
    strictEqual(prop.mock.accesses[0].type, 'get');
    strictEqual(prop.mock.accesses[0].value, 123);

    obj.foo = 456;
    strictEqual(obj.foo, 456);
    strictEqual(prop.mock.accessCount(), 3);
    strictEqual(prop.mock.accesses[1].type, 'set');
    strictEqual(prop.mock.accesses[1].value, 456);
    strictEqual(prop.mock.accesses[2].type, 'get');
    strictEqual(prop.mock.accesses[2].value, 456);

    prop.mock.restore();
    strictEqual(obj.foo, 123);
  },
};

export const spiesOnASymbolProperty = {
  test() {
    const symbol = Symbol('foo');
    const obj = { [symbol]: 123 };
    const prop = mock.property(obj, symbol, 456);

    strictEqual(obj[symbol], 456);
    strictEqual(prop.mock.accessCount(), 1);

    obj[symbol] = 789;
    strictEqual(obj[symbol], 789);
    strictEqual(prop.mock.accessCount(), 3);
    strictEqual(prop.mock.accesses[1].type, 'set');
    strictEqual(prop.mock.accesses[2].type, 'get');

    prop.mock.restore();
    strictEqual(obj[symbol], 123);
  },
};

export const changesMockedPropertyValueDynamically = {
  test() {
    const obj = { foo: 1 };

    const prop = mock.property(obj, 'foo', 2);
    strictEqual(obj.foo, 2);
    strictEqual(prop.mock.accessCount(), 1);

    prop.mock.mockImplementation(99);
    strictEqual(obj.foo, 99);
    strictEqual(prop.mock.accessCount(), 3);

    prop.mock.mockImplementationOnce(42);
    strictEqual(obj.foo, 42);
    strictEqual(obj.foo, 99);
    strictEqual(prop.mock.accessCount(), 5);

    throws(() => {
      prop.mock.mockImplementationOnce(55, 4);
    }, /The value of "onAccess" is out of range\. It must be >= 5/);

    prop.mock.mockImplementationOnce(100, 5);
    prop.mock.mockImplementationOnce(200, 6);
    strictEqual(obj.foo, 100);
    strictEqual(obj.foo, 200);
    strictEqual(obj.foo, 99);
    strictEqual(prop.mock.accessCount(), 8);

    prop.mock.mockImplementationOnce(555, 10);
    strictEqual(obj.foo, 99);
    strictEqual(obj.foo, 99);
    strictEqual(obj.foo, 555);

    prop.mock.mockImplementation(undefined);
    strictEqual(obj.foo, undefined);
  },
};

export const mocksPropertyValueToUndefined = {
  test() {
    const obj = { foo: 123 };
    const prop = mock.property(obj, 'foo', undefined);

    strictEqual(obj.foo, undefined);
    strictEqual(prop.mock.accessCount(), 1);
    strictEqual(prop.mock.accesses[0].type, 'get');
    strictEqual(prop.mock.accesses[0].value, undefined);

    prop.mock.restore();
    strictEqual(obj.foo, 123);
  },
};

export const resetAccessesDoesNotAffectPropertyValue = {
  test() {
    const obj = { foo: 1 };
    const prop = mock.property(obj, 'foo', 2);

    obj.foo = 5;
    strictEqual(obj.foo, 5);
    strictEqual(prop.mock.accessCount(), 2);

    prop.mock.resetAccesses();
    strictEqual(obj.foo, 5);
    strictEqual(prop.mock.accessCount(), 1);
    strictEqual(prop.mock.accesses[0].type, 'get');
  },
};

export const restoresOriginalPropertyValue = {
  test() {
    const obj = {
      foo: 10,
    };

    const prop = mock.property(obj, 'foo', 20);
    strictEqual(obj.foo, 20);

    prop.mock.restore();
    strictEqual(obj.foo, 10);
  },
};

export const throwsIfSettingANonWritableProperty = {
  test() {
    const obj = {};
    Object.defineProperty(obj, 'bar', {
      value: 1,
      writable: false,
      configurable: true,
      enumerable: true,
    });

    mock.property(obj, 'bar', 2);
    strictEqual(obj.bar, 2);

    throws(
      () => {
        obj.bar = 3;
      },
      { code: 'ERR_INVALID_ARG_VALUE' }
    );
  },
};

export const throwsIfPropertyDoesNotExist = {
  test() {
    throws(
      () => {
        mock.property({}, 'doesNotExist', 1);
      },
      { code: 'ERR_INVALID_ARG_VALUE' }
    );
  },
};

export const throwsIfObjectIsNull = {
  test() {
    throws(
      () => {
        mock.property(null, 'foo', 1);
      },
      { code: 'ERR_INVALID_ARG_TYPE' }
    );
  },
};

// Node's "local property mocks are auto restored after the test finishes"
// relies on per-test t.mock, which workerd's node:test does not provide, so
// this exercises the same restore path through restoreAll() and reset().
export const propertyMocksAreRestoredByRestoreAllAndReset = {
  test() {
    const tracker = new MockTracker();
    const baz = () => 0;
    const obj = { foo: 111, bar: 222, baz };

    tracker.property(obj, 'foo', 888);
    strictEqual(obj.foo, 888);
    strictEqual(obj.bar, 222);

    tracker.restoreAll();
    strictEqual(obj.foo, 111);
    strictEqual(obj.bar, 222);

    tracker.property(obj, 'bar', 999);
    const fn = tracker.method(obj, 'baz', () => 1);
    strictEqual(obj.bar, 999);
    strictEqual(obj.baz, fn);

    tracker.reset();
    strictEqual(obj.foo, 111);
    strictEqual(obj.bar, 222);
    strictEqual(obj.baz, baz);
  },
};

// Ported from Node.js test/parallel/test-assert-class.js and
// test/parallel/test-assert-class-destructuring.js.
export const assertClass = {
  async test() {
    strictEqual(assert.Assert, Assert);
    strictEqual(strictAssert.Assert, Assert);

    throws(() => Assert(), {
      code: 'ERR_CONSTRUCT_CALL_REQUIRED',
      name: 'TypeError',
    });

    throws(() => new Assert({ diff: 'invalid' }), {
      code: 'ERR_INVALID_ARG_VALUE',
      name: 'TypeError',
      message:
        "The property 'options.diff' must be one of: 'simple', 'full'. Received 'invalid'",
    });
    new Assert({ diff: 'simple' });
    new Assert({ diff: 'full' });

    // Non-strict instance.
    {
      const assertInstance = new Assert({ diff: undefined, strict: false });
      strictEqual(assertInstance.AssertionError, AssertionError);
      assertInstance.ok(true);
      strictEqual(typeof assertInstance.ok, 'function');
      strictEqual(assertInstance.ok.strictEqual, undefined);
      throws(() => assertInstance.ok(false), { name: 'AssertionError' });
      throws(() => assertInstance.fail(), {
        code: 'ERR_ASSERTION',
        message: 'Failed',
        operator: 'fail',
        generatedMessage: true,
      });
      assertInstance.equal(undefined, undefined);
      assertInstance.equal(null, undefined);
      assertInstance.equal(2, '2');
      assertInstance.equal(NaN, NaN);
      assertInstance.notEqual(true, false);
      throws(() => assertInstance.equal(1, 2), {
        code: 'ERR_ASSERTION',
        operator: '==',
      });
      throws(() => assertInstance.notEqual(2, '2'), {
        code: 'ERR_ASSERTION',
        operator: '!=',
      });
      assertInstance.deepEqual({ a: 1 }, { a: '1' });
      assertInstance.notDeepEqual({ a: 1 }, { a: 2 });
      throws(() => assertInstance.deepEqual({ a: 1 }, { a: 2 }), {
        code: 'ERR_ASSERTION',
        operator: 'deepEqual',
      });
      throws(() => assertInstance.deepEqual(/a/), {
        code: 'ERR_MISSING_ARGS',
      });
      throws(() => assertInstance.notDeepEqual('test'), {
        code: 'ERR_MISSING_ARGS',
      });
      assertInstance.notStrictEqual(2, '2');
      throws(
        () => assertInstance.strictEqual(2, '2'),
        assertInstance.AssertionError
      );
      throws(() => assertInstance.match(/abc/, 'string'), {
        code: 'ERR_INVALID_ARG_TYPE',
      });
      throws(() => assertInstance.doesNotMatch(/abc/, 'string'), {
        code: 'ERR_INVALID_ARG_TYPE',
      });
      assertInstance.throws(() => {
        throw new TypeError('boom');
      }, TypeError);
      await assertInstance.rejects(Promise.reject(new Error('boom')));
      assertInstance.ifError(null);
      throws(
        () =>
          assertInstance.doesNotThrow(() => {
            throw new TypeError('wrong');
          }, assertInstance.AssertionError),
        TypeError
      );
      const rangeError = new RangeError('my range');
      throws(
        () =>
          assertInstance.doesNotThrow(
            () => {
              throw new TypeError('wrong type');
            },
            TypeError,
            rangeError
          ),
        (err) =>
          err instanceof assertInstance.AssertionError &&
          err.message.includes(rangeError.message)
      );
      throws(
        () =>
          assertInstance.partialDeepStrictEqual(
            { a: true },
            { a: false },
            'custom message'
          ),
        { code: 'ERR_ASSERTION' }
      );
    }

    // Strict instance (the default).
    {
      const assertInstance = new Assert();
      strictEqual(assertInstance.equal, assertInstance.strictEqual);
      strictEqual(assertInstance.deepEqual, assertInstance.deepStrictEqual);
      strictEqual(assertInstance.notEqual, assertInstance.notStrictEqual);
      strictEqual(
        assertInstance.notDeepEqual,
        assertInstance.notDeepStrictEqual
      );
      throws(() => assertInstance.equal(2, '2'), AssertionError);
      throws(() => assertInstance.ok(), {
        code: 'ERR_ASSERTION',
        message: 'No value argument passed to `assert.ok()`',
      });
    }

    // skipPrototype.
    function CoolClass(name) {
      this.name = name;
    }
    function AwesomeClass(name) {
      this.name = name;
    }
    class Modern {
      constructor(value) {
        this.value = value;
      }
    }
    class Legacy {
      constructor(value) {
        this.value = value;
      }
    }
    const cool = new CoolClass('Assert is inspiring');
    const awesome = new AwesomeClass('Assert is inspiring');
    const modern = new Modern(42);
    const legacy = new Legacy(42);

    {
      const assertInstance = new Assert({ skipPrototype: true });
      throws(
        () =>
          assertInstance.deepEqual(
            [1, 2, 3, 4, 5, 6, 7],
            [1, 2, 3, 4, 5, 9, 7]
          ),
        { code: 'ERR_ASSERTION' }
      );
      assertInstance.deepEqual(cool, awesome);
      assertInstance.deepStrictEqual(cool, awesome);
      assertInstance.deepEqual(modern, legacy);
      assertInstance.deepStrictEqual(modern, legacy);
      throws(
        () =>
          assertInstance.deepStrictEqual(cool, new CoolClass('Soooo coooool')),
        { code: 'ERR_ASSERTION' }
      );
      assertInstance.deepStrictEqual(
        { obj: new CoolClass('test'), arr: [1, 2, 3] },
        { obj: new AwesomeClass('test'), arr: [1, 2, 3] }
      );
      assertInstance.deepStrictEqual(
        new Uint8Array([1, 2, 3]),
        Buffer.from([1, 2, 3])
      );
      assertInstance.deepStrictEqual([1, 2, 3], Array.of(1, 2, 3));
      assertInstance.deepStrictEqual(
        new Date('2023-01-01'),
        new Date('2023-01-01')
      );
      assertInstance.deepStrictEqual(/test/g, new RegExp('test', 'g'));
      throws(
        () =>
          assertInstance.deepStrictEqual(
            new Date('2023-01-01'),
            new Date('2023-01-02')
          ),
        { code: 'ERR_ASSERTION' }
      );
      assertInstance.deepStrictEqual(
        { value: 42, nested: { prop: 'test' } },
        new (function CustomObj(value, nested) {
          this.value = value;
          this.nested = nested;
        })(42, { prop: 'test' })
      );
      throws(() => assertInstance.deepStrictEqual({ num: 42 }, { num: '42' }), {
        code: 'ERR_ASSERTION',
      });
      throws(() => assertInstance.notDeepStrictEqual(cool, awesome), {
        code: 'ERR_ASSERTION',
      });
      assertInstance.notDeepStrictEqual(
        cool,
        new AwesomeClass('Not so awesome')
      );
    }
    {
      const assertInstance = new Assert({
        strict: false,
        skipPrototype: true,
      });
      assertInstance.deepStrictEqual(cool, awesome);
      assertInstance.deepStrictEqual(modern, legacy);
    }
    new Assert({ skipPrototype: false }).notDeepStrictEqual(cool, awesome);
    throws(() => new Assert().deepStrictEqual(cool, awesome), {
      code: 'ERR_ASSERTION',
    });

    // Destructured methods lose the instance options.
    {
      const { equal: equalNonStrict } = new Assert({ strict: false });
      const { equal: equalStrict } = new Assert({ strict: true });
      equalNonStrict(2, '2');
      throws(() => equalStrict(2, '2'), AssertionError);

      const { deepStrictEqual: deepStrictEqualSkip } = new Assert({
        skipPrototype: true,
      });
      throws(() => deepStrictEqualSkip(cool, awesome), AssertionError);

      const { fail, throws: throwsFn, match, doesNotMatch } = new Assert();
      throws(() => fail('test message'), { message: 'test message' });
      throwsFn(() => {
        throw new Error('test');
      }, Error);
      match('hello world', /world/);
      doesNotMatch('hello world', /xyz/);
    }
  },
};

export const assertionErrorDiff = {
  async test() {
    // Errors carry the Assert instance's diff mode, 'simple' by default.
    for (const diff of ['full', 'simple']) {
      for (const strict of [true, false]) {
        const a = new Assert({ diff, strict });
        throws(() => a.fail('message'), { diff });
        throws(() => a.equal(1, 2), { diff });
        throws(() => a.notEqual(1, 1), { diff });
        throws(() => a.deepEqual({ a: 1 }, { a: 2 }), { diff });
        throws(() => a.notDeepEqual({ a: 1 }, { a: 1 }), { diff });
        throws(() => a.strictEqual(1, 2), { diff });
        throws(() => a.notStrictEqual(1, 1), { diff });
        throws(() => a.deepStrictEqual({ a: 1 }, { a: 2 }), { diff });
        throws(() => a.notDeepStrictEqual({ a: 1 }, { a: 1 }), { diff });
        throws(() => a.partialDeepStrictEqual({ a: 1 }, { a: 2 }), { diff });
        throws(() => a.ifError(new Error('boom')), { diff });
      }
    }

    // As in Node.js, the other assertions don't pass the instance's diff
    // mode on, so their errors use the default.
    const full = new Assert({ diff: 'full' });
    throws(() => full.ok(false), { diff: 'simple' });
    throws(() => full.match('abc', /x/), { diff: 'simple' });
    throws(() => full.doesNotMatch('abc', /a/), { diff: 'simple' });
    throws(() => full.throws(() => {}), { diff: 'simple' });
    throws(
      () =>
        full.doesNotThrow(() => {
          throw new Error('boom');
        }),
      { diff: 'simple' }
    );
    await rejects(full.rejects(Promise.resolve()), { diff: 'simple' });
    await rejects(full.doesNotReject(Promise.reject(new Error('boom'))), {
      diff: 'simple',
    });

    // Methods destructured from an instance have no options to read.
    const { strictEqual: strictEqualFull, equal: equalFull } = full;
    throws(() => strictEqualFull({ a: 1 }, { a: 2 }), { diff: 'simple' });
    throws(() => equalFull({ a: 1 }, { a: 2 }), { diff: 'simple' });

    // Errors from the module's own functions and from the constructor.
    throws(() => new Assert().strictEqual(1, 2), { diff: 'simple' });
    throws(() => assert.strictEqual(1, 2), { diff: 'simple' });
    throws(() => strictAssert.deepEqual({ a: 1 }, { a: 2 }), {
      diff: 'simple',
    });
    strictEqual(new AssertionError({ message: 'x' }).diff, 'simple');
    strictEqual(
      new AssertionError({ message: 'x', diff: 'full' }).diff,
      'full'
    );
    throws(
      () => full.strictEqual(1, 2),
      (err) => {
        ok(Object.keys(err).includes('diff'));
        ok(util.inspect(err).includes("diff: 'full'"));
        return true;
      }
    );
  },
};

// With node_assert_loose_equality, the module-level equal, notEqual,
// deepEqual and notDeepEqual are the loose assertions, as in Node.
// node:assert/strict keeps the strict ones either way.
export const test_module_loose_assertions = {
  test() {
    const sym = Symbol('k');

    // The named exports are the default export's functions.
    strictEqual(deepEqual, assert.deepEqual);
    strictEqual(equal, assert.equal);

    // node:assert/strict doesn't depend on the flag.
    strictEqual(strictAssert.deepEqual, strictAssert.deepStrictEqual);
    strictEqual(strictAssert.equal, strictAssert.strictEqual);
    strictEqual(assert.strict.deepEqual, assert.deepStrictEqual);
    throws(() => strictAssert.deepEqual(1, '1'), AssertionError);
    throws(() => strictAssert.equal(1, '1'), AssertionError);

    if (!looseEquality) {
      throws(() => assert.equal(1, '1'), { operator: 'strictEqual' });
      assert.notEqual(1, '1');
      throws(() => assert.deepEqual({ a: 1 }, { a: '1' }), {
        operator: 'deepStrictEqual',
      });
      assert.notDeepEqual({ a: 1 }, { a: '1' });
      return;
    }

    assert.equal(1, '1');
    assert.equal(null, undefined);
    assert.equal(NaN, NaN);
    throws(() => assert.notEqual(1, '1'), {
      code: 'ERR_ASSERTION',
      operator: '!=',
    });
    throws(() => assert.equal(1), { code: 'ERR_MISSING_ARGS' });

    assert.deepEqual(1, '1');
    assert.deepEqual({ a: 1 }, { a: '1' });
    assert.deepEqual({ [sym]: 1 }, { [sym]: 2 });
    assert.deepEqual(Object.create({ x: 1 }), {});
    throws(() => assert.deepEqual({ a: 1 }, { a: 2 }), {
      code: 'ERR_ASSERTION',
      operator: 'deepEqual',
      message: /^Expected values to be loosely deep-equal:/,
    });
    throws(() => assert.notDeepEqual({ a: 1 }, { a: '1' }), {
      code: 'ERR_ASSERTION',
      operator: 'notDeepEqual',
      message: /^Expected values not to be loosely deep-equal:/,
    });
    throws(() => assert.deepEqual(1), { code: 'ERR_MISSING_ARGS' });
  },
};
