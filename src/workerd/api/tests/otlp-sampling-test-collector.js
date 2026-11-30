// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

const posts = [];

export default {
  async fetch(request) {
    const { pathname } = new URL(request.url);
    if (request.method === 'POST') {
      posts.push({ pathname, body: await request.json() });
      return Response.json({});
    }
    return Response.json(posts);
  },
};
