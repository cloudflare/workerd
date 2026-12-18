// Copyright (c) 2025 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0
import {
  constants,
  createSign,
  createVerify,
  createPrivateKey,
  createPublicKey,
  generateKeyPairSync,
  sign,
  verify,
} from 'node:crypto';

import { ok, strictEqual, throws } from 'node:assert';

const rsaSig =
  '26bb4d9641ecec048b791322c6427f62f3f4e21f7198e9e7544c8a56af40' +
  '27bcfe1b306291188f97ced0e3ceaa5ded1ae1406ec30e46a18434e55dc6' +
  'c9f237e26b124bf7ec77e54483d7782b805aa9a74bbe0f4aa8658d7620e4' +
  'd3a305777b5dc8262c675bf23c8dc5acfe8c4fa1ca8acdd956cdcbdf1fb2' +
  'f879b37dc0ed8ec51815ff02b98eefde44ac79f886902ea69e5ed2561e9e' +
  'eb2a74ec1de677b285f8108f25e9f34cc826fbbd1ad091d231dc73eaf28a' +
  'e02f09ad84ec9a38d8a7e28bea26fb7d4db20eecd075b5b261ca7320af94' +
  'cd58ba4b26d895df4fd6f68bd4d82acdcb35557012e2f69739ce8cf4a66e' +
  'bf4550ee50f6c9cec642d66fef71495a';

export const rsaSignVerifyObjects = {
  test(_, env) {
    const key = createPrivateKey(env['rsa_private.pem']);

    throws(() => createSign(), {
      message:
        'The "algorithm" argument must be of type string. Received undefined',
    });

    const signer = createSign('sha256');
    signer.update('hello world');

    throws(() => signer.update(1), {
      message: /argument must be of type string/,
    });

    throws(() => signer.sign(), {
      message: 'No key provided to sign',
    });

    throws(() => signer.sign(env['rsa_public.pem']), {
      message: 'Failed to parse private key',
    });

    const pub = createPublicKey(env['rsa_public.pem']);
    throws(() => signer.sign(pub), {
      code: 'ERR_CRYPTO_INVALID_KEY_OBJECT_TYPE',
    });

    const signature = signer.sign(key, 'hex');

    throws(() => signer.sign(key, 'hex'), {
      message: 'Signing context has already been finalized',
    });

    strictEqual(signature, rsaSig);

    const verify = createVerify('sha256');

    throws(() => createVerify(), {
      message:
        'The "algorithm" argument must be of type string. Received undefined',
    });

    verify.update('hello world');

    throws(() => verify.update(1), {
      message: /argument must be of type string/,
    });

    throws(() => verify.verify(), {
      message: 'No key provided to sign',
    });

    strictEqual(verify.verify(env['rsa_public.pem'], signature, 'hex'), true);

    throws(() => verify.verify(env['rsa_public.pem'], signature, 'hex'), {
      message: 'Verification context has already been finalized',
    });
  },
};

export const rsaSignVerifyOneshot = {
  test(_, env) {
    const key = createPrivateKey(env['rsa_private.pem']);
    const sig = sign('sha256', Buffer.from('hello world'), key);
    strictEqual(sig.toString('hex'), rsaSig);
    strictEqual(
      verify('sha256', Buffer.from('hello world'), env['rsa_public.pem'], sig),
      true
    );
  },
};

export const rsaSignVerifyDss1Alias = {
  test(_, env) {
    // Sign and Verify accept Node's 'dss1' alias of SHA-1.
    const key = createPrivateKey(env['rsa_private.pem']);
    const data = Buffer.from('hello world');
    const sig = sign('dss1', data, key);
    strictEqual(sig.toString('hex'), sign('sha1', data, key).toString('hex'));
    strictEqual(verify('DSS1', data, env['rsa_public.pem'], sig), true);
    const objSig = createSign('DSS1').update(data).sign(key);
    strictEqual(
      createVerify('dss1').update(data).verify(env['rsa_public.pem'], objSig),
      true
    );
  },
};

export const rsaSignVerifyOpenSslShaAliases = {
  test(_, env) {
    // Sign and Verify accept the SHA names Node (OpenSSL 3) does.
    const key = createPrivateKey(env['rsa_private.pem']);
    const data = Buffer.from('hello world');
    const cases = {
      sha1: ['SHA-1', 'ssl3-sha1'],
      sha256: ['sha-256', 'SHA2-256', 'rsa-sha256'],
      sha512: ['sha-512', 'SHA2-512'],
    };
    for (const [canonical, aliases] of Object.entries(cases)) {
      const expected = sign(canonical, data, key).toString('hex');
      for (const name of aliases) {
        const sig = createSign(name).update(data).sign(key);
        strictEqual(sig.toString('hex'), expected, name);
        strictEqual(
          createVerify(name).update(data).verify(env['rsa_public.pem'], sig),
          true,
          name
        );
      }
    }
  },
};

export const ed25519SignVerifyObjects = {
  test(_, env) {
    // Sign object is not allowed with ed25519
    throws(
      () => {
        const key = createPrivateKey(env['ed25519_private.pem']);
        const signer = createSign('sha256');
        signer.update('hello world');
        const _signature = signer.sign(key, 'hex');
      },
      {
        message: 'Failed to set signature digest',
      }
    );
  },
};

