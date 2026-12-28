// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Error propagation through pipeTo (the WPT error-propagation-forward
// seed cluster): errored endpoints at pipe start and mid-pipe, the
// prevent* options including truthy coercion, and hook argument
// identity.

import { strictEqual } from 'node:assert';
import { tsSpec } from 'which-impl';

const rejectionOf = (p) =>
  p.then(
    () => {
      throw new Error('expected rejection');
    },
    (e) => e
  );

// A source that starts errored: the pipe rejects with the very error
// and the destination's abort hook receives it.
export const sourceStartsErrored = {
  async test() {
    const err = new Error('src-err');
    let abortArg;
    const rs = new ReadableStream({
      start(c) {
        c.error(err);
      },
    });
    const ws = new WritableStream({
      abort(r) {
        abortArg = r;
      },
    });
    strictEqual(await rejectionOf(rs.pipeTo(ws)), err);
    strictEqual(abortArg, err);
    strictEqual(ws.locked, false);
  },
};

// preventAbort (boolean and TRUTHY non-boolean): the pipe still rejects
// with the source error, the destination abort hook never runs, and the
// destination stays usable.
export const sourceStartsErroredPreventAbort = {
  async test() {
    for (const preventAbort of [true, 'yes']) {
      const err = new Error('src-err');
      let abortCalled = false;
      const rs = new ReadableStream({
        start(c) {
          c.error(err);
        },
      });
      const ws = new WritableStream({
        abort() {
          abortCalled = true;
        },
      });
      strictEqual(await rejectionOf(rs.pipeTo(ws, { preventAbort })), err);
      strictEqual(abortCalled, false);
      ws.getWriter(); // still usable
    }
  },
};

// A source erroring after a chunk while the destination never desires
// (hwm 0): the pipe rejects with the error and the abort hook receives
// it. DIVERGENCE (the WPT 'dest never desires chunks' seeds): C++, and
// TypeScript without spec_compliant_streams, write the chunk anyway —
// the pipe loop ignores the destination's desiredSize — while TypeScript
// with the flag respects backpressure and never writes.
export const sourceErroredAfterChunkHwmZero = {
  async test() {
    const err = new Error('src-err');
    let abortArg;
    const wrote = [];
    let controller;
    const rs = new ReadableStream({
      start(c) {
        controller = c;
      },
    });
    const ws = new WritableStream(
      {
        write(chunk) {
          wrote.push(chunk);
        },
        abort(r) {
          abortArg = r;
        },
      },
      new CountQueuingStrategy({ highWaterMark: 0 })
    );
    const pipeP = rs.pipeTo(ws);
    await scheduler.wait(5);
    controller.enqueue('a');
    await scheduler.wait(5);
    controller.error(err);
    strictEqual(await rejectionOf(pipeP), err);
    if (tsSpec) {
      strictEqual(wrote.length, 0);
    } else {
      strictEqual(wrote.length, 1);
      strictEqual(wrote[0], 'a');
    }
    strictEqual(abortArg, err);
  },
};

// The WPT 'becomes errored after one chunk; dest never desires chunks;
// preventAbort=true' residue: same hwm-0 shape as above but the abort
// suppression must hold even though the destination never desired the
// chunk. The write-anyway divergence (C++) carries over unchanged.
export const sourceErroredAfterChunkHwmZeroPreventAbort = {
  async test() {
    const err = new Error('src-err');
    let abortCalled = false;
    const wrote = [];
    let controller;
    const rs = new ReadableStream({
      start(c) {
        controller = c;
      },
    });
    const ws = new WritableStream(
      {
        write(chunk) {
          wrote.push(chunk);
        },
        abort() {
          abortCalled = true;
        },
      },
      new CountQueuingStrategy({ highWaterMark: 0 })
    );
    const pipeP = rs.pipeTo(ws, { preventAbort: true });
    await scheduler.wait(5);
    controller.enqueue('a');
    await scheduler.wait(5);
    controller.error(err);
    strictEqual(await rejectionOf(pipeP), err);
    strictEqual(abortCalled, false);
    if (tsSpec) {
      strictEqual(wrote.length, 0);
    } else {
      strictEqual(wrote.length, 1);
    }
    ws.getWriter(); // dest still usable under preventAbort
  },
};

// A destination that starts errored: the pipe rejects with the dest
// error and the source's cancel hook receives it; preventCancel
// suppresses the cancel and releases the lock.
export const destStartsErrored = {
  async test() {
    const derr = new Error('dest-err');
    let cancelArg;
    const rs = new ReadableStream({
      cancel(r) {
        cancelArg = r;
      },
    });
    const ws = new WritableStream({
      start(c) {
        c.error(derr);
      },
    });
    strictEqual(await rejectionOf(rs.pipeTo(ws)), derr);
    strictEqual(cancelArg, derr);
  },
};

export const destStartsErroredPreventCancel = {
  async test() {
    const derr = new Error('dest-err');
    let cancelCalled = false;
    const rs = new ReadableStream({
      cancel() {
        cancelCalled = true;
      },
    });
    const ws = new WritableStream({
      start(c) {
        c.error(derr);
      },
    });
    strictEqual(
      await rejectionOf(rs.pipeTo(ws, { preventCancel: true })),
      derr
    );
    strictEqual(cancelCalled, false);
    strictEqual(rs.locked, false);
  },
};

