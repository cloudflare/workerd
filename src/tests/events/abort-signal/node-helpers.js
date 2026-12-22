// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// The node:events and node:util helpers that take a signal, and those that
// take an EventTarget, which treat a signal as one on both implementations.
// workerd's EventTarget does not expose its listeners to them.

import { deepStrictEqual, rejects, strictEqual } from 'node:assert';
import {
  addAbortListener,
  getEventListeners,
  getMaxListeners,
  listenerCount,
  once,
  setMaxListeners,
} from 'node:events';
import { aborted } from 'node:util';

export const addAbortListenerRunsOnAbort = {
  test() {
    const controller = new AbortController();
    const log = [];
    addAbortListener(controller.signal, () => log.push('kept'));
    const disposed = addAbortListener(controller.signal, () =>
      log.push('disposed')
    );
    disposed[Symbol.dispose]();
    controller.abort();
    deepStrictEqual(log, ['kept']);
  },
};

export const onceRejectsOnAbort = {
  async test() {
    const controller = new AbortController();
    const promise = once(new EventTarget(), 'x', { signal: controller.signal });
    controller.abort();
    await rejects(promise, { name: 'AbortError' });
  },
};

export const utilAbortedResolvesOnAbort = {
  async test() {
    const controller = new AbortController();
    const promise = aborted(controller.signal, {});
    controller.abort();
    await promise;
  },
};

export const listenersAreNotExposed = {
  test() {
    const { signal } = new AbortController();
    signal.addEventListener('abort', () => {});
    strictEqual(listenerCount(signal, 'abort'), 0);
    deepStrictEqual(getEventListeners(signal, 'abort'), []);
    setMaxListeners(3, signal);
    strictEqual(getMaxListeners(signal), 3);
  },
};
