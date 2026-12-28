// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Canceling the readable side propagates an error to the writable side.
//
// How the cancel reason surfaces deliberately diverges between the
// implementations, and both sides are asserted below (see
// propagation-helpers.js):
// - TypeScript with spec_compliant_streams: the original reason instance
//   surfaces everywhere — pending write, pending close, writer.closed, and
//   subsequent writes.
// - C++: the reason reaches the writable side through a kj::Exception
//   boundary, so it surfaces as a re-created Error carrying the same
//   message — unlike abort, where writer.closed sees the original instance.
//   A write after a plain cancel rejects with that re-created reason (the
//   stream is in an errored state), but if a close() was already in flight
//   when the cancel landed, later writes reject with a generic TypeError
//   ("This WritableStream has been closed.") instead. TypeScript without
//   the flag does as C++ does.

import { ok, strictEqual, deepStrictEqual } from 'node:assert';
import { tsSpec } from 'which-impl';
import { captureRejection, assertRejectsWithReason } from 'propagation-helpers';

export const cancelRejectsPendingWriteAndClose = {
  async test() {
    const reason = new Error('cancel reason');
    const { readable, writable } = new IdentityTransformStream();
    const writer = writable.getWriter();
    const reader = readable.getReader();
    const writePromise = writer.write(new TextEncoder().encode('test'));
    const closePromise = writer.close();
    const writerClosed = writer.closed;
    await reader.cancel(reason);
    await assertRejectsWithReason(writePromise, reason);
    await assertRejectsWithReason(closePromise, reason);
    await assertRejectsWithReason(writerClosed, reason);
    // A write after the (cancelled) close diverges: C++ reports the stream
    // as closed rather than surfacing the cancel reason, which TypeScript
    // with spec_compliant_streams surfaces.
    const err = await captureRejection(writer.write(new Uint8Array([1])));
    if (tsSpec) {
      strictEqual(err, reason);
    } else {
      ok(err instanceof TypeError);
      strictEqual(err.message, 'This WritableStream has been closed.');
    }
  },
};

export const cancelRejectsSubsequentWrites = {
  async test() {
    // With no close() in flight, the next write rejects with the cancel
    // reason in both implementations (re-created in C++ and in TypeScript
    // without spec_compliant_streams, which error the writable only at
    // that write).
    const reason = new Error('cancel reason');
    const { readable, writable } = new IdentityTransformStream();
    const writer = writable.getWriter();
    await readable.cancel(reason);
    await assertRejectsWithReason(writer.write(new Uint8Array([1])), reason);
  },
};

export const pipeRejectsWithReasonWithoutFrames = {
  async test() {
    // C++ re-creates the reason as the pipe's KJ promise settles, with no
    // JavaScript on the stack, so its stack has no frames. TypeScript
    // without spec_compliant_streams does the same; with the flag, the pipe
    // rejects with the original reason.
    for (const Type of [
      Error,
      EvalError,
      RangeError,
      ReferenceError,
      SyntaxError,
      TypeError,
      URIError,
    ]) {
      const reason = new Type('canceled');
      const { readable, writable } = new IdentityTransformStream();
      await readable.cancel(reason);
      const err = await captureRejection(
        new Response('foo bar').body.pipeTo(writable)
      );
      if (tsSpec) {
        strictEqual(err, reason);
      } else {
        ok(err !== reason);
        strictEqual(err.stack, `${Type.name}: canceled`);
      }
    }
  },
};

export const pipeCancellationWinsOverLaterReadableCancel = {
  async test() {
    // The C++ implementation cancels the pending sink write when pipeTo() is aborted. That
    // disconnection must become the transform's terminal error before a later readable.cancel()
    // can supply a different reason. TypeScript without spec_compliant_streams does the same.
    // With the flag, TypeScript has no corresponding KJ operation: the aborted pipe waits for
    // its write, which waits for a read (not asserted).
    if (tsSpec) return;

    const source = new Response(new Uint8Array([1])).body;
    const transform = new IdentityTransformStream();
    const abortController = new AbortController();
    const pipePromise = source.pipeTo(transform.writable, {
      signal: abortController.signal,
      preventAbort: true,
      preventCancel: true,
    });

    await scheduler.wait(0);
    abortController.abort(new Error('pipe canceled'));
    await captureRejection(pipePromise);

    await transform.readable.cancel(new Error('later readable cancel'));
    const writer = transform.writable.getWriter();
    const error = await captureRejection(writer.write(new Uint8Array([2])));
    strictEqual(error.message, 'Network connection lost.');
  },
};

export const cancelResolvesReaderClosedPromise = {
  async test() {
    // The canceling reader's own closed promise resolves (with undefined),
    // it does not reject.
    const { readable } = new IdentityTransformStream();
    const reader = readable.getReader();
    await reader.cancel();
    strictEqual(await reader.closed, undefined);
  },
};

export const cancelledReaderReadsResolveDone = {
  async test() {
    // After cancel, the canceling reader's own reads resolve done rather
    // than rejecting.
    const { readable } = new IdentityTransformStream();
    const reader = readable.getReader();
    await reader.cancel(new Error('cancel reason'));
    const { done } = await reader.read();
    strictEqual(done, true);
  },
};

// A read still pending when the canceling reader cancels (ledger #20): the
// TypeScript implementation with spec_compliant_streams resolves it done,
// per spec; the C++ implementation, and TypeScript without the flag, settle
// it by rejecting it — with the re-created cancel reason, or with "Stream
// was cancelled." for a bare cancel(). The reader's closed promise resolves
// in both.
export const cancelSettlesPendingRead = {
  async test() {
    for (const reason of [new Error('cancel reason'), undefined]) {
      const { readable } = new IdentityTransformStream();
      const reader = readable.getReader();
      const pending = reader.read();
      const outcome = pending.then(
        (result) => ({ result }),
        (error) => ({ error })
      );
      await reader.cancel(reason);
      if (tsSpec) {
        deepStrictEqual(await outcome, {
          result: { value: undefined, done: true },
        });
      } else if (reason === undefined) {
        const { error } = await outcome;
        ok(error instanceof Error);
        strictEqual(error.message, 'Stream was cancelled.');
      } else {
        await assertRejectsWithReason(pending, reason);
      }
      strictEqual(await reader.closed, undefined);
    }
  },
};
