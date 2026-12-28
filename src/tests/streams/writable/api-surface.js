// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// WritableStream API surface: globals, direct-construction guards, and the
// bare constructor. WPT writable-streams/properties.any.js and
// general.any.js pass on both implementations and own the full IDL shape;
// this module carries the workerd-side checks migrated from
// streams-js-test.js.

import { deepStrictEqual, ok, rejects, throws } from 'node:assert';
import { tsSpec } from 'which-impl';

// The three writable classes are installed as globals.
export const writableGlobalsExist = {
  test() {
    ok(WritableStream !== undefined);
    ok(WritableStreamDefaultWriter !== undefined);
    ok(WritableStreamDefaultController !== undefined);
  },
};

// The controller is minted only by the stream machinery.
export const controllerNotConstructable = {
  test() {
    throws(() => new WritableStreamDefaultController(), TypeError);
  },
};

// The no-argument constructor works.
export const newWritableStream = {
  test() {
    new WritableStream();
  },
};

// JSG marks every runtime class's prototype with this symbol, so that tools
// such as Miniflare can recognize runtime classes. The TypeScript classes
// carry the same mark (parity).
export const runtimeClassMark = {
  test() {
    const kInternalClass = Symbol.for('cloudflare:internal-class');
    for (const cls of [
      WritableStream,
      WritableStreamDefaultWriter,
      WritableStreamDefaultController,
    ]) {
      deepStrictEqual(
        Object.getOwnPropertyDescriptor(cls.prototype, kInternalClass),
        {
          value: kInternalClass,
          writable: false,
          enumerable: false,
          configurable: false,
        },
        cls.name
      );
    }
  },
};

// The messages of abort() and close() on a locked stream (ledger #28).
export const lockedStreamMessages = {
  async test() {
    const cpp = 'This WritableStream is currently locked to a writer.';
    for (const writable of [
      new WritableStream(),
      new IdentityTransformStream().writable,
    ]) {
      writable.getWriter();
      await rejects(writable.abort(), {
        name: 'TypeError',
        message: tsSpec ? 'Cannot abort a stream that is locked' : cpp,
      });
      await rejects(writable.close(), {
        name: 'TypeError',
        message: tsSpec ? 'Cannot close a stream that is locked' : cpp,
      });
    }
  },
};
