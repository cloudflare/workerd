// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// How a pipe observes its AbortSignal: only a real abort stops it (the
// spec's abort algorithm), not the 'abort' event, and nothing a user's
// 'abort' listener does can prevent it.

import { strictEqual, deepStrictEqual, rejects, throws } from 'node:assert';
import { tsSpec } from 'which-impl';

function recordingPipe(signal) {
  let rc;
  const rs = new ReadableStream({
    start(c) {
      rc = c;
    },
  });
  const written = [];
  const ws = new WritableStream({
    write(chunk) {
      written.push(chunk);
    },
  });
  const pipe = rs.pipeTo(ws, { signal });
  return { rs, ws, rc, written, pipe };
}

// A synthetic 'abort' event on a signal that is not aborted leaves the
// pipe running.
export const syntheticAbortEventIgnored = {
  async test() {
    const ac = new AbortController();
    const { rs, ws, rc, written, pipe } = recordingPipe(ac.signal);
    await scheduler.wait(0);
    ac.signal.dispatchEvent(new Event('abort'));
    rc.enqueue('a');
    rc.close();
    await pipe;
    deepStrictEqual(written, ['a']);
    strictEqual(rs.locked, false);
    strictEqual(ws.locked, false);
  },
};

// A listener registered before the pipe that stops immediate propagation
// does not keep the abort from the pipe.
export const stopImmediatePropagationDoesNotBlockAbort = {
  async test() {
    const ac = new AbortController();
    const reason = new Error('boom');
    ac.signal.addEventListener('abort', (e) => e.stopImmediatePropagation());
    const { rs, ws, rc, pipe } = recordingPipe(ac.signal);
    await scheduler.wait(0);
    ac.abort(reason);
    // The C++ pipe notices the abort on its next step.
    rc.enqueue('a');
    const outcome = await Promise.race([
      pipe.then(
        () => 'fulfilled',
        (e) => e
      ),
      scheduler.wait(1000).then(() => 'pending'),
    ]);
    strictEqual(outcome, reason);
    strictEqual(rs.locked, false);
    strictEqual(ws.locked, false);
  },
};

// Aborting after the pipe has settled has no effect on either stream.
export const abortAfterPipeSettled = {
  async test() {
    const ac = new AbortController();
    const { rs, ws, rc, written, pipe } = recordingPipe(ac.signal);
    rc.enqueue('a');
    rc.close();
    await pipe;
    ac.abort(new Error('late'));
    await scheduler.wait(0);
    deepStrictEqual(written, ['a']);
    const writer = ws.getWriter();
    await writer.closed;
    strictEqual(rs.locked, false);
  },
};

// A pipe into an internal stream with an already-aborted signal rejects
// with the signal's reason.
// DIVERGENCE (ledger #20): C++, and TypeScript without
// spec_compliant_streams, check the signal before taking either endpoint,
// once the source is marked disturbed: the source is left readable and the
// destination writable. TypeScript with the flag follows the spec: the
// pipe takes both, cancels the source and aborts the destination.
export const preAbortedPipeIntoInternal = {
  async test() {
    const reason = new Error('early');
    let cancelArg = 'not-called';
    const source = new ReadableStream({
      start(c) {
        c.enqueue(new Uint8Array([1]));
      },
      cancel(r) {
        cancelArg = r;
      },
    });
    const { writable, readable } = new IdentityTransformStream();
    const signal = AbortSignal.abort(reason);
    await rejects(source.pipeTo(writable, { signal }), (e) => e === reason);
    strictEqual(source.locked, false);
    strictEqual(writable.locked, false);
    throws(() => new Response(source), TypeError);
    const reader = source.getReader();
    const writer = writable.getWriter();
    if (tsSpec) {
      strictEqual(cancelArg, reason);
      deepStrictEqual(await reader.read(), { done: true, value: undefined });
      await rejects(writer.closed, (e) => e === reason);
    } else {
      strictEqual(cancelArg, 'not-called');
      deepStrictEqual(await reader.read(), {
        done: false,
        value: new Uint8Array([1]),
      });
      const output = readable.getReader();
      const [, chunk] = await Promise.all([
        writer.write(new Uint8Array([2])),
        output.read(),
      ]);
      deepStrictEqual(chunk, { done: false, value: new Uint8Array([2]) });
    }

    // pipeThrough() takes the same steps: the spec's pipe locks the source
    // at once.
    const other = new ReadableStream();
    other.pipeThrough(new IdentityTransformStream(), { signal });
    strictEqual(other.locked, tsSpec);
  },
};

