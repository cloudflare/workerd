// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Without spec_compliant_dispatch_exceptions, the first listener exception
// ends the dispatch, and dispatchEvent() throws it. It is not reported, and
// the event can be dispatched again.

import { deepStrictEqual, strictEqual, throws } from 'node:assert';

export const legacyFirstExceptionPropagates = {
  test() {
    const target = new EventTarget();
    const error = new Error('first');
    const log = [];
    const reported = (e) => {
      log.push('reported');
      e.preventDefault();
    };
    target.addEventListener('x', () => {
      log.push('a');
      throw error;
    });
    target.addEventListener('x', () => log.push('b'));
    const event = new Event('x');
    addEventListener('error', reported);
    try {
      throws(
        () => target.dispatchEvent(event),
        (e) => e === error
      );
    } finally {
      removeEventListener('error', reported);
    }
    deepStrictEqual(log, ['a']);
    strictEqual(event.eventPhase, Event.NONE);
    strictEqual(new EventTarget().dispatchEvent(event), true);
  },
};

// AbortSignal's abort steps dispatch 'abort' as the runtime does: the first
// listener exception propagates out of abort(), and the signal is left with
// no listeners even so.
export const legacyAbortListenerExceptionPropagates = {
  test() {
    const controller = new AbortController();
    const error = new Error('abort');
    const log = [];
    controller.signal.addEventListener('abort', () => {
      log.push('a');
      throw error;
    });
    controller.signal.addEventListener('abort', () => log.push('b'));
    throws(
      () => controller.abort(),
      (e) => e === error
    );
    controller.signal.dispatchEvent(new Event('abort'));
    deepStrictEqual(log, ['a']);
  },
};
