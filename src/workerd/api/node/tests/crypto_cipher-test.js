// Copyright (c) 2017-2023 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

import {
  createCipheriv,
  createDecipheriv,
  randomBytes,
  createSecretKey,
  publicDecrypt,
  publicEncrypt,
  privateDecrypt,
  privateEncrypt,
  createPublicKey,
  createPrivateKey,
  getCiphers,
  getCipherInfo,
  createCipher,
  createDecipher,
  Cipher,
  Decipher,
  Cipheriv,
  Decipheriv,
  constants,
} from 'node:crypto';

import { strictEqual, deepStrictEqual, throws, ok } from 'node:assert';

const tests = [
  { name: 'aes-128-cbc', size: 16, iv: 16 },
  { name: 'aes-192-cbc', size: 24, iv: 16 },
  { name: 'aes-256-cbc', size: 32, iv: 16 },
  { name: 'aes-128-ctr', size: 16, iv: 16 },
  { name: 'aes-192-ctr', size: 24, iv: 16 },
  { name: 'aes-256-ctr', size: 32, iv: 16 },
  { name: 'aes-128-ecb', size: 16, iv: 0 },
  { name: 'aes-192-ecb', size: 24, iv: 0 },
  { name: 'aes-256-ecb', size: 32, iv: 0 },
  { name: 'aes-128-ofb', size: 16, iv: 16 },
  { name: 'aes-192-ofb', size: 24, iv: 16 },
  { name: 'aes-256-ofb', size: 32, iv: 16 },
];

const authTagTests = [
  { name: 'aes-128-gcm', size: 16, iv: 16 },
  { name: 'aes-192-gcm', size: 24, iv: 16 },
  { name: 'aes-256-gcm', size: 32, iv: 16 },
  { name: 'chacha20-poly1305', size: 32, iv: 12 },
];

export const cipheriv = {
  async test() {
    tests.forEach((test) => {
      const key = createSecretKey(Buffer.alloc(test.size));
      const iv = Buffer.alloc(test.iv);

      const cipher = createCipheriv(test.name, key, iv);
      const decipher = createDecipheriv(test.name, key, iv);

      let data = '';
      data += decipher.update(cipher.update('Hello World', 'utf8'));
      data += decipher.update(cipher.final());
      data += decipher.final();
      strictEqual(data, 'Hello World');
    });

    // Test that the streams API works also
    await Promise.all(
      tests.map(async (test) => {
        const { promise, resolve, reject } = Promise.withResolvers();

        const key = createSecretKey(Buffer.alloc(test.size));
        const iv = Buffer.alloc(test.iv);

        const cipher = createCipheriv(test.name, key, iv);
        const decipher = createDecipheriv(test.name, key, iv);
        decipher.setEncoding('utf8');

        cipher.end('Hello World');
        cipher.on('data', (chunk) => {
          decipher.write(chunk);
        });
        cipher.on('end', () => {
          decipher.end();
        });

        cipher.on('error', reject);
        decipher.on('error', reject);

        let res = '';
        decipher.on('data', (chunk) => {
          res += chunk;
        });
        decipher.on('end', resolve);

        await promise;
        strictEqual(res, 'Hello World', test.name);
      })
    );

    authTagTests.forEach((test) => {
      const key = createSecretKey(Buffer.alloc(test.size));
      const iv = Buffer.alloc(test.iv);

      const cipher = createCipheriv(test.name, key, iv);

      let data = '';
      cipher.setAAD(Buffer.from('hello'));
      data += cipher.update('Hello World', 'utf8', 'hex');
      data += cipher.final('hex');

      const tag = cipher.getAuthTag();

      //tag[1] = 0xbb;

      const decipher = createDecipheriv(test.name, key, iv);
      decipher.setAuthTag(tag);
      decipher.setAAD(Buffer.from('hello'));
      let res = '';
      res += decipher.update(data, 'hex');
      res += decipher.final();
      strictEqual(res, 'Hello World');
    });
  },
};

