// Copyright (c) 2023 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0
import { ok, rejects, strictEqual, throws } from 'node:assert';

import crypto, {
  generatePrime,
  generatePrimeSync,
  checkPrime,
  checkPrimeSync,
  randomUUIDv7,
  timingSafeEqual,
} from 'node:crypto';

import { Buffer } from 'node:buffer';
import { promisify } from 'node:util';

export const test = {
  async test(ctrl, env, ctx) {
    [1, 'hello', {}, []].forEach((i) => {
      throws(() => checkPrimeSync(i), {
        code: 'ERR_INVALID_ARG_TYPE',
      });
    });

    // prettier-ignore
    for (const checks of [-(2 ** 31), -1, 2 ** 31, 2 ** 32 - 1, 2 ** 32, 2 ** 50]) {
      throws(() => checkPrimeSync(2n, { checks }), {
        code: 'ERR_OUT_OF_RANGE',
        message: /<= 2147483647/
      });
    }

    ok(
      !checkPrimeSync(Buffer.from([0x1]), {
        fast: true,
        trialDivision: true,
        checks: 10,
      })
    );

    ok(!checkPrimeSync(Buffer.from([0x1])));
    ok(checkPrimeSync(Buffer.from([0x2])));
    ok(checkPrimeSync(Buffer.from([0x3])));
    ok(!checkPrimeSync(Buffer.from([0x4])));

    ////////////////

    ['hello', false, 123].forEach((i) => {
      throws(() => generatePrimeSync(80, i), {
        code: 'ERR_INVALID_ARG_TYPE',
      });
    });

    for (const checks of ['hello', {}, []]) {
      throws(() => checkPrimeSync(2n, { checks }), {
        code: 'ERR_INVALID_ARG_TYPE',
        message: /checks/,
      });
    }

    // //////////////////

    ['hello', false, {}, []].forEach((i) => {
      throws(() => generatePrime(i), {
        code: 'ERR_INVALID_ARG_TYPE',
      });
      throws(() => generatePrimeSync(i), {
        code: 'ERR_INVALID_ARG_TYPE',
      });
    });

    ['hello', false, 123].forEach((i) => {
      throws(() => generatePrime(80, i, {}), {
        code: 'ERR_INVALID_ARG_TYPE',
      });
      throws(() => generatePrimeSync(80, i), {
        code: 'ERR_INVALID_ARG_TYPE',
      });
    });

    ['hello', false, 123].forEach((i) => {
      throws(() => generatePrime(80, {}), {
        code: 'ERR_INVALID_ARG_TYPE',
      });
    });

    [-1, 0, 2 ** 31, 2 ** 31 + 1, 2 ** 32 - 1, 2 ** 32].forEach((size) => {
      throws(() => generatePrime(-1), {
        code: 'ERR_OUT_OF_RANGE',
        message: />= 1 && <= 2147483647/,
      });
      throws(() => generatePrimeSync(size), {
        code: 'ERR_OUT_OF_RANGE',
        message: />= 1 && <= 2147483647/,
      });
    });

    // TODO: Fix and enable asynchronous tests
    ['test', -1, {}, []].forEach((i) => {
      throws(() => generatePrime(8, { safe: i }, () => {}), {
        code: 'ERR_INVALID_ARG_TYPE',
      });
      throws(() => generatePrime(8, { rem: i }, () => {}), {
        code: 'ERR_INVALID_ARG_TYPE',
      });
      throws(() => generatePrime(8, { add: i }, () => {}), {
        code: 'ERR_INVALID_ARG_TYPE',
      });
      throws(() => generatePrimeSync(8, { safe: i }), {
        code: 'ERR_INVALID_ARG_TYPE',
      });
      throws(() => generatePrimeSync(8, { rem: i }), {
        code: 'ERR_INVALID_ARG_TYPE',
      });
      throws(() => generatePrimeSync(8, { add: i }), {
        code: 'ERR_INVALID_ARG_TYPE',
      });
    });

    {
      // Negative BigInts should not be converted to 0 silently.
      throws(() => generatePrime(20, { add: -1n }, () => {}), {
        code: 'ERR_OUT_OF_RANGE',
      });

      throws(() => generatePrime(20, { rem: -1n }, () => {}), {
        code: 'ERR_OUT_OF_RANGE',
      });
      throws(() => checkPrime(-1n, () => {}), {
        code: 'ERR_OUT_OF_RANGE',
      });
    }

    {
      const p = Promise.withResolvers();
      generatePrime(80, (err, prime) => {
        ok(checkPrimeSync(prime));
        checkPrime(prime, (err, result) => {
          ok(result);
          p.resolve();
        });
      });
      await p.promise;
    }

    ok(checkPrimeSync(generatePrimeSync(80)));

    {
      const p = Promise.withResolvers();
      generatePrime(80, {}, (err, prime) => {
        if (err) return p.reject(err);
        ok(checkPrimeSync(prime));
        p.resolve();
      });
      await p.promise;
    }

    ok(checkPrimeSync(generatePrimeSync(80, {})));

    {
      const p = Promise.withResolvers();
      generatePrime(32, { safe: true }, (err, prime) => {
        if (err) return p.reject(err);
        ok(checkPrimeSync(prime));
        const buf = Buffer.from(prime);
        const val = buf.readUInt32BE();
        const check = (val - 1) / 2;
        buf.writeUInt32BE(check);
        ok(checkPrimeSync(buf));
        p.resolve();
      });
      await p.promise;
    }

    {
      const prime = generatePrimeSync(32, { safe: true });
      ok(checkPrimeSync(prime));
      const buf = Buffer.from(prime);
      const val = buf.readUInt32BE();
      const check = (val - 1) / 2;
      buf.writeUInt32BE(check);
      ok(checkPrimeSync(buf));
    }

    const add = 12;
    const rem = 11;
    const add_buf = Buffer.from([add]);
    const rem_buf = Buffer.from([rem]);

    {
      const p = Promise.withResolvers();
      generatePrime(32, { add: add_buf, rem: rem_buf }, (err, prime) => {
        if (err) return p.reject(err);
        ok(checkPrimeSync(prime));
        const buf = Buffer.from(prime);
        const val = buf.readUInt32BE();
        strictEqual(val % add, rem);
        p.resolve();
      });
      await p.promise;
    }

    {
      const prime = generatePrimeSync(32, { add: add_buf, rem: rem_buf });
      ok(checkPrimeSync(prime));
      const buf = Buffer.from(prime);
      const val = buf.readUInt32BE();
      strictEqual(val % add, rem);
    }

    {
      const prime = generatePrimeSync(32, {
        add: BigInt(add),
        rem: BigInt(rem),
      });
      ok(checkPrimeSync(prime));
      const buf = Buffer.from(prime);
      const val = buf.readUInt32BE();
      strictEqual(val % add, rem);
    }

    {
      const p = Promise.withResolvers();
      generatePrime(
        128,
        {
          bigint: true,
          add: 5n,
        },
        (err, prime) => {
          // Fails because the add option is not a supported value
          if (err) return p.reject(err);
        }
      );
      await rejects(p.promise);
    }
    {
      const p = Promise.withResolvers();
      generatePrime(
        128,
        {
          bigint: true,
          safe: true,
          add: 5n,
        },
        (err, prime) => {
          // Fails because the add option is not a supported value
          if (err) return p.reject(err);
        }
      );
      await rejects(p.promise);
    }

    // This is impossible because it implies (prime % 2**64) == 1 and
    // prime < 2**64, meaning prime = 1, but 1 is not prime.
    for (const add of [2n ** 64n, 2n ** 65n]) {
      throws(
        () => {
          generatePrimeSync(64, { add });
        },
        {
          name: 'RangeError',
        }
      );
    }

    // Any parameters with rem >= add lead to an impossible condition.
    for (const rem of [7n, 8n, 3000n]) {
      throws(
        () => {
          generatePrimeSync(64, { add: 7n, rem });
        },
        {
          name: 'RangeError',
        }
      );
    }

    // This is possible, but not allowed. It implies prime == 7, which means that
    // we did not actually generate a random prime.
    throws(
      () => {
        generatePrimeSync(3, { add: 8n, rem: 7n });
      },
      {
        name: 'RangeError',
      }
    );

    // We only allow specific values of add and rem
    throws(
      () =>
        generatePrimeSync(8, {
          add: 7n,
          rem: 1n,
        }),
      {
        name: 'RangeError',
      }
    );
    throws(
      () =>
        generatePrimeSync(8, {
          add: 12n,
          rem: 10n,
        }),
      {
        name: 'RangeError',
      }
    );
    throws(
      () =>
        generatePrimeSync(8, {
          add: 12n,
        }),
      {
        name: 'RangeError',
      }
    );

    [1, 'hello', {}, []].forEach((i) => {
      throws(() => checkPrime(i), {
        code: 'ERR_INVALID_ARG_TYPE',
      });
    });

    for (const checks of ['hello', {}, []]) {
      throws(() => checkPrime(2n, { checks }, () => {}), {
        code: 'ERR_INVALID_ARG_TYPE',
        message: /checks/,
      });
      throws(() => checkPrimeSync(2n, { checks }), {
        code: 'ERR_INVALID_ARG_TYPE',
        message: /checks/,
      });
    }

    // prettier-ignore
    for (const checks of [-(2 ** 31), -1, 2 ** 31, 2 ** 32 - 1, 2 ** 32, 2 ** 50]) {
      throws(() => checkPrime(2n, { checks }, () => {}), {
        code: 'ERR_OUT_OF_RANGE',
        message: /<= 2147483647/
      });
      throws(() => checkPrimeSync(2n, { checks }), {
        code: 'ERR_OUT_OF_RANGE',
        message: /<= 2147483647/
      });
    }

    ok(
      !checkPrimeSync(Buffer.from([0x1]), {
        fast: true,
        trialDivision: true,
        checks: 10,
      })
    );

    throws(
      () => {
        generatePrimeSync(32, { bigint: '' });
      },
      { code: 'ERR_INVALID_ARG_TYPE' }
    );

    throws(
      () => {
        generatePrime(32, { bigint: '' }, () => {});
      },
      { code: 'ERR_INVALID_ARG_TYPE' }
    );

    {
      const prime = generatePrimeSync(3, { bigint: true });
      strictEqual(typeof prime, 'bigint');
      strictEqual(prime, 7n);
      ok(checkPrimeSync(prime));
      const p = Promise.withResolvers();
      checkPrime(prime, (err, result) => {
        if (err) return p.reject(err);
        p.resolve(result);
      });
      await p.promise;
    }

    {
      const p = Promise.withResolvers();
      generatePrime(3, { bigint: true }, (err, prime) => {
        if (err) return p.reject(err);
        strictEqual(typeof prime, 'bigint');
        strictEqual(prime, 7n);
        ok(checkPrimeSync(prime));
        checkPrime(prime, (err, result) => {
          if (err) return p.reject(err);
          p.resolve(result);
        });
      });
      await p.promise;
    }
  },
};

