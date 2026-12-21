// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0
import { ok, strictEqual } from 'assert';

// Caller and callee run with different error serialization flags. Each case is a call that
// rejects with an error the callee threw.
const CASES = [
  { message: 'boom', code: 'E_BOOM', call: (env) => env.RPC.foo(null) },
  {
    message: 'bork',
    code: 'E_BORK',
    async call(env) {
      const bar = await env.RPC.bar(null);
      const baz = await bar.baz(null);
      await baz.qux(null);
    },
  },
  { message: 'bang', code: 'E_BANG', call: (env) => env.RPC.xyz(null) },
];

async function catchError(env, call) {
  try {
    await call(env);
  } catch (e) {
    return e;
  }
  throw new Error('Expected error not thrown');
}

// Whichever side is enhanced, a thrown error must not carry the callee's stack frames into the
// caller.
export const thrownErrorsDoNotLeakCalleeStack = {
  async test(_, env) {
    for (const { message, call } of CASES) {
      const e = await catchError(env, call);
      strictEqual(e.message, message);
      const stack = String(e.stack ?? '');
      ok(
        !stack.includes(env.CALLEE_MODULE),
        `caller received the callee's stack frames:\n${stack}`
      );
    }
  },
};

// The flag governs only how errors are written: the caller receives the own properties of an
// error thrown by an enhanced callee whatever its own flag, and never those of an error thrown by
// a legacy callee.
export const thrownErrorsCarryOwnPropertiesOnlyFromEnhancedCallee = {
  async test(_, env) {
    for (const { message, code, call } of CASES) {
      const e = await catchError(env, call);
      strictEqual(e.message, message);
      strictEqual(e.code, env.CALLEE_ENHANCED ? code : undefined);
    }
  },
};
