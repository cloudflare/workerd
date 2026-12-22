// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// AbortSignal.any(): aborting a source fires the source's listeners, then
// the dependent signal's, with the source's reason.

import { deepStrictEqual } from 'node:assert';

export const dependentSignalFiresAfterItsSource = {
  test() {
    const a = new AbortController();
    const b = new AbortController();
    const any = AbortSignal.any([a.signal, b.signal]);
    const log = [];
    a.signal.addEventListener('abort', () => log.push('a'));
    any.addEventListener('abort', (event) =>
      log.push(['any', event.target === any, any.reason])
    );
    b.signal.addEventListener('abort', () => log.push('b'));
    a.abort('why');
    b.abort();
    deepStrictEqual(log, ['a', ['any', true, 'why'], 'b']);
  },
};
