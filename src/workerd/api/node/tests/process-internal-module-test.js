// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

import { strictEqual, throws } from 'node:assert';
import { getInternalModule } from 'test:process-internal';

export const allowlistedModulesResolve = {
  test() {
    const internalProcess = getInternalModule('node-internal:internal_process');
    strictEqual(typeof internalProcess.emitWarning, 'function');

    const stdio = getInternalModule('node-internal:internal_process_stdio');
    strictEqual(stdio.stdin.fd, 0);
    strictEqual(stdio.stdout.fd, 1);
    strictEqual(stdio.stderr.fd, 2);

    const validators = getInternalModule('node-internal:validators');
    strictEqual(typeof validators.validateFunction, 'function');
  },
};

export const nonAllowlistedModulesThrowTypeError = {
  test() {
    const disallowed = [
      'internal:unsafe-eval',
      'node-internal:util',
      'node-internal:process',
      'node-internal:public_process',
      'cloudflare-internal:env',
      'cloudflare-internal:filesystem',
      'node:fs',
      '',
      'node-internal:validators/../util',
    ];

    for (const specifier of disallowed) {
      throws(() => getInternalModule(specifier), {
        name: 'TypeError',
        message: `Disallowed internal module: ${specifier}`,
      });
    }
  },
};
