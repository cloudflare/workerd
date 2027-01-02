// Copyright (c) 2023 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

import * as assert from 'node:assert';
import { Buffer } from 'node:buffer';

export const rsa_reject_infinite_loop_test = {
  async test(ctrl, env, ctx) {
    // Check that parameters that may cause an infinite loop in RSA key generation are rejected.
    await assert.rejects(
      crypto.subtle.generateKey(
        {
          name: 'RSASSA-PKCS1-v1_5',
          hash: 'SHA-256',
          modulusLength: 1024,
          publicExponent: new Uint8Array([1]),
        },
        false,
        ['sign', 'verify']
      ),
      { message: 'The "publicExponent" must be either 3 or 65537, but got 1.' }
    );

    await assert.rejects(
      crypto.subtle.generateKey(
        {
          name: 'RSA-PSS',
          hash: 'SHA-256',
          modulusLength: 1024,
          publicExponent: new Uint8Array([1]),
        },
        false,
        ['sign', 'verify']
      ),
      { message: 'The "publicExponent" must be either 3 or 65537, but got 1.' }
    );
  },
};

export const eddsa_test = {
  async test(ctrl, env, ctx) {
    // Test EDDSA ED25519 generateKey
    const edKey = await crypto.subtle.generateKey(
      {
        name: 'NODE-ED25519',
        namedCurve: 'NODE-ED25519',
      },
      false,
      ['sign', 'verify']
    );
    assert.ok(edKey.publicKey.algorithm.name == 'NODE-ED25519');
  },
};

export const publicExponent_type_test = {
  async test(ctrl, env, ctx) {
    const key = await crypto.subtle.generateKey(
      {
        name: 'RSA-PSS',
        hash: 'SHA-256',
        modulusLength: 1024,
        publicExponent: new Uint8Array([0x01, 0x00, 0x01]),
      },
      false,
      ['sign', 'verify']
    );

    // Check that a Uint8Array is used for publicExponent. Without the
    // crypto_preserve_public_exponent feature flag, this would incorrectly return an ArrayBuffer.
    assert.ok(
      key.publicKey.algorithm.publicExponent[Symbol.toStringTag] == 'Uint8Array'
    );
  },
};

export const ecdhJwkTest = {
  async test() {
    const publicJwk = {
      kty: 'EC',
      crv: 'P-256',
      alg: 'THIS CAN BE ANYTHING',
      x: 'Ze2loSV3wrroKUN_4zhwGhCqo3Xhu1td4QjeQ5wIVR0',
      y: 'HlLtdXARY_f55A3fnzQbPcm6hgr34Mp8p-nuzQCE0Zw',
    };

    // The import should succeed with no errors.
    // Refs: https://github.com/cloudflare/workerd/issues/1403
    await crypto.subtle.importKey(
      'jwk',
      publicJwk,
      { name: 'ECDH', namedCurve: 'P-256' },
      true,
      []
    );
  },
};

export const rsaAlgTest = {
  async test() {
    const v3 = { kty: 'RSA' };
    Object.defineProperty(v3, 'alg', {
      writable: true,
      configurable: true,
      value: 1024n,
    });
    const v7 = { name: 'RSA-OAEP', hash: 'SHA-1' };
    const v8 = [];
    await assert.rejects(crypto.subtle.importKey('jwk', v3, v7, 6, v8), {
      message: /Unrecognized or unimplemented algorithm "1024"/,
    });
  },
};

const rsaJwkAlgorithm = { name: 'RSASSA-PKCS1-v1_5', hash: 'SHA-256' };

async function generateRsaJwk() {
  const { privateKey } = await crypto.subtle.generateKey(
    {
      ...rsaJwkAlgorithm,
      modulusLength: 2048,
      publicExponent: new Uint8Array([1, 0, 1]),
    },
    true,
    ['sign', 'verify']
  );
  return crypto.subtle.exportKey('jwk', privateKey);
}

function withoutCrt({ p, q, dp, dq, qi, ...jwk }) {
  return jwk;
}

function rsaJwkSignTest(makeJwk, expectedProblem) {
  return {
    async test() {
      const keyData = await makeJwk(await generateRsaJwk());
      const key = await crypto.subtle.importKey(
        'jwk',
        keyData,
        rsaJwkAlgorithm,
        false,
        ['sign']
      );
      const data = new Uint8Array([1, 2, 3]);
      const sign = () => crypto.subtle.sign(rsaJwkAlgorithm, key, data);

      if (expectedProblem === undefined) {
        const publicKey = await crypto.subtle.importKey(
          'jwk',
          { kty: 'RSA', n: keyData.n, e: keyData.e },
          rsaJwkAlgorithm,
          false,
          ['verify']
        );
        assert.ok(
          await crypto.subtle.verify(
            rsaJwkAlgorithm,
            publicKey,
            await sign(),
            data
          )
        );
      } else {
        await assert.rejects(sign(), {
          name: 'OperationError',
          message: `Invalid RSA private key: ${expectedProblem}`,
        });
      }
    },
  };
}

