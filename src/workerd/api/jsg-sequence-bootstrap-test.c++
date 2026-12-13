// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// The bootstrap's emulation of C++ JSG's jsg::Sequence conversion
// (src/per_isolate/jsg-sequence.ts): which values are sequences, when user code runs, what each
// conversion gives, and what each failure throws, both on its own and side by side with C++
// methods that take a jsg::Sequence: the Headers constructor and WorkerQueue's sendBatch().

#include <workerd/api/per-isolate-bootstrap.h>
#include <workerd/api/queue.h>
#include <workerd/jsg/script.h>
#include <workerd/tests/test-fixture.h>

#include <kj/test.h>

namespace workerd::api {
namespace {

// Logging iterables and a comparison, which each test's script reaches as `h`.
constexpr auto kHarness = R"js(
  const describe = (value) => {
    if (value instanceof Error) return ` ${value.message}`;
    return ` ${String(value)}`;
  };
  // An iterable whose @@iterator, iterator methods and their calls log. Each of `next`, `throw`
  // and `return` is the value of that property: a function of (log, args) whose result the
  // method returns, or any other value as is.
  const iterable = (log, { next, throw: throwMethod, return: returnMethod }) => {
    const iterator = {};
    const method = (name, value) => {
      if (typeof value !== 'function') return value;
      return function (...args) {
        const arg = args.length > 0 ? describe(args[0]) : '';
        log.push(`${name}(${args.length}${arg}) this=${this === iterator}`);
        return value(log, args);
      };
    };
    const methods = {
      next: method('next', next),
      throw: method('throw', throwMethod),
      return: method('return', returnMethod),
    };
    for (const name of ['next', 'throw', 'return']) {
      Object.defineProperty(iterator, name, {
        get() {
          log.push(`get ${name}`);
          return methods[name];
        },
      });
    }
    const object = {
      get [Symbol.iterator]() {
        log.push('get @@iterator');
        return function (...args) {
          log.push(`@@iterator(${args.length}) this=${this === object}`);
          return iterator;
        };
      },
    };
    return object;
  };
  // A step whose fields log their reads.
  const step = (log, done, value) => ({
    get done() {
      log.push('get done');
      return done;
    },
    get value() {
      log.push('get value');
      return value;
    },
  });
  // A next() that returns `list` in turn, calling any that is a function, and then a done step.
  const steps = (...list) => {
    let i = 0;
    return (log) => {
      const s = i < list.length ? list[i++] : { done: true };
      return typeof s === 'function' ? s(log) : s;
    };
  };
  const boom = (message) => () => {
    throw new Error(message);
  };
  const rethrow = (log, args) => {
    throw args[0];
  };
  // What `run` gave: its result, or the name and message of what it threw.
  const outcome = (run) => {
    try {
      return { result: run() };
    } catch (e) {
      return { threw: e instanceof Error ? `${e.name}: ${e.message}` : String(e) };
    }
  };
  // A failure for each case whose `actual` differs from its `expected`.
  const compare = (name, actual, expected) => {
    const a = JSON.stringify(actual);
    const e = JSON.stringify(expected);
    return a === e ? [] : [`${name}:\n  actual   ${a}\n  expected ${e}`];
  };
  return { iterable, step, steps, boom, rethrow, outcome, compare };
)js"_kj;

// What a test's script reaches as `cpp`: undefined, or an object of C++ JSG values.
using MakeCppValues = kj::Function<jsg::JsValue(jsg::Lock& js)>;

// Runs `body` as the body of a function of `seq`, the module's exports, `h`, the harness, and
// `cpp`, what `makeCppValues` makes. The body returns a list of failures, which the test reports.
void expectNoFailures(kj::StringPtr body, MakeCppValues makeCppValues) {
  TestFixture fixture;
  fixture.runInIoContext([&](const TestFixture::Environment& env) {
    auto& js = env.js;
    auto harness = KJ_ASSERT_NONNULL(
        jsg::NonModuleScript::compile(js, kj::str("(() => {", kHarness, "})()"), "harness.js"_kj)
            .runAndReturn(js)
            .tryCast<jsg::JsObject>());
    auto fn = KJ_ASSERT_NONNULL(
        jsg::NonModuleScript::compile(js, kj::str("((seq, h, cpp) => {", body, "})"), "test.js"_kj)
            .runAndReturn(js)
            .tryCast<jsg::JsFunction>());
    auto failures = fn.call(js, js.undefined(), requireBootstrapExport(js, "jsg-sequence"_kj),
        jsg::JsValue(harness), makeCppValues(js));
    auto array = KJ_ASSERT_NONNULL(failures.tryCast<jsg::JsArray>());
    for (auto i: kj::zeroTo(array.size())) {
      KJ_FAIL_EXPECT(array.get(js, i).toString(js));
    }
  });
}

void expectNoFailures(kj::StringPtr body) {
  expectNoFailures(body, [](jsg::Lock& js) { return js.undefined(); });
}

KJ_TEST("tryConvertSequence() converts as C++ JSG converts a jsg::Sequence") {
  expectNoFailures(R"js(
    const { kNotOfType, tryConvertSequence } = seq;
    const { iterable, step, steps, boom, rethrow, outcome, compare } = h;
    const NOT_NEXT = "TypeError: Callback returned incorrect type; expected 'GeneratorNext'";
    const NOT_ITEM = "TypeError: Incorrect type: the provided value is not of type 'Item'.";
    const NULL_ITEM = 'TypeError: an Item cannot be null or undefined';
    const RETURN_NOT_CALLABLE = "TypeError: Property 'return' is not a function";
    const START = ['get @@iterator', '@@iterator(0) this=true', 'get next', 'get throw',
                   'get return'];

    // An element converter as a C++ struct's TypeWrapper unwraps one: an object is an item, whose
    // `name` it reads; null and undefined throw; any other value is not of its type.
    const converter = (log) => (value) => {
      if (value === null || value === undefined) {
        throw new TypeError('an Item cannot be null or undefined');
      }
      if ((typeof value !== 'object' && typeof value !== 'function')) return kNotOfType;
      const name = value.name;
      log.push(`item ${name}`);
      return `item:${name}`;
    };
    const item = (name) => ({ name });
    const run = (input, log) => {
      const r = tryConvertSequence(input, converter(log), 'Item');
      return r === kNotOfType ? 'not a sequence' : r;
    };

    const CASES = {
      array: {
        input: () => [item('a'), item('b')],
        outcome: { result: ['item:a', 'item:b'] },
        log: ['item a', 'item b'],
      },
      set: {
        input: () => new Set([item('a')]),
        outcome: { result: ['item:a'] },
        log: ['item a'],
      },
      generator: {
        input: (log) => (function* () {
          log.push('start');
          yield item('a');
          log.push('end');
        })(),
        outcome: { result: ['item:a'] },
        log: ['start', 'item a', 'end'],
      },
      customIterable: {
        input: (log) => iterable(log, {
          next: steps(
            (log) => step(log, false, item('a')),
            (log) => step(log, true, undefined)),
          throw: () => ({ done: true }),
          return: () => ({ done: true }),
        }),
        outcome: { result: ['item:a'] },
        log: [...START, 'next(0) this=true', 'get done', 'get value', 'item a',
              'next(0) this=true', 'get done', 'get value'],
      },
      callableIterable: {
        input: () => {
          const f = () => {};
          f[Symbol.iterator] = function* () { yield item('f'); };
          return f;
        },
        outcome: { result: ['item:f'] },
        log: ['item f'],
      },
      nonIterableObject: { input: () => ({}), outcome: { result: 'not a sequence' }, log: [] },
      string: { input: () => 'ab', outcome: { result: 'not a sequence' }, log: [] },
      // A string object is iterable, and its characters are not items.
      stringObject: { input: () => new String('ab'), outcome: { threw: NOT_ITEM }, log: [] },
      null: { input: () => null, outcome: { result: 'not a sequence' }, log: [] },
      undefined: { input: () => undefined, outcome: { result: 'not a sequence' }, log: [] },
      number: { input: () => 1, outcome: { result: 'not a sequence' }, log: [] },
      iteratorNotFunction: {
        input: () => ({ [Symbol.iterator]: 1 }),
        outcome: { result: 'not a sequence' },
        log: [],
      },
      iteratorReturnsPrimitive: {
        input: (log) => ({ [Symbol.iterator]() { log.push('@@iterator'); return 1; } }),
        outcome: { result: 'not a sequence' },
        log: ['@@iterator'],
      },
      iteratorGetterThrows: {
        input: () => ({ get [Symbol.iterator]() { throw new Error('getter'); } }),
        outcome: { threw: 'Error: getter' },
        log: [],
      },
      empty: { input: () => [], outcome: { result: [] }, log: [] },
      // The iterator throws after one item, and has no `throw`: the error ends the iteration,
      // and `return` is not called.
      throwsMidway: {
        input: (log) => iterable(log, {
          next: steps({ done: false, value: item('a') }, boom('boom')),
          return: () => ({ done: true }),
        }),
        outcome: { threw: 'Error: boom' },
        log: [...START, 'next(0) this=true', 'item a', 'next(0) this=true'],
      },
      // The same, with a `throw` that throws what it is given.
      throwsMidwayRethrown: {
        input: (log) => iterable(log, {
          next: steps({ done: false, value: item('a') }, boom('boom')),
          throw: rethrow,
          return: () => ({ done: true }),
        }),
        outcome: { threw: 'Error: boom' },
        log: [...START, 'next(0) this=true', 'item a', 'next(0) this=true',
              'throw(1 boom) this=true'],
      },
      // A `throw` that answers with an item, which is kept, and iteration goes on.
      throwsMidwayRecovered: {
        input: (log) => iterable(log, {
          next: steps({ done: false, value: item('a') }, boom('boom'),
                      { done: false, value: item('c') }),
          throw: () => ({ done: false, value: item('b') }),
        }),
        outcome: { result: ['item:a', 'item:b', 'item:c'] },
        log: [...START, 'next(0) this=true', 'item a', 'next(0) this=true',
              'throw(1 boom) this=true', 'item b', 'next(0) this=true', 'item c',
              'next(0) this=true'],
      },
      // A `throw` that throws something else, which replaces the error.
      throwThrows: {
        input: (log) => iterable(log, { next: steps(boom('boom')), throw: boom('from throw') }),
        outcome: { threw: 'Error: from throw' },
        log: [...START, 'next(0) this=true', 'throw(1 boom) this=true'],
      },
      nextReturnsPrimitive: {
        input: (log) => iterable(log, { next: () => 1, throw: rethrow }),
        outcome: { threw: NOT_NEXT },
        log: [...START, 'next(0) this=true', `throw(1 ${NOT_NEXT.slice(11)}) this=true`],
      },
      // A done step's value is an element too...
      doneWithItem: {
        input: (log) => iterable(log, {
          next: steps({ done: false, value: item('a') }, { done: true, value: item('b') }),
          return: () => ({ done: true }),
        }),
        outcome: { result: ['item:a', 'item:b'] },
        log: [...START, 'next(0) this=true', 'item a', 'next(0) this=true', 'item b'],
      },
      // ...but one that is not of the element type is dropped...
      doneWithPrimitive: {
        input: (log) => iterable(log, {
          next: steps({ done: false, value: item('a') }, { done: 1, value: 2 }),
        }),
        outcome: { result: ['item:a'] },
        log: [...START, 'next(0) this=true', 'item a', 'next(0) this=true'],
      },
      // ...and one the converter throws for throws.
      doneWithNull: {
        input: (log) => iterable(log, {
          next: steps({ done: false, value: item('a') }, { done: true, value: null }),
        }),
        outcome: { threw: NULL_ITEM },
        log: [...START, 'next(0) this=true', 'item a', 'next(0) this=true'],
      },
      notDoneWithPrimitive: {
        input: (log) => iterable(log, { next: steps({ done: 0, value: 'a' }) }),
        outcome: { threw: NOT_ITEM },
        log: [...START, 'next(0) this=true'],
      },
      notDoneWithUndefined: {
        input: (log) => iterable(log, { next: steps({ done: false }) }),
        outcome: { threw: NULL_ITEM },
        log: [...START, 'next(0) this=true'],
      },
      // An element that fails to convert goes to `throw` as well.
      elementThrows: {
        input: (log) => iterable(log, {
          next: steps({ done: false, value: { get name() { throw new Error('name'); } } }),
          throw: rethrow,
        }),
        outcome: { threw: 'Error: name' },
        log: [...START, 'next(0) this=true', 'throw(1 name) this=true'],
      },
      // With no `next`, the iteration ends at once, calling `return`.
      noNext: {
        input: (log) => iterable(log, { next: 1, return: () => ({ done: true }) }),
        outcome: { result: [] },
        log: [...START, 'return(1 undefined) this=true'],
      },
      // What `return` answers is dropped, though it is converted.
      returnValueDropped: {
        input: (log) => iterable(log, {
          next: 1,
          return: () => ({ done: false, value: item('r') }),
        }),
        outcome: { result: [] },
        log: [...START, 'return(1 undefined) this=true', 'item r'],
      },
      returnNotCallable: {
        input: (log) => iterable(log, { next: 1, return: 1 }),
        outcome: { threw: RETURN_NOT_CALLABLE },
        log: START,
      },
      // A `return` that is not callable throws only when it would be called.
      returnNotCallableUnused: {
        input: (log) => iterable(log, {
          next: steps({ done: false, value: item('a') }),
          return: 1,
        }),
        outcome: { result: ['item:a'] },
        log: [...START, 'next(0) this=true', 'item a', 'next(0) this=true'],
      },
      returnThrows: {
        input: (log) => iterable(log, { next: 1, return: boom('from return') }),
        outcome: { threw: 'Error: from return' },
        log: [...START, 'return(1 undefined) this=true'],
      },
      // An error from `return` goes to `throw`, which can swallow it.
      returnThrowsSwallowed: {
        input: (log) => iterable(log, {
          next: 1,
          throw: () => ({ done: true }),
          return: boom('from return'),
        }),
        outcome: { result: [] },
        log: [...START, 'return(1 undefined) this=true', 'throw(1 from return) this=true'],
      },
    };

    const failures = [];
    for (const [name, c] of Object.entries(CASES)) {
      const log = [];
      const input = c.input(log);
      const actual = { outcome: outcome(() => run(input, log)), log };
      failures.push(...compare(name, actual, { outcome: c.outcome, log: c.log }));
    }
    return failures;
  )js"_kj);
}

KJ_TEST("tryConvertSequence() iterates an array with its @@iterator and sets no index") {
  expectNoFailures(R"js(
    const { kNotOfType, tryConvertSequence } = seq;
    const saved = Object.getOwnPropertyDescriptor(Array.prototype, Symbol.iterator);
    let iterated = 0;
    let setterHits = 0;
    let result;
    Array.prototype[Symbol.iterator] = function* () {
      iterated++;
      yield 'patched';
    };
    Object.defineProperty(Array.prototype, '0', {
      configurable: true,
      get() { return undefined; },
      set(v) {
        setterHits++;
        Object.defineProperty(this, '0',
            { value: v, writable: true, enumerable: true, configurable: true });
      },
    });
    try {
      result = tryConvertSequence(['a'], (v) => v, 'string');
    } finally {
      delete Array.prototype['0'];
      Object.defineProperty(Array.prototype, Symbol.iterator, saved);
    }
    return h.compare('patched',
        { iterated, setterHits, result, own: Object.getOwnPropertyNames(result) },
        { iterated: 1, setterHits: 0, result: ['patched'], own: ['0', 'length'] });
  )js"_kj);
}

KJ_TEST("tryConvertSequence() runs the same user code as the Headers constructor") {
  // new Headers(init) converts an iterable `init` as a jsg::Sequence<jsg::Sequence<kj::String>>.
  // For each input, the module converts it as the same type, and both must run the same user
  // code in the same order, and throw the same error, or give the same headers.
  expectNoFailures(R"js(
    const { kNotOfType, tryConvertSequence } = seq;
    const { iterable, step, steps, boom, rethrow, outcome, compare } = h;

    // A kj::String, as C++ JSG converts one: any value, with ToString, which runs an object's
    // toString and throws for a Symbol, as a template literal does.
    const string = (value) => `${value}`;
    const pair = (value) => tryConvertSequence(value, string, 'string');
    // The headers' entries, in the order Headers keeps them, which sorts and merges names, so
    // that the module's pairs compare with the constructor's in any order.
    const entriesOf = (headers) => {
      const entries = [];
      headers.forEach((value, name) => entries.push(`${name}:${value}`));
      return entries;
    };
    const viaModule = (input) => {
      const pairs = tryConvertSequence(input, pair, 'Sequence');
      if (pairs === kNotOfType) return 'not a sequence';
      const headers = new Headers();
      for (let i = 0; i < pairs.length; i++) {
        if (pairs[i].length !== 2) throw new TypeError('not a pair');
        headers.append(pairs[i][0], pairs[i][1]);
      }
      return entriesOf(headers);
    };
    const viaHeaders = (input) => entriesOf(new Headers(input));
    // A pair whose iteration logs.
    const loggingPair = (log, name, value) => ({
      *[Symbol.iterator]() {
        log.push(`pair ${name} start`);
        yield name;
        log.push(`pair ${name} value`);
        yield value;
        log.push(`pair ${name} end`);
      },
    });

    const INPUTS = {
      array: (log) => [loggingPair(log, 'a', '1'), loggingPair(log, 'b', '2')],
      set: (log) => new Set([loggingPair(log, 'a', '1')]),
      generator: (log) => (function* () {
        log.push('start');
        yield loggingPair(log, 'a', '1');
        log.push('end');
      })(),
      customIterable: (log) => iterable(log, {
        next: steps(
          (log) => step(log, false, loggingPair(log, 'a', '1')),
          (log) => step(log, true, undefined)),
        throw: () => ({ done: true }),
        return: () => ({ done: true }),
      }),
      throwsMidway: (log) => iterable(log, {
        next: steps({ done: false, value: ['a', '1'] }, boom('boom')),
        return: () => ({ done: true }),
      }),
      throwsMidwayRethrown: (log) => iterable(log, {
        next: steps({ done: false, value: ['a', '1'] }, boom('boom')),
        throw: rethrow,
        return: () => ({ done: true }),
      }),
      throwsMidwayRecovered: (log) => iterable(log, {
        next: steps({ done: false, value: ['a', '1'] }, boom('boom'),
                    { done: false, value: ['c', '3'] }),
        throw: () => ({ done: false, value: ['b', '2'] }),
      }),
      throwThrows: (log) => iterable(log, { next: steps(boom('boom')), throw: boom('from throw') }),
      nextReturnsPrimitive: (log) => iterable(log, { next: () => 1, throw: rethrow }),
      doneWithPair: (log) => iterable(log, {
        next: steps({ done: false, value: ['a', '1'] }, { done: true, value: ['b', '2'] }),
        return: () => ({ done: true }),
      }),
      doneWithPrimitive: (log) => iterable(log, {
        next: steps({ done: false, value: ['a', '1'] }, { done: 1, value: 2 }),
      }),
      noNext: (log) => iterable(log, { next: 1, return: () => ({ done: true }) }),
      returnValueDropped: (log) => iterable(log, {
        next: 1,
        return: () => ({ done: false, value: loggingPair(log, 'r', '0') }),
      }),
      returnNotCallable: (log) => iterable(log, { next: 1, return: 1 }),
      returnNotCallableUnused: (log) => iterable(log, {
        next: steps({ done: false, value: ['a', '1'] }),
        return: 1,
      }),
      returnThrows: (log) => iterable(log, { next: 1, return: boom('from return') }),
      returnThrowsSwallowed: (log) => iterable(log, {
        next: 1,
        throw: () => ({ done: true }),
        return: boom('from return'),
      }),
      innerThrows: (log) => iterable(log, {
        next: steps({
          done: false,
          value: { *[Symbol.iterator]() { log.push('inner'); throw new Error('inner'); } },
        }),
        throw: rethrow,
      }),
      // Pairs out of name order.
      unsorted: (log) => [loggingPair(log, 'b', '1'), loggingPair(log, 'a', '2')],
      // Values that ToString converts, running user code, or throws for.
      coerced: (log) => [['a', { toString() { log.push('toString'); return '1'; } }]],
      number: () => [['a', 1]],
      symbol: () => [['a', Symbol('s')]],
      // A string object is iterated; a primitive string is not a sequence.
      stringObjectPair: () => [new String('ab')],
      primitiveStringPair: (log) => iterable(log, {
        next: steps({ done: false, value: 'ab' }),
        throw: rethrow,
      }),
      notOfTypeElement: (log) => iterable(log, {
        next: steps({ done: false, value: 1 }),
        throw: rethrow,
      }),
      innerIteratorReturnsPrimitive: (log) => iterable(log, {
        next: steps({
          done: false,
          value: { [Symbol.iterator]() { log.push('inner @@iterator'); return 1; } },
        }),
        throw: rethrow,
      }),
      returnReturnsPrimitive: (log) => iterable(log, {
        next: 1,
        throw: rethrow,
        return: () => 1,
      }),
      throwReturnsPrimitive: (log) => iterable(log, {
        next: steps(boom('boom')),
        throw: () => 1,
      }),
      throwNotCallable: (log) => iterable(log, { next: steps(boom('boom')), throw: 1 }),
      methodGetterThrows: (log) => ({
        [Symbol.iterator]() {
          log.push('@@iterator');
          return {
            get next() {
              log.push('get next');
              throw new Error('get next');
            },
            get throw() {
              log.push('get throw');
              return rethrow;
            },
          };
        },
      }),
      doneGetterThrows: (log) => iterable(log, {
        next: () => ({ get done() { log.push('get done'); throw new Error('done'); } }),
        throw: rethrow,
      }),
      valueGetterThrows: (log) => iterable(log, {
        next: () => ({
          done: false,
          get value() { log.push('get value'); throw new Error('value'); },
        }),
        throw: rethrow,
      }),
    };

    const failures = [];
    for (const [name, makeInput] of Object.entries(INPUTS)) {
      const moduleLog = [];
      const viaModuleOutcome = outcome(() => viaModule(makeInput(moduleLog)));
      const headersLog = [];
      const viaHeadersOutcome = outcome(() => viaHeaders(makeInput(headersLog)));
      failures.push(...compare(name,
          { outcome: viaModuleOutcome, log: moduleLog },
          { outcome: viaHeadersOutcome, log: headersLog }));
    }
    return failures;
  )js"_kj);
}

KJ_TEST("tryConvertSequence() takes the values C++ WorkerQueue's sendBatch() takes") {
  // sendBatch() takes a bare jsg::Sequence<MessageSendRequest>, so a value that is not a
  // sequence fails its argument, which Headers would instead try as a record. The module's
  // caller throws the same error for kNotOfType. Each input fails before sendBatch() sends
  // anything: it is not a sequence, or an element is not a MessageSendRequest.
  expectNoFailures(R"js(
    const { kNotOfType, tryConvertSequence } = seq;
    const { iterable, steps, rethrow, outcome, compare } = h;
    const { queue } = cpp;

    const NOT_SEQUENCE = "Failed to execute 'sendBatch' on 'WorkerQueue': parameter 1 is not " +
        "of type 'Sequence'.";
    // MessageSendRequest is a C++ struct, which no primitive is. No input yields an object.
    const request = (value) => {
      if (value === null || value === undefined || typeof value === 'object' ||
          typeof value === 'function') {
        throw new Error('an input yielded an object or nullish value');
      }
      return kNotOfType;
    };
    const viaModule = (input) => {
      const batch = tryConvertSequence(input, request, 'MessageSendRequest');
      if (batch === kNotOfType) throw new TypeError(NOT_SEQUENCE);
      return 'converted';
    };
    const viaQueue = (input) => {
      queue.sendBatch(input);
      return 'converted';
    };

    const INPUTS = {
      string: () => 'ab',
      number: () => 1,
      null: () => null,
      undefined: () => undefined,
      nonIterableObject: () => ({}),
      iteratorNotFunction: () => ({ [Symbol.iterator]: 1 }),
      iteratorReturnsPrimitive: (log) => ({
        [Symbol.iterator]() { log.push('@@iterator'); return 1; },
      }),
      iteratorGetterThrows: (log) => ({
        get [Symbol.iterator]() { log.push('get @@iterator'); throw new Error('getter'); },
      }),
      stringObject: () => new String('ab'),
      primitiveElement: () => [1],
      notOfTypeElementRethrown: (log) => iterable(log, {
        next: steps({ done: false, value: 1 }),
        throw: rethrow,
      }),
    };

    const failures = [];
    for (const [name, makeInput] of Object.entries(INPUTS)) {
      const moduleLog = [];
      const viaModuleOutcome = outcome(() => viaModule(makeInput(moduleLog)));
      const queueLog = [];
      const viaQueueOutcome = outcome(() => viaQueue(makeInput(queueLog)));
      failures.push(...compare(name,
          { outcome: viaModuleOutcome, log: moduleLog },
          { outcome: viaQueueOutcome, log: queueLog }));
    }
    return failures;
  )js"_kj,
      [](jsg::Lock& js) {
    // The channel is never used: each input fails before sendBatch() sends.
    auto& handler = KJ_ASSERT_NONNULL(js.tryGetTypeHandler<jsg::Ref<WorkerQueue>>());
    auto values = js.obj();
    values.set(js, "queue"_kj, jsg::JsValue(handler.wrap(js, js.alloc<WorkerQueue>(1))));
    return jsg::JsValue(values);
  });
}

}  // namespace
}  // namespace workerd::api
