// Copyright (c) 2017-2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

import { type TestRunnerConfig } from 'harness/harness';

export default {
  'atomics-wait-async.https.any.js': {
    comment:
      'A pending Atomics.waitAsync() timeout does not keep the request alive, so workerd cancels it as hung; the notification case also needs Worker, which is not implemented in workerd',
    disabledTests: true,
  },
  'requires-failure.https.any.js': {},
  'requires-success.any.js': {
    comment:
      'Checks that a dedicated or shared worker can block; Atomics.wait() throws a TypeError in workerd, as it does on the main thread of a browser',
    expectedFailures: ['[[CanBlock]] in a ServiceWorkerGlobalScope'],
  },
} satisfies TestRunnerConfig;
