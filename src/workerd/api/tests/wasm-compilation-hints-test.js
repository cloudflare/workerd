// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0
import assert from 'node:assert';
import hintsModule from 'compilation-hints';
import optimizeModule from 'compilation-hints-optimize';
import unorderedModule from 'compilation-hints-unordered';
import outOfRangeModule from 'compilation-hints-out-of-range';

// The config passes --allow-natives-syntax.
function isUncompiled(f) {
  return %IsUncompiledWasmFunction(f);
}
function isLiftoff(f) {
  return %IsLiftoffFunction(f);
}
function isTurboFan(f) {
  return %IsTurboFanFunction(f);
}

// V8 compiles the functions the compilation-priority section lists with the module, and the
// others on their first call. A synchronous compile waits for the hinted functions' code.
export const hintedFunctionsCompileWithTheModule = {
  async test() {
    const { exports } = new WebAssembly.Instance(hintsModule);
    assert.ok(isLiftoff(exports.hinted));
    assert.ok(isUncompiled(exports.lazy));
    assert.strictEqual(exports.hinted(), 1);
    assert.strictEqual(exports.lazy(), 2);
    assert.ok(!isUncompiled(exports.lazy));
  },
};

// An optimization priority is ignored: the hinted function gets Liftoff code only, and no
// TurboFan compile is queued for it.
export const optimizationPriorityIsIgnored = {
  async test() {
    const { exports } = new WebAssembly.Instance(optimizeModule);
    assert.ok(isLiftoff(exports.hinted));
    assert.ok(!isTurboFan(exports.hinted));
    assert.ok(isUncompiled(exports.lazy));
  },
};

// V8 drops a malformed section whole. The module still compiles, and every function compiles on
// its first call.
export const malformedSectionIsIgnored = {
  async test() {
    const { exports } = new WebAssembly.Instance(unorderedModule);
    assert.ok(isUncompiled(exports.hinted));
    assert.ok(isUncompiled(exports.lazy));
    assert.strictEqual(exports.hinted(), 1);
    assert.strictEqual(exports.lazy(), 2);
  },
};

// V8 skips an entry for a function the module doesn't have and applies the rest.
export const outOfRangeEntryIsSkipped = {
  async test() {
    const { exports } = new WebAssembly.Instance(outOfRangeModule);
    assert.ok(isLiftoff(exports.hinted));
    assert.ok(isUncompiled(exports.lazy));
    assert.strictEqual(exports.hinted(), 1);
    assert.strictEqual(exports.lazy(), 2);
  },
};
