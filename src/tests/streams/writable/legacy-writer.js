// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Pre-modern writer semantics, exercised with streams_enable_constructors
// as the ONLY flag: without writable_stream_spec_compliant_writer the
// writer-release paths keep their original behaviors, and without
// capture_async_api_throws some async methods throw synchronously.

import { strictEqual, ok, throws, rejects } from 'node:assert';

// A promise's state once the current turn's microtasks have run.
async function stateAfterTurn(promise) {
  let state = 'pending';
  promise.then(
    () => (state = 'fulfilled'),
    () => (state = 'rejected')
  );
  await scheduler.wait(1);
  return state;
}

function reasonOf(promise) {
  return promise.then(
    () => 'fulfilled',
    (e) => e
  );
}

// A releaseLock() from inside strategy.size() does not doom the write:
// the write proceeds and fulfills (the spec-compliant flag makes it
// reject; see reentrancy.js in the main cells).
export const legacyReleaseLockInsideSizeWriteSucceeds = {
  async test() {
    let sinkWrote = false;
    let writer;
    const ws = new WritableStream(
      {
        write() {
          sinkWrote = true;
        },
      },
      {
        size() {
          writer.releaseLock();
          return 1;
        },
        highWaterMark: 10,
      }
    );
    writer = ws.getWriter();
    strictEqual(await writer.write('x'), undefined);
    strictEqual(sinkWrote, true);
    strictEqual(ws.locked, false);
  },
};

// releaseLock() leaves an already-resolved ready promise in place (the
// spec-compliant flag replaces it with a rejected one); the closed
// promise still rejects with the release TypeError.
export const legacyReleaseLockLeavesReadyFulfilled = {
  async test() {
    const ws = new WritableStream();
    const writer = ws.getWriter();
    await writer.ready;
    writer.releaseLock();
    strictEqual(await writer.ready, undefined);
    await rejects(writer.closed, {
      name: 'TypeError',
      message: 'This WritableStream writer has been released.',
    });
  },
};

// Without capture_async_api_throws a second close() throws synchronously
// (and with its own distinct message) instead of returning a rejected
// promise.
export const legacyDoubleCloseThrowsSync = {
  test() {
    const ws = new WritableStream({
      write() {},
    });
    const writer = ws.getWriter();
    writer.write(123);
    writer.close();
    throws(() => writer.close(), {
      name: 'TypeError',
      message: 'Cannot close a writer that is already being closed',
    });
  },
};

// Writing on a released writer returns a rejected promise even in the
// legacy configuration.
export const legacyWriteOnReleasedRejects = {
  async test() {
    const ws = new WritableStream({
      write() {},
    });
    const writer = ws.getWriter();
    writer.releaseLock();
    await rejects(writer.write('x'), {
      name: 'TypeError',
      message: 'This WritableStream writer has been released.',
    });
    ok(!ws.locked);
  },
};

// A new writer's ready follows the stream's start, not its backpressure:
// it resolves once the stream has started, even with a high-water mark of
// 0, and stays pending while start() is in progress. The spec-compliant
// flag leaves the first pending and resolves the second at once.
export const legacyReadyAtAcquireFollowsStart = {
  async test() {
    {
      const ws = new WritableStream({}, { highWaterMark: 0 });
      const writer = ws.getWriter();
      strictEqual(writer.desiredSize, 0);
      strictEqual(await stateAfterTurn(writer.ready), 'fulfilled');
    }
    {
      let resolveStart;
      const ws = new WritableStream({
        start() {
          return new Promise((resolve) => (resolveStart = resolve));
        },
      });
      const writer = ws.getWriter();
      strictEqual(writer.desiredSize, 1);
      strictEqual(await stateAfterTurn(writer.ready), 'pending');
      resolveStart();
      strictEqual(await stateAfterTurn(writer.ready), 'fulfilled');
    }
  },
};

// A new writer's ready while the stream is erroring is not rejected with
// the stored error: it resolves if the stream has started, and otherwise
// stays pending until the stream errors, which resolves it, or until
// start() fails, which rejects it with start()'s reason. The
// spec-compliant flag rejects it at once with the stored error.
export const legacyReadyAtAcquireWhileErroring = {
  async test() {
    {
      let finishWrite;
      const writing = Promise.withResolvers();
      const ws = new WritableStream({
        write() {
          writing.resolve();
          return new Promise((resolve) => (finishWrite = resolve));
        },
      });
      const first = ws.getWriter();
      const write = first.write('x');
      await writing.promise;
      const reason = new Error('abort');
      const abort = first.abort(reason);
      first.releaseLock();
      const writer = ws.getWriter();
      strictEqual(await stateAfterTurn(writer.ready), 'fulfilled');
      finishWrite();
      await write;
      await abort;
      strictEqual(await reasonOf(writer.closed), reason);
      strictEqual(await stateAfterTurn(writer.ready), 'fulfilled');
    }
    {
      let resolveStart;
      const reason = new Error('error');
      const ws = new WritableStream({
        start(controller) {
          controller.error(reason);
          return new Promise((resolve) => (resolveStart = resolve));
        },
      });
      const writer = ws.getWriter();
      strictEqual(await stateAfterTurn(writer.ready), 'pending');
      resolveStart();
      strictEqual(await reasonOf(writer.closed), reason);
      strictEqual(await stateAfterTurn(writer.ready), 'fulfilled');
    }
    {
      let rejectStart;
      const reason = new Error('error');
      const startReason = new Error('start');
      const ws = new WritableStream({
        start(controller) {
          controller.error(reason);
          return new Promise((_, reject) => (rejectStart = reject));
        },
      });
      const writer = ws.getWriter();
      strictEqual(await stateAfterTurn(writer.ready), 'pending');
      rejectStart(startReason);
      strictEqual(await reasonOf(writer.closed), reason);
      strictEqual(await reasonOf(writer.ready), startReason);
    }
  },
};
