// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// sendBatch()'s messages, which C++ JSG converts as a jsg::Sequence: which
// values are sequences, when user code (@@iterator, the iterator's methods,
// getters of each step and message) runs, what is sent, and what each failure
// throws, or rejects with under capture_async_api_throws.
//
// The table pins what jsg::Generator and SequenceWrapper do, not Web IDL's
// iteration of a sequence, from which they deviate:
//   - when next() throws, or a message fails to convert, the iterator's
//     throw() is called with the error;
//   - the value of a step with done: true is converted and sent as a message;
//   - a value that throw() returns instead of throwing is sent, and the
//     iteration goes on;
//   - when next is not callable, return() is called, with undefined.
// A port keeps them until they are changed on purpose.

import { deepStrictEqual } from 'node:assert';
import { env } from 'cloudflare:workers';
import { reset, takeRequests } from 'backend';
import {
  NOT_MESSAGE,
  NOT_NEXT,
  RETURN_NOT_CALLABLE,
  notOfType,
  nullStruct,
} from 'jsg-messages';

// Whether a conversion error rejects rather than throws.
const capture = env.LEGACY_FLAGS !== true;

const NOT_SEQUENCE = notOfType('sendBatch', 1, 'Sequence');
const NULL_MESSAGE = nullStruct('MessageSendRequest');
// queue.c++'s own message.
const EMPTY = 'sendBatch() requires at least one message';

function msg(body) {
  return { body, contentType: 'text' };
}

// A message whose fields log their reads.
function loggingMsg(log, body) {
  return {
    get body() {
      log.push(`get body ${body}`);
      return body;
    },
    get contentType() {
      log.push(`get contentType ${body}`);
      return 'text';
    },
    get delaySeconds() {
      log.push(`get delaySeconds ${body}`);
      return undefined;
    },
  };
}

// A step whose fields log their reads.
function step(log, done, value) {
  return {
    get done() {
      log.push('get done');
      return done;
    },
    get value() {
      log.push('get value');
      return value;
    },
  };
}

