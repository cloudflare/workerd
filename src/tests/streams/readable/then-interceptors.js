// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Object.prototype.then pollution while a read settles: the streams
// machinery must neither invoke the interceptor as a thenable nor leak
// it into results, and what the interceptor does to the stream while a
// result settles must not disturb the other consumers of a tee, or the
// other reads a cancel() or close() answered. Consuming a body consults the
// interceptor only for the result it hands the caller.

import { deepStrictEqual, rejects, strictEqual } from 'node:assert';
import { tsSpec } from 'which-impl';

const enc = new TextEncoder();

const TIMEOUT = Symbol('timeout');
function settled(promise) {
  return Promise.race([promise, scheduler.wait(50).then(() => TIMEOUT)]);
}

// Runs fn with an Object.prototype.then getter installed that calls onFire
// with the object whose `then` is being looked up (a settling read result
// among them) and yields no thenable.
async function withThenGetter(onFire, fn) {
  Object.defineProperty(Object.prototype, 'then', {
    get() {
      onFire(this);
      return undefined;
    },
    configurable: true,
  });
  try {
    await fn();
  } finally {
    delete Object.prototype.then;
  }
}

function teedWithPendingReads(highWaterMark = 1) {
  let controller;
  const rs = new ReadableStream(
    {
      start(c) {
        controller = c;
      },
    },
    { highWaterMark }
  );
  const [a, b] = rs.tee();
  const readerA = a.getReader();
  const readerB = b.getReader();
  return {
    controller,
    readerA,
    readerB,
    readA: readerA.read(),
    readB: readerB.read(),
  };
}

// The getter fires while branch A's read result settles and cancels A. The
// chunk still reaches branch B's pending read, and B's backlog still counts
// toward desiredSize.
export const thenGetterCancelsBranchDuringEnqueue = {
  async test() {
    const { controller, readerA, readA, readB } = teedWithPendingReads();
    let fired = 0;
    await withThenGetter(
      (result) => {
        if (result.value === 'x' && result.done === false && fired++ === 0) {
          readerA.cancel('bye');
        }
      },
      async () => {
        controller.enqueue('x');
        deepStrictEqual(await settled(readA), { value: 'x', done: false });
        deepStrictEqual(await settled(readB), { value: 'x', done: false });
      }
    );
  },
};

export const thenGetterCancelsBranchDuringEnqueueBacklog = {
  async test() {
    let controller;
    const rs = new ReadableStream(
      {
        start(c) {
          controller = c;
        },
      },
      { highWaterMark: 1 }
    );
    const [a, b] = rs.tee();
    const readerA = a.getReader();
    const readA = readerA.read();
    let fired = 0;
    await withThenGetter(
      (result) => {
        if (result.value === 'x' && result.done === false && fired++ === 0) {
          readerA.cancel('bye');
        }
      },
      async () => {
        controller.enqueue('x');
        deepStrictEqual(await settled(readA), { value: 'x', done: false });
        // B has not read: its backlog of one chunk is the slowest consumer's.
        strictEqual(controller.desiredSize, 0);
        deepStrictEqual(await settled(b.getReader().read()), {
          value: 'x',
          done: false,
        });
      }
    );
  },
};

// The same during close(): the sentinel settles A's read as done, the
// getter cancels A, and B's pending read still resolves done.
export const thenGetterCancelsBranchDuringClose = {
  async test() {
    const { controller, readerA, readA, readB } = teedWithPendingReads();
    let fired = 0;
    await withThenGetter(
      (result) => {
        if (result.done === true && fired++ === 0) {
          readerA.cancel('bye');
        }
      },
      async () => {
        controller.close();
        for (const read of [readA, readB]) {
          const result = await settled(read);
          strictEqual(result.done, true);
          strictEqual(result.value, undefined);
        }
      }
    );
  },
};

// The getter errors the source while close() settles A's read: the close is
// complete by then, so the source has closed, the error() does nothing, and
// both branches stay closed (parity).
export const thenGetterErrorsSourceDuringClose = {
  async test() {
    const { controller, readerA, readerB, readA, readB } =
      teedWithPendingReads();
    let fired = 0;
    let desiredSize;
    await withThenGetter(
      (result) => {
        if (result.done === true && fired++ === 0) {
          desiredSize = controller.desiredSize;
          controller.error(new Error('nested'));
        }
      },
      async () => {
        controller.close();
        for (const read of [readA, readB]) {
          const result = await settled(read);
          strictEqual(result.done, true);
          strictEqual(result.value, undefined);
        }
      }
    );
    strictEqual(desiredSize, 0);
    strictEqual(await settled(readerA.closed), undefined);
    strictEqual(await settled(readerB.closed), undefined);
  },
};

