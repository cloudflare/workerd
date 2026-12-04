// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0
import assert from 'node:assert';

// Keeps results reachable and undisposed, so that only the runtime can let
// the forwarder's invocation end.
const held = [];

// Polls the tail worker until it reports the forwarder's invocation of `method`.
async function assertForwarderSucceeded(env, method) {
  for (let i = 0; i < 1000; i++) {
    const result = await env.RESULTS.outcome(method);
    if (result !== undefined) {
      assert.deepStrictEqual(result, { outcome: 'ok', exceptions: [] });
      return;
    }
    await scheduler.wait(10);
  }
  assert.fail(`no tail event for ${method}`);
}

export const forwardedPlainResultEndsCall = {
  async test(ctrl, env) {
    const result = await env.FORWARDER.forwardPlain('plain');
    held.push(result);
    assert.strictEqual(result.key, 'plain');
    await assertForwarderSucceeded(env, 'forwardPlain');
  },
};

export const forwardedPlainPromiseEndsCall = {
  async test(ctrl, env) {
    const result = await env.FORWARDER.forwardPlainPromise('plain-promise');
    held.push(result);
    assert.strictEqual(result.key, 'plain');
    await assertForwarderSucceeded(env, 'forwardPlainPromise');
  },
};

// The stub is a capability of its own. It keeps the source's Counter alive
// until the caller disposes the result, with no disposer passed on for it.
export const forwardedStubStaysUsable = {
  async test(ctrl, env) {
    const source = env.SOURCE.getByName('stub');
    const result = await env.FORWARDER.forwardWithStub('stub');
    assert.strictEqual(await result.counter.increment(), 1);
    assert.strictEqual(await result.counter.increment(), 2);
    assert.strictEqual(await source.wasCounterDisposed(), false);

    result[Symbol.dispose]();
    await assertForwarderSucceeded(env, 'forwardWithStub');
    for (let i = 0; !(await source.wasCounterDisposed()); i++) {
      assert.ok(i < 1000, "the source's Counter was never disposed");
      await scheduler.wait(10);
    }
  },
};

export const forwardedCalleeDisposerWaitsForCaller = {
  async test(ctrl, env) {
    const source = env.SOURCE.getByName('disposer');
    const result = await env.FORWARDER.forwardWithDisposer('disposer');
    assert.strictEqual(result.key, 'disposable');
    assert.strictEqual(await source.wasDisposed(), false);

    result[Symbol.dispose]();
    await assertForwarderSucceeded(env, 'forwardWithDisposer');
    for (let i = 0; !(await source.wasDisposed()); i++) {
      assert.ok(i < 1000, "the source's disposer never ran");
      await scheduler.wait(10);
    }
  },
};
