// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// What happens to the caller's stubs passed as arguments. Without
// rpc_params_dup_stubs a stub is transferred: the caller's stub is disposed
// as soon as the arguments are serialized, and the callee's copy is the only
// one. With the flag it is duplicated, and the caller keeps it. An
// RpcTarget, which is not a stub, is unaffected.

import { RpcStub } from 'cloudflare:workers';
import { checkRows, describeValue, kStubDisposed, outcomeOf } from 'helpers';
import { Probe, takeSeen } from 'fixtures';
import { paramsDupStubs } from 'which-impl';

const kKept = paramsDupStubs ? '"pong"' : kStubDisposed;

export const stubArguments = {
  async test(controller, env) {
    const rows = [];

    const target = new Probe();
    const stub = new RpcStub(target);
    rows.push(
      [
        'the call',
        await outcomeOf(() => env.ENTRY.callArg(stub, 'ping')),
        '"pong"',
      ],
      ['the stub after', await outcomeOf(() => stub.ping()), kKept]
    );
    if (paramsDupStubs) stub[Symbol.dispose]();
    await target.localDisposed;

    // Nested in an object, and twice in one call. echo() returns both
    // stubs, which the test disposes with the result.
    const nestedTarget = new Probe();
    const nested = new RpcStub(nestedTarget);
    const echoed = await env.ENTRY.echo({ nested }, nested);
    rows.push(
      [
        'nested in an object',
        describeValue(echoed),
        '[{nested: RpcStub}, RpcStub]',
      ],
      ['the nested stub after', await outcomeOf(() => nested.ping()), kKept],
      // The stub passed twice arrives as one stub in both places, so
      // disposing one alias disposes the other.
      [
        'the stub passed twice is one stub',
        String(echoed[0].nested === echoed[1]),
        'true',
      ]
    );
    echoed[1][Symbol.dispose]();
    rows.push([
      'the other alias after disposing one',
      await outcomeOf(() => echoed[0].nested.ping()),
      kStubDisposed,
    ]);
    echoed[Symbol.dispose]();
    if (paramsDupStubs) nested[Symbol.dispose]();
    await nestedTarget.localDisposed;

    // An RpcTarget passed directly: the callee's stub to it is released when
    // the call returns, whatever the flag.
    const direct = new Probe();
    rows.push([
      'an RpcTarget',
      await outcomeOf(() => env.ENTRY.callArg(direct, 'ping')),
      '"pong"',
    ]);
    await direct.localDisposed;
    rows.push(['the RpcTarget after', describeValue(direct.ping()), '"pong"']);

    // A stub the callee returned, passed back.
    const counter = await env.ENTRY.counter(1);
    rows.push(
      [
        'a stub from the callee',
        await outcomeOf(() => env.ENTRY.callArg(counter, 'increment', 1)),
        '2',
      ],
      [
        'the stub from the callee after',
        await outcomeOf(() => counter.increment(1)),
        paramsDupStubs ? '3' : kStubDisposed,
      ]
    );
    counter[Symbol.dispose]();
    checkRows('stubArguments', rows);
    takeSeen();
  },
};

// A transferred stub is disposed as soon as the call is sent, while the
// call is pending, and the callee's copy keeps working until the call
// returns. Its target is disposed once, when the callee's copy is released.
// This is intended, and
// api/tests/js-rpc-params-transfer-ownership-test.js tests it too
// (`transferredParamIsDisposedWhileCallIsPending`).
export const stubArgumentWhilePending = {
  async test(controller, env) {
    const rows = [];
    for (const [label, callee] of [
      ['service binding', env.ENTRY],
      ['Durable Object', env.ACTOR.get(env.ACTOR.idFromName('params'))],
    ]) {
      const probe = new Probe();
      const target = new Probe();
      const stub = new RpcStub(target);
      const pending = callee.holdThenCall(probe, stub);
      try {
        await probe.localStarted;
        rows.push(
          [
            `${label}: while pending`,
            await outcomeOf(() => stub.ping()),
            kKept,
          ],
          [
            `${label}: the target while pending`,
            String(target.localDisposals),
            '0',
          ]
        );
      } finally {
        probe.localRelease();
      }
      rows.push(
        [
          `${label}: the callee calls its copy after`,
          await outcomeOf(() => pending),
          '"pong"',
        ],
        [`${label}: after`, await outcomeOf(() => stub.ping()), kKept]
      );
      stub[Symbol.dispose]();
      await target.localDisposed;
      rows.push([`${label}: the target`, String(target.localDisposals), '1']);
    }
    checkRows('stubArgumentWhilePending', rows);
  },
};

// A call whose arguments fail to serialize. A stub written before the
// failure is transferred all the same, though the call is never sent; one
// after it is not reached.
//
// TODO(bug?): a call that is never sent should leave the caller's stubs
// alone, as a pipelined call that fails does
// (api/tests/js-rpc-params-transfer-ownership-test.js,
// `failedPipelinedCallDoesNotTransferParams`). It only changes who owns the
// stub; nothing reaches the callee.
export const stubArgumentFailedSerialization = {
  async test(controller, env) {
    const target = new Probe();
    const stub = new RpcStub(target);
    const after = new Probe();
    const notReached = new RpcStub(after);
    checkRows('stubArgumentFailedSerialization', [
      [
        'the call',
        await outcomeOf(() => env.ENTRY.echo(stub, Symbol('s'))),
        'DataCloneError: Symbol(s) could not be cloned.',
      ],
      // TODO(bug?): see above.
      [
        'the stub written before the failure',
        await outcomeOf(() => stub.ping()),
        kKept,
      ],
      [
        'the call with the stub after the failure',
        await outcomeOf(() => env.ENTRY.echo(Symbol('s'), notReached)),
        'DataCloneError: Symbol(s) could not be cloned.',
      ],
      [
        'the stub after the failure',
        await outcomeOf(() => notReached.ping()),
        '"pong"',
      ],
    ]);
    stub[Symbol.dispose]();
    notReached[Symbol.dispose]();
    await target.localDisposed;
    await after.localDisposed;
  },
};