export const timingSafeEqualTest = {
  test() {
    timingSafeEqual(new Uint8Array(1), new Uint8Array(1));
  },
};

export const randomIntTest = {
  async test() {
    const { randomInt } = await import('node:crypto');

    // min === max should throw, not infinite-loop
    throws(() => randomInt(5, 5), { code: 'ERR_OUT_OF_RANGE' });

    // min > max should throw
    throws(() => randomInt(10, 5), { code: 'ERR_OUT_OF_RANGE' });

    // Valid range returns value in [min, max)
    const val = randomInt(0, 10);
    ok(val >= 0 && val < 10);

    // Single-arg form: randomInt(max) means [0, max)
    strictEqual(randomInt(1), 0);
  },
};

export const randomFillSyncTest = {
  async test() {
    const { randomFillSync } = await import('node:crypto');

    // With offset but no size, should fill only buf.length - offset bytes
    const buf = Buffer.alloc(10, 0);
    randomFillSync(buf, 4);

    // First 4 bytes must be untouched (all zero)
    for (let i = 0; i < 4; i++) {
      strictEqual(buf[i], 0, `byte ${i} should be untouched`);
    }
  },
};

// Regression: randomFillSync with DataView was silently filling zero bytes
// because DataView has no .length property (only .byteLength).
export const randomFillSyncDataView = {
  async test() {
    const { randomFillSync } = await import('node:crypto');

    // DataView without explicit offset/size — should fill all 8 bytes.
    const ab = new ArrayBuffer(16);
    const dv = new DataView(ab, 4, 8);
    randomFillSync(dv);

    // Verify the DataView region was actually filled (not left as zeros).
    // With 8 random bytes, P(all zero) = 2^-64 — negligible false-positive.
    const filled = new Uint8Array(ab, 4, 8);
    let allZero = true;
    for (let i = 0; i < filled.length; i++) {
      if (filled[i] !== 0) {
        allZero = false;
        break;
      }
    }
    if (allZero)
      throw new Error('DataView region was not filled with random data');

    // Verify bytes outside the DataView window were NOT touched.
    const before = new Uint8Array(ab, 0, 4);
    const after = new Uint8Array(ab, 12, 4);
    for (let i = 0; i < 4; i++) {
      strictEqual(
        before[i],
        0,
        `byte before DataView at ${i} should be untouched`
      );
      strictEqual(
        after[i],
        0,
        `byte after DataView at ${i} should be untouched`
      );
    }

    // DataView with explicit offset and size args.
    const ab2 = new ArrayBuffer(16);
    const dv2 = new DataView(ab2);
    randomFillSync(dv2, 2, 4);
    const slice = new Uint8Array(ab2, 2, 4);
    allZero = true;
    for (let i = 0; i < slice.length; i++) {
      if (slice[i] !== 0) {
        allZero = false;
        break;
      }
    }
    if (allZero) throw new Error('DataView with offset/size was not filled');

    // Bytes outside the fill region should be untouched.
    strictEqual(
      new Uint8Array(ab2, 0, 2).every((b) => b === 0),
      true,
      'bytes before fill region should be zero'
    );
    strictEqual(
      new Uint8Array(ab2, 6, 10).every((b) => b === 0),
      true,
      'bytes after fill region should be zero'
    );
  },
};

