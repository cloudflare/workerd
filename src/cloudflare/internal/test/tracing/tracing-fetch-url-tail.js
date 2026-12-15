// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

import assert from 'node:assert/strict';
import { createHierarchyAwareCollector } from 'instrumentation-test-helper';

const collector = createHierarchyAwareCollector();
export default { tailStream: collector.tailStream };

export const validate = {
  async test() {
    await collector.waitForCompletion();
    const spans = [...collector.state.spans.values()].filter(
      ({ name }) => name === 'fetch'
    );
    assert.deepEqual(
      spans.map((span) => span['url.full']).sort(),
      [
        '/relative?q=1#f',
        'http://origin/start?hop=1',
        'http://origin/middle?hop=2#middle-fragment',
        'http://other/final?hop=3#final-fragment',
        'http://origin/credentials',
        // The redirect's userinfo is not reported.
        'http://other/after-credentials',
        'http://origin/encoded',
        // The fragment is reported as the Location header encoded it.
        'http://origin/after-encoded#caf%C3%A9%20%25x',
        'http://origin/x#f',
      ].sort()
    );
    // Each span also reports the parts of its URL, unless the URL is relative.
    for (const span of spans) {
      const full = span['url.full'];
      const url = full.startsWith('http://') ? new URL(full) : undefined;
      assert.equal(span['url.scheme'], url?.protocol.slice(0, -1), full);
      assert.equal(span['server.address'], url?.hostname, full);
      assert.equal(span['server.port'], undefined, full);
      assert.equal(span['url.path'], url?.pathname, full);
      assert.equal(span['url.query'], url?.search.slice(1) || undefined, full);
    }
    assert.equal(spans.filter((span) => span['url.scheme']).length, 8);
    assert.ok(spans.every(({ closed }) => closed));
  },
};
