// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// A Worker that never reads the navigator, as most do not. Its startup
// cases are the cost that `global_navigator` adds to every Worker.

export const unread = {
  bench(b) {
    b.run('empty', () => {});
  },
};
