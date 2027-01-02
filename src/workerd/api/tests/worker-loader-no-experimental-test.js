// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Worker Loader in a Worker without the `experimental` compatibility flag, which can't pass
// `allowExperimental: true` to the Workers it loads.

import assert from 'node:assert';

function code(overrides) {
  return {
    compatibilityDate: '2025-01-01',
    mainModule: 'main.js',
    modules: {
      'main.js': 'export default { fetch() { return new Response("ok"); } }',
    },
    ...overrides,
  };
}

const NOT_ALLOWED =
  "'allowExperimental' is only allowed when the calling worker has the 'experimental' " +
  'compat flag set.';

export let allowExperimental = {
  async test(ctrl, env) {
    assert.throws(() => env.loader.load(code({ allowExperimental: true })), {
      name: 'Error',
      message: NOT_ALLOWED,
    });
    // Before the check that streamingTails needs allowExperimental.
    assert.throws(
      () =>
        env.loader.load(code({ allowExperimental: true, streamingTails: [] })),
      { name: 'Error', message: NOT_ALLOWED }
    );
    const worker = env.loader.load(code({ allowExperimental: false }));
    const response = await worker.getEntrypoint().fetch('http://x/');
    assert.strictEqual(await response.text(), 'ok');
  },
};
