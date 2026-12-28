// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Details of how an identity stream ends and of what a read takes: a reason
// that throws as C++ converts it (ledger #31), the write an abort catches
// after a read has taken its chunk (#32), and writes longer than C++'s
// 4096-byte read (#33).

import { ok, rejects, strictEqual } from 'node:assert';
import { tsSpec, usingTsImpl } from 'which-impl';

// C++ reads `retryable` as it converts an Error to a KJ exception.
function throwingReason() {
  return Object.defineProperty(new Error('reason'), 'retryable', {
    get() {
      throw new Error('getter');
    },
  });
}

export const throwingReasonLeavesStreamOpen = {
  async test() {
    for (const end of ['cancel', 'abort']) {
      for (const make of [
        () => new IdentityTransformStream(),
        () => new CompressionStream('gzip'),
      ]) {
        const { readable, writable } = make();
        const ended =
          end === 'cancel'
            ? readable.cancel(throwingReason())
            : writable.abort(throwingReason());
        if (tsSpec) {
          strictEqual(await ended, undefined);
          continue;
        }
        await rejects(ended, { message: 'getter' });
        // Both sides still work.
        const writer = writable.getWriter();
        const read = readable.getReader().read();
        const write = writer.write(new Uint8Array([1, 2]));
        const close = writer.close();
        const { value, done } = await read;
        strictEqual(done, false);
        ok(value.byteLength > 0);
        await write;
        void close.catch(() => {});
      }
    }
  },
};

// C++'s conversion of a reason reads `retryable` twice, and it converts each
// reason once.
export const reasonConvertedOnce = {
  async test() {
    for (const end of ['cancel', 'abort']) {
      for (const make of [
        () => new IdentityTransformStream(),
        () => new CompressionStream('gzip'),
      ]) {
        const { readable, writable } = make();
        let reads = 0;
        const reason = Object.defineProperty(new Error('reason'), 'retryable', {
          get() {
            reads++;
            return false;
          },
        });
        if (end === 'cancel') await readable.cancel(reason);
        else await writable.abort(reason);
        strictEqual(reads, tsSpec ? 0 : 2);
      }
    }
  },
};

export const abortAfterReadRejectsWrite = {
  async test() {
    const { readable, writable } = new IdentityTransformStream();
    const writer = writable.getWriter();
    const reader = readable.getReader();
    await scheduler.wait(0);
    const write = writer.write(new Uint8Array(3));
    const read = reader.read();
    const abort = writer.abort(new Error('boom'));
    strictEqual((await read).value.byteLength, 3);
    if (tsSpec) await write;
    else await rejects(write, { message: 'boom' });
    await abort;
  },
};

export const largeWriteReadWhole = {
  async test() {
    const { readable, writable } = new IdentityTransformStream();
    const write = writable.getWriter().write(new Uint8Array(10000));
    const reader = readable.getReader();
    const sizes = [];
    for (let total = 0; total < 10000; total += sizes.at(-1)) {
      sizes.push((await reader.read()).value.byteLength);
    }
    strictEqual(sizes.join(), usingTsImpl ? '10000' : '4096,4096,1808');
    await write;
  },
};

export const fixedLengthOverflowDeliversNothing = {
  async test() {
    const { readable, writable } = new FixedLengthStream(5000);
    const overflow = {
      name: tsSpec ? 'RangeError' : 'TypeError',
      message: 'Attempt to write too many bytes through a FixedLengthStream.',
    };
    const write = writable.getWriter().write(new Uint8Array(6000));
    write.catch(() => {});
    const reader = readable.getReader();
    if (!usingTsImpl) {
      strictEqual((await reader.read()).value.byteLength, 4096);
    }
    await rejects(reader.read(), overflow);
    // The write that overflows is reported by the stream's error alone in
    // C++.
    if (tsSpec) await rejects(write, overflow);
    else await write;
  },
};
