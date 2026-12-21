// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

import * as assert from 'node:assert';

// Legacy and new module registries differ only in error wording when a module
// is absent ('No such module "..."' vs 'Module not found: ...').
const missingUnsafeEvalError = {
  message:
    /^(No such module "internal:unsafe-eval"|Module not found: internal:unsafe-eval)/,
};

// internal:unsafe-eval is only registered when python_workers is enabled, so
// even an extension module cannot resolve it in a non-Python isolate.
export const test_extension_cannot_resolve_unsafe_eval_without_python_workers =
  {
    async test() {
      await assert.rejects(import('test:module'), missingUnsafeEvalError);
    },
  };

export const test_cannot_import_unsafe_eval = {
  async test() {
    await assert.rejects(
      import('internal:unsafe-eval'),
      missingUnsafeEvalError
    );
  },
};