export const cipherivNullIv = {
  test() {
    const key = Buffer.from('0123456789abcdef');

    const cipher = createCipheriv('aes-128-ecb', key, null);
    const encrypted = Buffer.concat([
      cipher.update('Hello World', 'utf8'),
      cipher.final(),
    ]);
    // Matches the output of Node.js for the same inputs.
    strictEqual(encrypted.toString('hex'), '7b9c07a4903c9768ceeeb922bcb33448');

    const decipher = createDecipheriv('aes-128-ecb', key, null);
    strictEqual(
      Buffer.concat([decipher.update(encrypted), decipher.final()]).toString(),
      'Hello World'
    );

    // A null IV is still rejected by ciphers that require one.
    throws(() => createCipheriv('aes-128-cbc', key, null), {
      message: 'Invalid initialization vector',
    });
    throws(() => createCipheriv('aes-128-ecb', key, undefined), {
      code: 'ERR_INVALID_ARG_TYPE',
    });
  },
};

export const largeData = {
  async test() {
    const { promise, resolve, reject } = Promise.withResolvers();

    const key = createSecretKey(Buffer.alloc(16));
    const iv = Buffer.alloc(16);
    const cipher = createCipheriv('aes-128-cbc', key, iv);
    const chunks = [
      randomBytes(1024),
      randomBytes(2048),
      randomBytes(4096),
      randomBytes(8192),
      randomBytes(16304),
    ];
    chunks.forEach((chunk) => cipher.write(chunk));
    cipher.end();

    const decipher = createDecipheriv('aes-128-cbc', key, iv);
    cipher.pipe(decipher);

    const output = [];
    decipher.on('data', (chunk) => output.push(chunk));

    decipher.on('end', () => {
      const inputCombined = Buffer.concat(chunks);
      const outputCombined = Buffer.concat(output);
      deepStrictEqual(inputCombined, outputCombined);
      resolve();
    });

    decipher.on('error', reject);

    await promise;
  },
};

export const publicEncryptPrivateDecrypt = {
  test(_, env) {
    const pub = createPublicKey(env['rsa_public.pem']);
    const pvt = createPrivateKey(env['rsa_private.pem']);

    pub.oaepLabel = 'test';
    pub.oaepHash = 'sha256';
    pub.padding = 4;
    pub.encoding = 'utf8';

    pvt.oaepLabel = 'test';
    pvt.oaepHash = 'sha256';
    pvt.padding = 4;
    pvt.encoding = 'utf8';

    strictEqual(
      privateDecrypt(pvt, publicEncrypt(pub, 'hello')).toString(),
      'hello'
    );
  },
};

export const publicEncryptPrivateDecryptDer = {
  test(_, env) {
    const pub = createPublicKey(env['rsa_public.pem']);
    const pvt = createPrivateKey(env['rsa_private.pem']);

    const pubDer = {
      key: pub.export({ type: 'pkcs1', format: 'der' }),
      format: 'der',
      type: 'pkcs1',
    };

    const pvtDer = {
      key: pvt.export({ type: 'pkcs8', format: 'der' }),
      format: 'der',
      type: 'pkcs8',
    };

    strictEqual(
      privateDecrypt(pvtDer, publicEncrypt(pubDer, 'hello')).toString(),
      'hello'
    );
  },
};

export const publicEncryptPrivateDecryptPem = {
  test(_, env) {
    const pub = createPublicKey(env['rsa_public.pem']);
    const pvt = createPrivateKey(env['rsa_private.pem']);

    const pubPem = {
      key: pub.export({ type: 'pkcs1', format: 'pem' }),
      format: 'pem',
      type: 'pkcs1',
    };

    const pvtPem = {
      key: pvt.export({ type: 'pkcs8', format: 'pem' }),
      format: 'pem',
      type: 'pkcs8',
    };

    strictEqual(
      privateDecrypt(pvtPem, publicEncrypt(pubPem, 'hello')).toString(),
      'hello'
    );
  },
};

export const publicEncryptPrivateDecryptPem2 = {
  test(_, env) {
    const pub = createPublicKey(env['rsa_public.pem']);
    const pvt = createPrivateKey(env['rsa_private.pem']);

    const pubPem = pub.export({ type: 'pkcs1', format: 'pem' });
    const pvtPem = pvt.export({ type: 'pkcs8', format: 'pem' });

    strictEqual(
      privateDecrypt(pvtPem, publicEncrypt(pubPem, 'hello')).toString(),
      'hello'
    );
  },
};