export const ed25519SignVerifyOneshot = {
  test(_, env) {
    const key = createPrivateKey(env['ed25519_private.pem']);
    const sig = sign(null, Buffer.from('hello world'), key);
    strictEqual(
      verify(null, Buffer.from('hello world'), env['ed25519_public.pem'], sig),
      true
    );
  },
};

export const dsaSignVerifyObjects = {
  test(_, env) {
    const pvt = createPrivateKey(env['dsa_private.pem']);
    const pub = createPublicKey(env['dsa_public.pem']);
    const signer = createSign('sha256');
    const verifier = createVerify('sha256');
    signer.update('');
    verifier.update('');
    throws(() => signer.sign(pvt), {
      message: 'Signing with DSA keys is not currently supported',
    });
    throws(() => verifier.verify(pub, Buffer.alloc(0)), {
      message: 'Verifying with DSA keys is not currently supported',
    });
    throws(() => sign('sha256', Buffer.alloc(0), pvt), {
      message: 'Signing with DSA keys is not currently supported',
    });
    throws(() => verify('sha256', Buffer.alloc(0), pub, Buffer.alloc(0)), {
      message: 'Verifying with DSA keys is not currently supported',
    });
  },
};

export const testSignLength = {
  test() {
    // Tests that generated signatures are not overly long.
    const message = `Test message 123: ${Math.random().toString(36).substring(2, 15)}`;

    const keyPair = generateKeyPairSync('ec', {
      namedCurve: 'prime256v1',
      publicKeyEncoding: {
        type: 'spki',
        format: 'pem',
      },
      privateKeyEncoding: {
        type: 'pkcs8',
        format: 'pem',
      },
    });

    for (let n = 0; n < 1000; n++) {
      const sign = createSign('SHA256');
      sign.write(Buffer.from(message));
      sign.end();

      const sig = sign.sign(keyPair.privateKey);

      const verify = createVerify('SHA256');
      verify.write(Buffer.from(message));
      verify.end();

      // It will only verify correctly if the signature is the correct length.
      ok(verify.verify(keyPair.publicKey, sig));
    }
  },
};

// Test that Web Crypto keys (from crypto.subtle) can be used with
// Node.js crypto sign/verify one-shot functions.
export const webCryptoKeySignVerify = {
  async test() {
    const keyPair = await crypto.subtle.generateKey(
      { name: 'ECDSA', namedCurve: 'P-256' },
      true,
      ['sign', 'verify']
    );
    const data = Buffer.from('hello world');
    const sig = sign('SHA256', data, keyPair.privateKey);
    ok(sig instanceof Buffer);
    ok(sig.length > 0);
    ok(verify('SHA256', data, keyPair.publicKey, sig));
  },
};

export const webCryptoKeySignVerifyP384 = {
  async test() {
    const keyPair = await crypto.subtle.generateKey(
      { name: 'ECDSA', namedCurve: 'P-384' },
      true,
      ['sign', 'verify']
    );
    const data = Buffer.from('test data');
    const sig = sign('SHA384', data, keyPair.privateKey);
    ok(sig instanceof Buffer);
    ok(sig.length > 0);
    ok(verify('SHA384', data, keyPair.publicKey, sig));
  },
};

export const rsaPssOneShotSignVerify = {
  test(_, env) {
    const privatePem = env['rsa_private.pem'];
    const publicPem = env['rsa_public.pem'];
    const data = Buffer.from('hello world');

    // Use a non-default saltLength (20 != SHA-256's 32-byte digest length) so the test
    // catches both dropped rsaPadding and dropped pssSaltLength forwarding.
    const pssSig = sign('sha256', data, {
      key: privatePem,
      padding: constants.RSA_PKCS1_PSS_PADDING,
      saltLength: 20,
    });
    ok(
      verify(
        'sha256',
        data,
        {
          key: publicPem,
          padding: constants.RSA_PKCS1_PSS_PADDING,
          saltLength: 20,
        },
        pssSig
      )
    );

    // One-shot RSA-PSS signature must interoperate with streaming createVerify and fail
    // when verified with a different fixed saltLength.
    const streamVerify = createVerify('sha256');
    streamVerify.update(data);
    ok(
      streamVerify.verify(
        {
          key: publicPem,
          padding: constants.RSA_PKCS1_PSS_PADDING,
          saltLength: 20,
        },
        pssSig
      )
    );
    strictEqual(
      verify(
        'sha256',
        data,
        {
          key: publicPem,
          padding: constants.RSA_PKCS1_PSS_PADDING,
          saltLength: 16,
        },
        pssSig
      ),
      false
    );

    // Default PKCS#1 v1.5 verifier must reject an RSA-PSS signature and vice versa.
    strictEqual(verify('sha256', data, publicPem, pssSig), false);
    const pkcs1Sig = sign('sha256', data, privatePem);
    strictEqual(
      verify(
        'sha256',
        data,
        {
          key: publicPem,
          padding: constants.RSA_PKCS1_PSS_PADDING,
          saltLength: 20,
        },
        pkcs1Sig
      ),
      false
    );

    // Invalid RSA padding must be rejected by setRsaPadding().
    throws(
      () =>
        sign('sha256', data, {
          key: privatePem,
          padding: constants.RSA_PKCS1_OAEP_PADDING,
        }),
      { message: /Failed to set RSA parameters for signature/ }
    );
  },
};
