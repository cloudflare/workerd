// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

import assert from 'node:assert';

// Every page of a listing under `prefix`, with its objects' custom metadata.
// One that does not end within 100 pages fails.
async function pages(bucket, options) {
  const out = [];
  let cursor;
  do {
    assert.ok(out.length < 100, 'the listing does not end');
    const page = await bucket.list({
      ...options,
      include: ['customMetadata'],
      cursor,
    });
    out.push(page);
    cursor = page.truncated ? page.cursor : undefined;
  } while (cursor);
  return out;
}

// `make()`, made on first use rather than as the module loads: with the
// startup-snapshot autogate, a Worker starts from a snapshot of another
// that loaded its modules, and the values below would take seconds to
// carry over.
const once = (make) => {
  let value;
  return () => (value ??= make());
};

// Keys in the buckets below: under `u/`, U+10000 or U+E000, which UTF-16
// orders the other way round from UTF-8. With a few of the first and more
// of the second than one page holds, a page that stops at the budget is in
// the middle of the second in either order.
const keys = once(() => [
  ...Array.from({ length: 5 }, (_, i) => `u/\u{10000}${i}`),
  ...Array.from({ length: 20 }, (_, i) => `u/\u{e000}${i}`),
  // Under `e/`, each its own delimited prefix of almost 1 KB, holding keys
  // after the greatest character in UTF-8 and in UTF-16, U+10FFFF and
  // U+FFFF, and one with U+E000, which UTF-16 orders after U+10FFFF.
  ...Array.from(
    { length: 600 },
    (_, i) => `e/${String(i).padStart(3, '0')}${'x'.repeat(990)}/`
  ).flatMap((p) => [`${p}\u{e000}`, `${p}\uFFFFx`, `${p}\u{10FFFF}x`]),
  // Under `g/`, a few delimited prefixes, two in the other order in UTF-16
  // from UTF-8.
  'g/a/1',
  'g/a/2',
  'g/b/1',
  'g/\u{e000}/1',
  'g/\u{10000}/1',
]);

const utf8 = new TextEncoder();

// `x` against `y`, two names' UTF-8 bytes.
function compareBytes(x, y) {
  for (let i = 0; i < Math.min(x.length, y.length); i++) {
    if (x[i] !== y[i]) return x[i] - y[i];
  }
  return x.length - y.length;
}

// `a` against `b`, in the order of their UTF-16 code units, JavaScript's.
const compareUnits = (a, b) => (a < b ? -1 : a > b ? 1 : 0);

// The keys above in each bucket of the store below, `utf8` and `utf16`,
// each with what the store orders it by, in that order: the UTF-8 bytes of
// its name, as S3 orders names, or its UTF-16 code units, as Azure Blob
// Storage does.
function bucket(name, order) {
  const by = order === 'utf-16' ? (k) => k : (k) => utf8.encode(k);
  const compare = order === 'utf-16' ? compareUnits : compareBytes;
  const named = keys().map((k) => ({
    key: `${name}/${k}`,
    by: by(`${name}/${k}`),
  }));
  return {
    order,
    by,
    compare,
    sorted: named.sort((a, b) => compare(a.by, b.by)),
  };
}

const buckets = once(() => ({
  utf8: bucket('utf8', 'utf-8'),
  utf16: bucket('utf16', 'utf-16'),
}));

// A `bucket` service that lists the buckets above in their orders: after
// `start-after`, a common prefix only if a key after it rolls up into it.
// Each key is an empty object whose HEAD answers 32 KB of metadata, more
// than a store keeps, so that 16 pass r2.js's budget in few round trips. A
// write is refused with 412: `LeaseIdMissing`, as Azure refuses one of a
// blob another tool leased, if it is unguarded or of the key `leased`, else
// `PreconditionFailed`, which an unguarded write of the key `unguarded`
// gets too.
export const blobs = {
  fetch(request) {
    const q = new URL(request.url).searchParams;
    if (request.method === 'HEAD') {
      const headers = {
        'x-version': '"0x1"',
        'x-modified': '0',
        'x-meta-m': 'x'.repeat(32000),
      };
      return new Response(null, { headers });
    }
    if (request.method === 'PUT') {
      const h = request.headers;
      const guarded = h.has('If-Match') || h.has('If-None-Match');
      const path = decodeURIComponent(new URL(request.url).pathname);
      const leased =
        path.endsWith('/leased') || (!guarded && !path.endsWith('/unguarded'));
      const code = leased ? 'LeaseIdMissing' : 'PreconditionFailed';
      return Response.json({ code, message: '' }, { status: 412 });
    }
    if (!q.has('list')) {
      const code = JSON.stringify({ code: 'NotImplemented', message: '' });
      return new Response(code, { status: 501 });
    }
    const [prefix, delimiter] = [q.get('prefix'), q.get('delimiter')];
    const { order, by, compare, sorted } = buckets()[prefix.split('/')[0]];
    const after = by(q.get('token') ?? q.get('start-after') ?? '');
    const max = Number(q.get('max'));
    // The first name after `after`, then the names under `prefix` from it,
    // until one more item than the page holds.
    let at = 0;
    for (let end = sorted.length; at < end;) {
      const mid = (at + end) >> 1;
      if (compare(sorted[mid].by, after) <= 0) at = mid + 1;
      else end = mid;
    }
    const items = [];
    for (const { key } of sorted.slice(at)) {
      if (!key.startsWith(prefix)) {
        if (items.length > 0) break;
        continue;
      }
      const cut = delimiter ? key.indexOf(delimiter, prefix.length) : -1;
      const item = cut === -1 ? key : key.slice(0, cut + delimiter.length);
      if (items.at(-1) !== item) items.push(item);
      if (items.length > max) break;
    }
    const page = items.slice(0, max);
    const objects = page.filter((k) => !k.endsWith('/'));
    return Response.json({
      objects: objects.map((key) => ({
        key,
        size: 0,
        etag: '',
        version: '"0x1"',
        modified: 0,
      })),
      prefixes: page.filter((k) => k.endsWith('/')),
      token: page.length < items.length ? page.at(-1) : null,
      order,
    });
  },
};

