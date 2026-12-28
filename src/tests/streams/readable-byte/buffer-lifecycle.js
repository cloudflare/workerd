// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Buffer ownership hazards at every stage of the BYOB cycle: detached
// buffers, foreign buffers in respondWithNewView, resizable
// ArrayBuffers, non-detachable (WebAssembly.Memory, SharedArrayBuffer)
// buffers, and values that are not views. The BEHAVIOR is parity — only
// messages differ (the WPT bad-buffers-and-views and
// non-transferable-buffers families) — except for resizable buffers
// (ledger #30): TS transfers them to fixed length (spec
// TransferArrayBuffer), while C++ can hand the source a resizable
// byobRequest buffer and return resizable results; and for a bare
// ArrayBuffer at enqueue() and respondWithNewView(), which C++ accepts
// (ledger #41).

import { deepStrictEqual, strictEqual, throws, rejects } from 'node:assert';
import { tsSpec } from 'which-impl';

function byteStream(source = {}) {
  let controller;
  const rs = new ReadableStream({
    type: 'bytes',
    start(c) {
      controller = c;
    },
    ...source,
  });
  return { rs, controller: () => controller };
}

// enqueue() of a view over a detached buffer throws TypeError.
export const enqueueDetachedBuffer = {
  test() {
    const { controller } = byteStream();
    const buf = new ArrayBuffer(4);
    const view = new Uint8Array(buf);
    buf.transfer();
    throws(() => controller().enqueue(view), {
      name: 'TypeError',
      message: tsSpec
        ? 'chunk must have a non-zero byteLength'
        : 'Cannot enqueue a zero-length ArrayBuffer.',
    });
  },
};

// read(view) with a detached view rejects TypeError.
export const readDetachedView = {
  async test() {
    const { rs } = byteStream();
    const reader = rs.getReader({ mode: 'byob' });
    const buf = new ArrayBuffer(4);
    const view = new Uint8Array(buf);
    buf.transfer();
    await rejects(reader.read(view), {
      name: 'TypeError',
      message: tsSpec
        ? 'view must have a non-zero byteLength'
        : 'You must call read() on a "byob" reader with a positive-sized TypedArray object.',
    });
  },
};

// Detaching the byobRequest's own view then calling respond() throws
// TypeError on both sides; the outstanding read stays pending (bounded)
// and is cleaned up via cancel.
export const respondAfterViewDetached = {
  async test() {
    const { rs, controller } = byteStream();
    const reader = rs.getReader({ mode: 'byob' });
    const read = reader.read(new Uint8Array(4));
    await scheduler.wait(5);
    const req = controller().byobRequest;
    req.view.buffer.transfer();
    throws(() => req.respond(2), {
      name: 'TypeError',
      message: tsSpec
        ? /detached ArrayBuffer/
        : 'Cannot respond with a zero-length or detached view',
    });
    const outcome = await Promise.race([
      read.then(() => 'settled'),
      scheduler.wait(50).then(() => 'pending'),
    ]);
    strictEqual(outcome, 'pending');
    await reader.cancel('cleanup');
  },
};

// enqueue() while the pending read's buffer is detached throws TypeError
// before it changes anything (spec ReadableByteStreamControllerEnqueue
// step 8.2): the byobRequest stays, the read stays pending, and the
// refused chunk counts toward no expectedLength, so a close() falls short
// of it. C++ does not enforce expectedLength (ledger #42), nor does
// TypeScript without spec_compliant_streams. Ledger #18: C++ refuses the
// chunk before it detaches it, as TypeScript does without the flag; with
// the flag TypeScript has transferred the chunk already (spec step 7).
export const enqueueWithDetachedPullIntoChangesNothing = {
  async test() {
    let controller;
    const rs = new ReadableStream({
      type: 'bytes',
      expectedLength: 1,
      start(c) {
        controller = c;
      },
    });
    const reader = rs.getReader({ mode: 'byob' });
    const read = reader.read(new Uint8Array(4));
    const request = controller.byobRequest;
    request.view.buffer.transfer();
    const chunk = new Uint8Array([1]);
    throws(() => controller.enqueue(chunk), {
      name: 'TypeError',
      message: tsSpec
        ? "The pending read's buffer has been detached"
        : 'The byobRequest.view is zero-length or was detached',
    });
    strictEqual(chunk.buffer.detached, tsSpec);
    strictEqual(controller.byobRequest, request);
    if (tsSpec) {
      throws(() => controller.close(), {
        name: 'RangeError',
        message:
          'byte source closed before producing its declared expectedLength',
      });
      await rejects(read, RangeError);
    } else {
      const reason = new Error('cleanup');
      controller.error(reason);
      await rejects(read, (error) => error === reason);
    }
  },
};

