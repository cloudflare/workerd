// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// close() semantics: promise fan-out when the close hook throws,
// double-close rejection, and a close() while a queued close waits on the
// sink's abort(). Mostly migrated from streams-js-test.js. Both main
// cells run with async APIs returning rejections (capture_async_api_throws
// pinned for C++; hard-coded in TypeScript) — the sync-throw side lives in
// the legacy-throws cell.

import { deepStrictEqual, strictEqual, rejects } from 'node:assert';
import { pedanticWpt, tsSpec } from 'which-impl';

// A close() racing an immediate abort(). Under C++, and TypeScript without
// spec_compliant_streams, the close hook runs synchronously from
// writer.close(), so its throw is in flight when the abort arrives: close
// and abort both reject with the thrown error, and closed rejects with the
// abort reason (undefined). Under TypeScript with it the close is still
// queued at abort time ([[started]] gating), the erroring pass rejects it
// with the abort reason, the close hook NEVER runs, and the abort
// fulfills.
export const writableStreamCloseThrowRejectsPromises = {
  async test() {
    let closeCalled = false;
    const ws = new WritableStream({
      async close() {
        closeCalled = true;
        throw new Error('boom');
      },
    });

    const writer = ws.getWriter();
    const close = writer.close();
    const abort = writer.abort();
    const closed = writer.closed;

    const res = await Promise.allSettled([close, abort, closed]);

    strictEqual(res[0].status, 'rejected');
    strictEqual(res[2].status, 'rejected');
    strictEqual(res[2].reason, undefined);

    if (tsSpec) {
      strictEqual(closeCalled, false);
      strictEqual(res[0].reason, undefined);
      strictEqual(res[1].status, 'fulfilled');
    } else {
      strictEqual(closeCalled, true);
      strictEqual(res[0].reason.message, 'boom');
      strictEqual(res[1].status, 'rejected');
      strictEqual(res[1].reason.message, 'boom');
    }
  },
};

// A second close() while one is pending rejects with TypeError.
export const writerDoubleClose = {
  async test() {
    const ws = new WritableStream({
      write() {},
    });
    const writer = ws.getWriter();

    writer.write(123);

    writer.close();
    await rejects(writer.close(), TypeError);
  },
};

// close() while a close queued before an abort waits on the sink's
// abort(): the stream is already errored, but that close is rejected only
// once abort() settles, so it is still queued. TypeScript with
// spec_compliant_streams checks the queued close first and rejects with
// 'Stream is already closing' (spec: both close() methods check it before
// WritableStreamClose checks the state); C++ rejects with the abort
// reason. Through the writer and,
// once it is released, the stream alike (ledger #19). Once abort()
// settles, the queued close rejects with the abort reason and the abort
// fulfills (parity).
export const closeWhileQueuedCloseAwaitsAbort = {
  async test() {
    for (const via of ['writer', 'stream']) {
      const abortCalled = Promise.withResolvers();
      const abortFinished = Promise.withResolvers();
      let resolveStart;
      const ws = new WritableStream({
        start() {
          return new Promise((resolve) => {
            resolveStart = resolve;
          });
        },
        abort() {
          abortCalled.resolve();
          return abortFinished.promise;
        },
      });
      const writer = ws.getWriter();
      const reason = new Error('reason');
      const queuedClose = writer.close();
      const abort = writer.abort(reason);
      resolveStart();
      await abortCalled.promise;

      let close;
      if (via === 'writer') {
        close = writer.close();
      } else {
        writer.releaseLock();
        close = ws.close();
      }
      if (tsSpec) {
        await rejects(close, {
          name: 'TypeError',
          message: 'Stream is already closing',
        });
      } else {
        await rejects(close, (e) => e === reason);
      }

      abortFinished.resolve();
      await rejects(queuedClose, (e) => e === reason);
      strictEqual(await abort, undefined);
    }
  },
};

// DIVERGENCE (ledger #22): a write while the stream's close is queued or
// in flight rejects with TypeError, with C++'s text, which names a
// ReadableStream, except under TypeScript with spec_compliant_streams.
export const writeWhileClosing = {
  async test() {
    const message = tsSpec
      ? 'Cannot write to a stream that is closing or closed'
      : 'This ReadableStream is closed.';
    // The close queued behind a write still in the sink.
    const queued = new WritableStream({
      write: () => new Promise(() => {}),
    }).getWriter();
    queued.write('a');
    queued.close();
    await rejects(queued.write('late'), { name: 'TypeError', message });
    // The close in flight in the sink.
    const inFlight = new WritableStream({
      close: () => new Promise(() => {}),
    }).getWriter();
    await inFlight.write('a');
    inFlight.close();
    await rejects(inFlight.write('late'), { name: 'TypeError', message });
  },
};

// DIVERGENCE (ledger #23): without pedantic_wpt, C++ completes the close of
// a sink without close() inside the close() call when nothing is queued or
// in flight. The stream is then closed: desiredSize is 0, and a write
// rejects with the closed stream's text. Under pedantic_wpt, and in
// TypeScript with spec_compliant_streams, the close completes a microtask
// later, and a write meanwhile meets a closing stream (ledger #22).
export const closeWithoutSinkCloseCompletesAtOnce = {
  async test() {
    const atOnce = !tsSpec && !pedanticWpt;
    const order = [];
    const writer = new WritableStream({ write() {} }).getWriter();
    const closing = writer.close();
    closing.then(() => order.push('close'));
    writer.closed.then(() => order.push('closed'));
    strictEqual(writer.desiredSize, atOnce ? 0 : 1);
    let message = 'This WritableStream has been closed.';
    if (tsSpec) {
      message = 'Cannot write to a stream that is closing or closed';
    } else if (pedanticWpt) {
      message = 'This ReadableStream is closed.';
    }
    await rejects(writer.write('late'), { name: 'TypeError', message });
    await closing;
    await writer.closed;
    deepStrictEqual(order, ['close', 'closed']);
  },
};
