// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Surface shape of ReadableStream and its default reader/controller.

import { deepStrictEqual, rejects, strictEqual, throws } from 'node:assert';
import { tsSpec } from 'which-impl';

export const readableGlobalsExist = {
  test() {
    strictEqual(typeof ReadableStream, 'function');
    strictEqual(typeof ReadableStreamDefaultReader, 'function');
    strictEqual(typeof ReadableStreamDefaultController, 'function');
    strictEqual(typeof ReadableStream.from, 'function');
  },
};

// The controller is not user-constructable (parity).
export const controllerNotConstructable = {
  test() {
    throws(() => new ReadableStreamDefaultController(), TypeError);
  },
};

// getReader() with a bad mode throws TypeError; the stream stays
// unlocked and usable (migrated from streams-test.js).
export const getReaderBadModeThrows = {
  test() {
    const rs = new ReadableStream();
    throws(() => rs.getReader({ mode: 'bad' }), TypeError);
    strictEqual(rs.locked, false);
    rs.getReader();
    strictEqual(rs.locked, true);
  },
};

// A default (value) stream does not support BYOB readers.
export const defaultStreamNoByobReader = {
  test() {
    const rs = new ReadableStream();
    throws(() => rs.getReader({ mode: 'byob' }), TypeError);
    strictEqual(rs.locked, false);
  },
};

// getReader()'s options convert as a WebIDL dictionary (parity): null
// means no options, a function's members are read, and every other
// primitive throws TypeError, with jsg's text except under TypeScript with
// spec_compliant_streams.
export const getReaderOptionsShapes = {
  test() {
    let modeReads = 0;
    const options = Object.defineProperty(function options() {}, 'mode', {
      get() {
        modeReads++;
        return undefined;
      },
    });
    for (const opts of [null, options]) {
      const rs = new ReadableStream();
      rs.getReader(opts);
      strictEqual(rs.locked, true);
    }
    strictEqual(modeReads, 1);
    for (const opts of [5, 'x', true, 1n, Symbol('s')]) {
      throws(() => new ReadableStream().getReader(opts), {
        name: 'TypeError',
        message: tsSpec
          ? 'Reader options must be an object'
          : "Failed to execute 'getReader' on 'ReadableStream': parameter 1 " +
            "is not of type 'GetReaderOptions'.",
      });
    }
  },
};

// locked flips with getReader()/releaseLock(), and a locked stream
// rejects a second getReader() and tee() (migrated from streams-test.js
// and streams-js-test.js readableStreamReleaseLock).
export const lockedLifecycle = {
  test() {
    const rs = new ReadableStream();
    strictEqual(rs.locked, false);
    const reader = rs.getReader();
    strictEqual(rs.locked, true);
    throws(() => rs.getReader(), TypeError);
    throws(() => rs.tee(), TypeError);
    reader.releaseLock();
    strictEqual(rs.locked, false);
    rs.getReader();
  },
};

// JSG marks every runtime class's prototype with this symbol, so that tools
// such as Miniflare can recognize runtime classes. The TypeScript classes
// carry the same mark (parity).
export const runtimeClassMark = {
  test() {
    const kInternalClass = Symbol.for('cloudflare:internal-class');
    for (const cls of [
      ReadableStream,
      ReadableStreamDefaultReader,
      ReadableStreamBYOBReader,
      ReadableStreamDefaultController,
      ReadableByteStreamController,
      ReadableStreamBYOBRequest,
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

// The messages of cancel(), tee() and values() on a locked stream (ledger
// #45).
export const lockedStreamMessages = {
  async test() {
    const cpp = 'This ReadableStream is currently locked to a reader.';
    for (const rs of [
      new ReadableStream(),
      new IdentityTransformStream().readable,
    ]) {
      rs.getReader();
      await rejects(rs.cancel(), {
        name: 'TypeError',
        message: tsSpec ? 'Cannot cancel a stream that is locked' : cpp,
      });
      throws(() => rs.tee(), {
        name: 'TypeError',
        message: tsSpec
          ? 'Cannot tee a stream that is locked'
          : 'This ReadableStream is currently locked to a reader,',
      });
      throws(() => rs.values(), {
        name: 'TypeError',
        message: tsSpec
          ? 'Cannot get an iterator for a stream that is locked'
          : cpp,
      });
    }
  },
};

// Where the stream classes are on the global, and with which attributes
// (ledger #46).
export const streamClassesOnGlobal = {
  test() {
    const own =
      Cloudflare.compatibilityFlags['spec_compliant_property_attributes'] ===
      true;
    const prototype = Object.getPrototypeOf(globalThis);
    for (const name of [
      'ReadableStream',
      'ReadableStreamDefaultController',
      'WritableStream',
      'TransformStream',
      'IdentityTransformStream',
      'CompressionStream',
      'TextDecoderStream',
    ]) {
      const descriptor = (enumerable) => ({
        value: globalThis[name],
        writable: true,
        enumerable,
        configurable: true,
      });
      deepStrictEqual(
        Object.getOwnPropertyDescriptor(globalThis, name),
        tsSpec || own ? descriptor(false) : undefined,
        name
      );
      deepStrictEqual(
        Object.getOwnPropertyDescriptor(prototype, name),
        tsSpec ? undefined : descriptor(true),
        name
      );
    }
  },
};
