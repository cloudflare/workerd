// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// `cf` is copied through JSON, so toJSON() decides what the copy is. These tests check that a `cf`
// whose JSON value is not an object is rejected with a TypeError wherever it is read, copied or sent.

import assert from 'node:assert';
import { WorkerEntrypoint } from 'cloudflare:workers';

const URL_STRING = 'https://example.org/';

const CF_ERROR = {
  name: 'TypeError',
  message: /'cf' property must serialize to a JSON object/,
};

// Each makes an object whose JSON value is not an object.
const NOT_JSON_OBJECTS = {
  number: () => ({ toJSON: () => 5 }),
  string: () => ({ toJSON: () => 'text' }),
  undefinedString: () => ({ toJSON: () => 'undefined' }),
  bracketString: () => ({ toJSON: () => '{}' }),
  boolean: () => ({ toJSON: () => false }),
  null: () => ({ toJSON: () => null }),
  undefined: () => ({ toJSON: () => undefined }),
  date: () => new Date(0),
  url: () => new URL(URL_STRING),
  stringObject: () => new String('q'),
  numberObject: () => new Number(1),
  function: () => () => {},
};

// Echoes the `cf` it receives. Also stands in for the cache.
export default {
  async fetch(request) {
    return Response.json(request.cf ?? null);
  },
};

// Returns a response whose `cf` is the one that the path names.
export class BadCf extends WorkerEntrypoint {
  fetch(request) {
    const name = new URL(request.url).pathname.slice(1);
    return new Response(name, { cf: NOT_JSON_OBJECTS[name]() });
  }
}

export class Echo extends WorkerEntrypoint {
  echo(value) {
    return value;
  }
}

// Calls `callback` with a valid object of each kind after its `cf` has been given a toJSON() that
// returns something else.
async function forEachModified(make, callback) {
  for (const [name, makeCf] of Object.entries(NOT_JSON_OBJECTS)) {
    const object = make({ a: 1 });
    const bad = makeCf();
    object.cf.toJSON = () =>
      typeof bad.toJSON === 'function' ? bad.toJSON() : 5;
    await callback(object, name);
  }
}

// Constructing succeeds, because deployed Workers may never use the `cf` they pass.
export const requestWithBadCf = {
  async test(ctrl, env) {
    for (const [name, makeCf] of Object.entries(NOT_JSON_OBJECTS)) {
      for (const input of [URL_STRING, new Request(URL_STRING)]) {
        const request = new Request(input, {
          method: 'POST',
          body: 'body',
          cf: makeCf(),
        });
        assert.throws(() => request.cf, CF_ERROR, name);
        assert.throws(() => new Request(request), CF_ERROR, name);
        assert.throws(() => new Request(URL_STRING, request), CF_ERROR, name);
        assert.throws(() => request.clone(), CF_ERROR, name);
        await assert.rejects(
          async () => env.SERVICE.fetch(request),
          CF_ERROR,
          name
        );
        await assert.rejects(
          async () => env.ECHO.echo(request),
          CF_ERROR,
          name
        );
        assert.strictEqual(await request.text(), 'body', name);
      }
    }
  },
};

export const responseWithBadCf = {
  async test(ctrl, env) {
    for (const [name, makeCf] of Object.entries(NOT_JSON_OBJECTS)) {
      for (const response of [
        new Response('"body"', { cf: makeCf() }),
        Response.json('body', { cf: makeCf() }),
      ]) {
        assert.throws(() => response.cf, CF_ERROR, name);
        assert.throws(() => new Response(null, response), CF_ERROR, name);
        assert.throws(() => Response.json({}, response), CF_ERROR, name);
        assert.throws(() => response.clone(), CF_ERROR, name);
        assert.strictEqual(await response.json(), 'body', name);
      }
      const response = new Response('body', { cf: makeCf() });
      await assert.rejects(async () => env.ECHO.echo(response), CF_ERROR, name);
    }
  },
};

// Returning a response from a fetch handler doesn't look at its `cf`.
export const responseWithBadCfCanBeReturned = {
  async test(ctrl, env) {
    for (const name of Object.keys(NOT_JSON_OBJECTS)) {
      const response = await env.BAD_CF.fetch(URL_STRING + name);
      assert.strictEqual(await response.text(), name);
    }
  },
};

