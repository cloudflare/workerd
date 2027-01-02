// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// The service worker that service-worker-fetch.js sends its requests to.

addEventListener('fetch', (event) => {
  event.respondWith(new Response('ok'));
});
