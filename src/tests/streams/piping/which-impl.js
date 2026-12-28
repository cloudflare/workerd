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

// True when the C++ implementation propagates destination errors and closure backward through
// a pipe as the spec requires (ledger #4 and #7 in AGENTS.md), under
// pipe_to_backward_propagation. The C++ main cells pin the flag.
// piping-cpp-legacy-backward.wd-test omits it and says so through its BACKWARD_PROPAGATION
// binding, so a cell whose flags disagree with what it declares fails the tests that branch on
// this.
export const pipeToBackwardPropagation = env.BACKWARD_PROPAGATION !== false;

// True in the transform-cpp-pedantic cell: the dateless opt-in pedantic_wpt
// flag aligns the C++ finish-operation coordination (abort/close/cancel
// races) with the spec.
export const pedanticWpt =
  globalThis.Cloudflare.compatibilityFlags['pedantic_wpt'];
