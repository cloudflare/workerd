// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

import { env } from 'cloudflare:workers';

// Distinguishes which streams implementation this worker is running, so
// tests can pin each side of a deliberate divergence exactly.
// The TS_WEB_STREAMS autogate selects the implementation, and user code
// cannot read autogates, so each cell declares the one it runs through its
// USING_TS_IMPL binding.
export const usingTsImpl = env.USING_TS_IMPL === true;

// True when the TypeScript implementation follows the spec, under
// spec_compliant_streams. Without the flag, the TypeScript implementation
// reproduces the C++ behaviors, so a test of a divergence the flag removes
// branches on this rather than on usingTsImpl.
export const tsSpec =
  usingTsImpl &&
  globalThis.Cloudflare.compatibilityFlags['spec_compliant_streams'] === true;

// True in the encoding-cpp-pedantic and encoding-ts-compat-pedantic cells:
// the dateless opt-in pedantic_wpt flag aligns C++ behaviors with the spec
// where the default deviates, and TypeScript without spec_compliant_streams
// follows it.
export const pedanticWpt =
  globalThis.Cloudflare.compatibilityFlags['pedantic_wpt'];
