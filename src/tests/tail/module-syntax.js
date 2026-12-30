// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Module syntax: which handler is called, its arguments, and what becomes
// of what it throws, rejects and waits on.

import { deepStrictEqual, strictEqual } from 'node:assert';
import { item, kRelayEntrypoints } from 'harness';
import {
  actorValues,
  assertItem,
  kBasic,
  kRelayArguments,
  kTailEventInfo,
  log,
} from 'expected';
import { setToStringTag } from 'which-impl';

const kNoHandlerWarning =
  'Attempted to send events but we lack a handler, did you remember to ' +
  'export a tail() function?';

// tail(events, env, ctx) is given a plain array of the items and the
// Worker's env. A WorkerEntrypoint's tail() is given three arguments too.
// Without tail(), trace() is called; with both, only tail(). With neither,
// the invocation fails, and the runtime warns for the first such delivery
// in the isolate only. A promise that tail() returns is waited on, and its
// rejection, like that of a promise given to ctx.waitUntil(), is recorded
// as an exception without failing the invocation. console.log() of an
// item records the item's string tag.
export const moduleHandler = {
  async test() {
    const d = await item('basic', kBasic);
    const { env, ...delivery } = kRelayArguments;
    deepStrictEqual(d.delivery, { ...delivery, frozen: false });

    // What the relay with each entrypoint (relays.js) logged and threw, and
    // its outcome, from the trace of its own invocation.
    const relays = {};
    for (const name of kRelayEntrypoints) {
      const { values } = await item('chain', `${name} tail`);
      relays[name] = [
        values.outcome,
        values.logs.map((l) => [l.level, ...l.message]),
        values.exceptions.map((e) => `${e.name}: ${e.message}`),
      ];
    }
    // Which of the two relays without a handler is delivered first isn't
    // fixed.
    const warned = relays.NoHandler[1].length ? 'NoHandler' : 'NoHandlerToo';
    const noHandler = (warns) => [
      'exception',
      warns ? [['warn', kNoHandlerWarning]] : [],
      ['Error: Handler does not export a tail() function.'],
    ];
    deepStrictEqual(relays, {
      TailOnly: ['ok', [['log', 'tail', kRelayArguments]], []],
      TraceOnly: ['ok', [['log', 'trace', kRelayArguments]], []],
      ClassTail: ['ok', [['log', 'class', kRelayArguments]], []],
      LogsItem: [
        'ok',
        [['log', setToStringTag ? '[object TraceItem]' : '[object Object]']],
        [],
      ],
      TailAndTrace: ['ok', [['log', 'tail']], []],
      NoHandler: noHandler(warned === 'NoHandler'),
      NoHandlerToo: noHandler(warned === 'NoHandlerToo'),
      Throws: ['exception', [], ['Error: thrown by tail()']],
      Rejects: ['ok', [], ['Error: rejected by tail()']],
      Awaits: ['ok', [['log', 'after await']], []],
      WaitUntilRejects: ['ok', [], ['Error: rejected in waitUntil()']],
    });
  },
};

// A Durable Object as the tail of a dynamic Worker: tail() is given three
// arguments, and env is its Worker's. Its own trace is a Durable Object's.
export const durableObjectTail = {
  async test() {
    const d = await item('loader', 'TailActor tail');
    strictEqual(typeof d.values.durableObjectId, 'string');
    assertItem(d, {
      ...actorValues(undefined, 'TailActor'),
      durableObjectId: d.values.durableObjectId,
      logs: [log('log', ['actor', kRelayArguments])],
      event: kTailEventInfo,
    });
  },
};
