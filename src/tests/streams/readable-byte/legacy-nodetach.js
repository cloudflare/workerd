// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// The pre-2021-11-10 window WITH constructors enabled: the
// streams_byob_reader_detaches_buffer and internal_stream_byob_return_
// view flags govern the streams C++ implements as internal streams only:
// native ones, their tee() branches, and the readables of identity and
// compression streams. JS-backed byte streams detach the caller's buffer
// unconditionally, in every era, and readAtLeast() detaches it from every
// stream. Run by readable-byte-cpp-nodetach.wd-test and
// readable-byte-ts-nodetach.wd-test: the TypeScript implementation honors
// the first flag but not the second (ledger #48).

import { strictEqual, ok } from 'node:assert';
import { WorkerEntrypoint } from 'cloudflare:workers';
import { tsSpec } from 'which-impl';

// Asserts that a done read resolved as internal_stream_byob_return_view
// selects for an internal stream: value undefined without it, under C++
// and TypeScript without spec_compliant_streams.
function assertInternalEnd(end, view) {
  strictEqual(end.done, true);
  if (tsSpec) {
    // DIVERGENCE (ledger #48): a zero-length view over the caller's
    // buffer, as with the flag.
    ok(end.value instanceof Uint8Array);
    strictEqual(end.value.buffer, view.buffer);
    strictEqual(end.value.byteLength, 0);
  } else {
    strictEqual(end.value, undefined);
  }
}

// Asserts that a read(view) filled `view`'s buffer in place with `expected`.
function assertFilledInPlace(result, view, expected) {
  strictEqual(result.done, false);
  strictEqual(result.value.buffer, view.buffer);
  strictEqual(view.byteLength, 8, 'the input view must remain usable');
  strictEqual(result.value.byteOffset, view.byteOffset);
  strictEqual(new TextDecoder().decode(result.value), expected);
}

// JS-backed read(view) detaches at call time even in this window.
export const nodetachJsBackedStillDetaches = {
  async test() {
    let controller;
    const rs = new ReadableStream({
      type: 'bytes',
      start(c) {
        controller = c;
      },
    });
    const reader = rs.getReader({ mode: 'byob' });
    const view = new Uint8Array(4);
    const read = reader.read(view);
    strictEqual(view.byteLength, 0); // detached immediately
    const req = controller.byobRequest;
    ok(req !== null);
    req.view[0] = 5;
    req.respond(1);
    const r = await read;
    strictEqual(r.value.byteLength, 1);
    strictEqual(r.value[0], 5);
    ok(r.value.buffer !== view.buffer);
    // End-of-stream on a JS-backed stream resolves with an EMPTY VIEW
    // in every era (internal_stream_byob_return_view is native-only).
    controller.close();
    const end = await reader.read(new Uint8Array(4));
    strictEqual(end.done, true);
    ok(end.value instanceof Uint8Array);
    strictEqual(end.value.byteLength, 0);
  },
};

// Native-body reads keep the window's no-detach + done-undefined
// semantics.
export const nodetachNativeKeepsCallerBuffer = {
  async test() {
    const resp = new Response('hello');
    const reader = resp.body.getReader({ mode: 'byob' });
    const view = new Uint8Array(8);
    assertFilledInPlace(await reader.read(view), view, 'hello');
    const endView = new Uint8Array(8);
    assertInternalEnd(await reader.read(endView), endView);
  },
};

// A native stream's tee() branches read in place too.
export const nodetachNativeTeeBranchKeepsCallerBuffer = {
  async test() {
    const branches = new Response('hello').body.tee();
    for (const branch of branches) {
      const reader = branch.getReader({ mode: 'byob' });
      const view = new Uint8Array(8);
      assertFilledInPlace(await reader.read(view), view, 'hello');
      const endView = new Uint8Array(8);
      assertInternalEnd(await reader.read(endView), endView);
    }
  },
};

// As do the branches of a native stream teed once it has closed.
export const nodetachClosedNativeTeeBranchKeepsCallerBuffer = {
  async test() {
    const body = new Response('hello').body;
    const drain = body.getReader();
    while (!(await drain.read()).done);
    drain.releaseLock();
    for (const branch of body.tee()) {
      const reader = branch.getReader({ mode: 'byob' });
      const view = new Uint8Array(8);
      assertInternalEnd(await reader.read(view), view);
      strictEqual(view.byteLength, 8, 'the input view must remain usable');
    }
  },
};