export const publicEncryptPrivateDecryptPem3 = {
  test(_, env) {
    const pub = createPublicKey(env['rsa_public.pem']);
    const pvt = createPrivateKey(env['rsa_private.pem']);

    const pubPem = pub.export({ type: 'spki', format: 'pem' });
    const pvtPem = pvt.export({ type: 'pkcs8', format: 'pem' });

    strictEqual(
      privateDecrypt(pvtPem, publicEncrypt(pubPem, 'hello')).toString(),
      'hello'
    );
  },
};

export const privateEncryptPublicDecrypt = {
  test(_, env) {
    const pub = createPublicKey(env['rsa_public.pem']);
    const pvt = createPrivateKey(env['rsa_private.pem']);

    pub.oaepLabel = 'test';
    pub.oaepHash = 'sha256';
    pub.padding = 3;
    pub.encoding = 'utf8';

    pvt.oaepLabel = 'test';
    pvt.oaepHash = 'sha256';
    pvt.padding = 3;
    pvt.encoding = 'utf8';

    const input = 'a'.repeat(256);
    strictEqual(
      publicDecrypt(pub, privateEncrypt(pvt, input)).toString(),
      input
    );
  },
};

export const keyObjectInOptions = {
  test(_, env) {
    const pub = createPublicKey(env['rsa_public.pem']);
    const pvt = createPrivateKey(env['rsa_private.pem']);
    const padding = constants.RSA_NO_PADDING;

    const input = Buffer.alloc(256);
    input.set(Buffer.from('hello'));

    const encrypted = publicEncrypt({ key: pub, padding }, input);
    // Matches the output of Node.js for the same inputs.
    strictEqual(
      encrypted.toString('hex').slice(0, 32),
      '7dcf031fe441c87cc48361ca561bcc15'
    );
    deepStrictEqual(
      encrypted,
      publicEncrypt({ key: env['rsa_public.pem'], padding }, input)
    );
    deepStrictEqual(privateDecrypt({ key: pvt, padding }, encrypted), input);

    const signed = privateEncrypt({ key: pvt, padding }, input);
    deepStrictEqual(publicDecrypt({ key: pub, padding }, signed), input);

    throws(() => privateDecrypt({ key: pub, padding }, encrypted), {
      code: 'ERR_CRYPTO_INVALID_KEY_OBJECT_TYPE',
    });
  },
};

export const missingArgChecks = {
  test() {
    throws(() => publicEncrypt(), {
      code: 'ERR_MISSING_ARGS',
    });
    throws(() => publicDecrypt(), {
      code: 'ERR_MISSING_ARGS',
    });
    throws(() => privateEncrypt(), {
      code: 'ERR_MISSING_ARGS',
    });
    throws(() => privateDecrypt(), {
      code: 'ERR_MISSING_ARGS',
    });
    throws(() => publicEncrypt('key'), {
      code: 'ERR_MISSING_ARGS',
    });
    throws(() => publicDecrypt('key'), {
      code: 'ERR_MISSING_ARGS',
    });
    throws(() => privateEncrypt('key'), {
      code: 'ERR_MISSING_ARGS',
    });
    throws(() => privateDecrypt('key'), {
      code: 'ERR_MISSING_ARGS',
    });
  },
};

export const known_ciphers_info = {
  test() {
    const ciphers = getCiphers();
    ciphers.forEach((i) => {
      const info = getCipherInfo(i);
      ok(info);
      strictEqual(typeof info, 'object');
      strictEqual(typeof info.name, 'string');
      strictEqual(typeof info.nid, 'number');
      strictEqual(typeof info.blockSize, 'number');
      strictEqual(typeof info.ivLength, 'number');
      strictEqual(typeof info.keyLength, 'number');
      strictEqual(typeof info.mode, 'string');
    });
  },
};

export const test_cipher_info = {
  test() {
    const info = getCipherInfo('aes-128-cbc', {
      ivLength: 16,
      keyLength: 16,
    });
    ok(info);
    strictEqual(typeof info, 'object');
    strictEqual(typeof info.name, 'string');
    strictEqual(typeof info.nid, 'number');
    strictEqual(typeof info.blockSize, 'number');
    strictEqual(typeof info.ivLength, 'number');
    strictEqual(typeof info.keyLength, 'number');
    strictEqual(typeof info.mode, 'string');
  },
};

