// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// ReadableByteStreamController and its byobRequest: auto-allocation,
// request lifecycle around enqueue(), and close() interactions with
// partially-filled BYOB reads.

import { strictEqual, ok, throws, deepStrictEqual } from 'node:assert';
import { tsSpec, usingTsImpl } from 'which-impl';
import { assertFractionalFillError, drainBytes, rejectionOf } from 'helpers';

// DIVERGENCE (the subject of the streams_no_default_auto_allocate_
// chunk_size flag): with a DEFAULT reader and no autoAllocateChunkSize,
// C++ auto-allocates anyway — pull() sees a byobRequest with a real
// view; TypeScript follows the spec and reports byobRequest null. The
// C++ default allocation is 4096 bytes.
export const byobRequestOnDefaultRead = {
  async test() {
    let seen = 'not-pulled';
    const rs = new ReadableStream({
      type: 'bytes',
      pull(c) {
        seen =
          c.byobRequest === null
            ? 'null'
            : `view(${c.byobRequest.view.byteLength})`;
        c.enqueue(new Uint8Array([1]));
      },
    });
    strictEqual((await rs.getReader().read()).value[0], 1);
    if (usingTsImpl) {
      strictEqual(seen, 'null');
    } else {
      ok(seen === 'view(4096)', `unexpected allocation: ${seen}`);
    }
  },
};

// enqueue() discards the outstanding (auto-allocated) byobRequest: it is
// null right after the enqueue (pinned per implementation; under
// TypeScript there was no request to begin with — see
// byobRequestOnDefaultRead).
export const enqueueDiscardsByobRequest = {
  async test() {
    let states;
    const rs = new ReadableStream({
      type: 'bytes',
      pull(c) {
        const before = c.byobRequest === null ? 'null' : 'req';
        c.enqueue(new Uint8Array([7]));
        const after = c.byobRequest === null ? 'null' : 'req';
        states = `${before},${after}`;
      },
    });
    strictEqual((await rs.getReader().read()).value[0], 7);
    strictEqual(states, usingTsImpl ? 'null,null' : 'req,null');
  },
};

// DIVERGENCE (the WPT general.any close-with-partial seed): closing with
// a partially-filled pending read(view) must error the stream under the
// spec — TypeScript with spec_compliant_streams throws from close() and
// rejects the read and closed with the same TypeError. C++ lets close()
// succeed, resolves the read with an EMPTY view and done=false, and
// fulfills closed, as TypeScript does without the flag.
export const closeWithPartiallyFilledView = {
  async test() {
    let controller;
    const rs = new ReadableStream({
      type: 'bytes',
      start(c) {
        controller = c;
      },
    });
    const reader = rs.getReader({ mode: 'byob' });
    const readP = reader.read(new Uint16Array(1));
    controller.enqueue(new Uint8Array([1])); // 1 of 2 bytes: partial
    if (tsSpec) {
      const expected = {
        name: 'TypeError',
        message: 'Insufficient bytes to fill elements in the given view',
      };
      throws(() => controller.close(), expected);
      assertFractionalFillError(await rejectionOf(readP));
      assertFractionalFillError(await rejectionOf(reader.closed));
    } else {
      controller.close();
      const r = await readP;
      strictEqual(r.done, false);
      ok(r.value instanceof Uint16Array);
      strictEqual(r.value.byteLength, 0);
      strictEqual(await reader.closed, undefined);
    }
  },
};