// Ref: https://github.com/cloudflare/workerd/issues/2716
export const getRandomValuesIllegalInvocation = {
  async test() {
    const crypto = await import('node:crypto');
    {
      // The following assertion doesn't fail as of Node.js v20.17.0
      const getRandomValues = crypto.getRandomValues;
      strictEqual(getRandomValues(new Uint8Array(6)).length, 6);
    }
    throws(
      () => {
        // This ensures that we are replicating Node.js behavior as of v20.17.0
        const getRandomValues = crypto.webcrypto.getRandomValues;
        strictEqual(getRandomValues(new Uint8Array(6)).length, 6);
      },
      {
        name: 'TypeError',
        message: /Illegal invocation/,
      }
    );
    strictEqual(crypto.getRandomValues(new Uint8Array(6)).length, 6);
  },
};

export const generate_prime_size_cap = {
  test() {
    throws(() => generatePrimeSync(8193), { name: 'RangeError' });
    ok(generatePrimeSync(512).byteLength > 0);
  },
};

function toSharedArrayBuffer(bytes) {
  const sab = new SharedArrayBuffer(bytes.length);
  new Uint8Array(sab).set(bytes);
  return sab;
}

export const primeSharedArrayBuffer = {
  test() {
    // A SharedArrayBuffer is accepted wherever an ArrayBuffer is: the
    // checkPrime candidate and the generatePrime add and rem options.
    ok(checkPrimeSync(toSharedArrayBuffer(Buffer.from([0x0b]))));
    ok(!checkPrimeSync(toSharedArrayBuffer(Buffer.from([0x0c]))));

    const prime = generatePrimeSync(32, {
      add: toSharedArrayBuffer(Buffer.from([12])),
      rem: toSharedArrayBuffer(Buffer.from([11])),
      bigint: true,
    });
    strictEqual(prime % 12n, 11n);
    ok(checkPrimeSync(prime));
  },
};

