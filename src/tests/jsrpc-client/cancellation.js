// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Disposing a promise whose call is pending, with and without
// rpc_dispose_cancels_call. The callee holds a stub to a caller-side Probe
// until the test releases a second one, the gate, so whether the call was
// canceled shows as whether the callee released the Probe before the
// release.

import {
  checkRows,
  describeError,
  flushUnhandledRejections,
  kCanceled,
  kPromiseDisposed,
  outcomeOf,
  takeUnhandledRejections,
} from 'helpers';
import { Probe, takeSeen } from 'fixtures';
import { disposeCancelsCall } from 'which-impl';

// Starts `target.hold(probe, gate)`, runs `body` once the callee is holding,
// and releases the gate however `body` ends. A canceled hold() is still
// waiting on the gate, and records nothing once released (see fixtures.js).
async function withHold(target, body) {
  const probe = new Probe();
  const gate = new Probe();
  const promise = target.hold(probe, gate);
  try {
    await probe.localStarted;
    return await body(probe, gate, promise);
  } finally {
    gate.localRelease();
  }
}

async function disposeWhileHeld(label, target) {
  const rows = await withHold(target, async (probe, gate, promise) => {
    let earlyHandler = 'not called';
    const early = promise.then(
      (value) => (earlyHandler = `fulfilled ${value}`),
      (error) => (earlyHandler = describeError(error))
    );
    promise[Symbol.dispose]();
    const rows = [];
    if (disposeCancelsCall) {
      // The call's promise rejects, and the callee lets go of the Probe,
      // although the test never released it.
      rows.push([
        'await the promise',
        await outcomeOf(() => promise),
        kCanceled,
      ]);
      await probe.localDisposed;
    } else {
      // The call runs to completion.
      gate.localRelease();
      rows.push([
        'await the promise',
        await outcomeOf(() => promise),
        '"released"',
      ]);
      await probe.localDisposed;
    }
    await early;
    rows.push(
      [
        'a handler registered before',
        earlyHandler,
        disposeCancelsCall ? kCanceled : 'fulfilled released',
      ],
      ['seen', takeSeen().join(', '), 'hold started'],
      [
        'pipelining after',
        await outcomeOf(() => promise.x()),
        kPromiseDisposed,
      ],
      [
        'await again',
        await outcomeOf(() => promise),
        disposeCancelsCall ? kCanceled : '"released"',
      ]
    );
    return rows;
  });
  checkRows(label, rows);
}

export const disposePendingCall = {
  async test(controller, env) {
    await disposeWhileHeld('service binding', env.ENTRY);
    await disposeWhileHeld(
      'Durable Object',
      env.ACTOR.get(env.ACTOR.idFromName('cancellation'))
    );
  },
};

// A `using` declaration disposes the promise at the end of its block, the
// same as an explicit dispose. Nobody awaits the promise until the callee
// has let go of the Probe, yet the cancellation leaves no unhandled
// rejection.
export const usingPendingCall = {
  async test(controller, env) {
    let promise;
    await withHold(env.ENTRY, async (probe, gate, held) => {
      {
        using disposed = held;
        promise = disposed;
      }
      if (!disposeCancelsCall) gate.localRelease();
      await probe.localDisposed;
    });
    await flushUnhandledRejections(env);
    checkRows('usingPendingCall', [
      ['unhandled rejections', takeUnhandledRejections().join('; '), ''],
      [
        'await the promise',
        await outcomeOf(() => promise),
        disposeCancelsCall ? kCanceled : '"released"',
      ],
    ]);
  },
};

// A call pipelined on a promise before it is disposed is not canceled with
// it: the callee still runs it, and only pipelining after the dispose fails.
async function pipelinedBeforeDispose(label, target) {
  const promise = target.counter(1);
  const child = promise.increment();
  promise[Symbol.dispose]();
  checkRows(label, [
    [
      'await the promise',
      await outcomeOf(() => promise),
      disposeCancelsCall ? kCanceled : 'RpcStub',
    ],
    ['the call pipelined before', await outcomeOf(() => child), '2'],
    [
      'pipelining after',
      await outcomeOf(() => promise.increment()),
      kPromiseDisposed,
    ],
  ]);
  child[Symbol.dispose]();
  takeSeen();
}

export const disposeAfterPipelining = {
  async test(controller, env) {
    await pipelinedBeforeDispose('service binding', env.ENTRY);
    await pipelinedBeforeDispose(
      'Durable Object',
      env.ACTOR.get(env.ACTOR.idFromName('pipelining'))
    );
  },
};
