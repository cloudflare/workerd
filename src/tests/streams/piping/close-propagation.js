// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Backward propagation while a pipe is active — the territory of the
// WPT close-propagation-backward and error-propagation-backward files,
// which are DISABLED for the C++ implementation because several cases
// hang. Every await here is bounded; a pinned 'pending' outcome is a
// deliberate defect pin, not a hole.

import { deepStrictEqual, strictEqual, rejects } from 'node:assert';
import { tsSpec, usingTsImpl, pipeToBackwardPropagation } from 'which-impl';

const outcomeOf = (p, ms = 250) =>
  Promise.race([
    p.then(
      (v) => ({ state: 'fulfilled', value: v }),
      (e) => ({ state: 'rejected', reason: e })
    ),
    scheduler.wait(ms).then(() => ({ state: 'pending' })),
  ]);

// Calling close() on the destination while the pipe holds its lock
// rejects (locked), and the pipe itself is unaffected.
export const externalCloseOnPipedDestRejects = {
  async test() {
    let rc;
    const rs = new ReadableStream({
      start(c) {
        rc = c;
      },
    });
    const ws = new WritableStream({});
    const pipeP = rs.pipeTo(ws);
    await scheduler.wait(1);
    strictEqual(ws.locked, true);
    await rejects(ws.close(), { name: 'TypeError' });
    // The pipe still completes normally once the source closes.
    rc.close();
    await pipeP;
  },
};

// Same for abort(): a locked destination cannot be aborted externally.
export const externalAbortOnPipedDestRejects = {
  async test() {
    let rc;
    const rs = new ReadableStream({
      start(c) {
        rc = c;
      },
    });
    const ws = new WritableStream({});
    const pipeP = rs.pipeTo(ws);
    await scheduler.wait(1);
    await rejects(ws.abort('nope'), { name: 'TypeError' });
    rc.close();
    await pipeP;
  },
};

// The destination's write() hook throws on the second chunk: the pipe
// rejects with that error and the source's cancel hook receives it
// (error propagated BACKWARD).
export const destWriteThrowsMidPipe = {
  async test() {
    const werr = new Error('write-err');
    let cancelArg = 'not-called';
    let rc;
    const rs = new ReadableStream({
      start(c) {
        rc = c;
      },
      cancel(r) {
        cancelArg = r;
      },
    });
    const ws = new WritableStream({
      write(chunk) {
        if (chunk === 'boom') throw werr;
      },
    });
    const pipeP = rs.pipeTo(ws);
    rc.enqueue('ok');
    rc.enqueue('boom');
    const outcome = await outcomeOf(pipeP);
    strictEqual(outcome.state, 'rejected');
    strictEqual(outcome.reason, werr);
    strictEqual(cancelArg, werr);
    strictEqual(rs.locked, false);
  },
};

// Same with preventCancel: the pipe rejects, the source is NOT
// canceled, and its lock is released so the chunk the pipe never read
// is readable.
export const destWriteThrowsMidPipePreventCancel = {
  async test() {
    const werr = new Error('write-err');
    let cancelCalled = false;
    let rc;
    const rs = new ReadableStream({
      start(c) {
        rc = c;
      },
      cancel() {
        cancelCalled = true;
      },
    });
    const ws = new WritableStream({
      write(chunk) {
        if (chunk === 'boom') throw werr;
      },
    });
    const pipeP = rs.pipeTo(ws, { preventCancel: true });
    rc.enqueue('ok');
    rc.enqueue('boom');
    rc.enqueue('after');
    const outcome = await outcomeOf(pipeP);
    strictEqual(outcome.state, 'rejected');
    strictEqual(outcome.reason, werr);
    strictEqual(cancelCalled, false);
    strictEqual(rs.locked, false);
    const read = await outcomeOf(rs.getReader().read());
    strictEqual(read.state, 'fulfilled');
    strictEqual(read.value.value, 'after');
  },
};

// The destination's controller errors OUTSIDE a write while the pipe
// waits on a read: backward error propagation with nothing in flight.
// The pipe rejects with the error and cancels the source with it (spec).
// DIVERGENCE (ledger #7): without pipe_to_backward_propagation, C++
// half-propagates: it cancels the source with the error but FULFILLS the
// pipe promise (piping-cpp-legacy-backward.wd-test).
export const destControllerErrorsMidPipe = {
  async test() {
    const derr = new Error('dest-err');
    let cancelArg = 'not-called';
    let wc;
    const rs = new ReadableStream({
      pull() {
        // never produces; the pipe waits on a read
      },
      cancel(r) {
        cancelArg = r;
      },
    });
    const ws = new WritableStream({
      start(c) {
        wc = c;
      },
    });
    const pipeP = rs.pipeTo(ws);
    await scheduler.wait(1);
    wc.error(derr);
    const outcome = await outcomeOf(pipeP);
    if (tsSpec || pipeToBackwardPropagation) {
      strictEqual(outcome.state, 'rejected');
      strictEqual(outcome.reason, derr);
      strictEqual(cancelArg, derr);
    } else {
      strictEqual(outcome.state, 'fulfilled');
      strictEqual(cancelArg, derr);
    }
  },
};

