// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// What body consumption (text/arrayBuffer/bytes/json) does when it fails
// on the consumer's side rather than the source's: the stream is cancelled
// with the failure, so the source's cancel() runs and pulls stop, and the
// stream stays locked (PARITY). DIVERGENCE (ledger #21): a default source
// or a TransformStream readable declaring `expectedLength` and delivering
// more, or closing short of it, is such a failure in TypeScript; C++
// consumption ignores the declaration. A body whose receiver goes away
// mid-upload is another: the source is canceled in both, with a reason
// that diverges (ledger #38).

import { strictEqual, deepStrictEqual, ok, rejects, throws } from 'node:assert';
import { tsSpec } from 'which-impl';

const enc = new TextEncoder();
const kNotBytes = 'This ReadableStream did not return bytes.';

// A source whose second pull enqueues a non-byte chunk, recording pulls and
// the cancel reason.
function nonByteSource(log) {
  let controller;
  const rs = new ReadableStream({
    start(c) {
      controller = c;
      c.enqueue(enc.encode('ok'));
    },
    pull(c) {
      log.pulls++;
      c.enqueue(log.pulls === 1 ? 'not bytes' : enc.encode('late'));
    },
    cancel(reason) {
      log.cancel = reason;
    },
  });
  return { rs, controller };
}

// A non-byte chunk rejects the consumer and cancels the source with the
// same TypeError; nothing is pulled afterwards (the count at rejection
// differs: TypeScript pulls on reading the last queued chunk, ledger #5),
// the stream stays locked (the consumer keeps its reader), and the
// controller is spent.
export const nonBytesChunkCancelsSource = {
  async test() {
    const log = { pulls: 0, cancel: undefined };
    const { rs, controller } = nonByteSource(log);
    await rejects(new Response(rs).text(), {
      name: 'TypeError',
      message: kNotBytes,
    });
    const pullsAtRejection = log.pulls;
    await scheduler.wait(10);
    ok(log.cancel instanceof TypeError);
    strictEqual(log.cancel.message, kNotBytes);
    strictEqual(log.pulls, pullsAtRejection);
    strictEqual(rs.locked, true);
    throws(() => controller.enqueue(enc.encode('x')), TypeError);
  },
};

// Every consumer takes the same path.
export const everyConsumerCancelsOnNonBytes = {
  async test() {
    const consumers = ['arrayBuffer', 'bytes', 'json', 'text'];
    const reasons = [];
    for (const method of consumers) {
      const rs = new ReadableStream({
        start(c) {
          c.enqueue(123);
        },
        cancel(reason) {
          reasons.push(reason.message);
        },
      });
      await rejects(new Response(rs)[method](), {
        name: 'TypeError',
        message: kNotBytes,
      });
    }
    deepStrictEqual(
      reasons,
      consumers.map(() => kNotBytes)
    );
  },
};

// A cancel() that rejects replaces the consumption failure.
export const nonBytesCancelRejectionReplacesFailure = {
  async test() {
    const rs = new ReadableStream({
      start(c) {
        c.enqueue('not bytes');
      },
      cancel() {
        throw new Error('cancel failed');
      },
    });
    await rejects(new Response(rs).text(), {
      name: 'Error',
      message: 'cancel failed',
    });
  },
};

// A non-byte chunk in the batch that closes the stream: nothing is left to
// cancel, and the consumer rejects all the same.
export const nonBytesChunkInClosingBatch = {
  async test() {
    let cancelled = false;
    const rs = new ReadableStream({
      start(c) {
        c.enqueue(enc.encode('a'));
        c.enqueue('bad');
        c.close();
      },
      cancel() {
        cancelled = true;
      },
    });
    await rejects(new Response(rs).text(), {
      name: 'TypeError',
      message: kNotBytes,
    });
    strictEqual(cancelled, false);
  },
};

// Ledger #21. A TransformStream readable that delivers more than its
// declared expectedLength: TypeScript with spec_compliant_streams rejects
// the consumer with a RangeError naming the declaration and cancels the
// readable, which errors the writable side with the same reason (the write
// itself has already been transformed and fulfilled; the queued close
// rejects); C++ returns everything, as TypeScript does without the flag.
export const transformExpectedLengthOverflow = {
  async test() {
    let cancelReason;
    const ts = new TransformStream({
      expectedLength: 3,
      transform(chunk, c) {
        c.enqueue(chunk);
      },
      cancel(reason) {
        cancelReason = reason;
      },
    });
    const writer = ts.writable.getWriter();
    const consumed = new Response(ts.readable).text();
    const written = writer.write(enc.encode('hello'));
    const closed = writer.close();
    if (tsSpec) {
      const expected = {
        name: 'RangeError',
        message: 'stream delivered more bytes than its declared expectedLength',
      };
      await rejects(consumed, expected);
      await written;
      await rejects(closed, expected);
      await rejects(writer.closed, expected);
      ok(cancelReason instanceof RangeError);
      strictEqual(cancelReason.message, expected.message);
    } else {
      strictEqual(await consumed, 'hello');
      await written;
      await closed;
      strictEqual(cancelReason, undefined);
    }
  },
};

