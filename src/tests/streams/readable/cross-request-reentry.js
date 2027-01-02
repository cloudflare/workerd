// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Operations re-entered from inside their own settlements. Settling a
// promise made by a request that has since completed makes workerd warn
// (handle_cross_request_promise_resolution) with an Error it names as it
// makes it, so a setter patched onto Error.prototype.name runs inside the
// settlement, before the operation returns. What it does to the stream must
// find the operation complete. Each test sets a stream up in one SELF
// request (/cross-request/origin), whose pending reads and reader.closed
// promises then belong to a completed request, and runs the operation in
// another (/cross-request/settle), which reports what it observed. Every
// outcome is parity, but for ledger #7 in closeReentryReleasesReader and
// ledger #41 in errorReentryTeesBranch.

import { deepStrictEqual, strictEqual } from 'node:assert';
import { tsSpec, usingTsImpl } from 'which-impl';

const sessions = new Map();
let nextSession = 0;

const ignore = (promise) => {
  promise.catch(() => {});
};

const observe = (promise) =>
  promise.then(
    ({ done }) => ({ done }),
    (error) => ({ error: error.message })
  );

// Runs fn with a setter on Error.prototype.name that calls onFire for the
// first Error named while it is installed.
function withNameSetter(onFire, fn) {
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
      onFire();
    },
  });
  try {
    fn();
  } finally {
    Object.defineProperty(Error.prototype, 'name', descriptor);
  }
}

function originRelease() {
  let controller;
  const stream = new ReadableStream({
    start(c) {
      controller = c;
    },
  });
  const reader = stream.getReader();
  ignore(reader.closed);
  ignore(reader.read());
  return { stream, controller, reader };
}

// The source teed into two branches, each with a pending read.
function originTee() {
  let controller;
  const stream = new ReadableStream({
    start(c) {
      controller = c;
    },
  });
  const branches = stream.tee();
  const readers = branches.map((branch) => branch.getReader());
  for (const reader of readers) {
    ignore(reader.closed);
    ignore(reader.read());
  }
  return { controller, branches, readers };
}

// The source teed into A and a branch teed again into B and C. A and C read
// the source's one chunk, draining it, and B holds it unread. Only A and C
// have readers.
function originPartialClose() {
  let controller;
  const stream = new ReadableStream({
    start(c) {
      controller = c;
    },
  });
  const [a, rest] = stream.tee();
  const [b, c] = rest.tee();
  controller.enqueue('x');
  const readers = [a.getReader(), c.getReader()];
  for (const reader of readers) {
    ignore(reader.closed);
    ignore(reader.read());
  }
  return { controller, drained: [a, c], readers, unread: b };
}

// The source teed into two branches, only the first with a reader.
function originTeeOneReader() {
  let controller;
  const stream = new ReadableStream({
    start(c) {
      controller = c;
    },
  });
  const branches = stream.tee();
  const reader = branches[0].getReader();
  ignore(reader.closed);
  return { controller, branches };
}

async function settleRelease({ stream, controller, reader }) {
  const values = [];
  let entries = 0;
  let pipe;
  withNameSetter(
    () => {
      entries++;
      reader.releaseLock();
      pipe = stream.pipeTo(
        new WritableStream({
          write(value) {
            values.push(value);
          },
        })
      );
    },
    () => reader.releaseLock()
  );
  const lockedDuringPipe = stream.locked;
  controller.enqueue('x');
  controller.close();
  await pipe;
  return { entries, lockedDuringPipe, lockedAfterPipe: stream.locked, values };
}

// close() or error() on the teed source; the re-entered code tries the
// other one.
async function settleTee({ controller, branches, readers }, operation) {
  const current = readers.map((reader) => observe(reader.read()));
  let entries = 0;
  let desiredSize;
  let nestedError = null;
  withNameSetter(
    () => {
      entries++;
      desiredSize = controller.desiredSize;
      try {
        if (operation === 'close') controller.error(new Error('nested'));
        else controller.close();
      } catch (error) {
        nestedError = error.constructor.name;
      }
    },
    () => {
      if (operation === 'close') controller.close();
      else controller.error(new Error('source error'));
    }
  );
  const currentResults = await Promise.all(current);
  for (const reader of readers) reader.releaseLock();
  const fresh = branches.map((branch) => branch.getReader());
  return {
    entries,
    desiredSize,
    nestedError,
    current: currentResults,
    fresh: await Promise.all(fresh.map((reader) => observe(reader.read()))),
  };
}

// close() of the source while B still holds its chunk: A's and C's
// streams close. The re-entered code errors the source, and then reads A
// and C with new readers.
async function settlePartialClose({ controller, drained, readers }) {
  let entries = 0;
  withNameSetter(
    () => {
      entries++;
      controller.error(new Error('nested'));
    },
    () => controller.close()
  );
  for (const reader of readers) reader.releaseLock();
  const fresh = drained.map((branch) => branch.getReader());
  return {
    entries,
    drained: await Promise.all(fresh.map((reader) => observe(reader.read()))),
  };
}

// How a promise had settled when this was called, or 'pending': one
// settled before the race starts wins it, and one that settles later loses
// to kPending, whose reaction is queued first.
const kPending = Symbol('pending');
const settledNow = (promise) =>
  Promise.race([promise, kPending]).then(
    (value) => (value === kPending ? 'pending' : 'resolved'),
    (error) => error.message
  );