// The destination's controller errors while a write is in flight: the
// destination is erroring until the write settles, and only then errored.
// Backward propagation waits for errored (spec), so the source is not
// cancelled while the write is outstanding. DIVERGENCE (ledger #7):
// without pipe_to_backward_propagation, C++ then cancels the source with
// the error but FULFILLS the pipe promise
// (piping-cpp-legacy-backward.wd-test).
export const destErroringWaitsForInFlightWrite = {
  async test() {
    const derr = new Error('dest-err');
    let cancelArg = 'not-called';
    const rs = new ReadableStream({
      start(c) {
        c.enqueue('a');
      },
      cancel(r) {
        cancelArg = r;
      },
    });
    let wc;
    let releaseWrite;
    const writeStarted = Promise.withResolvers();
    const ws = new WritableStream({
      start(c) {
        wc = c;
      },
      write() {
        writeStarted.resolve();
        return new Promise((r) => (releaseWrite = r));
      },
    });
    const pipeP = rs.pipeTo(ws);
    await writeStarted.promise;
    wc.error(derr);
    const early = await outcomeOf(pipeP, 50);
    strictEqual(early.state, 'pending');
    strictEqual(cancelArg, 'not-called');
    releaseWrite();
    const outcome = await outcomeOf(pipeP);
    if (tsSpec || pipeToBackwardPropagation) {
      strictEqual(outcome.state, 'rejected');
      strictEqual(outcome.reason, derr);
    } else {
      strictEqual(outcome.state, 'fulfilled');
    }
    strictEqual(cancelArg, derr);
  },
};

// When the destination errors or closes and canceling the source fails,
// the pipe rejects with the cancel's error (spec), in both implementations.
// DIVERGENCE (ledger #7): without pipe_to_backward_propagation, C++
// ignores the cancel's outcome: the pipe rejects with the destination's
// error when it finds it at the pipe's start, or with the write's error
// when the pipe's write failed, and otherwise FULFILLS
// (piping-cpp-legacy-backward.wd-test).
function failingCancelSource(cerr, start, pull) {
  return new ReadableStream(
    {
      start,
      pull,
      cancel() {
        return Promise.reject(cerr);
      },
    },
    // Without a queue to fill, the source is pulled only for a read.
    { highWaterMark: 0 }
  );
}

export const destStartsErroredCancelFails = {
  async test() {
    const derr = new Error('dest-err');
    const cerr = new Error('cancel-err');
    const rs = failingCancelSource(cerr);
    const ws = new WritableStream({
      start(c) {
        c.error(derr);
      },
    });
    const outcome = await outcomeOf(rs.pipeTo(ws));
    strictEqual(outcome.state, 'rejected');
    strictEqual(outcome.reason, pipeToBackwardPropagation ? cerr : derr);
    strictEqual(rs.locked, false);
  },
};

export const destErrorsMidPipeCancelFails = {
  async test() {
    const derr = new Error('dest-err');
    const cerr = new Error('cancel-err');
    let wc;
    const reading = Promise.withResolvers();
    const rs = failingCancelSource(cerr, undefined, () => reading.resolve());
    const ws = new WritableStream({
      start(c) {
        wc = c;
      },
    });
    const pipeP = rs.pipeTo(ws);
    await reading.promise;
    wc.error(derr);
    const outcome = await outcomeOf(pipeP);
    if (pipeToBackwardPropagation) {
      strictEqual(outcome.state, 'rejected');
      strictEqual(outcome.reason, cerr);
    } else {
      strictEqual(outcome.state, 'fulfilled');
    }
    strictEqual(rs.locked, false);
  },
};

export const destWriteThrowsMidPipeCancelFails = {
  async test() {
    const werr = new Error('write-err');
    const cerr = new Error('cancel-err');
    let rc;
    const rs = failingCancelSource(cerr, (c) => {
      rc = c;
    });
    const ws = new WritableStream({
      write() {
        throw werr;
      },
    });
    const pipeP = rs.pipeTo(ws);
    rc.enqueue('boom');
    const outcome = await outcomeOf(pipeP);
    strictEqual(outcome.state, 'rejected');
    strictEqual(outcome.reason, pipeToBackwardPropagation ? cerr : werr);
    strictEqual(rs.locked, false);
  },
};