// As does a native stream once a native-to-native pipe has settled and
// released it. A writable received over RPC has a native sink, so this
// entrypoint pipes a native body into one, then reads the body.
export class PipedNativeTarget extends WorkerEntrypoint {
  async pipeThenRead(writable) {
    const body = new Response('hello').body;
    await body.pipeTo(writable);
    const reader = body.getReader({ mode: 'byob' });
    const view = new Uint8Array(8);
    assertInternalEnd(await reader.read(view), view);
    strictEqual(view.byteLength, 8, 'the input view must remain usable');
  }
}

export const nodetachPipedNativeKeepsCallerBuffer = {
  async test(ctrl, env) {
    const { readable, writable } = new IdentityTransformStream();
    const text = new Response(readable).text();
    await env.PIPED_NATIVE_TARGET.pipeThenRead(writable);
    strictEqual(await text, 'hello');
  },
};

// So do an identity stream's readable and its tee() branches.
export const nodetachIdentityKeepsCallerBuffer = {
  async test() {
    const { readable, writable } = new IdentityTransformStream();
    const writer = writable.getWriter();
    const branches = readable.tee();
    const readers = branches.map((branch) =>
      branch.getReader({ mode: 'byob' })
    );
    const views = readers.map(() => new Uint8Array(8));
    const reads = readers.map((reader, i) => reader.read(views[i]));
    const write = writer.write(new TextEncoder().encode('hello'));
    for (let i = 0; i < reads.length; i++) {
      assertFilledInPlace(await reads[i], views[i], 'hello');
    }
    await write;
    const close = writer.close();
    for (const reader of readers) {
      const endView = new Uint8Array(8);
      assertInternalEnd(await reader.read(endView), endView);
    }
    await close;
  },
};

// And a compression stream's readable.
export const nodetachCompressionKeepsCallerBuffer = {
  async test() {
    const { readable, writable } = new CompressionStream('gzip');
    const writer = writable.getWriter();
    const write = writer.write(new TextEncoder().encode('hello'));
    const close = writer.close();
    const reader = readable.getReader({ mode: 'byob' });
    const backing = new ArrayBuffer(256);
    let filled = 0;
    for (;;) {
      const view = new Uint8Array(backing, filled);
      const result = await reader.read(view);
      if (result.done) {
        assertInternalEnd(result, view);
        break;
      }
      strictEqual(result.value.buffer, backing);
      strictEqual(result.value.byteOffset, filled);
      filled += result.value.byteLength;
    }
    await write;
    await close;
    const decompressed = await new Response(
      new Blob([new Uint8Array(backing, 0, filled)])
        .stream()
        .pipeThrough(new DecompressionStream('gzip'))
    ).text();
    strictEqual(decompressed, 'hello');
  },
};

// A min getter that detaches the view's own buffer: the options convert,
// reading min once, before the read checks the view, which then holds no
// bytes, so the read rejects with TypeError and takes nothing from the
// stream (parity; the messages differ).
export const nodetachMinGetterDetachingViewRejects = {
  async test() {
    const reader = new Response('hello').body.getReader({ mode: 'byob' });
    const view = new Uint8Array(8);
    let gets = 0;
    const options = {
      get min() {
        gets++;
        if (!view.buffer.detached) view.buffer.transfer();
        return 1;
      },
    };
    const error = await reader.read(view, options).then(
      () => null,
      (e) => e
    );
    ok(error instanceof TypeError);
    strictEqual(gets, 1);
    const next = new Uint8Array(8);
    assertFilledInPlace(await reader.read(next), next, 'hello');
  },
};

// readAtLeast() detaches the caller's buffer in every era, from a native
// stream as from any other.
export const nodetachReadAtLeastDetaches = {
  async test() {
    const reader = new Response('hello').body.getReader({ mode: 'byob' });
    const view = new Uint8Array(8);
    const read = reader.readAtLeast(1, view);
    strictEqual(view.byteLength, 0); // detached immediately
    const result = await read;
    ok(result.value.buffer !== view.buffer);
    strictEqual(new TextDecoder().decode(result.value), 'hello');
  },
};
