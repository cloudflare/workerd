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

// The objects the cases below list, under `w/`: each of `NAMES` with 16 KB
// of UTF-8 metadata in 8,000 characters, and after each a key under a
// prefix of almost 1 KB. Together they pass r2.js's budget of 512 KiB (the
// binding refuses over 1 MiB) only in bytes, delimited or not. Every object
// is a round trip, slow in debug builds, so they are written once.
const NAMES = Array.from(
  { length: 34 },
  (_, i) => `w/${String(i).padStart(3, '0')}`
);
const long = (n) => `${n}${'x'.repeat(900)}/`;
let written = false;

// Writes the objects above to `bucket`, once.
async function write(bucket) {
  if (written) return;
  const wide = { customMetadata: { m: 'é'.repeat(8000) } };
  await Promise.all(
    NAMES.flatMap((n) => [
      bucket.put(n, '', wide),
      bucket.put(`${long(n)}k`, ''),
    ])
  );
  written = true;
}

// A listing whose reply would pass the budget stops short, with a cursor
// that resumes after its last key.
export const largeListings = {
  async test(ctrl, env) {
    await write(env.BUCKET);
    const listed = await pages(env.BUCKET, { prefix: 'w/' });
    assert.ok(listed.length > 1, `${listed.length} page`);
    assert.deepStrictEqual(
      listed.flatMap((p) => p.objects.map((o) => o.key)),
      NAMES.flatMap((n) => [n, `${long(n)}k`])
    );
  },
};

// The budget is bytes, not characters, and counts prefixes, which a page
// may stop at: the listing takes more than one page only if bytes are
// counted.
export const listingBudgetInBytes = {
  async test(ctrl, env) {
    await write(env.BUCKET);
    const seen = await pages(env.BUCKET, { prefix: 'w/', delimiter: '/' });
    assert.ok(seen.length > 1, `${seen.length} page`);
    assert.deepStrictEqual(
      seen.flatMap((p) => p.objects.map((o) => o.key)),
      NAMES
    );
    assert.deepStrictEqual(
      seen.flatMap((p) => p.delimitedPrefixes),
      NAMES.map(long)
    );
  },
};
