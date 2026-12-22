// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// A listener of the global that throws during dispatchEvent(): the
// exception is reported, as an 'error' event at the global, and the
// dispatch carries on.

import { deepStrictEqual } from 'node:assert';

export const listenerExceptionIsReportedToTheGlobal = {
  test() {
    const error = new Error('global listener');
    const log = [];
    const onError = (event) => {
      log.push([
        'reported',
        event.error === error,
        event instanceof ErrorEvent,
        event.target === globalThis,
      ]);
      event.preventDefault();
    };
    const thrower = () => {
      throw error;
    };
    const after = () => log.push('after');
    addEventListener('error', onError);
    addEventListener('global-throws', thrower);
    addEventListener('global-throws', after);
    try {
      dispatchEvent(new Event('global-throws'));
    } finally {
      removeEventListener('error', onError);
      removeEventListener('global-throws', thrower);
      removeEventListener('global-throws', after);
    }
    deepStrictEqual(log, [['reported', true, true, true], 'after']);
  },
};