export const modifiedRequest = {
  async test() {
    const make = (cf) => new Request(URL_STRING, { cf });
    await forEachModified(make, (request, name) => {
      assert.throws(() => new Request(request), CF_ERROR, name);
      assert.throws(() => new Request(URL_STRING, request), CF_ERROR, name);
      assert.throws(() => request.clone(), CF_ERROR, name);
      // The request itself still works.
      assert.strictEqual(request.cf.a, 1, name);
      delete request.cf.toJSON;
      assert.deepStrictEqual(request.clone().cf, { a: 1 }, name);
    });
  },
};

export const modifiedResponse = {
  async test() {
    const make = (cf) => new Response('body', { cf });
    await forEachModified(make, (response, name) => {
      assert.throws(() => new Response(null, response), CF_ERROR, name);
      // Response.json() passes the `cf` to the constructor, so this fails only once it is read.
      const json = Response.json({}, response);
      assert.throws(() => json.cf, CF_ERROR, name);
      assert.throws(() => response.clone(), CF_ERROR, name);
      assert.strictEqual(response.cf.a, 1, name);
      delete response.cf.toJSON;
      assert.deepStrictEqual(response.clone().cf, { a: 1 }, name);
    });
  },
};

export const fetchRejects = {
  async test(ctrl, env) {
    for (const [name, makeCf] of Object.entries(NOT_JSON_OBJECTS)) {
      await assert.rejects(
        async () => env.SERVICE.fetch(URL_STRING, { cf: makeCf() }),
        CF_ERROR,
        name
      );
    }
    const make = (cf) => new Request(URL_STRING, { cf });
    await forEachModified(make, async (request, name) => {
      await assert.rejects(
        async () => env.SERVICE.fetch(request),
        CF_ERROR,
        name
      );
    });
  },
};

// The Cache API sends the request it is given without copying it first.
export const cacheRejects = {
  async test() {
    const make = (cf) => new Request(URL_STRING, { cf });
    await forEachModified(make, async (request, name) => {
      await assert.rejects(
        async () => caches.default.match(request),
        CF_ERROR,
        name
      );
      await assert.rejects(
        async () => caches.default.delete(request),
        CF_ERROR,
        name
      );
      await assert.rejects(
        async () => caches.default.put(request, new Response('body')),
        CF_ERROR,
        name
      );
    });
  },
};

// The receiving side copies `cf` too, so a toJSON() on Object.prototype applies there. Here the
// callee's copy is bad, and returning it fails.
export const rpcRejects = {
  async test(ctrl, env) {
    for (const value of [
      new Request(URL_STRING, { cf: { a: 1 } }),
      new Response(null, { cf: { a: 1 } }),
    ]) {
      Object.prototype.toJSON = () => 5;
      let error;
      try {
        await env.ECHO.echo(value);
      } catch (e) {
        error = e;
      } finally {
        delete Object.prototype.toJSON;
      }
      assert.strictEqual(error?.name, CF_ERROR.name);
      assert.match(error.message, CF_ERROR.message);
    }
  },
};

// Objects whose JSON value is an object or an array are accepted, and copied as that value.
export const jsonObjectsAreAccepted = {
  async test(ctrl, env) {
    for (const [cf, expected] of [
      [{ a: { b: 1 } }, { a: { b: 1 } }],
      [{}, {}],
      [{ toJSON: () => ({ a: 1 }) }, { a: 1 }],
      [new Map([['a', 1]]), {}],
      [
        [1, 2],
        [1, 2],
      ],
    ]) {
      const request = new Request(URL_STRING, { cf });
      assert.deepStrictEqual(request.cf, expected);
      assert.deepStrictEqual(new Request(request).cf, expected);
      assert.deepStrictEqual(request.clone().cf, expected);
      const received = await env.SERVICE.fetch(request);
      const { botManagement, ...rest } = await received.json();
      assert.deepStrictEqual(rest, { ...expected });

      const response = new Response(null, { cf });
      assert.deepStrictEqual(response.cf, expected);
      assert.deepStrictEqual(new Response(null, response).cf, expected);
      assert.deepStrictEqual(response.clone().cf, expected);
    }
  },
};

export const errorFromToJsonIsKept = {
  test() {
    const cf = {
      toJSON() {
        throw new RangeError('from toJSON');
      },
    };
    const expected = { name: 'RangeError', message: 'from toJSON' };
    assert.throws(() => new Request(URL_STRING, { cf }), expected);
    assert.throws(() => new Response(null, { cf }), expected);
  },
};