// The same with a third branch, C, holding a queued chunk. A and B have
// closed: B's read, which the close had yet to settle when the getter ran,
// still resolves done. C has chunks to drain, so the error() errors it in
// TypeScript (ledger #18); C++ ignores it, as TypeScript does without
// spec_compliant_streams, and C drains to a close.
export const thenGetterErrorsSourceDuringPartialClose = {
  async test() {
    let controller;
    const rs = new ReadableStream(
      {
        start(c) {
          controller = c;
        },
      },
      { highWaterMark: 2 }
    );
    const [a, rest] = rs.tee();
    const [b, c] = rest.tee();
    const readerA = a.getReader();
    const readerB = b.getReader();
    controller.enqueue('x');
    for (const reader of [readerA, readerB]) {
      deepStrictEqual(await settled(reader.read()), {
        value: 'x',
        done: false,
      });
    }
    const readA = readerA.read();
    const readB = readerB.read();
    const nested = new Error('nested');
    let fired = 0;
    await withThenGetter(
      (result) => {
        if (result.done === true && fired++ === 0) controller.error(nested);
      },
      async () => {
        controller.close();
        for (const read of [readA, readB]) {
          const result = await settled(read);
          strictEqual(result.done, true);
          strictEqual(result.value, undefined);
        }
      }
    );
    strictEqual(await settled(readerA.closed), undefined);
    strictEqual(await settled(readerB.closed), undefined);
    const readerC = c.getReader();
    if (tsSpec) {
      await rejects(settled(readerC.read()), (error) => error === nested);
    } else {
      deepStrictEqual(await settled(readerC.read()), {
        value: 'x',
        done: false,
      });
      const end = await settled(readerC.read());
      strictEqual(end.done, true);
      strictEqual(end.value, undefined);
    }
  },
};

// Three consumers (B re-teed into C and D): the getter lets A's result pass,
// then cancels both A and C while C's settles, leaving D as the only
// consumer that has not yet been served. D's read still resolves.
export const thenGetterCancelsTwoBranchesDuringEnqueue = {
  async test() {
    let controller;
    const rs = new ReadableStream(
      {
        start(c) {
          controller = c;
        },
      },
      { highWaterMark: 1 }
    );
    const [a, b] = rs.tee();
    const [c, d] = b.tee();
    const readerA = a.getReader();
    const readerC = c.getReader();
    const readerD = d.getReader();
    const readA = readerA.read();
    const readC = readerC.read();
    const readD = readerD.read();
    let fired = 0;
    await withThenGetter(
      (result) => {
        if (result.value === 'x' && result.done === false && ++fired === 2) {
          readerA.cancel('bye');
          readerC.cancel('bye');
        }
      },
      async () => {
        controller.enqueue('x');
        deepStrictEqual(await settled(readA), { value: 'x', done: false });
        deepStrictEqual(await settled(readC), { value: 'x', done: false });
        deepStrictEqual(await settled(readD), { value: 'x', done: false });
      }
    );
  },
};

// The getter releases the reader while cancel() or close() settles its
// pending reads, from the first read's result. Either call answers every
// read at once, so the next read still resolves done rather than rejecting
// with the release.
export const thenGetterReleasesReaderWhileReadsSettle = {
  async test() {
    const ends = {
      cancel: (reader) => reader.cancel('bye'),
      close: (reader, controller) => controller.close(),
    };
    for (const [name, end] of Object.entries(ends)) {
      const { rs, controller } = pushSource();
      const reader = rs.getReader();
      const reads = [reader.read(), reader.read()];
      let fired = 0;
      await withThenGetter(
        (target) => {
          if (Object.hasOwn(target, 'done') && fired++ === 0) {
            reader.releaseLock();
          }
        },
        async () => {
          const ended = end(reader, controller);
          for (const read of reads) {
            const result = await settled(read);
            strictEqual(result.done, true, name);
            strictEqual(result.value, undefined, name);
          }
          strictEqual(fired > 0, true, `${name}: the then getter did not run`);
          await ended;
        }
      );
    }
  },
};

export const thenGetterFireCountOnRead = {
  async test() {
    let fired = 0;
    let controller;
    const rs = new ReadableStream({
      start(c) {
        controller = c;
      },
    });
    const reader = rs.getReader();
    try {
      Object.defineProperty(Object.prototype, 'then', {
        get() {
          fired++;
          return undefined;
        },
        configurable: true,
      });
      const read = reader.read();
      controller.enqueue('x');
      const r = await read;
      strictEqual(r.value, 'x');
      controller.close();
      await reader.closed;
    } finally {
      delete Object.prototype.then;
    }
    strictEqual('then' in {}, false, 'interceptor must be removed');
    // Counts measured in the wd-test harness context (see the transform
    // suite's thenGetterFireCount for the context-sensitivity note).
    strictEqual(fired, 1);
  },
};

