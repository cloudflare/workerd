// Copyright (c) 2017-2022 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0
//
// Adapted from Node.js. Copyright Joyent, Inc. and other Node contributors.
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
// DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR
// OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE
// USE OR OTHER DEALINGS IN THE SOFTWARE.

import assert from 'node:assert';
import { mock } from 'node:test';
import util, {
  inspect,
  callbackify,
  diff,
  inherits,
  promisify,
  stripVTControlCharacters,
  styleText,
  parseEnv,
  convertProcessSignalToExitCode as namedConvertProcessSignalToExitCode,
  setTraceSigInt as namedSetTraceSigInt,
} from 'node:util';
import querystring from 'node:querystring';
import url from 'node:url';

const remainingMustCallErrors = new Set();
function commonMustCall(f) {
  const error = new Error('Expected function to be called');
  remainingMustCallErrors.add(error);
  return function (...args) {
    remainingMustCallErrors.delete(error);
    return f.call(this, ...args);
  };
}
function assertCalledMustCalls() {
  try {
    for (const error of remainingMustCallErrors) throw error;
  } finally {
    remainingMustCallErrors.clear();
  }
}

function invalidArgTypeHelper(input) {
  if (input == null) {
    return ` Received ${input}`;
  }
  if (typeof input === 'function') {
    return ` Received function ${input.name}`;
  }
  if (typeof input === 'object') {
    if (input.constructor?.name) {
      return ` Received an instance of ${input.constructor.name}`;
    }
    return ` Received ${inspect(input, { depth: -1 })}`;
  }

  let inspected = inspect(input, { colors: false });
  if (inspected.length > 28) {
    inspected = `${inspected.slice(inspected, 0, 25)}...`;
  }

  return ` Received type ${typeof input} (${inspected})`;
}

