// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// The streams_no_default_auto_allocate_chunk_size flag cells. With the
// flag, pull() for a default read sees byobRequest null unless
// autoAllocateChunkSize is set, and C++ serves the read through a 16 KiB
// buffer. The TypeScript implementation consults the flag without
// spec_compliant_streams, for both, as C++ does; with it, such a read never
// has a byobRequest (see controller.js byobRequestOnDefaultRead). Migrated from streams-no-auto-allocate-test.js.

import { strictEqual, ok, deepStrictEqual } from 'node:assert';

export const byobRequestIsNullWithoutAutoAllocate = {
  async test() {
    // When autoAllocateChunkSize is NOT set, byobRequest should be null
    // for non-BYOB reads (spec-compliant behavior)
    let byobRequestWasNull = false;
    let pullCalled = false;

    const rs = new ReadableStream({
      type: 'bytes',
      pull(controller) {
        pullCalled = true;
        byobRequestWasNull = controller.byobRequest === null;
        // Must use enqueue() since byobRequest is null
        controller.enqueue(new Uint8Array([1, 2, 3, 4]));
        controller.close();
      },
    });

    const reader = rs.getReader();
    const result = await reader.read();

    ok(pullCalled, 'pull should have been called');
    ok(
      byobRequestWasNull,
      'byobRequest should be null when autoAllocateChunkSize is not set'
    );
    strictEqual(result.done, false);
    deepStrictEqual([...result.value], [1, 2, 3, 4]);
  },
};

export const byobRequestAvailableWithAutoAllocate = {
  async test() {
    // When autoAllocateChunkSize IS set, byobRequest should be available
    let byobRequestWasAvailable = false;
    let pullCalled = false;

    const rs = new ReadableStream({
      type: 'bytes',
      autoAllocateChunkSize: 1024,
      pull(controller) {
        pullCalled = true;
        byobRequestWasAvailable = controller.byobRequest !== null;
        if (controller.byobRequest) {
          // Use the BYOB request
          const view = controller.byobRequest.view;
          new Uint8Array(view.buffer, view.byteOffset, 4).set([5, 6, 7, 8]);
          controller.byobRequest.respond(4);
        } else {
          controller.enqueue(new Uint8Array([5, 6, 7, 8]));
        }
        controller.close();
      },
    });

    const reader = rs.getReader();
    const result = await reader.read();

    ok(pullCalled, 'pull should have been called');
    ok(
      byobRequestWasAvailable,
      'byobRequest should be available when autoAllocateChunkSize is set'
    );
    strictEqual(result.done, false);
    deepStrictEqual([...result.value], [5, 6, 7, 8]);
  },
};

// A default read copies the queued bytes, merged, into a 16 KiB buffer.
export const defaultReadFillsSixteenKiBBuffer = {
  async test() {
    const rs = new ReadableStream({
      type: 'bytes',
      start(controller) {
        controller.enqueue(new Uint8Array([1, 2]));
        controller.enqueue(new Uint8Array([3]));
      },
    });
    const { value } = await rs.getReader().read();
    deepStrictEqual([...value], [1, 2, 3]);
    strictEqual(value.byteOffset, 0);
    strictEqual(value.buffer.byteLength, 16384);
  },
};

export const byobReadStillWorks = {
  async test() {
    // BYOB reads should still work regardless of autoAllocateChunkSize
    let byobRequestWasAvailable = false;

    const rs = new ReadableStream({
      type: 'bytes',
      // No autoAllocateChunkSize set
      pull(controller) {
        byobRequestWasAvailable = controller.byobRequest !== null;
        if (controller.byobRequest) {
          const view = controller.byobRequest.view;
          new Uint8Array(view.buffer, view.byteOffset, 4).set([9, 10, 11, 12]);
          controller.byobRequest.respond(4);
        }
        controller.close();
      },
    });

    // Use BYOB reader
    const reader = rs.getReader({ mode: 'byob' });
    const buffer = new Uint8Array(16);
    const result = await reader.read(buffer);

    ok(
      byobRequestWasAvailable,
      'byobRequest should be available for BYOB reads'
    );
    strictEqual(result.done, false);
    deepStrictEqual([...result.value], [9, 10, 11, 12]);
  },
};

export const multipleReadsWithEnqueue = {
  async test() {
    // Test that multiple reads work correctly with enqueue()
    let pullCount = 0;

    const rs = new ReadableStream({
      type: 'bytes',
      pull(controller) {
        pullCount++;
        if (pullCount <= 3) {
          controller.enqueue(new Uint8Array([pullCount]));
        } else {
          controller.close();
        }
      },
    });

    const reader = rs.getReader();
    const chunks = [];

    while (true) {
      const { value, done } = await reader.read();
      if (done) break;
      chunks.push([...value]);
    }

    strictEqual(chunks.length, 3);
    deepStrictEqual(chunks[0], [1]);
    deepStrictEqual(chunks[1], [2]);
    deepStrictEqual(chunks[2], [3]);
  },
};

export const pipeToWorksWithoutAutoAllocate = {
  async test() {
    // Test that pipeTo works correctly without autoAllocateChunkSize
    const allBytes = [];

    const rs = new ReadableStream({
      type: 'bytes',
      start(controller) {
        controller.enqueue(new Uint8Array([1, 2]));
        controller.enqueue(new Uint8Array([3, 4]));
        controller.close();
      },
    });

    const ws = new WritableStream({
      write(chunk) {
        allBytes.push(...chunk);
      },
    });

    await rs.pipeTo(ws);

    // Verify all bytes were received (chunks may be combined)
    deepStrictEqual(allBytes, [1, 2, 3, 4]);
  },
};

// Tee branches: the flag leaves a default read without a byobRequest there
// too, and a read(view) with one.
export const branchReadsWithoutAutoAllocate = {
  async test() {
    const seen = [];
    const [a, b] = new ReadableStream({
      type: 'bytes',
      pull(controller) {
        seen.push(controller.byobRequest?.view.byteLength ?? null);
        controller.enqueue(new Uint8Array([1, 2]));
      },
    }).tee();
    const readerB = b.getReader();
    deepStrictEqual([...(await a.getReader().read()).value], [1, 2]);
    deepStrictEqual([...(await readerB.read()).value], [1, 2]);
    readerB.releaseLock();
    const byob = b.getReader({ mode: 'byob' });
    deepStrictEqual([...(await byob.read(new Uint8Array(3))).value], [1, 2]);
    deepStrictEqual(seen, [null, 3]);
  },
};
