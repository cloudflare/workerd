// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// What a caller gets when a call fails: a callee's throw, arguments that
// fail to serialize, pipelining on a failed or settled call, and a stub used
// from another request.

import {
  awaitAtEnd,
  caught,
  checkOutcomes,
  checkRows,
  describeValue,
  flushUnhandledRejections,
  kStubDisposed,
  notImplemented,
  outcomeOf,
  syncOutcomeOf,
  takeUnhandledRejections,
} from 'helpers';
import { Probe, kThrown } from 'fixtures';
import { enhancedErrors, rejectionsAfterCheckpoint } from 'which-impl';

// A Durable Object's errors also carry `durableObjectId`, which
// api/tests/js-rpc-test.js covers; it is left out so that every target
// describes the same.
function describeThrown(error) {
  if (!(error instanceof Error)) {
    if (error !== null && typeof error === 'object') {
      const { durableObjectId: _, ...rest } = error;
      return `non-Error ${describeValue(rest)}`;
    }
    return `non-Error ${describeValue(error)}`;
  }
  const prototype = Object.getPrototypeOf(error);
  const keys = Object.keys(error)
    .filter((key) => key !== 'durableObjectId')
    .sort()
    .join(',');
  return (
    `${prototype.constructor.name} ${error.name}: ${error.message}` +
    ` remote=${error.remote} keys=${keys}`
  );
}

// What each kind of throw gives the caller, the same from a sync throw and
// an async rejection, through a binding, a Durable Object and a pipelined
// call.
export const thrownValues = {
  async test(controller, env) {
    const actor = env.ACTOR.get(env.ACTOR.idFromName('errors'));
    // Without enhanced_error_serialization, the callee's error is
    // converted to a KJ exception and back: only the type and message
    // survive, a subclass's name becomes part of the message, and a value
    // that is not an Error becomes an Error whose message is its String().
    // With it, the error is serialized as a value: own properties and a
    // subclass's name survive, and a thrown plain object arrives as a plain
    // object, with `remote` set on it. A primitive is still converted.
    const expected = {
      typeError: enhancedErrors
        ? 'TypeError TypeError: a TypeError remote=true keys=code,remote'
        : 'TypeError TypeError: a TypeError remote=true keys=remote',
      rangeError: 'RangeError RangeError: a RangeError remote=true keys=remote',
      customClass: enhancedErrors
        ? 'Error MyError: a MyError remote=true keys=name,remote'
        : 'Error Error: MyError: a MyError remote=true keys=remote',
      string: 'Error Error: a string remote=true keys=remote',
      number: 'Error Error: 42 remote=true keys=remote',
      plainObject: enhancedErrors
        ? 'non-Error {message: "a plain object", remote: true}'
        : 'Error Error: #<Object> remote=true keys=remote',
      undefined: 'Error Error: undefined remote=true keys=remote',
      domException:
        'DOMException NotFoundError: a DOMException remote=true keys=remote',
    };
    const rows = [];
    for (const kind of Object.keys(kThrown)) {
      for (const [how, thunk] of [
        ['sync', () => env.ENTRY.throwing(kind)],
        ['async', () => env.ENTRY.rejecting(kind)],
        ['actor', () => actor.throwing(kind)],
        ['pipelined', () => env.ENTRY.counter(1).throwing(kind)],
      ]) {
        rows.push([
          `${kind} ${how}`,
          describeThrown(await caught(thunk)),
          expected[kind],
        ]);
      }
    }
    checkRows('thrownValues', rows);
  },
};

// Arguments that cannot be serialized: the call returns an RpcPromise that
// rejects, rather than throwing, and pipelining on it rejects the same way.
export const unserializableArguments = {
  async test(controller, env) {
    const kSymbol = 'DataCloneError: Symbol(s) could not be cloned.';
    const getterError = {
      get x() {
        throw new RangeError('getter threw');
      },
    };
    const rows = [];
    for (const [label, args, expected] of [
      ['a symbol', [Symbol('s')], kSymbol],
      [
        'a WeakMap',
        [new WeakMap()],
        'DataCloneError: #<WeakMap> could not be cloned.',
      ],
      ['a throwing getter', [getterError], 'RangeError: getter threw'],
      [
        'an RpcProperty',
        [env.ENTRY.add],
        'DataCloneError: Could not serialize object of type "RpcProperty". This type does not support serialization.',
      ],
      [
        'an RpcPromise',
        [env.ENTRY.number()],
        'DataCloneError: Could not serialize object of type "RpcPromise". This type does not support serialization.',
      ],
    ]) {
      rows.push(
        [
          `${label}: returns`,
          syncOutcomeOf(() => env.ENTRY.echo(...args)),
          'RpcPromise',
        ],
        [
          `${label}: rejects`,
          await outcomeOf(() => env.ENTRY.echo(...args)),
          expected,
        ],
        [
          `${label}: pipelined`,
          await outcomeOf(() => awaitAtEnd(env.ENTRY.echo(...args)).x()),
          expected,
        ]
      );
    }
    checkRows('unserializableArguments', rows);
  },
};

