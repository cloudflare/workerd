// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// The kinds of target a caller can hold, and what a stub becomes when it is
// passed back to the Worker it points into.

import { RpcStub } from 'cloudflare:workers';
import {
  checkOutcomes,
  checkRows,
  describeValue,
  notImplemented,
} from 'helpers';
import { Probe, takeSeen } from 'fixtures';

// The same calls through each kind of target.
export const targetKinds = {
  async test(controller, env) {
    const actor = env.ACTOR.get(env.ACTOR.idFromName('targets'));
    const counter = await env.ENTRY.counter(1);
    for (const [label, target] of [
      ['service binding', env.ENTRY],
      ['Durable Object', actor],
    ]) {
      await checkOutcomes(label, [
        ['a call', () => target.add(1, 2), '3'],
        ['a property read', () => target.prop, '"prop"'],
        ['a nested call', () => target.nested.deep.triple(2), '6'],
        ['a pipelined call', () => target.counter(1).increment(), '2'],
        ['a missing method', () => target.missing(), notImplemented('missing')],
      ]);
    }
    await checkOutcomes('returned RpcTarget', [
      ['a call', () => counter.increment(), '2'],
      ['a property read', () => counter.value, '2'],
      ['a getter returning the target', () => counter.self, 'RpcStub'],
      ['a call through it', () => counter.self.increment(), '3'],
    ]);
    counter[Symbol.dispose]();
    takeSeen();
  },
};

// A returned function is an RpcStub that can be called. Its own properties
// (`name`, `length`, and those set on it) are reachable, and `call` is sent
// as a name.
export const returnedFunction = {
  async test(controller, env) {
    const fn = await env.ENTRY.fn();
    checkRows('returnedFunction sync', [
      ['type', describeValue(fn), 'RpcStub'],
      ['typeof', typeof fn, 'function'],
    ]);
    await checkOutcomes('returnedFunction', [
      ['call', () => fn(2), '6'],
      ['own property', () => fn.extra, '"extra"'],
      ['length', () => fn.length, '1'],
      ['name', () => fn.name, '"triple"'],
      ['fn.call()', () => fn.call(null, 2), notImplemented('call')],
    ]);
    fn[Symbol.dispose]();
  },
};

// A stub passed back to the Worker it points into arrives as a stub, not as
// the object it points to, and a caller-side target returned to the caller
// comes back as a stub too.
export const stubToItsOrigin = {
  async test(controller, env) {
    const counter = await env.ENTRY.counter(1);
    const probe = new Probe();
    const local = new RpcStub(probe);
    const echoed = await env.ENTRY.echo(probe);
    // Each dup() passed as an argument is the caller's to dispose under
    // rpc_params_dup_stubs; disposing a transferred one does nothing.
    const localCopy = local.dup();
    const returned = await env.ENTRY.returnArg(localCopy);
    const counterCopies = [counter.dup(), counter.dup()];
    await checkOutcomes('stubToItsOrigin', [
      [
        "the callee's view of its own target",
        () => env.ENTRY.describeArg(counterCopies[0]),
        '{type: "function", constructor: "RpcStub", isCounter: false}',
      ],
      [
        'a call through it',
        () => env.ENTRY.callArg(counterCopies[1], 'increment', 2),
        '3',
      ],
      [
        'a caller-side target, echoed',
        async () => echoed[0] === probe,
        'false',
      ],
      ['its type', async () => describeValue(echoed[0]), '"RpcStub"'],
      ['a call through it', () => echoed[0].ping(), '"pong"'],
      [
        'a caller-side stub, returned',
        async () => describeValue(returned),
        '"RpcStub"',
      ],
      ['a call through it', () => returned.ping(), '"pong"'],
    ]);
    counter[Symbol.dispose]();
    for (const copy of counterCopies) copy[Symbol.dispose]();
    echoed[Symbol.dispose]();
    returned[Symbol.dispose]();
    localCopy[Symbol.dispose]();
    local[Symbol.dispose]();
    // Two wrappers: `new RpcStub(probe)`, and passing the probe to echo().
    await probe.localDisposedTimes(2);
  },
};
