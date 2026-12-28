// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Without transformstream_enable_standard_constructor, the TransformStream
// constructor warns, once per isolate, when it is given any argument it
// ignores, and is silent without one (parity). The constructions run in
// legacy-fallback-worker.js, whose warnings warning-tail.js collects.
//
// DIVERGENCE (encoding ledger #9): C++'s TextEncoderStream and
// TextDecoderStream pass their codec transformers to that constructor, so
// they log the warning, as TypeScript's do without spec_compliant_streams;
// with the flag, TypeScript's build standard pairs and don't.

import { deepStrictEqual, strictEqual } from 'node:assert';
import { tsSpec } from 'which-impl';

const WARNING =
  'To use the new TransformStream() constructor with a custom transformer, ' +
  'enable the transformstream_enable_standard_constructor compatibility ' +
  'flag. Refer to the docs for more information: ' +
  'https://developers.cloudflare.com/workers/platform/compatibility-dates/' +
  '#compatibility-flags';

// The warnings the fallback worker logged while serving `path`, once its
// invocation has completed. Each request to the tail is I/O, which lets the
// tail events arrive.
async function warningsServing(env, path) {
  const url = `http://fallback${path}`;
  const response = await env.FALLBACK.fetch(url);
  strictEqual(await response.text(), 'constructed');
  const query = new URLSearchParams({ url });
  for (;;) {
    const response = await env.TAIL.fetch(`http://tail/?${query}`);
    const invocation = await response.json();
    if (invocation.done) return invocation.warnings;
  }
}

export const legacyFallbackWarnsOnce = {
  async test(_controller, env) {
    deepStrictEqual(await warningsServing(env, '/bare'), []);
    // C++'s encoders log the one warning, leaving /arguments none.
    deepStrictEqual(
      await warningsServing(env, '/encoders'),
      tsSpec ? [] : [WARNING]
    );
    deepStrictEqual(
      await warningsServing(env, '/arguments'),
      tsSpec ? [WARNING] : []
    );
    deepStrictEqual(await warningsServing(env, '/arguments?again'), []);
  },
};
