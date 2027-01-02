// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// A Request passed over JS RPC is rebuilt by the receiving Worker with new Request(), under the
// receiver's upper_case_all_http_methods. A method kj doesn't list has no lowercase letters, so
// the receiver sees the method the sender had, with or without the flag. The config runs this
// module in two Workers, one without the flag and one with it. Only the OTHER_HTTP_METHODS
// autogate, on in the test's @all-autogates variant, lets a Worker make such a Request.

import { strictEqual, throws } from 'node:assert';
import { WorkerEntrypoint } from 'cloudflare:workers';
import unsafe from 'workerd:unsafe';

// A Worker can't read an autogate. The @all-autogates variant enables every gate, so the test
// gate stands in for OTHER_HTTP_METHODS.
const gateEnabled = unsafe.isTestAutogateEnabled();

export class MethodEcho extends WorkerEntrypoint {
  methodOf(request) {
    return request.method;
  }
}

export const rpc = {
  async test(ctrl, env) {
    const request = () =>
      new Request('http://example.org', { method: 'BLOCK' });
    if (!gateEnabled) {
      // Without the gate there is no such Request to pass.
      throws(request, TypeError);
      return;
    }

    // A Worker with the same flag and the Worker with the other flag both see the sender's method.
    strictEqual(await env.SAME_FLAG.methodOf(request()), 'BLOCK');
    strictEqual(await env.OTHER_FLAG.methodOf(request()), 'BLOCK');
  },
};
