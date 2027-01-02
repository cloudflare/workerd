// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// The onopen, onmessage, onclose and onerror event handler attributes: null
// until assigned, then the value assigned while it is an object; anything
// else clears them.

import { strictEqual } from 'node:assert';

export const handlerAttributesReturnWhatWasAssigned = {
  test() {
    const [ws] = Object.values(new WebSocketPair());
    for (const name of ['onopen', 'onmessage', 'onclose', 'onerror']) {
      strictEqual(ws[name], null, name);
      const handler = () => {};
      ws[name] = handler;
      strictEqual(ws[name], handler, name);
      ws[name] = 'text';
      strictEqual(ws[name], null, name);
    }
  },
};
