// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// pipeTo/pipeThrough argument plumbing: brand checks, option getter
// evaluation, and validation failures — all BEFORE any locks are taken.

import { strictEqual, rejects, deepStrictEqual, throws } from 'node:assert';
import { tsSpec } from 'which-impl';

// The four pipe options are read once each, in spec order, before the
// pipe starts.
export const optionGetterReadOrder = {
  async test() {
    const reads = [];
    const opts = {};
    for (const k of [
      'preventAbort',
      'preventCancel',
      'preventClose',
      'signal',
    ]) {
      Object.defineProperty(opts, k, {
        get() {
          reads.push(k);
          return undefined;
        },
        enumerable: true,
      });
    }
    const rs = new ReadableStream({
      start(c) {
        c.close();
      },
    });
    await rs.pipeTo(new WritableStream({}), opts);
    deepStrictEqual(reads, [
      'preventAbort',
      'preventCancel',
      'preventClose',
      'signal',
    ]);
  },
};

// A throwing option getter rejects the pipe with that very error and
// leaves both streams unlocked.
export const throwingOptionGetter = {
  async test() {
    const gerr = new Error('getter-err');
    const rs = new ReadableStream({});
    const ws = new WritableStream({});
    let caught;
    await rs
      .pipeTo(ws, {
        get preventAbort() {
          throw gerr;
        },
      })
      .catch((e) => (caught = e));
    strictEqual(caught, gerr);
    strictEqual(rs.locked, false);
    strictEqual(ws.locked, false);
  },
};

// A non-AbortSignal signal option rejects TypeError without locking.
export const invalidSignalRejected = {
  async test() {
    const rs = new ReadableStream({});
    await rejects(rs.pipeTo(new WritableStream({}), { signal: 'nope' }), {
      name: 'TypeError',
    });
    strictEqual(rs.locked, false);
  },
};

// The pipe options convert as a WebIDL dictionary (parity): null means no
// options, so the pipe closes the destination; a function's members are
// read, here preventClose; every other primitive throws TypeError from
// pipeThrough, and pipeTo rejects with one, with jsg's texts except under
// TypeScript with spec_compliant_streams.
export const pipeOptionsShapes = {
  async test() {
    const closed = [];
    const pipeClosedSource = (name, options) =>
      new ReadableStream({
        start(c) {
          c.close();
        },
      }).pipeTo(
        new WritableStream({
          close() {
            closed.push(name);
          },
        }),
        options
      );
    await pipeClosedSource('null', null);
    await pipeClosedSource(
      'function',
      Object.assign(function options() {}, { preventClose: true })
    );
    deepStrictEqual(closed, ['null']);
    const optionsError = (method) => ({
      name: 'TypeError',
      message: tsSpec
        ? 'Pipe options must be an object'
        : `Failed to execute '${method}' on 'ReadableStream': parameter 2 ` +
          "is not of type 'PipeToOptions'.",
    });
    for (const options of [5, 'x', true, 1n, Symbol('s')]) {
      throws(
        () => new ReadableStream().pipeThrough(new TransformStream(), options),
        optionsError('pipeThrough')
      );
      await rejects(
        new ReadableStream().pipeTo(new WritableStream(), options),
        optionsError('pipeTo')
      );
    }
  },
};

// Brand checks: pipeTo on a non-stream this, a non-WritableStream
// destination, and pipeThrough with a bad pair. DIVERGENCE (the WPT
// general.any brand seed): C++, and TypeScript without
// spec_compliant_streams, THROW the TypeError synchronously from pipeTo;
// TypeScript with the flag returns a rejected promise (spec).
export const brandChecks = {
  async test() {
    const ws = new WritableStream({});
    const rs = new ReadableStream({});
    if (tsSpec) {
      await rejects(ReadableStream.prototype.pipeTo.call({}, ws), {
        name: 'TypeError',
      });
      await rejects(rs.pipeTo({}), { name: 'TypeError' });
    } else {
      // Even with capture_async_api_throws pinned, the broken-brand
      // `this` fails before the capture wrapper: synchronous throw. A
      // real stream with a bad destination rejects.
      throws(() => ReadableStream.prototype.pipeTo.call({}, ws), {
        name: 'TypeError',
      });
      await rejects(rs.pipeTo({}), { name: 'TypeError' });
    }
    strictEqual(rs.locked, false);
    throws(() => rs.pipeThrough({}), { name: 'TypeError' });
    strictEqual(rs.locked, false);
  },
};

