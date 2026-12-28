// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// With transformstream_enable_standard_constructor but without
// streams_enable_constructors, C++'s standard TransformStream constructor
// builds its readable through the gated ReadableStream constructor, so it
// throws that constructor's Error, transformer or not (parity). The
// runtime's other stream classes construct.
//
// DIVERGENCE (encoding ledger #10): C++'s TextEncoderStream and
// TextDecoderStream build their pairs through the same constructor and
// throw too, as TypeScript's do without spec_compliant_streams; with the
// flag, TypeScript's construct.

import { ok, throws } from 'node:assert';
import { tsSpec } from 'which-impl';

export const legacyStandardConstructorGated = {
  test() {
    const expected = {
      name: 'Error',
      message:
        'To use the new ReadableStream() constructor, enable the ' +
        'streams_enable_constructors compatibility flag. Refer to the docs ' +
        'for more information: https://developers.cloudflare.com/workers/' +
        'platform/compatibility-dates/#compatibility-flags',
    };
    throws(() => new TransformStream(), expected);
    throws(() => new TransformStream({ transform() {} }), expected);
    ok(new IdentityTransformStream().readable instanceof ReadableStream);
    ok(new CompressionStream('gzip').readable instanceof ReadableStream);
    if (tsSpec) {
      ok(new TextEncoderStream().readable instanceof ReadableStream);
      ok(new TextDecoderStream().readable instanceof ReadableStream);
    } else {
      throws(() => new TextEncoderStream(), expected);
      throws(() => new TextDecoderStream(), expected);
    }
  },
};