// Pipelining on a call depends on its state. Pending, the call is sent to
// the callee's result. Settled, it is sent to a one-off stub around the
// result the caller already has, or fails at once for a primitive.
export const pipeliningByState = {
  async test(controller, env) {
    const settledNumber = env.ENTRY.number();
    await settledNumber;
    const settledData = env.ENTRY.data();
    const data = await settledData;
    const settledCounter = env.ENTRY.counter(1);
    await settledCounter;
    const rejected = env.ENTRY.throwing('rangeError');
    await rejected.catch(() => {});
    await checkOutcomes('pipeliningByState', [
      [
        'pending, on a number',
        () => env.ENTRY.number().x(),
        notImplemented('x'),
      ],
      [
        'settled, on a number',
        () => settledNumber.x(),
        "TypeError: Can't pipeline on RPC that did not return an object.",
      ],
      [
        'settled, reading a number',
        () => settledNumber.x,
        "TypeError: Can't pipeline on RPC that did not return an object.",
      ],
      ['settled, on a plain object', () => settledData.nested.value, '2'],
      [
        'settled, a copy of the plain object',
        async () => (await settledData.nested) === data.nested,
        'false',
      ],
      [
        'settled, missing on a plain object',
        () => settledData.missing(),
        notImplemented('missing'),
      ],
      ['settled, on a stub', () => settledCounter.increment(), '2'],
      [
        'pending, on a rejection',
        () => awaitAtEnd(env.ENTRY.throwing('rangeError')).x(),
        'RangeError: a RangeError',
      ],
      [
        'settled, on a rejection',
        () => rejected.x(),
        'RangeError: a RangeError',
      ],
      [
        'pending, on a rejection, reading',
        () => awaitAtEnd(env.ENTRY.throwing('rangeError')).x,
        'RangeError: a RangeError',
      ],
    ]);
    (await settledCounter)[Symbol.dispose]();
    data[Symbol.dispose]();
  },
};

// A callee keeps a dup() of a stub it received, and uses it in another
// request. Disposing it from that other request releases the target.
export const stubAcrossRequests = {
  async test(controller, env) {
    const probe = new Probe();
    await env.ENTRY.stash(probe);
    checkRows('stubAcrossRequests', [
      [
        'used in another request',
        await outcomeOf(() => env.ENTRY.useStash()),
        'Error: Cannot perform I/O on behalf of a different request. I/O ' +
          'objects (such as streams, request/response bodies, and others) ' +
          'created in the context of one request handler cannot be ' +
          "accessed from a different request's handler. This is a " +
          'limitation of Cloudflare Workers which allows us to improve ' +
          'overall performance. (I/O type: Client)',
      ],
      [
        'disposed in another request',
        await outcomeOf(() => env.ENTRY.dropStash()),
        'undefined',
      ],
    ]);
    await probe.localDisposed;
  },
};

// Which rejections the runtime reports as unhandled. A call that rejects
// with no handler is one, as a native promise's would be, and so is a call
// whose result is only pipelined on; registering a handler later reports
// nothing more. A call canceled by disposal is not, as `usingPendingCall`
// shows: the dispose marks it handled.
export const unhandledRejections = {
  async test(controller, env) {
    const counter = await env.ENTRY.counter(1);
    const rows = [];
    // Calls on one stub are delivered, and answered, in order, so once the
    // last call has returned the earlier ones have settled.
    const settle = async () => {
      await counter.value;
      await flushUnhandledRejections(env);
      return takeUnhandledRejections().join('; ') || 'none';
    };

    const unawaited = counter.throwing('rangeError');
    rows.push([
      'a call nobody awaits',
      await settle(),
      'RangeError: a RangeError',
    ]);
    rows.push([
      'a handler registered later',
      await outcomeOf(() => unawaited),
      'RangeError: a RangeError',
    ]);
    rows.push(['after the late handler', await settle(), 'none']);

    const pipelined = counter.throwing('rangeError').x();
    rows.push([
      'only pipelined on',
      await outcomeOf(() => pipelined),
      'RangeError: a RangeError',
    ]);
    rows.push([
      'the call pipelined on',
      await settle(),
      'RangeError: a RangeError',
    ]);

    const kUnsent = 'DataCloneError: Symbol(s) could not be cloned.';
    const unsent = counter.echo(Symbol('s'));
    rows.push(['arguments that fail to serialize', await settle(), kUnsent]);
    awaitAtEnd(unsent);

    // A call that rejects as it is made, awaited at once. `await` calls
    // then() a microtask later, after the runtime has reported the rejection,
    // unless unhandled_rejection_after_microtask_checkpoint is on.
    try {
      await counter.echo(Symbol('s'));
    } catch {
      // Only the report matters.
    }
    rows.push([
      'a call that rejects as it is made, awaited',
      await settle(),
      rejectionsAfterCheckpoint ? 'none' : kUnsent,
    ]);

    counter[Symbol.dispose]();
    const disposed = counter.increment();
    rows.push([
      'a call on a disposed stub',
      await settleWithout(env),
      kStubDisposed,
    ]);
    awaitAtEnd(disposed);
    checkRows('unhandledRejections', rows);
  },
};

// settle() for a test whose stub is gone: a round trip of its own.
async function settleWithout(env) {
  await flushUnhandledRejections(env);
  return takeUnhandledRejections().join('; ') || 'none';
}
