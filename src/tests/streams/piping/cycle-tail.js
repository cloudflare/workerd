// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// The tail worker of the piping suite's main cells: collects the warnings
// that each traced invocation of the suite's worker logs, for cycles.js.
// GET /?url=<url> reports, as JSON, whether the invocation of the request
// to <url> has completed and the warnings it logged so far.

const invocations = new Map();

export default {
  tailStream(onset) {
    const url = onset.event.info?.url;
    if (url === undefined) return undefined;
    const invocation = { done: false, warnings: [] };
    invocations.set(url, invocation);
    return ({ event }) => {
      if (event.type === 'log' && event.level === 'warn') {
        invocation.warnings.push(event.message[0]);
      } else if (event.type === 'outcome') {
        invocation.done = true;
      }
    };
  },

  fetch(request) {
    const url = new URL(request.url).searchParams.get('url');
    return Response.json(invocations.get(url) ?? { done: false, warnings: [] });
  },
};
