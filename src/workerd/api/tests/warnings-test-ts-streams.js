// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Triggers the warnings of the TypeScript streams implementation, which this
// worker selects with the typescript_implemented_streams flag.
export default {
  async fetch(request) {
    // --- A pipe that closes a cycle of transform streams (webstreams/readable.ts) ---
    // Nothing is written into the cycle, and the pipes are aborted.
    const controller = new AbortController();
    const first = new TransformStream();
    const second = new TransformStream();
    const options = { signal: controller.signal };
    first.readable.pipeTo(second.writable, options).catch(() => {});
    second.readable.pipeTo(first.writable, options).catch(() => {});
    controller.abort();

    return new Response('ok');
  },
};