// Counts the then-getter fires on read results while op runs, and checks
// that every result op returns is an ordinary object. A result is an object
// with an own `done` (a C++ end-of-stream result has no `value`).
async function resultThenLookups(op) {
  let fired = 0;
  let results;
  await withThenGetter(
    (target) => {
      if (Object.hasOwn(target, 'done')) {
        fired++;
      }
    },
    async () => {
      results = await op();
    }
  );
  for (const result of results ?? []) {
    strictEqual(Object.getPrototypeOf(result), Object.prototype);
  }
  return fired;
}

function pushSource(highWaterMark = 1) {
  let controller;
  const rs = new ReadableStream(
    {
      start(c) {
        controller = c;
      },
    },
    { highWaterMark }
  );
  return { rs, controller };
}

// Resolving the promise read() returns looks `then` up on its result once,
// whether the read is answered from the queue, waits for enqueue() or
// close(), or finds the stream closed; a tee branch's read too.
export const thenGetterFiresOncePerRead = {
  async test() {
    const cases = {
      queued() {
        const { rs, controller } = pushSource();
        controller.enqueue('x');
        return async () => [await rs.getReader().read()];
      },
      waitsForEnqueue() {
        const { rs, controller } = pushSource();
        const reader = rs.getReader();
        return async () => {
          const read = reader.read();
          controller.enqueue('x');
          return [await read];
        };
      },
      waitsForClose() {
        const { rs, controller } = pushSource();
        const reader = rs.getReader();
        return async () => {
          const read = reader.read();
          controller.close();
          return [await read];
        };
      },
      lastChunkWithCloseRequested() {
        const { rs, controller } = pushSource();
        controller.enqueue('x');
        controller.close();
        return async () => [await rs.getReader().read()];
      },
      closed() {
        const { rs, controller } = pushSource();
        controller.close();
        return async () => [await rs.getReader().read()];
      },
      teeBranchWaitsForEnqueue() {
        const { rs, controller } = pushSource();
        const [branch] = rs.tee();
        const reader = branch.getReader();
        return async () => {
          const read = reader.read();
          controller.enqueue('x');
          return [await read];
        };
      },
    };
    for (const [name, setup] of Object.entries(cases)) {
      const op = setup();
      const fired = await resultThenLookups(op);
      strictEqual(fired, 1, `${name}: ${fired}`);
    }
  },
};

// When the getter runs for a read waiting on enqueue() or close(): inside
// the call, as the call resolves the read promise (spec; Node agrees),
// versus once the call has returned (C++, and TypeScript without
// spec_compliant_streams; ledger #16).
export const thenGetterTimingForWaitingRead = {
  async test() {
    for (const end of ['enqueue', 'close']) {
      const { rs, controller } = pushSource();
      const reader = rs.getReader();
      const read = reader.read();
      const events = [];
      await withThenGetter(
        (target) => {
          if (Object.hasOwn(target, 'done')) events.push('getter');
        },
        async () => {
          if (end === 'enqueue') controller.enqueue('x');
          else controller.close();
          events.push('returned');
          await read;
        }
      );
      deepStrictEqual(
        events,
        tsSpec ? ['getter', 'returned'] : ['returned', 'getter'],
        end
      );
    }
  },
};

// A pipe's reads settle internal promises only: the getter never sees a
// read result, whether the pipe finds chunks queued or waits for them.
export const thenGetterNotConsultedByPipeReads = {
  async test() {
    const queued = pushSource();
    for (const chunk of ['a', 'b']) queued.controller.enqueue(chunk);
    queued.controller.close();
    const waiting = pushSource();
    const got = [];
    const sink = () =>
      new WritableStream({
        write(chunk) {
          got.push(chunk);
        },
      });
    const fired = await resultThenLookups(async () => {
      await queued.rs.pipeTo(sink());
      const pipe = waiting.rs.pipeTo(sink());
      await scheduler.wait(0);
      waiting.controller.enqueue('c');
      await scheduler.wait(0);
      waiting.controller.enqueue('d');
      waiting.controller.close();
      await pipe;
    });
    deepStrictEqual(got, ['a', 'b', 'c', 'd']);
    strictEqual(fired, 0);
  },
};

