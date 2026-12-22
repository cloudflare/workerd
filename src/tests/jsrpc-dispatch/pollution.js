// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Properties a Worker adds to Object.prototype. A plain object target never
// looks at inherited properties. A class instance's lookup reads the name on
// the instance and again on Object.prototype, running an accessor there
// twice, and compares the two values by identity.

import { deepStrictEqual } from 'node:assert';
import { RpcStub } from 'cloudflare:workers';
import { checkTable, notImplemented, value } from 'helpers';
import { Target, makePlain } from 'fixtures';

export const objectPrototypePollution = {
  async test() {
    const receivers = [];
    Object.defineProperty(Object.prototype, 'pollutedGetter', {
      get() {
        receivers.push(this);
        // A new function each time, so the two reads differ.
        return () => 'pollutedGetter';
      },
      configurable: true,
    });
    Object.defineProperty(Object.prototype, 'pollutedFn', {
      value: () => 'pollutedFn',
      writable: true,
      configurable: true,
    });
    try {
      const target = new Target();
      await checkTable('RpcTarget', () => new RpcStub(target), [
        [['pollutedFn'], 'call', notImplemented('pollutedFn')],
        // Pinned oddity 5 (bug?) in AGENTS.md.
        [['pollutedGetter'], 'call', value('pollutedGetter')],
      ]);
      deepStrictEqual(receivers, [target, Object.prototype]);

      receivers.length = 0;
      await checkTable('plain object', () => new RpcStub(makePlain()), [
        [['pollutedFn'], 'call', notImplemented('pollutedFn')],
        [['pollutedGetter'], 'call', notImplemented('pollutedGetter')],
      ]);
      deepStrictEqual(receivers, []);
    } finally {
      delete Object.prototype.pollutedGetter;
      delete Object.prototype.pollutedFn;
    }
  },
};
