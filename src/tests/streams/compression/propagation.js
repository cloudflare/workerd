// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Abort/cancel propagation across the codec. Two divergences:
// - The canceling reader's own parked read: C++, and TypeScript without
//   spec_compliant_streams, reject it with the cancel reason; TypeScript
//   with the flag resolves it done per WHATWG.
// - readable.cancel() reaching the writable side: TypeScript with
//   spec_compliant_streams errors the writable (writer.closed rejects with
//   the reason); under C++, and TypeScript without the flag, the writable
//   is left untouched and writer.closed stays pending until the next write,
//   which rejects with the reason re-created across kj.

import { notStrictEqual, strictEqual, rejects } from 'node:assert';
import { tsSpec } from 'which-impl';

function macrotask() {
  return new Promise((resolve) => setTimeout(resolve, 0));
}

export const abortRejectsPendingRead = {
  async test() {
    const { writable, readable } = new CompressionStream('deflate');
    const reader = readable.getReader();
    const writer = writable.getWriter();
    const readPromise = reader.read();
    writer.abort(new Error('boom'));
    await rejects(readPromise, { message: 'boom' });
  },
};

export const cancelSettlesPendingRead = {
  async test() {
    const { readable } = new CompressionStream('deflate');
    const reader = readable.getReader();
    const readPromise = reader.read();
    reader.cancel(new Error('boom'));
    if (tsSpec) {
      strictEqual((await readPromise).done, true);
    } else {
      await rejects(readPromise, { message: 'boom' });
    }
  },
};

export const abortErrorsBothSides = {
  async test() {
    const cs = new CompressionStream('gzip');
    const writer = cs.writable.getWriter();
    await writer.write(new TextEncoder().encode('partial'));
    await writer.abort(new Error('abandon'));
    await rejects(cs.readable.getReader().read(), /abandon/);
  },
};

export const abortReasonIdentity = {
  async test() {
    // The reason reaching a pending READ diverges: C++ re-creates the
    // error across the kj boundary (same type and message under the pinned
    // enhanced_error_serialization, different instance), as TypeScript
    // does without spec_compliant_streams; TypeScript under the flag
    // delivers the original instance. writer.closed receives the ORIGINAL
    // instance in all three.
    const cs = new CompressionStream('gzip');
    const writer = cs.writable.getWriter();
    const reader = cs.readable.getReader();
    const reason = new RangeError('boom');
    const readPromise = reader.read();
    const closedExpectation = rejects(writer.closed, (err) => err === reason);
    await writer.abort(reason);
    await rejects(readPromise, (err) => {
      strictEqual(err.constructor, RangeError);
      strictEqual(err.message, 'boom');
      strictEqual(err === reason, tsSpec);
      return true;
    });
    await closedExpectation;
  },
};

export const writeAfterAbortDiverges = {
  async test() {
    const cs = new CompressionStream('gzip');
    const writer = cs.writable.getWriter();
    const reason = new RangeError('gone');
    await writer.abort(reason);
    await rejects(writer.write(new Uint8Array(1)), (err) => {
      if (tsSpec) {
        strictEqual(err, reason);
      } else {
        strictEqual(err.constructor, TypeError);
        strictEqual(err.message, 'This WritableStream has been closed.');
      }
      return true;
    });
  },
};

export const nonErrorAbortReasonSurfacing = {
  async test() {
    // A string abort reason reaches a pending read as an Error whose
    // message is the string under C++ (kj re-creation) and TypeScript
    // without spec_compliant_streams; TypeScript under the flag delivers
    // the original string value itself.
    const cs = new CompressionStream('gzip');
    const writer = cs.writable.getWriter();
    const reader = cs.readable.getReader();
    const readPromise = reader.read();
    await writer.abort('just a string');
    await rejects(readPromise, (err) => {
      if (tsSpec) {
        strictEqual(err, 'just a string');
      } else {
        strictEqual(err.constructor, Error);
        strictEqual(err.message, 'just a string');
      }
      return true;
    });
  },
};

export const writesAfterQueuedCloseReject = {
  async test() {
    // Writes issued after close() has been queued (same synchronous turn,
    // before the sink processes the close) all reject without disturbing
    // the close or the already-written output.
    const cs = new CompressionStream('gzip');
    const ds = new DecompressionStream('gzip');
    const writer = cs.writable.getWriter();
    await writer.write(new TextEncoder().encode('kept'));
    const closePromise = writer.close();
    const expectedMsg = tsSpec
      ? 'Cannot write to a stream that is closing or closed'
      : 'This WritableStream has been closed.';
    const rejections = [];
    for (let i = 0; i < 3; i++) {
      rejections.push(
        rejects(writer.write(new Uint8Array(65536)), (err) => {
          strictEqual(err.constructor, TypeError);
          strictEqual(err.message, expectedMsg);
          return true;
        })
      );
    }
    await Promise.all(rejections);
    await closePromise;
    // The output round-trips to exactly the accepted bytes.
    const dw = ds.writable.getWriter();
    const collected = [];
    const drained = (async () => {
      for await (const chunk of ds.readable) {
        collected.push(...chunk);
      }
    })();
    for await (const chunk of cs.readable) {
      await dw.write(chunk);
    }
    await dw.close();
    await drained;
    strictEqual(new TextDecoder().decode(new Uint8Array(collected)), 'kept');
  },
};

export const cancelReadableWritableAftermath = {
  async test() {
    const cs = new CompressionStream('gzip');
    const reason = new Error('no more');
    await cs.readable.cancel(reason);
    const writer = cs.writable.getWriter();
    if (tsSpec) {
      await rejects(writer.closed, (e) => e === reason);
    } else {
      let state = 'pending';
      writer.closed.then(
        () => (state = 'resolved'),
        () => (state = 'rejected')
      );
      await macrotask();
      await macrotask();
      strictEqual(state, 'pending');
      await rejects(writer.write(new Uint8Array(1)), (e) => {
        notStrictEqual(e, reason);
        strictEqual(e.constructor, Error);
        strictEqual(e.message, 'no more');
        return true;
      });
      strictEqual(state, 'rejected');
    }
  },
};

// An abort errors the readable inside the call, so a read made next cannot
// take the output already queued there (parity).
export const abortErrorsReadableInsideCall = {
  async test() {
    const { readable, writable } = new CompressionStream('gzip');
    const writer = writable.getWriter();
    await writer.write(new Uint8Array(3));
    const aborted = writer.abort(new Error('boom'));
    await rejects(readable.getReader().read(), { message: 'boom' });
    await aborted;
  },
};

// Writes made before the readable is cancelled, and a close behind them. C++'s
// codec takes each inside write(), so they fulfill, and a later write rejects
// with the reason. With spec_compliant_streams the cancel errors the writable.
export const writesQueuedBeforeCancel = {
  async test() {
    for (const closes of [false, true]) {
      const { readable, writable } = new CompressionStream('gzip');
      const writer = writable.getWriter();
      writer.closed.catch(() => {});
      const pending = [];
      for (let i = 0; i < 3; i++) {
        pending.push(writer.write(new Uint8Array(10)));
      }
      if (closes) pending.push(writer.close());
      const settled = Promise.allSettled(pending);
      const cancelled = readable.cancel(new Error('stop'));
      const late = closes ? undefined : writer.write(new Uint8Array(1));
      late?.catch(() => {});
      for (const { status, reason } of await settled) {
        strictEqual(status, tsSpec ? 'rejected' : 'fulfilled');
        strictEqual(reason?.message, tsSpec ? 'stop' : undefined);
      }
      if (late !== undefined) await rejects(late, { message: 'stop' });
      await cancelled;
    }
  },
};