// An async-iterator next() made while no other is pending looks `then` up
// once, answered from the queue or waiting for a chunk. A next() made while
// another is still pending settles by adopting the promise of the step it
// waited for, which looks `then` up a second time (WebIDL; Node agrees);
// C++, and TypeScript without spec_compliant_streams, look it up once
// (ledger #24). The first next() waits for nothing.
export const thenGetterPerIteratorNext = {
  async test() {
    const primed = async (chunks) => {
      const { rs, controller } = pushSource(chunks.length + 1);
      for (const chunk of chunks) controller.enqueue(chunk);
      const it = rs.values();
      await it.next();
      return { it, controller };
    };
    {
      const { it } = await primed(['x', 'y']);
      strictEqual(await resultThenLookups(async () => [await it.next()]), 1);
    }
    {
      const { it, controller } = await primed(['x']);
      const fired = await resultThenLookups(async () => {
        const next = it.next();
        await scheduler.wait(0);
        controller.enqueue('y');
        return [await next];
      });
      strictEqual(fired, 1);
    }
    const chained = tsSpec ? 2 : 1;
    {
      const { it } = await primed(['x', 'y', 'z']);
      const fired = await resultThenLookups(async () => {
        const first = it.next();
        const second = it.next();
        return [await first, await second];
      });
      strictEqual(fired, 1 + chained);
    }
    {
      const { rs, controller } = pushSource();
      controller.enqueue('x');
      const it = rs.values();
      strictEqual(await resultThenLookups(async () => [await it.next()]), 1);
    }
  },
};

// An async-iterator return() looks `then` up once on a live iterator,
// whose return steps settle with undefined. On a finished iterator, whose
// last next() reported done or rejected, the return steps resolve with a
// result object of their own before return() builds the caller's, so
// TypeScript with spec_compliant_streams looks it up twice (WebIDL); Node
// looks it up once, as C++ and TypeScript without the flag do after done
// (ledger #26). After a rejected next(), C++ and TypeScript without the
// flag reject return() with the error (ledger #22).
export const thenGetterPerIteratorReturn = {
  async test() {
    {
      const { rs } = pushSource();
      const it = rs.values();
      const fired = await resultThenLookups(async () => [await it.return('v')]);
      strictEqual(fired, 1);
    }
    const finished = async (it) => {
      let result;
      const fired = await resultThenLookups(async () => {
        result = await it.return('v');
        return [result];
      });
      deepStrictEqual(result, { value: 'v', done: true });
      strictEqual(fired, tsSpec ? 2 : 1);
    };
    {
      const { rs, controller } = pushSource();
      controller.close();
      const it = rs.values();
      strictEqual((await it.next()).done, true);
      await finished(it);
    }
    {
      const { rs, controller } = pushSource();
      const boom = new Error('boom');
      controller.error(boom);
      const it = rs.values();
      await rejects(it.next(), (e) => e === boom);
      if (tsSpec) {
        await finished(it);
      } else {
        await rejects(it.return('v'), (e) => e === boom);
      }
    }
  },
};

// Consuming a body consults a patched Object.prototype.then only when the
// promise returned to the caller resolves, with the result: the runtime's
// internal steps are not intercepted (parity). The patch removes itself on
// first use, as WPT's response-stream-with-broken-then does, and answers
// 'intercepted'. text() resolves with a string, which has no then to look
// up.
export const thenPatchOnlyInterceptsConsumptionResult = {
  async test() {
    const form = {
      headers: { 'content-type': 'application/x-www-form-urlencoded' },
    };
    const bodies = {
      native: (text) => text,
      queued: (text) =>
        new ReadableStream({
          start(c) {
            c.enqueue(enc.encode(text));
            c.close();
          },
        }),
    };
    const consumers = [
      ['arrayBuffer', 'hello', undefined, 'intercepted', 1],
      ['bytes', 'hello', undefined, 'intercepted', 1],
      ['blob', 'hello', undefined, 'intercepted', 1],
      ['text', 'hello', undefined, 'hello', 0],
      ['json', '{"a":1}', undefined, 'intercepted', 1],
      ['formData', 'a=1', form, 'intercepted', 1],
    ];
    for (const [kind, makeBody] of Object.entries(bodies)) {
      for (const [method, text, init, expected, calls] of consumers) {
        const response = new Response(makeBody(text), init);
        let thenCalls = 0;
        Object.prototype.then = function (onFulfilled) {
          thenCalls++;
          delete Object.prototype.then;
          onFulfilled('intercepted');
        };
        let result;
        try {
          result = await response[method]();
        } finally {
          delete Object.prototype.then;
        }
        const label = `${kind} ${method}()`;
        strictEqual(result, expected, label);
        strictEqual(thenCalls, calls, label);
      }
    }
  },
};