// Node checks only the range of size and offset, then truncates them.
export const randomFractionalLengths = {
  async test() {
    const { randomBytes, randomFill, randomFillSync } =
      await import('node:crypto');

    strictEqual(randomBytes(1.5).length, 1);
    strictEqual(randomBytes(0.5).length, 0);
    const { promise, resolve, reject } = Promise.withResolvers();
    randomBytes(1.5, (err, buf) => (err ? reject(err) : resolve(buf)));
    strictEqual((await promise).length, 1);

    // Returns the indexes that were filled at least once in 64 runs, so a
    // random zero byte doesn't hide a filled byte.
    async function filled(fill) {
      const seen = new Set();
      for (let i = 0; i < 64; i++) {
        const buf = new Uint8Array(4);
        await fill(buf);
        buf.forEach((b, j) => b !== 0 && seen.add(j));
      }
      return [...seen].sort().join();
    }
    const fillAsync = promisify(randomFill);

    strictEqual(await filled((b) => randomFillSync(b, 1.5)), '1,2,3');
    strictEqual(await filled((b) => randomFillSync(b, 1, 1.5)), '1');
    strictEqual(await filled((b) => randomFillSync(b, 1.5, 2.9)), '1,2');
    strictEqual(await filled((b) => randomFillSync(b, 0.5, 3.6)), '0,1,2');
    // Node takes the size from the untruncated offset in this form.
    strictEqual(await filled((b) => fillAsync(b, 1.5)), '1,2');
    strictEqual(await filled((b) => fillAsync(b, 0.5)), '0,1,2');
    strictEqual(await filled((b) => fillAsync(b, 1.5, 2.9)), '1,2');
    strictEqual(await filled((b) => fillAsync(b, 1, undefined)), '1,2,3');

    // Out-of-range values still throw.
    for (const size of [NaN, -0.5, Infinity]) {
      throws(() => randomBytes(size), { code: 'ERR_OUT_OF_RANGE' });
    }
    for (const fill of [
      (b) => randomFillSync(b, 1, 3.5),
      (b) => randomFillSync(b, 4, 0.5),
      (b) => randomFill(b, 4.5, () => {}),
    ]) {
      throws(() => fill(new Uint8Array(4)), { code: 'ERR_OUT_OF_RANGE' });
    }
  },
};