// The TypeErrors a pipe fails with on a locked endpoint, with C++'s
// messages except under TypeScript with spec_compliant_streams (ledger
// #18). C++'s pipeTo drops the period of its locked-destination message.
const lockedSourceError = {
  name: 'TypeError',
  message: tsSpec
    ? 'Cannot pipe a stream that is locked'
    : 'This ReadableStream is currently locked to a reader.',
};
const lockedDestinationError = {
  name: 'TypeError',
  message: tsSpec
    ? 'Cannot pipe to a locked writable stream'
    : 'This WritableStream is currently locked to a writer.',
};
const pipeToLockedDestinationError = tsSpec
  ? lockedDestinationError
  : {
      name: 'TypeError',
      message: 'This WritableStream is currently locked to a writer',
    };

// pipeThrough throws synchronously on locked endpoints without
// disturbing the other side.
export const pipeThroughLockedEndpoints = {
  test() {
    const rs = new ReadableStream({});
    rs.getReader();
    const t = new TransformStream();
    throws(() => rs.pipeThrough(t), lockedSourceError);
    strictEqual(t.writable.locked, false);
    const rs2 = new ReadableStream({});
    const t2 = new TransformStream();
    t2.writable.getWriter();
    throws(() => rs2.pipeThrough(t2), lockedDestinationError);
    strictEqual(rs2.locked, false);
  },
};

// pipeTo rejects on locked endpoints without locking the other side.
export const pipeToLockedEndpoints = {
  async test() {
    const rs = new ReadableStream({});
    rs.getReader();
    const ws = new WritableStream({});
    await rejects(rs.pipeTo(ws), lockedSourceError);
    strictEqual(ws.locked, false);
    const rs2 = new ReadableStream({});
    const ws2 = new WritableStream({});
    ws2.getWriter();
    await rejects(rs2.pipeTo(ws2), pipeToLockedDestinationError);
    strictEqual(rs2.locked, false);
  },
};

// A TypeError without internal names (`#writer`), and no lock taken.
const cleanTypeError = (e) => e.name === 'TypeError' && !/#/.test(e.message);

// A non-WritableStream destination fails before the source is locked.
export const badDestinationLeavesSourceUnlocked = {
  async test() {
    const rs = new ReadableStream({});
    throws(
      () => rs.pipeThrough({ readable: new ReadableStream(), writable: {} }),
      cleanTypeError
    );
    strictEqual(rs.locked, false);
    await rejects(rs.pipeTo({}), cleanTypeError);
    strictEqual(rs.locked, false);
  },
};

// Options are read before the locked checks, so an option getter that
// locks the destination fails the pipe without locking the source.
export const optionGetterLocksDestination = {
  async test() {
    const rs = new ReadableStream({});
    const t = new TransformStream();
    throws(
      () =>
        rs.pipeThrough(t, {
          get preventAbort() {
            t.writable.getWriter();
            return false;
          },
        }),
      lockedDestinationError
    );
    strictEqual(rs.locked, false);
    const ws = new WritableStream({});
    await rejects(
      rs.pipeTo(ws, {
        get preventAbort() {
          ws.getWriter();
          return false;
        },
      }),
      pipeToLockedDestinationError
    );
    strictEqual(rs.locked, false);
  },
};

// pipeThrough checks the writable's lock internally, not through its
// user-visible `locked`.
export const shadowedWritableLocked = {
  test() {
    const rs = new ReadableStream({});
    const t = new TransformStream();
    t.writable.getWriter();
    Object.defineProperty(t.writable, 'locked', { value: false });
    throws(() => rs.pipeThrough(t), lockedDestinationError);
    strictEqual(rs.locked, false);
  },
};
