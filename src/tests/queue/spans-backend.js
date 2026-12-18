// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// The queue behind the spans worker's QUEUE binding: a service of its own,
// so that its invocations stream to no tail. It answers a message, or a
// batch's first message, whose text is "fail" with a 503.

import { fetch as answer } from 'backend';

async function fails(request) {
  const { pathname } = new URL(request.url);
  if (pathname === '/message') {
    return (await request.clone().text()) === 'fail';
  }
  if (pathname === '/batch') {
    const { messages } = await request.clone().json();
    return messages[0].body === btoa('fail');
  }
  return false;
}

export default {
  async fetch(request) {
    if (await fails(request)) {
      return new Response(null, { status: 503 });
    }
    return answer(request);
  },
};
