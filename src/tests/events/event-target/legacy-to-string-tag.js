// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Without set_tostring_tag, EventTarget has no Symbol.toStringTag.

import { strictEqual } from 'node:assert';

export const legacyNoToStringTag = {
  test() {
    strictEqual(
      Object.hasOwn(EventTarget.prototype, Symbol.toStringTag),
      false
    );
    strictEqual(
      Object.prototype.toString.call(new EventTarget()),
      '[object Object]'
    );
  },
};
