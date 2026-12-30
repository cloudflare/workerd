// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// The expected values the test files share, and assertItem(), which
// compares them with what describeItem() (describe.js) recorded of an item.
//
// An expected value is written as the item's own values, with each object
// of a runtime class wrapped in instance(). From it, assertItem() also
// derives the shape describeItem() must have recorded of every object in
// the item: a runtime class's own properties, in the order the expected
// value lists them, each read-only, enumerable and configurable; a plain
// object's, each writable too; and plain, unfrozen arrays.

import { deepStrictEqual, ok } from 'node:assert';
import { kRedactedUrl, producerKey } from 'harness';
import { setToStringTag } from 'which-impl';

class Instance {
  constructor(className, values, protoKeys) {
    this.className = className;
    this.values = values;
    this.protoKeys = protoKeys;
  }
}

// An instance of the runtime class `className` whose own properties have
// `values`. `protoKeys` lists its prototype's properties, as keysOf() in
// describe.js writes them.
export function instance(className, values, protoKeys = []) {
  return new Instance(className, values, protoKeys);
}

function classShape(className, keys, protoKeys = []) {
  return {
    tag: setToStringTag ? `[object ${className}]` : '[object Object]',
    chain: [className, 'Object'],
    keys: keys.map((key) => `${key}:ec`),
    protoKeys,
    extensible: true,
    frozen: false,
  };
}

const kArrayShape = {
  tag: '[object Array]',
  chain: ['Array', 'Object'],
  keys: [],
  protoKeys: [],
  extensible: true,
  frozen: false,
};

// The plain values of the expected value `v`, at `path`. Records the shape
// of each object in it in `shapes`, by path.
export function plainOf(v, path = 'item', shapes = {}) {
  let entries;
  if (v instanceof Instance) {
    entries = Object.entries(v.values);
    shapes[path] = classShape(
      v.className,
      entries.map(([key]) => key),
      v.protoKeys
    );
  } else if (Array.isArray(v)) {
    shapes[path] = kArrayShape;
    return v.map((x, i) => plainOf(x, `${path}.${i}`, shapes));
  } else if (v?.constructor === Object) {
    entries = Object.entries(v);
    shapes[path] = {
      ...kArrayShape,
      tag: '[object Object]',
      chain: ['Object'],
      keys: entries.map(([key]) => `${key}:wec`),
    };
  } else {
    return v;
  }
  return Object.fromEntries(
    entries.map(([key, x]) => [key, plainOf(x, `${path}.${key}`, shapes)])
  );
}

// Asserts that `values` and `shapes`, as describeItem() recorded them of
// the object at `path`, are those of the expected value `expected`.
export function assertDescribed(values, shapes, path, expected) {
  const expectedShapes = {};
  deepStrictEqual(values, plainOf(expected, path, expectedShapes));
  const recordedShapes = {};
  for (const p of Object.keys(expectedShapes)) recordedShapes[p] = shapes[p];
  deepStrictEqual(recordedShapes, expectedShapes);
}

// A TraceItem's values, in the order of its own properties, as workerd
// records them: only the Cloudflare runtime sets scriptName, scriptVersion,
// dispatchNamespace, scriptTags, preview and tailAttributes; workerd
// reports no CPU or wall time; and --predictable makes every timestamp 0.
export const kItemDefaults = {
  wallTime: 0,
  cpuTime: 0,
  truncated: false,
  executionModel: 'stateless',
  outcome: 'ok',
  durableObjectId: undefined,
  preview: undefined,
  tailAttributes: undefined,
  scriptTags: undefined,
  dispatchNamespace: undefined,
  scriptVersion: undefined,
  entrypoint: undefined,
  scriptName: null,
  diagnosticsChannelEvents: [],
  exceptions: [],
  logs: [],
  eventTimestamp: 0,
  event: undefined,
};

function itemOf(values) {
  return instance('TraceItem', { ...kItemDefaults, ...values });
}

// A recorded stack, with its frames, which point into producer.js, replaced
// by kFrames: what comes before them is what a test asserts.
export const kFrames = '<frames in producer.js>';
function framesOf(stack) {
  const at = stack.indexOf('    at ');
  ok(at !== -1 && stack.slice(at).includes('producer:'), stack);
  return stack.slice(0, at) + kFrames;
}

