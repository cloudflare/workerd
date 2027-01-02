// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// The 'abort' event the abort steps fire: once, to the listeners in
// registration order with the onabort attribute in its place, as an Event
// whose target is the signal, after the signal is marked aborted. The steps
// then remove every listener. An 'abort' that user code dispatches is an
// ordinary dispatch, which aborts nothing.

import { deepStrictEqual, strictEqual } from 'node:assert';

export const abortFiresTheListenersOnce = {
  test() {
    const controller = new AbortController();
    const { signal } = controller;
    const log = [];
    signal.addEventListener('abort', function (event) {
      log.push([
        this === signal,
        event.type,
        event instanceof Event,
        event.target === signal,
        event.currentTarget === signal,
        event.cancelable,
        signal.aborted,
      ]);
    });
    signal.onabort = () => log.push('onabort');
    signal.addEventListener('abort', {
      handleEvent() {
        log.push('object');
      },
    });
    controller.abort();
    controller.abort();
    deepStrictEqual(log, [
      [true, 'abort', true, true, true, false, true],
      'onabort',
      'object',
    ]);
  },
};

export const listenersAreRemovedAfterAbort = {
  test() {
    const controller = new AbortController();
    const { signal } = controller;
    const log = [];
    const onabort = () => log.push('onabort');
    signal.addEventListener('abort', () => log.push('listener'));
    signal.onabort = onabort;
    controller.abort();
    signal.dispatchEvent(new Event('abort'));
    deepStrictEqual(log, ['listener', 'onabort']);
    // The attribute keeps its value, but no longer has a listener.
    strictEqual(signal.onabort, onabort);
    // A listener added afterwards is called by a later dispatch.
    signal.addEventListener('abort', () => log.push('late'));
    signal.dispatchEvent(new Event('abort'));
    deepStrictEqual(log, ['listener', 'onabort', 'late']);
  },
};

export const dispatchingAbortDoesNotAbort = {
  test() {
    const controller = new AbortController();
    let calls = 0;
    controller.signal.addEventListener('abort', () => calls++);
    strictEqual(controller.signal.dispatchEvent(new Event('abort')), true);
    strictEqual(calls, 1);
    strictEqual(controller.signal.aborted, false);
    controller.abort();
    strictEqual(calls, 2);
  },
};

export const timeoutFiresTheListeners = {
  async test() {
    const signal = AbortSignal.timeout(1);
    const event = await new Promise((resolve) =>
      signal.addEventListener('abort', resolve)
    );
    strictEqual(event.target, signal);
    strictEqual(signal.reason.name, 'TimeoutError');
  },
};