// DIVERGENCE (ledger #7, on a detached body): a fractional element fill
// at close() under a Request body carried into new Request(request), which
// detaches it — with the stream as the source's own and as a tee branch.
// TypeScript with spec_compliant_streams errors the body: the read rejects
// with TypeError, and so does closed. On the source's own stream close()
// throws it too; on a tee branch close() succeeds and the sibling receives
// every byte (see teeBranchFractionalCloseErrorsBranch). C++ ends the body
// cleanly without the trailing byte, as TypeScript does without the
// flag.
//
// Two shapes: a read still pending at close() with 1 byte filled, and a
// read issued after close() (3 bytes enqueued; the first read takes the
// whole element, the next meets the trailing byte).
export const closeWithPartiallyFilledViewDetached = {
  async test() {
    const expected = 'Insufficient bytes to fill elements in the given view';
    for (const pendingAtClose of [true, false]) {
      for (const teed of [false, true]) {
        let controller;
        let rs = new ReadableStream({
          type: 'bytes',
          start(c) {
            controller = c;
          },
        });
        let sibling;
        if (teed) [rs, sibling] = rs.tee();
        const request = new Request('http://test/', {
          method: 'POST',
          body: rs,
          duplex: 'half',
        });
        const reader = new Request(request).body.getReader({ mode: 'byob' });
        const first = reader.read(new Uint16Array(4));
        await scheduler.wait(5);
        const bytes = pendingAtClose ? [1] : [1, 2, 3];
        controller.enqueue(new Uint8Array(bytes));
        if (tsSpec && pendingAtClose && !teed) {
          throws(() => controller.close(), {
            name: 'TypeError',
            message: expected,
          });
        } else {
          controller.close();
        }
        let last = first;
        if (!pendingAtClose) {
          strictEqual((await first).value.length, 1);
          last = reader.read(new Uint16Array(4));
        }
        if (tsSpec) {
          const error = await rejectionOf(last);
          assertFractionalFillError(error);
          strictEqual(await rejectionOf(reader.closed), error);
        } else {
          const r = await last;
          // A read pending at close() settles with the tail shape; one
          // issued after it finds the stream closed.
          strictEqual(r.done, !pendingAtClose);
          strictEqual(r.value.byteLength, 0);
          strictEqual(await reader.closed, undefined);
        }
        if (teed) {
          deepStrictEqual([...(await drainBytes(sibling))], bytes);
        }
      }
    }
  },
};

// read(view) against a closed stream resolves done with an EMPTY view
// over the same-sized buffer (parity under the pinned
// internal_stream_byob_return_view flag).
export const readAfterCloseReturnsEmptyView = {
  async test() {
    let controller;
    const rs = new ReadableStream({
      type: 'bytes',
      start(c) {
        controller = c;
      },
    });
    controller.close();
    const { value, done } = await rs
      .getReader({ mode: 'byob' })
      .read(new Uint8Array(4));
    ok(done);
    ok(value instanceof Uint8Array);
    strictEqual(value.byteLength, 0);
    strictEqual(value.buffer.byteLength, 4);
  },
};

// read(view) against a cancelled stream resolves the same way, on a
// JS-backed stream, a tee branch and a native body (parity).
export const readAfterCancelReturnsEmptyView = {
  async test() {
    const js = new ReadableStream({ type: 'bytes' }).getReader({
      mode: 'byob',
    });
    await js.cancel();
    const [branch] = new ReadableStream({ type: 'bytes' }).tee();
    const teed = branch.getReader({ mode: 'byob' });
    // A lone branch's cancel pends until its sibling cancels too.
    teed.cancel();
    for (const reader of [js, teed]) {
      const buffer = new ArrayBuffer(8);
      const { value, done } = await reader.read(new Uint16Array(buffer, 2, 2));
      ok(done);
      strictEqual(buffer.byteLength, 0);
      ok(value instanceof Uint16Array);
      strictEqual(value.byteOffset, 2);
      strictEqual(value.byteLength, 0);
      strictEqual(value.buffer.byteLength, 8);
    }

    const native = new Response('hello').body.getReader({ mode: 'byob' });
    await native.cancel();
    const { value, done } = await native.read(new Uint8Array(8));
    ok(done);
    ok(value instanceof Uint8Array);
    strictEqual(value.byteLength, 0);
    strictEqual(value.buffer.byteLength, 8);
  },
};

// read(view) transfers the caller's buffer immediately (the pinned
// streams_byob_reader_detaches_buffer behavior) and delivers the bytes
// in a fresh view over the transferred buffer (parity).
export const readDetachesCallerBuffer = {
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
    const readP = reader.read(view);
    strictEqual(view.byteLength, 0); // detached at call time
    controller.enqueue(new Uint8Array([1, 2]));
    const { value, done } = await readP;
    strictEqual(done, false);
    strictEqual(value.byteLength, 2);
    strictEqual(value[0], 1);
    strictEqual(value[1], 2);
  },
};

