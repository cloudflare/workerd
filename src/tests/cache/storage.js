// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// The `caches` global and CacheStorage: identity, open() and its name limit,
// the unimplemented members of CacheStorage and Cache, and calls made outside
// a request.

/* global Cache, CacheStorage */

import { deepStrictEqual, notStrictEqual, strictEqual } from 'node:assert';
import { DISALLOWED_IO, early, late, resolved, settle } from 'harness';

// Calls made while the module is evaluated, outside any request, settled in
// the test below.
const outsideRequest = {
  open: settle(
    () => caches.open('outside'),
    (c) => c instanceof Cache
  ),
  match: settle(() => caches.default.match('https://example.com/')),
  delete: settle(() => caches.default.delete('https://example.com/')),
  // The Response has no body, so that making it needs no request either and
  // put() is what fails.
  put: settle(() =>
    caches.default.put('https://example.com/', new Response(null))
  ),
};

export const cachesGlobal = {
  async test() {
    strictEqual(caches, globalThis.caches);
    strictEqual(caches.default, caches.default);
    const d = Object.getOwnPropertyDescriptor(globalThis, 'caches');
    deepStrictEqual(
      { ...d, value: typeof d.value },
      { value: 'object', writable: true, enumerable: true, configurable: true }
    );
    strictEqual(Object.getPrototypeOf(caches), CacheStorage.prototype);
    strictEqual(Object.getPrototypeOf(caches.default), Cache.prototype);
  },
};

export const cacheStorageOpen = {
  async test() {
    const a = await caches.open('x');
    const b = await caches.open('x');
    notStrictEqual(a, b);
    notStrictEqual(a, caches.default);
    strictEqual(Object.getPrototypeOf(a), Cache.prototype);
    deepStrictEqual(
      await settle(
        () => caches.open('a'.repeat(1023)),
        (c) => c instanceof Cache
      ),
      resolved(true)
    );
    deepStrictEqual(
      await settle(() => caches.open('a'.repeat(1024))),
      early('TypeError', 'Cache name is too long.')
    );
    // The limit is on the name's UTF-8 bytes, not on its UTF-16 length. A
    // lone surrogate converts to the three bytes of its WTF-8 encoding, not
    // to U+FFFD: matchRequests pins the namespace that '\ud800' sends,
    // %ED%A0%80.
    for (const [name, outcome] of [
      ['\u00e9'.repeat(511), resolved(true)],
      ['\u00e9'.repeat(512), early('TypeError', 'Cache name is too long.')],
      ['\ud800'.repeat(341), resolved(true)],
      ['\ud800'.repeat(342), early('TypeError', 'Cache name is too long.')],
    ]) {
      deepStrictEqual(
        await settle(
          () => caches.open(name),
          (c) => c instanceof Cache
        ),
        outcome,
        `${name.length} code units`
      );
    }
    deepStrictEqual(
      await settle(() => caches.open()),
      early(
        'TypeError',
        "Failed to execute 'open' on 'CacheStorage': parameter 1 is not of type 'string'."
      )
    );
    deepStrictEqual(
      await settle(() => caches.open(Symbol('s'))),
      early('TypeError', 'Cannot convert a Symbol value to a string')
    );
  },
};

// The members our cache cannot implement throw when called, even under
// capture_async_api_throws, as they do not return promises.
export const unimplementedMembers = {
  async test() {
    const cache = caches.default;
    const calls = {
      'CacheStorage.match': () => caches.match('https://example.com/'),
      'CacheStorage.has': () => caches.has('x'),
      'CacheStorage.delete': () => caches.delete('x'),
      'CacheStorage.keys': () => caches.keys(),
      'Cache.add': () => cache.add('https://example.com/'),
      'Cache.addAll': () => cache.addAll(['https://example.com/']),
      'Cache.matchAll': () => cache.matchAll(),
      'Cache.keys': () => cache.keys(),
    };
    const actual = {};
    for (const [name, call] of Object.entries(calls)) {
      actual[name] = await settle(call);
    }
    const expected = {};
    for (const name of Object.keys(calls)) {
      const [cls, method] = name.split('.');
      expected[name] = {
        thrown: {
          type: 'Error',
          name: 'Error',
          message: `Failed to execute '${method}' on '${cls}': the method is not implemented.`,
        },
      };
    }
    deepStrictEqual(actual, expected);
  },
};

// Outside a request, open() works, and match(), delete() and put() fail for
// want of the request's I/O: match() and delete() before their evalNow(), put()
// inside its.
export const outsideRequestCalls = {
  async test() {
    const disallowed = (failure) => failure('Error', DISALLOWED_IO);
    deepStrictEqual(
      {
        open: await outsideRequest.open,
        match: await outsideRequest.match,
        delete: await outsideRequest.delete,
        put: await outsideRequest.put,
      },
      {
        open: resolved(true),
        match: disallowed(early),
        delete: disallowed(early),
        put: disallowed(late),
      }
    );
  },
};
