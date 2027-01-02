// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// A Durable Object class that extends nothing accepts RPC only under the
// experimental js_rpc flag. Without it every call and property read is
// refused, before the name is looked at, so even reserved names get this
// error. With it, class-members.js runs the class rows against it.

import { strictEqual } from 'node:assert';
import { checkTable, value } from 'helpers';
import { jsRpcFlag } from 'which-impl';

const kNoRpc =
  'TypeError: The receiving Durable Object does not support RPC, because its class was not ' +
  'declared with `extends DurableObject`. In order to enable RPC, make sure your class ' +
  'extends the special class `DurableObject`, which can be imported from the module ' +
  '"cloudflare:workers".';

export const legacyDurableObject = {
  async test(controller, env) {
    const id = env.LEGACY.idFromName('legacy');
    if (jsRpcFlag) {
      await checkTable('js_rpc', () => env.LEGACY.get(id), [
        [['method'], 'call', value('method')],
      ]);
      return;
    }
    await checkTable('no js_rpc', () => env.LEGACY.get(id), [
      [['method'], 'call', kNoRpc],
      [['method'], 'get', kNoRpc],
      [['missing'], 'call', kNoRpc],
      [['constructor'], 'call', kNoRpc],
      [['fetch'], 'call', kNoRpc],
    ]);
    // fetch() is not RPC, and still works.
    const response = await env.LEGACY.get(id).fetch('http://x/');
    strictEqual(await response.text(), 'fetch');
  },
};
