// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// The timestamps of a trace, which --predictable sets to 0 in the rest of
// the suite: each is a number of milliseconds since the epoch.

import { ok } from 'node:assert';
import { producerKey, recorder } from 'harness';

export { collector as default, Recorder } from 'harness';

const kRoutes = ['logs', 'throw-error', 'diagnostics'];

// Close enough to now to be milliseconds since the epoch, not seconds or
// microseconds.
function assertNow(value, what) {
  ok(typeof value === 'number', `${what}: ${value}`);
  ok(Math.abs(value - Date.now()) < 60 * 60 * 1000, `${what}: ${value}`);
}

export const timestamps = {
  async test(controller, env) {
    for (const route of kRoutes) {
      await env.PRODUCER.fetch(`http://producer/${route}`)
        .then((response) => response.text())
        .catch(() => {});
    }
    // The records of the routes' traces. The producer's `custom` test
    // entrypoint makes the only other one.
    const keys = kRoutes.map(producerKey);
    const known = [...keys, 'custom other'];
    for (const route of kRoutes) {
      const { values } = await recorder().find(keys, known, producerKey(route));
      assertNow(values.eventTimestamp, `${route} eventTimestamp`);
      const entries = [
        ...values.logs,
        ...values.exceptions,
        ...values.diagnosticsChannelEvents,
      ];
      ok(entries.length > 0, route);
      for (const entry of entries) {
        assertNow(entry.timestamp, `${route} timestamp`);
      }
    }
  },
};
