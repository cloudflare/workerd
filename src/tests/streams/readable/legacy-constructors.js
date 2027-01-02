// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Without streams_enable_constructors the JS-backed ReadableStream
// cannot be constructed: the constructor and ReadableStream.from()
// throw plain Errors pointing at the flag. Native-backed streams
// (Response bodies etc.) remain fully usable, including tee(), and the
// runtime's own stream classes construct as ever.
//
// DIVERGENCE (ledger #39): C++ does not expose
// ReadableStreamDefaultController without the flag; TypeScript under
// spec_compliant_streams does.

import { deepStrictEqual, strictEqual, ok, throws } from 'node:assert';
import { tsSpec } from 'which-impl';

export const legacyConstructorsThrow = {
  test() {
    const expected = {
      name: 'Error',
      message:
        'To use the new ReadableStream() constructor, enable the ' +
        'streams_enable_constructors compatibility flag. Refer to the docs ' +
        'for more information: https://developers.cloudflare.com/workers/' +
        'platform/compatibility-dates/#compatibility-flags',
    };
    throws(() => new ReadableStream(), expected);
    throws(() => new ReadableStream({}), expected);
    throws(() => ReadableStream.from(['a']), expected);
    strictEqual(typeof ReadableStream.from, 'function');
    strictEqual(
      typeof ReadableStreamDefaultController,
      tsSpec ? 'function' : 'undefined'
    );
    strictEqual(typeof ReadableStreamDefaultReader, 'function');
  },
};

// The arguments convert before the flag is checked: a member's getter
// runs and its throw wins, and from() opens the iterator first, a
// non-iterable throwing TypeError (parity).
export const legacyArgumentsConvertBeforeTheGate = {
  test() {
    const boom = new RangeError('boom');
    const isBoom = (e) => e === boom;
    throws(
      () =>
        new ReadableStream({
          get pull() {
            throw boom;
          },
        }),
      isBoom
    );
    throws(
      () =>
        new ReadableStream(
          {},
          {
            get highWaterMark() {
              throw boom;
            },
          }
        ),
      isBoom
    );
    throws(() => ReadableStream.from(42), { name: 'TypeError' });
    let opened = 0;
    const iterable = {
      [Symbol.iterator]() {
        opened++;
        return [][Symbol.iterator]();
      },
    };
    throws(() => ReadableStream.from(iterable), {
      name: 'Error',
      message: /streams_enable_constructors/,
    });
    strictEqual(opened, 1);
  },
};

export const legacyNativeStreamsStillWork = {
  async test() {
    const resp = new Response('hello');
    ok(resp.body instanceof ReadableStream);
    strictEqual(resp.body.locked, false);
    const [b1, b2] = resp.body.tee();
    const r = await b1.getReader().read();
    strictEqual(new TextDecoder().decode(r.value), 'hello');
    const r2 = await b2.getReader().read();
    strictEqual(new TextDecoder().decode(r2.value), 'hello');
  },
};

// The runtime's stream classes are not gated: each constructs, and the
// identity, compression and digest streams carry a body through (parity).
// What the encoding streams produce without
// transformstream_enable_standard_constructor is the encoding suite's.
export const legacyRuntimeStreamsConstruct = {
  async test() {
    const bytes = new TextEncoder().encode('hello');
    const through = (transform) =>
      new Response(new Response(bytes).body.pipeThrough(transform)).text();
    strictEqual(await through(new IdentityTransformStream()), 'hello');
    strictEqual(
      await through(new FixedLengthStream(bytes.byteLength)),
      'hello'
    );
    const compressed = new Response(bytes).body.pipeThrough(
      new CompressionStream('gzip')
    );
    strictEqual(
      await new Response(
        compressed.pipeThrough(new DecompressionStream('gzip'))
      ).text(),
      'hello'
    );

    const digest = new crypto.DigestStream('SHA-256');
    const writer = digest.getWriter();
    await writer.write(bytes);
    await writer.close();
    deepStrictEqual(
      new Uint8Array(await digest.digest),
      new Uint8Array(await crypto.subtle.digest('SHA-256', bytes))
    );

    ok(new TextEncoderStream().writable instanceof WritableStream);
    ok(new TextDecoderStream().readable instanceof ReadableStream);
  },
};