export const test_cipher_info2 = {
  test() {
    const info = getCipherInfo('aes-128-cbc', {
      ivLength: 17,
      keyLength: 15,
    });
    strictEqual(info, undefined);
  },
};

export const test_cipher_info3 = {
  test() {
    const info = getCipherInfo('aes-128-cbc', {
      ivLength: -1,
      keyLength: 16,
    });
    strictEqual(info, undefined);
  },
};

export const test_cipher_info4 = {
  test() {
    const info = getCipherInfo('aes-128-cbc', {
      ivLength: 16,
      keyLength: -1,
    });
    strictEqual(info, undefined);
  },
};

// Verify that modifying a buffer after passing it to a cipher API does not
// affect the cipher output. Buffer data (IV, AAD, auth tag) is copied into
// C++-owned memory at the API boundary, matching Node.js behavior. These tests
// compare output against a reference encryption performed with unmodified buffers.

// Helper: encrypt with chacha20-poly1305 (AEAD path) and return {ciphertext, tag}.
function chachaEncrypt(key, iv, plaintext, aad) {
  const cipher = createCipheriv('chacha20-poly1305', key, iv);
  if (aad) cipher.setAAD(aad);
  const ct = cipher.update(plaintext);
  cipher.final();
  return { ciphertext: ct, tag: cipher.getAuthTag() };
}

// Helper: encrypt with aes-256-gcm (CipherHandle path) and return {ciphertext, tag}.
function gcmEncrypt(key, iv, plaintext) {
  const cipher = createCipheriv('aes-256-gcm', key, iv);
  const ct = cipher.update(plaintext);
  cipher.final();
  return { ciphertext: ct, tag: cipher.getAuthTag() };
}

export const modifiedIvChaCha20 = {
  test() {
    // ChaCha20-Poly1305 uses the AEAD (EVP_AEAD) path.
    const plainKey = Buffer.alloc(32, 0x01);
    const plainIv = Buffer.alloc(12, 0x42);
    const key = createSecretKey(plainKey);
    const plaintext = Buffer.from('hello world');

    // Reference encryption with plain buffers.
    const ref = chachaEncrypt(key, plainIv, plaintext);

    // Modify IV buffer after cipher creation -- must not affect output.
    const ivBuffer = new ArrayBuffer(12, { maxByteLength: 16 });
    new Uint8Array(ivBuffer).fill(0x42);
    const cipher = createCipheriv(
      'chacha20-poly1305',
      key,
      new Uint8Array(ivBuffer)
    );
    ivBuffer.resize(0);
    const ct = cipher.update(plaintext);
    cipher.final();

    deepStrictEqual(ct, ref.ciphertext);
    deepStrictEqual(cipher.getAuthTag(), ref.tag);
  },
};

export const modifiedIvAesGcm = {
  test() {
    // AES-256-GCM uses the CipherHandle (EVP_CIPHER) path.
    const plainKey = Buffer.alloc(32, 0x01);
    const plainIv = Buffer.alloc(16, 0x42);
    const key = createSecretKey(plainKey);
    const plaintext = Buffer.from('hello world');

    const ref = gcmEncrypt(key, plainIv, plaintext);

    const ivBuffer = new ArrayBuffer(16, { maxByteLength: 32 });
    new Uint8Array(ivBuffer).fill(0x42);
    const cipher = createCipheriv('aes-256-gcm', key, new Uint8Array(ivBuffer));
    ivBuffer.resize(0);
    const ct = cipher.update(plaintext);
    cipher.final();

    deepStrictEqual(ct, ref.ciphertext);
    deepStrictEqual(cipher.getAuthTag(), ref.tag);
  },
};

