// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

import { ok, rejects, strictEqual } from 'node:assert';

// Under pedantic_wpt, a JWK import checks that an EC key's "crv" matches
// namedCurve and that an OKP private key's "x" matches its "d". Without the
// flag these keys still import, as they always have.
const strict = globalThis.Cloudflare.compatibilityFlags['pedantic_wpt'];

async function expectImport(importPromise, message) {
  if (strict) {
    await rejects(importPromise, (err) => {
      strictEqual(err.name, 'DataError');
      ok(err.message.includes(message), err.message);
      return true;
    });
  } else {
    ok((await importPromise) instanceof CryptoKey);
  }
}

async function ecPrivateJwk(name, namedCurve) {
  const usages = name === 'ECDSA' ? ['sign', 'verify'] : ['deriveBits'];
  const { privateKey } = await crypto.subtle.generateKey(
    { name, namedCurve },
    true,
    usages
  );
  return crypto.subtle.exportKey('jwk', privateKey);
}

export const ecMissingCrv = {
  async test() {
    for (const [name, usages] of [
      ['ECDSA', ['sign']],
      ['ECDH', ['deriveBits']],
    ]) {
      for (const namedCurve of ['P-256', 'P-384', 'P-521']) {
        const jwk = await ecPrivateJwk(name, namedCurve);
        delete jwk.crv;
        await expectImport(
          crypto.subtle.importKey(
            'jwk',
            jwk,
            { name, namedCurve },
            true,
            usages
          ),
          'Missing field "crv"'
        );
      }
    }
  },
};

export const ecMismatchedCrv = {
  async test() {
    for (const [name, usages] of [
      ['ECDSA', ['sign']],
      ['ECDH', ['deriveBits']],
    ]) {
      for (const [namedCurve, crv] of [
        ['P-256', 'P-384'],
        ['P-384', 'P-521'],
        ['P-521', 'P-256'],
      ]) {
        const jwk = await ecPrivateJwk(name, namedCurve);
        jwk.crv = crv;
        // Without pedantic_wpt only the alg check reads crv's curve, so drop
        // alg to see the coordinates alone decide the import.
        delete jwk.alg;
        await expectImport(
          crypto.subtle.importKey(
            'jwk',
            jwk,
            { name, namedCurve },
            true,
            usages
          ),
          'does not match requested curve'
        );
      }
    }
  },
};

// A matching crv still imports under either setting.
export const ecMatchingCrv = {
  async test() {
    const jwk = await ecPrivateJwk('ECDSA', 'P-256');
    const key = await crypto.subtle.importKey(
      'jwk',
      jwk,
      { name: 'ECDSA', namedCurve: 'P-256' },
      true,
      ['sign']
    );
    strictEqual(key.algorithm.namedCurve, 'P-256');
  },
};

export const okpMismatchedX = {
  async test() {
    for (const [name, genUsages, usages] of [
      ['Ed25519', ['sign', 'verify'], ['sign']],
      ['X25519', ['deriveBits'], ['deriveBits']],
    ]) {
      const a = await crypto.subtle.generateKey({ name }, true, genUsages);
      const b = await crypto.subtle.generateKey({ name }, true, genUsages);
      const own = await crypto.subtle.exportKey('jwk', a.privateKey);
      const jwk = { ...own };
      const other = await crypto.subtle.exportKey('jwk', b.publicKey);
      jwk.x = other.x;
      await expectImport(
        crypto.subtle.importKey('jwk', jwk, { name }, true, usages),
        'does not match the private key'
      );

      // The key's own x still imports under either setting.
      ok(
        (await crypto.subtle.importKey(
          'jwk',
          own,
          { name },
          true,
          usages
        )) instanceof CryptoKey
      );
    }
  },
};
