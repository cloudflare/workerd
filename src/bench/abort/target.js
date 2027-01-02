// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// The Worker that the subrequest and rpc groups call.

import { WorkerEntrypoint } from 'cloudflare:workers';

export default {
  fetch() {
    return new Response('ok');
  },
};

export class Rpc extends WorkerEntrypoint {
  ping() {
    return true;
  }

  isAborted(signal) {
    return signal.aborted;
  }

  countNotAborted(signal, reads) {
    let count = 0;
    for (let i = 0; i < reads; i++) {
      if (!signal.aborted) count++;
    }
    return count;
  }
}