export const modifiedIvGrowChaCha20 = {
  test() {
    // Growing the IV buffer after cipher creation must not change the output.
    const plainKey = Buffer.alloc(32, 0x01);
    const plainIv = Buffer.alloc(12, 0x42);
    const key = createSecretKey(plainKey);
    const plaintext = Buffer.from('hello world');

    const ref = chachaEncrypt(key, plainIv, plaintext);

    const ivBuffer = new ArrayBuffer(12, { maxByteLength: 32 });
    new Uint8Array(ivBuffer).fill(0x42);
    const cipher = createCipheriv(
      'chacha20-poly1305',
      key,
      new Uint8Array(ivBuffer)
    );
    ivBuffer.resize(32); // grow past original IV length
    const ct = cipher.update(plaintext);
    cipher.final();

    deepStrictEqual(ct, ref.ciphertext);
    deepStrictEqual(cipher.getAuthTag(), ref.tag);
  },
};

export const modifiedAadChaCha20 = {
  test() {
    // Modifying AAD buffer after setAAD must not change the cipher output.
    const plainKey = Buffer.alloc(32, 0x01);
    const plainIv = Buffer.alloc(12, 0x42);
    const plainAad = Buffer.alloc(16, 0xaa);
    const key = createSecretKey(plainKey);
    const plaintext = Buffer.from('hello world');

    const ref = chachaEncrypt(key, plainIv, plaintext, plainAad);

    const aadBuffer = new ArrayBuffer(16, { maxByteLength: 32 });
    new Uint8Array(aadBuffer).fill(0xaa);
    const cipher = createCipheriv('chacha20-poly1305', key, plainIv);
    cipher.setAAD(new Uint8Array(aadBuffer));
    aadBuffer.resize(0);
    const ct = cipher.update(plaintext);
    cipher.final();

    deepStrictEqual(ct, ref.ciphertext);
    deepStrictEqual(cipher.getAuthTag(), ref.tag);
  },
};

export const modifiedAuthTagDecrypt = {
  test() {
    // Modifying auth tag buffer after setAuthTag must still allow correct decryption.
    const plainKey = Buffer.alloc(32, 0x01);
    const plainIv = Buffer.alloc(12, 0x42);
    const key = createSecretKey(plainKey);
    const plaintext = Buffer.from('hello world');

    const { ciphertext, tag } = chachaEncrypt(key, plainIv, plaintext);

    // Copy tag into a buffer, then modify it after setAuthTag.
    const tagBuffer = new ArrayBuffer(tag.length, { maxByteLength: 32 });
    new Uint8Array(tagBuffer).set(tag);

    const decipher = createDecipheriv('chacha20-poly1305', key, plainIv);
    decipher.setAuthTag(new Uint8Array(tagBuffer));
    tagBuffer.resize(0);

    const pt = decipher.update(ciphertext);
    decipher.final();
    deepStrictEqual(pt, plaintext);
  },
};

export const invalidAuthTagDecrypt = {
  test() {
    // Decryption with an invalid auth tag results in a meaningful error message
    const plainKey = Buffer.alloc(32, 0x01);
    const plainIv = Buffer.alloc(12, 0x42);
    const key = createSecretKey(plainKey);
    const plaintext = Buffer.from('hello world');

    const { ciphertext, tag } = chachaEncrypt(key, plainIv, plaintext);
    // Modify first byte of tag
    tag[0] ^= 1;

    const decipher = createDecipheriv('chacha20-poly1305', key, plainIv);
    decipher.setAuthTag(new Uint8Array(tag));

    throws(
      () => {
        decipher.update(ciphertext);
      },
      {
        name: 'OperationError',
        message:
          'Decryption failed: Incorrect key/IV or corrupted ciphertext/authentication tag provided.',
      }
    );
  },
};

export const transferredIvChaCha20 = {
  test() {
    // Transferring IV buffer after cipher creation must not affect output.
    const plainKey = Buffer.alloc(32, 0x01);
    const plainIv = Buffer.alloc(12, 0x42);
    const key = createSecretKey(plainKey);
    const plaintext = Buffer.from('hello world');

    const ref = chachaEncrypt(key, plainIv, plaintext);

    const ivBuffer = new ArrayBuffer(12);
    new Uint8Array(ivBuffer).fill(0x42);
    const cipher = createCipheriv(
      'chacha20-poly1305',
      key,
      new Uint8Array(ivBuffer)
    );
    structuredClone(ivBuffer, { transfer: [ivBuffer] });
    const ct = cipher.update(plaintext);
    cipher.final();

    deepStrictEqual(ct, ref.ciphertext);
    deepStrictEqual(cipher.getAuthTag(), ref.tag);
  },
};