// respondWithNewView() requires a view over the SAME buffer region:
// a foreign buffer throws RangeError on both sides.
export const respondWithNewViewForeignBuffer = {
  async test() {
    const { rs, controller } = byteStream();
    const reader = rs.getReader({ mode: 'byob' });
    const read = reader.read(new Uint8Array(4));
    await scheduler.wait(5);
    const req = controller().byobRequest;
    throws(() => req.respondWithNewView(new Uint8Array([9, 9])), {
      name: 'RangeError',
      message: tsSpec
        ? /same byteLength as the request/
        : 'The underlying ArrayBuffer is not the correct length.',
    });
    const outcome = await Promise.race([
      read.then(() => 'settled'),
      scheduler.wait(50).then(() => 'pending'),
    ]);
    strictEqual(outcome, 'pending');
    await reader.cancel('cleanup');
  },
};

// A view over a RESIZABLE ArrayBuffer can be enqueued; the enqueue
// detaches the buffer (so resize() then throws TypeError) and the bytes
// are delivered (parity).
export const enqueueResizableBuffer = {
  async test() {
    const { rs, controller } = byteStream();
    const rab = new ArrayBuffer(4, { maxByteLength: 16 });
    const view = new Uint8Array(rab, 0, 2);
    view[0] = 1;
    view[1] = 2;
    controller().enqueue(view);
    throws(() => rab.resize(8), TypeError); // detached by enqueue
    const { value, done } = await rs.getReader().read();
    strictEqual(done, false);
    strictEqual(value.byteLength, 2);
    strictEqual(value[1], 2);
    strictEqual(value.buffer.resizable, false);
  },
};

// read(view) with a view over a resizable buffer works on both sides. Its
// result stays resizable, except in TypeScript with spec_compliant_streams
// (ledger #30).
export const readResizableView = {
  async test() {
    const { rs, controller } = byteStream();
    const reader = rs.getReader({ mode: 'byob' });
    const rab = new ArrayBuffer(4, { maxByteLength: 16 });
    const read = reader.read(new Uint8Array(rab));
    await scheduler.wait(5);
    const req = controller().byobRequest;
    if (req !== null) {
      req.view[0] = 3;
      req.respond(1);
    } else {
      controller().enqueue(new Uint8Array([3]));
    }
    const { value, done } = await read;
    strictEqual(done, false);
    strictEqual(value.byteLength, 1);
    strictEqual(value[0], 3);
    strictEqual(value.buffer.resizable, !tsSpec);
  },
};

// A read(view) over a resizable buffer: TypeScript with
// spec_compliant_streams exposes a fixed-length byobRequest buffer, so the
// source cannot shrink it and respond() works; C++ lets it shrink and
// respond() then throws, as TypeScript does without the flag (ledger #30).
export const resizableByobRequestCannotShrink = {
  async test() {
    for (const release of [false, true]) {
      const { rs, controller } = byteStream();
      const reader = rs.getReader({ mode: 'byob' });
      const read = reader.read(
        new Uint8Array(new ArrayBuffer(8, { maxByteLength: 16 }))
      );
      read.catch(() => {});
      await scheduler.wait(5);
      const req = controller().byobRequest;
      strictEqual(req.view.buffer.resizable, !tsSpec);
      if (release) reader.releaseLock();
      if (tsSpec) {
        throws(() => req.view.buffer.resize(0), TypeError);
        req.view.set([1, 2, 3, 4]);
        req.respond(4);
        const { value, done } = release
          ? await rs.getReader().read()
          : await read;
        strictEqual(done, false);
        deepStrictEqual([...value], [1, 2, 3, 4]);
        strictEqual(value.buffer.resizable, false);
      } else {
        req.view.buffer.resize(0);
        throws(() => req.respond(4), {
          name: 'TypeError',
          message: 'Cannot respond with a zero-length or detached view',
        });
        if (!release) {
          const outcome = await Promise.race([
            read.then(() => 'settled'),
            scheduler.wait(50).then(() => 'pending'),
          ]);
          strictEqual(outcome, 'pending');
        }
        await rs.cancel('cleanup').catch(() => {});
        await reader.cancel('cleanup').catch(() => {});
      }
    }
  },
};

