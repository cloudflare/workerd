// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

import { rejects, strictEqual } from 'node:assert';

function collect() {
  gc({ type: 'major', execution: 'sync' });
  gc({ type: 'major', execution: 'sync' });
  gc({ type: 'major', execution: 'sync' });
}

// Exercises a two-step chain: strategy.size() re-entrantly errors the destination
// WritableStream while start() is still pending and then throws during pipeTo(),
// followed by start() resolving into doError() -> PipeLocked::shutDown() -> source cancel()
// dropping the remaining stream references and running major GC.
export const sizeThrowingAfterReentrantErrorInPipeSurvivesGcInCancel = {
  async test() {
    let cancelCount = 0;
    let wsController;
    let resolveStart;

    let ws = new WritableStream(
      {
        start(controller) {
          wsController = controller;
          return new Promise((resolve) => {
            resolveStart = resolve;
          });
        },
      },
      {
        size() {
          wsController.error(new Error('already-erroring'));
          throw new Error('size-boom');
        },
      }
    );

    let rs = new ReadableStream({
      start(controller) {
        controller.enqueue('chunk');
      },
      pull() {
        return new Promise(() => {});
      },
      cancel() {
        cancelCount++;
        ws = null;
        rs = null;
        collect();
      },
    });

    const pipePromise = rs.pipeTo(ws);
    await Promise.resolve();
    await Promise.resolve();
    wsController = null;
    resolveStart();

    await rejects(pipePromise, { message: 'already-erroring' });
    strictEqual(cancelCount, 1);
  },
};

// Throwing from strategy.size() when the stream is already non-writable (either because abort()
// is in flight or because strategy.size() re-entrantly errored the controller first) must not
// assert isWritable() and must preserve the original error reason.
export const sizeThrowingWhileNonWritablePreservesOriginalError = {
  async test() {
    let resolveAbort;
    let sizeCalls = 0;
    const ws = new WritableStream(
      {
        abort() {
          return new Promise((resolve) => {
            resolveAbort = resolve;
          });
        },
      },
      {
        size() {
          sizeCalls++;
          throw new Error('size-boom');
        },
      }
    );

    const writer = ws.getWriter();
    const abortPromise = writer.abort(new Error('abort-reason'));
    const writePromise = writer.write('chunk');
    resolveAbort();

    await abortPromise;
    await rejects(writePromise, { message: 'abort-reason' });
    strictEqual(sizeCalls, 1);

    let wsController;
    const wsReentrant = new WritableStream(
      {
        start(controller) {
          wsController = controller;
        },
      },
      {
        size() {
          wsController.error(new Error('reentrant-error'));
          throw new Error('size-boom');
        },
      }
    );
    await rejects(wsReentrant.getWriter().write('chunk'), {
      message: 'reentrant-error',
    });
  },
};

export const orphanedControllersAfterStreamGcDoNotCrash = {
  async test() {
    let wsController;
    let rsController;
    let resolveStart;
    (() => {
      const ws = new WritableStream({
        start(controller) {
          wsController = controller;
          return new Promise((resolve) => {
            resolveStart = resolve;
          });
        },
      });
      const rs = new ReadableStream({
        pull() {
          return new Promise(() => {});
        },
      });
      // Unreferenced piped streams collected before start() settles.
      rs.pipeTo(ws).catch(() => {});
    })();

    collect();
    wsController.error(new Error('orphaned-writable-error'));
    resolveStart();
    await Promise.resolve();

    (() => {
      new ReadableStream({
        start(controller) {
          rsController = controller;
        },
      });
    })();

    collect();
    rsController.error(new Error('orphaned-readable-error'));

    let rsCloseController;
    (() => {
      new ReadableStream({
        start(controller) {
          rsCloseController = controller;
        },
      });
    })();

    collect();
    rsCloseController.close();
  },
};

// With writable_stream_spec_compliant_writer enabled and pipe_to_backward_propagation disabled,
// throwing from strategy.size() during pipeTo() must reject pipeTo() with the size() exception
// rather than TypeError('This WritableStream writer has been released.').
export const pipeToSizeThrowPreservesException = {
  async test() {
    const ws = new WritableStream(
      {},
      {
        size() {
          throw new Error('size-boom');
        },
      }
    );
    const rs = new ReadableStream({
      start(controller) {
        controller.enqueue('chunk');
      },
    });

    await rejects(rs.pipeTo(ws), { message: 'size-boom' });

    let wsController;
    const wsReentrant = new WritableStream(
      {
        start(controller) {
          wsController = controller;
        },
      },
      {
        size() {
          wsController.error(new Error('first-error'));
          throw new Error('size-boom');
        },
      }
    );
    const rsReentrant = new ReadableStream({
      start(controller) {
        controller.enqueue('chunk');
      },
    });

    await rejects(rsReentrant.pipeTo(wsReentrant), { message: 'first-error' });
  },
};

// Releasing a writer inside strategy.size() before throwing while the stream is still writable
// rejects writer.write() with the strategy.size() exception.
export const writerWriteReleaseInSizeBeforeThrowRejectsWithSizeError = {
  async test() {
    let writer;
    const ws = new WritableStream(
      {},
      {
        size() {
          writer.releaseLock();
          throw new Error('size-boom');
        },
      }
    );
    writer = ws.getWriter();
    await rejects(writer.write('chunk'), { message: 'size-boom' });
  },
};
