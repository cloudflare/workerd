// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Unhandled-rejection reporting for pipes whose source errors. The caller
// handles the pipeTo() promise and every other promise it can see, so no
// unhandledrejection event may fire.
//
// The C++ pipe loops used to return promises that were already rejected from
// their promise continuations. V8 attaches the handler that adopts such a
// promise only in a later microtask, so when unhandled rejections are
// processed in a microtask (the piping-*-rejection-tracking cells pin
// no_unhandled_rejection_after_microtask_checkpoint) the promise was reported
// first. This covers the loop for JavaScript-backed writables (DigestStream is
// one) and the loop for internal ones (IdentityTransformStream), and internal
// sources as well as JavaScript-backed ones.

import { deepStrictEqual, rejects } from 'node:assert';

// A byte source that delivers one chunk and errors on the next pull, so the
// error is seen by the pipe loop after a successful read and write.
function erroringByteSource() {
  let sent = false;
  return new ReadableStream({
    type: 'bytes',
    pull(c) {
      if (sent) {
        c.error(new Error('source failed'));
        return;
      }
      sent = true;
      c.enqueue(new Uint8Array(1024));
    },
  });
}

// Same as above, but a default (non-byte) source.
function erroringDefaultSource() {
  let sent = false;
  return new ReadableStream({
    pull(c) {
      if (sent) {
        c.error(new Error('source failed'));
        return;
      }
      sent = true;
      c.enqueue(new Uint8Array(1024));
    },
  });
}

function newDigestStream() {
  const d = new crypto.DigestStream('MD5');
  d.digest.catch(() => {});
  return d;
}

async function expectNoUnhandledRejection(fn) {
  const reasons = [];
  const handler = (event) => {
    reasons.push(String(event.reason?.stack ?? event.reason));
    event.preventDefault();
  };
  addEventListener('unhandledrejection', handler);
  try {
    await fn();
    // Unhandled rejections are reported once the microtask queue drains,
    // before the event loop's next turn, so one turn is enough.
    await scheduler.wait(0);
    deepStrictEqual(reasons, []);
  } finally {
    removeEventListener('unhandledrejection', handler);
  }
}

export const byteSourceIntoDigestStream = {
  async test() {
    await expectNoUnhandledRejection(async () => {
      await rejects(erroringByteSource().pipeTo(newDigestStream()), {
        message: 'source failed',
      });
    });
  },
};

export const defaultSourceIntoDigestStream = {
  async test() {
    await expectNoUnhandledRejection(async () => {
      await rejects(erroringDefaultSource().pipeTo(newDigestStream()), {
        message: 'source failed',
      });
    });
  },
};

export const byteSourceIntoIdentityTransformStream = {
  async test() {
    await expectNoUnhandledRejection(async () => {
      const { readable, writable } = new IdentityTransformStream();
      const drained = readable.pipeTo(new WritableStream()).catch(() => {});
      await rejects(erroringByteSource().pipeTo(writable), {
        message: 'source failed',
      });
      await drained;
    });
  },
};

export const teedByteSourceIntoDigestStreams = {
  async test() {
    await expectNoUnhandledRejection(async () => {
      const [a, b] = erroringByteSource().tee();
      const results = await Promise.allSettled([
        a.pipeTo(newDigestStream()),
        b.pipeTo(newDigestStream()),
      ]);
      deepStrictEqual(
        results.map((r) => r.status),
        ['rejected', 'rejected']
      );
    });
  },
};

// An internal (native) source that errors while piped into a JavaScript-backed
// writable: the IdentityTransformStream's writable side is aborted mid-pipe.
async function abortedNativeSourceIntoDigestStream(options) {
  const { readable, writable } = new IdentityTransformStream();
  const piped = rejects(readable.pipeTo(newDigestStream(), options), {
    message: 'source aborted',
  });
  const writer = writable.getWriter();
  await writer.write(new Uint8Array(10));
  await writer.abort(new Error('source aborted'));
  await piped;
}

export const nativeSourceIntoDigestStream = {
  async test() {
    await expectNoUnhandledRejection(() =>
      abortedNativeSourceIntoDigestStream()
    );
  },
};

