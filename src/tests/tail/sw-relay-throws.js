// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// A Service Workers syntax tail Worker of the chain Worker (relays.js)
// whose 'tail' listener throws. Tailed by the suite, which reads from its
// trace whether the 'trace' listener still ran.

addEventListener('tail', () => {
  console.log('tail listener');
  throw new Error('thrown by the tail listener');
});

addEventListener('trace', () => {
  console.log('trace listener');
});