// close() while an UNFILLED BYOB read is pending: the read resolves done
// with an empty view over the transferred buffer (parity; under
// TypeScript the parked read settles via the deferred end-of-data
// settlement, one microtask after close(); its descriptor remains
// available for a later respond(0)).
export const closeWithPendingUnfilledByobRead = {
  async test() {
    let controller;
    const rs = new ReadableStream({
      type: 'bytes',
      start(c) {
        controller = c;
      },
    });
    const reader = rs.getReader({ mode: 'byob' });
    const readP = reader.read(new Uint8Array(16));
    controller.close();
    const outcome = await Promise.race([
      readP.then(
        (r) => ({ state: 'fulfilled', r }),
        () => ({ state: 'rejected' })
      ),
      scheduler.wait(250).then(() => ({ state: 'pending' })),
    ]);
    strictEqual(outcome.state, 'fulfilled');
    strictEqual(outcome.r.done, true);
    strictEqual(outcome.r.value.byteLength, 0);
    await reader.closed;
  },
};

// DIVERGENCE (ledger #43, the close() half of #22's default reads):
// close() while a default read is pending, with or without
// autoAllocateChunkSize. TypeScript with spec_compliant_streams resolves
// the read done with value undefined (spec: ReadableStreamClose runs the
// read request's close steps); C++ resolves it done with a zero-length
// Uint8Array, as TypeScript does without the flag.
export const closeWithPendingDefaultRead = {
  async test() {
    const sources = {
      default: {},
      autoAllocate: { autoAllocateChunkSize: 8 },
    };
    for (const [name, source] of Object.entries(sources)) {
      let controller;
      const rs = new ReadableStream({
        type: 'bytes',
        ...source,
        start(c) {
          controller = c;
        },
      });
      const reader = rs.getReader();
      const read = reader.read();
      controller.close();
      const { done, value } = await read;
      strictEqual(done, true, name);
      if (tsSpec) {
        strictEqual(value, undefined, name);
      } else {
        ok(value instanceof Uint8Array, name);
        strictEqual(value.byteLength, 0, name);
      }
      await reader.closed;
    }
  },
};

// DIVERGENCE (ledger #23, the byte mirror of readable #18): error() while
// a close() is still pending (bytes queued). Per spec the stream is still
// "readable", so the TypeScript implementation reports desiredSize as
// hwm minus the queued bytes (-2) before the error, then errors the
// stream: the queued bytes are discarded and default and BYOB reads, and
// closed, reject with the error. The C++ implementation treats the
// requested close as final, as TypeScript does without
// spec_compliant_streams: desiredSize is already 0, the late error is
// ignored and the bytes drain to a clean close.
export const errorAfterCloseWithQueuedBytes = {
  async test() {
    const err = new Error('late');
    for (const mode of [undefined, 'byob']) {
      let controller;
      const rs = new ReadableStream({
        type: 'bytes',
        start(c) {
          controller = c;
        },
      });
      controller.enqueue(new Uint8Array([1, 2]));
      controller.close();
      strictEqual(controller.desiredSize, tsSpec ? -2 : 0);
      controller.error(err);
      const reader = rs.getReader({ mode });
      const read = () =>
        mode === 'byob' ? reader.read(new Uint8Array(4)) : reader.read();
      if (tsSpec) {
        strictEqual(controller.desiredSize, null);
        strictEqual(await rejectionOf(read()), err);
        strictEqual(await rejectionOf(reader.closed), err);
      } else {
        strictEqual(controller.desiredSize, 0);
        const first = await read();
        strictEqual(first.done, false);
        strictEqual(first.value.byteLength, 2);
        strictEqual((await read()).done, true);
        await reader.closed;
      }
    }
  },
};

// DIVERGENCE (ledger #23, the byte mirror of readable #18): cancel()
// while a close() is still pending (bytes queued). Per spec the stream is
// still "readable", so the TypeScript implementation calls the source's
// cancel(). The C++ implementation's close() clears the source's
// algorithms at once, as TypeScript does without spec_compliant_streams:
// the cancel resolves without calling it.
export const cancelAfterCloseWithQueuedBytes = {
  async test() {
    const reasons = [];
    let controller;
    const rs = new ReadableStream({
      type: 'bytes',
      start(c) {
        controller = c;
      },
      cancel(reason) {
        reasons.push(reason);
      },
    });
    controller.enqueue(new Uint8Array([1, 2]));
    controller.close();
    strictEqual(await rs.cancel('stop'), undefined);
    deepStrictEqual(reasons, tsSpec ? ['stop'] : []);
  },
};

