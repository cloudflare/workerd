// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Entry point for the jsrpc-dispatch suite: the targets the cell's bindings
// name, and the tests. Names are explicit (not `export *`) so a collision
// between modules is a load-time SyntaxError instead of a silently dropped
// test.

import { ok } from 'node:assert';
// This module itself, to find its test cases (see the end of the file).
import * as cases from 'main';

export { Entry, Actor, Legacy, Factory, functional } from 'fixtures';
export {
  workerEntrypointMembers,
  durableObjectMembers,
  legacyDurableObjectMembers,
  rpcTargetStubMembers,
  rpcTargetSubclassMembers,
  returnedRpcTargetMembers,
  pipelinedRpcTargetMembers,
} from 'class-members';
export {
  functionalEntrypoint,
  plainObjectStub,
  pipelinedPlainObject,
} from 'plain-objects';
export { functionStub } from 'functions';
export {
  nestedPathsFromEntrypoint,
  nestedPathsFromRpcTarget,
} from 'nested-paths';
export {
  protoName,
  protoNameValue,
  symbolAndIndexNames,
  indexNames,
  thenName,
} from 'names';
export {
  userCodeAtTargetCreation,
  thisOfAClassMethod,
  getters,
  thisOfANestedMethod,
  methodReadAsAProperty,
  thisOfOtherTargets,
  argumentsArrive,
  functionalArguments,
} from 'invocation';
export {
  proxyOfPlainObject,
  proxyOfRpcTarget,
  proxyOnThePath,
  proxyFakingItsPrototype,
} from 'proxies';
export { legacyDurableObject } from 'legacy';
export { refusalErrors, callingANonFunctionTarget } from 'errors';
export { pipelinedNonPipelinable, pipelinedServiceBinding } from 'pipelining';
export { objectPrototypePollution } from 'pollution';

// Bazel runs the cases in shards (`shard_count`). A shard runs every
// TEST_TOTAL_SHARDS-th case in name order, starting at its TEST_SHARD_INDEX-th;
// the others pass at once.
const shardCases = Object.entries(cases)
  .filter(([, value]) => typeof value?.test === 'function')
  .sort(([a], [b]) => (a < b ? -1 : a > b ? 1 : 0));
for (const [index, [, testCase]] of shardCases.entries()) {
  const runCase = testCase.test;
  testCase.test = async function (ctrl, env, ctx) {
    const total = env.TEST_TOTAL_SHARDS;
    const shardIndex = env.TEST_SHARD_INDEX;
    const hasTotal = total !== null && total !== undefined;
    const hasIndex = shardIndex !== null && shardIndex !== undefined;
    const shards = hasTotal ? Number(total) : 1;
    const shard = hasIndex ? Number(shardIndex) : 0;
    ok(
      hasTotal === hasIndex &&
        (!hasTotal || (total.trim() !== '' && shardIndex.trim() !== '')) &&
        Number.isInteger(shards) &&
        shards >= 1 &&
        Number.isInteger(shard) &&
        shard >= 0 &&
        shard < shards,
      `invalid shard ${shardIndex}/${total}`
    );
    if (index % shards === shard) {
      await runCase.call(this, ctrl, env, ctx);
    }
  };
}
