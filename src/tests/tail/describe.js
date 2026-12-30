// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// describeItem() records what a tail Worker can observe of one trace item,
// as a value the recorder can hold: the values of its properties, the shape
// of each object in it, whether repeated reads return the same object, what
// JSON.stringify(), structuredClone() and util.inspect() make of it, and
// what happens when a handler tries to change it. The collector
// (harness.js) calls it once per item, as soon as the item is delivered.
// keyOf() names the item, so that a test can find it.

import { inspect } from 'node:util';

// What `fn` throws, as `<name>: <message>`, or 'no error'.
function errorOf(fn) {
  try {
    fn();
  } catch (error) {
    return `${error.name}: ${error.message}`;
  }
  return 'no error';
}

// `key:flags` for each own string-keyed property of `o`, in order. (The
// runtime's own symbols are left out.) The flags are w (writable),
// e (enumerable) and c (configurable), or `get`/`set`/`getset` for an
// accessor.
function keysOf(o) {
  return Object.getOwnPropertyNames(o).map((key) => {
    const d = Object.getOwnPropertyDescriptor(o, key);
    let flags;
    if ('value' in d) {
      flags = (d.writable ? 'w' : '') + (d.enumerable ? 'e' : '');
    } else {
      flags =
        (d.get ? 'get' : '') + (d.set ? 'set' : '') + (d.enumerable ? 'e' : '');
    }
    return `${key}:${flags}${d.configurable ? 'c' : ''}`;
  });
}

// The names of the constructors on the prototype chain of `o`.
function chainOf(o) {
  const chain = [];
  for (
    let p = Object.getPrototypeOf(o);
    p !== null;
    p = Object.getPrototypeOf(p)
  ) {
    chain.push(Object.hasOwn(p, 'constructor') ? p.constructor.name : '(none)');
  }
  return chain;
}

function shapeOf(o) {
  const proto = Object.getPrototypeOf(o);
  const isPlain =
    proto === null || proto === Object.prototype || proto === Array.prototype;
  return {
    tag: Object.prototype.toString.call(o),
    chain: chainOf(o),
    keys: Array.isArray(o) ? [] : keysOf(o),
    protoKeys: isPlain
      ? []
      : keysOf(proto).filter((k) => !k.startsWith('constructor:')),
    extensible: Object.isExtensible(o),
    frozen: Object.isFrozen(o),
  };
}

// A structured-cloneable copy of `v`. Records the shape of each object it
// meets in `shapes`, by path.
function valueOf(v, path, shapes) {
  switch (typeof v) {
    case 'symbol':
      return `[${String(v)}]`;
    case 'function':
      return `[function ${v.name}]`;
    case 'object':
      break;
    default:
      return v;
  }
  if (v === null || v instanceof Date) return v;
  shapes[path] = shapeOf(v);
  if (Array.isArray(v)) {
    return v.map((x, i) => valueOf(x, `${path}.${i}`, shapes));
  }
  const out = {};
  for (const key of Reflect.ownKeys(v)) {
    if (typeof key === 'symbol') continue;
    let value;
    try {
      value = valueOf(v[key], `${path}.${key}`, shapes);
    } catch (error) {
      value = { threw: `${error.name}: ${error.message}` };
    }
    out[key] = value;
  }
  return out;
}

// The own properties of `o` whose value is an object that a second read
// doesn't return again.
function freshOnEachRead(o) {
  return Reflect.ownKeys(o).filter((key) => {
    const value = o[key];
    return typeof value === 'object' && value !== null && value !== o[key];
  });
}