export const transferredIvAesGcm = {
  test() {
    const plainKey = Buffer.alloc(32, 0x01);
    const plainIv = Buffer.alloc(16, 0x42);
    const key = createSecretKey(plainKey);
    const plaintext = Buffer.from('hello world');

    const ref = gcmEncrypt(key, plainIv, plaintext);

    const ivBuffer = new ArrayBuffer(16);
    new Uint8Array(ivBuffer).fill(0x42);
    const cipher = createCipheriv('aes-256-gcm', key, new Uint8Array(ivBuffer));
    structuredClone(ivBuffer, { transfer: [ivBuffer] });
    const ct = cipher.update(plaintext);
    cipher.final();

    deepStrictEqual(ct, ref.ciphertext);
    deepStrictEqual(cipher.getAuthTag(), ref.tag);
  },
};

export const transferredAadChaCha20 = {
  test() {
    const plainKey = Buffer.alloc(32, 0x01);
    const plainIv = Buffer.alloc(12, 0x42);
    const plainAad = Buffer.alloc(16, 0xaa);
    const key = createSecretKey(plainKey);
    const plaintext = Buffer.from('hello world');

    const ref = chachaEncrypt(key, plainIv, plaintext, plainAad);

    const aadBuffer = new ArrayBuffer(16);
    new Uint8Array(aadBuffer).fill(0xaa);
    const cipher = createCipheriv('chacha20-poly1305', key, plainIv);
    cipher.setAAD(new Uint8Array(aadBuffer));
    structuredClone(aadBuffer, { transfer: [aadBuffer] });
    const ct = cipher.update(plaintext);
    cipher.final();

    deepStrictEqual(ct, ref.ciphertext);
    deepStrictEqual(cipher.getAuthTag(), ref.tag);
  },
};

export const transferredAuthTagDecrypt = {
  test() {
    const plainKey = Buffer.alloc(32, 0x01);
    const plainIv = Buffer.alloc(12, 0x42);
    const key = createSecretKey(plainKey);
    const plaintext = Buffer.from('hello world');

    const { ciphertext, tag } = chachaEncrypt(key, plainIv, plaintext);

    const tagBuffer = new ArrayBuffer(tag.length);
    new Uint8Array(tagBuffer).set(tag);

    const decipher = createDecipheriv('chacha20-poly1305', key, plainIv);
    decipher.setAuthTag(new Uint8Array(tagBuffer));
    structuredClone(tagBuffer, { transfer: [tagBuffer] });

    const pt = decipher.update(ciphertext);
    decipher.final();
    deepStrictEqual(pt, plaintext);
  },
};

// Regression: AUTOVULN-CLOUDFLARE-WORKERD-76
// publicEncrypt/privateDecrypt with non-OAEP padding + oaepLabel must
// throw without leaking the label buffer.
export const oaepLabelWithNonOaepPaddingThrows = {
  test(_, env) {
    const pub = createPublicKey(env['rsa_public.pem']);
    pub.padding = 1; // RSA_PKCS1_PADDING (not OAEP=4)
    pub.oaepLabel = Buffer.alloc(1024);
    pub.encoding = 'utf8';

    for (let i = 0; i < 5; i++) {
      throws(() => publicEncrypt(pub, Buffer.from('test')), {
        message: /Failed to set the OAEP label/,
      });
    }

    const pvt = createPrivateKey(env['rsa_private.pem']);
    pvt.padding = 1; // RSA_PKCS1_PADDING (not OAEP=4)
    pvt.oaepLabel = Buffer.alloc(1024);
    pvt.encoding = 'utf8';

    for (let i = 0; i < 5; i++) {
      throws(() => privateDecrypt(pvt, Buffer.from('test')), {
        message: /Failed to set the OAEP label/,
      });
    }
  },
};

export const testUnimplemented = {
  async test() {
    strictEqual(typeof Cipher, 'function');
    strictEqual(typeof Decipher, 'function');
    strictEqual(typeof createCipher, 'function');
    strictEqual(typeof createDecipher, 'function');
  },
};

