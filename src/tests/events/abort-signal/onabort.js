// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// The onabort event handler attribute: any object activates it, in the
// listener list at the place of its first activation, kept across
// reassignment; anything else deactivates it, and a later activation takes
// a new place at the end. Only a callable value is called. Its exceptions
// are reported like a listener's.

import { deepStrictEqual, strictEqual } from 'node:assert';

export const onabortReturnsWhatWasAssigned = {
  test() {
    const { signal } = new AbortController();
    strictEqual(signal.onabort, null);
    const handler = () => {};
    signal.onabort = handler;
    strictEqual(signal.onabort, handler);
    const object = {};
    signal.onabort = object;
    strictEqual(signal.onabort, object);
    signal.onabort = 1;
    strictEqual(signal.onabort, null);
    signal.onabort = handler;
    signal.onabort = undefined;
    strictEqual(signal.onabort, null);
  },
};

export const onabortKeepsItsPlace = {
  test() {
    const { signal } = new AbortController();
    const log = [];
    signal.addEventListener('abort', () => log.push('first'));
    signal.onabort = () => log.push('a');
    signal.addEventListener('abort', () => log.push('last'));
    signal.onabort = () => log.push('b');
    signal.dispatchEvent(new Event('abort'));
    signal.onabort = null;
    signal.onabort = () => log.push('c');
    signal.dispatchEvent(new Event('abort'));
    deepStrictEqual(log, ['first', 'b', 'last', 'first', 'last', 'c']);
  },
};

// A listener of the dispatch under way that clears and sets onabort again
// leaves out the old handler, and the new one, whose listener is not the one
// the dispatch gathered.
export const onabortReplacedDuringTheDispatch = {
  test() {
    const { signal } = new AbortController();
    const log = [];
    const replace = () => {
      signal.onabort = null;
      signal.onabort = () => log.push('new');
    };
    signal.addEventListener('abort', replace, { once: true });
    signal.onabort = () => log.push('old');
    signal.dispatchEvent(new Event('abort'));
    deepStrictEqual(log, []);
    signal.dispatchEvent(new Event('abort'));
    deepStrictEqual(log, ['new']);
  },
};

export const onlyACallableIsCalled = {
  test() {
    const { signal } = new AbortController();
    const log = [];
    signal.onabort = {
      handleEvent() {
        log.push('handleEvent');
      },
    };
    signal.addEventListener('abort', () => log.push('listener'));
    signal.dispatchEvent(new Event('abort'));
    deepStrictEqual(log, ['listener']);
  },
};

export const onabortExceptionIsReported = {
  test() {
    const controller = new AbortController();
    const error = new Error('onabort');
    const log = [];
    const onError = (event) => {
      log.push(['reported', event.error === error]);
      event.preventDefault();
    };
    globalThis.addEventListener('error', onError);
    try {
      controller.signal.onabort = () => {
        throw error;
      };
      controller.signal.addEventListener('abort', () => log.push('after'));
      controller.abort();
    } finally {
      globalThis.removeEventListener('error', onError);
    }
    deepStrictEqual(log, [['reported', true], 'after']);
  },
};
