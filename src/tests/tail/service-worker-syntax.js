// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Service Workers syntax: the 'tail' and 'trace' events, TailEvent, and
// what becomes of a listener that throws, or of no listener.

import { deepStrictEqual, strictEqual } from 'node:assert';
import { item, routesOf, sw } from 'harness';
import { kBasic, producerKey } from 'expected';
import {
  gettersOnPrototype,
  setToStringTag,
  usingTsEventTarget,
} from 'which-impl';

// Event's attributes, own properties of each event without
// workers_api_getters_setters_on_prototype, in the order V8 gives them.
// Under TS_EVENT_TARGET, the TypeScript Event that adopts the event makes
// the ones that change during the dispatch accessors.
const kEventKeys = [
  usingTsEventTarget ? 'cancelBubble:getsetec' : 'cancelBubble:wec',
  'isTrusted:ec',
  'timeStamp:ec',
  ...[
    'srcElement',
    'target',
    'currentTarget',
    'returnValue',
    'defaultPrevented',
  ].map((key) => `${key}:${usingTsEventTarget ? 'getec' : 'ec'}`),
  'cancelable:ec',
  'bubbles:ec',
  'composed:ec',
  usingTsEventTarget ? 'eventPhase:getec' : 'eventPhase:ec',
  'type:ec',
];

function eventDescription(type, json) {
  return {
    type,
    isTrusted: true,
    cancelable: false,
    tag: setToStringTag ? '[object TailEvent]' : '[object Object]',
    chain: ['TailEvent', 'ExtendableEvent', 'Event', 'Object'],
    keys: [
      'traces:ec',
      'events:ec',
      'actorState:ec',
      ...(gettersOnPrototype ? [] : kEventKeys),
    ],
    protoKeys: [],
    instanceOf: [true, true, true],
    eventsIsArray: true,
    eventsFrozen: false,
    length: 1,
    eventsSame: true,
    tracesSame: true,
    eventsAreTraces: false,
    sameItems: true,
    json,
    clone:
      'DataCloneError: Could not serialize object of type "TailEvent". ' +
      'This type does not support serialization.',
  };
}

// The runtime dispatches a 'tail' and then a 'trace' event, each with its
// own items, of the same values. On one event, events and traces are
// different arrays of the same items, each the same array on every read.
// TailEvent and TraceEvent are one class, which user code can't construct.
export const serviceWorkerEvents = {
  async test() {
    const key = 'default queue tail-queue';
    const s = await sw('queue', key);
    // JSON.stringify(event.events), of an array of one item.
    const json = `[${(await item('queue', key)).json}]`;
    deepStrictEqual(s, {
      tail: eventDescription('tail', json),
      trace: eventDescription('trace', json),
      sameEvent: false,
      sameItemsAcrossEvents: false,
      sameJsonAcrossEvents: true,
      global: {
        tailEventIsTraceEvent: true,
        name: 'TailEvent',
        length: 0,
        constructed: 'TypeError: Illegal constructor',
        nativeCode: true,
      },
    });
  },
};

// Every item the producer makes, by trigger and key.
const kProducerItems = [
  ['custom', 'custom other'],
  ['basic', kBasic],
  ...['logs', 'throws', 'diagnostics', 'limits'].flatMap((trigger) =>
    routesOf(trigger).map((route) => [trigger, producerKey(route)])
  ),
  ['named', 'Named http://producer/named'],
  ['named', 'Named rpc method'],
  ['scheduled', 'default scheduled */5 * * * *'],
  ['scheduled', 'default scheduled throw'],
  ['queue', 'default queue tail-queue'],
  ['alarm', 'Actor http://actor/alarm'],
  ['alarm', 'Actor alarm'],
  ['websocket', 'Actor http://actor/websocket'],
  ['websocket', 'Actor websocket message'],
  ['websocket', 'Actor websocket close'],
  ['onHibernate', 'Hibernator http://hibernator/'],
  ['onHibernate', 'Hibernator onHibernate'],
  ['connect', 'default other'],
];

// Both syntaxes are given items of the same values, for every item.
export const syntaxesAgree = {
  async test() {
    for (const [trigger, key] of kProducerItems) {
      const s = await sw(trigger, key);
      const d = await item(trigger, key);
      strictEqual(s.tail.json, `[${d.json}]`, key);
    }
  },
};

// A listener that throws fails the invocation, and the runtime then doesn't
// dispatch the 'trace' event. A Service Workers syntax Worker without
// listeners isn't failed, unlike a module without tail().
export const serviceWorkerListeners = {
  async test() {
    const listeners = async (key) => {
      const { values } = await item('chain', key);
      return [
        values.outcome,
        values.logs.map((l) => l.message),
        values.exceptions.map((e) => e.message),
      ];
    };
    deepStrictEqual(await listeners('default tail'), [
      'exception',
      [['tail listener']],
      ['thrown by the tail listener'],
    ]);
    deepStrictEqual(await listeners('sw-relay-none default tail'), [
      'ok',
      [],
      [],
    ]);
  },
};