export const controllerType = {
  async test() {
    let c;
    new ReadableStream({
      type: 'bytes',
      start(ctrl) {
        c = ctrl;
      },
    });
    strictEqual(c instanceof ReadableByteStreamController, true);
  },
};

// cancel() while a partially filled pull-into is pending (WPT
// 'cancel() with partially filled pending pull() request'). DIVERGENCE
// (ledger #21): a partial enqueue invalidates the original request on
// both sides; TypeScript with spec_compliant_streams exposes a fresh
// request with a view shrunk to the remaining byte count (spec), while
// C++ exposes null, as TypeScript does without the flag. Cancellation
// discards the partial bytes, with the result shape diverging (#22; the
// TypeScript shape without spec_compliant_streams is C++'s).
export const cancelWithPartiallyFilledPull = {
  async test() {
    const events = [];
    let controller;
    const rs = new ReadableStream({
      type: 'bytes',
      start(c) {
        controller = c;
      },
      cancel(reason) {
        events.push(`cancel:${reason}`);
      },
    });
    const reader = rs.getReader({ mode: 'byob' });
    const readP = reader.read(new Uint16Array(1)); // wants 2 bytes
    const initialRequest = controller.byobRequest;
    strictEqual(initialRequest.view.byteLength, 2);
    controller.enqueue(new Uint8Array([0x11])); // partial: 1 byte
    strictEqual(initialRequest.view, null);
    if (tsSpec) {
      const remainingRequest = controller.byobRequest;
      ok(remainingRequest !== initialRequest);
      strictEqual(remainingRequest.view.byteLength, 1);
    } else {
      strictEqual(controller.byobRequest, null);
    }
    await scheduler.wait(1);
    const cancelP = reader.cancel('why');
    const read = await Promise.race([
      readP.then(
        (r) =>
          `read:done=${r.done},len=${r.value ? r.value.byteLength : 'undef'}`,
        (e) => `read-rejected:${e.name}`
      ),
      scheduler.wait(200).then(() => 'read:pending'),
    ]);
    const cancel = await Promise.race([
      cancelP.then(
        () => 'cancel:fulfilled',
        (e) => `cancel-rejected:${e.name}`
      ),
      scheduler.wait(200).then(() => 'cancel:pending'),
    ]);
    strictEqual(
      read,
      tsSpec ? 'read:done=true,len=undef' : 'read:done=true,len=0'
    );
    strictEqual(cancel, 'cancel:fulfilled');
    strictEqual(events.join(','), 'cancel:why');
  },
};

// read(view) then immediate cancel() (WPT 'getReader(), read(view),
// then cancel()'): DIVERGENCE — C++ starts a stream with no start() at
// once, so the read pulls and pull runs BEFORE the cancel hook, as in
// TypeScript without spec_compliant_streams. With it, TypeScript has not
// started yet and never pulls (spec: the cancel wins). The read resolves
// done on both.
export const readViewThenCancelOrdering = {
  async test() {
    const events = [];
    const rs = new ReadableStream({
      type: 'bytes',
      pull() {
        events.push('pull');
      },
      cancel(reason) {
        events.push(`cancel:${reason}`);
      },
    });
    const reader = rs.getReader({ mode: 'byob' });
    const readP = reader.read(new Uint8Array(4));
    const cancelP = reader.cancel('stop');
    await Promise.all([
      readP.then((r) => events.push(`read:done=${r.done}`)),
      cancelP,
    ]);
    strictEqual(
      events.join(','),
      tsSpec ? 'cancel:stop,read:done=true' : 'pull,cancel:stop,read:done=true'
    );
  },
};

// DIVERGENCE (ledger #49): close() twice and enqueue() after close throw
// TypeError on both sides, with C++'s messages except under TypeScript
// with spec_compliant_streams.
export const byteControllerCloseTerminality = {
  test() {
    let controller;
    new ReadableStream({
      type: 'bytes',
      start(c) {
        controller = c;
      },
    });
    controller.close();
    throws(() => controller.close(), {
      name: 'TypeError',
      message: tsSpec
        ? 'Cannot close a stream that is already closed or closing'
        : 'This ReadableStream is closed.',
    });
    throws(() => controller.enqueue(new Uint8Array([1])), {
      name: 'TypeError',
      message: tsSpec
        ? 'Cannot enqueue a chunk into a stream that is closed or closing'
        : 'This ReadableByteStreamController is closed.',
    });
  },
};