export const nativeSourceIntoDigestStreamPreventAbort = {
  async test() {
    await expectNoUnhandledRejection(() =>
      abortedNativeSourceIntoDigestStream({ preventAbort: true })
    );
  },
};

// A source that closes while piped into a JavaScript WritableStream whose sink
// abort() hook is still pending: the inner WritableImpl is already Errored
// while the outer WritableStreamJsController is still in its Controller state,
// so pipeLoop's close(js, true) hits the inner impl's Errored branch.
export const closedSourceIntoAbortingWritableStream = {
  async test() {
    await expectNoUnhandledRejection(async () => {
      let finishAbort;
      const ws = new WritableStream({
        abort() {
          return new Promise((resolve) => {
            finishAbort = resolve;
          });
        },
      });
      // Wait for start to finish so ws.abort() calls the abort() hook right
      // away, leaving WritableImpl Errored while the outer controller is still
      // in Controller.
      const writer = ws.getWriter();
      await writer.ready;
      writer.releaseLock();
      const aborted = ws.abort(new Error('dest aborted'));
      const closedSource = new ReadableStream({
        pull(c) {
          c.close();
        },
      });
      const piped = rejects(closedSource.pipeTo(ws), {
        message: 'dest aborted',
      });
      await scheduler.wait(0);
      finishAbort();
      await piped;
      await aborted;
    });
  },
};

// Negative controls: the promises marked as handled are only intermediate
// steps, so a rejection the caller does not handle must still be reported.
// `start` returns the promise left unhandled, wrapped in an object so that
// returning it from an async function does not adopt it.
async function expectUnhandledRejectionOf(start, message) {
  const events = [];
  let reported;
  const firstReport = new Promise((resolve) => {
    reported = resolve;
  });
  const handler = (event) => {
    events.push(event);
    event.preventDefault();
    reported();
  };
  addEventListener('unhandledrejection', handler);
  try {
    const { promise } = await start();
    await firstReport;
    // Let any further reports arrive before checking that there are none.
    await scheduler.wait(0);
    deepStrictEqual(
      events.map((e) => [e.promise === promise, e.reason?.message]),
      [[true, message]]
    );
  } finally {
    removeEventListener('unhandledrejection', handler);
  }
}

async function drainWithReader(readable) {
  const reader = readable.getReader();
  reader.closed.catch(() => {});
  try {
    while (!(await reader.read()).done);
  } catch {
    // Expected when the pipe aborts the writable side.
  }
}

export const unhandledPipeIntoDigestStreamIsReported = {
  async test() {
    await expectUnhandledRejectionOf(
      () => ({ promise: erroringByteSource().pipeTo(newDigestStream()) }),
      'source failed'
    );
  },
};

export const unhandledPipeIntoIdentityTransformStreamIsReported = {
  async test() {
    const { readable, writable } = new IdentityTransformStream();
    const drained = drainWithReader(readable);
    await expectUnhandledRejectionOf(
      () => ({ promise: erroringByteSource().pipeTo(writable) }),
      'source failed'
    );
    await drained;
  },
};

// A pipe queued behind a write that a released writer left in flight (ledger
// #21) does not handle that write's rejection.
export const unhandledWriteBeforePipeIsReported = {
  async test() {
    await expectUnhandledRejectionOf(async () => {
      const { readable, writable } = new IdentityTransformStream();
      const writer = writable.getWriter();
      writer.closed.catch(() => {});
      const promise = writer.write(new Uint8Array(3));
      writer.releaseLock();
      const pipe = new ReadableStream({
        start(c) {
          c.enqueue(new Uint8Array(1));
          c.close();
        },
      }).pipeTo(writable);
      pipe.catch(() => {});
      await scheduler.wait(0);
      await readable.cancel(new Error('write failed'));
      return { promise };
    }, 'write failed');
  },
};

export const unhandledReadOfAbortedIdentityReadableIsReported = {
  async test() {
    await expectUnhandledRejectionOf(async () => {
      const { readable, writable } = new IdentityTransformStream();
      const reader = readable.getReader();
      reader.closed.catch(() => {});
      const promise = reader.read();
      await writable.getWriter().abort(new Error('source aborted'));
      return { promise };
    }, 'source aborted');
  },
};
