// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0
import { strictEqual } from 'node:assert';
import { withEnv } from 'cloudflare:workers';

// V8 attributes code made by an indirect eval() or by Function() to the innermost JavaScript
// frame, here withEnv() in the built-in module cloudflare:workers, and an import() in that code
// names that module as its referrer. The import must still resolve as the Worker's own would.

function outcome(promise) {
  return promise.then(
    () => 'resolved',
    () => 'rejected'
  );
}

// At the top level, where eval() is allowed.
const internalViaEval = outcome(
  withEnv({}, eval.bind(null, "import('node-internal:util')"))
);
const publicViaEval = outcome(
  withEnv({}, eval.bind(null, "import('node:assert')"))
);
const importInternal = withEnv(
  {},
  Function.bind(null, "return import('node-internal:util')")
);
const importPublic = withEnv(
  {},
  Function.bind(null, "return import('node:assert')")
);

export const evalFromBuiltin = {
  async test() {
    strictEqual(await publicViaEval, 'resolved');
    strictEqual(await internalViaEval, 'rejected');
  },
};

export const functionFromBuiltin = {
  async test() {
    strictEqual(await outcome(importPublic()), 'resolved');
    strictEqual(await outcome(importInternal()), 'rejected');
  },
};
