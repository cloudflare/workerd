// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0
import assert from 'node:assert';
import hintsModule from 'compilation-hints';

// Without the WASM_COMPILATION_PRIORITY_HINTS autogate, V8 ignores the compilation-priority
// section, and a hinted function compiles on its first call like any other.
export const hintsAreIgnoredWithoutTheAutogate = {
  async test() {
    const { exports } = new WebAssembly.Instance(hintsModule);
    // The config passes --allow-natives-syntax.
    assert.ok(%IsUncompiledWasmFunction(exports.hinted));
    assert.ok(%IsUncompiledWasmFunction(exports.lazy));
    assert.strictEqual(exports.hinted(), 1);
    assert.ok(!%IsUncompiledWasmFunction(exports.hinted));
  },
};
