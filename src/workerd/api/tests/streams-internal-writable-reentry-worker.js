// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Regression tests for synchronous JS re-entry via Error.prototype.name during
// cross-request promise settlement in WritableStreamInternalController (pop_front underflow and
// RingBuffer::grow() UAF).
//
// Each case runs in three coordinated requests:
//   1. /host creates the IdentityTransformStream and queues a blocking first write so all native
//      I/O objects belong to /host's IoContext and the write loop is already active.
//   2. /enqueue pushes the target event (write, close, pipe, or backpressure ready promise) from
//      its own request context and immediately completes, making its IoContext defunct.
//   3. /trigger signals /host (after /enqueue has completed) to arm the Error.prototype.name
//      setter and settle the queued event inside /host's live IoContext.

const ignore = (promise) => promise.catch(() => {});

function deferred() {
  let resolve;
  const promise = new Promise((r) => {
    resolve = r;
  });
  return { promise, resolve };
}

let state = null;

function withErrorNameSetter(onSet, fn) {
  const descriptor = Object.getOwnPropertyDescriptor(Error.prototype, 'name');
  let armed = true;
  Object.defineProperty(Error.prototype, 'name', {
    configurable: true,
    get() {
      return 'Error';
    },
    set() {
      if (!armed) return;
      armed = false;
      onSet();
    },
  });
  return Promise.resolve()
    .then(fn)
    .finally(() => {
      armed = false;
      Object.defineProperty(Error.prototype, 'name', descriptor);
    });
}

export default {
  async fetch(request) {
    const url = new URL(request.url);
    const testCase = url.searchParams.get('case');

    if (url.pathname === '/host') {
      const ts = new IdentityTransformStream({ highWaterMark: 4 });
      const reader = ts.readable.getReader();
      let writer = ts.writable.getWriter();
      ignore(writer.closed);
      ignore(writer.ready);

      // Blocking first write keeps queue non-empty so /enqueue only pushes onto the queue
      // without touching IoOwn<Writable> from its own IoContext.
      const firstWrite = writer.write(new Uint8Array([0]));
      ignore(firstWrite);

      let srcCtrl;
      let src;
      if (testCase === 'pipe-abort') {
        writer.releaseLock();
        writer = undefined;
        src = new ReadableStream({
          start(c) {
            srcCtrl = c;
          },
        });
      }

      const enqueued = deferred();
      const trigger = deferred();
      if (state && state.hostReady) {
        state.ts = ts;
        state.writer = writer;
        state.src = src;
        state.enqueued = enqueued;
        state.trigger = trigger;
        state.hostReady.resolve();
      } else {
        const hostReady = deferred();
        hostReady.resolve();
        state = { ts, writer, src, hostReady, enqueued, trigger };
      }

      await enqueued.promise;
      await trigger.promise;

      let entries = 0;
      const nestedErrors = [];
      const queuedWrites = [];
      let closePromise;
      let reentrantWriteRejected = false;

      if (testCase !== 'drain-reentry') {
        // Consume the blocking first write so the queued event from /enqueue becomes the
        // front of the write loop.
        const first = await reader.read();
        if (first.done) throw new Error('expected first chunk');
        await firstWrite;
      }

      await withErrorNameSetter(
        () => {
          entries++;
          try {
            if (testCase === 'write-abort' || testCase === 'error-abort') {
              ignore(writer.abort('reentrant abort'));
            } else if (testCase === 'write-grow') {
              for (let i = 0; i < 16; i++) {
                queuedWrites.push(writer.write(new Uint8Array([i])));
              }
              closePromise = writer.close();
            } else if (testCase === 'error-grow') {
              for (let i = 0; i < 16; i++) {
                ignore(writer.write(new Uint8Array([i])));
              }
            } else if (testCase === 'close-abort') {
              ignore(writer.abort('reentrant abort'));
              writer.write(new Uint8Array([99])).catch(() => {
                reentrantWriteRejected = true;
              });
            } else if (testCase === 'pipe-abort') {
              ignore(ts.writable.abort('reentrant abort'));
            } else if (testCase === 'drain-reentry') {
              writer.releaseLock();
              ignore(ts.writable.abort('nested abort'));
            }
          } catch (error) {
            nestedErrors.push(String(error));
          }
        },
        async () => {
          if (testCase === 'write-abort') {
            await reader.read();
          } else if (testCase === 'write-grow') {
            const second = await reader.read();
            if (second.done) throw new Error('expected second chunk');
            const received = [];
            while (true) {
              const { value, done } = await reader.read();
              if (done) break;
              received.push(...value);
            }
            await Promise.all(queuedWrites);
            await closePromise;
            if (received.length !== 16) {
              throw new Error(`expected 16 bytes, got ${received.length}`);
            }
            for (let i = 0; i < 16; i++) {
              if (received[i] !== i) {
                throw new Error(`byte ${i} mismatch: ${received[i]}`);
              }
            }
          } else if (testCase === 'error-grow' || testCase === 'error-abort') {
            await reader.cancel('sink error');
            await writer.closed.catch(() => {});
          } else if (testCase === 'close-abort') {
            const res = await reader.read();
            if (!res.done) throw new Error('expected EOF');
          } else if (testCase === 'pipe-abort') {
            srcCtrl.close();
            // The reentrant ts.writable.abort('reentrant abort') errors the readable side.
            try {
              await reader.read();
            } catch (error) {
              if (!String(error).includes('reentrant abort')) throw error;
            }
          } else if (testCase === 'drain-reentry') {
            await writer.abort('outer abort');
          }
        }
      );

      state = null;
      return Response.json({ entries, nestedErrors, reentrantWriteRejected });
    }

    if (url.pathname === '/enqueue') {
      if (!state) {
        state = { hostReady: deferred() };
      }
      await state.hostReady.promise;

      if (testCase === 'pipe-abort') {
        ignore(state.src.pipeTo(state.ts.writable));
      } else if (testCase === 'write-abort' || testCase === 'write-grow') {
        ignore(state.writer.write(new Uint8Array([1, 2, 3, 4])));
      } else if (testCase === 'error-grow' || testCase === 'error-abort') {
        // Total buffered bytes becomes 1 + 4 = 5 >= highWaterMark (4), replacing writer.ready
        // with a pending promise owned by /enqueue's IoContext.
        ignore(state.writer.write(new Uint8Array([1, 2, 3, 4])));
        ignore(state.writer.ready);
      } else if (testCase === 'close-abort') {
        ignore(state.writer.close());
      } else if (testCase === 'drain-reentry') {
        for (let i = 0; i < 4; i++) {
          ignore(state.writer.write(new Uint8Array([i])));
        }
      }
      state.enqueued.resolve();
      return new Response('enqueued');
    }

    if (url.pathname === '/trigger') {
      state.trigger.resolve();
      return new Response('triggered');
    }

    return new Response('not found', { status: 404 });
  },
};
