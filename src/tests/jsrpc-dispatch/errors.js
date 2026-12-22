// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// What the caller gets for a refusal: a TypeError of its own realm, marked
// as having come from the remote side.

import { ok, strictEqual } from 'node:assert';
import { RpcStub } from 'cloudflare:workers';
import { notAFunction, outcomeOf, rawPath } from 'helpers';
import { Target, makePlain } from 'fixtures';

async function caught(thunk) {
  try {
    await thunk();
  } catch (error) {
    return error;
  }
  throw new Error('expected a rejection');
}

export const refusalErrors = {
  async test(controller, env) {
    for (const [label, thunk] of [
      ['missing on an entrypoint', () => env.ENTRY.missing()],
      ['own on an RpcTarget', () => new RpcStub(new Target()).ownFn()],
      ['not a function', () => env.ENTRY.protoData()],
      [
        'reserved',
        () => rawPath(new RpcStub(new Target()), ['nested', 'constructor'])(),
      ],
    ]) {
      const error = await caught(thunk);
      strictEqual(Object.getPrototypeOf(error), TypeError.prototype, label);
      strictEqual(error.remote, true, label);
      ok(!Object.hasOwn(error, 'retryable'), label);
    }
  },
};

// Calling a stub itself sends an empty path, which calls the target. When the
// target is not a function, the error names the path as "(this)".
export const callingANonFunctionTarget = {
  async test(controller, env) {
    for (const [label, makeStub] of [
      ['RpcTarget', () => new RpcStub(new Target())],
      ['plain object', () => new RpcStub(makePlain())],
      ['pipelined plain result', () => env.FACTORY.plain()],
    ]) {
      const stub = makeStub();
      try {
        strictEqual(
          await outcomeOf(() => stub()),
          notAFunction('(this)'),
          label
        );
      } finally {
        stub[Symbol.dispose]();
      }
    }
  },
};
