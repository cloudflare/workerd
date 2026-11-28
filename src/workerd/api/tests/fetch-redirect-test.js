// Copyright (c) 2025 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0
import { WorkerEntrypoint } from 'cloudflare:workers';
import assert from 'node:assert';

let destinationHits = 0;

export class Server extends WorkerEntrypoint {
  makeRequest(redirect) {
    return new Request('https://origin.example/', { redirect });
  }

  async fetch(req) {
    const { pathname, searchParams } = new URL(req.url);
    switch (pathname) {
      case '/status':
        return new Response(null, {
          status: Number(searchParams.get('code')),
          headers: searchParams.has('location')
            ? { Location: 'https://other.example/destination' }
            : {},
        });
      case '/destination':
        ++destinationHits;
        return new Response('arrived');
      case '/destination-hits':
        return Response.json(destinationHits);
      case '/echo-authorization':
        return new Response(
          req.headers.get('authorization') ?? '<not provided>'
        );

      case '/redirect-same-origin':
        return Response.redirect('http://api.example.com/echo-authorization');

      case '/redirect-cross-origin':
        return Response.redirect(
          'http://totallynotahacker.com/echo-authorization'
        );
    }
  }
}

export const sameOriginRedirectPreservesAuthorization = {
  async test() {
    const res = await fetch('http://api.example.com/redirect-same-origin', {
      headers: { Authorization: 's00persecret' },
    });
    assert.strictEqual(await res.text(), 's00persecret');
  },
};

export const crossOriginRedirectStripsAuthorization = {
  async test() {
    const res = await fetch('http://api.example.com/redirect-cross-origin', {
      headers: { Authorization: 's00persecret' },
    });
    assert.strictEqual(await res.text(), '<not provided>');
  },
};

export const redirectError = {
  async test(ctrl, env) {
    const url = 'https://origin.example/status';
    const init = { redirect: 'error' };
    assert.throws(() => new Request(url, { redirect: 'ERROR' }), TypeError);
    if (!env.errorEnabled) {
      const legacyError = {
        name: 'TypeError',
        message:
          'Invalid redirect value, must be one of "follow" or "manual" ("error" won\'t be ' +
          'implemented since it does not make sense at the edge; use "manual" and check the ' +
          'response status code).',
      };
      for (const redirect of ['error', 'invalid']) {
        assert.throws(() => new Request(url, { redirect }), legacyError);
        await assert.rejects(fetch(url, { redirect }), legacyError);
      }
      for (const redirect of ['follow', 'manual']) {
        assert.strictEqual(
          (await env.peer.makeRequest(redirect)).redirect,
          redirect
        );
      }
      await assert.rejects(() => env.peer.makeRequest('error'), legacyError);
      return;
    }

    const request = new Request(`${url}?code=200`, init);
    assert.strictEqual(request.redirect, 'error');
    assert.strictEqual(request.clone().redirect, 'error');
    assert.strictEqual(new Request(request).redirect, 'error');
    assert.strictEqual(structuredClone(request).redirect, 'error');
    assert.strictEqual((await fetch(request)).status, 200);

    for (const code of [301, 302, 303, 307, 308]) {
      for (const suffix of ['', '&location']) {
        await assert.rejects(
          fetch(`${url}?code=${code}${suffix}`, init),
          TypeError
        );
      }
    }
    const hits = await fetch('https://other.example/destination-hits');
    assert.strictEqual(await hits.json(), 0);

    for (const code of [300, 304, 305, 306, 404]) {
      const response = await fetch(`${url}?code=${code}&location`, init);
      assert.strictEqual(response.status, code);
    }
    const manual = await fetch(`${url}?code=302&location`, {
      redirect: 'manual',
    });
    assert.strictEqual(manual.status, 302);
  },
};