// Custom error types survive the pipe intact — the very instance, with
// subclass name and extra properties (migrated from
// streams-error-edge-cases-test.js, strengthened to identity asserts).
class CustomStreamError extends Error {
  constructor(message, code) {
    super(message);
    this.name = 'CustomStreamError';
    this.code = code;
  }
}

export const errorTypePreservationPipeTo = {
  async test() {
    const customError = new CustomStreamError('Custom error', 'ERR_CUSTOM');
    const rs = new ReadableStream({
      start(controller) {
        controller.error(customError);
      },
    });
    const ws = new WritableStream({ write() {} });
    const reason = await rejectionOf(rs.pipeTo(ws));
    strictEqual(reason, customError);
    strictEqual(reason.name, 'CustomStreamError');
    strictEqual(reason.code, 'ERR_CUSTOM');
  },
};

export const errorTypePreservationPipeThrough = {
  async test() {
    const customError = new CustomStreamError('Pipe through error', 'ERR_PIPE');
    const rs = new ReadableStream({
      pull(controller) {
        controller.error(customError);
      },
    });
    const reader = rs.pipeThrough(new TransformStream()).getReader();
    const reason = await rejectionOf(reader.read());
    strictEqual(reason, customError);
    strictEqual(reason.code, 'ERR_PIPE');
  },
};

// The WPT 'starts errored … abort promise' residue: the destination's
// abort() hook returns a PROMISE. Fulfilled: consumed silently, the
// pipe still rejects with the SOURCE error. Rejected: per spec the
// shutdown action's failure REPLACES the rejection reason.
export const destAbortPromiseStates = {
  async test() {
    // Fulfilled abort promise.
    {
      const err = new Error('src-err');
      let abortCalled = false;
      const rs = new ReadableStream({
        start(c) {
          c.error(err);
        },
      });
      const ws = new WritableStream({
        abort() {
          abortCalled = true;
          return Promise.resolve('ignored');
        },
      });
      strictEqual(await rejectionOf(rs.pipeTo(ws)), err);
      strictEqual(abortCalled, true);
    }
    // Rejected abort promise.
    {
      const err = new Error('src-err');
      const abortErr = new Error('abort-failed');
      const rs = new ReadableStream({
        start(c) {
          c.error(err);
        },
      });
      const ws = new WritableStream({
        abort() {
          return Promise.reject(abortErr);
        },
      });
      const reason = await rejectionOf(rs.pipeTo(ws));
      strictEqual(reason, abortErr);
    }
  },
};

// An abort signal triggers both abort-destination and cancel-source
// shutdown actions; preventAbort and preventCancel must suppress both.
export const preventAbortAndCancelCombo = {
  async test() {
    const err = new Error('abort-reason');
    const abortController = new AbortController();
    let abortCalled = false;
    let cancelCalled = false;
    let controller;
    const rs = new ReadableStream({
      start(c) {
        controller = c;
      },
      cancel() {
        cancelCalled = true;
      },
    });
    const ws = new WritableStream({
      abort() {
        abortCalled = true;
      },
    });
    const pipeP = rs.pipeTo(ws, {
      preventAbort: true,
      preventCancel: true,
      preventClose: true,
      signal: abortController.signal,
    });
    await scheduler.wait(1);
    abortController.abort(err);
    // Wake the pending read so both pipe loops observe the aborted signal.
    controller.enqueue('chunk');
    strictEqual(await rejectionOf(pipeP), err);
    strictEqual(abortCalled, false);
    strictEqual(cancelCalled, false);
    strictEqual(rs.locked, false);
    ws.getWriter(); // dest untouched and re-lockable
  },
};

// The WPT 'shutdown must not occur until the final write completes'
// shape: the source errors while a write is IN FLIGHT — the
// destination's abort must not run until that write settles.
export const shutdownWaitsForInFlightWrite = {
  async test() {
    const err = new Error('src-err');
    const events = [];
    let releaseWrite;
    const parked = new Promise((resolve) => (releaseWrite = resolve));
    let controller;
    const rs = new ReadableStream({
      start(c) {
        controller = c;
      },
    });
    const ws = new WritableStream({
      write() {
        events.push('write-start');
        return parked;
      },
      abort(reason) {
        events.push(`abort:${reason.message}`);
      },
    });
    const pipeP = rs.pipeTo(ws);
    let pipeSettled = false;
    pipeP.then(
      () => (pipeSettled = true),
      () => (pipeSettled = true)
    );
    controller.enqueue('chunk');
    await scheduler.wait(10);
    controller.error(err);
    await scheduler.wait(20);
    // The write is still parked: the pipe and abort action must not settle yet.
    strictEqual(events.join(','), 'write-start');
    strictEqual(pipeSettled, false);
    releaseWrite();
    strictEqual(await rejectionOf(pipeP), err);
    strictEqual(events.join(','), 'write-start,abort:src-err');
  },
};
