// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// The worker the legacy cells' warning test (legacy-warning.js) sends its
// requests to, which constructs TransformStreams in an isolate of its own:
// the runtime logs each warning once per isolate, so no other test may have
// logged it first. GET /bare constructs them without arguments,
// GET /arguments with a transformer, then each strategy, and GET /encoders
// constructs a TextEncoderStream and a TextDecoderStream.

export default {
  fetch(request) {
    const { pathname } = new URL(request.url);
    if (pathname === '/bare') {
      new TransformStream();
      new TransformStream(undefined, undefined, undefined);
    } else if (pathname === '/arguments') {
      new TransformStream({ transform() {} });
      new TransformStream(undefined, { highWaterMark: 1 });
      new TransformStream(undefined, undefined, {});
    } else if (pathname === '/encoders') {
      new TextEncoderStream();
      new TextDecoderStream();
    }
    return new Response('constructed');
  },
};
