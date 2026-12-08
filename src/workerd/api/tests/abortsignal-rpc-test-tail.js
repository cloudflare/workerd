// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Streaming tail worker for the callee services of abortsignal-rpc-test.js. It records the outcome
// of each JS RPC session they serve, by the session's top-level method, and its Results entrypoint
// reports them.
import { WorkerEntrypoint } from 'cloudflare:workers';

// Outcomes of ended sessions, by top-level method, in the order they ended.
const outcomes = new Map();

export class Results extends WorkerEntrypoint {
  // The outcome of the first session whose top-level method is `method`, or undefined if no such
  // session has ended yet.
  outcome(method) {
    return outcomes.get(method)?.[0];
  }
}

export default {
  tailStream(onsetEvent) {
    if (onsetEvent.event.info?.type !== 'jsrpc') return;
    // The session's top-level method. Calls on stubs the session returns add their own
    // `jsrpc.method` attributes later.
    let method;
    return (event) => {
      if (event.event.type === 'attributes') {
        for (const { name, value } of event.event.info) {
          if (name === 'jsrpc.method') method ??= value;
        }
      } else if (event.event.type === 'outcome') {
        if (!outcomes.has(method)) outcomes.set(method, []);
        outcomes.get(method).push(event.event.outcome);
      }
    };
  },
};
