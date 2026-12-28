// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

export default {
  test() {
    try {
      void globalThis.Buffer;
    } catch (err) {
      if (err.message === 'Top-level await in module is unsettled.') return;
      throw err;
    }
    throw new Error('Expected the first Buffer read to throw on pending await');
  },
};