// An iterable whose @@iterator, iterator methods and their calls log. Each
// of `next`, `throw` and `return` is the value of that property: a function
// of (log, args) whose result the method returns, or any other value as is.
function iterable(log, { next, throw: throwMethod, return: returnMethod }) {
  const iterator = {};
  const method = (name, value) => {
    if (typeof value !== 'function') return value;
    return function (...args) {
      const arg = args.length > 0 ? describeArg(args[0]) : '';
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
}

function describeArg(value) {
  if (value instanceof Error) return ` ${value.message}`;
  return ` ${String(value)}`;
}

// A next() that returns `steps` in turn, calling any that is a function, and
// then a done step.
function steps(...list) {
  let i = 0;
  return (log) => {
    const s = i < list.length ? list[i++] : { done: true };
    return typeof s === 'function' ? s(log) : s;
  };
}

function boom(message) {
  return () => {
    throw new Error(message);
  };
}

function describeError(e) {
  return { type: e.constructor.name, name: e.name, message: e.message };
}

// The batches sent since the last call, each an array of
// `${contentType}:${body}` strings.
function takeBatches() {
  return takeRequests().map(({ path, body }) => {
    if (path !== '/batch') throw new Error(`unexpected request to ${path}`);
    return body.map((m) => `${m.contentType}:${m.body}`);
  });
}

async function run(makeInput, options) {
  const log = [];
  const input = makeInput(log);
  const args = options === undefined ? [input] : [input, options(log)];
  let outcome;
  try {
    const promise = env.QUEUE.sendBatch(...args);
    try {
      await promise;
      outcome = 'resolved';
    } catch (e) {
      outcome = { rejected: describeError(e) };
    }
  } catch (e) {
    outcome = { threw: describeError(e) };
  }
  return { outcome, log, sent: takeBatches() };
}

// The outcome of a conversion error, which capture_async_api_throws makes a
// rejection. Every error here is an instance of the class it is named for.
function failed(name, message) {
  const e = { type: name, name, message };
  return capture ? { rejected: e } : { threw: e };
}

const typeError = (message) => failed('TypeError', message);
const error = (message) => failed('Error', message);

const CASES = {
  array: {
    input: () => [msg('a'), msg('b')],
    outcome: 'resolved',
    log: [],
    sent: [['text:a', 'text:b']],
  },
  set: {
    input: () => new Set([msg('a'), msg('b')]),
    outcome: 'resolved',
    log: [],
    sent: [['text:a', 'text:b']],
  },
  generator: {
    input: (log) =>
      (function* () {
        log.push('start');
        yield msg('a');
        log.push('after a');
        yield msg('b');
        log.push('end');
      })(),
    outcome: 'resolved',
    log: ['start', 'after a', 'end'],
    sent: [['text:a', 'text:b']],
  },
  customIterable: {
    input: (log) =>
      iterable(log, {
        next: steps(
          (log) => step(log, false, loggingMsg(log, 'a')),
          (log) => step(log, false, loggingMsg(log, 'b')),
          (log) => step(log, true, undefined)
        ),
        throw: () => ({ done: true }),
        return: () => ({ done: true }),
      }),
    options: (log) => ({
      get delaySeconds() {
        log.push('get options.delaySeconds');
        return undefined;
      },
    }),
    outcome: 'resolved',
    log: [
      'get @@iterator',
      '@@iterator(0) this=true',
      'get next',
      'get throw',
      'get return',
      'next(0) this=true',
      'get done',
      'get value',
      'get body a',
      'get contentType a',
      'get delaySeconds a',
      'next(0) this=true',
      'get done',
      'get value',
      'get body b',
      'get contentType b',
      'get delaySeconds b',
      'next(0) this=true',
      'get done',
      'get value',
      'get options.delaySeconds',
    ],
    sent: [['text:a', 'text:b']],
  },
  callableIterable: {
    input: () => {
      const f = () => {};
      f[Symbol.iterator] = function* () {
        yield msg('f');
      };
      return f;
    },
    outcome: 'resolved',
    log: [],
    sent: [['text:f']],
  },
  nonIterableObject: {
    input: () => ({ body: 'a' }),
    outcome: typeError(NOT_SEQUENCE),
    log: [],
    sent: [],
  },
  string: {
    input: () => 'ab',
    outcome: typeError(NOT_SEQUENCE),
    log: [],
    sent: [],
  },
  stringObject: {
    input: () => new String('ab'),
    outcome: typeError(NOT_MESSAGE),
    log: [],
    sent: [],
  },
  null: {
    input: () => null,
    outcome: typeError(NOT_SEQUENCE),
    log: [],
    sent: [],
  },
  undefined: {
    input: () => undefined,
    outcome: typeError(NOT_SEQUENCE),
    log: [],
    sent: [],
  },
  number: {
    input: () => 1,
    outcome: typeError(NOT_SEQUENCE),
    log: [],
    sent: [],
  },
  iteratorNotFunction: {
    input: () => ({ [Symbol.iterator]: 1 }),
    outcome: typeError(NOT_SEQUENCE),
    log: [],
    sent: [],
  },
  iteratorReturnsPrimitive: {
    input: (log) => ({
      [Symbol.iterator]() {
        log.push('@@iterator');
        return 1;
      },
    }),
    outcome: typeError(NOT_SEQUENCE),
    log: ['@@iterator'],
    sent: [],
  },
  iteratorGetterThrows: {
    input: () => ({
      get [Symbol.iterator]() {
        throw new Error('getter');
      },
    }),
    outcome: error('getter'),
    log: [],
    sent: [],
  },
  empty: {
    input: () => [],
    outcome: typeError(EMPTY),
    log: [],
    sent: [],
  },
  // The iterator throws after one message, and has no `throw`: the error
  // ends the iteration, and `return` is not called.
  throwsMidway: {
    input: (log) =>
      iterable(log, {
        next: steps({ done: false, value: msg('a') }, boom('boom')),
        return: () => ({ done: true }),
      }),
    outcome: error('boom'),
    log: [
      'get @@iterator',
      '@@iterator(0) this=true',
      'get next',
      'get throw',
      'get return',
      'next(0) this=true',
      'next(0) this=true',
    ],
    sent: [],
  },
  // The same, with a `throw` that throws what it is given.
  throwsMidwayRethrown: {
    input: (log) =>
      iterable(log, {
        next: steps({ done: false, value: msg('a') }, boom('boom')),
        throw: (log, args) => {
          throw args[0];
        },
        return: () => ({ done: true }),
      }),
    outcome: error('boom'),
    log: [
      'get @@iterator',
      '@@iterator(0) this=true',
      'get next',
      'get throw',
      'get return',
      'next(0) this=true',
      'next(0) this=true',
      'throw(1 boom) this=true',
    ],
    sent: [],
  },
  // A `throw` that answers with a message, which is sent, and iteration goes
  // on. An accident of jsg::Generator, kept on purpose: Web IDL would fail
  // with the error.
  throwsMidwayRecovered: {
    input: (log) =>
      iterable(log, {
        next: steps({ done: false, value: msg('a') }, boom('boom'), {
          done: false,
          value: msg('c'),
        }),
        throw: () => ({ done: false, value: msg('b') }),
      }),
    outcome: 'resolved',
    log: [
      'get @@iterator',
      '@@iterator(0) this=true',
      'get next',
      'get throw',
      'get return',
      'next(0) this=true',
      'next(0) this=true',
      'throw(1 boom) this=true',
      'next(0) this=true',
      'next(0) this=true',
    ],
    sent: [['text:a', 'text:b', 'text:c']],
  },
  // A `throw` that throws something else, which replaces the error.
  throwThrows: {
    input: (log) =>
      iterable(log, {
        next: steps(boom('boom')),
        throw: boom('from throw'),
      }),
    outcome: error('from throw'),
    log: [
      'get @@iterator',
      '@@iterator(0) this=true',
      'get next',
      'get throw',
      'get return',
      'next(0) this=true',
      'throw(1 boom) this=true',
    ],
    sent: [],
  },
  nextReturnsPrimitive: {
    input: (log) =>
      iterable(log, {
        next: () => 1,
        throw: (log, args) => {
          throw args[0];
        },
      }),
    outcome: typeError(NOT_NEXT),
    log: [
      'get @@iterator',
      '@@iterator(0) this=true',
      'get next',
      'get throw',
      'get return',
      'next(0) this=true',
      `throw(1 ${NOT_NEXT}) this=true`,
    ],
    sent: [],
  },
  // A done step's value is a message too. An accident of jsg::Generator,
  // kept on purpose: Web IDL drops the value of a done step.
  doneWithMessage: {
    input: (log) =>
      iterable(log, {
        next: steps(
          { done: false, value: msg('a') },
          { done: true, value: msg('b') }
        ),
        return: () => ({ done: true }),
      }),
    outcome: 'resolved',
    log: [
      'get @@iterator',
      '@@iterator(0) this=true',
      'get next',
      'get throw',
      'get return',
      'next(0) this=true',
      'next(0) this=true',
    ],
    sent: [['text:a', 'text:b']],
  },
  // ...but one that is not an object is dropped.
  doneWithPrimitive: {
    input: (log) =>
      iterable(log, {
        next: steps({ done: false, value: msg('a') }, { done: 1, value: 2 }),
      }),
    outcome: 'resolved',
    log: [
      'get @@iterator',
      '@@iterator(0) this=true',
      'get next',
      'get throw',
      'get return',
      'next(0) this=true',
      'next(0) this=true',
    ],
    sent: [['text:a']],
  },
  doneWithNull: {
    input: (log) =>
      iterable(log, {
        next: steps(
          { done: false, value: msg('a') },
          { done: true, value: null }
        ),
      }),
    outcome: typeError(NULL_MESSAGE),
    log: [
      'get @@iterator',
      '@@iterator(0) this=true',
      'get next',
      'get throw',
      'get return',
      'next(0) this=true',
      'next(0) this=true',
    ],
    sent: [],
  },
  notDoneWithPrimitive: {
    input: (log) => iterable(log, { next: steps({ done: 0, value: 'a' }) }),
    outcome: typeError(NOT_MESSAGE),
    log: [
      'get @@iterator',
      '@@iterator(0) this=true',
      'get next',
      'get throw',
      'get return',
      'next(0) this=true',
    ],
    sent: [],
  },
  notDoneWithUndefined: {
    input: (log) => iterable(log, { next: steps({ done: false }) }),
    outcome: typeError(NULL_MESSAGE),
    log: [
      'get @@iterator',
      '@@iterator(0) this=true',
      'get next',
      'get throw',
      'get return',
      'next(0) this=true',
    ],
    sent: [],
  },
  // A message that fails to convert goes to `throw` as well.
  messageThrows: {
    input: (log) =>
      iterable(log, {
        next: steps({
          done: false,
          value: {
            get body() {
              throw new Error('body');
            },
          },
        }),
        throw: (log, args) => {
          throw args[0];
        },
      }),
    outcome: error('body'),
    log: [
      'get @@iterator',
      '@@iterator(0) this=true',
      'get next',
      'get throw',
      'get return',
      'next(0) this=true',
      'throw(1 body) this=true',
    ],
    sent: [],
  },
  // With no `next`, the iteration ends at once, calling `return`.
  noNext: {
    input: (log) => iterable(log, { next: 1, return: () => ({ done: true }) }),
    outcome: typeError(EMPTY),
    log: [
      'get @@iterator',
      '@@iterator(0) this=true',
      'get next',
      'get throw',
      'get return',
      'return(1 undefined) this=true',
    ],
    sent: [],
  },
  // What `return` answers is dropped.
  returnValueDropped: {
    input: (log) =>
      iterable(log, {
        next: 1,
        return: () => ({ done: false, value: msg('r') }),
      }),
    outcome: typeError(EMPTY),
    log: [
      'get @@iterator',
      '@@iterator(0) this=true',
      'get next',
      'get throw',
      'get return',
      'return(1 undefined) this=true',
    ],
    sent: [],
  },
  returnNotCallable: {
    input: (log) => iterable(log, { next: 1, return: 1 }),
    outcome: typeError(RETURN_NOT_CALLABLE),
    log: [
      'get @@iterator',
      '@@iterator(0) this=true',
      'get next',
      'get throw',
      'get return',
    ],
    sent: [],
  },
  // A `return` that is not callable throws only when it would be called.
  returnNotCallableUnused: {
    input: (log) =>
      iterable(log, {
        next: steps({ done: false, value: msg('a') }),
        return: 1,
      }),
    outcome: 'resolved',
    log: [
      'get @@iterator',
      '@@iterator(0) this=true',
      'get next',
      'get throw',
      'get return',
      'next(0) this=true',
      'next(0) this=true',
    ],
    sent: [['text:a']],
  },
  returnThrows: {
    input: (log) => iterable(log, { next: 1, return: boom('from return') }),
    outcome: error('from return'),
    log: [
      'get @@iterator',
      '@@iterator(0) this=true',
      'get next',
      'get throw',
      'get return',
      'return(1 undefined) this=true',
    ],
    sent: [],
  },
  // An error from `return` goes to `throw`, which can swallow it.
  returnThrowsSwallowed: {
    input: (log) =>
      iterable(log, {
        next: 1,
        throw: () => ({ done: true }),
        return: boom('from return'),
      }),
    outcome: typeError(EMPTY),
    log: [
      'get @@iterator',
      '@@iterator(0) this=true',
      'get next',
      'get throw',
      'get return',
      'return(1 undefined) this=true',
      'throw(1 from return) this=true',
    ],
    sent: [],
  },
};

export const sequenceConversion = {
  async test() {
    reset();
    for (const [name, c] of Object.entries(CASES)) {
      deepStrictEqual(
        await run(c.input, c.options),
        { outcome: c.outcome, log: c.log, sent: c.sent },
        name
      );
    }

    // C++ iterates an array with its @@iterator, whatever user code made it,
    // and doesn't set an index of a new array, which would
    // reach a setter on Array.prototype.
    const saved = Object.getOwnPropertyDescriptor(
      Array.prototype,
      Symbol.iterator
    );
    let iterated = 0;
    let setterHits = 0;
    let promise;
    let threw;
    Array.prototype[Symbol.iterator] = function* () {
      iterated++;
      yield msg('patched');
    };
    Object.defineProperty(Array.prototype, '0', {
      configurable: true,
      get() {
        return undefined;
      },
      set(v) {
        setterHits++;
        Object.defineProperty(this, '0', {
          value: v,
          writable: true,
          enumerable: true,
          configurable: true,
        });
      },
    });
    try {
      promise = env.QUEUE.sendBatch([msg('a')]);
    } catch (e) {
      threw = e;
    } finally {
      delete Array.prototype['0'];
      Object.defineProperty(Array.prototype, Symbol.iterator, saved);
    }
    deepStrictEqual(threw, undefined);
    await promise;
    deepStrictEqual(
      { iterated, setterHits, sent: takeBatches() },
      { iterated: 1, setterHits: 0, sent: [['text:patched']] }
    );
  },
};
