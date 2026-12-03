// Copyright (c) 2017-2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

import { type TestRunnerConfig } from 'harness/harness';

const CLEANUP_SOME =
  'FinalizationRegistry.prototype.cleanupSome is a Stage 2 proposal that V8 does not implement';

const ONE_CHANCE =
  'cleanupCallback has only one optional chance to be called for a GC that cleans up a registered target.';

export default {
  'cleanup-prevented-with-reference.optional.any.js': {
    comment: CLEANUP_SOME,
    expectedFailures: [ONE_CHANCE],
  },
  'cleanup-prevented-with-unregister.optional.any.js': {
    comment: CLEANUP_SOME,
    expectedFailures: ['Cleanup might be prevented with an unregister usage'],
  },
  'finalizationregistry-cleanupCallback-gets-a-microtask.optional.any.js': {},
  'finalizationregistry-cleanupCallback-throws-onerror-interaction.optional.window.js':
    {
      comment: 'Sets window.onerror, and there is no window in workerd',
      expectedFailures: [
        'When called from HostCleanupFinalizationRegistry, if calling the callback throws an error, this will be caught within the RunJobs algorithm and reported to the host. HTML does not apply the RunJobs algorithm, but will also report the error, which may call window.onerror.',
      ],
    },
  'gc-has-one-chance-to-call-cleanupCallback-queueMicrotask.optional.any.js': {
    comment: CLEANUP_SOME,
    expectedFailures: [ONE_CHANCE],
  },
  'gc-has-one-chance-to-call-cleanupCallback-queueMicrotaskMutationObserver.optional.window.js':
    {
      comment: `${CLEANUP_SOME}, and MutationObserver is not implemented in workerd`,
      expectedFailures: [ONE_CHANCE],
    },
  'gc-has-one-chance-to-call-cleanupCallback.optional.any.js': {
    comment: CLEANUP_SOME,
    expectedFailures: [ONE_CHANCE],
  },
  'holdings-multiple-values.optional.any.js': {
    comment: CLEANUP_SOME,
    expectedFailures: [
      'Requires FinalizationRegistry.prototype.cleanupSome',
      '`undefined` as registered holding value',
      '`null` as registered holding value',
      '`""` as registered holding value',
      '`{}` as registered holding value',
      '`42` as registered holding value',
      '`true` as registered holding value',
      '`false` as registered holding value',
      '`Symbol(1)` as registered holding value',
    ],
  },
  'reentrancy.optional.any.js': {
    comment: CLEANUP_SOME,
    expectedFailures: [ONE_CHANCE],
  },
  'return-undefined-with-gc.optional.any.js': {
    comment: CLEANUP_SOME,
    expectedFailures: [
      'Return undefined regardless the result of CleanupFinalizationRegistry',
    ],
  },
  'unregister-cleaned-up-cell.optional.any.js': {
    comment: CLEANUP_SOME,
    expectedFailures: ['Cannot unregister a cell that has been cleaned up'],
  },
} satisfies TestRunnerConfig;
