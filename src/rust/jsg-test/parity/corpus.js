// The values the parity suite (tests/parity.rs) gives every conversion it checks. Each entry
// builds its value from a kit: `x`, a new instance of the resource type the subject expects (or
// of some resource type, for a subject that expects none), `other`, which makes an instance of an
// unrelated resource type, and `log`, which records a call of user code in the outcome, so that
// the suite compares what user code a conversion runs, and in what order. An entry that returns
// `MISSING` passes no value: no argument, or an undefined receiver.
//
// Add a value here when C++ JSG and Rust JSG might treat it differently. Every golden file then
// needs a line for it, which the suite's failure message gives.
(() => {
  const MISSING = Symbol('missing');
  return {
    MISSING,
    values: {
      // Primitives.
      instance: ({ x }) => x,
      missing: () => MISSING,
      undefined: () => undefined,
      null: () => null,
      true: () => true,
      false: () => false,
      number: () => 1,
      'number 0': () => 0,
      'number -0': () => -0,
      'number 1.5': () => 1.5,
      NaN: () => NaN,
      Infinity: () => Infinity,
      'number 2 ** 53': () => 2 ** 53,
      string: () => 'x',
      'empty string': () => '',
      'numeric string': () => '12',
      'string "true"': () => 'true',
      symbol: () => Symbol('x'),
      bigint: () => 1n,

      // Strings that are not valid UTF-16, or that UTF-8 encodes in several bytes.
      'lone high surrogate': () => '\uD800',
      'lone low surrogate inside text': () => 'a\uDC00b',
      'surrogate pair': () => '\uD83D\uDE00',
      'string with NUL': () => 'a\0b',
      'non-ASCII string': () => 'za\u017C\u00F3\u0142\u0107',
      'String object with a lone surrogate': () => new String('\uD800'),

      // Objects that convert to primitives.
      'plain object': () => ({}),
      'object with logging valueOf and toString': ({ log }) => ({
        valueOf() {
          log('valueOf');
          return 2;
        },
        toString() {
          log('toString');
          return 'from toString';
        },
      }),
      'object whose toString throws': ({ log }) => ({
        toString() {
          log('toString');
          throw new Error('toString threw');
        },
      }),
      'object with Symbol.toPrimitive': ({ log }) => ({
        [Symbol.toPrimitive](hint) {
          log(`toPrimitive ${hint}`);
          return hint === 'number' ? 3 : 'primitive';
        },
      }),
      'Number object': () => new Number(3),
      'String object': () => new String('boxed'),
      'Boolean object false': () => new Boolean(false),
      // A Date converts to a primitive with the string hint by default. Its own toString() gives
      // the ISO form, since Date.prototype.toString() depends on the timezone.
      'Date 0': () =>
        Object.assign(new Date(0), {
          toString() {
            return this.toISOString();
          },
        }),
      function: () => function () {},

      // Objects with a field a struct reads.
      'object with name': () => ({ name: 'n' }),
      'object with logging name getter': ({ log }) => ({
        get name() {
          log('get name');
          return 'n';
        },
      }),
      'object whose name getter throws': () => ({
        get name() {
          throw new Error('name threw');
        },
      }),
      'object inheriting name': () => Object.create({ name: 'inherited' }),
      'object with name undefined': () => ({ name: undefined }),
      'object with name 5': () => ({ name: 5 }),
      'object with a lone surrogate name': () => ({ name: '\uD800' }),

      // Objects with the fields a struct with renamed fields reads, and getters that log which
      // names are read, and in what order.
      'object with type, class and two_words': () => ({
        type: 't',
        class: 'c',
        two_words: 'w',
      }),
      'object with lone surrogates in type, class and two_words': () => ({
        type: '\uD800',
        class: 'a\uDC00b',
        two_words: '\uDFFF',
      }),
      'object logging reads of every spelling of the fields': ({ log }) => {
        const object = {};
        for (const name of [
          'type',
          'r#type',
          'class',
          '$class',
          'two_words',
          'twoWords',
        ]) {
          Object.defineProperty(object, name, {
            get() {
              log(`get ${name}`);
              return name;
            },
          });
        }
        return object;
      },

      // Functions, which return `this` to show the receiver a conversion calls them with.
      'strict function returning this': () =>
        function () {
          'use strict';
          return this;
        },
      'arrow function returning 1': () => () => 1,
      'function that throws': () => () => {
        throw new Error('callback threw');
      },
      class: () => class {},
      'bound strict function returning this': () =>
        function () {
          'use strict';
          return this;
        }.bind('bound'),
      'Proxy of a strict function returning this': () =>
        new Proxy(function () {
          'use strict';
          return this;
        }, {}),
      'async function': () => async () => 1,

      // Arrays, iterables and array-likes.
      array: () => [],
      'array of strings': () => ['a', 'b'],
      'array of numbers': () => [1, 2],
      'array with a lone surrogate': () => ['\uD800', 'a\uDC00b'],
      'array with a hole': () => [, 'a'],
      'array with a symbol': () => [Symbol('x')],
      'array with a logging element getter': ({ log }) => {
        const array = ['a', 'b'];
        Object.defineProperty(array, 0, {
          get() {
            log('get 0');
            return 'a';
          },
        });
        return array;
      },
      'array with a logging Symbol.iterator': ({ log }) => {
        const array = ['a'];
        array[Symbol.iterator] = function* () {
          log('Symbol.iterator');
          yield 'from iterator';
        };
        return array;
      },
      'array subclass instance': () => {
        class Sub extends Array {}
        return Sub.from(['a']);
      },
      'frozen array': () => Object.freeze(['a']),
      'Proxy of an array': () => new Proxy(['a'], {}),
      'array-like object': () => ({ length: 1, 0: 'a' }),
      Set: () => new Set(['a']),
      'generator object': () =>
        (function* () {
          yield 'a';
        })(),

      // Buffers.
      ArrayBuffer: () => new Uint8Array([1, 2]).buffer,
      Uint8Array: () => new Uint8Array([1, 2]),
      'Uint8Array over part of a buffer': () =>
        new Uint8Array(new Uint8Array([1, 2, 3, 4]).buffer, 1, 2),
      Int16Array: () => new Int16Array([1, 2]),
      DataView: () => new DataView(new ArrayBuffer(2)),
      SharedArrayBuffer: () => new SharedArrayBuffer(2),
      'detached ArrayBuffer': () => {
        const buffer = new ArrayBuffer(2);
        buffer.transfer();
        return buffer;
      },

      // Resources, and objects that inherit from one, as SDKs that wrap `ctx` make them.
      'other resource': ({ other }) => other(),
      'Object.create(instance)': ({ x }) => Object.create(x),
      'Object.create(Object.create(instance))': ({ x }) =>
        Object.create(Object.create(x)),
      'object whose prototype is set to the instance': ({ x }) =>
        Object.setPrototypeOf({ a: 1 }, x),
      'new F() where F.prototype is the instance': ({ x }) => {
        function F() {}
        F.prototype = x;
        return new F();
      },
      'Object.create(other resource)': ({ other }) => Object.create(other()),
      // The prototype holds the methods but is not an instance.
      'the prototype': ({ x }) => Object.getPrototypeOf(x),
      'Object.create(the prototype)': ({ x }) =>
        Object.create(Object.getPrototypeOf(x)),
      // Instances whose prototype chain changed: unwrapping finds the wrapper itself.
      'instance with a plain object as prototype': ({ x }) =>
        Object.setPrototypeOf(x, {}),
      'instance with a null prototype': ({ x }) =>
        Object.setPrototypeOf(x, null),
      'frozen instance': ({ x }) => Object.freeze(x),
      // Proxies are not wrappers, and neither unwrapping nor the prototype walk runs their traps.
      'Proxy of the instance': ({ x }) => new Proxy(x, {}),
      'Object.create(Proxy of the instance)': ({ x }) =>
        Object.create(new Proxy(x, {})),
      'Proxy whose getPrototypeOf trap returns the instance': ({ x, log }) =>
        new Proxy(
          {},
          {
            getPrototypeOf: () => {
              log('getPrototypeOf');
              return x;
            },
          }
        ),
      'revoked Proxy of the instance': ({ x }) => {
        const { proxy, revoke } = Proxy.revocable(x, {});
        revoke();
        return proxy;
      },
    },
  };
})();