// A close queued before the pipe starts completes while the pipe waits on
// a read. TypeScript with spec_compliant_streams shuts the pipe down at its
// start, as the destination is already closing.
export const closeQueuedDestCancelFails = {
  async test() {
    const cerr = new Error('cancel-err');
    let resolveClose;
    const closing = Promise.withResolvers();
    const rs = failingCancelSource(cerr);
    const ws = new WritableStream({
      close() {
        closing.resolve();
        return new Promise((resolve) => (resolveClose = resolve));
      },
    });
    const closed = ws.close();
    const pipeP = rs.pipeTo(ws);
    await closing.promise;
    resolveClose();
    await closed;
    const outcome = await outcomeOf(pipeP);
    if (tsSpec || pipeToBackwardPropagation) {
      strictEqual(outcome.state, 'rejected');
      strictEqual(outcome.reason, cerr);
    } else {
      strictEqual(outcome.state, 'fulfilled');
    }
    strictEqual(rs.locked, false);
  },
};

// DIVERGENCE (ledger #22): a pipe into a JavaScript-backed writable whose
// close() was called before the pipe, with chunks for the pipe to write.
// Under TypeScript with spec_compliant_streams the pipe rejects at once
// and cancels the source. C++ pipes while the close is under way (with a
// sink without close(), which the writable ledger's #23 closes at once):
// - already closed: the pipe rejects at its start;
// - closing once start() settles, as the pipe reads: the pipe ends as when
//   the destination closes mid-pipe (ledger #4);
// - close in flight: the destination refuses the pipe's write, which fails
//   the pipe with the write's error and cancels the source with it. The
//   destination stays locked until its close completes;
// - a close that completes between that refusal and the pipe's reaction to
//   it: as when start() delays the close, but the pipe rejects with the
//   write's error without pipe_to_backward_propagation.
const destClosed = 'This destination writable stream is closed.';
const writeRefused = 'This ReadableStream is closed.';
const specDestClosed = 'Destination closed before the pipe completed';

export const pipeIntoDestinationClosedBeforePipe = {
  async test() {
    let resolveClose;
    const cases = [
      { name: 'closed', sink: {}, outcome: destClosed, cancel: destClosed },
      {
        name: 'start()',
        sink: { start() {} },
        outcome: pipeToBackwardPropagation ? destClosed : undefined,
        cancel: destClosed,
      },
      {
        name: 'close in flight',
        sink: { close: () => new Promise((r) => (resolveClose = r)) },
        outcome: writeRefused,
        cancel: writeRefused,
        held: true,
      },
      {
        name: 'start() and close()',
        sink: { start() {}, close() {} },
        outcome: pipeToBackwardPropagation ? destClosed : writeRefused,
        cancel: destClosed,
      },
    ];
    for (const { name, sink, outcome, cancel, held = false } of cases) {
      resolveClose = undefined;
      const cancelReasons = [];
      const rs = new ReadableStream({
        start(c) {
          c.enqueue('a');
          c.enqueue('b');
        },
        cancel(reason) {
          cancelReasons.push(reason.message);
        },
      });
      const ws = new WritableStream(sink);
      const closed = ws.close();
      const pipe = rs.pipeTo(ws);
      if (tsSpec) {
        await rejects(pipe, { name: 'TypeError', message: specDestClosed });
        deepStrictEqual(cancelReasons, [specDestClosed], name);
        strictEqual(ws.locked, false, name);
      } else {
        if (outcome === undefined) {
          await pipe;
        } else {
          await rejects(pipe, { name: 'TypeError', message: outcome });
        }
        deepStrictEqual(cancelReasons, [cancel], name);
        strictEqual(ws.locked, held, name);
      }
      strictEqual(rs.locked, false, name);
      resolveClose?.();
      await closed;
      strictEqual(ws.locked, false, name);
    }
  },
};

// The close in flight above, with preventCancel: the source keeps the
// chunks the pipe has not read. C++ has read one, which the refused write
// drops.
export const pipeIntoClosingDestinationPreventCancel = {
  async test() {
    let resolveClose;
    const rs = new ReadableStream({
      start(c) {
        c.enqueue('a');
        c.enqueue('b');
      },
    });
    const ws = new WritableStream({
      close: () => new Promise((r) => (resolveClose = r)),
    });
    const closed = ws.close();
    await rejects(rs.pipeTo(ws, { preventCancel: true }), {
      name: 'TypeError',
      message: tsSpec ? specDestClosed : writeRefused,
    });
    const { value } = await rs.getReader().read();
    strictEqual(value, tsSpec ? 'a' : 'b');
    resolveClose();
    await closed;
  },
};