// Exactly the declared length is fine everywhere.
export const transformExpectedLengthMet = {
  async test() {
    const ts = new TransformStream({
      expectedLength: 5,
      transform(chunk, c) {
        c.enqueue(chunk);
      },
    });
    const writer = ts.writable.getWriter();
    const consumed = new Response(ts.readable).text();
    await writer.write(enc.encode('hello'));
    await writer.close();
    strictEqual(await consumed, 'hello');
  },
};

// Ledger #21 for a default source declaring expectedLength: TypeScript
// with spec_compliant_streams rejects the consumer with the same RangeError
// and cancels the source with it; C++ returns everything, as TypeScript
// does without the flag. The source's second pull closes it only after a
// timer, so the stream is still open when TypeScript finds the overflow.
export const sourceExpectedLengthOverflow = {
  async test() {
    let pulls = 0;
    let cancelReason;
    const rs = new ReadableStream({
      expectedLength: 3,
      async pull(c) {
        if (++pulls === 1) {
          c.enqueue(enc.encode('hello'));
          return;
        }
        await scheduler.wait(1);
        if (cancelReason === undefined) c.close();
      },
      cancel(reason) {
        cancelReason = reason;
      },
    });
    const consumed = new Response(rs).text();
    if (tsSpec) {
      const expected = {
        name: 'RangeError',
        message: 'stream delivered more bytes than its declared expectedLength',
      };
      await rejects(consumed, expected);
      ok(cancelReason instanceof RangeError);
      strictEqual(cancelReason.message, expected.message);
    } else {
      strictEqual(await consumed, 'hello');
      strictEqual(cancelReason, undefined);
    }
  },
};

// Ledger #21 for a body that closes short of its declared expectedLength,
// from a default source and from a TransformStream readable: TypeScript
// with spec_compliant_streams rejects the consumer with a RangeError naming
// the declaration; C++ returns what arrived, as TypeScript does without the
// flag. The stream has already closed, so there is nothing
// to cancel: the source's cancel() does not run, and the writable side
// closes cleanly.
export const expectedLengthUnderflow = {
  async test() {
    let cancelled = false;
    const rs = new ReadableStream({
      expectedLength: 5,
      start(c) {
        c.enqueue(enc.encode('hi'));
        c.close();
      },
      cancel() {
        cancelled = true;
      },
    });
    const ts = new TransformStream({ expectedLength: 5 });
    const writer = ts.writable.getWriter();
    writer.write(enc.encode('hi'));
    const closed = writer.close();
    for (const stream of [rs, ts.readable]) {
      const consumed = new Response(stream).text();
      if (tsSpec) {
        await rejects(consumed, {
          name: 'RangeError',
          message:
            'stream delivered fewer bytes than its declared expectedLength',
        });
      } else {
        strictEqual(await consumed, 'hi');
      }
    }
    await closed;
    strictEqual(cancelled, false);
  },
};

// Served by main.js at /cancel-body: reads the request's body as far as the
// first chunk, then cancels it.
export async function cancelBodyResponse(request) {
  const reader = request.body.getReader();
  await reader.read();
  await reader.cancel();
  return new Response(null);
}

// DIVERGENCE (ledger #38): the receiver cancels the body mid-upload, so the
// pump's next write fails, and the source is canceled with the reason each
// implementation gives a destination that went away: the sink's error in
// C++ and in TypeScript without spec_compliant_streams, an AbortError in
// TypeScript with the flag.
export const goneDestinationCancelsSource = {
  async test(ctrl, env) {
    const { promise: canceled, resolve } = Promise.withResolvers();
    const body = new ReadableStream({
      pull(c) {
        c.enqueue(enc.encode('chunk'));
      },
      cancel: resolve,
    });
    const resp = await env.SELF.fetch('http://example.org/cancel-body', {
      method: 'POST',
      body,
    });
    strictEqual(resp.status, 200);
    const reason = await canceled;
    if (tsSpec) {
      ok(reason instanceof DOMException);
      strictEqual(reason.name, 'AbortError');
      strictEqual(reason.message, "The stream's destination was disconnected.");
    } else {
      strictEqual(reason.constructor, Error);
      strictEqual(reason.message, 'Network connection lost.');
    }
  },
};
