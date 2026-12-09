// Copyright (c) 2017-2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

import { type TestRunnerConfig } from 'harness/harness';

export default {
  'registry.any.js': {
    comment:
      'PerformanceObserver never calls its callback, so these tests never finish',
    disabledTests: [
      "'mark' entries should be observable",
      "'measure' entries should be observable",
    ],
  },
  'registry.window.js': {},
} satisfies TestRunnerConfig;