export const gcmSetAuthTagAfterUpdate = {
  test() {
    // For GCM the auth tag only has to be set before final(), so streaming
    // decryption can call update() before the tag is known.
    for (const { name, size } of authTagTests) {
      if (!name.endsWith('-gcm')) continue;
      const key = Buffer.alloc(size, 0x4c);
      const iv = Buffer.alloc(12, 0x61);
      const aad = Buffer.from('header');
      const plaintext = Buffer.from('attack at dawn, and again at dusk');

      const cipher = createCipheriv(name, key, iv);
      cipher.setAAD(aad);
      const ct = Buffer.concat([cipher.update(plaintext), cipher.final()]);
      const tag = cipher.getAuthTag();

      const newDecipher = () => {
        const decipher = createDecipheriv(name, key, iv);
        decipher.setAAD(aad);
        return decipher;
      };

      const decipher = newDecipher();
      const head = decipher.update(ct.subarray(0, 10));
      const tail = decipher.update(ct.subarray(10));
      decipher.setAuthTag(tag);
      deepStrictEqual(Buffer.concat([head, tail, decipher.final()]), plaintext);

      const badTag = Buffer.from(tag);
      badTag[0] ^= 1;
      const bad = newDecipher();
      bad.update(ct);
      bad.setAuthTag(badTag);
      throws(() => bad.final(), { message: 'Authentication failed' });

      const missing = newDecipher();
      missing.update(ct);
      throws(() => missing.final(), { message: 'No auth tag provided' });
    }
  },
};

function toSharedArrayBuffer(bytes) {
  const sab = new SharedArrayBuffer(bytes.length);
  new Uint8Array(sab).set(bytes);
  return sab;
}

export const cipherSharedArrayBuffer = {
  test(_, env) {
    // A SharedArrayBuffer is accepted wherever an ArrayBuffer is: the IV,
    // update() data and setAAD().
    const key = Buffer.alloc(32, 1);
    const iv = Buffer.alloc(12, 2);
    const data = Buffer.from('hello world');
    const aad = Buffer.from('aad');

    const encrypt = (iv, data, aad) => {
      const cipher = createCipheriv('aes-256-gcm', key, iv);
      cipher.setAAD(aad);
      const out = Buffer.concat([cipher.update(data), cipher.final()]);
      return [out.toString('hex'), cipher.getAuthTag().toString('hex')];
    };
    deepStrictEqual(
      encrypt(
        toSharedArrayBuffer(iv),
        toSharedArrayBuffer(data),
        toSharedArrayBuffer(aad)
      ),
      encrypt(iv, data, aad)
    );

    const [ciphertext, tag] = encrypt(iv, data, aad);
    const decipher = createDecipheriv(
      'aes-256-gcm',
      key,
      toSharedArrayBuffer(iv)
    );
    decipher.setAAD(toSharedArrayBuffer(aad));
    decipher.setAuthTag(Buffer.from(tag, 'hex'));
    const plain = Buffer.concat([
      decipher.update(toSharedArrayBuffer(Buffer.from(ciphertext, 'hex'))),
      decipher.final(),
    ]);
    strictEqual(plain.toString(), 'hello world');

    // And as an RSA-OAEP label.
    const pub = createPublicKey(env['rsa_public.pem']);
    const pvt = createPrivateKey(env['rsa_private.pem']);
    const encrypted = publicEncrypt(
      {
        key: pub,
        padding: constants.RSA_PKCS1_OAEP_PADDING,
        oaepHash: 'sha256',
        oaepLabel: toSharedArrayBuffer(Buffer.from('test')),
      },
      Buffer.from('hello')
    );
    strictEqual(
      privateDecrypt(
        {
          key: pvt,
          padding: constants.RSA_PKCS1_OAEP_PADDING,
          oaepHash: 'sha256',
          oaepLabel: 'test',
        },
        encrypted
      ).toString(),
      'hello'
    );
  },
};

export const cipherivNullOptions = {
  test() {
    const key = randomBytes(16);
    const iv = randomBytes(12);
    const plaintext = Buffer.from('hello world');

    const cipher = createCipheriv('aes-128-gcm', key, iv, null);
    const ct = Buffer.concat([cipher.update(plaintext), cipher.final()]);
    const tag = cipher.getAuthTag();

    const decipher = createDecipheriv('aes-128-gcm', key, iv, null);
    decipher.setAuthTag(tag);
    deepStrictEqual(
      Buffer.concat([decipher.update(ct), decipher.final()]),
      plaintext
    );
  },
};

