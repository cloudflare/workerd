// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// util.inspect() of a signal and a controller: their attributes, in the
// order the flags give them, whether own properties or accessors of the
// prototype.

import { strictEqual } from 'node:assert';
import util from 'node:util';
import { gettersOnPrototype } from 'which-impl';

function signalText(aborted, reason) {
  return gettersOnPrototype
    ? `AbortSignal { aborted: ${aborted}, reason: ${reason}, onabort: null }`
    : `AbortSignal { reason: ${reason}, aborted: ${aborted}, onabort: null }`;
}

export const inspectSignal = {
  test() {
    strictEqual(
      util.inspect(new AbortController().signal),
      signalText(false, 'undefined')
    );
    strictEqual(util.inspect(AbortSignal.abort(1)), signalText(true, '1'));
    strictEqual(
      util.inspect(AbortSignal.any([AbortSignal.abort('why')])),
      signalText(true, "'why'")
    );
  },
};

export const inspectController = {
  test() {
    strictEqual(
      util.inspect(new AbortController()),
      `AbortController {\n  signal: ${signalText(false, 'undefined')}\n}`
    );
  },
};