// error() of the source: the re-entered code tees the second branch, which
// has no reader, and takes readers on both of its branches. Reports how
// their closed promises had settled then, and what the readers read.
async function settleErrorTee({ controller, branches }) {
  let entries = 0;
  let readers;
  let closedAtTee;
  withNameSetter(
    () => {
      entries++;
      readers = branches[1].tee().map((fork) => fork.getReader());
      closedAtTee = readers.map((reader) => settledNow(reader.closed));
    },
    () => controller.error(new Error('source error'))
  );
  return {
    entries,
    closedAtTee: await Promise.all(closedAtTee),
    forks: await Promise.all(readers.map((reader) => observe(reader.read()))),
  };
}

// close() of the source, whose reader's closed promise belongs to the
// origin request: the re-entered code releases the reader. Reports whether
// the reader's closed promise was replaced, and how a replacement settles.
async function settleCloseRelease({ controller, reader }) {
  let entries = 0;
  const original = reader.closed;
  withNameSetter(
    () => {
      entries++;
      reader.releaseLock();
    },
    () => controller.close()
  );
  const closed = reader.closed;
  if (closed === original) return { entries, closed: 'original' };
  return {
    entries,
    closed: await closed.then(
      () => 'resolved',
      (error) => error.constructor.name
    ),
  };
}

const kScenarios = {
  release: { origin: originRelease, settle: settleRelease },
  close: { origin: originTee, settle: (s) => settleTee(s, 'close') },
  error: { origin: originTee, settle: (s) => settleTee(s, 'error') },
  'partial-close': { origin: originPartialClose, settle: settlePartialClose },
  'error-tee': { origin: originTeeOneReader, settle: settleErrorTee },
  'close-release': { origin: originRelease, settle: settleCloseRelease },
};

// Serves /cross-request/origin and /cross-request/settle for the SELF
// binding (main.js).
export async function crossRequestResponse(url) {
  const scenario = kScenarios[url.searchParams.get('scenario')];
  const id = url.searchParams.get('id');
  if (url.pathname === '/cross-request/origin') {
    sessions.set(id, scenario.origin());
    return new Response('origin complete');
  }
  const session = sessions.get(id);
  sessions.delete(id);
  return Response.json(await scenario.settle(session));
}

async function run(env, scenario) {
  const query = new URLSearchParams({ scenario, id: String(nextSession++) });
  const origin = await env.SELF.fetch(
    `http://example.org/cross-request/origin?${query}`
  );
  strictEqual(await origin.text(), 'origin complete');
  const settle = await env.SELF.fetch(
    `http://example.org/cross-request/settle?${query}`
  );
  return settle.json();
}

// releaseLock() whose closed-promise rejection releases the reader again,
// a no-op, and starts a pipe: the pipe holds the stream's lock until it
// completes, and delivers the chunk.
export const releaseReentryKeepsReplacementPipe = {
  async test(_controller, env) {
    deepStrictEqual(await run(env, 'release'), {
      entries: 1,
      lockedDuringPipe: true,
      lockedAfterPipe: false,
      values: ['x'],
    });
  },
};

// close() of a teed source, re-entered to error() it: the close is
// complete, so the source has closed and the error() does nothing.
export const closeReentryFindsSourceClosed = {
  async test(_controller, env) {
    const done = { done: true };
    deepStrictEqual(await run(env, 'close'), {
      entries: 1,
      desiredSize: 0,
      nestedError: null,
      current: [done, done],
      fresh: [done, done],
    });
  },
};

// error() of a teed source, re-entered to close() it: the source has
// errored, so the close() throws TypeError.
export const errorReentryFindsSourceErrored = {
  async test(_controller, env) {
    const errored = { error: 'source error' };
    deepStrictEqual(await run(env, 'error'), {
      entries: 1,
      desiredSize: null,
      nestedError: 'TypeError',
      current: [errored, errored],
      fresh: [errored, errored],
    });
  },
};

// close() of a source whose branches have drained, except one that still
// holds a chunk, re-entered from the first drained branch's settlement to
// error() it: the drained branches have closed, and stay closed.
export const partialCloseReentryKeepsDrainedBranchesClosed = {
  async test(_controller, env) {
    const done = { done: true };
    deepStrictEqual(await run(env, 'partial-close'), {
      entries: 1,
      drained: [done, done],
    });
  },
};

// error() of a teed source, re-entered from the first branch's settlement
// to tee the second. DIVERGENCE (ledger #41): under TypeScript that branch
// has errored already, so both of its branches are errored from the start;
// C++ tees it while it is still readable, and its branches' readers find
// their closed promises pending. Their reads reject in both.
export const errorReentryTeesBranch = {
  async test(_controller, env) {
    const errored = { error: 'source error' };
    const closed = usingTsImpl ? 'source error' : 'pending';
    deepStrictEqual(await run(env, 'error-tee'), {
      entries: 1,
      closedAtTee: [closed, closed],
      forks: [errored, errored],
    });
  },
};

// close(), re-entered from the reader's closed-promise settlement to release
// the reader. DIVERGENCE (ledger #7): the stream has closed, so under
// TypeScript with spec_compliant_streams the released reader's closed
// promise is a new one, rejected with TypeError (spec); C++, and
// TypeScript without the flag, keep the original.
export const closeReentryReleasesReader = {
  async test(_controller, env) {
    deepStrictEqual(await run(env, 'close-release'), {
      entries: 1,
      closed: tsSpec ? 'TypeError' : 'original',
    });
  },
};
