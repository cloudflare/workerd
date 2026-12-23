// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0
import { rejects, strictEqual } from 'node:assert';
import events, {
  EventEmitter,
  getMaxListeners,
  setMaxListeners,
} from 'node:events';

// Ported from Node.js test/parallel/test-events-listener-count-with-listener.js
export const listenerCountWithListener = {
  test() {
    const ee = new EventEmitter();
    const handler = () => {};
    const other = () => {};
    const once = () => {};

    strictEqual(ee.listenerCount('event'), 0);
    strictEqual(ee.listenerCount('event', handler), 0);
    strictEqual(ee.listenerCount('event', once), 0);

    // A single listener is stored as a bare function.
    ee.on('event', handler);
    strictEqual(ee.listenerCount('event'), 1);
    strictEqual(ee.listenerCount('event', handler), 1);
    strictEqual(ee.listenerCount('event', other), 0);
    strictEqual(ee.listenerCount('event', once), 0);

    // `once` listeners are wrapped, and the wrapper must still match.
    ee.once('event', once);
    strictEqual(ee.listenerCount('event'), 2);
    strictEqual(ee.listenerCount('event', handler), 1);
    strictEqual(ee.listenerCount('event', once), 1);
    strictEqual(ee.listenerCount('event', other), 0);

    ee.on('event', handler);
    strictEqual(ee.listenerCount('event'), 3);
    strictEqual(ee.listenerCount('event', handler), 2);

    ee.prependOnceListener('event', once);
    strictEqual(ee.listenerCount('event'), 4);
    strictEqual(ee.listenerCount('event', once), 2);

    // A null or undefined listener counts every listener.
    strictEqual(ee.listenerCount('event', undefined), 4);
    strictEqual(ee.listenerCount('event', null), 4);

    // A bare `once` wrapper stored as the only listener.
    const ee2 = new EventEmitter();
    ee2.once('event', once);
    strictEqual(ee2.listenerCount('event', once), 1);
    strictEqual(ee2.listenerCount('event', handler), 0);

    ee.removeAllListeners('event');
    strictEqual(ee.listenerCount('event', handler), 0);
  },
};

// Ported from Node.js test/parallel/test-events-getmaxlisteners.js
export const getMaxListenersOfEmitterAndEventTarget = {
  test() {
    const emitter = new EventEmitter();
    strictEqual(getMaxListeners(emitter), events.defaultMaxListeners);
    setMaxListeners(101, emitter);
    strictEqual(getMaxListeners(emitter), 101);
    strictEqual(emitter.getMaxListeners(), 101);

    const eventTarget = new EventTarget();
    strictEqual(getMaxListeners(eventTarget), events.defaultMaxListeners);
    setMaxListeners(101, eventTarget);
    strictEqual(getMaxListeners(eventTarget), 101);
    strictEqual(EventEmitter.getMaxListeners(eventTarget), 101);

    // A limit set on one EventTarget doesn't leak into another.
    strictEqual(getMaxListeners(new EventTarget()), events.defaultMaxListeners);
  },
};

// Wraps target's add/removeEventListener to track which listeners are still registered.
function trackListeners(target) {
  const live = new Set();
  const add = target.addEventListener.bind(target);
  const remove = target.removeEventListener.bind(target);
  target.addEventListener = (type, listener, options) => {
    live.add(listener);
    add(type, listener, options);
  };
  target.removeEventListener = (type, listener, options) => {
    live.delete(listener);
    remove(type, listener, options);
  };
  return live;
}

export const onceRemovesAbortListener = {
  async test() {
    const ee = new EventEmitter();
    const ac = new AbortController();
    const live = trackListeners(ac.signal);
    const promise = events.once(ee, 'foo', { signal: ac.signal });
    strictEqual(live.size, 1);
    ee.emit('foo');
    await promise;
    strictEqual(live.size, 0);
  },
};

export const onceRemovesEventTargetListener = {
  async test() {
    const et = new EventTarget();
    const live = trackListeners(et);
    const ac = new AbortController();
    const promise = events.once(et, 'foo', { signal: ac.signal });
    strictEqual(live.size, 1);
    ac.abort();
    await rejects(promise, { name: 'AbortError' });
    strictEqual(live.size, 0);
  },
};

export const onRemovesEventTargetListeners = {
  async test() {
    const et = new EventTarget();
    const live = trackListeners(et);
    const ac = new AbortController();
    const signalLive = trackListeners(ac.signal);
    const iterator = events.on(et, 'foo', { signal: ac.signal });
    strictEqual(live.size, 1);
    strictEqual(signalLive.size, 1);
    await iterator.return();
    strictEqual(live.size, 0);
    strictEqual(signalLive.size, 0);

    // The same once the signal aborts the iterator.
    const aborted = events.on(et, 'foo', { signal: ac.signal });
    strictEqual(live.size, 1);
    ac.abort();
    await rejects(aborted.next(), { name: 'AbortError' });
    strictEqual(live.size, 0);
    strictEqual(signalLive.size, 0);
  },
};
