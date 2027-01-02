// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// AbortSignal.timeout(): its argument, which JSG converts with ToNumber,
// and the signal it makes, which aborts with a TimeoutError once the delay
// has passed.

import { deepStrictEqual, ok, strictEqual, throws } from 'node:assert';
import { aborted } from 'helpers';

export const timeoutConvertsANumber = {
  test() {
    throws(() => AbortSignal.timeout(), {
      name: 'TypeError',
      message:
        "Failed to execute 'timeout' on 'AbortSignal': parameter 1 is not " +
        "of type 'number'.",
    });
    throws(() => AbortSignal.timeout(1n), {
      name: 'TypeError',
      message: 'Cannot convert a BigInt value to a number',
    });
    throws(() => AbortSignal.timeout(Symbol()), {
      name: 'TypeError',
      message: 'Cannot convert a Symbol value to a number',
    });
    const log = [];
    AbortSignal.timeout({
      valueOf() {
        log.push('valueOf');
        return 1e9;
      },
    });
    deepStrictEqual(log, ['valueOf']);
    // Anything else makes a signal that has not aborted yet.
    for (const delay of [
      undefined,
      null,
      true,
      'abc',
      '10',
      {},
      -1,
      NaN,
      Infinity,
      2 ** 53,
      1e300,
    ]) {
      strictEqual(AbortSignal.timeout(delay).aborted, false, String(delay));
    }
  },
};

export const timeoutAbortsWithATimeoutError = {
  async test() {
    const signal = AbortSignal.timeout(1);
    let seen;
    signal.addEventListener('abort', (event) => {
      seen = { isTrusted: event.isTrusted, aborted: signal.aborted };
    });
    await aborted(signal);
    deepStrictEqual(seen, { isTrusted: true, aborted: true });
    const { reason } = signal;
    ok(reason instanceof DOMException);
    strictEqual(reason.name, 'TimeoutError');
    strictEqual(reason.message, 'The operation was aborted due to timeout');
    strictEqual(reason.code, 23);
    deepStrictEqual(Object.getOwnPropertyNames(reason), ['stack', 'retryable']);
  },
};

// A delay that is not a positive number fires as soon as a timer can.
export const timeoutOfNothingFiresSoon = {
  async test() {
    await aborted(AbortSignal.timeout(-5));
    await aborted(AbortSignal.timeout(NaN));
    await aborted(AbortSignal.timeout('abc'));
  },
};
