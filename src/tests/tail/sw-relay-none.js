// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// A Service Workers syntax tail Worker of the chain Worker (relays.js) with
// no 'tail' or 'trace' listener. (workerd refuses a script without any
// listener.) Tailed by the suite.

addEventListener('fetch', (event) => {
  event.respondWith(new Response());
});