export const cipherivWithoutNew = {
  test() {
    const key = randomBytes(16);
    const iv = randomBytes(16);
    const plaintext = Buffer.from('hello world');

    const cipher = Cipheriv('aes-128-cbc', key, iv);
    ok(cipher instanceof Cipheriv);
    const ct = Buffer.concat([cipher.update(plaintext), cipher.final()]);

    const decipher = Decipheriv('aes-128-cbc', key, iv);
    ok(decipher instanceof Decipheriv);
    deepStrictEqual(
      Buffer.concat([decipher.update(ct), decipher.final()]),
      plaintext
    );
  },
};

// The bytes one call returns need not end on a base64 group or a character, so
// update() and final() share one decoder and their strings can be concatenated.
export const outputEncodingAcrossCalls = {
  test() {
    const key = Buffer.alloc(32, 1);
    const text = 'The quick brown € jumps over the lazy 😀';

    // Pin the ciphertext Node.js gives, in case both directions are wrong.
    const pinned = createCipheriv('aes-256-cbc', key, Buffer.alloc(16, 2));
    strictEqual(
      pinned.update(text, 'utf8', 'base64') + pinned.final('base64'),
      'c3rTReM3oXRokPcV3jVbE9Jhc46+QfIGNL6iGvoWApqNPG9l7Uy24C1GlLmrFi9G'
    );

    for (const [name, ivSize] of [
      ['aes-256-cbc', 16],
      ['aes-256-ctr', 16],
      ['aes-256-gcm', 12],
    ]) {
      const iv = Buffer.alloc(ivSize, 2);
      const whole = createCipheriv(name, key, iv);
      const encrypted = Buffer.concat([
        whole.update(text, 'utf8'),
        whole.final(),
      ]);

      for (const encoding of ['base64', 'base64url', 'hex', 'latin1']) {
        const cipher = createCipheriv(name, key, iv);
        let actual = '';
        for (const char of text)
          actual += cipher.update(char, 'utf8', encoding);
        actual += cipher.final(encoding);
        strictEqual(
          actual,
          encrypted.toString(encoding),
          `${name} ${encoding}`
        );
      }

      // One byte at a time, so every multi-byte character is split.
      for (const encoding of ['utf8', 'utf16le']) {
        const plaintext = Buffer.from(text, encoding);
        const cipher = createCipheriv(name, key, iv);
        const ciphertext = Buffer.concat([
          cipher.update(plaintext),
          cipher.final(),
        ]);
        const decipher = createDecipheriv(name, key, iv);
        if (name === 'aes-256-gcm') {
          decipher.setAuthTag(cipher.getAuthTag());
        }
        let actual = '';
        for (const byte of ciphertext) {
          actual += decipher.update(Buffer.of(byte), undefined, encoding);
        }
        actual += decipher.final(encoding);
        strictEqual(actual, text, `${name} ${encoding}`);
      }
    }
  },
};

export const outputEncodingValidation = {
  test() {
    const key = Buffer.alloc(32, 1);
    const iv = Buffer.alloc(16, 2);

    for (const create of [createCipheriv, createDecipheriv]) {
      const changed = create('aes-256-ctr', key, iv);
      changed.update(Buffer.from('a'), undefined, 'base64');
      throws(() => changed.final('hex'), { code: 'ERR_INVALID_ARG_VALUE' });

      const aliased = create('aes-256-ctr', key, iv);
      aliased.update(Buffer.from('a'), undefined, 'utf8');
      aliased.final('UTF-8');

      const unknown = create('aes-256-ctr', key, iv);
      throws(() => unknown.final('bogus'), { code: 'ERR_UNKNOWN_ENCODING' });

      for (const encoding of [undefined, null, '', 'buffer']) {
        const cipher = create('aes-256-ctr', key, iv);
        ok(
          Buffer.isBuffer(cipher.update(Buffer.from('a'), undefined, encoding))
        );
        ok(Buffer.isBuffer(cipher.final(encoding)));
      }
    }
  },
};