// An aborted pipe that has written nothing leaves alone the write a
// released writer left in flight in an identity stream: a reader still gets
// its bytes, and the write resolves. The pipe settles once the write is
// done.
export const abortedPipeLeavesEarlierWriteAlone = {
  async test() {
    const { writable, readable } = new IdentityTransformStream();
    const writer = writable.getWriter();
    const earlier = writer.write(new Uint8Array([1]));
    writer.releaseLock();
    const controller = new AbortController();
    const pipe = new ReadableStream().pipeTo(writable, {
      signal: controller.signal,
      preventAbort: true,
      preventCancel: true,
    });
    controller.abort(new Error('pipe canceled'));
    const [read] = await Promise.all([
      readable.getReader().read(),
      rejects(pipe, { message: 'pipe canceled' }),
      earlier,
    ]);
    deepStrictEqual(read, { done: false, value: new Uint8Array([1]) });
  },
};

// DIVERGENCE (ledger #21): a pipe into an identity stream behind a write a
// released writer left in flight. C++ queues the pipe behind the write, as
// TypeScript does without spec_compliant_streams: it reads nothing, and an
// abort meanwhile rejects it once the write is done, leaving the source's
// chunk unread. With the flag the pipe does not wait behind the write
// (spec), so the abort settles it while the write is still in flight.
export const pipeBehindEarlierWriteReadsNothing = {
  async test() {
    const { writable, readable } = new IdentityTransformStream();
    const writer = writable.getWriter();
    const earlier = writer.write(new Uint8Array([1]));
    writer.releaseLock();
    const source = new ReadableStream({
      start(c) {
        c.enqueue(new Uint8Array([2]));
      },
    });
    const controller = new AbortController();
    const pipe = source.pipeTo(writable, {
      signal: controller.signal,
      preventAbort: true,
      preventCancel: true,
    });
    let settled = false;
    pipe.then(
      () => (settled = true),
      () => (settled = true)
    );
    await scheduler.wait(1);
    controller.abort(new Error('pipe canceled'));
    await scheduler.wait(1);
    strictEqual(settled, tsSpec);
    deepStrictEqual(await readable.getReader().read(), {
      done: false,
      value: new Uint8Array([1]),
    });
    await earlier;
    await rejects(pipe, { message: 'pipe canceled' });
    strictEqual(writable.locked, false);
    if (!tsSpec) {
      deepStrictEqual(await source.getReader().read(), {
        done: false,
        value: new Uint8Array([2]),
      });
    }
  },
};

// DIVERGENCE (ledger #23): a pipe C++ pumps through kj, from a native or
// internal source into an internal stream, that fails once the pump has
// begun: its signal aborts it, which cancels the write parked in the
// identity stream, or the destination fails that write. C++ errors the
// source with the pipe's error, whatever preventCancel says, also once the
// pipe has read it to its end; TypeScript without spec_compliant_streams
// does the same. With the flag the pipe cancels the source unless
// preventCancel (spec): a source read to its end stays closed, and one the
// pipe's read closed has begun the closing of the destination, which the
// abort does not stop (ledger #24).
export const failedPumpErrorsSource = {
  async test() {
    const sources = [
      // Read to its end by the pipe's first read.
      { make: () => new Response(new Uint8Array([1])).body, ended: true },
      {
        make: () => new Response(new Uint8Array([1])).body.tee()[0],
        ended: true,
      },
      // Still readable when the pipe fails.
      {
        make: () => new Response(new Uint8Array(1 << 20)).body,
        ended: false,
      },
      // Closed by the pipe's read, which took its last chunk.
      {
        make: async () => {
          const gzipped = await new Response(
            new Response(new Uint8Array(64)).body.pipeThrough(
              new CompressionStream('gzip')
            )
          ).bytes();
          const { readable, writable } = new DecompressionStream('gzip');
          const writer = writable.getWriter();
          writer.write(gzipped);
          writer.close();
          await scheduler.wait(1);
          return readable;
        },
        ended: true,
        closedByPipe: true,
      },
      // Its close is requested, with chunks still queued.
      {
        make: async () => {
          const { readable, writable } = new CompressionStream('gzip');
          const writer = writable.getWriter();
          writer.write(new Uint8Array(64));
          writer.close();
          await scheduler.wait(1);
          return readable;
        },
        ended: false,
      },
    ];
    for (const { make, ended, closedByPipe = false } of sources) {
      for (const preventAbort of [false, true]) {
        for (const preventCancel of [false, true]) {
          const source = await make();
          const { readable, writable } = new IdentityTransformStream();
          const controller = new AbortController();
          const pipe = source.pipeTo(writable, {
            signal: controller.signal,
            preventAbort,
            preventCancel,
          });
          pipe.catch(() => {});
          await scheduler.wait(1);
          controller.abort(new Error('pipe canceled'));
          if (tsSpec) {
            // The abort waits for the pipe's writes, which reads complete.
            const reader = readable.getReader();
            (async () => {
              while (!(await reader.read()).done);
            })().catch(() => {});
          }
          if (tsSpec && closedByPipe) {
            await pipe;
          } else {
            await rejects(pipe, { message: 'pipe canceled' });
          }
          const read = source.getReader().read();
          if (!tsSpec) {
            await rejects(read, { message: 'pipe canceled' });
          } else if (ended || !preventCancel) {
            strictEqual((await read).done, true);
          } else {
            strictEqual((await read).done, false);
          }
        }
      }
    }
    for (const preventCancel of [false, true]) {
      const source = new Response(new Uint8Array([1])).body;
      const { readable, writable } = new IdentityTransformStream();
      const pipe = source.pipeTo(writable, { preventCancel });
      pipe.catch(() => {});
      await scheduler.wait(1);
      // The cancel rejects the write parked in the identity stream.
      await readable.cancel(new Error('readable canceled'));
      await rejects(pipe, { message: 'readable canceled' });
      const read = source.getReader().read();
      if (tsSpec) {
        strictEqual((await read).done, true);
      } else {
        await rejects(read, { message: 'readable canceled' });
      }
    }
  },
};