// The prefixes under `dir` that a delimited listing names.
const prefixesUnder = (dir) => [
  ...new Set(
    keys()
      .filter((k) => k.startsWith(dir))
      .map((k) => k.slice(0, k.lastIndexOf('/') + 1))
  ),
];

// A page that stops at the budget resumes after its last key in the
// store's order: a page of a store that orders by UTF-16 code units, cut
// in R2's order of UTF-8 bytes, would skip the keys with U+10000 for good.
export const utf16Listings = {
  async test(ctrl, env) {
    const listed = await pages(env.UTF16, { prefix: 'u/' });
    assert.ok(listed.length > 1, `${listed.length} page`);
    assert.deepStrictEqual(
      listed.flatMap((p) => p.objects.map((o) => o.key)),
      keys()
        .filter((k) => k.startsWith('u/'))
        .sort()
    );
  },
};

// A page that stops at a delimited prefix resumes after it and the
// greatest character: U+10FFFF in UTF-8, U+FFFF in UTF-16. A key in it
// after those rolls up into the prefix again, which the next page does not
// name: each prefix is listed once.
export const listingsPastAPrefix = {
  async test(ctrl, env) {
    for (const [name, bucket] of [
      ['utf-8', env.UTF8],
      ['utf-16', env.UTF16],
    ]) {
      const delimited = await pages(bucket, { prefix: 'e/', delimiter: '/' });
      assert.ok(delimited.length > 1, `${name}: ${delimited.length} page`);
      assert.deepStrictEqual(
        delimited.flatMap((p) => p.delimitedPrefixes),
        prefixesUnder('e/'),
        name
      );
    }
  },
};

// A listing after a key inside a delimited prefix, into which the store
// rolls up the keys after it, does not name the prefix, which comes before
// that key; nor a prefix before it in the store's order, which in the other
// order would come after it, or the other way round.
export const listingsAfterAKeyInAPrefix = {
  async test(ctrl, env) {
    const listed = async (bucket, startAfter) => {
      const options = { prefix: 'g/', delimiter: '/', startAfter };
      return (await pages(bucket, options)).flatMap((p) => p.delimitedPrefixes);
    };
    for (const bucket of [env.UTF8, env.UTF16]) {
      assert.deepStrictEqual(
        (await listed(bucket, 'g/a/1')).toSorted(),
        ['g/b/', 'g/\u{e000}/', 'g/\u{10000}/'].toSorted()
      );
    }
    assert.deepStrictEqual(await listed(env.UTF16, 'g/\u{10000}'), [
      'g/\u{10000}/',
      'g/\u{e000}/',
    ]);
    assert.deepStrictEqual(await listed(env.UTF8, 'g/\u{e000}'), [
      'g/\u{e000}/',
      'g/\u{10000}/',
    ]);
  },
};

// A listing on a store's token with a later `startAfter`, which the store
// ignores beside the token, lists only what comes after `startAfter`.
export const listingsOnATokenAfterALaterKey = {
  async test(ctrl, env) {
    for (const [bucket, after] of [
      [env.UTF8, ['g/\u{e000}/1', 'g/\u{10000}/1']],
      [env.UTF16, ['g/\u{10000}/1', 'g/\u{e000}/1']],
    ]) {
      const first = await bucket.list({ prefix: 'g/', limit: 1 });
      assert.deepStrictEqual(
        first.objects.map((o) => o.key),
        ['g/a/1']
      );
      assert.ok(first.cursor.startsWith('t.'), first.cursor);
      const { cursor } = first;
      const page = await bucket.list({
        prefix: 'g/',
        cursor,
        startAfter: 'g/b/1',
      });
      assert.deepStrictEqual(
        page.objects.map((o) => o.key),
        after
      );
      assert.strictEqual(page.truncated, false);
    }
  },
};

// A store's 412 is a failed precondition only for a write that sent one,
// and only with the code of a failed guard: a put that another 412
// refuses, guarded or not, fails, rather than answering null as if a
// condition had failed.
export const onlyAGuardFailsAPrecondition = {
  async test(ctrl, env) {
    const onlyIf = { uploadedBefore: new Date(Date.now() + 1e9) };
    for (const [k, options] of [
      ['k', {}],
      ['leased', { onlyIf }],
    ]) {
      await assert.rejects(env.UTF8.put(k, 'v', options), (e) => {
        assert.doesNotMatch(String(e), /precondition/i, k);
        return true;
      });
    }
    assert.strictEqual(await env.UTF8.put('k', 'v', { onlyIf }), null);
    // Not even with a failed guard's code, to a put that sent no guard:
    // that is the store's error.
    await assert.rejects(env.UTF8.put('unguarded', 'v'), /internal error/);
  },
};