// Results built over a resizable buffer handed in by respondWithNewView()
// or by read(view) on a closed stream are fixed-length only in TypeScript
// with spec_compliant_streams (ledger #30).
export const resizableBuffersDeliveredFixedLength = {
  async test() {
    {
      const { rs, controller } = byteStream();
      const reader = rs.getReader({ mode: 'byob' });
      const read = reader.read(new Uint8Array(4));
      await scheduler.wait(5);
      const rab = new ArrayBuffer(4, { maxByteLength: 16 });
      new Uint8Array(rab).set([1, 2, 3, 4]);
      controller().byobRequest.respondWithNewView(new Uint8Array(rab));
      const { value } = await read;
      deepStrictEqual([...value], [1, 2, 3, 4]);
      strictEqual(value.buffer.resizable, !tsSpec);
    }
    {
      const { rs, controller } = byteStream();
      controller().close();
      const { value, done } = await rs
        .getReader({ mode: 'byob' })
        .read(new Uint8Array(new ArrayBuffer(4, { maxByteLength: 16 })));
      strictEqual(done, true);
      strictEqual(value.byteLength, 0);
      strictEqual(value.buffer.resizable, !tsSpec);
    }
  },
};

// A source resizes the buffer of a read(view) over a resizable buffer
// through byobRequest.view.buffer (ledger #30). In C++, as in TypeScript
// without spec_compliant_streams, enqueue() throws while the buffer is
// shorter than the read and leaves the read pending; the buffer the read
// settles with has the length the read gave it again, after close(),
// cancel() or a respond() over a grown buffer. In TypeScript with the flag
// the buffer is fixed-length, so resize() throws.
export const resizedByobRequestBuffer = {
  async test() {
    const setup = async () => {
      const pulled = Promise.withResolvers();
      const { rs, controller } = byteStream({ pull: () => pulled.resolve() });
      const reader = rs.getReader({ mode: 'byob' });
      const read = reader.read(
        new Uint8Array(new ArrayBuffer(8, { maxByteLength: 16 }))
      );
      await pulled.promise;
      return { reader, read, controller: controller() };
    };
    if (tsSpec) {
      const { read, controller } = await setup();
      throws(() => controller.byobRequest.view.buffer.resize(2), TypeError);
      controller.enqueue(new Uint8Array([1, 2, 3]));
      const { value } = await read;
      deepStrictEqual([...value], [1, 2, 3]);
      return;
    }
    for (const end of ['close', 'cancel']) {
      const { reader, read, controller } = await setup();
      controller.byobRequest.view.buffer.resize(2);
      const chunk = new Uint8Array([1, 2, 3]);
      throws(() => controller.enqueue(chunk), {
        name: 'TypeError',
        message: 'The byobRequest.view is zero-length or was detached',
      });
      strictEqual(chunk.buffer.detached, false);
      let settled = false;
      read.then(
        () => (settled = true),
        () => (settled = true)
      );
      await scheduler.wait(1);
      strictEqual(settled, false);
      if (end === 'close') {
        controller.close();
      } else {
        await reader.cancel('cleanup');
      }
      const { value, done } = await read;
      strictEqual(done, true);
      strictEqual(value.byteLength, 0);
      strictEqual(value.buffer.byteLength, 8);
      strictEqual(value.buffer.resizable, true);
    }
    {
      const { read, controller } = await setup();
      const request = controller.byobRequest;
      request.view.buffer.resize(12);
      request.view.set([1, 2]);
      request.respond(2);
      const { value } = await read;
      deepStrictEqual([...value], [1, 2]);
      strictEqual(value.buffer.byteLength, 8);
      strictEqual(value.buffer.resizable, true);
    }
  },
};

