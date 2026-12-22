// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// fetch() through a service binding, with and without a signal, which the
// runtime hooks up to cancel the subrequest (JsAbortSignal::wrap()). The
// difference between the two cases is the signal's cost.

export const subrequest = {
  bench(b, env) {
    b.run('fetch() without a signal', async () => {
      const response = await env.target.fetch('http://target/');
      if ((await response.text()) !== 'ok') throw new Error('response');
    });
    b.run('fetch() with a signal', async () => {
      const controller = new AbortController();
      const response = await env.target.fetch('http://target/', {
        signal: controller.signal,
      });
      if ((await response.text()) !== 'ok') throw new Error('response');
    });
  },
};