function probeRequest(request, shapes) {
  const unredacted = request.getUnredacted();
  const out = {
    unredacted: valueOf(unredacted, 'unredacted', shapes),
    identity: {
      requestFresh: freshOnEachRead(request),
      unredactedFresh: freshOnEachRead(unredacted),
      getUnredactedSame: request.getUnredacted() === request.getUnredacted(),
      // The redacted and unredacted request share one cf object.
      cfShared: request.cf !== undefined && request.cf === unredacted.cf,
      unredactedOfUnredactedUrl: unredacted.getUnredacted().url,
    },
  };
  if (request.cf !== undefined) {
    request.cf.addedByHandler = 1;
    out.mutation = {
      cfAdditionSeenUnredacted: unredacted.cf?.addedByHandler === 1,
    };
  }
  return out;
}

// Tries to assign to, redefine and delete `o`'s property `key`.
function probeMutation(o, key) {
  const out = {
    assign: errorOf(() => {
      o[key] = 'changed';
    }),
  };
  out.defineProperty = errorOf(() =>
    Object.defineProperty(o, key, { value: 'redefined' })
  );
  out.afterDefine = o[key];
  // eslint-disable-next-line @typescript-eslint/no-dynamic-delete -- probes each key
  out.deleteProperty = errorOf(() => delete o[key]);
  out.afterDelete = o[key];
  return out;
}

// Tries to change `item`. Runs last, since it changes it.
function probeItemMutation(item) {
  const out = probeMutation(item, 'outcome');
  out.addProperty = errorOf(() => {
    item.addedByHandler = 1;
  });
  out.added = item.addedByHandler;
  out.pushLog = errorOf(() => item.logs.push('x'));
  out.logsAfterwards = item.logs.length;
  return out;
}

// What structuredClone() throws for each object nested in `item`.
function nestedClonesOf(item) {
  const nested = {
    event: item.event,
    'event.request': item.event?.request,
    'event.getWebSocketEvent': item.event?.getWebSocketEvent,
    'logs.0': item.logs[0],
    'exceptions.0': item.exceptions[0],
    'diagnosticsChannelEvents.0': item.diagnosticsChannelEvents[0],
  };
  const out = {};
  for (const [path, o] of Object.entries(nested)) {
    if (o !== undefined) out[path] = errorOf(() => structuredClone(o));
  }
  return out;
}

export function describeItem(item) {
  const shapes = {};
  const d = {
    values: valueOf(item, 'item', shapes),
    shapes,
    objectKeys: Object.keys(item),
    json: JSON.stringify(item),
    clone: errorOf(() => structuredClone(item)),
    nestedClones: nestedClonesOf(item),
    inspect: inspect(item),
    identity: {
      itemFresh: freshOnEachRead(item),
      eventFresh: item.event ? freshOnEachRead(item.event) : [],
    },
  };
  const request = item.event?.request;
  if (request !== undefined) d.request = probeRequest(request, shapes);
  // The hibernatable WebSocket event info's nested object.
  const webSocketEvent = item.event?.getWebSocketEvent;
  if (webSocketEvent !== undefined) {
    d.webSocketEvent = {
      fresh: freshOnEachRead(webSocketEvent),
      sameOnEachRead: webSocketEvent === item.event.getWebSocketEvent,
      mutation: probeMutation(webSocketEvent, 'webSocketEventType'),
    };
  }
  d.mutation = probeItemMutation(item);
  return d;
}

// Names `item` so that a test can wait for it: the entrypoint, then what
// tells the event apart. The collectors' keys must agree:
// sw-collector.js has a copy, since a Service Workers syntax script can't
// import.
export function keyOf(item) {
  const e = item.event ?? {};
  let what;
  if (e.request) what = e.request.getUnredacted().url;
  else if (e.rpcMethod) what = `rpc ${e.rpcMethod}`;
  else if (e.cron !== undefined) what = `scheduled ${e.cron}`;
  else if (e.queue) what = `queue ${e.queue}`;
  else if (e.getWebSocketEvent)
    what = `websocket ${e.getWebSocketEvent.webSocketEventType}`;
  else if (e.reason) what = 'onHibernate';
  else if (e.scheduledTime) what = 'alarm';
  else if (e.consumedEvents) what = 'tail';
  else what = 'other';
  return `${item.entrypoint ?? 'default'} ${what}`;
}