// SharedArrayBuffer-backed views, typed arrays and DataViews alike, are
// rejected with TypeError by read(view), readAtLeast(), enqueue() and
// respondWithNewView(): an explicit message under TS, never one leaked
// from a captured getter. Under TS with spec_compliant_streams
// respondWithNewView() also rejects one after close(), where the pending
// read's descriptor stays available for a closed-state response (#19);
// C++ has no byobRequest there, nor does TS without the flag.
export const sharedBuffersRejected = {
  async test() {
    const viewMessage = tsSpec
      ? 'view must not be backed by a SharedArrayBuffer'
      : 'Unabled to use non-detachable ArrayBuffer.';
    const respondMessage = tsSpec
      ? 'view must not be backed by a SharedArrayBuffer'
      : 'Unable to use non-detachable ArrayBuffer.';
    const kinds = {
      Uint8Array: () => new Uint8Array(new SharedArrayBuffer(4)),
      Uint16Array: () => new Uint16Array(new SharedArrayBuffer(4)),
      DataView: () => new DataView(new SharedArrayBuffer(4)),
    };
    for (const [kind, sharedView] of Object.entries(kinds)) {
      const { rs, controller } = byteStream();
      const reader = rs.getReader({ mode: 'byob' });
      await rejects(reader.read(sharedView()), {
        name: 'TypeError',
        message: viewMessage,
      });
      await rejects(reader.readAtLeast(1, sharedView()), {
        name: 'TypeError',
        message: viewMessage,
      });
      throws(() => controller().enqueue(sharedView()), {
        name: 'TypeError',
        message: tsSpec
          ? 'chunk must not be backed by a SharedArrayBuffer'
          : 'The provided ArrayBuffer must be detachable.',
      });
      const read = reader.read(new Uint8Array(4));
      await scheduler.wait(5);
      throws(() => controller().byobRequest.respondWithNewView(sharedView()), {
        name: 'TypeError',
        message: respondMessage,
      });
      controller().enqueue(new Uint8Array([5]));
      deepStrictEqual([...(await read).value], [5], kind);

      if (tsSpec) {
        reader.read(new Uint8Array(4));
        await scheduler.wait(5);
        controller().close();
        throws(
          () =>
            controller().byobRequest.respondWithNewView(
              kind === 'DataView'
                ? new DataView(new SharedArrayBuffer(0))
                : new globalThis[kind](new SharedArrayBuffer(0))
            ),
          { name: 'TypeError', message: respondMessage }
        );
      }
    }
  },
};

// A value that is not a view is rejected with TypeError by read(view),
// readAtLeast(), enqueue() and respondWithNewView(), whose WebIDL
// parameter is an ArrayBufferView. DIVERGENCE (ledger #41): C++ types the
// chunk of enqueue() and the view of respondWithNewView() as a
// BufferSource, so it takes a bare ArrayBuffer as a view over the whole
// buffer: enqueue() detaches it and delivers its bytes, and
// respondWithNewView() accepts one of the request's buffer length. TS
// rejects it as any other non-view: the buffer stays attached, nothing is
// enqueued, and the pending read is left for a later response. TS without
// spec_compliant_streams does as C++ does, with C++'s messages.
export const nonViewArgumentsRejected = {
  async test() {
    for (const value of ['x', {}, undefined, new ArrayBuffer(4)]) {
      const { rs } = byteStream();
      const reader = rs.getReader({ mode: 'byob' });
      await rejects(reader.read(value), {
        name: 'TypeError',
        message: tsSpec
          ? 'view must be an ArrayBufferView'
          : "Failed to execute 'read' on 'ReadableStreamBYOBReader': parameter 1 is not of type 'ArrayBufferView'.",
      });
      await rejects(reader.readAtLeast(1, value), {
        name: 'TypeError',
        message: tsSpec
          ? 'view must be an ArrayBufferView'
          : "Failed to execute 'readAtLeast' on 'ReadableStreamBYOBReader': parameter 2 is not of type 'ArrayBufferView'.",
      });
    }
    for (const value of ['x', {}, undefined]) {
      const { rs, controller } = byteStream();
      throws(() => controller().enqueue(value), {
        name: 'TypeError',
        message: tsSpec
          ? 'chunk must be an ArrayBufferView'
          : "Failed to execute 'enqueue' on 'ReadableByteStreamController': parameter 1 is not of type 'BufferSource'.",
      });
      const reader = rs.getReader({ mode: 'byob' });
      const read = reader.read(new Uint8Array(4));
      await scheduler.wait(5);
      throws(() => controller().byobRequest.respondWithNewView(value), {
        name: 'TypeError',
        message: tsSpec
          ? 'view must be an ArrayBufferView'
          : "Failed to execute 'respondWithNewView' on 'ReadableStreamBYOBRequest': parameter 1 is not of type 'BufferSource'.",
      });
      controller().enqueue(new Uint8Array([5]));
      deepStrictEqual([...(await read).value], [5]);
    }

    {
      const { rs, controller } = byteStream();
      const buffer = new Uint8Array([1, 2, 3]).buffer;
      if (tsSpec) {
        throws(() => controller().enqueue(buffer), {
          name: 'TypeError',
          message: 'chunk must be an ArrayBufferView',
        });
        strictEqual(buffer.detached, false);
        controller().close();
        strictEqual((await rs.getReader().read()).done, true);
      } else {
        controller().enqueue(buffer);
        strictEqual(buffer.detached, true);
        deepStrictEqual([...(await rs.getReader().read()).value], [1, 2, 3]);
      }
    }
    {
      const { rs, controller } = byteStream();
      const read = rs.getReader({ mode: 'byob' }).read(new Uint8Array(4));
      await scheduler.wait(5);
      const buffer = new Uint8Array([9, 8, 7, 6]).buffer;
      if (tsSpec) {
        throws(() => controller().byobRequest.respondWithNewView(buffer), {
          name: 'TypeError',
          message: 'view must be an ArrayBufferView',
        });
        strictEqual(buffer.detached, false);
        controller().enqueue(new Uint8Array([5]));
        deepStrictEqual([...(await read).value], [5]);
      } else {
        controller().byobRequest.respondWithNewView(buffer);
        strictEqual(buffer.detached, true);
        deepStrictEqual([...(await read).value], [9, 8, 7, 6]);
      }
    }
  },
};

