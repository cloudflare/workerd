// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// The cache behind the spans worker. It answers by URL path, and streams to
// the spans tail, which checks that each of its invocations continues the
// trace of the cache call that sent it.

export default {
  async fetch(request) {
    const { pathname } = new URL(request.url);
    await request.arrayBuffer();
    if (pathname === '/fail') throw new Error('the cache is down');
    const cacheStatus = (status) => ({ 'CF-Cache-Status': status });
    switch (request.method) {
      case 'GET':
        switch (pathname) {
          case '/hit':
            return new Response('hit', { headers: cacheStatus('HIT') });
          case '/hit-stream':
            return new Response(
              new ReadableStream({
                start(c) {
                  c.enqueue(new TextEncoder().encode('hit'));
                  c.close();
                },
              }),
              { headers: cacheStatus('HIT') }
            );
          case '/no-status':
            return new Response('x');
          case '/bypass':
            return new Response('x', { headers: cacheStatus('BYPASS') });
          case '/expired':
            return new Response('x', { headers: cacheStatus('EXPIRED') });
          default:
            return new Response(null, {
              status: 504,
              headers: cacheStatus('MISS'),
            });
        }
      case 'PUT': {
        const status = {
          '/too-large': 413,
          '/put-200': 200,
          '/put-500': 500,
        }[pathname];
        return new Response(null, { status: status ?? 204 });
      }
      default: {
        const status = {
          '/delete': 200,
          '/limited': 429,
          '/delete-204': 204,
          '/delete-500': 500,
        }[pathname];
        return new Response(null, { status: status ?? 404 });
      }
    }
  },
};
