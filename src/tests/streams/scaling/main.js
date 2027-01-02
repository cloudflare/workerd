// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Entry point for the queue scaling suite. Every test is re-exported by
// name; a name collision between modules is a load-time SyntaxError, not
// a silently dropped test.

// This module itself, to find its test cases (see the end of the file).
import * as cases from 'main';

export {
  backlogReadScalesLinearly,
  teeBacklogReadScalesLinearly,
  pendingReadsScaleLinearly,
} from 'readable';

export {
  byobFillsOverBacklogScaleLinearly,
  pendingByobReadsScaleLinearly,
} from 'readable-byte';

export { unawaitedWritesScaleLinearly } from 'writable';

export { identityUnawaitedWritesScaleLinearly } from 'identity';

// Each case runs a full 80k-160k entry scaling measurement (~6-21 s under
// arm64 debug + @all-autogates), so Bazel runs the cases in shards
// (`shard_count`). A shard runs every TEST_TOTAL_SHARDS-th case in name
// order, starting at its TEST_SHARD_INDEX-th; the others pass at once.
const shardCases = Object.entries(cases)
  .filter(([, value]) => typeof value?.test === 'function')
  .sort(([a], [b]) => (a < b ? -1 : a > b ? 1 : 0));
for (const [index, [, testCase]] of shardCases.entries()) {
  const runCase = testCase.test;
  testCase.test = async function (ctrl, env, ctx) {
    const shards = Number(env.TEST_TOTAL_SHARDS ?? 1);
    const shard = Number(env.TEST_SHARD_INDEX ?? 0);
    if (index % shards === shard) {
      await runCase.call(this, ctrl, env, ctx);
    }
  };
}