export const rsaJwkSignValidTest = rsaJwkSignTest((jwk) => jwk);

export const rsaJwkSignWithoutCrtTest = rsaJwkSignTest(withoutCrt);

export const rsaJwkSignWrongPrivateExponentTest = rsaJwkSignTest((jwk) => ({
  ...jwk,
  d: jwk.dp,
}));

export const rsaJwkSignPrivateExponentEqualsModulusTest = rsaJwkSignTest(
  (jwk) => ({ ...jwk, d: jwk.n })
);

export const rsaJwkSignInconsistentCrtTest = rsaJwkSignTest(
  (jwk) => ({ ...jwk, dp: jwk.d, dq: jwk.d }),
  'the CRT exponents or coefficient ("dp", "dq", "qi") are incorrect.'
);

export const rsaJwkSignWrongCrtCoefficientTest = rsaJwkSignTest(
  (jwk) => ({ ...jwk, qi: jwk.dp }),
  'the CRT exponents or coefficient ("dp", "dq", "qi") are incorrect.'
);

export const rsaJwkSignMismatchedPrimesTest = rsaJwkSignTest(async (jwk) => {
  const other = await generateRsaJwk();
  return { ...jwk, p: other.p, q: other.q };
}, 'the modulus ("n") is not the product of the prime factors ("p", "q").');

export const rsaJwkSignWithoutCrtWrongPrivateExponentTest = rsaJwkSignTest(
  (jwk) => ({ ...withoutCrt(jwk), d: jwk.dp }),
  'the private exponent ("d") is not the inverse of the public exponent ("e").'
);

export const rsaJwkSignWithoutCrtPrivateExponentOutOfRangeTest = rsaJwkSignTest(
  (jwk) => ({ ...withoutCrt(jwk), d: jwk.n }),
  'the private exponent ("d") must be less than the modulus ("n").'
);

export const rsaJwkSignEvenModulusTest = rsaJwkSignTest((jwk) => {
  const n = Buffer.from(jwk.n, 'base64url');
  n[n.length - 1] ^= 1;
  return { ...jwk, n: n.toString('base64url') };
}, 'the modulus ("n") must be odd.');

export const rsaJwkSignModulusTooSmallTest = {
  async test() {
    const algorithm = { name: 'RSASSA-PKCS1-v1_5', hash: 'SHA-1' };
    const key = await crypto.subtle.importKey(
      'jwk',
      {
        kty: 'RSA',
        n: 'xMQxk-U6Xm_dHpH-Ao3F5rznyTjNfCid5LJEP50ATR-h_t1RQgost-NkjVuH0rsqB21DA2Vhr9c',
        e: 'AQAB',
        d: 'DRqVxKgs6XIgszL8zBW9-r5U31k5kg2wajUXB1mGdM-FDgJ2JGjwl_02DuQ2ZscdpWoM6uk9SZ0',
        p: '8fCwcykT3hxT8YS8of3AG5qIvRcH6KdKiPnnPQ',
        q: '0DN1umkq14wKVXsz1vgdF7sjuBLoiwL1D6iEow',
        dp: 'FUk93QPyMYqAgDFTf1UZ_9O60Bgko_2D-0UxaQ',
        dq: 'Ij8UsmDyJxpl6MGnOUj-oBSsP278yUDnRngVuQ',
        qi: '4_T1inoFe2YD1SBrb10E1mFbNA8W83coJLcKWA',
      },
      algorithm,
      false,
      ['sign']
    );
    await assert.rejects(
      crypto.subtle.sign(algorithm, key, new Uint8Array([1, 2, 3])),
      {
        name: 'OperationError',
        message:
          'Invalid RSA private key: the modulus ("n") must be at least 512 bits.',
      }
    );
  },
};

export const rsaJwkInvalidKeyExportTest = {
  async test() {
    const jwk = await generateRsaJwk();
    const key = await crypto.subtle.importKey(
      'jwk',
      { ...jwk, dp: jwk.d, dq: jwk.d },
      rsaJwkAlgorithm,
      true,
      ['sign']
    );
    const exported = await crypto.subtle.exportKey('jwk', key);
    assert.strictEqual(exported.dp, jwk.d);
  },
};
