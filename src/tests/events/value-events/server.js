// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// The suite's own server, which an EventSource connects to through the
// worker's `subrequest` binding to itself: an event stream of one message.
export default {
  fetch() {
    return new Response('data: x\n\n', {
      headers: { 'Content-Type': 'text/event-stream' },
    });
  },
};