// Asserts that the item describeItem() recorded as `d` has the values of
// itemOf(`values`), and their shapes. Stacks are compared by framesOf().
// A failure names the item's key.
export function assertItem(d, values) {
  const stacks = [
    ...d.values.exceptions,
    ...d.values.logs.flatMap((l) => l.errorInfo ?? []),
  ];
  for (const x of stacks) {
    if (typeof x?.stack === 'string') x.stack = framesOf(x.stack);
  }
  try {
    assertDescribed(d.values, d.shapes, 'item', itemOf(values));
  } catch (error) {
    error.message = `${d.key}: ${error.message}`;
    throw error;
  }
}

export function log(level, message, errorInfo = undefined) {
  return instance('TraceLog', { errorInfo, message, level, timestamp: 0 });
}

export function exception(name, message, stack = undefined) {
  return instance('TraceException', { stack, name, message, timestamp: 0 });
}

export function diagnostic(channel, message) {
  return instance('TraceDiagnosticChannelEvent', {
    message,
    channel,
    timestamp: 0,
  });
}

// A fetch's event info. A response's status is undefined where there is
// no response.
export function fetchInfo(url, status, request = {}) {
  return instance('FetchEventInfo', {
    request: instance(
      'Request',
      { url, method: 'GET', headers: {}, cf: undefined, ...request },
      ['getUnredacted:wec']
    ),
    response:
      status === undefined ? undefined : instance('Response', { status }),
  });
}

// The key of the producer's fetch to `route` (harness.js), and its event
// info.
export { producerKey };
export const producerFetch = (route, status = 200) =>
  fetchInfo(`http://producer/${route}`, status);

export const kBasic = `default ${kRedactedUrl}`;

// The basic fetch's request, unredacted (harness.js).
export const kBasicRequest = {
  url: kRedactedUrl,
  method: 'POST',
  headers: {
    authorization: 'Bearer secret',
    'content-type': 'text/plain;charset=UTF-8',
    cookie: 'a=b',
    'set-cookie': 'c=d',
    'x-api-key': 'k',
    'x-client-secret': 's',
    'x-csrf-token': 't',
    'x-jwt-assertion': 'j',
    'x-keyboard': 'contains key',
    'x-oauth': 'o',
    'x-plain': 'kept',
    'x-value-is-secret': 'secret token key',
  },
  cf: { colo: 'TST', nested: { list: [1, 'two'] } },
};

// The basic fetch's event info, redacted: see fetchEvent.
export const kBasicEvent = fetchInfo(
  'http://producer/basic/REDACTED/REDACTED/REDACTED/short-Ab12/REDACTED' +
    '?token=REDACTED&plain=value',
  201,
  {
    method: 'POST',
    headers: {
      authorization: 'REDACTED',
      'content-type': 'text/plain;charset=UTF-8',
      cookie: 'REDACTED',
      'set-cookie': 'REDACTED',
      'x-api-key': 'REDACTED',
      'x-client-secret': 'REDACTED',
      'x-csrf-token': 'REDACTED',
      'x-jwt-assertion': 'REDACTED',
      'x-keyboard': 'REDACTED',
      'x-oauth': 'REDACTED',
      'x-plain': 'kept',
      'x-value-is-secret': 'REDACTED',
    },
    cf: kBasicRequest.cf,
  }
);

// The ID of the producer's Durable Object named `name`: Actors, and the
// Hibernator `hibernate`.
export const kActorIds = {
  alarm: '85efc1c07a956dcb8761544d1e404c2e74cffb71e48f163d8287afcd76d70b7f',
  websocket: 'e49682197139d3015343e4dd11a2b3bc020e74ae0ede6b27acd3656bab8e0483',
  hibernate: '910f799661b595602edfbebb425a595b1d86a4c1efcef516b16f5e7ca3eda024',
};

// The values of the item of a Durable Object named `name`.
export function actorValues(name, entrypoint = 'Actor') {
  return {
    executionModel: 'durableObject',
    entrypoint,
    durableObjectId: kActorIds[name],
  };
}

// What a relay (relays.js) logs of the arguments its handler is given: env
// is the relays Worker's.
export const kRelayArguments = {
  isArray: true,
  length: 1,
  argumentCount: 3,
  env: 'relays',
  waitUntil: 'function',
};

// The event info of a tail Worker's own invocation: see tailEvent.
export const kTailEventInfo = instance('TailEventInfo', {
  consumedEvents: [instance('TailItem', { scriptName: null })],
});
