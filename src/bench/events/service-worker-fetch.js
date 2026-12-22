// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// A request to a Worker in service-worker syntax, whose fetch event the
// runtime dispatches at the global scope: under TS_EVENT_TARGET, through
// the events bridge to the TypeScript EventTarget's listeners.

export const serviceWorkerFetch = {
  bench(b, env) {
    b.run('fetch() to a service worker', async () => {
      const response = await env.serviceWorker.fetch('http://service-worker/');
      if ((await response.text()) !== 'ok') throw new Error('response');
    });
  },
};