// Ported from Node's test/parallel/test-crypto-randomuuidv7.js.
export const randomUUIDv7Test = {
  test() {
    const re =
      /^[0-9a-f]{8}-[0-9a-f]{4}-7[0-9a-f]{3}-[89ab][0-9a-f]{3}-[0-9a-f]{12}$/;
    const timestampOf = (uuid) =>
      parseInt(uuid.replace(/-/g, '').slice(0, 12), 16);

    strictEqual(crypto.randomUUIDv7, randomUUIDv7);

    const uuid = randomUUIDv7();
    strictEqual(typeof uuid, 'string');
    strictEqual(uuid.length, 36);
    ok(re.test(uuid), uuid);
    strictEqual(Buffer.from(uuid.slice(14, 16), 'hex')[0] & 0xf0, 0x70);
    strictEqual(Buffer.from(uuid.slice(19, 21), 'hex')[0] & 0xc0, 0x80);

    const seen = new Set();
    for (let i = 0; i < 1000; i++) {
      const next = randomUUIDv7();
      ok(re.test(next), next);
      ok(!seen.has(next), `Duplicate UUID generated: ${next}`);
      seen.add(next);
    }

    const before = Date.now();
    const timestamp = timestampOf(randomUUIDv7());
    const after = Date.now();
    ok(timestamp >= before, `${timestamp} < ${before}`);
    ok(timestamp <= after, `${timestamp} > ${after}`);

    let prev = timestampOf(randomUUIDv7());
    for (let i = 0; i < 100; i++) {
      const curr = timestampOf(randomUUIDv7());
      ok(curr >= prev, `Timestamp went backwards: ${curr} < ${prev}`);
      prev = curr;
    }

    ok(re.test(randomUUIDv7({ disableEntropyCache: true })));
    ok(re.test(randomUUIDv7({ disableEntropyCache: false })));
    ok(re.test(randomUUIDv7({})));

    for (const options of [1, 'hello', null]) {
      throws(() => randomUUIDv7(options), { code: 'ERR_INVALID_ARG_TYPE' });
    }
    throws(() => randomUUIDv7({ disableEntropyCache: '' }), {
      code: 'ERR_INVALID_ARG_TYPE',
    });
  },
};
