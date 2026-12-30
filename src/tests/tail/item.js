// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// The item as an object: what Object.keys(), JSON.stringify(),
// structuredClone() and util.inspect() make of it, identity across reads,
// and mutation. Its values and shape are asserted with each event info's.

import { deepStrictEqual, strictEqual } from 'node:assert';
import { item, kRedactedUrl } from 'harness';
import {
  kActorIds,
  kBasic,
  kBasicEvent,
  kItemDefaults,
  plainOf,
  producerKey,
} from 'expected';

// JSON.stringify() leaves out the properties whose value is undefined.
// Both list the item's properties in the order of its own properties.
export const itemJson = {
  async test() {
    const d = await item('basic', kBasic);
    deepStrictEqual(d.objectKeys, Object.keys(kItemDefaults));
    strictEqual(
      d.json,
      JSON.stringify(plainOf({ ...kItemDefaults, event: kBasicEvent }))
    );
  },
};

function cloneError(className) {
  return (
    `DataCloneError: Could not serialize object of type "${className}". ` +
    'This type does not support serialization.'
  );
}

// No object in an item can be cloned.
export const itemClone = {
  async test() {
    const fetchClones = {
      event: cloneError('FetchEventInfo'),
      'event.request': cloneError('Request'),
    };
    const basic = await item('basic', kBasic);
    strictEqual(basic.clone, cloneError('TraceItem'));
    deepStrictEqual(basic.nestedClones, fetchClones);
    for (const [trigger, route, path, className] of [
      ['logs', 'logs', 'logs.0', 'TraceLog'],
      ['throws', 'throw-error', 'exceptions.0', 'TraceException'],
      [
        'diagnostics',
        'diagnostics',
        'diagnosticsChannelEvents.0',
        'TraceDiagnosticChannelEvent',
      ],
    ]) {
      const d = await item(trigger, producerKey(route));
      deepStrictEqual(d.nestedClones, {
        ...fetchClones,
        [path]: cloneError(className),
      });
    }
    const message = await item('websocket', 'Actor websocket message');
    deepStrictEqual(message.nestedClones, {
      event: cloneError('HibernatableWebSocketEventInfo'),
      'event.getWebSocketEvent': cloneError('Message'),
    });
  },
};

// What util.inspect() makes of an item: what console.log() prints to the
// terminal, though not what a trace records of it (moduleHandler).
export const itemInspect = {
  async test() {
    const itemText = (executionModel, durableObjectId, entrypoint, event) =>
      [
        'TraceItem {',
        '  wallTime: 0,',
        '  cpuTime: 0,',
        '  truncated: false,',
        `  executionModel: '${executionModel}',`,
        "  outcome: 'ok',",
        `  durableObjectId: ${durableObjectId},`,
        '  preview: undefined,',
        '  tailAttributes: undefined,',
        '  scriptTags: undefined,',
        '  dispatchNamespace: undefined,',
        '  scriptVersion: undefined,',
        `  entrypoint: ${entrypoint},`,
        '  scriptName: null,',
        '  diagnosticsChannelEvents: [ [length]: 0 ],',
        '  exceptions: [ [length]: 0 ],',
        '  logs: [ [length]: 0 ],',
        '  eventTimestamp: 0,',
        `  event: ${event}`,
        '}',
      ].join('\n');
    const queue = await item('queue', 'default queue tail-queue');
    strictEqual(
      queue.inspect,
      itemText(
        'stateless',
        'undefined',
        'undefined',
        "QueueEventInfo { batchSize: 2, queue: 'tail-queue' }"
      )
    );
    const message = await item('websocket', 'Actor websocket message');
    strictEqual(
      message.inspect,
      itemText(
        'durableObject',
        `'${kActorIds.websocket}'`,
        "'Actor'",
        'HibernatableWebSocketEventInfo { getWebSocketEvent: Message ' +
          "{ webSocketEventType: 'message' } }"
      )
    );
  },
};

// A second read returns the same object, for the item, its event and the
// request. getUnredacted() makes a new request each time, which shares the
// redacted one's cf object.
export const itemIdentity = {
  async test() {
    const d = await item('basic', kBasic);
    deepStrictEqual(d.identity, { itemFresh: [], eventFresh: [] });
    deepStrictEqual(d.request.identity, {
      requestFresh: [],
      unredactedFresh: [],
      getUnredactedSame: false,
      cfShared: true,
      unredactedOfUnredactedUrl: kRedactedUrl,
    });
  },
};

// Assigning to a property throws, since it is read-only, but a handler can
// redefine or delete it, since it is configurable, and add properties. The
// lists can be changed. A property the handler adds to the request's cf is
// seen through the unredacted request.
export const itemMutation = {
  async test() {
    const d = await item('basic', kBasic);
    deepStrictEqual(d.mutation, {
      assign:
        "TypeError: Cannot assign to read only property 'outcome' of object " +
        "'#<TraceItem>'",
      defineProperty: 'no error',
      afterDefine: 'redefined',
      deleteProperty: 'no error',
      afterDelete: undefined,
      addProperty: 'no error',
      added: 1,
      pushLog: 'no error',
      logsAfterwards: 1,
    });
    deepStrictEqual(d.request.mutation, { cfAdditionSeenUnredacted: true });
  },
};
