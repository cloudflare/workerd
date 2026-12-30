// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// The Service Workers syntax tail Worker of the producer. The runtime
// dispatches two events per delivery, 'tail' and then 'trace'. This records
// what the listeners observe of the events, and the items as JSON, in the
// suite's Recorder (harness.js) under `sw <key>`. RECORDER is the
// Recorder's namespace.

/* global TailEvent, TraceEvent, RECORDER */

// errorOf() of describe.js.
function errorOf(fn) {
  try {
    fn();
  } catch (error) {
    return `${error.name}: ${error.message}`;
  }
  return 'no error';
}

// keyOf() of describe.js: keep the two in step.
function keyOf(item) {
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

// As keysOf() in describe.js.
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

function describeEvent(event) {
  const chain = [];
  for (
    let p = Object.getPrototypeOf(event);
    p !== null;
    p = Object.getPrototypeOf(p)
  ) {
    chain.push(p.constructor.name);
  }
  return {
    type: event.type,
    isTrusted: event.isTrusted,
    cancelable: event.cancelable,
    tag: Object.prototype.toString.call(event),
    chain,
    keys: keysOf(event),
    protoKeys: keysOf(Object.getPrototypeOf(event)).filter(
      (k) => !k.startsWith('constructor:')
    ),
    instanceOf: [
      event instanceof TailEvent,
      event instanceof ExtendableEvent,
      event instanceof Event,
    ],
    eventsIsArray: Array.isArray(event.events),
    eventsFrozen: Object.isFrozen(event.events),
    length: event.events.length,
    eventsSame: event.events === event.events,
    tracesSame: event.traces === event.traces,
    eventsAreTraces: event.events === event.traces,
    sameItems: event.events.every((item, i) => item === event.traces[i]),
    json: JSON.stringify(event.events),
    clone: errorOf(() => structuredClone(event)),
  };
}

let tailEvent = null;
let tailDescription = null;

addEventListener('tail', (event) => {
  tailEvent = event;
  tailDescription = describeEvent(event);
});

addEventListener('trace', (event) => {
  const value = {
    tail: tailDescription,
    trace: describeEvent(event),
    sameEvent: event === tailEvent,
    sameItemsAcrossEvents: event.events.every(
      (item, i) => item === tailEvent?.events[i]
    ),
    // Both events carry the same values.
    sameJsonAcrossEvents:
      JSON.stringify(event.events) === JSON.stringify(tailEvent?.events),
    global: {
      tailEventIsTraceEvent: TailEvent === TraceEvent,
      name: TailEvent.name,
      length: TailEvent.length,
      constructed: errorOf(() => new TailEvent('tail')),
      nativeCode: Function.prototype.toString
        .call(TailEvent)
        .includes('[native code]'),
    },
  };
  tailEvent = null;
  tailDescription = null;
  const key = `sw ${keyOf(event.events[0])}`;
  // waitUntil() takes a Promise, which an RPC call's result isn't.
  event.waitUntil(
    (async () => RECORDER.getByName('recorder').record(key, value))()
  );
});
