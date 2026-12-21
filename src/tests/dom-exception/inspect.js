// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// util.inspect(), which console.log() uses. A DOMException renders as Node
// renders its own.

import { strictEqual } from 'node:assert';
import { inspect } from 'node:util';
import { kLegacyCodes } from 'helpers';

export const inspectInstance = {
  test() {
    const error = new DOMException('m', 'AbortError');
    error.stack = 'AbortError: m\n    at somewhere';
    strictEqual(
      inspect(error),
      'DOMException [AbortError]: m\n    at somewhere'
    );
  },
};

export const inspectNested = {
  test() {
    const error = new DOMException('m', 'AbortError');
    error.stack = 'AbortError: m\n    at somewhere';
    strictEqual(
      inspect({ error }, { depth: 0 }),
      '{\n  error: DOMException [AbortError]: m\n      at somewhere\n}'
    );
  },
};

export const inspectPrototype = {
  test() {
    const constants = kLegacyCodes
      .map(([constant, value]) => `  ${constant}: ${value}`)
      .join(',\n');
    // The prototype is not a DOMException, so its brand-checked getters
    // throw, and inspect() renders it as an object.
    const accessors =
      '  name: [Getter],\n  message: [Getter],\n  code: [Getter],\n';
    strictEqual(
      inspect(DOMException.prototype),
      `[object DOMException] {\n${accessors}${constants}\n}`
    );
  },
};