// WebIDL converts a method's arguments before its steps run, so a value
// that is not a view fails as such at respondWithNewView() on an
// invalidated request, and at enqueue() once the stream has closed or
// errored; so does a zero-length chunk, which enqueue() checks (spec steps
// 1-2) before the stream's state. Parity; TS uses C++'s messages without
// spec_compliant_streams.
export const viewConvertedBeforeMethodSteps = {
  async test() {
    const { rs, controller } = byteStream();
    const read = rs.getReader({ mode: 'byob' }).read(new Uint8Array(4));
    await scheduler.wait(5);
    const request = controller().byobRequest;
    request.view[0] = 1;
    request.respond(1);
    await read;
    throws(() => request.respondWithNewView('x'), {
      name: 'TypeError',
      message: tsSpec
        ? 'view must be an ArrayBufferView'
        : "Failed to execute 'respondWithNewView' on 'ReadableStreamBYOBRequest': parameter 1 is not of type 'BufferSource'.",
    });

    for (const end of [(c) => c.close(), (c) => c.error(new Error('boom'))]) {
      const { controller } = byteStream();
      end(controller());
      throws(() => controller().enqueue('x'), {
        name: 'TypeError',
        message: tsSpec
          ? 'chunk must be an ArrayBufferView'
          : "Failed to execute 'enqueue' on 'ReadableByteStreamController': parameter 1 is not of type 'BufferSource'.",
      });
      throws(() => controller().enqueue(new Uint8Array(0)), {
        name: 'TypeError',
        message: tsSpec
          ? 'chunk must have a non-zero byteLength'
          : 'Cannot enqueue a zero-length ArrayBuffer.',
      });
    }
  },
};

// Non-detachable buffers (WebAssembly.Memory) are rejected with
// TypeError from both enqueue() and read(view).
export const nonDetachableBuffersRejected = {
  async test() {
    const { controller } = byteStream();
    const mem = new WebAssembly.Memory({ initial: 1 });
    const view = new Uint8Array(mem.buffer, 0, 4);
    throws(() => controller().enqueue(view), {
      name: 'TypeError',
      message: tsSpec
        ? 'ArrayBuffer is not detachable and could not be cloned.'
        : 'The provided ArrayBuffer must be detachable.',
    });
    const { rs: rs2 } = byteStream();
    await rejects(
      rs2.getReader({ mode: 'byob' }).read(new Uint8Array(mem.buffer, 0, 4)),
      {
        name: 'TypeError',
        message: tsSpec
          ? 'ArrayBuffer is not detachable and could not be cloned.'
          : 'Unabled to use non-detachable ArrayBuffer.',
      }
    );
  },
};

// A source that detaches the buffer of a pending read(view), through
// byobRequest.view, and then closes: the read resolves done with an empty
// view, though the bytes' memory is gone (parity).
export const detachedByobRequestBufferClose = {
  async test() {
    const { rs, controller } = byteStream();
    const reader = rs.getReader({ mode: 'byob' });
    const read = reader.read(new Uint8Array(8));
    await scheduler.wait(0);
    const { buffer } = controller().byobRequest.view;
    structuredClone(buffer, { transfer: [buffer] });
    controller().close();
    const { value, done } = await read;
    strictEqual(done, true);
    strictEqual(value.byteLength, 0);
    await reader.closed;
  },
};