export const utilInspect = {
  // test-util-inspect.js
  test(ctrl, env, ctx) {
    assert.strictEqual(util.inspect(1), '1');
    assert.strictEqual(util.inspect(false), 'false');
    assert.strictEqual(util.inspect(''), "''");
    assert.strictEqual(util.inspect('hello'), "'hello'");
    assert.strictEqual(
      util.inspect(function abc() {}),
      '[Function: abc]'
    );
    assert.strictEqual(
      util.inspect(() => {}),
      '[Function (anonymous)]'
    );
    assert.strictEqual(
      util.inspect(async function () {}),
      '[AsyncFunction (anonymous)]'
    );
    assert.strictEqual(
      util.inspect(async () => {}),
      '[AsyncFunction (anonymous)]'
    );

    // Special function inspection.
    {
      const fn = (() => function* () {})();
      assert.strictEqual(util.inspect(fn), '[GeneratorFunction (anonymous)]');
      assert.strictEqual(
        util.inspect(async function* abc() {}),
        '[AsyncGeneratorFunction: abc]'
      );
      Object.setPrototypeOf(
        fn,
        Object.getPrototypeOf(async () => {})
      );
      assert.strictEqual(
        util.inspect(fn),
        '[GeneratorFunction (anonymous)] AsyncFunction'
      );
      Object.defineProperty(fn, 'name', { value: 5, configurable: true });
      assert.strictEqual(
        util.inspect(fn),
        '[GeneratorFunction: 5] AsyncFunction'
      );
      Object.defineProperty(fn, Symbol.toStringTag, {
        value: 'Foobar',
        configurable: true,
      });
      assert.strictEqual(
        util.inspect({ ['5']: fn }),
        "{ '5': [GeneratorFunction: 5] AsyncFunction [Foobar] }"
      );
      Object.defineProperty(fn, 'name', { value: '5', configurable: true });
      Object.setPrototypeOf(fn, null);
      assert.strictEqual(
        util.inspect(fn),
        '[GeneratorFunction (null prototype): 5] [Foobar]'
      );
      assert.strictEqual(
        util.inspect({ ['5']: fn }),
        "{ '5': [GeneratorFunction (null prototype): 5] [Foobar] }"
      );
    }

    assert.strictEqual(util.inspect(undefined), 'undefined');
    assert.strictEqual(util.inspect(null), 'null');
    assert.strictEqual(util.inspect(/foo(bar\n)?/gi), '/foo(bar\\n)?/gi');
    assert.strictEqual(
      util.inspect(new Date('Sun, 14 Feb 2010 11:48:40 GMT')),
      new Date('2010-02-14T12:48:40+01:00').toISOString()
    );
    assert.strictEqual(util.inspect(new Date('')), new Date('').toString());
    assert.strictEqual(util.inspect('\n\x01'), "'\\n\\x01'");
    assert.strictEqual(
      util.inspect(`${Array(75).fill(1)}'\n\x1d\n\x03\x85\x7f\x7e\x9f\xa0`),
      // eslint-disable-next-line no-irregular-whitespace
      `"${Array(75).fill(1)}'\\n" +\n  '\\x1D\\n' +\n  '\\x03\\x85\\x7F~\\x9F '`
    );
    assert.strictEqual(util.inspect([]), '[]');
    assert.strictEqual(util.inspect({ __proto__: [] }), 'Array {}');
    assert.strictEqual(util.inspect([1, 2]), '[ 1, 2 ]');
    assert.strictEqual(util.inspect([1, [2, 3]]), '[ 1, [ 2, 3 ] ]');
    assert.strictEqual(util.inspect({}), '{}');
    assert.strictEqual(util.inspect({ a: 1 }), '{ a: 1 }');
    assert.strictEqual(
      util.inspect({ a: function () {} }),
      '{ a: [Function: a] }'
    );
    assert.strictEqual(util.inspect({ a: () => {} }), '{ a: [Function: a] }');
    assert.strictEqual(
      util.inspect({ a: async function abc() {} }),
      '{ a: [AsyncFunction: abc] }'
    );
    assert.strictEqual(
      util.inspect({ a: async () => {} }),
      '{ a: [AsyncFunction: a] }'
    );
    assert.strictEqual(
      util.inspect({ a: function* () {} }),
      '{ a: [GeneratorFunction: a] }'
    );
    assert.strictEqual(util.inspect({ a: 1, b: 2 }), '{ a: 1, b: 2 }');
    assert.strictEqual(util.inspect({ a: {} }), '{ a: {} }');
    assert.strictEqual(util.inspect({ a: { b: 2 } }), '{ a: { b: 2 } }');
    assert.strictEqual(
      util.inspect({ a: { b: { c: { d: 2 } } } }),
      '{ a: { b: { c: [Object] } } }'
    );
    assert.strictEqual(
      util.inspect({ a: { b: { c: { d: 2 } } } }, false, null),
      '{\n  a: { b: { c: { d: 2 } } }\n}'
    );
    assert.strictEqual(
      util.inspect([1, 2, 3], true),
      '[ 1, 2, 3, [length]: 3 ]'
    );
    assert.strictEqual(
      util.inspect({ a: { b: { c: 2 } } }, false, 0),
      '{ a: [Object] }'
    );
    assert.strictEqual(
      util.inspect({ a: { b: { c: 2 } } }, false, 1),
      '{ a: { b: [Object] } }'
    );
    assert.strictEqual(
      util.inspect({ a: { b: ['c'] } }, false, 1),
      '{ a: { b: [Array] } }'
    );
    assert.strictEqual(util.inspect(new Uint8Array(0)), 'Uint8Array(0) []');
    assert(
      inspect(new Uint8Array(0), { showHidden: true }).includes('[buffer]')
    );
    assert.strictEqual(
      util.inspect(
        Object.create(
          {},
          { visible: { value: 1, enumerable: true }, hidden: { value: 2 } }
        )
      ),
      '{ visible: 1 }'
    );
    assert.strictEqual(
      util.inspect(
        Object.assign(new String('hello'), { [Symbol('foo')]: 123 }),
        { showHidden: true }
      ),
      "[String: 'hello'] { [length]: 5, Symbol(foo): 123 }"
    );

    {
      const regexp = /regexp/;
      regexp.aprop = 42;
      assert.strictEqual(
        util.inspect({ a: regexp }, false, 0),
        '{ a: /regexp/ }'
      );
    }

    assert.match(
      util.inspect({ a: { a: { a: { a: {} } } } }, undefined, undefined, true),
      /Object/
    );
    assert.doesNotMatch(
      util.inspect({ a: { a: { a: { a: {} } } } }, undefined, null, true),
      /Object/
    );

    {
      const showHidden = true;
      const ab = new Uint8Array([1, 2, 3, 4]).buffer;
      const dv = new DataView(ab, 1, 2);
      assert.strictEqual(
        util.inspect(ab, showHidden),
        'ArrayBuffer { [Uint8Contents]: <01 02 03 04>, [byteLength]: 4 }'
      );
      assert.strictEqual(
        util.inspect(new DataView(ab, 1, 2), showHidden),
        'DataView {\n' +
          '  [byteLength]: 2,\n' +
          '  [byteOffset]: 1,\n' +
          '  [buffer]: ArrayBuffer {' +
          ' [Uint8Contents]: <01 02 03 04>, [byteLength]: 4 }\n}'
      );
      assert.strictEqual(
        util.inspect(ab, showHidden),
        'ArrayBuffer { [Uint8Contents]: <01 02 03 04>, [byteLength]: 4 }'
      );
      assert.strictEqual(
        util.inspect(dv, showHidden),
        'DataView {\n' +
          '  [byteLength]: 2,\n' +
          '  [byteOffset]: 1,\n' +
          '  [buffer]: ArrayBuffer { [Uint8Contents]: ' +
          '<01 02 03 04>, [byteLength]: 4 }\n}'
      );
      ab.x = 42;
      dv.y = 1337;
      assert.strictEqual(
        util.inspect(ab, showHidden),
        'ArrayBuffer { [Uint8Contents]: <01 02 03 04>, ' +
          '[byteLength]: 4, x: 42 }'
      );
      assert.strictEqual(
        util.inspect(dv, { showHidden, breakLength: 82 }),
        'DataView {\n' +
          '  [byteLength]: 2,\n' +
          '  [byteOffset]: 1,\n' +
          '  [buffer]: ArrayBuffer { [Uint8Contents]: <01 02 03 04>,' +
          ' [byteLength]: 4, x: 42 },\n' +
          '  y: 1337\n}'
      );
    }

    {
      const ab = new ArrayBuffer(42);
      const dv = new DataView(ab);
      assert.strictEqual(ab.byteLength, 42);
      structuredClone(ab, { transfer: [ab] });
      assert.strictEqual(ab.byteLength, 0);
      assert.strictEqual(
        util.inspect(ab),
        'ArrayBuffer { (detached), [byteLength]: 0 }'
      );
      assert.strictEqual(
        util.inspect(dv),
        'DataView {\n' +
          '      [byteLength]: 0,\n' +
          '      [byteOffset]: undefined,\n' +
          '      [buffer]: ArrayBuffer { (detached), [byteLength]: 0 }\n' +
          '    }'
      );
    }

    // Truncate output for ArrayBuffers using plural or singular bytes
    {
      const ab = new ArrayBuffer(3);
      assert.strictEqual(
        util.inspect(ab, {
          showHidden: true,
          maxArrayLength: 2,
          breakLength: 82,
        }),
        'ArrayBuffer { [Uint8Contents]' +
          ': <00 00 ... 1 more byte>, [byteLength]: 3 }'
      );
      assert.strictEqual(
        util.inspect(ab, {
          showHidden: true,
          maxArrayLength: 1,
          breakLength: 82,
        }),
        'ArrayBuffer { [Uint8Contents]' +
          ': <00 ... 2 more bytes>, [byteLength]: 3 }'
      );
    }

    [
      Float16Array,
      Float32Array,
      Float64Array,
      Int16Array,
      Int32Array,
      Int8Array,
      Uint16Array,
      Uint32Array,
      Uint8Array,
      Uint8ClampedArray,
    ].forEach((constructor) => {
      const length = 2;
      const byteLength = length * constructor.BYTES_PER_ELEMENT;
      const array = new constructor(new ArrayBuffer(byteLength), 0, length);
      array[0] = 65;
      array[1] = 97;
      assert.strictEqual(
        util.inspect(array, { showHidden: true }),
        `${constructor.name}(${length}) [\n` +
          '  65,\n' +
          '  97,\n' +
          `  [BYTES_PER_ELEMENT]: ${constructor.BYTES_PER_ELEMENT},\n` +
          `  [length]: ${length},\n` +
          `  [byteLength]: ${byteLength},\n` +
          '  [byteOffset]: 0,\n' +
          `  [buffer]: ArrayBuffer { [byteLength]: ${byteLength} }\n]`
      );
      assert.strictEqual(
        util.inspect(array, false),
        `${constructor.name}(${length}) [ 65, 97 ]`
      );
    });

    {
      const brokenLength = new Float32Array(2);
      Object.defineProperty(brokenLength, 'length', { value: -1 });
      assert.strictEqual(inspect(brokenLength), 'Float32Array(2) [ 0n, 0n ]');
    }

    assert.strictEqual(
      util.inspect(
        Object.create(
          {},
          {
            visible: { value: 1, enumerable: true },
            hidden: { value: 2 },
          }
        ),
        { showHidden: true }
      ),
      '{ visible: 1, [hidden]: 2 }'
    );
    // Objects without prototype.
    assert.strictEqual(
      util.inspect(
        Object.create(null, {
          name: { value: 'Tim', enumerable: true },
          hidden: { value: 'secret' },
        }),
        { showHidden: true }
      ),
      "[Object: null prototype] { name: 'Tim', [hidden]: 'secret' }"
    );

    assert.strictEqual(
      util.inspect(
        Object.create(null, {
          name: { value: 'Tim', enumerable: true },
          hidden: { value: 'secret' },
        })
      ),
      "[Object: null prototype] { name: 'Tim' }"
    );

    // Dynamic properties.
    {
      assert.strictEqual(
        util.inspect({
          get readonly() {
            return 1;
          },
        }),
        '{ readonly: [Getter] }'
      );

      assert.strictEqual(
        util.inspect({
          get readwrite() {
            return 1;
          },
          set readwrite(val) {},
        }),
        '{ readwrite: [Getter/Setter] }'
      );

      assert.strictEqual(
        util.inspect({ set writeonly(val) {} }),
        '{ writeonly: [Setter] }'
      );

      const value = {};
      value.a = value;
      assert.strictEqual(util.inspect(value), '<ref *1> { a: [Circular *1] }');
      const getterFn = {
        get one() {
          return null;
        },
      };
      assert.strictEqual(
        util.inspect(getterFn, { getters: true }),
        '{ one: [Getter: null] }'
      );
    }

    // Array with dynamic properties.
    {
      const value = [1, 2, 3];
      Object.defineProperty(value, 'growingLength', {
        enumerable: true,
        get: function () {
          this.push(true);
          return this.length;
        },
      });
      Object.defineProperty(value, '-1', {
        enumerable: true,
        value: -1,
      });
      assert.strictEqual(
        util.inspect(value),
        "[ 1, 2, 3, growingLength: [Getter], '-1': -1 ]"
      );
    }

    // Array with inherited number properties.
    {
      class CustomArray extends Array {}
      CustomArray.prototype[5] = 'foo';
      CustomArray.prototype[49] = 'bar';
      CustomArray.prototype.foo = true;
      const arr = new CustomArray(50);
      arr[49] = 'I win';
      assert.strictEqual(
        util.inspect(arr),
        "CustomArray(50) [ <49 empty items>, 'I win' ]"
      );
      assert.strictEqual(
        util.inspect(arr, { showHidden: true }),
        'CustomArray(50) [\n' +
          '  <49 empty items>,\n' +
          "  'I win',\n" +
          '  [length]: 50,\n' +
          "  '5': 'foo',\n" +
          '  foo: true\n' +
          ']'
      );
    }

    // Array with extra properties.
    {
      const arr = [1, 2, 3, ,]; // eslint-disable-line no-sparse-arrays
      arr.foo = 'bar';
      assert.strictEqual(
        util.inspect(arr),
        "[ 1, 2, 3, <1 empty item>, foo: 'bar' ]"
      );

      const arr2 = [];
      assert.strictEqual(
        util.inspect([], { showHidden: true }),
        '[ [length]: 0 ]'
      );
      arr2['00'] = 1;
      assert.strictEqual(util.inspect(arr2), "[ '00': 1 ]");
      assert.strictEqual(
        util.inspect(arr2, { showHidden: true }),
        "[ [length]: 0, '00': 1 ]"
      );
      arr2[1] = 0;
      assert.strictEqual(util.inspect(arr2), "[ <1 empty item>, 0, '00': 1 ]");
      assert.strictEqual(
        util.inspect(arr2, { showHidden: true }),
        "[ <1 empty item>, 0, [length]: 2, '00': 1 ]"
      );
      delete arr2[1];
      assert.strictEqual(util.inspect(arr2), "[ <2 empty items>, '00': 1 ]");
      assert.strictEqual(
        util.inspect(arr2, { showHidden: true }),
        "[ <2 empty items>, [length]: 2, '00': 1 ]"
      );
      arr2['01'] = 2;
      assert.strictEqual(
        util.inspect(arr2),
        "[ <2 empty items>, '00': 1, '01': 2 ]"
      );
      assert.strictEqual(
        util.inspect(arr2, { showHidden: true }),
        "[ <2 empty items>, [length]: 2, '00': 1, '01': 2 ]"
      );
      delete arr2['00'];
      arr2[0] = 0;
      assert.strictEqual(util.inspect(arr2), "[ 0, <1 empty item>, '01': 2 ]");
      assert.strictEqual(
        util.inspect(arr2, { showHidden: true }),
        "[ 0, <1 empty item>, [length]: 2, '01': 2 ]"
      );
      delete arr2['01'];
      arr2[2 ** 32 - 2] = 'max';
      arr2[2 ** 32 - 1] = 'too far';
      assert.strictEqual(
        util.inspect(arr2),
        "[ 0, <4294967293 empty items>, 'max', '4294967295': 'too far' ]"
      );

      const arr3 = [];
      arr3[-1] = -1;
      assert.strictEqual(util.inspect(arr3), "[ '-1': -1 ]");
    }

    // Indices out of bounds.
    {
      const arr = [];
      arr[2 ** 32] = true; // Not a valid array index.
      assert.strictEqual(util.inspect(arr), "[ '4294967296': true ]");
      arr[0] = true;
      arr[10] = true;
      assert.strictEqual(
        util.inspect(arr),
        "[ true, <9 empty items>, true, '4294967296': true ]"
      );
      arr[2 ** 32 - 2] = true;
      arr[2 ** 32 - 1] = true;
      arr[2 ** 32 + 1] = true;
      delete arr[0];
      delete arr[10];
      assert.strictEqual(
        util.inspect(arr),
        [
          '[',
          '<4294967294 empty items>,',
          'true,',
          "'4294967296': true,",
          "'4294967295': true,",
          "'4294967297': true\n]",
        ].join('\n  ')
      );
    }

    // Function with properties.
    {
      const value = () => {};
      value.aprop = 42;
      assert.strictEqual(
        util.inspect(value),
        '[Function: value] { aprop: 42 }'
      );
    }

    // Anonymous function with properties.
    {
      const value = (() => function () {})();
      value.aprop = 42;
      assert.strictEqual(
        util.inspect(value),
        '[Function (anonymous)] { aprop: 42 }'
      );
    }

    // Regular expressions with properties.
    {
      const value = /123/gi;
      value.aprop = 42;
      assert.strictEqual(util.inspect(value), '/123/gi { aprop: 42 }');
    }

    // Dates with properties.
    {
      const value = new Date('Sun, 14 Feb 2010 11:48:40 GMT');
      value.aprop = 42;
      assert.strictEqual(
        util.inspect(value),
        '2010-02-14T11:48:40.000Z { aprop: 42 }'
      );
    }

    // Test positive/negative zero.
    assert.strictEqual(util.inspect(0), '0');
    assert.strictEqual(util.inspect(-0), '-0');
    // Edge case from check.
    assert.strictEqual(util.inspect(-5e-324), '-5e-324');

    // Test for sparse array.
    {
      const a = ['foo', 'bar', 'baz'];
      assert.strictEqual(util.inspect(a), "[ 'foo', 'bar', 'baz' ]");
      delete a[1];
      assert.strictEqual(util.inspect(a), "[ 'foo', <1 empty item>, 'baz' ]");
      assert.strictEqual(
        util.inspect(a, true),
        "[ 'foo', <1 empty item>, 'baz', [length]: 3 ]"
      );
      assert.strictEqual(util.inspect(new Array(5)), '[ <5 empty items> ]');
      a[3] = 'bar';
      a[100] = 'qux';
      assert.strictEqual(
        util.inspect(a, { breakLength: Infinity }),
        "[ 'foo', <1 empty item>, 'baz', 'bar', <96 empty items>, 'qux' ]"
      );
      delete a[3];
      assert.strictEqual(
        util.inspect(a, { maxArrayLength: 4 }),
        "[ 'foo', <1 empty item>, 'baz', <97 empty items>, ... 1 more item ]"
      );
      // test 4 special case
      assert.strictEqual(
        util.inspect(a, {
          maxArrayLength: 2,
        }),
        "[ 'foo', <1 empty item>, ... 99 more items ]"
      );
    }

    // Test for property descriptors.
    {
      const getter = Object.create(null, {
        a: {
          get: function () {
            return 'aaa';
          },
        },
      });
      const setter = Object.create(null, {
        b: {
          set: function () {},
        },
      });
      const getterAndSetter = Object.create(null, {
        c: {
          get: function () {
            return 'ccc';
          },
          set: function () {},
        },
      });
      assert.strictEqual(
        util.inspect(getter, true),
        '[Object: null prototype] { [a]: [Getter] }'
      );
      assert.strictEqual(
        util.inspect(setter, true),
        '[Object: null prototype] { [b]: [Setter] }'
      );
      assert.strictEqual(
        util.inspect(getterAndSetter, true),
        '[Object: null prototype] { [c]: [Getter/Setter] }'
      );
    }

    // Exceptions should print the error message, not '{}'.
    {
      [
        new Error(),
        new Error('FAIL'),
        new TypeError('FAIL'),
        new SyntaxError('FAIL'),
      ].forEach((err) => {
        assert.strictEqual(util.inspect(err), err.stack);
      });
      assert.throws(
        () => undef(), // eslint-disable-line no-undef
        (e) => {
          assert.strictEqual(util.inspect(e), e.stack);
          return true;
        }
      );

      const ex = util.inspect(new Error('FAIL'), true);
      assert(ex.includes('Error: FAIL'));
      assert(ex.includes('[stack]'));
      assert(ex.includes('[message]'));
    }

    {
      const falsyCause1 = new Error('', { cause: false });
      delete falsyCause1.stack;
      const falsyCause2 = new Error(undefined, { cause: null });
      falsyCause2.stack = '';
      const undefinedCause = new Error('', { cause: undefined });
      undefinedCause.stack = '';

      assert.strictEqual(
        util.inspect(falsyCause1),
        '[Error] { [cause]: false }'
      );
      assert.strictEqual(
        util.inspect(falsyCause2),
        '[Error] { [cause]: null }'
      );
      assert.strictEqual(
        util.inspect(undefinedCause),
        '[Error] { [cause]: undefined }'
      );
    }

    {
      const tmp = Error.stackTraceLimit;
      Error.stackTraceLimit = 0;
      const err = new Error('foo');
      const err2 = new Error('foo\nbar');
      assert.strictEqual(util.inspect(err, { compact: true }), '[Error: foo]');
      assert(err.stack);
      delete err.stack;
      assert(!err.stack);
      assert.strictEqual(util.inspect(err, { compact: true }), '[Error: foo]');
      assert.strictEqual(
        util.inspect(err2, { compact: true }),
        '[Error: foo\nbar]'
      );

      err.bar = true;
      err2.bar = true;

      assert.strictEqual(
        util.inspect(err, { compact: true }),
        '{ [Error: foo] bar: true }'
      );
      assert.strictEqual(
        util.inspect(err2, { compact: true }),
        '{ [Error: foo\nbar]\n  bar: true }'
      );
      assert.strictEqual(
        util.inspect(err, { compact: true, breakLength: 5 }),
        '{ [Error: foo]\n  bar: true }'
      );
      assert.strictEqual(
        util.inspect(err, { compact: true, breakLength: 1 }),
        '{ [Error: foo]\n  bar:\n   true }'
      );
      assert.strictEqual(
        util.inspect(err2, { compact: true, breakLength: 5 }),
        '{ [Error: foo\nbar]\n  bar: true }'
      );
      assert.strictEqual(
        util.inspect(err, { compact: false }),
        '[Error: foo] {\n  bar: true\n}'
      );
      assert.strictEqual(
        util.inspect(err2, { compact: false }),
        '[Error: foo\nbar] {\n  bar: true\n}'
      );

      Error.stackTraceLimit = tmp;
    }

    // Prevent enumerable error properties from being printed.
    {
      let err = new Error('foobar');
      err.message = 'foobar';
      let out = util.inspect(err).split('\n');
      assert.strictEqual(out[0], 'Error: foobar');
      assert(out[1].startsWith('    at '));
      // Reset the error, the stack is otherwise not recreated.
      err = new Error();
      err.message = 'foobar';
      out = util.inspect(err).split('\n');
      assert.strictEqual(out[0], 'Error');
      assert(out[1].startsWith('    at '));
      assert.strictEqual(out[out.length - 2], "  message: 'foobar'");
      assert.strictEqual(out[out.length - 1], '}');
      // Reset the error, the stack is otherwise not recreated.
      err = new Error('foobar');
      err.name = 'Unique';
      Object.defineProperty(err, 'stack', {
        value: err.stack,
        enumerable: true,
      });
      out = util.inspect(err).split('\n');
      assert.strictEqual(out[0], 'Unique: foobar');
      assert(out[1].startsWith('    at '));
      err.name = 'Baz';
      out = util.inspect(err).split('\n');
      assert.strictEqual(out[0], 'Unique: foobar');
      assert.strictEqual(out[out.length - 2], "  name: 'Baz'");
      assert.strictEqual(out[out.length - 1], '}');
    }

    // Doesn't capture stack trace.
    {
      function BadCustomError(msg) {
        Error.call(this);
        Object.defineProperty(this, 'message', {
          value: msg,
          enumerable: false,
        });
        Object.defineProperty(this, 'name', {
          value: 'BadCustomError',
          enumerable: false,
        });
      }
      Object.setPrototypeOf(BadCustomError.prototype, Error.prototype);
      Object.setPrototypeOf(BadCustomError, Error);
      assert.strictEqual(
        util.inspect(new BadCustomError('foo')),
        '[BadCustomError: foo]'
      );
    }

    // Tampered error stack or name property (different type than string).
    // Note: Symbols are not supported by `Error#toString()` which is called by
    // accessing the `stack` property.
    [
      [404, '404 [RangeError]: foo', '[404]'],
      [0, '0 [RangeError]: foo', '[RangeError: foo]'],
      [0n, '0 [RangeError]: foo', '[RangeError: foo]'],
      [null, 'null: foo', '[RangeError: foo]'],
      [undefined, 'RangeError: foo', '[RangeError: foo]'],
      [false, 'false [RangeError]: foo', '[RangeError: foo]'],
      ['', 'foo', '[RangeError: foo]'],
      [[1, 2, 3], '1,2,3 [RangeError]: foo', '[[\n  1,\n  2,\n  3\n]]'],
    ].forEach(([value, outputStart, stack]) => {
      let err = new RangeError('foo');
      err.name = value;
      assert(
        util.inspect(err).startsWith(outputStart),
        util.format(
          'The name set to %o did not result in the expected output "%s"',
          value,
          outputStart
        )
      );

      err = new RangeError('foo');
      err.stack = value;
      assert.strictEqual(util.inspect(err), stack);
    });

    // https://github.com/nodejs/node-v0.x-archive/issues/1941
    assert.strictEqual(util.inspect({ __proto__: Date.prototype }), 'Date {}');

    // https://github.com/nodejs/node-v0.x-archive/issues/1944
    {
      const d = new Date();
      d.toUTCString = null;
      util.inspect(d);
    }

    // Should not throw.
    {
      const d = new Date();
      d.toISOString = null;
      util.inspect(d);
    }

    // Should not throw.
    {
      const r = /regexp/;
      r.toString = null;
      util.inspect(r);
    }

    // See https://github.com/nodejs/node-v0.x-archive/issues/2225
    {
      const x = { [util.inspect.custom]: util.inspect };
      assert(
        util
          .inspect(x)
          .includes(
            'Symbol(nodejs.util.inspect.custom): [Function: inspect] {\n'
          )
      );
    }

    // `util.inspect` should display the escaped value of a key.
    {
      const w = {
        '\\': 1,
        '\\\\': 2,
        '\\\\\\': 3,
        '\\\\\\\\': 4,
        '\n': 5,
        '\r': 6,
      };

      const y = ['a', 'b', 'c'];
      y['\\\\'] = 'd';
      y['\n'] = 'e';
      y['\r'] = 'f';

      assert.strictEqual(
        util.inspect(w),
        "{ '\\\\': 1, '\\\\\\\\': 2, '\\\\\\\\\\\\': 3, " +
          "'\\\\\\\\\\\\\\\\': 4, '\\n': 5, '\\r': 6 }"
      );
      assert.strictEqual(
        util.inspect(y),
        "[ 'a', 'b', 'c', '\\\\\\\\': 'd', " + "'\\n': 'e', '\\r': 'f' ]"
      );
    }

    // Escape unpaired surrogate pairs.
    {
      const edgeChar = String.fromCharCode(0xd799);

      for (let charCode = 0xd800; charCode < 0xdfff; charCode++) {
        const surrogate = String.fromCharCode(charCode);

        assert.strictEqual(
          util.inspect(surrogate),
          `'\\u${charCode.toString(16)}'`
        );
        assert.strictEqual(
          util.inspect(`${'a'.repeat(200)}${surrogate}`),
          `'${'a'.repeat(200)}\\u${charCode.toString(16)}'`
        );
        assert.strictEqual(
          util.inspect(`${surrogate}${'a'.repeat(200)}`),
          `'\\u${charCode.toString(16)}${'a'.repeat(200)}'`
        );
        if (charCode < 0xdc00) {
          const highSurrogate = surrogate;
          const lowSurrogate = String.fromCharCode(charCode + 1024);
          assert(
            !util
              .inspect(`${edgeChar}${highSurrogate}${lowSurrogate}${edgeChar}`)
              .includes('\\u')
          );
          assert.strictEqual(
            (
              util
                .inspect(`${highSurrogate}${highSurrogate}${lowSurrogate}`)
                .match(/\\u/g) ?? []
            ).length,
            1
          );
        } else {
          assert.strictEqual(
            util.inspect(`${edgeChar}${surrogate}${edgeChar}`),
            `'${edgeChar}\\u${charCode.toString(16)}${edgeChar}'`
          );
        }
      }
    }

    // Test util.inspect.styles and util.inspect.colors.
    {
      function testColorStyle(style, input) {
        const colorName = util.inspect.styles[style];
        let color = ['', ''];
        if (util.inspect.colors[colorName])
          color = util.inspect.colors[colorName];

        const withoutColor = util.inspect(input, false, 0, false);
        const withColor = util.inspect(input, false, 0, true);
        const expect = `\u001b[${color[0]}m${withoutColor}\u001b[${color[1]}m`;
        assert.strictEqual(
          withColor,
          expect,
          `util.inspect color for style ${style}`
        );
      }

      testColorStyle('special', function () {});
      testColorStyle('number', 123.456);
      testColorStyle('boolean', true);
      testColorStyle('undefined', undefined);
      testColorStyle('null', null);
      testColorStyle('string', 'test string');
      testColorStyle('date', new Date());
      testColorStyle('regexp', /regexp/);
    }

    // An object with "hasOwnProperty" overwritten should not throw.
    util.inspect({ hasOwnProperty: null });

    // New API, accepts an "options" object.
    {
      const subject = { foo: 'bar', hello: 31, a: { b: { c: { d: 0 } } } };
      Object.defineProperty(subject, 'hidden', {
        enumerable: false,
        value: null,
      });

      assert.strictEqual(
        util.inspect(subject, { showHidden: false }).includes('hidden'),
        false
      );
      assert.strictEqual(
        util.inspect(subject, { showHidden: true }).includes('hidden'),
        true
      );
      assert.strictEqual(
        util.inspect(subject, { colors: false }).includes('\u001b[32m'),
        false
      );
      assert.strictEqual(
        util.inspect(subject, { colors: true }).includes('\u001b[32m'),
        true
      );
      assert.strictEqual(
        util.inspect(subject, { depth: 2 }).includes('c: [Object]'),
        true
      );
      assert.strictEqual(
        util.inspect(subject, { depth: 0 }).includes('a: [Object]'),
        true
      );
      assert.strictEqual(
        util.inspect(subject, { depth: null }).includes('{ d: 0 }'),
        true
      );
      assert.strictEqual(
        util.inspect(subject, { depth: undefined }).includes('{ d: 0 }'),
        true
      );
    }

    {
      // "customInspect" option can enable/disable calling [util.inspect.custom]().
      const subject = { [util.inspect.custom]: () => 123 };

      assert.strictEqual(
        util.inspect(subject, { customInspect: true }).includes('123'),
        true
      );
      assert.strictEqual(
        util.inspect(subject, { customInspect: true }).includes('inspect'),
        false
      );
      assert.strictEqual(
        util.inspect(subject, { customInspect: false }).includes('123'),
        false
      );
      assert.strictEqual(
        util.inspect(subject, { customInspect: false }).includes('inspect'),
        true
      );

      // A custom [util.inspect.custom]() should be able to return other Objects.
      subject[util.inspect.custom] = () => ({ foo: 'bar' });

      assert.strictEqual(util.inspect(subject), "{ foo: 'bar' }");

      subject[util.inspect.custom] = commonMustCall((depth, opts, inspect) => {
        const clone = { ...opts };
        // This might change at some point but for now we keep the stylize function.
        // The function should either be documented or an alternative should be
        // implemented.
        assert.strictEqual(typeof opts.stylize, 'function');
        assert.strictEqual(opts.seen, undefined);
        assert.strictEqual(opts.budget, undefined);
        assert.strictEqual(opts.indentationLvl, undefined);
        assert.strictEqual(opts.showHidden, false);
        assert.strictEqual(inspect, util.inspect);
        assert.deepStrictEqual(
          new Set(Object.keys(inspect.defaultOptions).concat(['stylize'])),
          new Set(Object.keys(opts))
        );
        opts.showHidden = true;
        return {
          [inspect.custom]: commonMustCall((depth, opts2) => {
            assert.deepStrictEqual(clone, opts2);
          }),
        };
      });

      util.inspect(subject);

      // util.inspect.custom is a shared symbol which can be accessed as
      // Symbol.for("nodejs.util.inspect.custom").
      const inspect = Symbol.for('nodejs.util.inspect.custom');

      subject[inspect] = () => ({ baz: 'quux' });

      assert.strictEqual(util.inspect(subject), "{ baz: 'quux' }");

      subject[inspect] = (depth, opts) => {
        assert.strictEqual(opts.customInspectOptions, true);
        assert.strictEqual(opts.seen, null);
        return {};
      };

      util.inspect(subject, { customInspectOptions: true, seen: null });
    }

    {
      const subject = {
        [util.inspect.custom]: commonMustCall((depth, opts) => {
          assert.strictEqual(depth, null);
          assert.strictEqual(opts.compact, true);
        }),
      };
      util.inspect(subject, { depth: null, compact: true });
    }

    {
      // Returning `this` from a custom inspection function works.
      const subject = {
        a: 123,
        [util.inspect.custom]() {
          return this;
        },
      };
      const UIC = 'nodejs.util.inspect.custom';
      assert.strictEqual(
        util.inspect(subject),
        `{\n  a: 123,\n  Symbol(${UIC}): [Function: [${UIC}]]\n}`
      );
    }

    // Verify that it's possible to use the stylize function to manipulate input.
    assert.strictEqual(
      util.inspect([1, 2, 3], {
        stylize() {
          return 'x';
        },
      }),
      '[ x, x, x ]'
    );

    // Using `util.inspect` with "colors" option should produce as many lines as
    // without it.
    {
      function testLines(input) {
        const countLines = (str) => (str.match(/\n/g) || []).length;
        const withoutColor = util.inspect(input);
        const withColor = util.inspect(input, { colors: true });
        assert.strictEqual(countLines(withoutColor), countLines(withColor));
      }

      const bigArray = Array.from({ length: 100 }, (_value, index) => index);

      testLines([1, 2, 3, 4, 5, 6, 7]);
      testLines(bigArray);
      testLines({ foo: 'bar', baz: 35, b: { a: 35 } });
      testLines({
        a: { a: 3, b: 1, c: 1, d: 1, e: 1, f: 1, g: 1, h: 1 },
        b: 1,
      });
      testLines({
        foo: 'bar',
        baz: 35,
        b: { a: 35 },
        veryLongKey: 'very long value',
        evenLongerKey: ['with even longer value in array'],
      });
    }

    // Test boxed primitives output the correct values.
    assert.strictEqual(util.inspect(new String('test')), "[String: 'test']");
    assert.strictEqual(
      util.inspect(new String('test'), { colors: true }),
      "\u001b[32m[String: 'test']\u001b[39m"
    );
    assert.strictEqual(
      util.inspect(Object(Symbol('test'))),
      '[Symbol: Symbol(test)]'
    );
    assert.strictEqual(util.inspect(new Boolean(false)), '[Boolean: false]');
    assert.strictEqual(
      util.inspect(Object.setPrototypeOf(new Boolean(true), null)),
      '[Boolean (null prototype): true]'
    );
    assert.strictEqual(util.inspect(new Number(0)), '[Number: 0]');
    assert.strictEqual(
      util.inspect(
        Object.defineProperty(
          Object.setPrototypeOf(new Number(-0), Array.prototype),
          Symbol.toStringTag,
          { value: 'Foobar' }
        )
      ),
      '[Number (Array): -0] [Foobar]'
    );
    assert.strictEqual(util.inspect(new Number(-1.1)), '[Number: -1.1]');
    assert.strictEqual(util.inspect(new Number(13.37)), '[Number: 13.37]');

    // Test boxed primitives with own properties.
    {
      const str = new String('baz');
      str.foo = 'bar';
      assert.strictEqual(util.inspect(str), "[String: 'baz'] { foo: 'bar' }");

      const bool = new Boolean(true);
      bool.foo = 'bar';
      assert.strictEqual(util.inspect(bool), "[Boolean: true] { foo: 'bar' }");

      const num = new Number(13.37);
      num.foo = 'bar';
      assert.strictEqual(util.inspect(num), "[Number: 13.37] { foo: 'bar' }");

      const sym = Object(Symbol('foo'));
      sym.foo = 'bar';
      assert.strictEqual(
        util.inspect(sym),
        "[Symbol: Symbol(foo)] { foo: 'bar' }"
      );

      const big = Object(BigInt(55));
      big.foo = 'bar';
      assert.strictEqual(util.inspect(big), "[BigInt: 55n] { foo: 'bar' }");
    }

    // Test es6 Symbol.
    if (typeof Symbol !== 'undefined') {
      assert.strictEqual(util.inspect(Symbol()), 'Symbol()');
      assert.strictEqual(util.inspect(Symbol(123)), 'Symbol(123)');
      assert.strictEqual(util.inspect(Symbol('hi')), 'Symbol(hi)');
      assert.strictEqual(util.inspect([Symbol()]), '[ Symbol() ]');
      assert.strictEqual(util.inspect({ foo: Symbol() }), '{ foo: Symbol() }');

      const options = { showHidden: true };
      let subject = {};

      subject[Symbol('sym\nbol')] = 42;

      assert.strictEqual(util.inspect(subject), '{ Symbol(sym\\nbol): 42 }');
      assert.strictEqual(
        util.inspect(subject, options),
        '{ Symbol(sym\\nbol): 42 }'
      );

      Object.defineProperty(subject, Symbol(), {
        enumerable: false,
        value: 'non-enum',
      });
      assert.strictEqual(util.inspect(subject), '{ Symbol(sym\\nbol): 42 }');
      assert.strictEqual(
        util.inspect(subject, options),
        "{ Symbol(sym\\nbol): 42, [Symbol()]: 'non-enum' }"
      );

      subject = [1, 2, 3];
      subject[Symbol('symbol')] = 42;

      assert.strictEqual(
        util.inspect(subject),
        '[ 1, 2, 3, Symbol(symbol): 42 ]'
      );
    }

    // Test Set.
    {
      assert.strictEqual(util.inspect(new Set()), 'Set(0) {}');
      assert.strictEqual(
        util.inspect(new Set([1, 2, 3])),
        'Set(3) { 1, 2, 3 }'
      );
      assert.strictEqual(
        util.inspect(new Set([1, 2, 3]), { maxArrayLength: 1 }),
        'Set(3) { 1, ... 2 more items }'
      );
      const set = new Set(['foo']);
      set.bar = 42;
      assert.strictEqual(
        util.inspect(set, { showHidden: true }),
        "Set(1) { 'foo', bar: 42 }"
      );
    }

    // Test circular Set.
    {
      const set = new Set();
      set.add(set);
      assert.strictEqual(
        util.inspect(set),
        '<ref *1> Set(1) { [Circular *1] }'
      );
    }

    // Test Map.
    {
      assert.strictEqual(util.inspect(new Map()), 'Map(0) {}');
      assert.strictEqual(
        util.inspect(
          new Map([
            [1, 'a'],
            [2, 'b'],
            [3, 'c'],
          ])
        ),
        "Map(3) { 1 => 'a', 2 => 'b', 3 => 'c' }"
      );
      assert.strictEqual(
        util.inspect(
          new Map([
            [1, 'a'],
            [2, 'b'],
            [3, 'c'],
          ]),
          { maxArrayLength: 1 }
        ),
        "Map(3) { 1 => 'a', ... 2 more items }"
      );
      const map = new Map([['foo', null]]);
      map.bar = 42;
      assert.strictEqual(
        util.inspect(map, true),
        "Map(1) { 'foo' => null, bar: 42 }"
      );
    }

    // Test circular Map.
    {
      const map = new Map();
      map.set(map, 'map');
      assert.strictEqual(
        inspect(map),
        "<ref *1> Map(1) { [Circular *1] => 'map' }"
      );
      map.set(map, map);
      assert.strictEqual(
        inspect(map),
        '<ref *1> Map(1) { [Circular *1] => [Circular *1] }'
      );
      map.delete(map);
      map.set('map', map);
      assert.strictEqual(
        inspect(map),
        "<ref *1> Map(1) { 'map' => [Circular *1] }"
      );
    }

    // Test multiple circular references.
    {
      const obj = {};
      obj.a = [obj];
      obj.b = {};
      obj.b.inner = obj.b;
      obj.b.obj = obj;

      assert.strictEqual(
        inspect(obj),
        '<ref *1> {\n' +
          '  a: [ [Circular *1] ],\n' +
          '  b: <ref *2> { inner: [Circular *2], obj: [Circular *1] }\n' +
          '}'
      );
    }

    // Test Promise.
    {
      const resolved = Promise.resolve(3);
      assert.strictEqual(util.inspect(resolved), 'Promise { 3 }');

      const rejected = Promise.reject(3);
      assert.strictEqual(util.inspect(rejected), 'Promise { <rejected> 3 }');
      // Squelch UnhandledPromiseRejection.
      rejected.catch(() => {});

      const pending = new Promise(() => {});
      assert.strictEqual(util.inspect(pending), 'Promise { <pending> }');

      const promiseWithProperty = Promise.resolve('foo');
      promiseWithProperty.bar = 42;
      assert.strictEqual(
        util.inspect(promiseWithProperty),
        "Promise { 'foo', bar: 42 }"
      );
    }

    // Make sure it doesn't choke on polyfills. Unlike Set/Map, there is no standard
    // interface to synchronously inspect a Promise, so our techniques only work on
    // a bonafide native Promise.
    {
      const oldPromise = Promise;
      globalThis.Promise = function () {
        this.bar = 42;
      };
      assert.strictEqual(util.inspect(new Promise()), '{ bar: 42 }');
      globalThis.Promise = oldPromise;
    }

    // Test Map iterators.
    {
      const map = new Map([['foo', 'bar']]);
      assert.strictEqual(util.inspect(map.keys()), "[Map Iterator] { 'foo' }");
      const mapValues = map.values();
      Object.defineProperty(mapValues, Symbol.toStringTag, { value: 'Foo' });
      assert.strictEqual(
        util.inspect(mapValues),
        "[Foo] [Map Iterator] { 'bar' }"
      );
      map.set('A', 'B!');
      assert.strictEqual(
        util.inspect(map.entries(), { maxArrayLength: 1 }),
        "[Map Entries] { [ 'foo', 'bar' ], ... 1 more item }"
      );
      // Make sure the iterator doesn't get consumed.
      const keys = map.keys();
      assert.strictEqual(util.inspect(keys), "[Map Iterator] { 'foo', 'A' }");
      assert.strictEqual(util.inspect(keys), "[Map Iterator] { 'foo', 'A' }");
      keys.extra = true;
      assert.strictEqual(
        util.inspect(keys, { maxArrayLength: 0 }),
        '[Map Iterator] { ... 2 more items, extra: true }'
      );
    }

    // Test Set iterators.
    {
      const aSet = new Set([1]);
      assert.strictEqual(
        util.inspect(aSet.entries(), { compact: false }),
        '[Set Entries] {\n  [\n    1,\n    1\n  ]\n}'
      );
      aSet.add(3);
      assert.strictEqual(util.inspect(aSet.keys()), '[Set Iterator] { 1, 3 }');
      assert.strictEqual(
        util.inspect(aSet.values()),
        '[Set Iterator] { 1, 3 }'
      );
      const setEntries = aSet.entries();
      Object.defineProperty(setEntries, Symbol.toStringTag, { value: 'Foo' });
      assert.strictEqual(
        util.inspect(setEntries),
        '[Foo] [Set Entries] { [ 1, 1 ], [ 3, 3 ] }'
      );
      // Make sure the iterator doesn't get consumed.
      const keys = aSet.keys();
      Object.defineProperty(keys, Symbol.toStringTag, { value: null });
      assert.strictEqual(util.inspect(keys), '[Set Iterator] { 1, 3 }');
      assert.strictEqual(util.inspect(keys), '[Set Iterator] { 1, 3 }');
      keys.extra = true;
      assert.strictEqual(
        util.inspect(keys, { maxArrayLength: 1 }),
        '[Set Iterator] { 1, ... 1 more item, extra: true }'
      );
    }

    // Minimal inspection should still return as much information as possible about
    // the constructor and Symbol.toStringTag.
    {
      class Foo {
        get [Symbol.toStringTag]() {
          return 'ABC';
        }
      }
      const a = new Foo();
      assert.strictEqual(inspect(a, { depth: -1 }), 'Foo [ABC] {}');
      a.foo = true;
      assert.strictEqual(inspect(a, { depth: -1 }), '[Foo [ABC]]');
      Object.defineProperty(a, Symbol.toStringTag, {
        value: 'Foo',
        configurable: true,
        writable: true,
      });
      assert.strictEqual(inspect(a, { depth: -1 }), '[Foo]');
      // eslint-disable-next-line @typescript-eslint/no-dynamic-delete
      delete a[Symbol.toStringTag];
      Object.setPrototypeOf(a, null);
      assert.strictEqual(inspect(a, { depth: -1 }), '[Foo: null prototype]');
      delete a.foo;
      assert.strictEqual(inspect(a, { depth: -1 }), '[Foo: null prototype] {}');
      Object.defineProperty(a, Symbol.toStringTag, {
        value: 'ABC',
        configurable: true,
      });
      assert.strictEqual(
        inspect(a, { depth: -1 }),
        '[Foo: null prototype] [ABC] {}'
      );
      Object.defineProperty(a, Symbol.toStringTag, {
        value: 'Foo',
        configurable: true,
      });
      assert.strictEqual(
        inspect(a, { depth: -1 }),
        '[Object: null prototype] [Foo] {}'
      );
    }

    // Test alignment of items in container.
    // Assumes that the first numeric character is the start of an item.
    {
      function checkAlignment(container, start, lineX, end) {
        const lines = util.inspect(container).split('\n');
        lines.forEach((line, i) => {
          if (i === 0) {
            assert.strictEqual(line, start);
          } else if (i === lines.length - 1) {
            assert.strictEqual(line, end);
          } else {
            let expected = lineX.replace('X', i - 1);
            if (i !== lines.length - 2) expected += ',';
            assert.strictEqual(line, expected);
          }
        });
      }

      const bigArray = [];
      for (let i = 0; i < 100; i++) {
        bigArray.push(i);
      }

      const obj = {};
      bigArray.forEach((prop) => {
        obj[prop] = null;
      });

      checkAlignment(obj, '{', "  'X': null", '}');
      checkAlignment(new Set(bigArray), 'Set(100) {', '  X', '}');
      checkAlignment(
        new Map(bigArray.map((number) => [number, null])),
        'Map(100) {',
        '  X => null',
        '}'
      );
    }

    // Test display of constructors.
    {
      class ObjectSubclass {}
      class ArraySubclass extends Array {}
      class SetSubclass extends Set {}
      class MapSubclass extends Map {}
      class PromiseSubclass extends Promise {}
      class SymbolNameClass {
        static name = Symbol('name');
      }

      const x = new ObjectSubclass();
      x.foo = 42;
      assert.strictEqual(util.inspect(x), 'ObjectSubclass { foo: 42 }');
      assert.strictEqual(
        util.inspect(new ArraySubclass(1, 2, 3)),
        'ArraySubclass(3) [ 1, 2, 3 ]'
      );
      assert.strictEqual(
        util.inspect(new SetSubclass([1, 2, 3])),
        'SetSubclass(3) [Set] { 1, 2, 3 }'
      );
      assert.strictEqual(
        util.inspect(new MapSubclass([['foo', 42]])),
        "MapSubclass(1) [Map] { 'foo' => 42 }"
      );
      assert.strictEqual(
        util.inspect(new PromiseSubclass(() => {})),
        'PromiseSubclass [Promise] { <pending> }'
      );
      assert.strictEqual(
        util.inspect(new SymbolNameClass()),
        'Symbol(name) {}'
      );
      assert.strictEqual(
        util.inspect(
          { a: { b: new ArraySubclass([1, [2], 3]) } },
          { depth: 1 }
        ),
        '{ a: { b: [ArraySubclass] } }'
      );
      assert.strictEqual(
        util.inspect(Object.setPrototypeOf(x, null)),
        '[ObjectSubclass: null prototype] { foo: 42 }'
      );
    }

    // Empty and circular before depth.
    {
      const arr = [[[[]]]];
      assert.strictEqual(util.inspect(arr), '[ [ [ [] ] ] ]');
      arr[0][0][0][0] = [];
      assert.strictEqual(util.inspect(arr), '[ [ [ [Array] ] ] ]');
      arr[0][0][0] = {};
      assert.strictEqual(util.inspect(arr), '[ [ [ {} ] ] ]');
      arr[0][0][0] = { a: 2 };
      assert.strictEqual(util.inspect(arr), '[ [ [ [Object] ] ] ]');
      arr[0][0][0] = arr;
      assert.strictEqual(
        util.inspect(arr),
        '<ref *1> [ [ [ [Circular *1] ] ] ]'
      );
      arr[0][0][0] = arr[0][0];
      assert.strictEqual(
        util.inspect(arr),
        '[ [ <ref *1> [ [Circular *1] ] ] ]'
      );
    }

    // Corner cases.
    {
      const x = { constructor: 42 };
      assert.strictEqual(util.inspect(x), '{ constructor: 42 }');
    }

    {
      const x = {};
      Object.defineProperty(x, 'constructor', {
        get: function () {
          throw new Error('should not access constructor');
        },
        enumerable: true,
      });
      assert.strictEqual(util.inspect(x), '{ constructor: [Getter] }');
    }

    {
      const x = new (function () {})();
      assert.strictEqual(util.inspect(x), '{}');
    }

    {
      const x = { __proto__: null };
      assert.strictEqual(util.inspect(x), '[Object: null prototype] {}');
    }

    {
      const x = [];
      x[''] = 1;
      assert.strictEqual(util.inspect(x), "[ '': 1 ]");
    }

    // The following maxArrayLength tests were introduced after v6.0.0 was released.
    // Do not backport to v5/v4 unless all of
    // https://github.com/nodejs/node/pull/6334 is backported.
    {
      const x = Array.from({ length: 101 });
      assert(util.inspect(x).endsWith('1 more item\n]'));
      assert(
        !util.inspect(x, { maxArrayLength: 101 }).endsWith('1 more item\n]')
      );
      assert.strictEqual(
        util.inspect(x, { maxArrayLength: -1 }),
        '[ ... 101 more items ]'
      );
      assert.strictEqual(
        util.inspect(x, { maxArrayLength: 0 }),
        '[ ... 101 more items ]'
      );
    }

    {
      const x = Array.from({ length: 101 });
      assert.strictEqual(
        util.inspect(x, { maxArrayLength: 0 }),
        '[ ... 101 more items ]'
      );
      assert(
        !util.inspect(x, { maxArrayLength: null }).endsWith('1 more item\n]')
      );
      assert(
        !util.inspect(x, { maxArrayLength: Infinity }).endsWith('1 more item ]')
      );
    }

    {
      const x = new Uint8Array(101);
      assert(util.inspect(x).endsWith('1 more item\n]'));
      assert(!util.inspect(x, { maxArrayLength: 101 }).includes('1 more item'));
      assert.strictEqual(
        util.inspect(x, { maxArrayLength: 0 }),
        'Uint8Array(101) [ ... 101 more items ]'
      );
      assert(
        !util.inspect(x, { maxArrayLength: null }).includes('1 more item')
      );
      assert(
        util.inspect(x, { maxArrayLength: Infinity }).endsWith(' 0, 0\n]')
      );
    }

    {
      const obj = { foo: 'abc', bar: 'xyz' };
      const oneLine = util.inspect(obj, { breakLength: Infinity });
      // Subtract four for the object's two curly braces and two spaces of padding.
      // Add one more to satisfy the strictly greater than condition in the code.
      const breakpoint = oneLine.length - 5;
      const twoLines = util.inspect(obj, { breakLength: breakpoint });

      assert.strictEqual(oneLine, "{ foo: 'abc', bar: 'xyz' }");
      assert.strictEqual(
        util.inspect(obj, { breakLength: breakpoint + 1 }),
        twoLines
      );
      assert.strictEqual(twoLines, "{\n  foo: 'abc',\n  bar: 'xyz'\n}");
    }

    // util.inspect.defaultOptions tests.
    {
      const arr = Array.from({ length: 101 });
      const obj = { a: { a: { a: { a: 1 } } } };

      const oldOptions = { ...util.inspect.defaultOptions };

      // Set single option through property assignment.
      util.inspect.defaultOptions.maxArrayLength = null;
      assert.doesNotMatch(util.inspect(arr), /1 more item/);
      util.inspect.defaultOptions.maxArrayLength = oldOptions.maxArrayLength;
      assert.match(util.inspect(arr), /1 more item/);
      util.inspect.defaultOptions.depth = null;
      assert.doesNotMatch(util.inspect(obj), /Object/);
      util.inspect.defaultOptions.depth = oldOptions.depth;
      assert.match(util.inspect(obj), /Object/);
      assert.strictEqual(
        JSON.stringify(util.inspect.defaultOptions),
        JSON.stringify(oldOptions)
      );

      // Set multiple options through object assignment.
      util.inspect.defaultOptions = { maxArrayLength: null, depth: 2 };
      assert.doesNotMatch(util.inspect(arr), /1 more item/);
      assert.match(util.inspect(obj), /Object/);
      util.inspect.defaultOptions = oldOptions;
      assert.match(util.inspect(arr), /1 more item/);
      assert.match(util.inspect(obj), /Object/);
      assert.strictEqual(
        JSON.stringify(util.inspect.defaultOptions),
        JSON.stringify(oldOptions)
      );

      assert.throws(
        () => {
          util.inspect.defaultOptions = null;
        },
        {
          code: 'ERR_INVALID_ARG_TYPE',
          name: 'TypeError',
          message:
            'The "options" argument must be of type object. ' + 'Received null',
        }
      );

      assert.throws(
        () => {
          util.inspect.defaultOptions = 'bad';
        },
        {
          code: 'ERR_INVALID_ARG_TYPE',
          name: 'TypeError',
          message:
            'The "options" argument must be of type object. ' +
            "Received type string ('bad')",
        }
      );
    }

    // Setting custom inspect property to a non-function should do nothing.
    {
      const obj = { [util.inspect.custom]: 'fhqwhgads' };
      assert.strictEqual(
        util.inspect(obj),
        "{ Symbol(nodejs.util.inspect.custom): 'fhqwhgads' }"
      );
    }

    {
      // @@toStringTag
      const obj = { [Symbol.toStringTag]: 'a' };
      assert.strictEqual(
        util.inspect(obj),
        "{ Symbol(Symbol.toStringTag): 'a' }"
      );
      Object.defineProperty(obj, Symbol.toStringTag, {
        value: 'a',
        enumerable: false,
      });
      assert.strictEqual(util.inspect(obj), 'Object [a] {}');
      assert.strictEqual(
        util.inspect(obj, { showHidden: true }),
        "{ [Symbol(Symbol.toStringTag)]: 'a' }"
      );

      class Foo {
        constructor() {
          this.foo = 'bar';
        }

        get [Symbol.toStringTag]() {
          return this.foo;
        }
      }

      assert.strictEqual(
        util.inspect(
          Object.create(null, { [Symbol.toStringTag]: { value: 'foo' } })
        ),
        '[Object: null prototype] [foo] {}'
      );

      assert.strictEqual(util.inspect(new Foo()), "Foo [bar] { foo: 'bar' }");

      assert.strictEqual(
        util.inspect(new (class extends Foo {})()),
        "Foo [bar] { foo: 'bar' }"
      );

      assert.strictEqual(
        util.inspect(
          Object.create(
            { __proto__: Foo.prototype },
            {
              foo: { value: 'bar', enumerable: true },
            }
          )
        ),
        "Foo [bar] { foo: 'bar' }"
      );

      class ThrowingClass {
        get [Symbol.toStringTag]() {
          throw new Error('toStringTag error');
        }
      }

      assert.strictEqual(util.inspect(new ThrowingClass()), 'ThrowingClass {}');

      class NotStringClass {
        get [Symbol.toStringTag]() {
          return null;
        }
      }

      assert.strictEqual(
        util.inspect(new NotStringClass()),
        'NotStringClass {}'
      );
    }

    {
      const o = {
        a: [
          1,
          2,
          [
            [
              'Lorem ipsum dolor\nsit amet,\tconsectetur adipiscing elit, sed do ' +
                'eiusmod tempor incididunt ut labore et dolore magna aliqua.',
              'test',
              'foo',
            ],
          ],
          4,
        ],
        b: new Map([
          ['za', 1],
          ['zb', 'test'],
        ]),
      };

      let out = util.inspect(o, { compact: true, depth: 5, breakLength: 80 });
      let expect = [
        '{ a:',
        '   [ 1,',
        '     2,',
        "     [ [ 'Lorem ipsum dolor\\nsit amet,\\tconsectetur adipiscing elit, " +
          "sed do eiusmod tempor incididunt ut labore et dolore magna aliqua.',",
        "         'test',",
        "         'foo' ] ],",
        '     4 ],',
        "  b: Map(2) { 'za' => 1, 'zb' => 'test' } }",
      ].join('\n');
      assert.strictEqual(out, expect);

      out = util.inspect(o, { compact: false, depth: 5, breakLength: 60 });
      expect = [
        '{',
        '  a: [',
        '    1,',
        '    2,',
        '    [',
        '      [',
        "        'Lorem ipsum dolor\\n' +",
        "          'sit amet,\\tconsectetur adipiscing elit, sed do eiusmod " +
          "tempor incididunt ut labore et dolore magna aliqua.',",
        "        'test',",
        "        'foo'",
        '      ]',
        '    ],',
        '    4',
        '  ],',
        '  b: Map(2) {',
        "    'za' => 1,",
        "    'zb' => 'test'",
        '  }',
        '}',
      ].join('\n');
      assert.strictEqual(out, expect);

      out = util.inspect(o.a[2][0][0], { compact: false, breakLength: 30 });
      expect = [
        "'Lorem ipsum dolor\\n' +",
        "  'sit amet,\\tconsectetur adipiscing elit, sed do eiusmod tempor " +
          "incididunt ut labore et dolore magna aliqua.'",
      ].join('\n');
      assert.strictEqual(out, expect);

      out = util.inspect('12345678901234567890123456789012345678901234567890', {
        compact: false,
        breakLength: 3,
      });
      expect = "'12345678901234567890123456789012345678901234567890'";
      assert.strictEqual(out, expect);

      out = util.inspect(
        '12 45 78 01 34 67 90 23 56 89 123456789012345678901234567890',
        { compact: false, breakLength: 3 }
      );
      expect = [
        "'12 45 78 01 34 67 90 23 56 89 123456789012345678901234567890'",
      ].join('\n');
      assert.strictEqual(out, expect);

      o.a = () => {};
      o.b = new Number(3);
      out = util.inspect(o, { compact: false, breakLength: 3 });
      expect = [
        '{',
        '  a: [Function (anonymous)],',
        '  b: [Number: 3]',
        '}',
      ].join('\n');
      assert.strictEqual(out, expect);

      out = util.inspect(o, {
        compact: false,
        breakLength: 3,
        showHidden: true,
      });
      expect = [
        '{',
        '  a: [Function (anonymous)] {',
        '    [length]: 0,',
        "    [name]: ''",
        '  },',
        '  b: [Number: 3]',
        '}',
      ].join('\n');
      assert.strictEqual(out, expect);

      o[util.inspect.custom] = () => 42;
      out = util.inspect(o, { compact: false, breakLength: 3 });
      expect = '42';
      assert.strictEqual(out, expect);

      o[util.inspect.custom] = () => '12 45 78 01 34 67 90 23';
      out = util.inspect(o, { compact: false, breakLength: 3 });
      expect = '12 45 78 01 34 67 90 23';
      assert.strictEqual(out, expect);

      o[util.inspect.custom] = () => ({ a: '12 45 78 01 34 67 90 23' });
      out = util.inspect(o, { compact: false, breakLength: 3 });
      expect = "{\n  a: '12 45 78 01 34 67 90 23'\n}";
      assert.strictEqual(out, expect);
    }

    // Check compact indentation.
    {
      const typed = new Uint8Array();
      typed.buffer.foo = true;
      const set = new Set([[1, 2]]);
      const promise = Promise.resolve([[1, set]]);
      const map = new Map([[promise, typed]]);
      map.set(set.values(), map.values());

      let out = util.inspect(map, {
        compact: false,
        showHidden: true,
        depth: 9,
      });
      let expected = [
        'Map(2) {',
        '  Promise {',
        '    [',
        '      [',
        '        1,',
        '        Set(1) {',
        '          [',
        '            1,',
        '            2,',
        '            [length]: 2',
        '          ]',
        '        },',
        '        [length]: 2',
        '      ],',
        '      [length]: 1',
        '    ]',
        '  } => Uint8Array(0) [',
        '    [BYTES_PER_ELEMENT]: 1,',
        '    [length]: 0,',
        '    [byteLength]: 0,',
        '    [byteOffset]: 0,',
        '    [buffer]: ArrayBuffer {',
        '      [byteLength]: 0,',
        '      foo: true',
        '    }',
        '  ],',
        '  [Set Iterator] {',
        '    [',
        '      1,',
        '      2,',
        '      [length]: 2',
        '    ],',
        "    [Symbol(Symbol.toStringTag)]: 'Set Iterator'",
        '  } => <ref *1> [Map Iterator] {',
        '    Uint8Array(0) [',
        '      [BYTES_PER_ELEMENT]: 1,',
        '      [length]: 0,',
        '      [byteLength]: 0,',
        '      [byteOffset]: 0,',
        '      [buffer]: ArrayBuffer {',
        '        [byteLength]: 0,',
        '        foo: true',
        '      }',
        '    ],',
        '    [Circular *1],',
        "    [Symbol(Symbol.toStringTag)]: 'Map Iterator'",
        '  }',
        '}',
      ].join('\n');

      assert.strict.equal(out, expected);

      out = util.inspect(map, { compact: 2, showHidden: true, depth: 9 });

      expected = [
        'Map(2) {',
        '  Promise {',
        '    [',
        '      [',
        '        1,',
        '        Set(1) { [ 1, 2, [length]: 2 ] },',
        '        [length]: 2',
        '      ],',
        '      [length]: 1',
        '    ]',
        '  } => Uint8Array(0) [',
        '    [BYTES_PER_ELEMENT]: 1,',
        '    [length]: 0,',
        '    [byteLength]: 0,',
        '    [byteOffset]: 0,',
        '    [buffer]: ArrayBuffer { [byteLength]: 0, foo: true }',
        '  ],',
        '  [Set Iterator] {',
        '    [ 1, 2, [length]: 2 ],',
        "    [Symbol(Symbol.toStringTag)]: 'Set Iterator'",
        '  } => <ref *1> [Map Iterator] {',
        '    Uint8Array(0) [',
        '      [BYTES_PER_ELEMENT]: 1,',
        '      [length]: 0,',
        '      [byteLength]: 0,',
        '      [byteOffset]: 0,',
        '      [buffer]: ArrayBuffer { [byteLength]: 0, foo: true }',
        '    ],',
        '    [Circular *1],',
        "    [Symbol(Symbol.toStringTag)]: 'Map Iterator'",
        '  }',
        '}',
      ].join('\n');

      assert.strict.equal(out, expected);

      out = util.inspect(map, {
        showHidden: true,
        depth: 9,
        breakLength: 4,
        compact: true,
      });
      expected = [
        'Map(2) {',
        '  Promise {',
        '    [ [ 1,',
        '        Set(1) {',
        '          [ 1,',
        '            2,',
        '            [length]: 2 ] },',
        '        [length]: 2 ],',
        '      [length]: 1 ] } => Uint8Array(0) [',
        '    [BYTES_PER_ELEMENT]: 1,',
        '    [length]: 0,',
        '    [byteLength]: 0,',
        '    [byteOffset]: 0,',
        '    [buffer]: ArrayBuffer {',
        '      [byteLength]: 0,',
        '      foo: true } ],',
        '  [Set Iterator] {',
        '    [ 1,',
        '      2,',
        '      [length]: 2 ],',
        '    [Symbol(Symbol.toStringTag)]:',
        "     'Set Iterator' } => <ref *1> [Map Iterator] {",
        '    Uint8Array(0) [',
        '      [BYTES_PER_ELEMENT]: 1,',
        '      [length]: 0,',
        '      [byteLength]: 0,',
        '      [byteOffset]: 0,',
        '      [buffer]: ArrayBuffer {',
        '        [byteLength]: 0,',
        '        foo: true } ],',
        '    [Circular *1],',
        '    [Symbol(Symbol.toStringTag)]:',
        "     'Map Iterator' } }",
      ].join('\n');

      assert.strict.equal(out, expected);
    }

    {
      // Test WeakMap && WeakSet
      const obj = {};
      const arr = [];
      const weakMap = new WeakMap([
        [obj, arr],
        [arr, obj],
      ]);
      let out = util.inspect(weakMap, { showHidden: true });
      let expect = 'WeakMap { [ [length]: 0 ] => {}, {} => [ [length]: 0 ] }';
      assert.strictEqual(out, expect);

      out = util.inspect(weakMap);
      expect = 'WeakMap { <items unknown> }';
      assert.strictEqual(out, expect);

      out = util.inspect(weakMap, { maxArrayLength: 0, showHidden: true });
      expect = 'WeakMap { ... 2 more items }';
      assert.strictEqual(out, expect);

      weakMap.extra = true;
      out = util.inspect(weakMap, { maxArrayLength: 1, showHidden: true });
      // It is not possible to determine the output reliable.
      expect =
        'WeakMap { [ [length]: 0 ] => {}, ... 1 more item, extra: true }';
      let expectAlt =
        'WeakMap { {} => [ [length]: 0 ], ... 1 more item, ' + 'extra: true }';
      assert(
        out === expect || out === expectAlt,
        `Found: "${out}"\nrather than: "${expect}"\nor: "${expectAlt}"`
      );

      // Test WeakSet
      arr.push(1);
      const weakSet = new WeakSet([obj, arr]);
      out = util.inspect(weakSet, { showHidden: true });
      expect = 'WeakSet { [ 1, [length]: 1 ], {} }';
      assert.strictEqual(out, expect);

      out = util.inspect(weakSet);
      expect = 'WeakSet { <items unknown> }';
      assert.strictEqual(out, expect);

      out = util.inspect(weakSet, { maxArrayLength: -2, showHidden: true });
      expect = 'WeakSet { ... 2 more items }';
      assert.strictEqual(out, expect);

      weakSet.extra = true;
      out = util.inspect(weakSet, { maxArrayLength: 1, showHidden: true });
      // It is not possible to determine the output reliable.
      expect = 'WeakSet { {}, ... 1 more item, extra: true }';
      expectAlt =
        'WeakSet { [ 1, [length]: 1 ], ... 1 more item, extra: true }';
      assert(
        out === expect || out === expectAlt,
        `Found: "${out}"\nrather than: "${expect}"\nor: "${expectAlt}"`
      );
      // Keep references to the WeakMap entries, otherwise they could be GC'ed too
      // early.
      assert(obj && arr);
    }

    {
      // Test argument objects.
      const args = (function () {
        return arguments;
      })('a');
      assert.strictEqual(util.inspect(args), "[Arguments] { '0': 'a' }");
    }

    {
      // Test that a long linked list can be inspected without throwing an error.
      const list = {};
      let head = list;
      // A linked list of length 100k should be inspectable in some way, even though
      // the real cutoff value is much lower than 100k.
      for (let i = 0; i < 100000; i++) head = head.next = {};
      assert.strictEqual(
        util.inspect(list),
        '{ next: { next: { next: [Object] } } }'
      );
      const longList = util.inspect(list, { depth: Infinity });
      const match = longList.match(/next/g);
      assert(match.length > 500 && match.length < 10000);
      assert(
        longList.includes(
          '[Object: Inspection interrupted ' +
            'prematurely. Maximum call stack size exceeded.]'
        )
      );
    }

    // Do not escape single quotes if no double quote or backtick is present.
    assert.strictEqual(util.inspect("'"), '"\'"');
    assert.strictEqual(util.inspect('"\''), '`"\'`');
    assert.strictEqual(util.inspect('"\'${a}'), "'\"\\'${a}'");

    // Errors should visualize as much information as possible.
    // If the name is not included in the stack, visualize it as well.
    [
      [class Foo extends TypeError {}, 'test'],
      [class Foo extends TypeError {}, undefined],
      [class BarError extends Error {}, 'test'],
      [
        class BazError extends Error {
          get name() {
            return 'BazError';
          }
        },
        undefined,
      ],
    ].forEach(([Class, message], i) => {
      console.log('Test %i', i);
      const foo = new Class(message);
      const name = foo.name;
      const extra = Class.name.includes('Error') ? '' : ` [${foo.name}]`;
      assert(
        util
          .inspect(foo)
          .startsWith(
            `${Class.name}${extra}${message ? `: ${message}` : '\n'}`
          ),
        util.inspect(foo)
      );
      Object.defineProperty(foo, Symbol.toStringTag, {
        value: 'WOW',
        writable: true,
        configurable: true,
      });
      const stack = foo.stack;
      foo.stack = 'This is a stack';
      assert.strictEqual(util.inspect(foo), '[This is a stack]');
      foo.stack = stack;
      assert(
        util
          .inspect(foo)
          .startsWith(
            `${Class.name} [WOW]${extra}${message ? `: ${message}` : '\n'}`
          ),
        util.inspect(foo)
      );
      Object.setPrototypeOf(foo, null);
      assert(
        util
          .inspect(foo)
          .startsWith(
            `[${name}: null prototype] [WOW]${message ? `: ${message}` : '\n'}`
          ),
        util.inspect(foo)
      );
      foo.bar = true;
      // eslint-disable-next-line @typescript-eslint/no-dynamic-delete
      delete foo[Symbol.toStringTag];
      assert(
        util
          .inspect(foo)
          .startsWith(
            `[${name}: null prototype]${message ? `: ${message}` : '\n'}`
          ),
        util.inspect(foo)
      );
      foo.stack = 'This is a stack';
      assert.strictEqual(
        util.inspect(foo),
        '[[Error: null prototype]: This is a stack] { bar: true }'
      );
      foo.stack = stack.split('\n')[0];
      assert.strictEqual(
        util.inspect(foo),
        `[[${name}: null prototype]${message ? `: ${message}` : ''}] { bar: true }`
      );
    });

    // Verify that classes are properly inspected.
    [
      // The whitespace is intentional.
      [class {}, '[class (anonymous)]'],
      [
        class extends Error {
          log() {}
        },
        '[class (anonymous) extends Error]',
      ],
      [
        class A {
          constructor(a) {
            this.a = a;
          }
          log() {
            return this.a;
          }
        },
        '[class A]',
      ],
      [
        class // Random { // comments /* */ are part of the toString() result
        äß /**/
          extends /*{*/ TypeError {},
        '[class äß extends TypeError]',
      ],
      /* The whitespace and new line is intended! */
      // Foobar !!!
      [
        class X extends /****/ Error {
          // More comments
        },
        '[class X extends Error]',
      ],
    ].forEach(([clazz, string]) => {
      const inspected = util.inspect(clazz);
      assert.strictEqual(inspected, string);
      Object.defineProperty(clazz, Symbol.toStringTag, {
        value: 'Woohoo',
      });
      const parts = inspected.slice(0, -1).split(' ');
      const [, name, ...rest] = parts;
      rest.unshift('[Woohoo]');
      if (rest.length) {
        rest[rest.length - 1] += ']';
      }
      assert.strictEqual(
        util.inspect(clazz),
        ['[class', name, ...rest].join(' ')
      );
      if (rest.length) {
        rest[rest.length - 1] = rest[rest.length - 1].slice(0, -1);
        rest.length = 1;
      }
      Object.setPrototypeOf(clazz, Map.prototype);
      assert.strictEqual(
        util.inspect(clazz),
        ['[class', name, '[Map]', ...rest].join(' ') + ']'
      );
      Object.setPrototypeOf(clazz, null);
      assert.strictEqual(
        util.inspect(clazz),
        ['[class', name, ...rest, 'extends [null prototype]]'].join(' ')
      );
      Object.defineProperty(clazz, 'name', { value: 'Foo' });
      const res = ['[class', 'Foo', ...rest, 'extends [null prototype]]'].join(
        ' '
      );
      assert.strictEqual(util.inspect(clazz), res);
      clazz.foo = true;
      assert.strictEqual(util.inspect(clazz), `${res} { foo: true }`);
    });

    // "class" properties should not be detected as "class".
    {
      let obj = { class() {} };
      assert.strictEqual(util.inspect(obj), '{ class: [Function: class] }');
      obj = { class: () => {} };
      assert.strictEqual(util.inspect(obj), '{ class: [Function: class] }');
      obj = { ['class Foo {}']() {} };
      assert.strictEqual(
        util.inspect(obj),
        "{ 'class Foo {}': [Function: class Foo {}] }"
      );
      function Foo() {}
      Object.defineProperty(Foo, 'toString', { value: () => 'class Foo {}' });
      assert.strictEqual(util.inspect(Foo), '[Function: Foo]');
      function fn() {}
      Object.defineProperty(fn, 'name', { value: 'class Foo {}' });
      assert.strictEqual(util.inspect(fn), '[Function: class Foo {}]');
    }

    // Verify that throwing in valueOf and toString still produces nice results.
    [
      [new String(55), "[String: '55']"],
      [new Boolean(true), '[Boolean: true]'],
      [new Number(55), '[Number: 55]'],
      [Object(BigInt(55)), '[BigInt: 55n]'],
      [Object(Symbol('foo')), '[Symbol: Symbol(foo)]'],
      [function () {}, '[Function (anonymous)]'],
      [() => {}, '[Function (anonymous)]'],
      [[1, 2], '[ 1, 2 ]'],
      // eslint-disable-next-line no-sparse-arrays
      [[, , 5, , , ,], '[ <2 empty items>, 5, <3 empty items> ]'],
      [{ a: 5 }, '{ a: 5 }'],
      [new Set([1, 2]), 'Set(2) { 1, 2 }'],
      [new Map([[1, 2]]), 'Map(1) { 1 => 2 }'],
      [new Set([1, 2]).entries(), '[Set Entries] { [ 1, 1 ], [ 2, 2 ] }'],
      [new Map([[1, 2]]).keys(), '[Map Iterator] { 1 }'],
      [new Date(2000), '1970-01-01T00:00:02.000Z'],
      [new Uint8Array(2), 'Uint8Array(2) [ 0, 0 ]'],
      [
        new Promise((resolve) => setTimeout(resolve, 10)),
        'Promise { <pending> }',
      ],
      [new WeakSet(), 'WeakSet { <items unknown> }'],
      [new WeakMap(), 'WeakMap { <items unknown> }'],
      [/foobar/g, '/foobar/g'],
    ].forEach(([value, expected]) => {
      Object.defineProperty(value, 'valueOf', {
        get() {
          throw new Error('valueOf');
        },
      });
      Object.defineProperty(value, 'toString', {
        get() {
          throw new Error('toString');
        },
      });
      assert.strictEqual(util.inspect(value), expected);
      value.foo = 'bar';
      assert.notStrictEqual(util.inspect(value), expected);
      delete value.foo;
      value[Symbol('foo')] = 'yeah';
      assert.notStrictEqual(util.inspect(value), expected);
    });

    // Verify that having no prototype still produces nice results.
    [
      [[1, 3, 4], '[Array(3): null prototype] [ 1, 3, 4 ]'],
      [new Set([1, 2]), '[Set(2): null prototype] { 1, 2 }'],
      [new Map([[1, 2]]), '[Map(1): null prototype] { 1 => 2 }'],
      [
        new Promise((resolve) => setTimeout(resolve, 10)),
        '[Promise: null prototype] { <pending> }',
      ],
      [new WeakSet(), '[WeakSet: null prototype] { <items unknown> }'],
      [new WeakMap(), '[WeakMap: null prototype] { <items unknown> }'],
      [new Uint8Array(2), '[Uint8Array(2): null prototype] [ 0, 0 ]'],
      [new Uint16Array(2), '[Uint16Array(2): null prototype] [ 0, 0 ]'],
      [new Uint32Array(2), '[Uint32Array(2): null prototype] [ 0, 0 ]'],
      [new Int8Array(2), '[Int8Array(2): null prototype] [ 0, 0 ]'],
      [new Int16Array(2), '[Int16Array(2): null prototype] [ 0, 0 ]'],
      [new Int32Array(2), '[Int32Array(2): null prototype] [ 0, 0 ]'],
      [new Float16Array(2), '[Float16Array(2): null prototype] [ 0, 0 ]'],
      [new Float32Array(2), '[Float32Array(2): null prototype] [ 0, 0 ]'],
      [new Float64Array(2), '[Float64Array(2): null prototype] [ 0, 0 ]'],
      [new BigInt64Array(2), '[BigInt64Array(2): null prototype] [ 0n, 0n ]'],
      [new BigUint64Array(2), '[BigUint64Array(2): null prototype] [ 0n, 0n ]'],
      [
        new ArrayBuffer(16),
        '[ArrayBuffer: null prototype] {\n' +
          '  [Uint8Contents]: <00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00>,\n' +
          '  [byteLength]: undefined\n}',
      ],
      [
        new DataView(new ArrayBuffer(16)),
        '[DataView: null prototype] {\n  [byteLength]: undefined,\n  ' +
          '[byteOffset]: undefined,\n  [buffer]: undefined\n}',
      ],
      [
        new SharedArrayBuffer(2),
        '[SharedArrayBuffer: null prototype] ' +
          '{\n  [Uint8Contents]: <00 00>,\n  [byteLength]: undefined\n}',
      ],
      [/foobar/, '[RegExp: null prototype] /foobar/'],
      [
        new Date('Sun, 14 Feb 2010 11:48:40 GMT'),
        '[Date: null prototype] 2010-02-14T11:48:40.000Z',
      ],
    ].forEach(([value, expected]) => {
      assert.strictEqual(
        util.inspect(Object.setPrototypeOf(value, null)),
        expected
      );
      value.foo = 'bar';
      assert.notStrictEqual(util.inspect(value), expected);
      delete value.foo;
      value[Symbol('foo')] = 'yeah';
      assert.notStrictEqual(util.inspect(value), expected);
    });

    // Like ArrayBuffer and DataView above, the hidden keys of a typed array
    // without a prototype have no getters to read, so they print undefined.
    assert.strictEqual(
      util.inspect(Object.setPrototypeOf(new Uint8Array(2), null), {
        showHidden: true,
      }),
      '[Uint8Array(2): null prototype] [\n' +
        '  0,\n' +
        '  0,\n' +
        '  [BYTES_PER_ELEMENT]: undefined,\n' +
        '  [length]: undefined,\n' +
        '  [byteLength]: undefined,\n' +
        '  [byteOffset]: undefined,\n' +
        '  [buffer]: undefined\n' +
        ']'
    );

    // Verify that subclasses with and without prototype produce nice results.
    [
      [RegExp, ['foobar', 'g'], '/foobar/g'],
      [WeakSet, [[{}]], '{ <items unknown> }'],
      [WeakMap, [[[{}, {}]]], '{ <items unknown> }'],
      [
        BigInt64Array,
        [10],
        '[\n  0n, 0n, 0n, 0n, 0n,\n  0n, 0n, 0n, 0n, 0n\n]',
      ],
      [Date, ['Sun, 14 Feb 2010 11:48:40 GMT'], '2010-02-14T11:48:40.000Z'],
      [Date, ['invalid_date'], 'Invalid Date'],
    ].forEach(([base, input, rawExpected]) => {
      class Foo extends base {}
      const value = new Foo(...input);
      const symbol = value[Symbol.toStringTag];
      const size = base.name.includes('Array') ? `(${input[0]})` : '';
      const expected = `Foo${size} ${symbol ? `[${symbol}] ` : ''}${rawExpected}`;
      const expectedWithoutProto = `[${base.name}${size}: null prototype] ${rawExpected}`;
      assert.strictEqual(util.inspect(value), expected);
      value.foo = 'bar';
      assert.notStrictEqual(util.inspect(value), expected);
      delete value.foo;
      assert.strictEqual(
        util.inspect(Object.setPrototypeOf(value, null)),
        expectedWithoutProto
      );
      value.foo = 'bar';
      let res = util.inspect(value);
      assert.notStrictEqual(res, expectedWithoutProto);
      assert.match(res, /foo: 'bar'/);
      delete value.foo;
      value[Symbol('foo')] = 'yeah';
      res = util.inspect(value);
      assert.notStrictEqual(res, expectedWithoutProto);
      assert.match(res, /Symbol\(foo\): 'yeah'/);
    });

    assert.strictEqual(inspect(1n), '1n');
    assert.strictEqual(inspect(Object(-1n)), '[BigInt: -1n]');
    assert.strictEqual(inspect(Object(13n)), '[BigInt: 13n]');
    assert.strictEqual(
      inspect(new BigInt64Array([0n])),
      'BigInt64Array(1) [ 0n ]'
    );
    assert.strictEqual(
      inspect(new BigUint64Array([0n])),
      'BigUint64Array(1) [ 0n ]'
    );

    // Verify non-enumerable keys get escaped.
    {
      const obj = {};
      Object.defineProperty(obj, 'Non\nenumerable\tkey', { value: true });
      assert.strictEqual(
        util.inspect(obj, { showHidden: true }),
        "{ ['Non\\nenumerable\\tkey']: true }"
      );
    }

    // Check for special colors.
    {
      const special = inspect.colors[inspect.styles.special];
      const string = inspect.colors[inspect.styles.string];

      assert.strictEqual(
        inspect(new WeakSet(), { colors: true }),
        `WeakSet { \u001b[${special[0]}m<items unknown>\u001b[${special[1]}m }`
      );
      assert.strictEqual(
        inspect(new WeakMap(), { colors: true }),
        `WeakMap { \u001b[${special[0]}m<items unknown>\u001b[${special[1]}m }`
      );
      assert.strictEqual(
        inspect(new Promise(() => {}), { colors: true }),
        `Promise { \u001b[${special[0]}m<pending>\u001b[${special[1]}m }`
      );

      const rejection = Promise.reject('Oh no!');
      assert.strictEqual(
        inspect(rejection, { colors: true }),
        `Promise { \u001b[${special[0]}m<rejected>\u001b[${special[1]}m ` +
          `\u001b[${string[0]}m'Oh no!'\u001b[${string[1]}m }`
      );
      rejection.catch(() => {});

      // Verify that aliases do not show up as key while checking `inspect.colors`.
      const colors = Object.keys(inspect.colors);
      const aliases = Object.getOwnPropertyNames(inspect.colors).filter(
        (c) => !colors.includes(c)
      );
      assert(!colors.includes('grey'));
      assert(colors.includes('gray'));
      // Verify that all aliases are correctly mapped.
      for (const alias of aliases) {
        assert(Array.isArray(inspect.colors[alias]));
      }
      // Check consistent naming.
      [
        'black',
        'red',
        'green',
        'yellow',
        'blue',
        'magenta',
        'cyan',
        'white',
      ].forEach((color, i) => {
        assert.deepStrictEqual(inspect.colors[color], [30 + i, 39]);
        assert.deepStrictEqual(inspect.colors[`${color}Bright`], [90 + i, 39]);
        const bgColor = `bg${color[0].toUpperCase()}${color.slice(1)}`;
        assert.deepStrictEqual(inspect.colors[bgColor], [40 + i, 49]);
        assert.deepStrictEqual(inspect.colors[`${bgColor}Bright`], [
          100 + i,
          49,
        ]);
      });

      // Unknown colors are handled gracefully:
      const stringStyle = inspect.styles.string;
      inspect.styles.string = 'UNKNOWN';
      assert.strictEqual(inspect('foobar', { colors: true }), "'foobar'");
      inspect.styles.string = stringStyle;
    }

    assert.strictEqual(
      inspect([1, 3, 2], { sorted: true }),
      inspect([1, 3, 2])
    );
    assert.strictEqual(
      inspect({ c: 3, a: 1, b: 2 }, { sorted: true }),
      '{ a: 1, b: 2, c: 3 }'
    );
    assert.strictEqual(
      inspect(
        { a200: 4, a100: 1, a102: 3, a101: 2 },
        {
          sorted(a, b) {
            return b.localeCompare(a);
          },
        }
      ),
      '{ a200: 4, a102: 3, a101: 2, a100: 1 }'
    );

    // Non-indices array properties are sorted as well.
    {
      const arr = [3, 2, 1];
      arr.b = 2;
      arr.c = 3;
      arr.a = 1;
      arr[Symbol('b')] = true;
      arr[Symbol('a')] = false;
      assert.strictEqual(
        inspect(arr, { sorted: true }),
        '[ 3, 2, 1, Symbol(a): false, Symbol(b): true, a: 1, b: 2, c: 3 ]'
      );
    }

    // Manipulate the prototype in weird ways.
    {
      let obj = { a: true };
      let value = (function () {
        return function () {};
      })();
      Object.setPrototypeOf(value, null);
      Object.setPrototypeOf(obj, value);
      assert.strictEqual(
        util.inspect(obj),
        'Object <[Function (null prototype) (anonymous)]> { a: true }'
      );
      assert.strictEqual(
        util.inspect(obj, { colors: true }),
        'Object <\u001b[36m[Function (null prototype) (anonymous)]\u001b[39m> ' +
          '{ a: \u001b[33mtrue\u001b[39m }'
      );

      obj = { a: true };
      value = [];
      Object.setPrototypeOf(value, null);
      Object.setPrototypeOf(obj, value);
      assert.strictEqual(
        util.inspect(obj),
        'Object <[Array(0): null prototype] []> { a: true }'
      );

      function StorageObject() {}
      StorageObject.prototype = { __proto__: null };
      assert.strictEqual(
        util.inspect(new StorageObject()),
        'StorageObject <[Object: null prototype] {}> {}'
      );

      obj = [1, 2, 3];
      Object.setPrototypeOf(obj, Number.prototype);
      assert.strictEqual(inspect(obj), "Number { '0': 1, '1': 2, '2': 3 }");

      Object.setPrototypeOf(obj, { __proto__: null });
      assert.strictEqual(
        inspect(obj),
        "Array <[Object: null prototype] {}> { '0': 1, '1': 2, '2': 3 }"
      );

      StorageObject.prototype = { __proto__: null };
      Object.setPrototypeOf(StorageObject.prototype, { __proto__: null });
      Object.setPrototypeOf(Object.getPrototypeOf(StorageObject.prototype), {
        __proto__: null,
      });
      assert.strictEqual(
        util.inspect(new StorageObject()),
        'StorageObject <Object <Object <[Object: null prototype] {}>>> {}'
      );
      assert.strictEqual(
        util.inspect(new StorageObject(), { depth: 1 }),
        'StorageObject <Object <Object <Complex prototype>>> {}'
      );
    }

    // Check that the fallback always works.
    {
      const obj = new Set([1, 2]);
      const iterator = obj[Symbol.iterator];
      Object.setPrototypeOf(obj, null);
      Object.defineProperty(obj, Symbol.iterator, {
        value: iterator,
        configurable: true,
      });
      assert.strictEqual(
        util.inspect(obj),
        '[Set(2): null prototype] { 1, 2 }'
      );
      Object.defineProperty(obj, Symbol.iterator, {
        value: true,
        configurable: true,
      });
      Object.defineProperty(obj, 'size', {
        value: NaN,
        configurable: true,
        enumerable: true,
      });
      assert.strictEqual(
        util.inspect(obj),
        '[Set(2): null prototype] { 1, 2, size: NaN }'
      );
    }

    // Check the getter option.
    {
      let foo = 1;
      const get = {
        get foo() {
          return foo;
        },
      };
      const getset = {
        get foo() {
          return foo;
        },
        set foo(val) {
          foo = val;
        },
        get inc() {
          return ++foo;
        },
      };
      const thrower = {
        get foo() {
          throw new Error('Oops');
        },
      };
      assert.strictEqual(
        inspect(get, { getters: true, colors: true }),
        '{ foo: \u001b[36m[Getter:\u001b[39m ' +
          '\u001b[33m1\u001b[39m\u001b[36m]\u001b[39m }'
      );
      assert.strictEqual(
        inspect(thrower, { getters: true }),
        '{ foo: [Getter: <Inspection threw (Oops)>] }'
      );
      assert.strictEqual(
        inspect(getset, { getters: true }),
        '{ foo: [Getter/Setter: 1], inc: [Getter: 2] }'
      );
      assert.strictEqual(
        inspect(getset, { getters: 'get' }),
        '{ foo: [Getter/Setter], inc: [Getter: 3] }'
      );
      assert.strictEqual(
        inspect(getset, { getters: 'set' }),
        '{ foo: [Getter/Setter: 3], inc: [Getter] }'
      );
      getset.foo = new Set([[{ a: true }, 2, {}], 'foobar', { x: 1 }]);
      assert.strictEqual(
        inspect(getset, { getters: true }),
        '{\n  foo: [Getter/Setter] Set(3) { [ [Object], 2, {} ], ' +
          "'foobar', { x: 1 } },\n  inc: [Getter: NaN]\n}"
      );
    }

    // Check compact number mode.
    {
      let obj = {
        a: {
          b: {
            x: 5,
            c: {
              x: '10000000000000000 00000000000000000 '.repeat(1e1),
              d: 2,
              e: 3,
            },
          },
        },
        b: [1, 2, [1, 2, { a: 1, b: 2, c: 3 }]],
        c: ['foo', 4, 444444],
        d: Array.from({ length: 101 }, (_e, i) => {
          return i % 2 === 0 ? i * i : i;
        }),
        e: Array.from({ length: 6 }, () => 'foobar'),
        f: Array.from({ length: 9 }, () => 'foobar'),
        g: Array.from({ length: 21 }, () => 'foobar baz'),
        h: [100].concat(Array.from({ length: 9 }, (_e, n) => n)),
        long: Array.from(
          { length: 9 },
          () => 'This text is too long for grouping!'
        ),
      };

      let out = util.inspect(obj, { compact: 3, depth: 10, breakLength: 60 });
      let expected = [
        '{',
        '  a: {',
        '    b: {',
        '      x: 5,',
        '      c: {',
        "        x: '10000000000000000 00000000000000000 10000000000000000 " +
          '00000000000000000 10000000000000000 00000000000000000 ' +
          '10000000000000000 00000000000000000 10000000000000000 ' +
          '00000000000000000 10000000000000000 00000000000000000 ' +
          '10000000000000000 00000000000000000 10000000000000000 ' +
          '00000000000000000 10000000000000000 00000000000000000 ' +
          "10000000000000000 00000000000000000 ',",
        '        d: 2,',
        '        e: 3',
        '      }',
        '    }',
        '  },',
        '  b: [ 1, 2, [ 1, 2, { a: 1, b: 2, c: 3 } ] ],',
        "  c: [ 'foo', 4, 444444 ],",
        '  d: [',
        '       0,    1,    4,    3,   16,    5,   36,    7,   64,',
        '       9,  100,   11,  144,   13,  196,   15,  256,   17,',
        '     324,   19,  400,   21,  484,   23,  576,   25,  676,',
        '      27,  784,   29,  900,   31, 1024,   33, 1156,   35,',
        '    1296,   37, 1444,   39, 1600,   41, 1764,   43, 1936,',
        '      45, 2116,   47, 2304,   49, 2500,   51, 2704,   53,',
        '    2916,   55, 3136,   57, 3364,   59, 3600,   61, 3844,',
        '      63, 4096,   65, 4356,   67, 4624,   69, 4900,   71,',
        '    5184,   73, 5476,   75, 5776,   77, 6084,   79, 6400,',
        '      81, 6724,   83, 7056,   85, 7396,   87, 7744,   89,',
        '    8100,   91, 8464,   93, 8836,   95, 9216,   97, 9604,',
        '      99,',
        '    ... 1 more item',
        '  ],',
        '  e: [',
        "    'foobar',",
        "    'foobar',",
        "    'foobar',",
        "    'foobar',",
        "    'foobar',",
        "    'foobar'",
        '  ],',
        '  f: [',
        "    'foobar', 'foobar',",
        "    'foobar', 'foobar',",
        "    'foobar', 'foobar',",
        "    'foobar', 'foobar',",
        "    'foobar'",
        '  ],',
        '  g: [',
        "    'foobar baz', 'foobar baz',",
        "    'foobar baz', 'foobar baz',",
        "    'foobar baz', 'foobar baz',",
        "    'foobar baz', 'foobar baz',",
        "    'foobar baz', 'foobar baz',",
        "    'foobar baz', 'foobar baz',",
        "    'foobar baz', 'foobar baz',",
        "    'foobar baz', 'foobar baz',",
        "    'foobar baz', 'foobar baz',",
        "    'foobar baz', 'foobar baz',",
        "    'foobar baz'",
        '  ],',
        '  h: [',
        '    100, 0, 1, 2, 3,',
        '      4, 5, 6, 7, 8',
        '  ],',
        '  long: [',
        "    'This text is too long for grouping!',",
        "    'This text is too long for grouping!',",
        "    'This text is too long for grouping!',",
        "    'This text is too long for grouping!',",
        "    'This text is too long for grouping!',",
        "    'This text is too long for grouping!',",
        "    'This text is too long for grouping!',",
        "    'This text is too long for grouping!',",
        "    'This text is too long for grouping!'",
        '  ]',
        '}',
      ].join('\n');

      assert.strictEqual(out, expected);

      obj = [
        1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
        1, 1, 123456789,
      ];

      out = util.inspect(obj, { compact: 3 });

      expected = [
        '[',
        '  1, 1,         1, 1,',
        '  1, 1,         1, 1,',
        '  1, 1,         1, 1,',
        '  1, 1,         1, 1,',
        '  1, 1,         1, 1,',
        '  1, 1,         1, 1,',
        '  1, 1, 123456789',
        ']',
      ].join('\n');

      assert.strictEqual(out, expected);

      // Unicode support. あ has a length of one and a width of two.
      obj = [
        '123',
        '123',
        '123',
        '123',
        'あああ',
        '123',
        '123',
        '123',
        '123',
        'あああ',
      ];

      out = util.inspect(obj, { compact: 3 });

      expected = [
        '[',
        "  '123',    '123',",
        "  '123',    '123',",
        "  'あああ', '123',",
        "  '123',    '123',",
        "  '123',    'あああ'",
        ']',
      ].join('\n');

      assert.strictEqual(out, expected);

      // Array grouping should prevent lining up outer elements on a single line.
      obj = [[[1, 2, 3, 4, 5, 6, 7, 8, 9]]];

      out = util.inspect(obj, { compact: 3 });

      expected = [
        '[',
        '  [',
        '    [',
        '      1, 2, 3, 4, 5,',
        '      6, 7, 8, 9',
        '    ]',
        '  ]',
        ']',
      ].join('\n');

      assert.strictEqual(out, expected);

      // Verify that array grouping and line consolidation does not happen together.
      obj = {
        a: {
          b: {
            x: 5,
            c: {
              d: 2,
              e: 3,
            },
          },
        },
        b: Array.from({ length: 9 }, (e, n) => {
          return n % 2 === 0 ? 'foobar' : 'baz';
        }),
      };

      out = util.inspect(obj, {
        compact: 1,
        breakLength: Infinity,
        colors: true,
      });

      expected = [
        '{',
        '  a: {',
        '    b: { x: \u001b[33m5\u001b[39m, c: \u001b[36m[Object]\u001b[39m }',
        '  },',
        '  b: [',
        "    \u001b[32m'foobar'\u001b[39m, \u001b[32m'baz'\u001b[39m,",
        "    \u001b[32m'foobar'\u001b[39m, \u001b[32m'baz'\u001b[39m,",
        "    \u001b[32m'foobar'\u001b[39m, \u001b[32m'baz'\u001b[39m,",
        "    \u001b[32m'foobar'\u001b[39m, \u001b[32m'baz'\u001b[39m,",
        "    \u001b[32m'foobar'\u001b[39m",
        '  ]',
        '}',
      ].join('\n');

      assert.strictEqual(out, expected);

      obj = Array.from({ length: 60 }, (_e, i) => i);
      out = util.inspect(obj, {
        compact: 1,
        breakLength: Infinity,
        colors: true,
      });

      expected = [
        '[',
        '   \u001b[33m0\u001b[39m,  \u001b[33m1\u001b[39m,  \u001b[33m2\u001b[39m,  \u001b[33m3\u001b[39m,',
        '   \u001b[33m4\u001b[39m,  \u001b[33m5\u001b[39m,  \u001b[33m6\u001b[39m,  \u001b[33m7\u001b[39m,',
        '   \u001b[33m8\u001b[39m,  \u001b[33m9\u001b[39m, \u001b[33m10\u001b[39m, \u001b[33m11\u001b[39m,',
        '  \u001b[33m12\u001b[39m, \u001b[33m13\u001b[39m, \u001b[33m14\u001b[39m, \u001b[33m15\u001b[39m,',
        '  \u001b[33m16\u001b[39m, \u001b[33m17\u001b[39m, \u001b[33m18\u001b[39m, \u001b[33m19\u001b[39m,',
        '  \u001b[33m20\u001b[39m, \u001b[33m21\u001b[39m, \u001b[33m22\u001b[39m, \u001b[33m23\u001b[39m,',
        '  \u001b[33m24\u001b[39m, \u001b[33m25\u001b[39m, \u001b[33m26\u001b[39m, \u001b[33m27\u001b[39m,',
        '  \u001b[33m28\u001b[39m, \u001b[33m29\u001b[39m, \u001b[33m30\u001b[39m, \u001b[33m31\u001b[39m,',
        '  \u001b[33m32\u001b[39m, \u001b[33m33\u001b[39m, \u001b[33m34\u001b[39m, \u001b[33m35\u001b[39m,',
        '  \u001b[33m36\u001b[39m, \u001b[33m37\u001b[39m, \u001b[33m38\u001b[39m, \u001b[33m39\u001b[39m,',
        '  \u001b[33m40\u001b[39m, \u001b[33m41\u001b[39m, \u001b[33m42\u001b[39m, \u001b[33m43\u001b[39m,',
        '  \u001b[33m44\u001b[39m, \u001b[33m45\u001b[39m, \u001b[33m46\u001b[39m, \u001b[33m47\u001b[39m,',
        '  \u001b[33m48\u001b[39m, \u001b[33m49\u001b[39m, \u001b[33m50\u001b[39m, \u001b[33m51\u001b[39m,',
        '  \u001b[33m52\u001b[39m, \u001b[33m53\u001b[39m, \u001b[33m54\u001b[39m, \u001b[33m55\u001b[39m,',
        '  \u001b[33m56\u001b[39m, \u001b[33m57\u001b[39m, \u001b[33m58\u001b[39m, \u001b[33m59\u001b[39m',
        ']',
      ].join('\n');

      assert.strictEqual(out, expected);

      out = util.inspect([1, 2, 3, 4], { compact: 1, colors: true });
      expected =
        '[ \u001b[33m1\u001b[39m, \u001b[33m2\u001b[39m, ' +
        '\u001b[33m3\u001b[39m, \u001b[33m4\u001b[39m ]';

      assert.strictEqual(out, expected);

      obj = [
        'Object',
        'Function',
        'Array',
        'Number',
        'parseFloat',
        'parseInt',
        'Infinity',
        'NaN',
        'undefined',
        'Boolean',
        'String',
        'Symbol',
        'Date',
        'Promise',
        'RegExp',
        'Error',
        'EvalError',
        'RangeError',
        'ReferenceError',
        'SyntaxError',
        'TypeError',
        'URIError',
        'JSON',
        'Math',
        'console',
        'Intl',
        'ArrayBuffer',
        'Uint8Array',
        'Int8Array',
        'Uint16Array',
        'Int16Array',
        'Uint32Array',
        'Int32Array',
        'Float32Array',
        'Float64Array',
        'Uint8ClampedArray',
        'BigUint64Array',
        'BigInt64Array',
        'DataView',
        'Map',
        'BigInt',
        'Set',
        'WeakMap',
        'WeakSet',
        'Proxy',
        'Reflect',
        'decodeURI',
        'decodeURIComponent',
        'encodeURI',
        'encodeURIComponent',
        'escape',
        'unescape',
        'eval',
        'isFinite',
        'isNaN',
        'SharedArrayBuffer',
        'Atomics',
        'globalThis',
        'WebAssembly',
        'global',
        'process',
        'Buffer',
        'URL',
        'URLSearchParams',
        'TextEncoder',
        'TextDecoder',
        'clearInterval',
        'clearTimeout',
        'setInterval',
        'setTimeout',
        'queueMicrotask',
        'clearImmediate',
        'setImmediate',
        'module',
        'require',
        'assert',
        'async_hooks',
        'buffer',
        'child_process',
        'cluster',
        'crypto',
        'dgram',
        'dns',
        'domain',
        'events',
        'fs',
        'http',
        'http2',
        'https',
        'inspector',
        'net',
        'os',
        'path',
        'perf_hooks',
        'punycode',
        'querystring',
        'readline',
        'repl',
        'stream',
        'string_decoder',
        'tls',
        'trace_events',
        'tty',
        'url',
        'v8',
        'vm',
        'worker_threads',
        'zlib',
        '_',
        '_error',
        'util',
      ];

      out = util.inspect(obj, {
        compact: 3,
        breakLength: 80,
        maxArrayLength: 250,
      });
      expected = [
        '[',
        "  'Object',          'Function',           'Array',",
        "  'Number',          'parseFloat',         'parseInt',",
        "  'Infinity',        'NaN',                'undefined',",
        "  'Boolean',         'String',             'Symbol',",
        "  'Date',            'Promise',            'RegExp',",
        "  'Error',           'EvalError',          'RangeError',",
        "  'ReferenceError',  'SyntaxError',        'TypeError',",
        "  'URIError',        'JSON',               'Math',",
        "  'console',         'Intl',               'ArrayBuffer',",
        "  'Uint8Array',      'Int8Array',          'Uint16Array',",
        "  'Int16Array',      'Uint32Array',        'Int32Array',",
        "  'Float32Array',    'Float64Array',       'Uint8ClampedArray',",
        "  'BigUint64Array',  'BigInt64Array',      'DataView',",
        "  'Map',             'BigInt',             'Set',",
        "  'WeakMap',         'WeakSet',            'Proxy',",
        "  'Reflect',         'decodeURI',          'decodeURIComponent',",
        "  'encodeURI',       'encodeURIComponent', 'escape',",
        "  'unescape',        'eval',               'isFinite',",
        "  'isNaN',           'SharedArrayBuffer',  'Atomics',",
        "  'globalThis',      'WebAssembly',        'global',",
        "  'process',         'Buffer',             'URL',",
        "  'URLSearchParams', 'TextEncoder',        'TextDecoder',",
        "  'clearInterval',   'clearTimeout',       'setInterval',",
        "  'setTimeout',      'queueMicrotask',     'clearImmediate',",
        "  'setImmediate',    'module',             'require',",
        "  'assert',          'async_hooks',        'buffer',",
        "  'child_process',   'cluster',            'crypto',",
        "  'dgram',           'dns',                'domain',",
        "  'events',          'fs',                 'http',",
        "  'http2',           'https',              'inspector',",
        "  'net',             'os',                 'path',",
        "  'perf_hooks',      'punycode',           'querystring',",
        "  'readline',        'repl',               'stream',",
        "  'string_decoder',  'tls',                'trace_events',",
        "  'tty',             'url',                'v8',",
        "  'vm',              'worker_threads',     'zlib',",
        "  '_',               '_error',             'util'",
        ']',
      ].join('\n');

      assert.strictEqual(out, expected);
    }

    {
      // Cross platform checks.
      const err = new Error('foo');
      util
        .inspect(err, { colors: true })
        .split('\n')
        .forEach((line, i) => {
          assert(i < 2 || line.startsWith('\u001b[90m'));
        });
    }

    // Inspect prototype properties.
    {
      class Foo extends Map {
        prop = false;
        prop2 = true;
        get abc() {
          return true;
        }
        get def() {
          return false;
        }
        set def(v) {}
        get xyz() {
          return 'Should be ignored';
        }
        func(a) {}
        [util.inspect.custom]() {
          return this;
        }
      }

      class Bar extends Foo {
        abc = true;
        prop = true;
        get xyz() {
          return 'YES!';
        }
        [util.inspect.custom]() {
          return this;
        }
      }

      const bar = new Bar();

      assert.strictEqual(
        inspect(bar),
        'Bar(0) [Map] { prop: true, prop2: true, abc: true }'
      );
      assert.strictEqual(
        inspect(bar, { showHidden: true, getters: true, colors: false }),
        'Bar(0) [Map] {\n' +
          '  prop: true,\n' +
          '  prop2: true,\n' +
          '  abc: true,\n' +
          "  [xyz]: [Getter: 'YES!'],\n" +
          '  [def]: [Getter/Setter: false]\n' +
          '}'
      );
      assert.strictEqual(
        inspect(bar, { showHidden: true, getters: false, colors: true }),
        'Bar(0) [Map] {\n' +
          '  prop: \x1B[33mtrue\x1B[39m,\n' +
          '  prop2: \x1B[33mtrue\x1B[39m,\n' +
          '  abc: \x1B[33mtrue\x1B[39m,\n' +
          '  \x1B[2m[xyz]: \x1B[36m[Getter]\x1B[39m\x1B[22m,\n' +
          '  \x1B[2m[def]: \x1B[36m[Getter/Setter]\x1B[39m\x1B[22m\n' +
          '}'
      );

      const obj = { __proto__: { abc: true, def: 5, toString() {} } };
      assert.strictEqual(
        inspect(obj, { showHidden: true, colors: true }),
        '{ \x1B[2mabc: \x1B[33mtrue\x1B[39m\x1B[22m, ' +
          '\x1B[2mdef: \x1B[33m5\x1B[39m\x1B[22m }'
      );

      assert.strictEqual(
        inspect(Object.getPrototypeOf(bar), {
          showHidden: true,
          getters: true,
        }),
        '<ref *2> Foo [Map] {\n' +
          '  [constructor]: <ref *1> [class Bar extends Foo] {\n' +
          '    [length]: 0,\n' +
          "    [name]: 'Bar',\n" +
          '    [prototype]: [Circular *2],\n' +
          '    [Symbol(Symbol.species)]: [Getter] [Circular *1]\n' +
          '  },\n' +
          "  [xyz]: [Getter: 'YES!'],\n" +
          '  [Symbol(nodejs.util.inspect.custom)]: ' +
          '[Function: [nodejs.util.inspect.custom]] {\n' +
          '    [length]: 0,\n' +
          "    [name]: '[nodejs.util.inspect.custom]'\n" +
          '  },\n' +
          '  [abc]: [Getter: true],\n' +
          '  [def]: [Getter/Setter: false]\n' +
          '}'
      );

      assert.strictEqual(inspect(Object.getPrototypeOf(bar)), 'Foo [Map] {}');

      assert.strictEqual(inspect(Object.getPrototypeOf(new Foo())), 'Map {}');
    }

    // Check that prototypes with a null prototype are inspectable.
    // Regression test for https://github.com/nodejs/node/issues/35730
    {
      function Func() {}
      Func.prototype = null;
      const object = {};
      object.constructor = Func;

      assert.strictEqual(
        util.inspect(object),
        '{ constructor: [Function: Func] }'
      );
    }

    // Test changing util.inspect.colors colors and aliases.
    {
      const colors = util.inspect.colors;

      const originalValue = colors.gray;

      // "grey" is reference-equal alias of "gray".
      assert.strictEqual(colors.grey, colors.gray);

      // Assigning one should assign the other. This tests that the alias setter
      // function keeps things reference-equal.
      colors.gray = [0, 0];
      assert.deepStrictEqual(colors.gray, [0, 0]);
      assert.strictEqual(colors.grey, colors.gray);

      colors.grey = [1, 1];
      assert.deepStrictEqual(colors.grey, [1, 1]);
      assert.strictEqual(colors.grey, colors.gray);

      // Restore original value to avoid side effects in other tests.
      colors.gray = originalValue;
      assert.deepStrictEqual(colors.gray, originalValue);
      assert.strictEqual(colors.grey, colors.gray);
    }

    // Truncate output for Primitives with 1 character left
    {
      assert.strictEqual(
        util.inspect('bl', { maxStringLength: 1 }),
        "'b'... 1 more character"
      );
    }

    {
      const x = 'a'.repeat(1e6);
      assert(util.inspect(x).endsWith('... 990000 more characters'));
      assert.strictEqual(
        util.inspect(x, { maxStringLength: 4 }),
        "'aaaa'... 999996 more characters"
      );
      assert.match(util.inspect(x, { maxStringLength: null }), /a'$/);
    }

    {
      // Confirm that own constructor value displays correctly.

      function Fhqwhgads() {}

      const sterrance = new Fhqwhgads();
      sterrance.constructor = Fhqwhgads;

      assert.strictEqual(
        util.inspect(sterrance, { showHidden: true }),
        'Fhqwhgads {\n' +
          '  constructor: <ref *1> [Function: Fhqwhgads] {\n' +
          '    [length]: 0,\n' +
          "    [name]: 'Fhqwhgads',\n" +
          '    [prototype]: { [constructor]: [Circular *1] }\n' +
          '  }\n' +
          '}'
      );
    }

    // TODO(soon): figure out why we're generating `Iterator [Generator]` instead of `Object [Generator]`
    {
      // Confirm null prototype of generator prototype displays as expected.

      function getProtoOfProto() {
        return Object.getPrototypeOf(Object.getPrototypeOf(function* () {}));
      }

      function* generator() {}

      const generatorPrototype = Object.getPrototypeOf(generator);
      const originalProtoOfProto = Object.getPrototypeOf(generatorPrototype);
      assert.strictEqual(getProtoOfProto(), originalProtoOfProto);
      Object.setPrototypeOf(generatorPrototype, null);
      assert.notStrictEqual(getProtoOfProto, originalProtoOfProto);

      // This is the actual test. The other assertions in this block are about
      // making sure the test is set up correctly and isn't polluting other tests.
      const expected1 =
        '[GeneratorFunction: generator] {\n' +
        '  [length]: 0,\n' +
        "  [name]: 'generator',\n" +
        "  [prototype]: Object [Generator] { [Symbol(Symbol.toStringTag)]: 'Generator' },\n" +
        "  [Symbol(Symbol.toStringTag)]: 'GeneratorFunction'\n" +
        '}';
      const expected2 = // TODO: Remove this once updated to new V8.
        '[GeneratorFunction: generator] {\n' +
        '  [length]: 0,\n' +
        "  [name]: 'generator',\n" +
        "  [prototype]: Iterator [Generator] { [Symbol(Symbol.toStringTag)]: 'Generator' },\n" +
        "  [Symbol(Symbol.toStringTag)]: 'GeneratorFunction'\n" +
        '}';
      const actual = util.inspect(generator, { showHidden: true });
      assert.ok(actual == expected1 || actual == expected2);

      // Reset so we don't pollute other tests
      Object.setPrototypeOf(generatorPrototype, originalProtoOfProto);
      assert.strictEqual(getProtoOfProto(), originalProtoOfProto);
    }

    {
      // Test for when breakLength results in a single column.
      const obj = Array.from(
        { length: 9 },
        () => 'fhqwhgadshgnsdhjsdbkhsdabkfabkveybvf'
      );
      assert.strictEqual(
        util.inspect(obj, { breakLength: 256 }),
        '[\n' +
          "  'fhqwhgadshgnsdhjsdbkhsdabkfabkveybvf',\n" +
          "  'fhqwhgadshgnsdhjsdbkhsdabkfabkveybvf',\n" +
          "  'fhqwhgadshgnsdhjsdbkhsdabkfabkveybvf',\n" +
          "  'fhqwhgadshgnsdhjsdbkhsdabkfabkveybvf',\n" +
          "  'fhqwhgadshgnsdhjsdbkhsdabkfabkveybvf',\n" +
          "  'fhqwhgadshgnsdhjsdbkhsdabkfabkveybvf',\n" +
          "  'fhqwhgadshgnsdhjsdbkhsdabkfabkveybvf',\n" +
          "  'fhqwhgadshgnsdhjsdbkhsdabkfabkveybvf',\n" +
          "  'fhqwhgadshgnsdhjsdbkhsdabkfabkveybvf'\n" +
          ']'
      );
    }

    {
      assert.strictEqual(
        util.inspect({ ['__proto__']: { a: 1 } }),
        "{ ['__proto__']: { a: 1 } }"
      );
    }

    {
      const { numericSeparator } = util.inspect.defaultOptions;
      util.inspect.defaultOptions.numericSeparator = true;

      assert.strictEqual(
        // eslint-disable-next-line no-loss-of-precision
        util.inspect(1234567891234567891234),
        '1.234567891234568e+21'
      );
      assert.strictEqual(
        util.inspect(123456789.12345678),
        '123_456_789.123_456_78'
      );

      assert.strictEqual(util.inspect(10_000_000), '10_000_000');
      assert.strictEqual(util.inspect(1_000_000), '1_000_000');
      assert.strictEqual(util.inspect(100_000), '100_000');
      assert.strictEqual(util.inspect(99_999.9), '99_999.9');
      assert.strictEqual(util.inspect(9_999), '9_999');
      assert.strictEqual(util.inspect(999), '999');
      assert.strictEqual(util.inspect(NaN), 'NaN');
      assert.strictEqual(util.inspect(Infinity), 'Infinity');
      assert.strictEqual(util.inspect(-Infinity), '-Infinity');

      assert.strictEqual(
        util.inspect(new Float64Array([100_000_000])),
        'Float64Array(1) [ 100_000_000 ]'
      );
      assert.strictEqual(
        util.inspect(new BigInt64Array([9_100_000_100n])),
        'BigInt64Array(1) [ 9_100_000_100n ]'
      );

      assert.strictEqual(util.inspect(123456789), '123_456_789');
      assert.strictEqual(util.inspect(123456789n), '123_456_789n');

      util.inspect.defaultOptions.numericSeparator = numericSeparator;

      assert.strictEqual(
        util.inspect(123456789.12345678, { numericSeparator: true }),
        '123_456_789.123_456_78'
      );

      assert.strictEqual(
        util.inspect(-123456789.12345678, { numericSeparator: true }),
        '-123_456_789.123_456_78'
      );
    }

    // Regression test for https://github.com/nodejs/node/issues/41244
    {
      assert.strictEqual(
        util.inspect({
          get [Symbol.iterator]() {
            throw new Error();
          },
        }),
        '{ Symbol(Symbol.iterator): [Getter] }'
      );
    }

    {
      const sym = Symbol('bar()');
      const o = {
        foo: 0,
        'Symbol(foo)': 0,
        [Symbol('foo')]: 0,
        [Symbol('foo()')]: 0,
        [sym]: 0,
      };
      Object.defineProperty(o, sym, { enumerable: false });

      assert.strictEqual(
        util.inspect(o, { showHidden: true }),
        '{\n' +
          '  foo: 0,\n' +
          "  'Symbol(foo)': 0,\n" +
          '  Symbol(foo): 0,\n' +
          '  Symbol(foo()): 0,\n' +
          '  [Symbol(bar())]: 0\n' +
          '}'
      );
    }

    {
      const o = {};
      const { prototype: BuiltinPrototype } = Object;
      const desc = Reflect.getOwnPropertyDescriptor(
        BuiltinPrototype,
        'constructor'
      );
      Object.defineProperty(BuiltinPrototype, 'constructor', {
        get: () => BuiltinPrototype,
        configurable: true,
      });
      assert.strictEqual(util.inspect(o), '{}');
      Object.defineProperty(BuiltinPrototype, 'constructor', desc);
    }

    {
      const o = { f() {} };
      const { prototype: BuiltinPrototype } = Function;
      const desc = Reflect.getOwnPropertyDescriptor(
        BuiltinPrototype,
        'constructor'
      );
      Object.defineProperty(BuiltinPrototype, 'constructor', {
        get: () => BuiltinPrototype,
        configurable: true,
      });
      assert.strictEqual(util.inspect(o), '{ f: [Function: f] }');
      Object.defineProperty(BuiltinPrototype, 'constructor', desc);
    }
    {
      const prototypes = [
        Array.prototype,
        ArrayBuffer.prototype,
        Buffer.prototype,
        Function.prototype,
        Map.prototype,
        Object.prototype,
        Reflect.getPrototypeOf(Uint8Array.prototype),
        Set.prototype,
        Uint8Array.prototype,
      ];
      const descriptors = new Map();
      const buffer = Buffer.from('Hello');
      const o = {
        arrayBuffer: new ArrayBuffer(),
        buffer,
        typedArray: Uint8Array.from(buffer),
        array: [],
        func() {},
        set: new Set([1]),
        map: new Map(),
      };
      for (const BuiltinPrototype of prototypes) {
        descriptors.set(
          BuiltinPrototype,
          Reflect.getOwnPropertyDescriptor(BuiltinPrototype, 'constructor')
        );
        Object.defineProperty(BuiltinPrototype, 'constructor', {
          get: () => BuiltinPrototype,
          configurable: true,
        });
      }
      assert.strictEqual(
        util.inspect(o),
        '{\n' +
          '  arrayBuffer: ArrayBuffer { [Uint8Contents]: <>, [byteLength]: 0 },\n' +
          '  buffer: <Buffer 48 65 6c 6c 6f>,\n' +
          '  typedArray: TypedArray(5) [Uint8Array] [ 72, 101, 108, 108, 111 ],\n' +
          '  array: [],\n' +
          '  func: [Function: func],\n' +
          '  set: Set(1) { 1 },\n' +
          '  map: Map(0) {}\n' +
          '}'
      );
      for (const [BuiltinPrototype, desc] of descriptors) {
        Object.defineProperty(BuiltinPrototype, 'constructor', desc);
      }
    }

    {
      function f() {}
      Object.defineProperty(f, 'name', { value: Symbol('f') });

      assert.strictEqual(util.inspect(f), '[Function: Symbol(f)]');
    }

    {
      const error = new EvalError();
      const re = /a/g;
      error.name = re;
      assert.strictEqual(error.name, re);
      assert.strictEqual(
        util.inspect(error),
        `${re} [EvalError]
${error.stack.split('\n').slice(1).join('\n')}`
      );
    }

    {
      const error = new Error();
      error.stack = [Symbol('foo')];

      assert.strictEqual(inspect(error), '[[\n  Symbol(foo)\n]]');
    }

    assertCalledMustCalls();
  },
};

export const utilInspectProxy = {
  // test-util-inspect-proxy.js
  test(ctrl, env, ctx) {
    const opts = { showProxy: true };

    let proxyObj;
    let called = false;
    const target = {
      [util.inspect.custom](depth, { showProxy }) {
        if (showProxy === false) {
          called = true;
          if (proxyObj !== this) {
            throw new Error('Failed');
          }
        }
        return [1, 2, 3];
      },
    };
    const handler = {
      getPrototypeOf() {
        throw new Error('getPrototypeOf');
      },
      setPrototypeOf() {
        throw new Error('setPrototypeOf');
      },
      isExtensible() {
        throw new Error('isExtensible');
      },
      preventExtensions() {
        throw new Error('preventExtensions');
      },
      getOwnPropertyDescriptor() {
        throw new Error('getOwnPropertyDescriptor');
      },
      defineProperty() {
        throw new Error('defineProperty');
      },
      has() {
        throw new Error('has');
      },
      get() {
        throw new Error('get');
      },
      set() {
        throw new Error('set');
      },
      deleteProperty() {
        throw new Error('deleteProperty');
      },
      ownKeys() {
        throw new Error('ownKeys');
      },
      apply() {
        throw new Error('apply');
      },
      construct() {
        throw new Error('construct');
      },
    };
    proxyObj = new Proxy(target, handler);

    // Inspecting the proxy should not actually walk its properties
    util.inspect(proxyObj, opts);

    // Make sure inspecting object does not trigger any proxy traps.
    util.format('%s', proxyObj);
    // %i%f%d use Symbol.toPrimitive to convert the value to a string.
    // %j uses JSON.stringify, accessing the value's toJSON and toString method.
    util.format('%s%o%O%c', proxyObj, proxyObj, proxyObj, proxyObj);
    const nestedFormatProxy = new Proxy(new Proxy({}, handler), {});
    util.format(
      '%s%o%O%c',
      nestedFormatProxy,
      nestedFormatProxy,
      nestedFormatProxy,
      nestedFormatProxy
    );

    const r = Proxy.revocable({}, {});
    r.revoke();

    assert.strictEqual(util.inspect(r.proxy), '<Revoked Proxy>');
    assert.strictEqual(
      util.inspect(r, { showProxy: true }),
      '{ proxy: <Revoked Proxy>, revoke: [Function (anonymous)] }'
    );

    assert.strictEqual(util.format('%s', r.proxy), '<Revoked Proxy>');

    assert.strictEqual(
      util.inspect(proxyObj, opts),
      'Proxy [\n' +
        '  [ 1, 2, 3 ],\n' +
        '  {\n' +
        '    getPrototypeOf: [Function: getPrototypeOf],\n' +
        '    setPrototypeOf: [Function: setPrototypeOf],\n' +
        '    isExtensible: [Function: isExtensible],\n' +
        '    preventExtensions: [Function: preventExtensions],\n' +
        '    getOwnPropertyDescriptor: [Function: getOwnPropertyDescriptor],\n' +
        '    defineProperty: [Function: defineProperty],\n' +
        '    has: [Function: has],\n' +
        '    get: [Function: get],\n' +
        '    set: [Function: set],\n' +
        '    deleteProperty: [Function: deleteProperty],\n' +
        '    ownKeys: [Function: ownKeys],\n' +
        '    apply: [Function: apply],\n' +
        '    construct: [Function: construct]\n' +
        '  }\n' +
        ']'
    );

    // Inspecting a proxy without the showProxy option set to true should not
    // trigger any proxy handlers.
    assert.strictEqual(util.inspect(proxyObj), '[ 1, 2, 3 ]');
    assert(called);

    // Yo dawg, I heard you liked Proxy so I put a Proxy
    // inside your Proxy that proxies your Proxy's Proxy.
    const proxy1 = new Proxy({}, {});
    const proxy2 = new Proxy(proxy1, {});
    const proxy3 = new Proxy(proxy2, proxy1);
    const proxy4 = new Proxy(proxy1, proxy2);
    const proxy5 = new Proxy(proxy3, proxy4);
    const proxy6 = new Proxy(proxy5, proxy5);
    const expected0 = 'Proxy({})';
    const expected1 = 'Proxy [ {}, {} ]';
    const expected2 = 'Proxy [ Proxy [ {}, {} ], {} ]';
    const expected3 =
      'Proxy [ Proxy [ Proxy [ {}, {} ], {} ], Proxy [ {}, {} ] ]';
    const expected4 =
      'Proxy [ Proxy [ {}, {} ], Proxy [ Proxy [ {}, {} ], {} ] ]';
    const expected5 =
      'Proxy [\n  ' +
      'Proxy [ Proxy [ Proxy [Array], {} ], Proxy [ {}, {} ] ],\n' +
      '  Proxy [ Proxy [ {}, {} ], Proxy [ Proxy [Array], {} ] ]' +
      '\n]';
    const expected6 =
      'Proxy [\n' +
      '  Proxy [\n' +
      '    Proxy [ Proxy [Array], Proxy [Array] ],\n' +
      '    Proxy [ Proxy [Array], Proxy [Array] ]\n' +
      '  ],\n' +
      '  Proxy [\n' +
      '    Proxy [ Proxy [Array], Proxy [Array] ],\n' +
      '    Proxy [ Proxy [Array], Proxy [Array] ]\n' +
      '  ]\n' +
      ']';
    const expected2NoShowProxy = 'Proxy(Proxy({}))';
    const expected3NoShowProxy = 'Proxy(Proxy(Proxy({})))';
    const expected4NoShowProxy = 'Proxy(Proxy(Proxy(Proxy({}))))';
    const expected5NoShowProxy = 'Proxy(Proxy(Proxy(Proxy(Proxy({})))))';
    assert.strictEqual(
      util.inspect(proxy1, { showProxy: 1, depth: null }),
      expected1
    );
    assert.strictEqual(util.inspect(proxy2, opts), expected2);
    assert.strictEqual(util.inspect(proxy3, opts), expected3);
    assert.strictEqual(util.inspect(proxy4, opts), expected4);
    assert.strictEqual(util.inspect(proxy5, opts), expected5);
    assert.strictEqual(util.inspect(proxy6, opts), expected6);
    assert.strictEqual(util.inspect(proxy1), expected0);
    assert.strictEqual(util.inspect(proxy2), expected2NoShowProxy);
    assert.strictEqual(util.inspect(proxy3), expected3NoShowProxy);
    assert.strictEqual(util.inspect(proxy4), expected2NoShowProxy);
    assert.strictEqual(util.inspect(proxy5), expected4NoShowProxy);
    assert.strictEqual(util.inspect(proxy6), expected5NoShowProxy);

    // Just for fun, let's create a Proxy using Arrays.
    const proxy7 = new Proxy([], []);
    const expected7 = 'Proxy [ [], [] ]';
    assert.strictEqual(util.inspect(proxy7, opts), expected7);
    assert.strictEqual(util.inspect(proxy7), 'Proxy([])');

    // Now we're just getting silly, right?
    const proxy8 = new Proxy(Date, []);
    const proxy9 = new Proxy(Date, String);
    const expected8 = 'Proxy [ [Function: Date], [] ]';
    const expected9 = 'Proxy [ [Function: Date], [Function: String] ]';
    assert.strictEqual(util.inspect(proxy8, opts), expected8);
    assert.strictEqual(util.inspect(proxy9, opts), expected9);
    assert.strictEqual(util.inspect(proxy8), 'Proxy([Function: Date])');
    assert.strictEqual(util.inspect(proxy9), 'Proxy([Function: Date])');

    const proxy10 = new Proxy(() => {}, {});
    const proxy11 = new Proxy(() => {}, {
      get() {
        return proxy11;
      },
      apply() {
        return proxy11;
      },
    });
    const expected10 = 'Proxy([Function (anonymous)])';
    const expected11 = 'Proxy([Function (anonymous)])';
    assert.strictEqual(util.inspect(proxy10), expected10);
    assert.strictEqual(util.inspect(proxy11), expected11);

    const proxy12 = new Proxy([1, 2, 3], proxy5);
    assert.strictEqual(
      util.inspect(proxy12, { colors: true, breakLength: 1 }),
      '\x1B[36mProxy(\x1B[39m' +
        '[\n  \x1B[33m1\x1B[39m,\n  \x1B[33m2\x1B[39m,\n  \x1B[33m3\x1B[39m\n]\x1B[36m' +
        ')\x1B[39m'
    );
    assert.strictEqual(util.format('%s', proxy12), 'Proxy([ 1, 2, 3 ])');

    {
      // Nested proxies should not trigger any proxy handlers.
      const nestedProxy = new Proxy(new Proxy(new Proxy({}, handler), {}), {});

      assert.strictEqual(
        util.inspect(nestedProxy, { showProxy: true }),
        'Proxy [ Proxy [ Proxy [ {}, [Object] ], {} ], {} ]'
      );
      assert.strictEqual(
        util.inspect(nestedProxy, { showProxy: false }),
        expected3NoShowProxy
      );
    }

    {
      // Nested revoked proxies should work as expected as well as custom
      // inspection functions.
      const revocable = Proxy.revocable({}, handler);
      revocable.revoke();
      const nestedProxy = new Proxy(revocable.proxy, {});

      assert.strictEqual(
        util.inspect(nestedProxy, { showProxy: true }),
        'Proxy [ <Revoked Proxy>, {} ]'
      );
      assert.strictEqual(
        util.inspect(nestedProxy, { showProxy: false }),
        'Proxy(<Revoked Proxy>)'
      );
    }
  },
};

export const utilInspectGettersAccessingThis = {
  // test-util-inspect-getters-accessing-this.js
  test(ctrl, env, ctx) {
    {
      class X {
        constructor() {
          this._y = 123;
        }

        get y() {
          return this._y;
        }
      }

      const result = inspect(new X(), {
        getters: true,
        showHidden: true,
      });

      assert.strictEqual(result, 'X { _y: 123, [y]: [Getter: 123] }');
    }

    // Regression test for https://github.com/nodejs/node/issues/37054
    {
      class A {
        constructor(B) {
          this.B = B;
        }
        get b() {
          return this.B;
        }
      }

      class B {
        constructor() {
          this.A = new A(this);
        }
        get a() {
          return this.A;
        }
      }

      const result = inspect(new B(), {
        depth: 1,
        getters: true,
        showHidden: true,
      });

      assert.strictEqual(
        result,
        '<ref *1> B {\n' +
          '  A: A { B: [Circular *1], [b]: [Getter] [Circular *1] },\n' +
          '  [a]: [Getter] A { B: [Circular *1], [b]: [Getter] [Circular *1] }\n' +
          '}'
      );
    }
  },
};

export const utilFormat = {
  // test-util-format.js
  async test(ctrl, env, ctx) {
    const symbol = Symbol('foo');

    assert.strictEqual(util.format(), '');
    assert.strictEqual(util.format(''), '');
    assert.strictEqual(util.format([]), '[]');
    assert.strictEqual(util.format([0]), '[ 0 ]');
    assert.strictEqual(util.format({}), '{}');
    assert.strictEqual(util.format({ foo: 42 }), '{ foo: 42 }');
    assert.strictEqual(util.format(null), 'null');
    assert.strictEqual(util.format(true), 'true');
    assert.strictEqual(util.format(false), 'false');
    assert.strictEqual(util.format('test'), 'test');

    // CHECKME this is for console.log() compatibility - but is it *right*?
    assert.strictEqual(util.format('foo', 'bar', 'baz'), 'foo bar baz');

    // ES6 Symbol handling
    assert.strictEqual(util.format(symbol), 'Symbol(foo)');
    assert.strictEqual(util.format('foo', symbol), 'foo Symbol(foo)');
    assert.strictEqual(util.format('%s', symbol), 'Symbol(foo)');
    assert.strictEqual(util.format('%j', symbol), 'undefined');

    // Number format specifier
    assert.strictEqual(util.format('%d'), '%d');
    assert.strictEqual(util.format('%d', 42.0), '42');
    assert.strictEqual(util.format('%d', 42), '42');
    assert.strictEqual(util.format('%d', '42'), '42');
    assert.strictEqual(util.format('%d', '42.0'), '42');
    assert.strictEqual(util.format('%d', 1.5), '1.5');
    assert.strictEqual(util.format('%d', -0.5), '-0.5');
    assert.strictEqual(util.format('%d', -0.0), '-0');
    assert.strictEqual(util.format('%d', ''), '0');
    assert.strictEqual(util.format('%d', ' -0.000'), '-0');
    assert.strictEqual(util.format('%d', Symbol()), 'NaN');
    assert.strictEqual(util.format('%d', Infinity), 'Infinity');
    assert.strictEqual(util.format('%d', -Infinity), '-Infinity');
    assert.strictEqual(util.format('%d %d', 42, 43), '42 43');
    assert.strictEqual(util.format('%d %d', 42), '42 %d');
    assert.strictEqual(
      util.format('%d', 1180591620717411303424),
      '1.1805916207174113e+21'
    );
    assert.strictEqual(
      util.format('%d', 1180591620717411303424n),
      '1180591620717411303424n'
    );
    assert.strictEqual(
      util.format('%d %d', 1180591620717411303424n, 12345678901234567890123n),
      '1180591620717411303424n 12345678901234567890123n'
    );

    {
      const { numericSeparator } = util.inspect.defaultOptions;
      util.inspect.defaultOptions.numericSeparator = true;

      assert.strictEqual(
        util.format('%d', 1180591620717411303424),
        '1.1805916207174113e+21'
      );

      assert.strictEqual(
        util.format(
          '%d %s %i',
          // eslint-disable-next-line no-loss-of-precision
          118059162071741130342,
          // eslint-disable-next-line no-loss-of-precision
          118059162071741130342,
          123_123_123
        ),
        '118_059_162_071_741_140_000 118_059_162_071_741_140_000 123_123_123'
      );

      assert.strictEqual(
        util.format(
          '%d %s',
          1_180_591_620_717_411_303_424n,
          12_345_678_901_234_567_890_123n
        ),
        '1_180_591_620_717_411_303_424n 12_345_678_901_234_567_890_123n'
      );

      assert.strictEqual(
        util.format('%i', 1_180_591_620_717_411_303_424n),
        '1_180_591_620_717_411_303_424n'
      );

      util.inspect.defaultOptions.numericSeparator = numericSeparator;
    }
    // Integer format specifier
    assert.strictEqual(util.format('%i'), '%i');
    assert.strictEqual(util.format('%i', 42.0), '42');
    assert.strictEqual(util.format('%i', 42), '42');
    assert.strictEqual(util.format('%i', '42'), '42');
    assert.strictEqual(util.format('%i', '42.0'), '42');
    assert.strictEqual(util.format('%i', 1.5), '1');
    assert.strictEqual(util.format('%i', -0.5), '-0');
    assert.strictEqual(util.format('%i', ''), 'NaN');
    assert.strictEqual(util.format('%i', Infinity), 'NaN');
    assert.strictEqual(util.format('%i', -Infinity), 'NaN');
    assert.strictEqual(util.format('%i', Symbol()), 'NaN');
    assert.strictEqual(util.format('%i %i', 42, 43), '42 43');
    assert.strictEqual(util.format('%i %i', 42), '42 %i');
    assert.strictEqual(util.format('%i', 1180591620717411303424), '1');
    assert.strictEqual(
      util.format('%i', 1180591620717411303424n),
      '1180591620717411303424n'
    );
    assert.strictEqual(
      util.format('%i %i', 1180591620717411303424n, 12345678901234567890123n),
      '1180591620717411303424n 12345678901234567890123n'
    );

    assert.strictEqual(
      util.format('%d %i', 1180591620717411303424n, 12345678901234567890123n),
      '1180591620717411303424n 12345678901234567890123n'
    );

    assert.strictEqual(
      util.format('%i %d', 1180591620717411303424n, 12345678901234567890123n),
      '1180591620717411303424n 12345678901234567890123n'
    );

    assert.strictEqual(
      util.formatWithOptions(
        { numericSeparator: true },
        '%i %d',
        1180591620717411303424n,
        12345678901234567890123n
      ),
      '1_180_591_620_717_411_303_424n 12_345_678_901_234_567_890_123n'
    );

    // Float format specifier
    assert.strictEqual(util.format('%f'), '%f');
    assert.strictEqual(util.format('%f', 42.0), '42');
    assert.strictEqual(util.format('%f', 42), '42');
    assert.strictEqual(util.format('%f', '42'), '42');
    assert.strictEqual(util.format('%f', '-0.0'), '-0');
    assert.strictEqual(util.format('%f', '42.0'), '42');
    assert.strictEqual(util.format('%f', 1.5), '1.5');
    assert.strictEqual(util.format('%f', -0.5), '-0.5');
    assert.strictEqual(util.format('%f', Math.PI), '3.141592653589793');
    assert.strictEqual(util.format('%f', ''), 'NaN');
    assert.strictEqual(util.format('%f', Symbol('foo')), 'NaN');
    assert.strictEqual(util.format('%f', 5n), '5');
    assert.strictEqual(util.format('%f', Infinity), 'Infinity');
    assert.strictEqual(util.format('%f', -Infinity), '-Infinity');
    assert.strictEqual(util.format('%f %f', 42, 43), '42 43');
    assert.strictEqual(util.format('%f %f', 42), '42 %f');

    // String format specifier
    assert.strictEqual(util.format('%s'), '%s');
    assert.strictEqual(util.format('%s', undefined), 'undefined');
    assert.strictEqual(util.format('%s', null), 'null');
    assert.strictEqual(util.format('%s', 'foo'), 'foo');
    assert.strictEqual(util.format('%s', 42), '42');
    assert.strictEqual(util.format('%s', '42'), '42');
    assert.strictEqual(util.format('%s', -0), '-0');
    assert.strictEqual(util.format('%s', '-0.0'), '-0.0');
    assert.strictEqual(util.format('%s %s', 42, 43), '42 43');
    assert.strictEqual(util.format('%s %s', 42), '42 %s');
    assert.strictEqual(util.format('%s', 42n), '42n');
    assert.strictEqual(util.format('%s', Symbol('foo')), 'Symbol(foo)');
    assert.strictEqual(util.format('%s', true), 'true');
    assert.strictEqual(util.format('%s', { a: [1, 2, 3] }), '{ a: [Array] }');
    assert.strictEqual(
      util.format('%s', {
        toString() {
          return 'Foo';
        },
      }),
      'Foo'
    );
    assert.strictEqual(util.format('%s', { toString: 5 }), '{ toString: 5 }');
    assert.strictEqual(
      util.format('%s', () => 5),
      '() => 5'
    );
    assert.strictEqual(util.format('%s', Infinity), 'Infinity');
    assert.strictEqual(util.format('%s', -Infinity), '-Infinity');

    // String format specifier including `toString` properties on the prototype.
    {
      class Foo {
        toString() {
          return 'Bar';
        }
      }
      assert.strictEqual(util.format('%s', new Foo()), 'Bar');
      assert.strictEqual(
        util.format('%s', Object.setPrototypeOf(new Foo(), null)),
        '[Foo: null prototype] {}'
      );
      globalThis.Foo = Foo;
      assert.strictEqual(util.format('%s', new Foo()), 'Bar');
      delete globalThis.Foo;
      class Bar {
        abc = true;
      }
      assert.strictEqual(util.format('%s', new Bar()), 'Bar { abc: true }');
      class Foobar extends Array {
        aaa = true;
      }
      assert.strictEqual(
        util.format('%s', new Foobar(5)),
        'Foobar(5) [ <5 empty items>, aaa: true ]'
      );

      // Subclassing:
      class B extends Foo {}

      function C() {}
      C.prototype.toString = function () {
        return 'Custom';
      };

      function D() {
        C.call(this);
      }
      D.prototype = { __proto__: C.prototype };

      assert.strictEqual(util.format('%s', new B()), 'Bar');
      assert.strictEqual(util.format('%s', new C()), 'Custom');
      assert.strictEqual(util.format('%s', new D()), 'Custom');

      D.prototype.constructor = D;
      assert.strictEqual(util.format('%s', new D()), 'Custom');

      D.prototype.constructor = null;
      assert.strictEqual(util.format('%s', new D()), 'Custom');

      D.prototype.constructor = { name: 'Foobar' };
      assert.strictEqual(util.format('%s', new D()), 'Custom');

      Object.defineProperty(D.prototype, 'constructor', {
        get() {
          throw new Error();
        },
        configurable: true,
      });
      assert.strictEqual(util.format('%s', new D()), 'Custom');

      assert.strictEqual(
        util.format('%s', { __proto__: null }),
        '[Object: null prototype] {}'
      );
    }

    // JSON format specifier
    assert.strictEqual(util.format('%j'), '%j');
    assert.strictEqual(util.format('%j', 42), '42');
    assert.strictEqual(util.format('%j', '42'), '"42"');
    assert.strictEqual(util.format('%j %j', 42, 43), '42 43');
    assert.strictEqual(util.format('%j %j', 42), '42 %j');

    // Object format specifier
    const obj = {
      foo: 'bar',
      foobar: 1,
      func: function () {},
    };
    const nestedObj = {
      foo: 'bar',
      foobar: {
        foo: 'bar',
        func: function () {},
      },
    };
    const nestedObj2 = {
      foo: 'bar',
      foobar: 1,
      func: [{ a: function () {} }],
    };
    assert.strictEqual(util.format('%o'), '%o');
    assert.strictEqual(util.format('%o', 42), '42');
    assert.strictEqual(util.format('%o', 'foo'), "'foo'");
    assert.strictEqual(
      util.format('%o', obj),
      '{\n' +
        "  foo: 'bar',\n" +
        '  foobar: 1,\n' +
        '  func: <ref *1> [Function: func] {\n' +
        '    [length]: 0,\n' +
        "    [name]: 'func',\n" +
        '    [prototype]: { [constructor]: [Circular *1] }\n' +
        '  }\n' +
        '}'
    );
    assert.strictEqual(
      util.format('%o', nestedObj2),
      '{\n' +
        "  foo: 'bar',\n" +
        '  foobar: 1,\n' +
        '  func: [\n' +
        '    {\n' +
        '      a: <ref *1> [Function: a] {\n' +
        '        [length]: 0,\n' +
        "        [name]: 'a',\n" +
        '        [prototype]: { [constructor]: [Circular *1] }\n' +
        '      }\n' +
        '    },\n' +
        '    [length]: 1\n' +
        '  ]\n' +
        '}'
    );
    assert.strictEqual(
      util.format('%o', nestedObj),
      '{\n' +
        "  foo: 'bar',\n" +
        '  foobar: {\n' +
        "    foo: 'bar',\n" +
        '    func: <ref *1> [Function: func] {\n' +
        '      [length]: 0,\n' +
        "      [name]: 'func',\n" +
        '      [prototype]: { [constructor]: [Circular *1] }\n' +
        '    }\n' +
        '  }\n' +
        '}'
    );
    assert.strictEqual(
      util.format('%o %o', obj, obj),
      '{\n' +
        "  foo: 'bar',\n" +
        '  foobar: 1,\n' +
        '  func: <ref *1> [Function: func] {\n' +
        '    [length]: 0,\n' +
        "    [name]: 'func',\n" +
        '    [prototype]: { [constructor]: [Circular *1] }\n' +
        '  }\n' +
        '} {\n' +
        "  foo: 'bar',\n" +
        '  foobar: 1,\n' +
        '  func: <ref *1> [Function: func] {\n' +
        '    [length]: 0,\n' +
        "    [name]: 'func',\n" +
        '    [prototype]: { [constructor]: [Circular *1] }\n' +
        '  }\n' +
        '}'
    );
    assert.strictEqual(
      util.format('%o %o', obj),
      '{\n' +
        "  foo: 'bar',\n" +
        '  foobar: 1,\n' +
        '  func: <ref *1> [Function: func] {\n' +
        '    [length]: 0,\n' +
        "    [name]: 'func',\n" +
        '    [prototype]: { [constructor]: [Circular *1] }\n' +
        '  }\n' +
        '} %o'
    );

    assert.strictEqual(util.format('%O'), '%O');
    assert.strictEqual(util.format('%O', 42), '42');
    assert.strictEqual(util.format('%O', 'foo'), "'foo'");
    assert.strictEqual(
      util.format('%O', obj),
      "{ foo: 'bar', foobar: 1, func: [Function: func] }"
    );
    assert.strictEqual(
      util.format('%O', nestedObj),
      "{ foo: 'bar', foobar: { foo: 'bar', func: [Function: func] } }"
    );
    assert.strictEqual(
      util.format('%O %O', obj, obj),
      "{ foo: 'bar', foobar: 1, func: [Function: func] } " +
        "{ foo: 'bar', foobar: 1, func: [Function: func] }"
    );
    assert.strictEqual(
      util.format('%O %O', obj),
      "{ foo: 'bar', foobar: 1, func: [Function: func] } %O"
    );

    // Various format specifiers
    assert.strictEqual(util.format('%%s%s', 'foo'), '%sfoo');
    assert.strictEqual(util.format('%s:%s'), '%s:%s');
    assert.strictEqual(util.format('%s:%s', undefined), 'undefined:%s');
    assert.strictEqual(util.format('%s:%s', 'foo'), 'foo:%s');
    assert.strictEqual(util.format('%s:%i', 'foo'), 'foo:%i');
    assert.strictEqual(util.format('%s:%f', 'foo'), 'foo:%f');
    assert.strictEqual(util.format('%s:%s', 'foo', 'bar'), 'foo:bar');
    assert.strictEqual(
      util.format('%s:%s', 'foo', 'bar', 'baz'),
      'foo:bar baz'
    );
    assert.strictEqual(util.format('%%%s%%', 'hi'), '%hi%');
    assert.strictEqual(util.format('%%%s%%%%', 'hi'), '%hi%%');
    assert.strictEqual(util.format('%sbc%%def', 'a'), 'abc%def');
    assert.strictEqual(util.format('%d:%d', 12, 30), '12:30');
    assert.strictEqual(util.format('%d:%d', 12), '12:%d');
    assert.strictEqual(util.format('%d:%d'), '%d:%d');
    assert.strictEqual(util.format('%i:%i', 12, 30), '12:30');
    assert.strictEqual(util.format('%i:%i', 12), '12:%i');
    assert.strictEqual(util.format('%i:%i'), '%i:%i');
    assert.strictEqual(util.format('%f:%f', 12, 30), '12:30');
    assert.strictEqual(util.format('%f:%f', 12), '12:%f');
    assert.strictEqual(util.format('%f:%f'), '%f:%f');
    assert.strictEqual(util.format('o: %j, a: %j', {}, []), 'o: {}, a: []');
    assert.strictEqual(util.format('o: %j, a: %j', {}), 'o: {}, a: %j');
    assert.strictEqual(util.format('o: %j, a: %j'), 'o: %j, a: %j');
    assert.strictEqual(util.format('o: %o, a: %O', {}, []), 'o: {}, a: []');
    assert.strictEqual(util.format('o: %o, a: %o', {}), 'o: {}, a: %o');
    assert.strictEqual(util.format('o: %O, a: %O'), 'o: %O, a: %O');

    // Invalid format specifiers
    assert.strictEqual(util.format('a% b', 'x'), 'a% b x');
    assert.strictEqual(
      util.format('percent: %d%, fraction: %d', 10, 0.1),
      'percent: 10%, fraction: 0.1'
    );
    assert.strictEqual(util.format('abc%', 1), 'abc% 1');

    // Additional arguments after format specifiers
    assert.strictEqual(util.format('%i', 1, 'number'), '1 number');
    assert.strictEqual(
      util.format('%i', 1, () => {}),
      '1 [Function (anonymous)]'
    );

    // %c from https://console.spec.whatwg.org/
    assert.strictEqual(util.format('%c'), '%c');
    assert.strictEqual(util.format('%cab'), '%cab');
    assert.strictEqual(util.format('%cab', 'color: blue'), 'ab');
    assert.strictEqual(util.format('%cab', 'color: blue', 'c'), 'ab c');

    {
      const o = {};
      o.o = o;
      assert.strictEqual(util.format('%j', o), '[Circular]');
    }

    {
      const o = {
        toJSON() {
          throw new Error('Not a circular object but still not serializable');
        },
      };
      assert.throws(
        () => util.format('%j', o),
        /^Error: Not a circular object but still not serializable$/
      );
    }

    // Errors
    const err = new Error('foo');
    assert.strictEqual(util.format(err), err.stack);
    class CustomError extends Error {
      constructor(msg) {
        super();
        Object.defineProperty(this, 'message', {
          value: msg,
          enumerable: false,
        });
        Object.defineProperty(this, 'name', {
          value: 'CustomError',
          enumerable: false,
        });
        Error.captureStackTrace(this, CustomError);
      }
    }
    const customError = new CustomError('bar');
    assert.strictEqual(util.format(customError), customError.stack);
    // Doesn't capture stack trace
    function BadCustomError(msg) {
      Error.call(this);
      Object.defineProperty(this, 'message', { value: msg, enumerable: false });
      Object.defineProperty(this, 'name', {
        value: 'BadCustomError',
        enumerable: false,
      });
    }
    Object.setPrototypeOf(BadCustomError.prototype, Error.prototype);
    Object.setPrototypeOf(BadCustomError, Error);
    assert.strictEqual(
      util.format(new BadCustomError('foo')),
      '[BadCustomError: foo]'
    );

    // The format of arguments should not depend on type of the first argument
    assert.strictEqual(util.format('1', '1'), '1 1');
    assert.strictEqual(util.format(1, '1'), '1 1');
    assert.strictEqual(util.format('1', 1), '1 1');
    assert.strictEqual(util.format(1, -0), '1 -0');
    assert.strictEqual(
      util.format('1', () => {}),
      '1 [Function (anonymous)]'
    );
    assert.strictEqual(
      util.format(1, () => {}),
      '1 [Function (anonymous)]'
    );
    assert.strictEqual(util.format('1', "'"), "1 '");
    assert.strictEqual(util.format(1, "'"), "1 '");
    assert.strictEqual(util.format('1', 'number'), '1 number');
    assert.strictEqual(util.format(1, 'number'), '1 number');
    assert.strictEqual(util.format(5n), '5n');
    assert.strictEqual(util.format(5n, 5n), '5n 5n');

    // Check `formatWithOptions`.
    assert.strictEqual(
      util.formatWithOptions(
        { colors: true },
        true,
        undefined,
        Symbol(),
        1,
        5n,
        null,
        'foobar'
      ),
      '\u001b[33mtrue\u001b[39m ' +
        '\u001b[90mundefined\u001b[39m ' +
        '\u001b[32mSymbol()\u001b[39m ' +
        '\u001b[33m1\u001b[39m ' +
        '\u001b[33m5n\u001b[39m ' +
        '\u001b[1mnull\u001b[22m ' +
        'foobar'
    );

    assert.strictEqual(
      util.format(new SharedArrayBuffer(4)),
      'SharedArrayBuffer { [Uint8Contents]: <00 00 00 00>, [byteLength]: 4 }'
    );

    assert.strictEqual(
      util.formatWithOptions({ colors: true, compact: 3 }, '%s', [
        1,
        { a: true },
      ]),
      '[ 1, [Object] ]'
    );

    [undefined, null, false, 5n, 5, 'test', Symbol()].forEach(
      (invalidOptions) => {
        assert.throws(
          () => {
            util.formatWithOptions(invalidOptions, { a: true });
          },
          {
            code: 'ERR_INVALID_ARG_TYPE',
            message: /"inspectOptions".+object/,
          }
        );
      }
    );
  },
};

// An error whose stack can't be read, because reading its name throws, is
// rendered as an object, as Node renders it.
export const utilInspectErrorWithThrowingName = {
  test() {
    class ThrowingName extends Error {
      get name() {
        throw new TypeError('Illegal invocation');
      }
    }
    assert.strictEqual(util.inspect(ThrowingName.prototype), '[object Object]');
    const withKey = Object.create(ThrowingName.prototype, {
      tag: { value: 1, enumerable: true },
    });
    assert.strictEqual(util.inspect(withKey), '[object Object] { tag: 1 }');
    assert.strictEqual(
      util.inspect({ p: ThrowingName.prototype }),
      '{ p: [object Object] }'
    );
  },
};

export const utilInspectError = {
  // message/util_inspect_error.js
  async test(ctrl, env, ctx) {
    const err = new Error('foo\nbar');
    // util.inspect embeds the stack, and stack-frame filenames differ between
    // the module registries ('worker' vs 'file:///bundle/worker'); the longer
    // form also changes inspect's line-wrapping decisions, breaking the
    // whitespace-sensitive patterns below. Pin a deterministic single-frame
    // stack so the formatting assertions are registry-independent.
    err.stack = 'Error: foo\nbar\n    at Object.test (worker:1:1)';

    assert.match(
      util.inspect({ err, nested: { err } }, { compact: true }),
      // eslint-disable-next-line no-regex-spaces
      /{ err: Error: foo\n   bar\n       at .+,\n  nested: { err: Error: foo\n      bar\n          at .+ } }/s
    );
    assert.match(
      util.inspect({ err, nested: { err } }, { compact: false }),
      // eslint-disable-next-line no-regex-spaces
      /{\n  err: Error: foo\n  bar\n      at .+,\n  nested: {\n    err: Error: foo\n    bar\n        at .+\n  }\n}/s
    );

    err.foo = 'bar';
    assert.match(
      util.inspect(err, { compact: true, breakLength: 5 }),
      // eslint-disable-next-line no-regex-spaces
      /{ Error: foo\nbar\n    at .+\n  foo: 'bar' }/
    );
  },
};

export const logTest = {
  test() {
    const original = console.log;
    console.log = mock.fn();

    util.log('test');

    assert.strictEqual(console.log.mock.callCount(), 1);
    const args = console.log.mock.calls[0].arguments;
    assert.strictEqual(args.length, 3);
    assert.strictEqual(args[0], '%s - %s');
    // skipping the check on args[1] since it'll be a timestamp that changes
    assert.strictEqual(args[2], 'test');

    console.log = original;
  },
};

// Ported from test/parallel/test-abortsignal-cloneable.js, without the
// MessageChannel transfers.
export const transferableAbortSignal = {
  test() {
    const signal = util.transferableAbortSignal(AbortSignal.abort('boom'));
    assert.ok(signal instanceof AbortSignal);
    assert.ok(signal.aborted);
    assert.strictEqual(signal.reason, 'boom');

    const original = new AbortController().signal;
    assert.strictEqual(util.transferableAbortSignal(original), original);

    for (const value of [
      undefined,
      null,
      1,
      'signal',
      {},
      { aborted: false },
    ]) {
      assert.throws(() => util.transferableAbortSignal(value), {
        code: 'ERR_INVALID_ARG_TYPE',
        name: 'TypeError',
      });
    }
  },
};

export const transferableAbortController = {
  test() {
    const ac = util.transferableAbortController();
    assert.ok(ac instanceof AbortController);
    assert.strictEqual(ac.signal.aborted, false);
  },
};

export const aborted = {
  async test() {
    const signal = AbortSignal.timeout(10);
    await util.aborted(signal, {});

    await assert.rejects(util.aborted({}, {}), {
      message:
        'The "signal" argument must be an instance of AbortSignal. ' +
        'Received an instance of Object',
    });
  },
};

export const debuglog = {
  test() {
    const original = console.log;
    console.log = mock.fn();

    util.debuglog('test')('hello');

    assert.strictEqual(console.log.mock.callCount(), 1);
    const args = console.log.mock.calls[0].arguments;
    assert.strictEqual(args.length, 1);
    assert.strictEqual(args[0], 'TEST: hello\n');

    console.log = original;
  },
};

export const getCallSitesTest = {
  test() {
    const callSites = util.getCallSites();
    assert.strictEqual(callSites.length, 1);
    const [stack] = callSites;
    assert.strictEqual(stack.functionName, 'test');
    // The script name is the module's origin, which the two module registries
    // name differently: bare module name vs canonical URL.
    assert.strictEqual(
      stack.scriptName,
      Cloudflare.compatibilityFlags.new_module_registry
        ? 'file:///bundle/worker'
        : 'worker'
    );
    assert.strictEqual(typeof stack.lineNumber, 'number');
    assert.strictEqual(typeof stack.columnNumber, 'number');
    assert.strictEqual(typeof stack.column, 'number');

    // We leave this implementation for compat reasons.
    // Node.js originally introduced the API with the name `getCallSite()` as an experimental
    // API but then renamed it to `getCallSites()` soon after. We had already implemented the
    // API with the original name in a release. To avoid the possibility of breaking, we export
    // the function using both names.
    assert.strictEqual(typeof util.getCallSite, 'function');
  },
};

export const isDeepStrictEqual = {
  // https://github.com/nodejs/node/blob/2be863be08ff9f16eae6bb907388c354c55c3bfc/test/parallel/test-util-isDeepStrictEqual.js
  test() {
    function utilIsDeepStrict(a, b) {
      assert.strictEqual(util.isDeepStrictEqual(a, b), true);
      assert.strictEqual(util.isDeepStrictEqual(b, a), true);
    }

    function notUtilIsDeepStrict(a, b) {
      assert.strictEqual(util.isDeepStrictEqual(a, b), false);
      assert.strictEqual(util.isDeepStrictEqual(b, a), false);
    }

    // Handle boxed primitives
    {
      const boxedString = new String('test');
      const boxedSymbol = Object(Symbol());
      notUtilIsDeepStrict(new Boolean(true), Object(false));
      notUtilIsDeepStrict(Object(true), new Number(1));
      notUtilIsDeepStrict(new Number(2), new Number(1));
      notUtilIsDeepStrict(boxedSymbol, Object(Symbol()));
      notUtilIsDeepStrict(boxedSymbol, {});
      utilIsDeepStrict(boxedSymbol, boxedSymbol);
      utilIsDeepStrict(Object(true), Object(true));
      utilIsDeepStrict(Object(2), Object(2));
      utilIsDeepStrict(boxedString, Object('test'));
      boxedString.slow = true;
      notUtilIsDeepStrict(boxedString, Object('test'));
      boxedSymbol.slow = true;
      notUtilIsDeepStrict(boxedSymbol, {});
      utilIsDeepStrict(Object(BigInt(1)), Object(BigInt(1)));
      notUtilIsDeepStrict(Object(BigInt(1)), Object(BigInt(2)));

      const booleanish = new Boolean(true);
      Object.defineProperty(booleanish, Symbol.toStringTag, {
        value: 'String',
      });
      Object.setPrototypeOf(booleanish, String.prototype);
      notUtilIsDeepStrict(booleanish, new String('true'));

      const numberish = new Number(42);
      Object.defineProperty(numberish, Symbol.toStringTag, { value: 'String' });
      Object.setPrototypeOf(numberish, String.prototype);
      notUtilIsDeepStrict(numberish, new String('42'));

      const stringish = new String('0');
      Object.defineProperty(stringish, Symbol.toStringTag, { value: 'Number' });
      Object.setPrototypeOf(stringish, Number.prototype);
      notUtilIsDeepStrict(stringish, new Number(0));

      const bigintish = new Object(BigInt(42));
      Object.defineProperty(bigintish, Symbol.toStringTag, { value: 'String' });
      Object.setPrototypeOf(bigintish, String.prototype);
      notUtilIsDeepStrict(bigintish, new String('42'));

      const symbolish = new Object(Symbol('fhqwhgads'));
      Object.defineProperty(symbolish, Symbol.toStringTag, { value: 'String' });
      Object.setPrototypeOf(symbolish, String.prototype);
      notUtilIsDeepStrict(symbolish, new String('fhqwhgads'));
    }

    // Handle symbols (enumerable only)
    {
      const symbol1 = Symbol();
      const obj1 = { [symbol1]: 1 };
      const obj2 = { [symbol1]: 1 };
      const obj3 = { [Symbol()]: 1 };
      const obj4 = {};
      // Add a non enumerable symbol as well. It is going to be ignored!
      Object.defineProperty(obj2, Symbol(), { value: 1 });
      Object.defineProperty(obj4, symbol1, { value: 1 });
      notUtilIsDeepStrict(obj1, obj3);
      utilIsDeepStrict(obj1, obj2);
      notUtilIsDeepStrict(obj1, obj4);
      // TypedArrays have a fast path. Test for this as well.
      const a = new Uint8Array(4);
      const b = new Uint8Array(4);
      a[symbol1] = true;
      b[symbol1] = false;
      notUtilIsDeepStrict(a, b);
      b[symbol1] = true;
      utilIsDeepStrict(a, b);
      // The same as TypedArrays is valid for boxed primitives
      const boxedStringA = new String('test');
      const boxedStringB = new String('test');
      boxedStringA[symbol1] = true;
      notUtilIsDeepStrict(boxedStringA, boxedStringB);
      boxedStringA[symbol1] = true;
      utilIsDeepStrict(a, b);
    }
  },
};

export const isDeepStrictEqualComparesByReference = {
  // Node.js compares Promises, WeakMaps and WeakSets by reference: their
  // contents can't be inspected, so two different instances are never equal.
  test() {
    const cases = [
      [Promise.resolve(1), Promise.resolve(1)],
      [new WeakMap(), new WeakMap()],
      [new WeakSet(), new WeakSet()],
    ];
    for (const [a, b] of cases) {
      assert.strictEqual(util.isDeepStrictEqual(a, b), false);
      assert.strictEqual(util.isDeepStrictEqual(b, a), false);
      assert.strictEqual(util.isDeepStrictEqual(a, a), true);
      assert.strictEqual(util.isDeepStrictEqual({ a }, { a: b }), false);
      assert.throws(() => assert.deepStrictEqual(a, b), {
        code: 'ERR_ASSERTION',
      });
      assert.throws(() => assert.deepEqual(a, b), { code: 'ERR_ASSERTION' });
      assert.throws(() => assert.partialDeepStrictEqual(a, b), {
        code: 'ERR_ASSERTION',
      });
      assert.throws(() => assert.partialDeepStrictEqual({ a }, { a: b }), {
        code: 'ERR_ASSERTION',
      });
      assert.notDeepStrictEqual(a, b);
      assert.deepStrictEqual(a, a);
      assert.partialDeepStrictEqual(a, a);
      assert.partialDeepStrictEqual({ a, b }, { a });

      // As in Node.js, the first argument decides, so a real instance
      // never equals an object that only inherits from its prototype.
      const spoof = Object.create(Object.getPrototypeOf(a));
      assert.strictEqual(util.isDeepStrictEqual(a, spoof), false);
      assert.throws(() => assert.partialDeepStrictEqual(a, spoof), {
        code: 'ERR_ASSERTION',
      });
    }
  },
};

// Objects without Object.prototype in their chain, such as the result of
// querystring.parse(), must compare without throwing.
export const isDeepStrictEqualNullPrototype = {
  test() {
    const nullProto = (props) => Object.assign(Object.create(null), props);
    const check = (a, b, expected) => {
      assert.strictEqual(util.isDeepStrictEqual(a, b), expected);
      assert.strictEqual(util.isDeepStrictEqual(b, a), expected);
    };

    check(nullProto({ a: 1 }), nullProto({ a: 1 }), true);
    check(nullProto({ a: 1 }), nullProto({ a: 2 }), false);
    check(nullProto({ a: 1 }), nullProto({ b: 1 }), false);
    check(nullProto({ a: 1 }), { a: 1 }, false);
    check(nullProto({ a: { b: 1 } }), nullProto({ a: { b: 1 } }), true);

    const sym = Symbol('s');
    check(nullProto({ [sym]: 1 }), nullProto({ [sym]: 1 }), true);
    check(nullProto({ [sym]: 1 }), nullProto({ [sym]: 2 }), false);
    check(nullProto({ a: 1 }), nullProto({ a: 1, [sym]: 1 }), false);

    check(querystring.parse('a=1&b=2'), nullProto({ a: '1', b: '2' }), true);
    check(url.parse('/p?x=1', true).query, nullProto({ x: '1' }), true);

    // An own property can shadow the methods the comparison needs.
    check(
      { propertyIsEnumerable: 1, a: 1 },
      { propertyIsEnumerable: 1, a: 1 },
      true
    );

    const nullProtoArray = (...items) => Object.setPrototypeOf(items, null);
    check(nullProtoArray(1, 2), nullProtoArray(1, 2), true);
    check(nullProtoArray(1, 2), nullProtoArray(1, 3), false);
    // eslint-disable-next-line no-sparse-arrays
    const shadowed = () => Object.assign([1, , 3], { hasOwnProperty: 1 });
    check(shadowed(), shadowed(), true);
  },
};

export const isDeepStrictEqualSkipPrototype = {
  // https://github.com/nodejs/node/blob/v24.x/test/parallel/test-util-isDeepStrictEqual.js
  test() {
    {
      function ClassA(value) {
        this.value = value;
      }
      function ClassB(value) {
        this.value = value;
      }

      const objA = new ClassA(42);
      const objB = new ClassB(42);

      assert.strictEqual(util.isDeepStrictEqual(objA, objB), false);
      assert.strictEqual(util.isDeepStrictEqual(objA, objB, true), true);

      const objC = new ClassB(99);
      assert.strictEqual(util.isDeepStrictEqual(objA, objC, true), false);

      const nestedA = { obj: new ClassA('test'), num: 123 };
      const nestedB = { obj: new ClassB('test'), num: 123 };

      assert.strictEqual(util.isDeepStrictEqual(nestedA, nestedB), false);
      assert.strictEqual(util.isDeepStrictEqual(nestedA, nestedB, true), true);

      const uint8Array = new Uint8Array([1, 2, 3]);
      const buffer = Buffer.from([1, 2, 3]);

      assert.strictEqual(util.isDeepStrictEqual(uint8Array, buffer), false);
      assert.strictEqual(
        util.isDeepStrictEqual(uint8Array, buffer, true),
        true
      );
    }

    {
      class Parent {
        constructor(x) {
          this.x = x;
        }
      }
      class Child extends Parent {
        constructor(x, y) {
          super(x);
          this.y = y;
        }
      }
      function LegacyParent(x) {
        this.x = x;
      }
      function LegacyChild(x, y) {
        this.x = x;
        this.y = y;
      }

      const modernParent = new Parent(1);
      const legacyParent = new LegacyParent(1);

      assert.strictEqual(
        util.isDeepStrictEqual(modernParent, legacyParent),
        false
      );
      assert.strictEqual(
        util.isDeepStrictEqual(modernParent, legacyParent, true),
        true
      );

      const modern = new Child(1, 2);
      const legacy = new LegacyChild(1, 2);

      assert.strictEqual(util.isDeepStrictEqual(modern, legacy), false);
      assert.strictEqual(util.isDeepStrictEqual(modern, legacy, true), true);

      const literal = { name: 'test', values: [1, 2, 3] };
      function Constructor(name, values) {
        this.name = name;
        this.values = values;
      }
      const constructed = new Constructor('test', [1, 2, 3]);

      assert.strictEqual(util.isDeepStrictEqual(literal, constructed), false);
      assert.strictEqual(
        util.isDeepStrictEqual(literal, constructed, true),
        true
      );
      assert.strictEqual(
        util.isDeepStrictEqual(literal, constructed, false),
        false
      );
      assert.strictEqual(
        util.isDeepStrictEqual(literal, constructed, null),
        false
      );
      assert.strictEqual(
        util.isDeepStrictEqual(literal, constructed, undefined),
        false
      );
    }
  },
};

export const isArray = {
  test() {
    assert.ok(util.isArray([]));
    assert.ok(!util.isArray('hello world'));
  },
};

export const makeSureUtilTypesIsExported = {
  async test() {
    const types = await import('node:util/types');
    assert.ok(types, 'node:util/types is not exported');
    assert.ok(types.isTypedArray);
    assert.ok(types.default.isTypedArray);
  },
};

export const testTypes = {
  async test() {
    const {
      isCryptoKey,
      isKeyObject,
      isAsyncFunction,
      isGeneratorFunction,
      isGeneratorObject,
      isAnyArrayBuffer,
      isArrayBuffer,
      isArgumentsObject,
      isBoxedPrimitive,
      isDataView,
      isMap,
      isMapIterator,
      isModuleNamespaceObject,
      isNativeError,
      isPromise,
      isProxy,
      isSet,
      isSetIterator,
      isSharedArrayBuffer,
      isWeakMap,
      isWeakSet,
      isRegExp,
      isDate,
      isStringObject,
      isSymbolObject,
      isNumberObject,
      isBooleanObject,
      isBigIntObject,
      isArrayBufferView,
      isBigInt64Array,
      isBigUint64Array,
      isFloat16Array,
      isFloat32Array,
      isFloat64Array,
      isInt8Array,
      isInt16Array,
      isInt32Array,
      isTypedArray,
      isUint8Array,
      isUint8ClampedArray,
      isUint16Array,
      isUint32Array,
      isExternal,
    } = await import('node:util/types');

    {
      const key = await crypto.subtle.importKey(
        'raw',
        new Uint8Array(3),
        {
          name: 'HMAC',
          hash: 'SHA-256',
        },
        false,
        ['sign']
      );
      assert.ok(isCryptoKey(key));
      assert.ok(!isCryptoKey(1));
    }

    {
      const { createSecretKey } = await import('node:crypto');
      const key = createSecretKey('hello', 'utf8');
      assert.ok(isKeyObject(key));
      assert.ok(!isKeyObject(1));
    }

    {
      const foo = async () => {};
      assert.ok(isAsyncFunction(foo));
      assert.ok(!isAsyncFunction(1));
    }

    {
      function* foo() {}
      assert.ok(isGeneratorFunction(foo));
      assert.ok(!isGeneratorFunction(1));
    }

    {
      function* foo() {}
      const gen = foo();
      assert.ok(isGeneratorObject(gen));
      assert.ok(!isGeneratorObject(1));
    }

    {
      assert.ok(isAnyArrayBuffer(new ArrayBuffer(0)));
      assert.ok(isAnyArrayBuffer(new SharedArrayBuffer(0)));
      assert.ok(!isAnyArrayBuffer(1));
    }

    {
      assert.ok(isArrayBuffer(new ArrayBuffer(0)));
      assert.ok(!isArrayBuffer(new SharedArrayBuffer(0)));
      assert.ok(!isArrayBuffer(1));
    }

    {
      (function () {
        assert.ok(isArgumentsObject(arguments));
        assert.ok(!isArgumentsObject(1));
      })();
    }

    {
      assert.ok(isBoxedPrimitive(new String('')));
      assert.ok(!isBoxedPrimitive(1));
    }

    {
      assert.ok(isDataView(new DataView(new ArrayBuffer(1))));
      assert.ok(!isDataView(1));
    }

    {
      assert.ok(isMap(new Map()));
      assert.ok(!isMap(1));
    }

    {
      const map = new Map();
      assert.ok(isMapIterator(map.values()));
      assert.ok(!isMapIterator(1));
    }

    {
      const mod = await import('node:net');
      assert.ok(isModuleNamespaceObject(mod));
      assert.ok(!isModuleNamespaceObject(1));
    }

    {
      assert.ok(isNativeError(new Error()));
      assert.ok(!isNativeError(1));
    }

    {
      assert.ok(isPromise(Promise.resolve()));
      assert.ok(!isPromise(1));
    }

    {
      assert.ok(isProxy(new Proxy({}, {})));
      assert.ok(!isProxy(1));
    }

    {
      assert.ok(isSet(new Set()));
      assert.ok(!isSet(1));
    }

    {
      const set = new Set();
      assert.ok(isSetIterator(set.values()));
      assert.ok(!isSetIterator(1));
    }

    {
      assert.ok(isSharedArrayBuffer(new SharedArrayBuffer(0)));
      assert.ok(!isSharedArrayBuffer(new ArrayBuffer(0)));
      assert.ok(!isSharedArrayBuffer(1));
    }

    {
      assert.ok(isWeakMap(new WeakMap()));
      assert.ok(!isWeakMap(1));
    }

    {
      assert.ok(isWeakSet(new WeakSet()));
      assert.ok(!isWeakSet(1));
    }

    {
      assert.ok(isRegExp(/abc/));
      assert.ok(!isRegExp(1));
    }

    {
      assert.ok(isDate(new Date()));
      assert.ok(!isDate(1));
    }

    {
      assert.ok(isStringObject(new String('')));
      assert.ok(!isStringObject(''));
    }

    {
      assert.ok(isSymbolObject(Object(Symbol('test'))));
      assert.ok(!isSymbolObject(1));
    }

    {
      assert.ok(isNumberObject(new Number(1)));
      assert.ok(!isNumberObject(1));
    }

    {
      assert.ok(isBooleanObject(new Boolean()));
      assert.ok(!isBooleanObject(1));
    }

    {
      assert.ok(isBigIntObject(Object(1n)));
      assert.ok(!isBigIntObject(1));
    }

    {
      assert.ok(isArrayBufferView(new Uint8Array(0)));
      assert.ok(isArrayBufferView(new DataView(new ArrayBuffer(0))));
      assert.ok(!isArrayBufferView(1));
    }

    {
      assert.ok(isBigInt64Array(new BigInt64Array(0)));
      assert.ok(!isBigInt64Array(1));
    }

    {
      assert.ok(isBigUint64Array(new BigUint64Array(0)));
      assert.ok(!isBigUint64Array(1));
    }

    {
      assert.ok(isFloat16Array(new Float16Array(0)));
      assert.ok(!isFloat16Array(1));
    }

    {
      assert.ok(isFloat32Array(new Float32Array(0)));
      assert.ok(!isFloat32Array(1));
    }

    {
      assert.ok(isFloat64Array(new Float64Array(0)));
      assert.ok(!isFloat64Array(1));
    }

    {
      assert.ok(isInt8Array(new Int8Array(0)));
      assert.ok(!isInt8Array(1));
    }

    {
      assert.ok(isInt16Array(new Int16Array(0)));
      assert.ok(!isInt16Array(1));
    }

    {
      assert.ok(isInt32Array(new Int32Array(0)));
      assert.ok(!isInt32Array(1));
    }

    {
      assert.ok(isTypedArray(new Uint8Array(0)));
      assert.ok(!isTypedArray(new DataView(new ArrayBuffer(0))));
      assert.ok(!isTypedArray(1));
    }

    {
      assert.ok(isUint8Array(new Uint8Array(0)));
      assert.ok(!isUint8Array(1));
    }

    {
      assert.ok(isUint8ClampedArray(new Uint8ClampedArray(0)));
      assert.ok(!isUint8ClampedArray(new Uint8Array(0)));
      assert.ok(!isUint8ClampedArray(1));
    }

    {
      assert.ok(isUint16Array(new Uint16Array(0)));
      assert.ok(!isUint16Array(1));
    }

    {
      assert.ok(isUint32Array(new Uint32Array(0)));
      assert.ok(!isUint32Array(1));
    }

    {
      // We don't really expose any externals in any existing APIS
      // where this would be useful, but hey, let's test it anyway.
      assert.ok(!isExternal({}));
    }
  },
};

// https://github.com/nodejs/node/blob/2be863be08ff9f16eae6bb907388c354c55c3bfc/test/parallel/test-util-inspect-getters-accessing-this.js
export const testInspectGetters = {
  async test() {
    // This test ensures that util.inspect logs getters
    // which access this.
    {
      class X {
        constructor() {
          this._y = 123;
        }

        get y() {
          return this._y;
        }
      }

      const result = inspect(new X(), {
        getters: true,
        showHidden: true,
      });

      assert.strictEqual(result, 'X { _y: 123, [y]: [Getter: 123] }');
    }

    // Regression test for https://github.com/nodejs/node/issues/37054
    {
      class A {
        constructor(B) {
          this.B = B;
        }
        get b() {
          return this.B;
        }
      }

      class B {
        constructor() {
          this.A = new A(this);
        }
        get a() {
          return this.A;
        }
      }

      const result = inspect(new B(), {
        depth: 1,
        getters: true,
        showHidden: true,
      });

      assert.strictEqual(
        result,
        '<ref *1> B {\n' +
          '  A: A { B: [Circular *1], [b]: [Getter] [Circular *1] },\n' +
          '  [a]: [Getter] A { B: [Circular *1], [b]: [Getter] [Circular *1] }\n' +
          '}'
      );
    }
  },
};

// https://github.com/nodejs/node/blob/2be863be08ff9f16eae6bb907388c354c55c3bfc/test/parallel/test-util-callbackify.js
export const testCallbackify = {
  async test() {
    const values = [
      'hello world',
      null,
      undefined,
      false,
      0,
      {},
      { key: 'value' },
      Symbol('I am a symbol'),
      function ok() {},
      ['array', 'with', 4, 'values'],
      new Error('boo'),
    ];

    {
      // Test that the resolution value is passed as second argument to callback
      for (const value of values) {
        // Test and `async function`
        async function asyncFn() {
          return value;
        }

        const cbAsyncFn = callbackify(asyncFn);
        cbAsyncFn(
          commonMustCall(function (err, ret) {
            assert.ifError(err);
            assert.strictEqual(ret, value);
          })
        );

        // Test Promise factory
        function promiseFn() {
          return Promise.resolve(value);
        }

        const cbPromiseFn = callbackify(promiseFn);
        cbPromiseFn(
          commonMustCall(function (err, ret) {
            assert.ifError(err);
            assert.strictEqual(ret, value);
          })
        );

        // Test Thenable
        function thenableFn() {
          return {
            then(onRes, onRej) {
              onRes(value);
            },
          };
        }

        const cbThenableFn = callbackify(thenableFn);
        cbThenableFn(
          commonMustCall(function (err, ret) {
            assert.ifError(err);
            assert.strictEqual(ret, value);
          })
        );
      }
    }

    {
      // Test that rejection reason is passed as first argument to callback
      for (const value of values) {
        // Test an `async function`
        async function asyncFn() {
          return Promise.reject(value);
        }

        const cbAsyncFn = callbackify(asyncFn);
        assert.strictEqual(cbAsyncFn.length, 1);
        assert.strictEqual(cbAsyncFn.name, 'asyncFnCallbackified');
        cbAsyncFn(
          commonMustCall((err, ret) => {
            assert.strictEqual(ret, undefined);
            if (err instanceof Error) {
              if ('reason' in err) {
                assert(!value);
                assert.strictEqual(err.code, 'ERR_FALSY_VALUE_REJECTION');
                assert.strictEqual(err.reason, value);
              } else {
                assert.strictEqual(String(value).endsWith(err.message), true);
              }
            } else {
              assert.strictEqual(err, value);
            }
          })
        );

        // Test a Promise factory
        function promiseFn() {
          return Promise.reject(value);
        }
        const obj = {};
        Object.defineProperty(promiseFn, 'name', {
          value: obj,
          writable: false,
          enumerable: false,
          configurable: true,
        });

        const cbPromiseFn = callbackify(promiseFn);
        assert.strictEqual(promiseFn.name, obj);
        cbPromiseFn(
          commonMustCall((err, ret) => {
            assert.strictEqual(ret, undefined);
            if (err instanceof Error) {
              if ('reason' in err) {
                assert(!value);
                assert.strictEqual(err.code, 'ERR_FALSY_VALUE_REJECTION');
                assert.strictEqual(err.reason, value);
              } else {
                assert.strictEqual(String(value).endsWith(err.message), true);
              }
            } else {
              assert.strictEqual(err, value);
            }
          })
        );

        // Test Thenable
        function thenableFn() {
          return {
            then(onRes, onRej) {
              onRej(value);
            },
          };
        }

        const cbThenableFn = callbackify(thenableFn);
        cbThenableFn(
          commonMustCall((err, ret) => {
            assert.strictEqual(ret, undefined);
            if (err instanceof Error) {
              if ('reason' in err) {
                assert(!value);
                assert.strictEqual(err.code, 'ERR_FALSY_VALUE_REJECTION');
                assert.strictEqual(err.reason, value);
              } else {
                assert.strictEqual(String(value).endsWith(err.message), true);
              }
            } else {
              assert.strictEqual(err, value);
            }
          })
        );
      }
    }

    await new Promise((resolve) => queueMicrotask(resolve));

    {
      // Test that arguments passed to callbackified function are passed to original
      for (const value of values) {
        async function asyncFn(arg) {
          assert.strictEqual(arg, value);
          return arg;
        }

        const cbAsyncFn = callbackify(asyncFn);
        assert.strictEqual(cbAsyncFn.length, 2);
        assert.notStrictEqual(
          Object.getPrototypeOf(cbAsyncFn),
          Object.getPrototypeOf(asyncFn)
        );
        assert.strictEqual(
          Object.getPrototypeOf(cbAsyncFn),
          Function.prototype
        );
        cbAsyncFn(
          value,
          commonMustCall(function (err, ret) {
            assert.ifError(err);
            assert.strictEqual(ret, value);
          })
        );

        function promiseFn(arg) {
          assert.strictEqual(arg, value);
          return Promise.resolve(arg);
        }
        const obj = {};
        Object.defineProperty(promiseFn, 'length', {
          value: obj,
          writable: false,
          enumerable: false,
          configurable: true,
        });

        const cbPromiseFn = callbackify(promiseFn);
        assert.strictEqual(promiseFn.length, obj);
        cbPromiseFn(
          value,
          commonMustCall(function (err, ret) {
            assert.ifError(err);
            assert.strictEqual(ret, value);
          })
        );
      }
    }

    {
      // Test that `this` binding is the same for callbackified and original
      for (const value of values) {
        const iAmThis = {
          fn(arg) {
            assert.strictEqual(this, iAmThis);
            return Promise.resolve(arg);
          },
        };
        iAmThis.cbFn = callbackify(iAmThis.fn);
        iAmThis.cbFn(
          value,
          commonMustCall(function (err, ret) {
            assert.ifError(err);
            assert.strictEqual(ret, value);
            assert.strictEqual(this, iAmThis);
          })
        );

        const iAmThat = {
          async fn(arg) {
            assert.strictEqual(this, iAmThat);
            return arg;
          },
        };
        iAmThat.cbFn = callbackify(iAmThat.fn);
        iAmThat.cbFn(
          value,
          commonMustCall(function (err, ret) {
            assert.ifError(err);
            assert.strictEqual(ret, value);
            assert.strictEqual(this, iAmThat);
          })
        );
      }
    }

    {
      // Verify that non-function inputs throw.
      ['foo', null, undefined, false, 0, {}, Symbol(), []].forEach((value) => {
        assert.throws(
          () => {
            callbackify(value);
          },
          {
            code: 'ERR_INVALID_ARG_TYPE',
            name: 'TypeError',
            message:
              'The "original" argument must be of type function.' +
              invalidArgTypeHelper(value),
          }
        );
      });
    }

    {
      async function asyncFn() {
        return 42;
      }

      const cb = callbackify(asyncFn);
      const args = [];

      // Verify that the last argument to the callbackified function is a function.
      ['foo', null, undefined, false, 0, {}, Symbol(), []].forEach((value) => {
        args.push(value);
        assert.throws(
          () => {
            cb(...args);
          },
          {
            code: 'ERR_INVALID_ARG_TYPE',
            name: 'TypeError',
            message:
              'The last argument must be of type function.' +
              invalidArgTypeHelper(value),
          }
        );
      });
    }

    {
      // Test Promise factory
      function promiseFn(value) {
        return Promise.reject(value);
      }

      const cbPromiseFn = callbackify(promiseFn);

      cbPromiseFn(null, (err) => {
        assert.strictEqual(
          err.message,
          'Promise was rejected with falsy value'
        );
        assert.strictEqual(err.code, 'ERR_FALSY_VALUE_REJECTION');
        assert.strictEqual(err.reason, null);
        // const stack = err.stack.split(/[\r\n]+/);
        // assert.match(stack[1], /at process\.processTicksAndRejections/);
      });
    }

    await new Promise((resolve) => queueMicrotask(resolve));

    assertCalledMustCalls();
  },
};

// https://github.com/nodejs/node/blob/2be863be08ff9f16eae6bb907388c354c55c3bfc/test/parallel/test-util-inherits.js
export const testInherits = {
  async test() {
    // Super constructor
    function A() {
      this._a = 'a';
    }
    A.prototype.a = function () {
      return this._a;
    };

    // One level of inheritance
    function B(value) {
      A.call(this);
      this._b = value;
    }
    inherits(B, A);
    B.prototype.b = function () {
      return this._b;
    };

    assert.deepStrictEqual(Object.getOwnPropertyDescriptor(B, 'super_'), {
      value: A,
      enumerable: false,
      configurable: true,
      writable: true,
    });

    const b = new B('b');
    assert.strictEqual(b.a(), 'a');
    assert.strictEqual(b.b(), 'b');
    assert.strictEqual(b.constructor, B);

    // Two levels of inheritance
    function C() {
      B.call(this, 'b');
      this._c = 'c';
    }
    inherits(C, B);
    C.prototype.c = function () {
      return this._c;
    };
    C.prototype.getValue = function () {
      return this.a() + this.b() + this.c();
    };

    assert.strictEqual(C.super_, B);

    const c = new C();
    assert.strictEqual(c.getValue(), 'abc');
    assert.strictEqual(c.constructor, C);

    // Inherits can be called after setting prototype properties
    function D() {
      C.call(this);
      this._d = 'd';
    }

    D.prototype.d = function () {
      return this._d;
    };
    inherits(D, C);

    assert.strictEqual(D.super_, C);

    const d = new D();
    assert.strictEqual(d.c(), 'c');
    assert.strictEqual(d.d(), 'd');
    assert.strictEqual(d.constructor, D);

    // ES6 classes can inherit from a constructor function
    class E {
      constructor() {
        D.call(this);
        this._e = 'e';
      }
      e() {
        return this._e;
      }
    }
    inherits(E, D);

    assert.strictEqual(E.super_, D);

    const e = new E();
    assert.strictEqual(e.getValue(), 'abc');
    assert.strictEqual(e.d(), 'd');
    assert.strictEqual(e.e(), 'e');
    assert.strictEqual(e.constructor, E);

    // Should throw with invalid arguments
    assert.throws(
      () => {
        inherits(A, {});
      },
      {
        code: 'ERR_INVALID_ARG_TYPE',
        name: 'TypeError',
        message:
          'The "superCtor.prototype" property must be of type object. ' +
          'Received undefined',
      }
    );

    assert.throws(
      () => {
        inherits(A, null);
      },
      {
        code: 'ERR_INVALID_ARG_TYPE',
        name: 'TypeError',
        message:
          'The "superCtor" argument must be of type function. ' +
          'Received null',
      }
    );

    assert.throws(
      () => {
        inherits(null, A);
      },
      {
        code: 'ERR_INVALID_ARG_TYPE',
        name: 'TypeError',
        message: 'The "ctor" argument must be of type function. Received null',
      }
    );
  },
};

// https://github.com/nodejs/node/blob/2be863be08ff9f16eae6bb907388c354c55c3bfc/test/parallel/test-util-promisify.js
export const testPromisify = {
  async test() {
    // TODO(soon): Enable once fs supported
    // const stat = promisify(fs.stat);

    // {
    //   const promise = stat(__filename);
    //   assert(promise instanceof Promise);
    //   promise.then(mustCall((value) => {
    //     assert.deepStrictEqual(value, fs.statSync(__filename));
    //   }));
    // }

    // {
    //   const promise = stat('/dontexist');
    //   promise.catch(mustCall((error) => {
    //     assert(error.message.includes('ENOENT: no such file or directory, stat'));
    //   }));
    // }

    {
      function fn() {}

      function promisifedFn() {}
      fn[promisify.custom] = promisifedFn;
      assert.strictEqual(promisify(fn), promisifedFn);
      assert.strictEqual(promisify(promisify(fn)), promisifedFn);
    }

    {
      function fn() {}

      function promisifiedFn() {}

      // util.promisify.custom is a shared symbol which can be accessed
      // as `Symbol.for("nodejs.util.promisify.custom")`.
      const kCustomPromisifiedSymbol = Symbol.for(
        'nodejs.util.promisify.custom'
      );
      fn[kCustomPromisifiedSymbol] = promisifiedFn;

      assert.strictEqual(kCustomPromisifiedSymbol, promisify.custom);
      assert.strictEqual(promisify(fn), promisifiedFn);
      assert.strictEqual(promisify(promisify(fn)), promisifiedFn);
    }

    {
      function fn() {}
      fn[promisify.custom] = 42;
      assert.throws(() => promisify(fn), {
        code: 'ERR_INVALID_ARG_TYPE',
        name: 'TypeError',
      });
    }

    {
      const firstValue = 5;
      const secondValue = 17;

      function fn(callback) {
        callback(null, firstValue, secondValue);
      }

      fn[Symbol.for('nodejs.util.promisify.custom.args')] = ['first', 'second'];

      promisify(fn)().then(
        commonMustCall((obj) => {
          assert.deepStrictEqual(obj, {
            first: firstValue,
            second: secondValue,
          });
        })
      );
    }

    // vm unsupported
    // {
    //   const fn = vm.runInNewContext('(function() {})');
    //   assert.notStrictEqual(Object.getPrototypeOf(promisify(fn)),
    //                         Function.prototype);
    // }

    {
      function fn(callback) {
        callback(null, 'foo', 'bar');
      }
      promisify(fn)().then(
        commonMustCall((value) => {
          assert.strictEqual(value, 'foo');
        })
      );
    }

    {
      function fn(callback) {
        callback(null);
      }
      promisify(fn)().then(
        commonMustCall((value) => {
          assert.strictEqual(value, undefined);
        })
      );
    }

    {
      function fn(callback) {
        callback();
      }
      promisify(fn)().then(
        commonMustCall((value) => {
          assert.strictEqual(value, undefined);
        })
      );
    }

    {
      function fn(err, val, callback) {
        callback(err, val);
      }
      promisify(fn)(null, 42).then(
        commonMustCall((value) => {
          assert.strictEqual(value, 42);
        })
      );
    }

    {
      function fn(err, val, callback) {
        callback(err, val);
      }
      promisify(fn)(new Error('oops'), null).catch(
        commonMustCall((err) => {
          assert.strictEqual(err.message, 'oops');
        })
      );
    }

    {
      function fn(err, val, callback) {
        callback(err, val);
      }

      (async () => {
        const value = await promisify(fn)(null, 42);
        assert.strictEqual(value, 42);
      })().then(commonMustCall());
    }

    {
      const o = {};
      const fn = promisify(function (cb) {
        cb(null, this === o);
      });

      o.fn = fn;

      o.fn().then(commonMustCall((val) => assert(val)));
    }

    {
      const err = new Error(
        'Should not have called the callback with the error.'
      );
      const stack = err.stack;

      const fn = promisify(function (cb) {
        cb(null);
        cb(err);
      });

      (async () => {
        await fn();
        await Promise.resolve();
        return assert.strictEqual(stack, err.stack);
      })().then(commonMustCall());
    }

    {
      function c() {}
      const a = promisify(function () {});
      const b = promisify(a);
      assert.notStrictEqual(c, a);
      assert.strictEqual(a, b);
    }

    {
      let errToThrow;
      const thrower = promisify(function (a, b, c, cb) {
        errToThrow = new Error();
        throw errToThrow;
      });
      thrower(1, 2, 3)
        .then(assert.fail)
        .then(assert.fail, (e) => assert.strictEqual(e, errToThrow));
    }

    {
      const err = new Error();

      const a = promisify((cb) => cb(err))();
      const b = promisify(() => {
        throw err;
      })();

      await Promise.all([
        a.then(assert.fail, function (e) {
          assert.strictEqual(err, e);
        }),
        b.then(assert.fail, function (e) {
          assert.strictEqual(err, e);
        }),
      ]);
    }

    [undefined, null, true, 0, 'str', {}, [], Symbol()].forEach((input) => {
      assert.throws(() => promisify(input), {
        code: 'ERR_INVALID_ARG_TYPE',
        name: 'TypeError',
        message:
          'The "original" argument must be of type function.' +
          invalidArgTypeHelper(input),
      });
    });
  },
};

// https://github.com/nodejs/node/blob/2be863be08ff9f16eae6bb907388c354c55c3bfc/test/parallel/test-util-stripvtcontrolcharacters.js
export const testStripVtControlCharacters = {
  async test() {
    // Ref: https://github.com/chalk/ansi-regex/blob/main/test.js
    const tests = [
      // [before, expected]
      [
        '\u001B[0m\u001B[4m\u001B[42m\u001B[31mfoo\u001B[39m\u001B[49m\u001B[24mfoo\u001B[0m',
        'foofoo',
      ], // Basic ANSI
      ['\u001B[0;33;49;3;9;4mbar\u001B[0m', 'bar'], // Advanced colors
      ['foo\u001B[0gbar', 'foobar'], // Clear tabs
      ['foo\u001B[Kbar', 'foobar'], // Clear line
      ['foo\u001B[2Jbar', 'foobar'], // Clear screen
    ];

    for (const ST of ['\u0007', '\u001B\u005C', '\u009C']) {
      tests.push(
        [`\u001B]8;;mailto:no-replay@mail.com${ST}mail\u001B]8;;${ST}`, 'mail'],
        [
          `\u001B]8;k=v;https://example-a.com/?a_b=1&c=2#tit%20le${ST}click\u001B]8;;${ST}`,
          'click',
        ]
      );
    }

    for (const [before, expected] of tests) {
      assert.strictEqual(stripVTControlCharacters(before), expected);
    }
  },
};

// Ported from test/parallel/test-util-styletext-hex.js, without the
// TTY and environment variable cases.
export const testStyleTextHex = {
  async test() {
    const style = (format, text = 'test') =>
      styleText(format, text, { validateStream: false });

    for (const [hex, rgb] of [
      ['#ffcc00', '255;204;0'],
      ['#000000', '0;0;0'],
      ['#ffffff', '255;255;255'],
      ['#AABBCC', '170;187;204'],
      ['#aAbBcC', '170;187;204'],
      ['#fc0', '255;204;0'],
      ['#000', '0;0;0'],
      ['#fff', '255;255;255'],
      ['#FFF', '255;255;255'],
      ['#abc', '170;187;204'],
    ]) {
      assert.strictEqual(style(hex), `\u001b[38;2;${rgb}mtest\u001b[39m`);
    }

    assert.strictEqual(
      style(['bold', '#ff0000']),
      '\u001b[1m\u001b[38;2;255;0;0mtest\u001b[39m\u001b[22m'
    );
    assert.strictEqual(
      style(['#00ff00', 'underline']),
      '\u001b[38;2;0;255;0m\u001b[4mtest\u001b[24m\u001b[39m'
    );
    assert.strictEqual(
      style(['none', '#ff0000']),
      '\u001b[38;2;255;0;0mtest\u001b[39m'
    );
    assert.strictEqual(
      style(['#ff0000', '#00ff00']),
      '\u001b[38;2;255;0;0m\u001b[38;2;0;255;0mtest\u001b[39m\u001b[39m'
    );

    // After a nested hex color ends, the outer one is restored.
    assert.strictEqual(
      style('#ff0000', `before${style('#0000ff', 'inner')}after`),
      '\u001b[38;2;255;0;0mbefore\u001b[38;2;0;0;255minner' +
        '\u001b[38;2;255;0;0mafter\u001b[39m'
    );

    // Without '#' the string is checked against the named styles.
    assert.throws(() => style('ffcc00'), { code: 'ERR_INVALID_ARG_VALUE' });

    for (const format of [
      '#gggggg',
      '#ffcc',
      '#ffcc0',
      '#ffcc000',
      '#',
      ['bold', '#xyz'],
    ]) {
      assert.throws(() => style(format), {
        code: 'ERR_INVALID_ARG_VALUE',
        message: /must be a valid hex color/,
      });
    }

    // A malformed hex color throws even when colors are not applied.
    assert.throws(() => styleText('#ffcc0', 'test'), {
      code: 'ERR_INVALID_ARG_VALUE',
      message: /must be a valid hex color/,
    });
    assert.strictEqual(styleText('#ffcc00', 'test'), 'test');
  },
};

export const testStyleText = {
  async test() {
    const styled = '\u001b[31mtest\u001b[39m';
    const _noChange = 'test';

    [undefined, null, false, 5n, 5, Symbol(), () => {}, {}].forEach(
      (invalidOption) => {
        assert.throws(
          () => {
            styleText(invalidOption, 'test');
          },
          {
            code: 'ERR_INVALID_ARG_VALUE',
          }
        );
        assert.throws(
          () => {
            styleText('red', invalidOption);
          },
          {
            code: 'ERR_INVALID_ARG_TYPE',
          }
        );
      }
    );

    assert.throws(
      () => {
        styleText('invalid', 'text');
      },
      {
        code: 'ERR_INVALID_ARG_VALUE',
      }
    );

    assert.strictEqual(
      styleText('red', 'test', { validateStream: false }),
      '\u001b[31mtest\u001b[39m'
    );

    assert.strictEqual(
      styleText(['bold', 'red'], 'test', { validateStream: false }),
      '\u001b[1m\u001b[31mtest\u001b[39m\u001b[22m'
    );

    assert.strictEqual(
      styleText(['bold', 'red'], 'test', { validateStream: false }),
      styleText('bold', styleText('red', 'test', { validateStream: false }), {
        validateStream: false,
      })
    );

    assert.throws(
      () => {
        styleText(['invalid'], 'text');
      },
      {
        code: 'ERR_INVALID_ARG_VALUE',
      }
    );

    assert.throws(
      () => {
        styleText('red', 'text', { stream: {} });
      },
      {
        code: 'ERR_INVALID_ARG_TYPE',
      }
    );

    // does not throw
    styleText('red', 'text', { stream: {}, validateStream: false });

    assert.strictEqual(
      styleText('red', 'test', { validateStream: false }),
      styled
    );

    assert.strictEqual(styleText('none', 'test'), 'test');
  },
};

const validContent = `BASIC=basic

# COMMENTS=work
#BASIC=basic2
#BASIC=basic3

# previous line intentionally left blank
AFTER_LINE=after_line
A="B=C"
B=C=D
EMPTY=
EMPTY_SINGLE_QUOTES=''
EMPTY_DOUBLE_QUOTES=""
EMPTY_BACKTICKS=\`\`
SINGLE_QUOTES='single_quotes'
SINGLE_QUOTES_SPACED='    single quotes    '
DOUBLE_QUOTES="double_quotes"
DOUBLE_QUOTES_SPACED="    double quotes    "
DOUBLE_QUOTES_INSIDE_SINGLE='double "quotes" work inside single quotes'
DOUBLE_QUOTES_WITH_NO_SPACE_BRACKET="{ port: $MONGOLAB_PORT}"
SINGLE_QUOTES_INSIDE_DOUBLE="single 'quotes' work inside double quotes"
BACKTICKS_INSIDE_SINGLE='\`backticks\` work inside single quotes'
BACKTICKS_INSIDE_DOUBLE="\`backticks\` work inside double quotes"
BACKTICKS=\`backticks\`
BACKTICKS_SPACED=\`    backticks    \`
DOUBLE_QUOTES_INSIDE_BACKTICKS=\`double "quotes" work inside backticks\`
SINGLE_QUOTES_INSIDE_BACKTICKS=\`single 'quotes' work inside backticks\`
DOUBLE_AND_SINGLE_QUOTES_INSIDE_BACKTICKS=\`double "quotes" and single 'quotes' work inside backticks\`
EXPAND_NEWLINES="expand\\nnew\\nlines"
DONT_EXPAND_UNQUOTED=dontexpand\\nnewlines
DONT_EXPAND_SQUOTED='dontexpand\\nnewlines'
# COMMENTS=work
INLINE_COMMENTS=inline comments # work #very #well
INLINE_COMMENTS_SINGLE_QUOTES='inline comments outside of #singlequotes' # work
INLINE_COMMENTS_DOUBLE_QUOTES="inline comments outside of #doublequotes" # work
INLINE_COMMENTS_BACKTICKS=\`inline comments outside of #backticks\` # work
INLINE_COMMENTS_SPACE=inline comments start with a#number sign. no space required.
EQUAL_SIGNS=equals==
RETAIN_INNER_QUOTES={"foo": "bar"}
RETAIN_INNER_QUOTES_AS_STRING='{"foo": "bar"}'
RETAIN_INNER_QUOTES_AS_BACKTICKS=\`{"foo": "bar's"}\`
TRIM_SPACE_FROM_UNQUOTED=    some spaced out string
SPACE_BEFORE_DOUBLE_QUOTES=   "space before double quotes"
EMAIL=therealnerdybeast@example.tld
    SPACED_KEY = parsed
EDGE_CASE_INLINE_COMMENTS="VALUE1" # or "VALUE2" or "VALUE3"

MULTI_DOUBLE_QUOTED="THIS
IS
A
MULTILINE
STRING"

MULTI_SINGLE_QUOTED='THIS
IS
A
MULTILINE
STRING'

MULTI_BACKTICKED=\`THIS
IS
A
"MULTILINE'S"
STRING\`
export EXPORT_EXAMPLE = ignore export

MULTI_NOT_VALID_QUOTE="
MULTI_NOT_VALID=THIS
IS NOT MULTILINE`;

export const testParseEnv = {
  async test() {
    {
      assert.deepStrictEqual(parseEnv(validContent), {
        A: 'B=C',
        B: 'C=D',
        AFTER_LINE: 'after_line',
        BACKTICKS: 'backticks',
        BACKTICKS_INSIDE_DOUBLE: '`backticks` work inside double quotes',
        BACKTICKS_INSIDE_SINGLE: '`backticks` work inside single quotes',
        BACKTICKS_SPACED: '    backticks    ',
        BASIC: 'basic',
        DONT_EXPAND_SQUOTED: 'dontexpand\\nnewlines',
        DONT_EXPAND_UNQUOTED: 'dontexpand\\nnewlines',
        DOUBLE_AND_SINGLE_QUOTES_INSIDE_BACKTICKS:
          'double "quotes" and single \'quotes\' work inside backticks',
        DOUBLE_QUOTES: 'double_quotes',
        DOUBLE_QUOTES_INSIDE_BACKTICKS: 'double "quotes" work inside backticks',
        DOUBLE_QUOTES_INSIDE_SINGLE:
          'double "quotes" work inside single quotes',
        DOUBLE_QUOTES_SPACED: '    double quotes    ',
        DOUBLE_QUOTES_WITH_NO_SPACE_BRACKET: '{ port: $MONGOLAB_PORT}',
        EDGE_CASE_INLINE_COMMENTS: 'VALUE1',
        EMAIL: 'therealnerdybeast@example.tld',
        EMPTY: '',
        EMPTY_BACKTICKS: '',
        EMPTY_DOUBLE_QUOTES: '',
        EMPTY_SINGLE_QUOTES: '',
        EQUAL_SIGNS: 'equals==',
        EXPORT_EXAMPLE: 'ignore export',
        EXPAND_NEWLINES: 'expand\nnew\nlines',
        INLINE_COMMENTS: 'inline comments',
        INLINE_COMMENTS_BACKTICKS: 'inline comments outside of #backticks',
        INLINE_COMMENTS_DOUBLE_QUOTES:
          'inline comments outside of #doublequotes',
        INLINE_COMMENTS_SINGLE_QUOTES:
          'inline comments outside of #singlequotes',
        INLINE_COMMENTS_SPACE: 'inline comments start with a',
        MULTI_BACKTICKED: 'THIS\nIS\nA\n"MULTILINE\'S"\nSTRING',
        MULTI_DOUBLE_QUOTED: 'THIS\nIS\nA\nMULTILINE\nSTRING',
        MULTI_NOT_VALID: 'THIS',
        MULTI_NOT_VALID_QUOTE: '"',
        MULTI_SINGLE_QUOTED: 'THIS\nIS\nA\nMULTILINE\nSTRING',
        RETAIN_INNER_QUOTES: '{"foo": "bar"}',
        RETAIN_INNER_QUOTES_AS_BACKTICKS: '{"foo": "bar\'s"}',
        RETAIN_INNER_QUOTES_AS_STRING: '{"foo": "bar"}',
        SINGLE_QUOTES: 'single_quotes',
        SINGLE_QUOTES_INSIDE_BACKTICKS: "single 'quotes' work inside backticks",
        SINGLE_QUOTES_INSIDE_DOUBLE:
          "single 'quotes' work inside double quotes",
        SINGLE_QUOTES_SPACED: '    single quotes    ',
        SPACED_KEY: 'parsed',
        SPACE_BEFORE_DOUBLE_QUOTES: 'space before double quotes',
        TRIM_SPACE_FROM_UNQUOTED: 'some spaced out string',
      });
    }

    assert.deepStrictEqual(parseEnv(''), {});
    assert.deepStrictEqual(parseEnv('FOO=bar\nFOO=baz\n'), { FOO: 'baz' });

    // Test for invalid input.
    assert.throws(
      () => {
        for (const value of [null, undefined, {}, []]) {
          parseEnv(value);
        }
      },
      {
        code: 'ERR_INVALID_ARG_TYPE',
      }
    );
  },
};

// Ported from Node.js test/parallel/test-uv-errno.js and test-uv-errmap.js.
export const testGetSystemError = {
  test() {
    const { getSystemErrorMap, getSystemErrorName, getSystemErrorMessage } =
      util;

    const errMap = getSystemErrorMap();
    assert.ok(errMap instanceof Map);
    assert.notStrictEqual(getSystemErrorMap(), errMap);
    assert.strictEqual(errMap.size, 85);
    for (const [errno, [name, message]] of errMap) {
      assert.strictEqual(getSystemErrorName(errno), name);
      assert.strictEqual(getSystemErrorMessage(errno), message);
      assert.notStrictEqual(message, `Unknown system error ${errno}`);
    }

    // The Linux values, which is what Node.js reports on Linux.
    assert.deepStrictEqual(errMap.get(-2), [
      'ENOENT',
      'no such file or directory',
    ]);
    assert.deepStrictEqual(errMap.get(-111), [
      'ECONNREFUSED',
      'connection refused',
    ]);
    assert.deepStrictEqual(errMap.get(-3008), [
      'EAI_NONAME',
      'unknown node or service',
    ]);
    assert.deepStrictEqual(errMap.get(-4095), ['EOF', 'end of file']);
    assert.strictEqual(getSystemErrorName(-13), 'EACCES');
    assert.strictEqual(getSystemErrorMessage(-13), 'permission denied');

    // Mutating a returned map does not affect later calls.
    errMap.delete(-2);
    assert.strictEqual(getSystemErrorName(-2), 'ENOENT');
    assert.ok(getSystemErrorMap().has(-2));

    assert.strictEqual(
      getSystemErrorName(-111111),
      'Unknown system error -111111'
    );
    assert.strictEqual(
      getSystemErrorMessage(-111111),
      'Unknown system error -111111'
    );

    for (const fn of [getSystemErrorName, getSystemErrorMessage]) {
      for (const err of ['test', {}, []]) {
        assert.throws(() => fn(err), {
          code: 'ERR_INVALID_ARG_TYPE',
          name: 'TypeError',
          message:
            'The "err" argument must be of type number.' +
            invalidArgTypeHelper(err),
        });
      }
      for (const err of [0, 1, Infinity, -Infinity, NaN, -1.5]) {
        assert.throws(() => fn(err), {
          code: 'ERR_OUT_OF_RANGE',
          name: 'RangeError',
          message:
            'The value of "err" is out of range. ' +
            'It must be a negative integer. ' +
            `Received ${err}`,
        });
      }
    }
  },
};

export const testErrnoException = {
  async test() {
    const e = util._errnoException(-2, 'open', '/tmp/x');
    assert.ok(e instanceof Error);
    assert.strictEqual(e.constructor, Error);
    assert.strictEqual(e.name, 'Error');
    assert.strictEqual(e.message, 'open ENOENT /tmp/x');
    assert.deepStrictEqual(Object.keys(e), ['errno', 'code', 'syscall']);
    assert.strictEqual(e.errno, -2);
    assert.strictEqual(e.code, 'ENOENT');
    assert.strictEqual(e.syscall, 'open');

    // Linux libuv numbering, as Node reports on Linux.
    assert.strictEqual(
      util._errnoException(-111, 'connect').message,
      'connect ECONNREFUSED'
    );
    assert.strictEqual(
      util._errnoException(-2, 'read', '').message,
      'read ENOENT'
    );
    assert.strictEqual(
      util._errnoException(-9999, 'read').message,
      'read Unknown system error -9999'
    );

    const withNew = new util._errnoException(-13, 'mkdir');
    assert.strictEqual(withNew.message, 'mkdir EACCES');
    assert.strictEqual(withNew.constructor, Error);

    // The stack starts at the caller, not inside node:util.
    const stackLines = e.stack.split('\n');
    assert.strictEqual(stackLines[0], 'Error: open ENOENT /tmp/x');
    assert.match(stackLines[1], /^ {4}at Object\.test /);
  },
};

export const testExceptionWithHostPort = {
  async test() {
    const fn = util._exceptionWithHostPort;
    const e = fn(-111, 'connect', '127.0.0.1', 80, '10.0.0.1:5000');
    assert.ok(e instanceof Error);
    assert.strictEqual(e.constructor, Error);
    assert.strictEqual(
      e.message,
      'connect ECONNREFUSED 127.0.0.1:80 - Local (10.0.0.1:5000)'
    );
    assert.deepStrictEqual(Object.keys(e), [
      'errno',
      'code',
      'syscall',
      'address',
      'port',
    ]);
    assert.strictEqual(e.errno, -111);
    assert.strictEqual(e.code, 'ECONNREFUSED');
    assert.strictEqual(e.syscall, 'connect');
    assert.strictEqual(e.address, '127.0.0.1');
    assert.strictEqual(e.port, 80);
    assert.match(e.stack.split('\n')[1], /^ {4}at Object\.test /);

    const noPort = fn(-98, 'bind', '0.0.0.0', 0);
    assert.strictEqual(noPort.message, 'bind EADDRINUSE 0.0.0.0');
    assert.deepStrictEqual(Object.keys(noPort), [
      'errno',
      'code',
      'syscall',
      'address',
    ]);

    // A negative port is still stored, but not shown.
    const negPort = fn(-98, 'bind', '0.0.0.0', -1);
    assert.strictEqual(negPort.message, 'bind EADDRINUSE 0.0.0.0');
    assert.strictEqual(negPort.port, -1);

    const bare = fn(-111, 'connect');
    assert.strictEqual(bare.message, 'connect ECONNREFUSED');
    assert.ok(Object.hasOwn(bare, 'address'));
    assert.strictEqual(bare.address, undefined);
    assert.ok(!Object.hasOwn(bare, 'port'));

    assert.strictEqual(
      fn(-111, 'connect', undefined, undefined, '10.0.0.1:5000').message,
      'connect ECONNREFUSED - Local (10.0.0.1:5000)'
    );
    assert.strictEqual(
      new fn(-111, 'connect', 'example.com', 443).message,
      'connect ECONNREFUSED example.com:443'
    );
  },
};

export const testErrnoExceptionInvalidErr = {
  async test() {
    for (const fn of [util._errnoException, util._exceptionWithHostPort]) {
      for (const err of ['-2', null, undefined, {}]) {
        assert.throws(() => fn(err, 'open'), {
          code: 'ERR_INVALID_ARG_TYPE',
          name: 'TypeError',
        });
      }
      for (const err of [0, 1, NaN, -1.5, -Infinity]) {
        assert.throws(() => fn(err, 'open'), {
          code: 'ERR_OUT_OF_RANGE',
          name: 'RangeError',
        });
      }
    }
  },
};

export const testEndOfLife = {
  async test() {
    assert.strictEqual(typeof util.isArray, 'function');
    assert.strictEqual(typeof util.isBoolean, 'function');
    assert.strictEqual(typeof util.isBuffer, 'function');
    assert.strictEqual(typeof util.isDate, 'function');
    assert.strictEqual(typeof util.isError, 'function');
    assert.strictEqual(typeof util.isFunction, 'function');
    assert.strictEqual(typeof util.isNull, 'function');
    assert.strictEqual(typeof util.isNullOrUndefined, 'function');
    assert.strictEqual(typeof util.isNumber, 'function');
    assert.strictEqual(typeof util.isObject, 'function');
    assert.strictEqual(typeof util.isPrimitive, 'function');
    assert.strictEqual(typeof util.isRegExp, 'function');
    assert.strictEqual(typeof util.isString, 'function');
    assert.strictEqual(typeof util.isSymbol, 'function');
    assert.strictEqual(typeof util.isUndefined, 'function');

    assert.strictEqual(util.isBuffer(true), false);
  },
};

// Ported from test/parallel/test-util-convert-signal-to-exit-code.mjs
export const convertProcessSignalToExitCode = {
  async test() {
    assert.strictEqual(
      namedConvertProcessSignalToExitCode,
      util.convertProcessSignalToExitCode
    );
    assert.strictEqual(util.convertProcessSignalToExitCode('SIGTERM'), 143);
    assert.strictEqual(util.convertProcessSignalToExitCode('SIGKILL'), 137);
    assert.strictEqual(util.convertProcessSignalToExitCode('SIGINT'), 130);
    assert.strictEqual(util.convertProcessSignalToExitCode('SIGHUP'), 129);
    assert.strictEqual(util.convertProcessSignalToExitCode('SIGABRT'), 134);

    for (const value of [
      'INVALID',
      '',
      'SIG',
      undefined,
      null,
      123,
      true,
      false,
      {},
      [],
      Symbol('test'),
      () => {},
    ]) {
      assert.throws(() => util.convertProcessSignalToExitCode(value), {
        code: 'ERR_INVALID_ARG_VALUE',
        name: 'TypeError',
      });
    }
  },
};

export const setTraceSigInt = {
  async test() {
    assert.strictEqual(namedSetTraceSigInt, util.setTraceSigInt);
    assert.strictEqual(util.setTraceSigInt(true), undefined);
  },
};

// Ported from Node.js test/parallel/test-diff.js
export const testDiff = {
  test() {
    assert.strictEqual(util.diff, diff);

    assert.throws(() => diff({}, 'foo'), {
      code: 'ERR_INVALID_ARG_TYPE',
      message:
        'The "actual" argument must be of type string. Received an instance of Object',
    });
    assert.throws(() => diff('foo', {}), {
      code: 'ERR_INVALID_ARG_TYPE',
      message:
        'The "expected" argument must be of type string. Received an instance of Object',
    });
    assert.throws(() => diff(['1', { b: 2 }], ['1', '2']), {
      code: 'ERR_INVALID_ARG_TYPE',
      message:
        'The "actual[1]" argument must be of type string. Received an instance of Object',
    });

    assert.deepStrictEqual(diff('foo', 'foo'), []);

    assert.deepStrictEqual(diff('12345678', '12!!5!7!'), [
      [0, '1'],
      [0, '2'],
      [1, '3'],
      [1, '4'],
      [-1, '!'],
      [-1, '!'],
      [0, '5'],
      [1, '6'],
      [-1, '!'],
      [0, '7'],
      [1, '8'],
      [-1, '!'],
    ]);

    assert.deepStrictEqual(diff(['1', '2', '3'], ['1', '3', '4']), [
      [0, '1'],
      [1, '2'],
      [0, '3'],
      [-1, '4'],
    ]);

    assert.deepStrictEqual(diff('', 'ab'), [
      [-1, 'a'],
      [-1, 'b'],
    ]);
    assert.deepStrictEqual(diff(['a', 'b'], []), [
      [1, 'a'],
      [1, 'b'],
    ]);
  },
};

export const toUSVString = {
  test() {
    assert.strictEqual(util.toUSVString('a\ud800b'), 'a�b');
    assert.strictEqual(util.toUSVString('\udc00\ud800'), '��');
    assert.strictEqual(util.toUSVString(1), '1');
    assert.strictEqual(util.toUSVString(1n), '1');
    assert.strictEqual(util.toUSVString(true), 'true');
    assert.strictEqual(util.toUSVString(null), 'null');
    assert.strictEqual(util.toUSVString(undefined), 'undefined');
    assert.strictEqual(
      util.toUSVString({
        toString() {
          return 'x\ud800';
        },
      }),
      'x�'
    );
    assert.throws(() => util.toUSVString(Symbol('s')), {
      name: 'TypeError',
      message: 'Cannot convert a Symbol value to a string',
    });
  },
};

// Ref: https://github.com/nodejs/node/blob/main/test/parallel/test-util-primordial-monkeypatching.js
export const inspectWithPatchedObjectStatics = {
  test() {
    for (const name of [
      'keys',
      'getOwnPropertyNames',
      'getOwnPropertySymbols',
      'getOwnPropertyDescriptor',
      'getPrototypeOf',
      'is',
    ]) {
      const withHidden = Object.defineProperty({ a: 1 }, 'h', { value: 2 });
      const original = Object[name];
      Object[name] = () => {
        throw new Error('fhqwhgads');
      };
      let empty, nested, hidden;
      try {
        empty = util.inspect({});
        nested = util.inspect({ a: -0, b: [1], c: new Map([[1, 2]]) });
        hidden = util.inspect(withHidden, { showHidden: true });
      } finally {
        Object[name] = original;
      }
      assert.strictEqual(empty, '{}', name);
      assert.strictEqual(hidden, '{ a: 1, [h]: 2 }', name);
      assert.strictEqual(
        nested,
        '{ a: -0, b: [ 1 ], c: Map(1) { 1 => 2 } }',
        name
      );
    }
  },
};

// Ref: https://github.com/nodejs/node/blob/main/test/parallel/test-util-inspect.js
export const inspectPrivateFieldToStringTag = {
  test() {
    class PrivateTag {
      #tag = 'Private';
      get [Symbol.toStringTag]() {
        return this.#tag;
      }
    }
    assert.strictEqual(
      util.inspect(new PrivateTag()),
      'PrivateTag [Private] {}'
    );
    assert.strictEqual(util.inspect(PrivateTag.prototype), '{}');
  },
};

// Ref: https://github.com/nodejs/node/blob/main/test/parallel/test-util-inspect.js
export const inspectGetterReturningFunction = {
  test() {
    const obj = {
      get foo() {
        return function bar() {};
      },
    };
    assert.strictEqual(
      util.inspect(obj, { getters: true }),
      '{ foo: [Getter] [Function: bar] }'
    );

    const withSetter = {
      get foo() {
        return class Baz {};
      },
      set foo(_) {},
    };
    assert.strictEqual(
      util.inspect(withSetter, { getters: true }),
      '{ foo: [Getter/Setter] [class Baz] }'
    );
  },
};