// A pipe whose destination transform's readable is cancelled mid-pipe. The
// write in flight then fails, and the pipe rejects with its error; without
// pipe_to_backward_propagation, C++ waits for that write rather than
// fulfilling as the destination goes away.
export const destReadableCancelledMidPipe = {
  async test() {
    const { readable, writable } = new TransformStream();
    let cancelReason;
    const { promise: pulled, resolve } = Promise.withResolvers();
    const source = new ReadableStream(
      {
        // Without a queue, the first pull is for the pipe's read.
        pull(c) {
          c.enqueue('a');
          resolve();
        },
        cancel(reason) {
          cancelReason = reason;
        },
      },
      { highWaterMark: 0 }
    );
    const pipe = source.pipeTo(writable);
    pipe.catch(() => {});
    await pulled;
    await scheduler.wait(0); // the pipe writes the chunk
    await readable.cancel(new Error('stop'));
    await rejects(pipe, {
      message:
        tsSpec || pipeToBackwardPropagation
          ? 'stop'
          : 'The readable side of this TransformStream is no longer readable.',
    });
    strictEqual(source.locked, false);
    strictEqual(writable.locked, false);
    strictEqual(cancelReason.message, 'stop');
  },
};

// A pipe into a JavaScript-backed stream that has already closed. C++ releases
// both ends before pipeTo() returns; the spec does once the cancel settles.
export const closedDestReleasedAtOnce = {
  async test() {
    const source = new ReadableStream({
      start(c) {
        c.enqueue('a');
      },
    });
    const dest = new WritableStream();
    await dest.close();
    const pipe = source.pipeTo(dest);
    strictEqual(source.locked, tsSpec);
    strictEqual(dest.locked, tsSpec);
    await rejects(pipe, { name: 'TypeError' });
    strictEqual(source.locked, false);
    strictEqual(dest.locked, false);
  },
};

// With preventClose, a last chunk an internal stream cannot take (ledger #25).
export const preventCloseHidesLastChunkFailure = {
  async test() {
    const source = new ReadableStream({
      start(c) {
        c.enqueue({ not: 'bytes' });
        c.close();
      },
    });
    const { writable } = new IdentityTransformStream();
    const pipe = source.pipeTo(writable, { preventClose: true });
    if (usingTsImpl) await rejects(pipe, { name: 'TypeError' });
    else await pipe;
  },
};

// A destination that errors with a reason that throws as C++ converts it to
// a KJ exception, which reads `retryable`, for the cancel of an internal
// source (identity ledger #31). The pipe rejects with the reason and releases
// the source. C++ can leave the destination locked, and what the conversion
// threw unhandled.
export const destErrorReasonThrowsOnConversion = {
  async test() {
    const onUnhandled = (event) => {
      if (!usingTsImpl && event.reason?.message === 'getter') {
        event.preventDefault();
      }
    };
    addEventListener('unhandledrejection', onUnhandled);
    const reason = () =>
      Object.defineProperty(new Error('boom'), 'retryable', {
        get() {
          throw new Error('getter');
        },
      });
    for (const make of [
      () => new IdentityTransformStream(),
      () => new CompressionStream('gzip'),
    ]) {
      for (const failsWrite of [false, true]) {
        const { readable, writable } = make();
        let controller;
        const dest = new WritableStream({
          start(c) {
            controller = c;
          },
          write() {
            throw reason();
          },
        });
        const pipe = readable.pipeTo(dest);
        const rejected = rejects(pipe, { message: 'boom' });
        if (!failsWrite) {
          await scheduler.wait(0); // the pipe's first read
          try {
            controller.error(reason());
          } catch (e) {
            strictEqual(usingTsImpl, false);
            strictEqual(e.message, 'getter');
          }
        }
        // C++'s pipe notices the error only once its read settles.
        const writer = writable.getWriter();
        writer.closed.catch(() => {});
        writer.write(new Uint8Array(5)).catch(() => {});
        writer.close().catch(() => {});
        await rejected;
        strictEqual(readable.locked, false);
        if (usingTsImpl) strictEqual(dest.locked, false);
        await scheduler.wait(0); // for an unhandled rejection's event
      }
    }
    removeEventListener('unhandledrejection', onUnhandled);
  },
};
