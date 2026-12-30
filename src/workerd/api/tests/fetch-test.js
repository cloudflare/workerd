// Copyright (c) 2024 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0
import { rejects, strictEqual } from 'assert';
import unsafe from 'workerd:unsafe';

export default {
  // Answers with the method it received. The config sends this Worker's fetch() calls here.
  fetch(request) {
    return new Response(request.method);
  },
};

// fetch() builds its Request with new Request(), whose rules for a method name
// request-method-test covers. This checks that fetch() then sends the method: the Worker that
// receives the request sees it.
export const sendsMethod = {
  async test() {
    const received = async (method) =>
      (await fetch('http://example.org', { method })).text();
    const rejected = (method) =>
      rejects(async () => fetch('http://example.org', { method }), {
        name: 'TypeError',
        message: `Invalid HTTP method string: ${method}`,
      });

    // One of the six methods the Fetch spec uppercases, and another method kj lists.
    strictEqual(await received('post'), 'POST');
    strictEqual(await received('PATCH'), 'PATCH');

    // A method new Request() rejects is never sent.
    await rejected('CONNECT');

    // A method kj doesn't list is sent only with the OTHER_HTTP_METHODS autogate. A Worker can't
    // read an autogate; the @all-autogates variant enables every gate, so the test gate stands in
    // for it.
    if (unsafe.isTestAutogateEnabled()) {
      strictEqual(await received('BLOCK'), 'BLOCK');
      // This Worker has upper_case_all_http_methods.
      strictEqual(await received('block'), 'BLOCK');
      // The longest name kj::HttpMethod holds.
      const longest = 'X'.repeat(32);
      strictEqual(await received(longest), longest);
    } else {
      await rejected('BLOCK');
    }
  },
};

export const fetchGen = {
  async test() {
    const enc = new TextEncoder();
    async function* gen() {
      yield enc.encode('Hello ');
      yield enc.encode('World!');
    }
    const resp = new Response(gen());
    strictEqual(await resp.text(), 'Hello World!');

    const req = new Request('http://example.com', {
      method: 'POST',
      body: gen(),
    });
    strictEqual(await req.text(), 'Hello World!');

    const resp2 = new Response([enc.encode('Hello '), enc.encode('World!')]);
    strictEqual(await resp2.text(), 'Hello World!');

    // Boxed strings work correctly.
    const resp3 = new Response(new String('Hello'));
    strictEqual(await resp3.text(), 'Hello');

    // Regular strings work correctly.
    const resp4 = new Response('Hello');
    strictEqual(await resp4.text(), 'Hello');

    const objIter = {
      *[Symbol.iterator]() {
        yield enc.encode('Hello ');
        yield enc.encode('Object Iterator!');
      },
    };
    const respIter = new Response(objIter);
    strictEqual(await respIter.text(), 'Hello Object Iterator!');

    // Custom toString prevents iterator treatment.
    const obj = {
      *[Symbol.iterator]() {
        yield enc.encode('ignored');
      },
      toString() {
        return 'Hello';
      },
    };
    const resp5 = new Response(obj);
    strictEqual(await resp5.text(), 'Hello');

    class MyObj {
      *[Symbol.iterator]() {
        yield enc.encode('ignored');
      }
      toString() {
        return 'Hello';
      }
    }
    const resp6 = new Response(new MyObj());
    strictEqual(await resp6.text(), 'Hello');

    class Base {
      toString() {
        return 'Hello';
      }
    }
    class SubObj extends Base {
      *[Symbol.iterator]() {
        yield enc.encode('ignored');
      }
    }
    const resp7 = new Response(new SubObj());
    strictEqual(await resp7.text(), 'Hello');

    // Also custom toPrimitive prevents iterator treatment.
    const objPrim = {
      *[Symbol.iterator]() {
        yield enc.encode('ignored');
      },
      [Symbol.toPrimitive]() {
        return 'Hello';
      },
    };
    const respPrim = new Response(objPrim);
    strictEqual(await respPrim.text(), 'Hello');

    // Unless it's specifically an async iterator.
    const asyncIter = {
      async *[Symbol.asyncIterator]() {
        yield enc.encode('Hello ');
        yield enc.encode('Async World!');
      },
      toString() {
        return 'ignored';
      },
    };
    const resp8 = new Response(asyncIter);
    strictEqual(await resp8.text(), 'Hello Async World!');

    // Replacing Object.prototype.toString is not an override on the object itself.
    const originalToString = Object.prototype.toString;
    Object.prototype.toString = () => 'ignored';
    let resp9;
    try {
      resp9 = new Response(objIter);
    } finally {
      Object.prototype.toString = originalToString;
    }
    strictEqual(await resp9.text(), 'Hello Object Iterator!');
  },
};