// A pipe from a JavaScript-backed source into an identity stream, aborted
// while its write is parked there. C++ reads such a source with a loop that
// checks the signal only between its steps, so the abort waits for the
// write, as the spec has it. The pipe then cancels the source unless
// preventCancel, and aborts the destination unless preventAbort.
export const abortedJsSourcePipeWaitsForWrite = {
  async test() {
    for (const preventAbort of [false, true]) {
      for (const preventCancel of [false, true]) {
        const reason = new Error('pipe canceled');
        let cancelReason;
        const source = new ReadableStream({
          start(c) {
            c.enqueue(new Uint8Array([1]));
            c.enqueue(new Uint8Array([2]));
          },
          cancel(r) {
            cancelReason = r;
          },
        });
        const { readable, writable } = new IdentityTransformStream();
        const controller = new AbortController();
        const pipe = source.pipeTo(writable, {
          signal: controller.signal,
          preventAbort,
          preventCancel,
        });
        let settled = false;
        pipe.then(
          () => (settled = true),
          () => (settled = true)
        );
        await scheduler.wait(1);
        controller.abort(reason);
        await scheduler.wait(1);
        strictEqual(settled, false);
        const reader = readable.getReader();
        deepStrictEqual(await reader.read(), {
          done: false,
          value: new Uint8Array([1]),
        });
        await rejects(pipe, { message: 'pipe canceled' });
        strictEqual(source.locked, false);
        strictEqual(writable.locked, false);
        if (preventCancel) {
          strictEqual(cancelReason, undefined);
          deepStrictEqual(await source.getReader().read(), {
            done: false,
            value: new Uint8Array([2]),
          });
        } else {
          strictEqual(cancelReason, reason);
        }
        if (preventAbort) {
          const write = writable.getWriter().write(new Uint8Array([3]));
          deepStrictEqual(await reader.read(), {
            done: false,
            value: new Uint8Array([3]),
          });
          await write;
        } else {
          await rejects(reader.read(), { message: 'pipe canceled' });
        }
      }
    }
  },
};

// DIVERGENCE (ledger #24): a pipe into an internal stream whose source
// closes while the pipe's write is parked in the identity stream, and whose
// signal aborts it then. C++ checks the signal before the source's state,
// once the write has completed, so the pipe rejects with the abort reason,
// and aborts the destination unless preventAbort; TypeScript without
// spec_compliant_streams does the same. With the flag the pipe has begun
// to close the destination once the source closed, and ignores the abort
// (spec): it fulfills once the write has completed.
export const abortDuringLastWriteWinsOverSourceClose = {
  async test() {
    for (const preventAbort of [false, true]) {
      const source = new ReadableStream({
        start(c) {
          c.enqueue(new Uint8Array([1]));
          c.close();
        },
      });
      const { readable, writable } = new IdentityTransformStream();
      const controller = new AbortController();
      const pipe = source.pipeTo(writable, {
        signal: controller.signal,
        preventAbort,
      });
      pipe.catch(() => {});
      await scheduler.wait(1);
      controller.abort(new Error('pipe canceled'));
      const reader = readable.getReader();
      deepStrictEqual(await reader.read(), {
        done: false,
        value: new Uint8Array([1]),
      });
      if (tsSpec) {
        await pipe;
        strictEqual((await reader.read()).done, true);
        continue;
      }
      await rejects(pipe, { message: 'pipe canceled' });
      if (preventAbort) {
        const write = writable.getWriter().write(new Uint8Array([2]));
        deepStrictEqual(await reader.read(), {
          done: false,
          value: new Uint8Array([2]),
        });
        await write;
      } else {
        await rejects(reader.read(), { message: 'pipe canceled' });
      }
    }
  },
};
