// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// The events the runtime fires at the global scope reach its listeners:
// reportError()'s ErrorEvent, which is not cancelable, and the
// unhandledrejection PromiseRejectionEvent.

import { deepStrictEqual } from 'node:assert';

export const reportErrorReachesTheListeners = {
  test() {
    const error = new Error('reported');
    const log = [];
    const listener = function (event) {
      log.push([
        this === globalThis,
        event.type,
        event instanceof ErrorEvent,
        event.error === error,
        event.message,
        event.cancelable,
      ]);
    };
    addEventListener('error', listener);
    try {
      reportError(error);
    } finally {
      removeEventListener('error', listener);
    }
    deepStrictEqual(log, [
      [true, 'error', true, true, 'Uncaught Error: reported', false],
    ]);
  },
};

export const unhandledRejectionReachesTheListeners = {
  async test() {
    const { promise: received, resolve } = Promise.withResolvers();
    const listener = (event) => {
      event.preventDefault();
      resolve(event);
    };
    addEventListener('unhandledrejection', listener);
    try {
      const reason = new Error('rejected');
      const rejected = Promise.reject(reason);
      const event = await received;
      deepStrictEqual(
        [
          event.type,
          event instanceof PromiseRejectionEvent,
          event.reason === reason,
          event.promise === rejected,
          event.target === globalThis,
        ],
        ['unhandledrejection', true, true, true, true]
      );
      rejected.catch(() => {});
    } finally {
      removeEventListener('unhandledrejection', listener);
    }
  },
};
