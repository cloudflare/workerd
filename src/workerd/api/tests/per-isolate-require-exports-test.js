// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// A bootstrap script can load after user code has run: MessageChannel loads
// at the first read of the global. Its `module.exports` must be an own data
// property, so that neither creating it, the script's assignment to it, nor
// the read of the exports reaches an accessor on Object.prototype.

const kPolluted = { MessageChannel: 'polluted', MessagePort: 'polluted' };
const accessorCalls = [];

Object.defineProperty(Object.prototype, 'exports', {
  get() {
    accessorCalls.push('get');
    return kPolluted;
  },
  set() {
    accessorCalls.push('set');
  },
  configurable: true,
});
let firstRead;
try {
  firstRead = globalThis.MessageChannel;
} finally {
  delete Object.prototype.exports;
}

export const exportsIgnoresObjectPrototype = {
  async test() {
    const { deepStrictEqual, strictEqual } = await import('node:assert');
    deepStrictEqual(accessorCalls, []);
    strictEqual(typeof firstRead, 'function');
    strictEqual(firstRead, MessageChannel);
    const { port1, port2 } = new MessageChannel();
    strictEqual(port1 instanceof MessagePort, true);
    port1.close();
    port2.close();
  },
};
